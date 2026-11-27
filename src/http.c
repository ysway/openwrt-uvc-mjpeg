#define _GNU_SOURCE
#include "http.h"
#include "mkv.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum {
    REQUEST_TIMEOUT_MS = 3000,
    SEND_TIMEOUT_MS = 3000,
    WAIT_INTERVAL_MS = 200,
    SEND_BUFFER_BYTES = 64 * 1024,
    UNSENT_LOW_WATER_BYTES = 32 * 1024,
    PCM_MAX_DELAY_MS = 150,
    PCM_PERIODS = 64
};

struct client {
    struct http_server *server;
    int fd;
    uint64_t generation, audio_generation;
    int64_t next_peer_check;
};

struct media {
    unsigned char *data;
    size_t length, capacity;
    uint64_t timestamp;
};

struct cursor {
    uint64_t video, audio;
};

struct jpeg_slot {
    struct media frame;
    unsigned readers;
};

struct http_server {
    int listener, wake_accept, signals;
    sigset_t original_mask;
    pthread_t accept_thread;
    pthread_mutex_t mutex;
    pthread_cond_t changed, video_changed;
    struct client clients[HTTP_MAX_CLIENTS];
    unsigned max_clients, active_clients, viewers, audio_viewers;
    bool stopping, audio;
    uint64_t generation, audio_generation;
    struct mkv_format format;
    struct jpeg_slot jpeg[HTTP_MAX_CLIENTS + 1];
    struct jpeg_slot *video;
    struct media pcm[PCM_PERIODS];
    struct cursor latest;
};

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool send_timed_out(int fd)
{
    const struct linger discard = { .l_onoff = 1 };
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &discard, sizeof(discard));
    return false;
}

/* All pieces of a record share one deadline, including after partial writes. */
static bool send_parts(int fd, struct iovec *parts, size_t count)
{
    const int64_t deadline = now_ms() + SEND_TIMEOUT_MS;
    struct msghdr message = { .msg_iov = parts, .msg_iovlen = count };
    while (message.msg_iovlen) {
        if (now_ms() >= deadline)
            return send_timed_out(fd);
        ssize_t sent = sendmsg(fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent > 0) {
            size_t bytes = (size_t)sent;
            while (message.msg_iovlen && bytes >= message.msg_iov->iov_len) {
                bytes -= message.msg_iov->iov_len;
                message.msg_iov++;
                message.msg_iovlen--;
            }
            if (bytes) {
                message.msg_iov->iov_base = (char *)message.msg_iov->iov_base + bytes;
                message.msg_iov->iov_len -= bytes;
            }
            continue;
        }
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            return false;
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0)
            return send_timed_out(fd);
        struct pollfd socket = { .fd = fd, .events = POLLOUT };
        int ready = poll(&socket, 1, (int)remaining);
        if (ready < 0 && errno == EINTR)
            continue;
        if (!ready)
            return send_timed_out(fd);
        if (ready < 0 || !(socket.revents & POLLOUT))
            return false;
    }
    return true;
}

static bool send_all(int fd, const void *data, size_t length)
{
    struct iovec part = { .iov_base = (void *)data, .iov_len = length };
    return send_parts(fd, &part, 1);
}

static void send_text(int fd, const char *text)
{
    send_all(fd, text, strlen(text));
}

static bool read_request(int fd, char request[2048])
{
    const int64_t deadline = now_ms() + REQUEST_TIMEOUT_MS;
    size_t used = 0;

    while (used < 2047) {
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0)
            return false;

        struct pollfd socket = { .fd = fd, .events = POLLIN };
        int ready = poll(&socket, 1, (int)remaining);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0)
            return false;

        ssize_t count = recv(fd, request + used, 2047 - used, MSG_DONTWAIT);
        if (count < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (count <= 0 || memchr(request + used, '\0', (size_t)count))
            return false;
        used += (size_t)count;
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n"))
            return true;
    }
    return false;
}

static int store_media(struct media *media, const void *data, size_t length, uint64_t timestamp)
{
    if (media->capacity < length) {
        unsigned char *buffer = realloc(media->data, length);
        if (!buffer)
            return -1;
        media->data = buffer;
        media->capacity = length;
    }
    memcpy(media->data, data, length);
    media->timestamp = timestamp;
    media->length = length;
    return 0;
}

/* The caller holds the server mutex for the condition and all generation changes. */
static void wait_for_change(struct http_server *server, pthread_cond_t *condition)
{
    const int64_t deadline = now_ms() + WAIT_INTERVAL_MS;
    struct timespec until = { .tv_sec = deadline / 1000, .tv_nsec = (deadline % 1000) * 1000000 };
    pthread_cond_timedwait(condition, &server->mutex, &until);
}

static bool capture_wanted(const struct http_server *server, uint64_t generation)
{
    return !server->stopping && server->viewers && server->generation == generation;
}

static bool current_viewer(const struct client *client)
{
    const struct http_server *server = client->server;
    return server->viewers && client->generation == server->generation &&
           (!client->audio_generation ||
            (server->audio_viewers && client->audio_generation == server->audio_generation));
}

static bool audio_wanted(const struct http_server *server, const struct http_audio *audio)
{
    return capture_wanted(server, audio->capture->generation) &&
           server->audio_viewers && audio->generation == server->audio_generation;
}

static bool wait_for_viewer(struct client *client)
{
    struct http_server *server = client->server;
    wait_for_change(server, client->audio_generation ? &server->changed : &server->video_changed);
    int64_t now = now_ms();
    if (now < client->next_peer_check)
        return true;
    client->next_peer_check = now + WAIT_INTERVAL_MS;
    struct pollfd socket = { .fd = client->fd, .events = POLLRDHUP };
    return poll(&socket, 1, 0) <= 0;
}

static void notify_video(struct http_server *server)
{
    pthread_cond_broadcast(&server->video_changed);
    pthread_cond_broadcast(&server->changed);
}

static void free_media(struct media *media)
{
    free(media->data);
    *media = (struct media){0};
}

static void clear_pcm(struct http_server *server)
{
    server->latest.audio = 0;
    server->format.rate = 0;
    server->format.channels = 0;
    for (unsigned i = 0; i < PCM_PERIODS; i++)
        free_media(&server->pcm[i]);
}

static void clear_media(struct http_server *server)
{
    server->video = NULL;
    server->latest.video = 0;
    for (unsigned i = 0; i <= server->max_clients; i++) {
        if (!server->jpeg[i].readers)
            free_media(&server->jpeg[i].frame);
    }
    clear_pcm(server);
}

static bool wait_for_first_frame(struct client *client, struct mkv_format *format)
{
    struct http_server *server = client->server;
    pthread_mutex_lock(&server->mutex);
    if (!server->stopping) {
        if (server->viewers++ == 0)
            server->generation++;
        client->generation = server->generation;
        if (format) {
            if (server->audio_viewers++ == 0)
                server->audio_generation++;
            client->audio_generation = server->audio_generation;
        }
        pthread_cond_broadcast(&server->changed);
        while (!server->stopping && current_viewer(client) &&
               (!server->video || (format && !server->latest.audio))) {
            if (!wait_for_viewer(client))
                break;
        }
    }
    bool ready = !server->stopping && current_viewer(client) && server->video &&
                 (!format || server->latest.audio);
    if (ready && format)
        *format = server->format;
    pthread_mutex_unlock(&server->mutex);
    return ready;
}

struct item {
    const struct media *media;
    struct jpeg_slot *slot;
    unsigned track;
};

static const struct media *next_pcm(const struct http_server *server, struct cursor *cursor)
{
    if (server->latest.audio - cursor->audio > PCM_PERIODS)
        cursor->audio = server->latest.audio - PCM_PERIODS;
    const int64_t earliest = now_ms() - PCM_MAX_DELAY_MS;
    while (cursor->audio < server->latest.audio) {
        const struct media *pcm = &server->pcm[cursor->audio % PCM_PERIODS];
        if ((int64_t)pcm->timestamp >= earliest)
            return pcm;
        cursor->audio++;
    }
    return NULL;
}

/* JPEG readers share an immutable buffer. Small PCM blocks are copied per reader. */
static struct item read_media(struct client *client, struct cursor *cursor, struct media *audio)
{
    struct http_server *server = client->server;
    struct item item = {0};
    pthread_mutex_lock(&server->mutex);
    while (!server->stopping && current_viewer(client)) {
        struct jpeg_slot *jpeg = cursor->video != server->latest.video ? server->video : NULL;
        const struct media *pcm = audio && cursor->audio != server->latest.audio ?
            next_pcm(server, cursor) : NULL;
        if (pcm && (!jpeg || pcm->timestamp <= jpeg->frame.timestamp)) {
            cursor->audio++;
            if (store_media(audio, pcm->data, pcm->length, pcm->timestamp) == 0)
                item = (struct item){ .media = audio, .track = 2 };
            break;
        }
        if (jpeg) {
            cursor->video = server->latest.video;
            jpeg->readers++;
            item = (struct item){ .media = &jpeg->frame, .slot = jpeg, .track = 1 };
            break;
        }
        if (!wait_for_viewer(client))
            break;
    }
    pthread_mutex_unlock(&server->mutex);
    return item;
}

static void release_item(struct http_server *server, struct item item)
{
    if (!item.slot)
        return;
    pthread_mutex_lock(&server->mutex);
    if (--item.slot->readers == 0 && !server->viewers)
        free_media(&item.slot->frame);
    pthread_mutex_unlock(&server->mutex);
}

static void send_jpegs(struct client *client, bool snapshot)
{
    static const char multipart[] =
        "HTTP/1.0 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    struct http_server *server = client->server;
    struct cursor cursor = {0};
    int fd = client->fd;

    if (!snapshot && !send_all(fd, multipart, sizeof(multipart) - 1))
        return;

    struct item item;
    while ((item = read_media(client, &cursor, NULL)).media) {
        char header[192];
        const char *prefix = snapshot
            ? "HTTP/1.0 200 OK\r\nCache-Control: no-store\r\nConnection: close\r\n"
            : "--frame\r\n";
        int size = snprintf(header, sizeof(header),
            "%sContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n",
            prefix, item.media->length);
        struct iovec parts[] = {
            { .iov_base = header, .iov_len = (size_t)size },
            { .iov_base = item.media->data, .iov_len = item.media->length },
            { .iov_base = "\r\n", .iov_len = 2 },
        };
        bool sent = size >= 0 && (size_t)size < sizeof(header) &&
                    send_parts(fd, parts, snapshot ? 2 : 3);
        release_item(server, item);
        if (!sent || snapshot)
            break;
    }
}

static void send_av(struct client *client, const struct mkv_format *format)
{
    static const char response[] =
        "HTTP/1.0 200 OK\r\nContent-Type: video/x-matroska\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    struct http_server *server = client->server;
    unsigned char header[MKV_HEADER_SIZE];
    size_t length = mkv_header(header, format);
    int fd = client->fd;
    if (!send_all(fd, response, sizeof(response) - 1) || !send_all(fd, header, length))
        return;

    pthread_mutex_lock(&server->mutex);
    struct cursor cursor = { .audio = server->latest.audio };
    pthread_mutex_unlock(&server->mutex);

    struct media audio = {0};
    uint64_t start = 0;
    struct item item;
    while ((item = read_media(client, &cursor, &audio)).media) {
        if (!start)
            start = item.media->timestamp;
        unsigned char block[MKV_BLOCK_HEADER_SIZE];
        length = mkv_block_header(block, item.track, item.media->timestamp - start, item.media->length);
        struct iovec parts[] = {
            { .iov_base = block, .iov_len = length },
            { .iov_base = item.media->data, .iov_len = item.media->length },
        };
        bool sent = send_parts(fd, parts, 2);
        release_item(server, item);
        if (!sent)
            break;
    }
    free_media(&audio);
}

static const char unavailable[] =
    "HTTP/1.0 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

static void serve_request(struct client *client)
{
    int fd = client->fd;
    char request[2048];
    if (!read_request(fd, request))
        return;

    char *line_end = strstr(request, "\r\n");
    *line_end = '\0';
    char *path = strchr(request, ' ');
    if (!path) {
        send_text(fd, "HTTP/1.0 400 Bad Request\r\nContent-Length: 0\r\n\r\n");
        return;
    }
    *path++ = '\0';
    char *version = strchr(path, ' ');
    if (!version || (strcmp(version, " HTTP/1.0") && strcmp(version, " HTTP/1.1"))) {
        send_text(fd, "HTTP/1.0 400 Bad Request\r\nContent-Length: 0\r\n\r\n");
        return;
    }
    *version = '\0';

    if (strcmp(request, "GET")) {
        send_text(fd, "HTTP/1.0 405 Method Not Allowed\r\nAllow: GET\r\nContent-Length: 0\r\n\r\n");
    } else if (!strcmp(path, "/")) {
        send_text(fd, "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Cache-Control: no-store\r\nConnection: close\r\n\r\n"
            "<!doctype html><html lang=en><meta charset=utf-8><title>UVC camera</title>"
            "<img src=\"/stream.mjpg\" alt=\"UVC camera\">");
        if (client->server->audio)
            send_text(fd, "<p><a href=\"/av.mkv\">Video with microphone audio (Matroska)</a></p>");
        send_text(fd, "</html>");
    } else if (!strcmp(path, "/stream.mjpg") || !strcmp(path, "/snapshot.jpg")) {
        if (wait_for_first_frame(client, NULL))
            send_jpegs(client, !strcmp(path, "/snapshot.jpg"));
        else
            send_text(fd, unavailable);
    } else if (!strcmp(path, "/av.mkv") && client->server->audio) {
        struct mkv_format format;
        if (wait_for_first_frame(client, &format))
            send_av(client, &format);
        else
            send_text(fd, unavailable);
    } else {
        send_text(fd, "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    }
}

static void release_client(struct client *client)
{
    struct http_server *server = client->server;
    pthread_mutex_lock(&server->mutex);
    if (current_viewer(client)) {
        server->viewers--;
        if (client->audio_generation)
            server->audio_viewers--;
        if (!server->viewers)
            clear_media(server);
        else if (client->audio_generation && !server->audio_viewers)
            clear_pcm(server);
    }
    close(client->fd);
    client->fd = -1;
    client->generation = 0;
    client->audio_generation = 0;
    client->next_peer_check = 0;
    server->active_clients--;
    pthread_cond_broadcast(&server->changed);
    pthread_mutex_unlock(&server->mutex);
}

static void *serve_client(void *opaque)
{
    struct client *client = opaque;
    const int send_buffer = SEND_BUFFER_BYTES;
    setsockopt(client->fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer));
#ifdef TCP_NOTSENT_LOWAT
    const unsigned unsent = UNSENT_LOW_WATER_BYTES;
    setsockopt(client->fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &unsent, sizeof(unsent));
#endif
    serve_request(client);
    release_client(client);
    return NULL;
}

static void add_client(struct http_server *server, int fd)
{
    struct client *client = NULL;
    pthread_mutex_lock(&server->mutex);
    if (!server->stopping) {
        for (unsigned i = 0; i < server->max_clients; i++) {
            if (server->clients[i].fd < 0) {
                client = &server->clients[i];
                client->fd = fd;
                server->active_clients++;
                break;
            }
        }
    }
    pthread_mutex_unlock(&server->mutex);

    if (!client) {
        send(fd, unavailable, sizeof(unavailable) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
        close(fd);
        return;
    }

    pthread_t thread;
    if (pthread_create(&thread, NULL, serve_client, client) == 0)
        pthread_detach(thread);
    else
        release_client(client);
}

static void request_stop(struct http_server *server)
{
    if (server->stopping)
        return;
    server->stopping = true;
    for (unsigned i = 0; i < server->max_clients; i++) {
        if (server->clients[i].fd >= 0)
            shutdown(server->clients[i].fd, SHUT_RDWR);
    }
    notify_video(server);
    int wake_result;
    do {
        wake_result = eventfd_write(server->wake_accept, 1);
    } while (wake_result < 0 && errno == EINTR);
}

static void *accept_clients(void *opaque)
{
    struct http_server *server = opaque;
    struct pollfd sockets[] = {
        { .fd = server->listener, .events = POLLIN },
        { .fd = server->wake_accept, .events = POLLIN },
        { .fd = server->signals, .events = POLLIN },
    };
    for (;;) {
        int ready = poll(sockets, 3, -1);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0 || sockets[1].revents || sockets[2].revents ||
            !(sockets[0].revents & POLLIN))
            break;

        int fd = accept4(server->listener, NULL, NULL, SOCK_CLOEXEC);
        if (fd >= 0)
            add_client(server, fd);
    }
    struct signalfd_siginfo signal_info;
    while (read(server->signals, &signal_info, sizeof(signal_info)) > 0)
        ;
    pthread_mutex_lock(&server->mutex);
    request_stop(server);
    pthread_mutex_unlock(&server->mutex);
    return NULL;
}

struct http_server *http_start(const char *address, unsigned port, bool audio, unsigned max_clients)
{
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (!max_clients || max_clients > HTTP_MAX_CLIENTS ||
        inet_pton(AF_INET, address, &local.sin_addr) != 1) {
        errno = EINVAL;
        return NULL;
    }

    struct http_server *server = calloc(1, sizeof(*server));
    if (!server)
        return NULL;
    server->audio = audio;
    server->max_clients = max_clients;
    server->listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (server->listener < 0)
        goto free_server;
    int reuse = 1;
    if (setsockopt(server->listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
        bind(server->listener, (struct sockaddr *)&local, sizeof(local)) < 0 ||
        listen(server->listener, (int)max_clients) < 0)
        goto close_socket;

    for (unsigned i = 0; i < max_clients; i++) {
        server->clients[i].fd = -1;
        server->clients[i].server = server;
    }
    int error = pthread_mutex_init(&server->mutex, NULL);
    if (error)
        goto thread_error;
    pthread_condattr_t clock;
    error = pthread_condattr_init(&clock);
    if (error)
        goto destroy_mutex;
    error = pthread_condattr_setclock(&clock, CLOCK_MONOTONIC);
    if (!error)
        error = pthread_cond_init(&server->changed, &clock);
    if (!error) {
        error = pthread_cond_init(&server->video_changed, &clock);
        if (error)
            pthread_cond_destroy(&server->changed);
    }
    pthread_condattr_destroy(&clock);
    if (error)
        goto destroy_mutex;

    server->wake_accept = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (server->wake_accept < 0) {
        error = errno;
        goto destroy_conditions;
    }
    /* The listener handles termination even while the capture thread is idle. */
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    error = pthread_sigmask(SIG_BLOCK, &signals, &server->original_mask);
    if (error)
        goto close_wakeup;
    server->signals = signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK);
    if (server->signals < 0) {
        error = errno;
        goto restore_mask;
    }
    error = pthread_create(&server->accept_thread, NULL, accept_clients, server);
    if (!error)
        return server;
    close(server->signals);
restore_mask:
    pthread_sigmask(SIG_SETMASK, &server->original_mask, NULL);
close_wakeup:
    close(server->wake_accept);
destroy_conditions:
    pthread_cond_destroy(&server->video_changed);
    pthread_cond_destroy(&server->changed);
destroy_mutex:
    pthread_mutex_destroy(&server->mutex);
thread_error:
    errno = error;
close_socket:
    close(server->listener);
free_server:
    free(server);
    return NULL;
}

uint64_t http_wait_for_capture(struct http_server *server)
{
    pthread_mutex_lock(&server->mutex);
    while (!server->stopping && !server->viewers)
        pthread_cond_wait(&server->changed, &server->mutex);
    uint64_t generation = capture_wanted(server, server->generation) ? server->generation : 0;
    pthread_mutex_unlock(&server->mutex);
    return generation;
}

bool http_capture_wanted(const struct http_capture *capture)
{
    struct http_server *server = capture->server;
    pthread_mutex_lock(&server->mutex);
    bool wanted = capture_wanted(server, capture->generation);
    pthread_mutex_unlock(&server->mutex);
    return wanted;
}

bool http_capture_setup(const struct http_capture *capture, const struct mkv_format *format)
{
    struct http_server *server = capture->server;
    pthread_mutex_lock(&server->mutex);
    bool wanted = capture_wanted(server, capture->generation);
    if (wanted)
        server->format = *format;
    pthread_mutex_unlock(&server->mutex);
    return wanted;
}

void http_capture_finished(const struct http_capture *capture)
{
    struct http_server *server = capture->server;
    pthread_mutex_lock(&server->mutex);
    if (capture_wanted(server, capture->generation)) {
        server->viewers = 0;
        server->audio_viewers = 0;
        clear_media(server);
        notify_video(server);
    }
    pthread_mutex_unlock(&server->mutex);
}

int http_publish(const struct http_capture *capture, const void *jpeg, size_t length)
{
    struct http_server *server = capture->server;
    pthread_mutex_lock(&server->mutex);
    int result = 0;
    if (capture_wanted(server, capture->generation)) {
        struct jpeg_slot *slot = server->video;
        if (!slot || slot->readers) {
            /* At most one slot per client is borrowed, so one slot is always free. */
            slot = server->jpeg;
            while (slot->readers)
                slot++;
        }
        result = store_media(&slot->frame, jpeg, length, (uint64_t)now_ms());
        if (result == 0) {
            server->video = slot;
            server->latest.video++;
            notify_video(server);
        }
    }
    pthread_mutex_unlock(&server->mutex);
    return result;
}

uint64_t http_audio_requested(const struct http_capture *capture)
{
    struct http_server *server = capture->server;
    pthread_mutex_lock(&server->mutex);
    uint64_t generation = capture_wanted(server, capture->generation) && server->audio_viewers ?
        server->audio_generation : 0;
    pthread_mutex_unlock(&server->mutex);
    return generation;
}

bool http_audio_setup(const struct http_audio *audio, unsigned rate, unsigned channels)
{
    struct http_server *server = audio->capture->server;
    pthread_mutex_lock(&server->mutex);
    bool wanted = audio_wanted(server, audio);
    if (wanted) {
        server->format.rate = rate;
        server->format.channels = channels;
    }
    pthread_mutex_unlock(&server->mutex);
    return wanted;
}

void http_audio_failed(const struct http_audio *audio)
{
    struct http_server *server = audio->capture->server;
    pthread_mutex_lock(&server->mutex);
    if (audio_wanted(server, audio)) {
        server->viewers -= server->audio_viewers;
        server->audio_viewers = 0;
        if (server->viewers)
            clear_pcm(server);
        else
            clear_media(server);
        pthread_cond_broadcast(&server->changed);
    }
    pthread_mutex_unlock(&server->mutex);
}

void http_publish_pcm(void *opaque, const void *pcm, size_t length)
{
    const struct http_audio *audio = opaque;
    struct http_server *server = audio->capture->server;
    pthread_mutex_lock(&server->mutex);
    if (audio_wanted(server, audio)) {
        struct media *slot = &server->pcm[server->latest.audio % PCM_PERIODS];
        if (store_media(slot, pcm, length, (uint64_t)now_ms()) == 0) {
            server->latest.audio++;
            pthread_cond_broadcast(&server->changed);
        }
    }
    pthread_mutex_unlock(&server->mutex);
}

void http_stop(struct http_server *server)
{
    pthread_mutex_lock(&server->mutex);
    request_stop(server);
    while (server->active_clients)
        pthread_cond_wait(&server->changed, &server->mutex);
    clear_media(server);
    pthread_mutex_unlock(&server->mutex);
    pthread_join(server->accept_thread, NULL);
    close(server->signals);
    close(server->wake_accept);
    pthread_sigmask(SIG_SETMASK, &server->original_mask, NULL);
    close(server->listener);
    pthread_cond_destroy(&server->video_changed);
    pthread_cond_destroy(&server->changed);
    pthread_mutex_destroy(&server->mutex);
    free(server);
}
