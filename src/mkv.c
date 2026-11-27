#include "mkv.h"

#include <string.h>

struct buffer {
    unsigned char data[MKV_HEADER_SIZE];
    size_t used;
};

static unsigned width(uint64_t value)
{
    unsigned bytes = 1;
    while ((value >>= 8) != 0)
        bytes++;
    return bytes;
}

static void big_endian(struct buffer *out, uint64_t value, unsigned bytes)
{
    while (bytes)
        out->data[out->used++] = (unsigned char)(value >> (8 * --bytes));
}

static void element_header(struct buffer *out, uint32_t id, size_t size)
{
    big_endian(out, id, width(id));
    unsigned bytes = 1;
    while ((uint64_t)size >= (UINT64_C(1) << (7 * bytes)) - 1)
        bytes++;
    big_endian(out, (uint64_t)size | (UINT64_C(1) << (7 * bytes)), bytes);
}

static void binary(struct buffer *out, uint32_t id, const void *value, size_t size)
{
    element_header(out, id, size);
    memcpy(out->data + out->used, value, size);
    out->used += size;
}

static void integer(struct buffer *out, uint32_t id, uint64_t value)
{
    unsigned bytes = width(value);
    element_header(out, id, bytes);
    big_endian(out, value, bytes);
}

static void string(struct buffer *out, uint32_t id, const char *value)
{
    binary(out, id, value, strlen(value));
}

static void element(struct buffer *out, uint32_t id, const struct buffer *value)
{
    binary(out, id, value->data, value->used);
}

static void little_endian_32(unsigned char *out, unsigned value)
{
    for (unsigned i = 0; i < 4; i++)
        out[i] = (unsigned char)(value >> (8 * i));
}

static void video_track(struct buffer *tracks, const struct mkv_format *format)
{
    struct buffer track = {0}, video = {0};
    /* BITMAPINFOHEADER and the MJPG FourCC let older players identify the codec. */
    unsigned char bitmap[40] = {
        [0] = 40, [12] = 1, [14] = 24, [16] = 'M', [17] = 'J', [18] = 'P', [19] = 'G'
    };
    little_endian_32(bitmap + 4, format->width);
    little_endian_32(bitmap + 8, format->height);
    integer(&track, 0xd7, 1); /* TrackNumber */
    integer(&track, 0x73c5, 1); /* TrackUID */
    integer(&track, 0x83, 1); /* TrackType: video */
    integer(&track, 0x9c, 0); /* FlagLacing */
    integer(&track, 0x23e383, (uint64_t)format->frame_interval * 100);
    string(&track, 0x86, "V_MS/VFW/FOURCC");
    binary(&track, 0x63a2, bitmap, sizeof(bitmap));
    integer(&video, 0xb0, format->width);
    integer(&video, 0xba, format->height);
    element(&track, 0xe0, &video);
    element(tracks, 0xae, &track);
}

static void audio_track(struct buffer *tracks, const struct mkv_format *format)
{
    struct buffer track = {0}, audio = {0};
    double rate = format->rate;
    uint64_t rate_bits;
    memcpy(&rate_bits, &rate, sizeof(rate_bits));
    integer(&track, 0xd7, 2);
    integer(&track, 0x73c5, 2);
    integer(&track, 0x83, 2); /* TrackType: audio */
    integer(&track, 0x9c, 0);
    string(&track, 0x86, "A_PCM/INT/LIT");
    element_header(&audio, 0xb5, 8); /* SamplingFrequency */
    big_endian(&audio, rate_bits, 8);
    integer(&audio, 0x9f, format->channels);
    integer(&audio, 0x6264, 16);
    element(&track, 0xe1, &audio);
    element(tracks, 0xae, &track);
}

size_t mkv_header(unsigned char output[MKV_HEADER_SIZE], const struct mkv_format *format)
{
    struct buffer out = {0}, ebml = {0}, info = {0}, tracks = {0};
    integer(&ebml, 0x4286, 1); /* EBMLVersion */
    integer(&ebml, 0x42f7, 1); /* EBMLReadVersion */
    integer(&ebml, 0x42f2, 4); /* EBMLMaxIDLength */
    integer(&ebml, 0x42f3, 8); /* EBMLMaxSizeLength */
    string(&ebml, 0x4282, "matroska");
    integer(&ebml, 0x4287, 4); /* DocTypeVersion */
    integer(&ebml, 0x4285, 2); /* DocTypeReadVersion */
    element(&out, 0x1a45dfa3, &ebml);

    big_endian(&out, 0x18538067, 4);
    big_endian(&out, 0x01ffffffffffffff, 8); /* Live Segment with unknown size. */
    integer(&info, 0x2ad7b1, 1000000); /* TimestampScale: one millisecond. */
    string(&info, 0x4d80, "uvc-mjpeg");
    string(&info, 0x5741, "uvc-mjpeg");
    element(&out, 0x1549a966, &info);
    video_track(&tracks, format);
    audio_track(&tracks, format);
    element(&out, 0x1654ae6b, &tracks);
    memcpy(output, out.data, out.used);
    return out.used;
}

size_t mkv_block_header(unsigned char output[MKV_BLOCK_HEADER_SIZE], unsigned track,
                        uint64_t timestamp_ms, size_t payload)
{
    struct buffer out = {0}, cluster = {0}, block = {0};
    integer(&cluster, 0xe7, timestamp_ms);
    element_header(&block, 0xa3, payload + 4); /* SimpleBlock */
    big_endian(&block, 0x80u | track, 1);
    big_endian(&block, 0x000080, 3); /* Relative timestamp zero and independent frame. */
    element_header(&out, 0x1f43b675, cluster.used + block.used + payload);
    memcpy(out.data + out.used, cluster.data, cluster.used);
    out.used += cluster.used;
    memcpy(out.data + out.used, block.data, block.used);
    out.used += block.used;
    memcpy(output, out.data, out.used);
    return out.used;
}
