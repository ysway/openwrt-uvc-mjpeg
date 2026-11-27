#ifndef UVC_MJPEG_HTTP_H
#define UVC_MJPEG_HTTP_H

#include <stddef.h>

struct http_server;
struct mkv_format;

struct http_server *http_start(const char *address, unsigned port, const struct mkv_format *format);
int http_publish(struct http_server *server, const void *jpeg, size_t length);
void http_publish_pcm(void *server, const void *pcm, size_t length);
void http_stop(struct http_server *server);

#endif
