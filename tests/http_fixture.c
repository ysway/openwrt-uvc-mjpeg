#define _POSIX_C_SOURCE 200809L
#include "http.h"
#include "mkv.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static volatile sig_atomic_t stopping;

static void finish(int signal_number)
{
    (void)signal_number;
    stopping = 1;
}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    signal(SIGTERM, finish);
    struct http_server *server = http_start("127.0.0.1", (unsigned)atoi(argv[1]), true, 3);
    if (!server)
        return 1;

    static unsigned char jpeg[256 * 1024] = {
        [0] = 0xff, [1] = 0xd8, [sizeof(jpeg) - 2] = 0xff, [sizeof(jpeg) - 1] = 0xd9,
    };
    static const unsigned char pcm[1024] = { 1 };
    const struct mkv_format format = {
        .width = 2560, .height = 1440, .frame_interval = 333333,
    };
    const struct timespec frame_period = { .tv_nsec = 33000000 };
    unsigned sessions = 0;
    unsigned audio_sessions = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    puts("ready");
    while (!stopping) {
        struct http_capture capture = { .server = server, .generation = http_wait_for_capture(server) };
        if (!capture.generation || stopping)
            break;
        printf("start %u\n", ++sessions);
        if (sessions == 5) {
            for (unsigned i = 0; i < 20 && http_capture_wanted(&capture); i++)
                nanosleep(&frame_period, NULL);
        }
        if (sessions > 1 && http_capture_setup(&capture, &format)) {
            struct http_audio audio = { .capture = &capture };
            bool mic = false;
            jpeg[2] = (unsigned char)sessions;
            while (!stopping && http_capture_wanted(&capture)) {
                uint64_t requested = http_audio_requested(&capture);
                if (mic && requested != audio.generation) {
                    mic = false;
                    puts("audio stop");
                }
                if (requested && requested != audio.generation) {
                    audio.generation = requested;
                    if (++audio_sessions == 1) {
                        puts("audio failed");
                        http_audio_failed(&audio);
                    } else if (http_audio_setup(&audio, 16000, 1)) {
                        mic = true;
                        puts("audio start");
                    }
                }
                if (http_publish(&capture, jpeg, sizeof(jpeg)) < 0)
                    break;
                if (mic)
                    http_publish_pcm(&audio, pcm, sizeof(pcm));
                nanosleep(&frame_period, NULL);
            }
        }
        http_capture_finished(&capture);
        printf("stop %u\n", sessions);
    }
    http_stop(server);
    return 0;
}
