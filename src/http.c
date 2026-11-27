#define _GNU_SOURCE
#include "http.h"
#include "mkv.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum { MAX_CLIENTS = 8, REQUEST_TIMEOUT_MS = 3000, PCM_PERIODS = 64 };

struct client {
    struct http_server *server;
    int fd;
};

struct media {
    unsigned char *data;
    size_t length, capacity;
    uint64_t timestamp;
};

struct cursor {
    uint64_t video, audio;
};

struct http_server {
    int listener;
    pthread_t accept_thread;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    struct client clients[MAX_CLIENTS];
    unsigned active_clients;
    bool stopping;
    struct mkv_format format;
    struct media video, pcm[PCM_PERIODS];
    struct cursor latest;
};

static bool send_all(int fd, const void *data, size_t length)
{
    const unsigned char *bytes = data;

    while (length > 0) {
        ssize_t sent = send(fd, bytes, length, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return false;
        bytes += sent;
        length -= (size_t)sent;
    }
    return true;
}

static void send_text(int fd, const char *text)
{
    send_all(fd, text, strlen(text));
}

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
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

/* Read the next available item, dropping video or expired PCM for slow clients. */
static unsigned read_media(struct http_server *server, struct cursor *cursor, struct media *copy,
                           bool audio)
{
    pthread_mutex_lock(&server->mutex);
    while (!server->stopping && cursor->video == server->latest.video &&
           (!audio || cursor->audio == server->latest.audio))
        pthread_cond_wait(&server->changed, &server->mutex);
    if (server->stopping) {
        pthread_mutex_unlock(&server->mutex);
        return 0;
    }

    const struct media *video = NULL, *pcm = NULL;
    if (cursor->video != server->latest.video)
        video = &server->video;
    if (audio && cursor->audio != server->latest.audio) {
        if (server->latest.audio - cursor->audio > PCM_PERIODS)
            cursor->audio = server->latest.audio - PCM_PERIODS;
        pcm = &server->pcm[cursor->audio % PCM_PERIODS];
    }

    unsigned track;
    const struct media *media;
    if (pcm && (!video || pcm->timestamp <= video->timestamp)) {
        cursor->audio++;
        track = 2;
        media = pcm;
    } else {
        cursor->video = server->latest.video;
        track = 1;
        media = video;
    }
    if (store_media(copy, media->data, media->length, media->timestamp) < 0)
        track = 0;
    pthread_mutex_unlock(&server->mutex);
    return track;
}

static void send_jpegs(struct client *client, bool snapshot)
{
    static const char multipart[] =
        "HTTP/1.0 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace; boundary=frame\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    struct http_server *server = client->server;
    struct media copy = {0};
    struct cursor cursor = {0};
    int fd = client->fd;

    if (!snapshot && !send_all(fd, multipart, sizeof(multipart) - 1))
        return;

    while (read_media(server, &cursor, &copy, false)) {
        char header[192];
        const char *prefix = snapshot
            ? "HTTP/1.0 200 OK\r\nCache-Control: no-store\r\nConnection: close\r\n"
            : "--frame\r\n";
        int size = snprintf(header, sizeof(header),
            "%sContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n",
            prefix, copy.length);
        if (size < 0 || (size_t)size >= sizeof(header) ||
            !send_all(fd, header, (size_t)size) || !send_all(fd, copy.data, copy.length))
            break;
        if (snapshot || !send_all(fd, "\r\n", 2))
            break;
    }

    free(copy.data);
}

static void send_av(struct client *client)
{
    static const char response[] =
        "HTTP/1.0 200 OK\r\nContent-Type: video/x-matroska\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    struct http_server *server = client->server;
    unsigned char header[MKV_HEADER_SIZE];
    size_t length = mkv_header(header, &server->format);
    int fd = client->fd;
    if (!send_all(fd, response, sizeof(response) - 1) || !send_all(fd, header, length))
        return;

    pthread_mutex_lock(&server->mutex);
    struct cursor cursor = { .audio = server->latest.audio };
    pthread_mutex_unlock(&server->mutex);

    struct media copy = {0};
    uint64_t start = 0;
    unsigned track;
    while ((track = read_media(server, &cursor, &copy, true)) != 0) {
        if (!start)
            start = copy.timestamp;
        unsigned char block[MKV_BLOCK_HEADER_SIZE];
        length = mkv_block_header(block, track, copy.timestamp - start, copy.length);
        if (!send_all(fd, block, length) || !send_all(fd, copy.data, copy.length))
            break;
    }
    free(copy.data);
}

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
        if (client->server->format.rate)
            send_text(fd, "<p><a href=\"/av.mkv\">Video with microphone audio (Matroska)</a></p>");
        send_text(fd, "</html>");
    } else if (!strcmp(path, "/stream.mjpg") || !strcmp(path, "/snapshot.jpg")) {
        send_jpegs(client, !strcmp(path, "/snapshot.jpg"));
    } else if (!strcmp(path, "/av.mkv") && client->server->format.rate) {
        send_av(client);
    } else {
        send_text(fd, "HTTP/1.0 404 Not Found\r\nContent-Length: 0\r\n\r\n");
    }
}

static void release_client(struct client *client)
{
    struct http_server *server = client->server;
    pthread_mutex_lock(&server->mutex);
    close(client->fd);
    client->fd = -1;
    server->active_clients--;
    pthread_cond_broadcast(&server->changed);
    pthread_mutex_unlock(&server->mutex);
}

static void *serve_client(void *opaque)
{
    struct client *client = opaque;
    const struct timeval timeout = { .tv_sec = 3 };

    if (setsockopt(client->fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0)
        serve_request(client);
    release_client(client);
    return NULL;
}

static void add_client(struct http_server *server, int fd)
{
    struct client *client = NULL;
    pthread_mutex_lock(&server->mutex);
    if (!server->stopping) {
        for (unsigned i = 0; i < MAX_CLIENTS; i++) {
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
        static const char busy[] = "HTTP/1.0 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n";
        send(fd, busy, sizeof(busy) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
        close(fd);
        return;
    }

    pthread_t thread;
    if (pthread_create(&thread, NULL, serve_client, client) == 0)
        pthread_detach(thread);
    else
        release_client(client);
}

static void *accept_clients(void *opaque)
{
    struct http_server *server = opaque;
    struct pollfd listener = { .fd = server->listener, .events = POLLIN };

    for (;;) {
        pthread_mutex_lock(&server->mutex);
        bool stopping = server->stopping;
        pthread_mutex_unlock(&server->mutex);
        if (stopping)
            break;

        int ready = poll(&listener, 1, 250);
        if (ready <= 0)
            continue;
        int fd = accept4(server->listener, NULL, NULL, SOCK_CLOEXEC);
        if (fd >= 0)
            add_client(server, fd);
    }
    return NULL;
}

struct http_server *http_start(const char *address, unsigned port, const struct mkv_format *format)
{
    struct sockaddr_in local = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (inet_pton(AF_INET, address, &local.sin_addr) != 1) {
        errno = EINVAL;
        return NULL;
    }

    struct http_server *server = calloc(1, sizeof(*server));
    if (!server)
        return NULL;
    server->format = *format;
    server->listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (server->listener < 0)
        goto free_server;
    int reuse = 1;
    if (setsockopt(server->listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0 ||
        bind(server->listener, (struct sockaddr *)&local, sizeof(local)) < 0 ||
        listen(server->listener, MAX_CLIENTS) < 0)
        goto close_socket;

    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        server->clients[i].fd = -1;
        server->clients[i].server = server;
    }
    int error = pthread_mutex_init(&server->mutex, NULL);
    if (error)
        goto thread_error;
    error = pthread_cond_init(&server->changed, NULL);
    if (error)
        goto destroy_mutex;
    error = pthread_create(&server->accept_thread, NULL, accept_clients, server);
    if (!error)
        return server;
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

int http_publish(struct http_server *server, const void *jpeg, size_t length)
{
    pthread_mutex_lock(&server->mutex);
    int result = store_media(&server->video, jpeg, length, (uint64_t)now_ms());
    if (result == 0) {
        server->latest.video++;
        pthread_cond_broadcast(&server->changed);
    }
    pthread_mutex_unlock(&server->mutex);
    return result;
}

void http_publish_pcm(void *opaque, const void *pcm, size_t length)
{
    struct http_server *server = opaque;
    pthread_mutex_lock(&server->mutex);
    struct media *slot = &server->pcm[server->latest.audio % PCM_PERIODS];
    if (store_media(slot, pcm, length, (uint64_t)now_ms()) == 0) {
        server->latest.audio++;
        pthread_cond_broadcast(&server->changed);
    }
    pthread_mutex_unlock(&server->mutex);
}

void http_stop(struct http_server *server)
{
    pthread_mutex_lock(&server->mutex);
    server->stopping = true;
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        if (server->clients[i].fd >= 0)
            shutdown(server->clients[i].fd, SHUT_RDWR);
    }
    pthread_cond_broadcast(&server->changed);
    while (server->active_clients)
        pthread_cond_wait(&server->changed, &server->mutex);
    pthread_mutex_unlock(&server->mutex);
    pthread_join(server->accept_thread, NULL);
    close(server->listener);
    pthread_cond_destroy(&server->changed);
    pthread_mutex_destroy(&server->mutex);
    free(server->video.data);
    for (unsigned i = 0; i < PCM_PERIODS; i++)
        free(server->pcm[i].data);
    free(server);
}
