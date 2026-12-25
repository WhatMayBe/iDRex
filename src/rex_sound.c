#include "rex_sound.h"

#include "deh_str.h"
#include "doomtype.h"
#include "i_sound.h"
#include "m_config.h"
#include "w_wad.h"
#include "z_zone.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Upstream i_sound.h globals expected by s_sound.c and m_config.c.
 * Replacing upstream i_sound.o avoids its unused #include <SDL_mixer.h>
 * while keeping zero edits to third_party/doomgeneric and zero SDL deps.
 */
int snd_sfxdevice = SNDDEVICE_SB;
int snd_musicdevice = SNDDEVICE_NONE;
int snd_samplerate = REX_AUDIO_RATE;
int snd_cachesize = 64 * 1024 * 1024;
int snd_maxslicetime_ms = 20;
char *snd_musiccmd = "";

#define NUM_MIX_CHANNELS 16

typedef struct {
    int16_t *samples;     /* Mono signed 16-bit PCM resampled to 22,050 Hz. */
    uint32_t num_samples;
} decoded_sfx_t;

typedef struct {
    int active;
    decoded_sfx_t *sfx;
    uint32_t pos;
    int left_gain;        /* 0..256 fixed-point linear gain */
    int right_gain;       /* 0..256 fixed-point linear gain */
} mix_voice_t;

static int g_enabled = 0;
static int g_initialized = 0;
static int g_use_sfx_prefix = 1;
static _Atomic int g_stop_thread;

static pthread_t g_mixer_thread;
static int g_thread_running = 0;
static pthread_mutex_t g_mix_lock = PTHREAD_MUTEX_INITIALIZER;

static mix_voice_t g_voices[NUM_MIX_CHANNELS];
static rex_audio_pcm_cb g_sink_cb = NULL;
static void *g_sink_userdata = NULL;
static rex_sound_stats_t g_stats = {0, 0, 0};

static void compute_gains(int vol, int sep, int *left_gain, int *right_gain) {
    if (vol < 0) vol = 0;
    if (vol > 127) vol = 127;
    if (sep < 0) sep = 0;
    if (sep > 254) sep = 254;

    /* Classic linear-ish stereo pan matching Doom's 0..254 separation range. */
    int master = (vol * 256) / 127;
    int left_pan = 256 - ((sep * 256) / 254);
    int right_pan = (sep * 256) / 254;

    /* Slight headroom scaling so multiple simultaneous shots clip rarely. */
    *left_gain = (master * left_pan) / 512;
    *right_gain = (master * right_pan) / 512;
}

static decoded_sfx_t *decode_dmx_lump(sfxinfo_t *sfxinfo) {
    if (!sfxinfo || sfxinfo->lumpnum < 0) return NULL;
    if (sfxinfo->driver_data != NULL) {
        return (decoded_sfx_t *)sfxinfo->driver_data;
    }

    int lumplen = W_LumpLength(sfxinfo->lumpnum);
    if (lumplen < 8) return NULL;

    byte *data = (byte *)W_CacheLumpNum(sfxinfo->lumpnum, PU_STATIC);
    if (!data || data[0] != 0x03 || data[1] != 0x00) {
        return NULL;
    }

    uint32_t src_rate = (uint32_t)data[2] | ((uint32_t)data[3] << 8);
    uint32_t length = (uint32_t)data[4] |
                      ((uint32_t)data[5] << 8) |
                      ((uint32_t)data[6] << 16) |
                      ((uint32_t)data[7] << 24);

    if (src_rate == 0 || length > (uint32_t)(lumplen - 8) || length <= 48) {
        return NULL;
    }

    /* Match DMX / i_sdlsound.c: skip 16-byte leading and trailing padding. */
    const uint8_t *src = data + 24;
    uint32_t src_count = length - 32;

    uint32_t dst_count = (uint32_t)(((uint64_t)src_count * REX_AUDIO_RATE) / src_rate);
    if (dst_count == 0) return NULL;

    decoded_sfx_t *sfx = (decoded_sfx_t *)malloc(sizeof(*sfx));
    int16_t *pcm = (int16_t *)malloc((size_t)dst_count * sizeof(int16_t));
    if (!sfx || !pcm) {
        free(sfx);
        free(pcm);
        return NULL;
    }

    /* Resample unsigned 8-bit mono (center 128) -> signed 16-bit mono via linear interp. */
    for (uint32_t i = 0; i < dst_count; i++) {
        double src_pos = ((double)i * (double)src_rate) / (double)REX_AUDIO_RATE;
        uint32_t idx0 = (uint32_t)src_pos;
        if (idx0 >= src_count) idx0 = src_count - 1;
        uint32_t idx1 = (idx0 + 1 < src_count) ? (idx0 + 1) : idx0;
        double frac = src_pos - (double)idx0;

        double s0 = (double)((int)src[idx0] - 128) * 256.0;
        double s1 = (double)((int)src[idx1] - 128) * 256.0;
        double sample = s0 + (s1 - s0) * frac;
        if (sample > 32767.0) sample = 32767.0;
        if (sample < -32768.0) sample = -32768.0;
        pcm[i] = (int16_t)sample;
    }

    sfx->samples = pcm;
    sfx->num_samples = dst_count;
    sfxinfo->driver_data = sfx;
    return sfx;
}

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_until_ns(uint64_t target_ns) {
    for (;;) {
        uint64_t now = monotonic_ns();
        if (now >= target_ns) return;
        uint64_t diff = target_ns - now;
        struct timespec req;
        req.tv_sec = (time_t)(diff / 1000000000ULL);
        req.tv_nsec = (long)(diff % 1000000000ULL);
        if (nanosleep(&req, NULL) == 0 || errno != EINTR) return;
    }
}

static void *mixer_thread_main(void *arg) {
    (void)arg;
    const uint64_t period_ns = 20000000ULL; /* 20 ms = 441 frames @ 22,050 Hz */
    uint64_t next_ns = monotonic_ns() + period_ns;
    int16_t out_buf[REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS];

    while (!g_stop_thread) {
        sleep_until_ns(next_ns);
        next_ns += period_ns;

        /* Resync cleanly if the process was suspended/stalled. */
        uint64_t now = monotonic_ns();
        if (now > next_ns + period_ns * 4ULL) {
            next_ns = now + period_ns;
        }

        int32_t acc[REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS];
        memset(acc, 0, sizeof(acc));

        int active_count = 0;
        rex_audio_pcm_cb cb = NULL;
        void *cb_ud = NULL;

        pthread_mutex_lock(&g_mix_lock);
        for (int c = 0; c < NUM_MIX_CHANNELS; c++) {
            mix_voice_t *v = &g_voices[c];
            if (!v->active || !v->sfx) continue;

            active_count++;
            uint32_t pos = v->pos;
            uint32_t total = v->sfx->num_samples;
            const int16_t *src = v->sfx->samples;
            int lg = v->left_gain;
            int rg = v->right_gain;

            for (size_t i = 0; i < REX_AUDIO_CHUNK_FRAMES; i++) {
                if (pos >= total) {
                    v->active = 0;
                    break;
                }
                int32_t s = (int32_t)src[pos++];
                acc[i * 2]     += (s * lg) >> 8;
                acc[i * 2 + 1] += (s * rg) >> 8;
            }
            v->pos = pos;
        }

        int non_silent = 0;
        for (size_t i = 0; i < REX_AUDIO_CHUNK_FRAMES * REX_AUDIO_CHANNELS; i++) {
            /*
             * Gentle soft-clipping above ~75% full scale so 6-8 simultaneous
             * firefights compress smoothly instead of harshly crackling.
             */
            int32_t s = acc[i];
            int64_t mag = (s < 0) ? -(int64_t)s : (int64_t)s;
            if (mag > 24576) {
                int64_t excess = mag - 24576;
                int64_t shaped = 24576 + (excess * 8191) / (excess + 8191);
                s = (s < 0) ? -(int32_t)shaped : (int32_t)shaped;
            }
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            if (s != 0) non_silent = 1;
            out_buf[i] = (int16_t)s;
        }

        g_stats.active_voices = active_count;
        g_stats.chunks_mixed++;
        if (non_silent) g_stats.non_silent_chunks++;
        cb = g_sink_cb;
        cb_ud = g_sink_userdata;
        pthread_mutex_unlock(&g_mix_lock);

        if (cb) {
            cb(out_buf, REX_AUDIO_CHUNK_FRAMES, cb_ud);
        }
    }

    return NULL;
}

/* --------------------------------------------------------------------------
 * Public iDRex control API
 * -------------------------------------------------------------------------- */

void rex_sound_set_enabled(int enabled) {
    g_enabled = enabled ? 1 : 0;
}

void rex_sound_set_sink(rex_audio_pcm_cb cb, void *userdata) {
    pthread_mutex_lock(&g_mix_lock);
    g_sink_cb = cb;
    g_sink_userdata = userdata;
    pthread_mutex_unlock(&g_mix_lock);
}

rex_sound_stats_t rex_sound_get_stats(void) {
    rex_sound_stats_t snap;
    pthread_mutex_lock(&g_mix_lock);
    snap = g_stats;
    pthread_mutex_unlock(&g_mix_lock);
    return snap;
}

/* --------------------------------------------------------------------------
 * Doom i_sound.h interface
 * -------------------------------------------------------------------------- */

void I_InitSound(boolean use_sfx_prefix) {
    g_use_sfx_prefix = use_sfx_prefix ? 1 : 0;
    if (!g_enabled || g_initialized) return;

    pthread_mutex_lock(&g_mix_lock);
    memset(g_voices, 0, sizeof(g_voices));
    memset(&g_stats, 0, sizeof(g_stats));
    pthread_mutex_unlock(&g_mix_lock);

    g_stop_thread = 0;
    if (pthread_create(&g_mixer_thread, NULL, mixer_thread_main, NULL) == 0) {
        g_thread_running = 1;
        g_initialized = 1;
    } else {
        fprintf(stderr, "idrex: could not start the audio mixer\n");
    }
}

void I_ShutdownSound(void) {
    if (g_thread_running) {
        g_stop_thread = 1;
        pthread_join(g_mixer_thread, NULL);
        g_thread_running = 0;
    }
    pthread_mutex_lock(&g_mix_lock);
    memset(g_voices, 0, sizeof(g_voices));
    pthread_mutex_unlock(&g_mix_lock);
    g_initialized = 0;
}

int I_GetSfxLumpNum(sfxinfo_t *sfxinfo) {
    if (!sfxinfo) return -1;
    char namebuf[16];
    const char *base = DEH_String(sfxinfo->name);
    if (g_use_sfx_prefix) {
        snprintf(namebuf, sizeof(namebuf), "ds%s", base);
    } else {
        snprintf(namebuf, sizeof(namebuf), "%s", base);
    }
    return W_CheckNumForName(namebuf);
}

void I_UpdateSound(void) {
    /* Mixing happens on the drift-free 20 ms background thread. */
}

void I_UpdateSoundParams(int channel, int vol, int sep) {
    if (!g_initialized || channel < 0 || channel >= NUM_MIX_CHANNELS) return;
    int lg = 0, rg = 0;
    compute_gains(vol, sep, &lg, &rg);
    pthread_mutex_lock(&g_mix_lock);
    if (g_voices[channel].active) {
        g_voices[channel].left_gain = lg;
        g_voices[channel].right_gain = rg;
    }
    pthread_mutex_unlock(&g_mix_lock);
}

int I_StartSound(sfxinfo_t *sfxinfo, int channel, int vol, int sep) {
    if (!g_initialized || !sfxinfo || channel < 0 || channel >= NUM_MIX_CHANNELS) {
        return -1;
    }
    if (sfxinfo->lumpnum < 0) return -1;

    decoded_sfx_t *sfx = decode_dmx_lump(sfxinfo);
    if (!sfx) return -1;

    int lg = 0, rg = 0;
    compute_gains(vol, sep, &lg, &rg);

    pthread_mutex_lock(&g_mix_lock);
    g_voices[channel].active = 1;
    g_voices[channel].sfx = sfx;
    g_voices[channel].pos = 0;
    g_voices[channel].left_gain = lg;
    g_voices[channel].right_gain = rg;
    pthread_mutex_unlock(&g_mix_lock);

    return channel;
}

void I_StopSound(int channel) {
    if (!g_initialized || channel < 0 || channel >= NUM_MIX_CHANNELS) return;
    pthread_mutex_lock(&g_mix_lock);
    g_voices[channel].active = 0;
    pthread_mutex_unlock(&g_mix_lock);
}

boolean I_SoundIsPlaying(int channel) {
    if (!g_initialized || channel < 0 || channel >= NUM_MIX_CHANNELS) return false;
    pthread_mutex_lock(&g_mix_lock);
    int playing = g_voices[channel].active;
    pthread_mutex_unlock(&g_mix_lock);
    return playing ? true : false;
}

void I_PrecacheSounds(sfxinfo_t *sounds, int num_sounds) {
    if (!g_enabled || !sounds) return;
    for (int i = 0; i < num_sounds; i++) {
        if (sounds[i].lumpnum >= 0) {
            (void)decode_dmx_lump(&sounds[i]);
        }
    }
}

/* This backend only supports effects, regardless of the engine config. */
void I_InitMusic(void) { snd_musicdevice = SNDDEVICE_NONE; }
void I_ShutdownMusic(void) {}
void I_SetMusicVolume(int volume) { (void)volume; }
void I_PauseSong(void) {}
void I_ResumeSong(void) {}
void *I_RegisterSong(void *data, int len) { (void)data; (void)len; return NULL; }
void I_UnRegisterSong(void *handle) { (void)handle; }
void I_PlaySong(void *handle, boolean looping) { (void)handle; (void)looping; }
void I_StopSong(void) {}
boolean I_MusicIsPlaying(void) { return false; }

void I_BindSoundVariables(void) {
    M_BindVariable("snd_musicdevice",     &snd_musicdevice);
    M_BindVariable("snd_sfxdevice",       &snd_sfxdevice);
    M_BindVariable("snd_maxslicetime_ms", &snd_maxslicetime_ms);
    M_BindVariable("snd_musiccmd",        &snd_musiccmd);
    M_BindVariable("snd_samplerate",      &snd_samplerate);
    M_BindVariable("snd_cachesize",       &snd_cachesize);
}
