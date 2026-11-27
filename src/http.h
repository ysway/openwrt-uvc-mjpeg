#ifndef UVC_MJPEG_HTTP_H
#define UVC_MJPEG_HTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct http_server;
struct mkv_format;

enum { HTTP_DEFAULT_CLIENTS = 8, HTTP_MAX_CLIENTS = 32 };

struct http_capture {
    struct http_server *server;
    uint64_t generation;
};

struct http_audio {
    const struct http_capture *capture;
    uint64_t generation;
};

struct http_server *http_start(const char *address, unsigned port, bool audio, unsigned max_clients);
uint64_t http_wait_for_capture(struct http_server *server);
bool http_capture_wanted(const struct http_capture *capture);
bool http_capture_setup(const struct http_capture *capture, const struct mkv_format *format);
void http_capture_finished(const struct http_capture *capture);
int http_publish(const struct http_capture *capture, const void *jpeg, size_t length);
uint64_t http_audio_requested(const struct http_capture *capture);
bool http_audio_setup(const struct http_audio *audio, unsigned rate, unsigned channels);
void http_audio_failed(const struct http_audio *audio);
void http_publish_pcm(void *audio, const void *pcm, size_t length);
void http_stop(struct http_server *server);

#endif
