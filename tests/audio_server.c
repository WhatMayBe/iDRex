/* Run the real loopback listeners on silent fixtures until the parent closes
 * stdin. Exercise failed binding, shutdown, and restart in the same process. */
#include "rex_audio_srv.h"
#include "rex_sound.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { fprintf(stderr, "server check failed: %s\n", #test); return 1; } \
} while (0)

int main(int argc, char **argv) {
    CHECK(argc == 3);
    rex_audio_srv_config_t cfg = {.pcm_port = atoi(argv[1]), .ws_port = atoi(argv[2])};
    rex_audio_srv_config_t clash = {.pcm_port = cfg.pcm_port, .ws_port = cfg.pcm_port};
    CHECK(rex_audio_srv_start(&clash) == -1);
    CHECK(rex_audio_srv_get_stats().pcm_port == 0);
    CHECK(rex_audio_srv_start(&cfg) == 0);
    CHECK(rex_audio_srv_start(&cfg) == -1);
    rex_audio_srv_stop();
    CHECK(rex_audio_srv_start(&cfg) == 0);
    puts("ready");
    fflush(stdout);
    struct pollfd parent = {.fd = STDIN_FILENO, .events = POLLIN};
    const int16_t silence[REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS] = {0};
    while (poll(&parent, 1, 20) == 0) {
        rex_audio_srv_push_pcm(silence, REX_AUDIO_CHUNK_FRAMES, NULL);
    }
    rex_audio_srv_stop();
    rex_audio_srv_stop();
    CHECK(rex_audio_srv_get_stats().ws_port == 0);
    return 0;
}
