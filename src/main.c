#define _POSIX_C_SOURCE 200809L
#include <libusb.h>
#include <libuvc/libuvc.h>

#include "http.h"
#include "mkv.h"
#include "uac.h"

#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { MAX_JPEG_BYTES = 16 * 1024 * 1024, FRAME_TIMEOUT_SECONDS = 10 };
static volatile sig_atomic_t interrupted;

struct config {
    int vid, pid, width, height, fps;
    unsigned port, max_clients;
    const char *address;
    bool list, check, audio;
};

static void usage(FILE *out)
{
    fputs("Usage: uvc-mjpeg [options]\n"
          "  -d, --device VID:PID  USB IDs in hexadecimal (first UVC camera by default)\n"
          "  -l, --list            List cameras and their native MJPEG modes\n"
          "  -c, --check           Verify one JPEG and requested audio, then exit\n"
          "  -a, --audio           Capture the camera's UAC1 microphone and serve /av.mkv\n"
          "  -W, --width PIXELS    Frame width (default 640)\n"
          "  -H, --height PIXELS   Frame height (default 480)\n"
          "  -f, --fps FPS         Advertised frame rate (default 30)\n"
          "  -b, --bind IPV4       Listen address (default 127.0.0.1)\n"
          "  -p, --port PORT       Listen port (default 8080)\n"
          "  -n, --max-clients N   Concurrent HTTP connections (1-32, default 8)\n"
          "  -h, --help            Show this help\n"
          "\n"
          "HTTP endpoints: /, /stream.mjpg, /snapshot.jpg, /av.mkv (with --audio)\n", out);
}

static int positive_number(const char *text, int max)
{
    if (!isdigit((unsigned char)text[0]))
        return 0;
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno || *end || value <= 0 || value > max)
        return 0;
    return (int)value;
}

static bool parse_usb_id(const char *text, struct config *config)
{
    if (strlen(text) != 9 || text[4] != ':')
        return false;
    for (size_t i = 0; i < 9; i++) {
        if (i != 4 && !isxdigit((unsigned char)text[i]))
            return false;
    }
    config->vid = (int)strtoul(text, NULL, 16);
    config->pid = (int)strtoul(text + 5, NULL, 16);
    return config->vid && config->pid;
}

static int parse_args(int argc, char **argv, struct config *config)
{
    static const struct option options[] = {
        { "device", required_argument, NULL, 'd' },
        { "list", no_argument, NULL, 'l' },
        { "check", no_argument, NULL, 'c' },
        { "audio", no_argument, NULL, 'a' },
        { "width", required_argument, NULL, 'W' },
        { "height", required_argument, NULL, 'H' },
        { "fps", required_argument, NULL, 'f' },
        { "bind", required_argument, NULL, 'b' },
        { "port", required_argument, NULL, 'p' },
        { "max-clients", required_argument, NULL, 'n' },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };
    int option;
    while ((option = getopt_long(argc, argv, "d:lcaW:H:f:b:p:n:h", options, NULL)) != -1) {
        switch (option) {
        case 'd':
            if (!parse_usb_id(optarg, config))
                return -1;
            break;
        case 'l': config->list = true; break;
        case 'c': config->check = true; break;
        case 'a': config->audio = true; break;
        case 'b': config->address = optarg; break;
        case 'W':
            if (!(config->width = positive_number(optarg, 65535)))
                return -1;
            break;
        case 'H':
            if (!(config->height = positive_number(optarg, 65535)))
                return -1;
            break;
        case 'f':
            if (!(config->fps = positive_number(optarg, 1000)))
                return -1;
            break;
        case 'p':
            if (!(config->port = (unsigned)positive_number(optarg, 65535)))
                return -1;
            break;
        case 'n':
            if (!(config->max_clients = (unsigned)positive_number(optarg, HTTP_MAX_CLIENTS)))
                return -1;
            break;
        case 'h': return 1;
        default: return -1;
        }
    }
    return optind != argc || (config->list && config->check) ? -1 : 0;
}

static void print_modes(uvc_device_handle_t *camera, FILE *out)
{
    bool found = false;
    const uvc_format_desc_t *format = uvc_get_format_descs(camera);
    for (; format; format = format->next) {
        if (format->bDescriptorSubtype != UVC_VS_FORMAT_MJPEG)
            continue;
        for (const uvc_frame_desc_t *frame = format->frame_descs; frame; frame = frame->next) {
            found = true;
            fprintf(out, "  %ux%u", (unsigned)frame->wWidth, (unsigned)frame->wHeight);
            if (frame->intervals) {
                for (const uint32_t *interval = frame->intervals; *interval; interval++)
                    fprintf(out, " %u", (unsigned)(10000000 / *interval));
                fputs(" fps\n", out);
            } else if (frame->dwMinFrameInterval && frame->dwMaxFrameInterval) {
                fprintf(out, " %.2f-%.2f fps\n", 10000000.0 / frame->dwMaxFrameInterval,
                        10000000.0 / frame->dwMinFrameInterval);
            } else {
                fputc('\n', out);
            }
        }
    }
    if (!found)
        fputs("  No native MJPEG modes found\n", out);
}

static int list_devices(uvc_context_t *context, const struct config *config)
{
    uvc_device_t **devices;
    uvc_error_t error = uvc_get_device_list(context, &devices);
    if (error < 0) {
        uvc_perror(error, "Enumerating UVC cameras");
        return 1;
    }

    bool found = false;
    bool failed = false;
    for (uvc_device_t **next = devices; *next; next++) {
        uvc_device_descriptor_t *descriptor;
        if (uvc_get_device_descriptor(*next, &descriptor) < 0)
            continue;
        if (!config->vid || (descriptor->idVendor == config->vid && descriptor->idProduct == config->pid)) {
            found = true;
            printf("%04x:%04x  USB %03u/%03u  %s\n", (unsigned)descriptor->idVendor,
                   (unsigned)descriptor->idProduct, (unsigned)uvc_get_bus_number(*next),
                   (unsigned)uvc_get_device_address(*next),
                   descriptor->product ? descriptor->product : "UVC camera");
            uvc_device_handle_t *camera;
            error = uvc_open(*next, &camera);
            if (error < 0) {
                uvc_perror(error, "Opening camera to list modes");
                failed = true;
            } else {
                print_modes(camera, stdout);
                uvc_close(camera);
            }
        }
        uvc_free_device_descriptor(descriptor);
    }
    uvc_free_device_list(devices, 1);
    if (!found)
        fputs("No matching UVC camera found. Check /dev/bus/usb and USB permissions.\n", stderr);
    return !found || failed;
}

static void stop_on_signal(int signal_number)
{
    (void)signal_number;
    interrupted = 1;
}

static time_t monotonic_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static size_t jpeg_length(const uvc_frame_t *frame)
{
    if (!frame || frame->frame_format != UVC_FRAME_FORMAT_MJPEG || !frame->data ||
        frame->data_bytes < 4 || frame->data_bytes > MAX_JPEG_BYTES)
        return 0;
    const unsigned char *jpeg = frame->data;
    if (jpeg[0] != 0xff || jpeg[1] != 0xd8)
        return 0;
    size_t length = frame->data_bytes;
    while (length > 4 && jpeg[length - 1] == 0)
        length--;
    return jpeg[length - 2] == 0xff && jpeg[length - 1] == 0xd9 ? length : 0;
}

static struct usb_microphone *start_audio(uvc_device_handle_t *camera, struct mkv_format *format,
                                         struct http_audio *audio)
{
    struct usb_microphone *mic = mic_open(uvc_get_libusb_handle(camera), &format->rate,
                                          &format->channels);
    if (!mic)
        return NULL;
    if ((!audio || http_audio_setup(audio, format->rate, format->channels)) &&
        mic_start(mic, audio ? http_publish_pcm : NULL, audio) == 0)
        return mic;
    mic_close(mic);
    return NULL;
}

static int capture(uvc_device_handle_t *camera, const struct config *config, struct http_capture *session)
{
    if (session && !http_capture_wanted(session))
        return 0;
    uvc_stream_ctrl_t ctrl = { 0 };
    uvc_error_t error = uvc_get_stream_ctrl_format_size(camera, &ctrl, UVC_FRAME_FORMAT_MJPEG,
                                                       config->width, config->height, config->fps);
    if (error < 0) {
        uvc_perror(error, "Negotiating native MJPEG mode");
        print_modes(camera, stderr);
        return 1;
    }
    if (!ctrl.dwFrameInterval || !ctrl.dwMaxVideoFrameSize ||
        ctrl.dwMaxVideoFrameSize > MAX_JPEG_BYTES || !ctrl.dwMaxPayloadTransferSize ||
        ctrl.dwMaxPayloadTransferSize > MAX_JPEG_BYTES) {
        fputs("Camera returned invalid stream buffer sizes or frame interval.\n", stderr);
        return 1;
    }

    uvc_stream_handle_t *stream;
    error = uvc_stream_open_ctrl(camera, &stream, &ctrl);
    if (error < 0) {
        uvc_perror(error, "Committing UVC stream");
        return 1;
    }
    int status = 1;
    struct usb_microphone *mic = NULL;
    struct http_audio audio = { .capture = session };
    struct mkv_format format = { .width = (unsigned)config->width, .height = (unsigned)config->height,
                                 .frame_interval = ctrl.dwFrameInterval };
    if (session && !http_capture_setup(session, &format))
        goto done;
    error = uvc_stream_start(stream, NULL, NULL, 0);
    if (error < 0) {
        uvc_perror(error, "Starting USB video transfers");
        goto done;
    }
    if (!session && config->audio) {
        mic = start_audio(camera, &format, NULL);
        if (!mic)
            goto done;
    }
    bool received_frame = false;
    time_t last_frame = monotonic_seconds();
    time_t last_audio = last_frame;
    uint64_t pcm_bytes = 0;
    while (!interrupted && (!session || http_capture_wanted(session))) {
        if (session && config->audio) {
            uint64_t requested = http_audio_requested(session);
            if (mic && requested != audio.generation) {
                mic_close(mic);
                mic = NULL;
            }
            if (!mic && requested) {
                audio.generation = requested;
                mic = start_audio(camera, &format, &audio);
                if (!mic)
                    http_audio_failed(&audio);
                last_audio = monotonic_seconds();
                pcm_bytes = 0;
            }
        }
        uvc_frame_t *frame = NULL;
        error = uvc_stream_get_frame(stream, &frame, 200000);
        if (error < 0 && error != UVC_ERROR_TIMEOUT) {
            uvc_perror(error, "Receiving USB video frame");
            break;
        }
        time_t now = monotonic_seconds();
        if (mic) {
            uint64_t bytes = mic_bytes(mic);
            if (bytes != pcm_bytes) {
                if (!pcm_bytes)
                    fprintf(stderr, "Received PCM S16LE, %u Hz, %u channel(s)\n",
                            format.rate, format.channels);
                pcm_bytes = bytes;
                last_audio = now;
            } else if (now - last_audio >= FRAME_TIMEOUT_SECONDS) {
                fputs("No USB PCM audio received for 10 seconds.\n", stderr);
                if (!session)
                    break;
                mic_close(mic);
                mic = NULL;
                http_audio_failed(&audio);
            }
        }
        size_t length = jpeg_length(frame);
        if (length) {
            last_frame = now;
            if (!received_frame) {
                fprintf(stderr, "Received JPEG %ux%u at %.2f fps (negotiated), %zu bytes\n",
                        (unsigned)frame->width, (unsigned)frame->height,
                        10000000.0 / ctrl.dwFrameInterval, length);
                received_frame = true;
            }
            if (session && http_publish(session, frame->data, length) < 0) {
                perror("Storing JPEG");
                break;
            }
        } else if (now - last_frame >= FRAME_TIMEOUT_SECONDS) {
            fputs("No complete JPEG received for 10 seconds.\n", stderr);
            break;
        }
        if (!session && received_frame && (!mic || pcm_bytes)) {
            status = 0;
            break;
        }
    }
done:
    if (mic)
        mic_close(mic);
    uvc_stream_close(stream);
    return status;
}

static int run_camera(const struct config *config, struct http_capture *session)
{
    uvc_context_t *context;
    uvc_error_t error = uvc_init(&context, NULL);
    if (error < 0) {
        uvc_perror(error, "Initializing USB");
        return 1;
    }
    int status = 1;
    if (config->list) {
        status = list_devices(context, config);
    } else {
        uvc_device_t *device;
        error = uvc_find_device(context, &device, config->vid, config->pid, NULL);
        if (error < 0) {
            uvc_perror(error, "Finding UVC camera (check /dev/bus/usb and USB permissions)");
        } else {
            uvc_device_handle_t *camera;
            error = uvc_open(device, &camera);
            if (error < 0) {
                uvc_perror(error, "Opening UVC camera");
            } else {
                status = capture(camera, config, session);
                uvc_close(camera);
            }
            uvc_unref_device(device);
        }
    }
    uvc_exit(context);
    return status;
}

static int run_server(const struct config *config)
{
    struct http_server *server = http_start(config->address, config->port, config->audio,
                                           config->max_clients);
    if (!server) {
        perror("Starting HTTP listener");
        return 1;
    }
    fprintf(stderr, "HTTP MJPEG on http://%s:%u/stream.mjpg (on demand)\n",
            config->address, config->port);
    if (config->audio)
        fprintf(stderr, "HTTP MJPEG + PCM on http://%s:%u/av.mkv\n", config->address, config->port);
    while (!interrupted) {
        struct http_capture session = { .server = server, .generation = http_wait_for_capture(server) };
        if (!session.generation || interrupted)
            break;
        if (http_capture_wanted(&session))
            run_camera(config, &session);
        http_capture_finished(&session);
    }
    http_stop(server);
    return 0;
}

int main(int argc, char **argv)
{
    struct config config = { .width = 640, .height = 480, .fps = 30, .port = 8080,
                             .address = "127.0.0.1", .max_clients = HTTP_DEFAULT_CLIENTS };
    int args = parse_args(argc, argv, &config);
    if (args) {
        if (args < 0)
            fputs("Invalid arguments.\n", stderr);
        usage(args > 0 ? stdout : stderr);
        return args > 0 ? 0 : 2;
    }

    struct sigaction action = { .sa_handler = stop_on_signal };
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    return config.list || config.check ? run_camera(&config, NULL) : run_server(&config);
}
