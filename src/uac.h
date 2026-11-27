#ifndef UVC_MJPEG_UAC_H
#define UVC_MJPEG_UAC_H

#include <stddef.h>
#include <stdint.h>

struct libusb_device_handle;
struct usb_microphone;
typedef void (*pcm_callback)(void *user, const void *pcm, size_t length);

struct usb_microphone *mic_open(struct libusb_device_handle *usb, unsigned *rate,
                                unsigned *channels);
int mic_start(struct usb_microphone *mic, pcm_callback callback, void *user);
uint64_t mic_bytes(struct usb_microphone *mic);
void mic_close(struct usb_microphone *mic);

#endif
