#ifndef REX_AUDIO_SRV_H
#define REX_AUDIO_SRV_H

#include <stddef.h>
#include <stdint.h>

#define REX_AUDIO_AUTO_PCM_PORT   (-1)
#define REX_AUDIO_DEFAULT_PCM_PORT 1993
#define REX_AUDIO_DEFAULT_WS_PORT  1994

typedef struct {
    int pcm_port;       /* Raw PCM port, 0 to disable, or REX_AUDIO_AUTO_PCM_PORT. */
    int ws_port;        /* HTTP + WebSocket AudioWorklet listener (0 disables). */
    int allow_ws_fallback; /* Use a free port if the implicit browser port is busy. */
} rex_audio_srv_config_t;

typedef struct {
    int pcm_port;       /* Actual bound TCP PCM port (0 if disabled). */
    int ws_port;        /* Actual bound HTTP/WS port (0 if disabled). */
    int pcm_clients;
    int ws_clients;
    uint64_t chunks_sent;
    uint64_t client_drops;
} rex_audio_srv_stats_t;

/*
 * Bind both requested loopback listeners independently. Return 0 when at
 * least one is listening, -1 on failure. Check stats for actual ports.
 */
int rex_audio_srv_start(const rex_audio_srv_config_t *cfg);

/* Stop all listeners, disconnect clients, and join the accept thread. */
void rex_audio_srv_stop(void);

/*
 * Broadcast one mixed PCM chunk (REX_AUDIO_CHUNK_FRAMES stereo int16_t) to all
 * connected raw TCP and WebSocket clients without blocking the mixer thread.
 */
void rex_audio_srv_push_pcm(const int16_t *pcm_frames, size_t num_frames, void *userdata);

/* Return current bound ports, client counts, and send/drop counters. */
rex_audio_srv_stats_t rex_audio_srv_get_stats(void);

#endif /* REX_AUDIO_SRV_H */
