#include "uac.h"

#include <libusb.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TRANSFERS = 4, PACKETS = 16 };

struct audio_mode {
    int control, interface, alternate;
    uint8_t endpoint;
    unsigned rate, channels, packet_size;
    bool set_rate;
};

struct usb_microphone {
    struct libusb_device_handle *usb;
    struct audio_mode mode;
    bool detached_control, detached_stream, claimed, stopping;
    pthread_mutex_t mutex;
    pthread_cond_t done;
    unsigned pending;
    struct libusb_transfer *transfers[TRANSFERS];
    unsigned char *pcm;
    uint64_t bytes;
    pcm_callback callback;
    void *user;
};

static void read_audio_format(const struct libusb_interface_descriptor *alt, struct audio_mode *mode)
{
    bool pcm = false;
    const uint8_t *data = alt->extra;
    int length = alt->extra_length;
    while (length >= 3 && data[0] >= 3 && data[0] <= length) {
        if (data[1] == 0x24 && data[2] == 1 && data[0] >= 7)
            pcm = data[5] == 1 && data[6] == 0;
        if (data[1] == 0x24 && data[2] == 2 && data[0] >= 11 &&
            data[3] == 1 && data[4] >= 1 && data[4] <= 8 && data[5] == 2 && data[6] == 16) {
            unsigned rate = (unsigned)data[8] | (unsigned)data[9] << 8 | (unsigned)data[10] << 16;
            if (rate >= 8000 && rate <= 192000) {
                mode->rate = rate;
                mode->channels = data[4];
            }
        }
        length -= data[0];
        data += data[0];
    }
    if (!pcm)
        mode->rate = 0;
}

static bool find_endpoint(const struct libusb_interface_descriptor *alt, struct audio_mode *mode)
{
    for (unsigned i = 0; i < alt->bNumEndpoints; i++) {
        const struct libusb_endpoint_descriptor *ep = &alt->endpoint[i];
        if ((ep->bmAttributes & 0x33) != LIBUSB_TRANSFER_TYPE_ISOCHRONOUS ||
            !(ep->bEndpointAddress & LIBUSB_ENDPOINT_IN))
            continue;
        mode->packet_size = (ep->wMaxPacketSize & 0x7ffu) *
                            (1u + ((ep->wMaxPacketSize >> 11) & 3u));
        if (!mode->packet_size || mode->packet_size > 3072)
            continue;
        mode->endpoint = ep->bEndpointAddress;
        const uint8_t *data = ep->extra;
        int length = ep->extra_length;
        while (length >= 4 && data[0] >= 4 && data[0] <= length) {
            if (data[1] == 0x25 && data[2] == 1)
                mode->set_rate = (data[3] & 1) != 0;
            length -= data[0];
            data += data[0];
        }
        return true;
    }
    return false;
}

static int find_control(const struct libusb_config_descriptor *config, int streaming)
{
    for (unsigned i = 0; i < config->bNumInterfaces; i++) {
        const struct libusb_interface *interface = &config->interface[i];
        if (!interface->num_altsetting)
            continue;
        const struct libusb_interface_descriptor *alt = &interface->altsetting[0];
        if (alt->bInterfaceClass != LIBUSB_CLASS_AUDIO || alt->bInterfaceSubClass != 1 ||
            alt->bInterfaceProtocol != 0)
            continue;
        const uint8_t *data = alt->extra;
        int length = alt->extra_length;
        while (length >= 8 && data[0] >= 8 && data[0] <= length) {
            if (data[1] == 0x24 && data[2] == 1 && data[3] == 0 && data[4] == 1 &&
                data[7] <= data[0] - 8 && memchr(data + 8, streaming, data[7]))
                return alt->bInterfaceNumber;
            length -= data[0];
            data += data[0];
        }
    }
    return -1;
}

static int find_mode(struct libusb_device_handle *usb, struct audio_mode *mode)
{
    struct libusb_config_descriptor *config;
    int error = libusb_get_active_config_descriptor(libusb_get_device(usb), &config);
    if (error < 0)
        return error;
    error = LIBUSB_ERROR_NOT_FOUND;
    for (unsigned i = 0; i < config->bNumInterfaces && error < 0; i++) {
        const struct libusb_interface *interface = &config->interface[i];
        for (int j = 0; j < interface->num_altsetting; j++) {
            const struct libusb_interface_descriptor *alt = &interface->altsetting[j];
            if (alt->bInterfaceClass != LIBUSB_CLASS_AUDIO || alt->bInterfaceSubClass != 2 ||
                alt->bInterfaceProtocol != 0 || !alt->bAlternateSetting)
                continue;
            struct audio_mode candidate = {
                .interface = alt->bInterfaceNumber, .alternate = alt->bAlternateSetting,
                .control = find_control(config, alt->bInterfaceNumber)
            };
            read_audio_format(alt, &candidate);
            if (candidate.control >= 0 && candidate.rate && find_endpoint(alt, &candidate)) {
                *mode = candidate;
                error = 0;
                break;
            }
        }
    }
    libusb_free_config_descriptor(config);
    return error;
}

static int detach_driver(struct libusb_device_handle *usb, int interface, bool *detached)
{
    int active = libusb_kernel_driver_active(usb, interface);
    if (active <= 0)
        return active;
    int error = libusb_detach_kernel_driver(usb, interface);
    if (!error)
        *detached = true;
    return error;
}

static void restore_driver(struct libusb_device_handle *usb, int interface)
{
    if (libusb_kernel_driver_active(usb, interface) != 0)
        return;
    int error = libusb_attach_kernel_driver(usb, interface);
    if (error < 0 && error != LIBUSB_ERROR_NO_DEVICE)
        fprintf(stderr, "Restoring audio kernel driver on interface %d: %s\n",
                interface, libusb_error_name(error));
}

static void LIBUSB_CALL read_pcm(struct libusb_transfer *transfer)
{
    struct usb_microphone *mic = transfer->user_data;
    pthread_mutex_lock(&mic->mutex);
    if (!mic->stopping && transfer->status == LIBUSB_TRANSFER_COMPLETED) {
        size_t length = 0;
        for (int i = 0; i < transfer->num_iso_packets; i++) {
            const struct libusb_iso_packet_descriptor *packet = &transfer->iso_packet_desc[i];
            if (packet->status != LIBUSB_TRANSFER_COMPLETED || packet->actual_length > packet->length)
                continue;
            size_t bytes = packet->actual_length;
            bytes -= bytes % (mic->mode.channels * 2);
            if (bytes) {
                memcpy(mic->pcm + length, libusb_get_iso_packet_buffer_simple(transfer, (unsigned)i), bytes);
                length += bytes;
            }
        }
        if (length) {
            mic->bytes += length;
            if (mic->callback)
                mic->callback(mic->user, mic->pcm, length);
        }
    }

    bool retry = transfer->status == LIBUSB_TRANSFER_COMPLETED ||
                 transfer->status == LIBUSB_TRANSFER_TIMED_OUT;
    if (!mic->stopping && retry && libusb_submit_transfer(transfer) == 0) {
        pthread_mutex_unlock(&mic->mutex);
        return;
    }
    mic->pending--;
    pthread_cond_signal(&mic->done);
    pthread_mutex_unlock(&mic->mutex);
}

struct usb_microphone *mic_open(struct libusb_device_handle *usb, unsigned *rate, unsigned *channels)
{
    struct usb_microphone *mic = calloc(1, sizeof(*mic));
    if (!mic)
        return NULL;
    mic->usb = usb;
    if (pthread_mutex_init(&mic->mutex, NULL)) {
        free(mic);
        return NULL;
    }
    if (pthread_cond_init(&mic->done, NULL)) {
        pthread_mutex_destroy(&mic->mutex);
        free(mic);
        return NULL;
    }

    struct audio_mode *mode = &mic->mode;
    int error = find_mode(usb, mode);
    if (error < 0)
        goto failed;
    error = detach_driver(usb, mode->control, &mic->detached_control);
    if (error < 0)
        goto failed;
    error = detach_driver(usb, mode->interface, &mic->detached_stream);
    if (error < 0)
        goto failed;
    error = libusb_claim_interface(usb, mode->interface);
    if (error < 0)
        goto failed;
    mic->claimed = true;
    error = libusb_set_interface_alt_setting(usb, mode->interface, mode->alternate);
    if (error < 0)
        goto failed;
    if (mode->set_rate) {
        unsigned char frequency[] = { (uint8_t)mode->rate, (uint8_t)(mode->rate >> 8),
                                      (uint8_t)(mode->rate >> 16) };
        error = libusb_control_transfer(usb, 0x22, 0x01, 0x0100, mode->endpoint,
                                        frequency, sizeof(frequency), 1000);
        if (error != (int)sizeof(frequency)) {
            if (error >= 0)
                error = LIBUSB_ERROR_IO;
            goto failed;
        }
    }

    mic->pcm = malloc(mode->packet_size * PACKETS);
    if (!mic->pcm) {
        error = LIBUSB_ERROR_NO_MEM;
        goto failed;
    }
    for (unsigned i = 0; i < TRANSFERS; i++) {
        struct libusb_transfer *transfer = libusb_alloc_transfer(PACKETS);
        if (!transfer) {
            error = LIBUSB_ERROR_NO_MEM;
            goto failed;
        }
        mic->transfers[i] = transfer;
        unsigned size = mode->packet_size * PACKETS;
        unsigned char *buffer = malloc(size);
        if (!buffer) {
            error = LIBUSB_ERROR_NO_MEM;
            goto failed;
        }
        libusb_fill_iso_transfer(transfer, usb, mode->endpoint, buffer, (int)size,
                                 PACKETS, read_pcm, mic, 2000);
        libusb_set_iso_packet_lengths(transfer, mode->packet_size);
    }
    *rate = mode->rate;
    *channels = mode->channels;
    return mic;

failed:
    fprintf(stderr, "Opening UAC1 PCM microphone: %s\n", libusb_error_name(error));
    mic_close(mic);
    return NULL;
}

int mic_start(struct usb_microphone *mic, pcm_callback callback, void *user)
{
    mic->callback = callback;
    mic->user = user;

    int error = 0;
    pthread_mutex_lock(&mic->mutex);
    for (unsigned i = 0; i < TRANSFERS; i++) {
        error = libusb_submit_transfer(mic->transfers[i]);
        if (error < 0)
            break;
        mic->pending++;
    }
    pthread_mutex_unlock(&mic->mutex);
    if (error < 0)
        fprintf(stderr, "Starting USB audio transfers: %s\n", libusb_error_name(error));
    return error;
}

uint64_t mic_bytes(struct usb_microphone *mic)
{
    pthread_mutex_lock(&mic->mutex);
    uint64_t bytes = mic->bytes;
    pthread_mutex_unlock(&mic->mutex);
    return bytes;
}

void mic_close(struct usb_microphone *mic)
{
    pthread_mutex_lock(&mic->mutex);
    mic->stopping = true;
    if (mic->pending) {
        for (unsigned i = 0; i < TRANSFERS; i++)
            libusb_cancel_transfer(mic->transfers[i]);
        while (mic->pending)
            pthread_cond_wait(&mic->done, &mic->mutex);
    }
    pthread_mutex_unlock(&mic->mutex);

    for (unsigned i = 0; i < TRANSFERS; i++) {
        if (mic->transfers[i]) {
            free(mic->transfers[i]->buffer);
            libusb_free_transfer(mic->transfers[i]);
        }
    }
    if (mic->claimed) {
        libusb_set_interface_alt_setting(mic->usb, mic->mode.interface, 0);
        libusb_release_interface(mic->usb, mic->mode.interface);
    }
    if (mic->detached_control)
        restore_driver(mic->usb, mic->mode.control);
    if (mic->detached_stream)
        restore_driver(mic->usb, mic->mode.interface);
    pthread_cond_destroy(&mic->done);
    pthread_mutex_destroy(&mic->mutex);
    free(mic->pcm);
    free(mic);
}
