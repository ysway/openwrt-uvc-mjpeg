#ifndef UVC_MJPEG_MKV_H
#define UVC_MJPEG_MKV_H

#include <stddef.h>
#include <stdint.h>

enum { MKV_HEADER_SIZE = 512, MKV_BLOCK_HEADER_SIZE = 64 };

struct mkv_format {
    unsigned width, height;
    uint32_t frame_interval;
    unsigned rate, channels;
};

size_t mkv_header(unsigned char output[MKV_HEADER_SIZE], const struct mkv_format *format);
size_t mkv_block_header(unsigned char output[MKV_BLOCK_HEADER_SIZE], unsigned track,
                        uint64_t timestamp_ms, size_t payload);

#endif
