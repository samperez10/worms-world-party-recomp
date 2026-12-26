#include "wwp_runtime.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MINIAUDIO_IMPLEMENTATION
#ifndef WWP_ENABLE_MINIAUDIO
#define MA_NO_DEVICE_IO
#endif
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#include "miniaudio.h"

// ---------------- DirectSound 7 + WinMM mmio* + miniaudio Software Mixer ----------------

#define WWP_DS_MAX_BUFFERS 512
#define WWP_MMIO_MAX_FILES 64
#define WWP_MIX_RATE       44100u

// COM method VAs inside WWP_COM_DSOUND_BASE..WWP_COM_DSOUND_LIMIT:
// IDirectSound methods:       WWP_COM_DSOUND_BASE + 0*4  .. WWP_COM_DSOUND_BASE + 10*4
// IDirectSoundBuffer methods: WWP_COM_DSOUND_BASE + 32*4 .. WWP_COM_DSOUND_BASE + 52*4
#define DS_VT_OFF   0u
#define DSB_VT_OFF  32u

typedef struct {
    bool used;
    uint32_t obj_va;        // guest pointer to { vtbl_va, slot_index }
    uint32_t data_va;       // guest heap buffer for Lock/Unlock
    uint32_t data_size;
    bool owns_data;         // false for DuplicateSoundBuffer sharing parent data
    bool is_primary;
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t bits_per_sample;
    uint32_t freq;
    int32_t volume_mb;      // millibels: 0 = full, -10000 = silent
    int32_t pan_mb;         // -10000 = left, 0 = center, +10000 = right
    float gain_l;           // cached linear left gain (avoids pow() in audio callback)
    float gain_r;           // cached linear right gain
    bool playing;
    bool looping;
    double play_frame;      // fractional sample frame index in source buffer
    int32_t refcount;
} WWPDsBuffer;

typedef struct {
    bool used;
    FILE* fp;
    // Virtual WAV buffer when decoding lossless .flac / .mp3 transparently
    uint8_t* mem_buf;
    size_t mem_size;
    size_t mem_pos;
} WWPMmioFile;

typedef struct {
    pthread_mutex_t lock;
    bool lock_init;
    uint32_t ds_vtbl_va;
    uint32_t dsb_vtbl_va;
    uint32_t ds_obj_va;
    WWPDsBuffer bufs[WWP_DS_MAX_BUFFERS];
    int max_slot;
    WWPMmioFile mmio[WWP_MMIO_MAX_FILES];
    uint64_t mixed_frames;
    uint64_t active_play_calls;
    uint32_t mix_rate;
#ifdef WWP_ENABLE_MINIAUDIO
    ma_device device;
    bool device_started;
#endif
} WWPAudioState;

static WWPAudioState* ensure_audio(WWPProcess* p) {
    if (p->audio_state) return (WWPAudioState*)p->audio_state;
    WWPAudioState* st = (WWPAudioState*)calloc(1, sizeof(WWPAudioState));
    pthread_mutex_init(&st->lock, NULL);
    st->lock_init = true;
    st->mix_rate = WWP_MIX_RATE;
    p->audio_state = st;
    return st;
}

#ifdef WWP_ENABLE_MINIAUDIO
static void wwp_ma_callback(ma_device* dev, void* output, const void* input, ma_uint32 frame_count) {
    (void)input;
    WWPProcess* p = (WWPProcess*)dev->pUserData;
    wwp_audio_mix_frames(p, (float*)output, (uint32_t)frame_count);
}
#endif

static void start_audio_device_if_needed(WWPProcess* p, WWPAudioState* st) {
#ifdef WWP_ENABLE_MINIAUDIO
    if (st->device_started) return;
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.dataCallback = wwp_ma_callback;
    cfg.pUserData = p;
#ifdef WWP_ANDROID_APP
    // Open at native hardware sample rate (0 -> typically 48 kHz) + Game usage + Low Latency
    // so Android AudioFlinger grants true AAudio FastTrack (~10-20 ms) instead of ~120 ms resampled output.
    cfg.sampleRate = 0;
    cfg.aaudio.usage = ma_aaudio_usage_game;
    cfg.performanceProfile = ma_performance_profile_low_latency;
    cfg.periodSizeInMilliseconds = 10;
    cfg.periods = 2;
    ma_result rc = ma_device_init(NULL, &cfg, &st->device);
    if (rc != MA_SUCCESS) {
        cfg.periodSizeInMilliseconds = 0;
        cfg.periods = 0;
        rc = ma_device_init(NULL, &cfg, &st->device);
    }
    if (rc != MA_SUCCESS) {
        cfg.performanceProfile = ma_performance_profile_conservative;
        cfg.sampleRate = WWP_MIX_RATE;
        rc = ma_device_init(NULL, &cfg, &st->device);
    }
    if (rc == MA_SUCCESS) {
#else
    cfg.sampleRate = WWP_MIX_RATE;
    if (ma_device_init(NULL, &cfg, &st->device) == MA_SUCCESS) {
#endif
        st->mix_rate = st->device.sampleRate ? st->device.sampleRate : WWP_MIX_RATE;
        if (ma_device_start(&st->device) == MA_SUCCESS) {
            st->device_started = true;
        } else {
            ma_device_uninit(&st->device);
        }
    }
#else
    (void)p; (void)st;
#endif
}

void wwp_audio_destroy(WWPProcess* p) {
    WWPAudioState* st = (WWPAudioState*)p->audio_state;
    if (!st) return;
#ifdef WWP_ENABLE_MINIAUDIO
    if (st->device_started) {
        ma_device_uninit(&st->device);
        st->device_started = false;
    }
#endif
    for (int i = 0; i < WWP_MMIO_MAX_FILES; i++) {
        if (st->mmio[i].fp) fclose(st->mmio[i].fp);
        free(st->mmio[i].mem_buf);
    }
    if (st->lock_init) pthread_mutex_destroy(&st->lock);
    free(st);
    p->audio_state = NULL;
}

static inline float read_sample_mono_or_ch(const uint8_t* data, uint32_t frame, uint32_t ch, uint32_t nch, uint32_t bps) {
    if (bps == 16) {
        const uint8_t* ptr = data + ((size_t)frame * nch + ch) * 2u;
        int16_t s = (int16_t)((uint16_t)ptr[0] | ((uint16_t)ptr[1] << 8));
        return (float)s / 32768.0f;
    } else {
        uint8_t u = data[(size_t)frame * nch + ch];
        return ((float)u - 128.0f) / 128.0f;
    }
}

static void update_dsb_gains(WWPDsBuffer* b) {
    float vol = (b->volume_mb <= -9900) ? 0.0f : (float)pow(10.0, (double)b->volume_mb / 2000.0);
    float gl = vol, gr = vol;
    if (b->pan_mb > 0) gl *= (float)pow(10.0, -(double)b->pan_mb / 2000.0);
    else if (b->pan_mb < 0) gr *= (float)pow(10.0, (double)b->pan_mb / 2000.0);
    b->gain_l = gl;
    b->gain_r = gr;
}

void wwp_audio_mix_frames(WWPProcess* p, float* out_stereo, uint32_t frame_count) {
    memset(out_stereo, 0, (size_t)frame_count * 2u * sizeof(float));
    WWPAudioState* st = (WWPAudioState*)p->audio_state;
    if (!st || p->audio_muted || p->audio_paused) return;

    pthread_mutex_lock(&st->lock);
    const uint8_t* mem = p->cpu.mem;
    int limit = st->max_slot;
    if (limit > WWP_DS_MAX_BUFFERS) limit = WWP_DS_MAX_BUFFERS;
    for (int i = 0; i < limit; i++) {
        WWPDsBuffer* b = &st->bufs[i];
        if (!b->used || !b->playing || b->is_primary || !b->data_va || b->data_size == 0) continue;
        uint32_t nch = b->channels ? b->channels : 1u;
        uint32_t bps = (b->bits_per_sample == 8) ? 8u : 16u;
        uint32_t frame_bytes = nch * (bps / 8u);
        uint32_t total_frames = b->data_size / frame_bytes;
        if (total_frames == 0) continue;

        double mix_rate = (double)(st->mix_rate ? st->mix_rate : WWP_MIX_RATE);
        double step = (double)(b->freq ? b->freq : (b->sample_rate ? b->sample_rate : 22050u)) / mix_rate;
        float gl = b->gain_l, gr = b->gain_r;
        if (gl == 0.0f && gr == 0.0f) {
            b->play_frame += step * (double)frame_count;
            if ((uint32_t)b->play_frame >= total_frames) {
                if (b->looping) b->play_frame = fmod(b->play_frame, (double)total_frames);
                else { b->playing = false; b->play_frame = 0.0; }
            }
            continue;
        }

        const uint8_t* data = mem + b->data_va;
        for (uint32_t f = 0; f < frame_count; f++) {
            uint32_t f0 = (uint32_t)b->play_frame;
            if (f0 >= total_frames) {
                if (b->looping) {
                    b->play_frame = fmod(b->play_frame, (double)total_frames);
                    f0 = (uint32_t)b->play_frame;
                } else {
                    b->playing = false;
                    b->play_frame = 0.0;
                    break;
                }
            }
            uint32_t f1 = f0 + 1u;
            if (f1 >= total_frames) f1 = b->looping ? 0u : f0;
            float frac = (float)(b->play_frame - (double)f0);
            float sl, sr;
            if (bps == 16u) {
                const int16_t* s16 = (const int16_t*)data;
                if (nch > 1u) {
                    float l0 = (float)s16[f0 * 2u] * (1.0f / 32768.0f);
                    float l1 = (float)s16[f1 * 2u] * (1.0f / 32768.0f);
                    float r0 = (float)s16[f0 * 2u + 1u] * (1.0f / 32768.0f);
                    float r1 = (float)s16[f1 * 2u + 1u] * (1.0f / 32768.0f);
                    sl = l0 + (l1 - l0) * frac;
                    sr = r0 + (r1 - r0) * frac;
                } else {
                    float l0 = (float)s16[f0] * (1.0f / 32768.0f);
                    float l1 = (float)s16[f1] * (1.0f / 32768.0f);
                    sl = sr = l0 + (l1 - l0) * frac;
                }
            } else {
                sl = read_sample_mono_or_ch(data, f0, 0, nch, 8u) * (1.0f - frac)
                   + read_sample_mono_or_ch(data, f1, 0, nch, 8u) * frac;
                sr = (nch > 1u)
                   ? (read_sample_mono_or_ch(data, f0, 1, nch, 8u) * (1.0f - frac)
                      + read_sample_mono_or_ch(data, f1, 1, nch, 8u) * frac)
                   : sl;
            }
            out_stereo[f * 2u + 0u] += sl * gl;
            out_stereo[f * 2u + 1u] += sr * gr;
            b->play_frame += step;
        }
    }
    st->mixed_frames += frame_count;
    pthread_mutex_unlock(&st->lock);

    // Gentle soft-clipping to prevent digital harshness during big explosions
    for (uint32_t i = 0; i < frame_count * 2u; i++) {
        float x = out_stereo[i];
        if (x > 1.0f) out_stereo[i] = 1.0f;
        else if (x < -1.0f) out_stereo[i] = -1.0f;
    }
}

static WWPDsBuffer* get_dsb(WWPProcess* p, uint32_t this_va) {
    WWPAudioState* st = (WWPAudioState*)p->audio_state;
    if (!st || !this_va) return NULL;
    uint32_t slot = mem_rd32(p->cpu.mem, this_va + 4u);
    if (slot >= WWP_DS_MAX_BUFFERS || !st->bufs[slot].used) return NULL;
    return &st->bufs[slot];
}

static int alloc_dsb(WWPProcess* p, WWPAudioState* st) {
    for (int i = 0; i < WWP_DS_MAX_BUFFERS; i++) {
        if (!st->bufs[i].used) {
            memset(&st->bufs[i], 0, sizeof(WWPDsBuffer));
            st->bufs[i].used = true;
            st->bufs[i].refcount = 1;
            st->bufs[i].channels = 2;
            st->bufs[i].sample_rate = 22050;
            st->bufs[i].freq = 22050;
            st->bufs[i].bits_per_sample = 16;
            st->bufs[i].gain_l = 1.0f;
            st->bufs[i].gain_r = 1.0f;
            st->bufs[i].obj_va = wwp_heap_alloc(p, 8, false);
            mem_wr32(p->cpu.mem, st->bufs[i].obj_va + 0u, st->dsb_vtbl_va);
            mem_wr32(p->cpu.mem, st->bufs[i].obj_va + 4u, (uint32_t)i);
            if (i + 1 > st->max_slot) st->max_slot = i + 1;
            return i;
        }
    }
    return -1;
}

bool wwp_dsound_com_call(WWPProcess* p, uint32_t va) {
    CpuContext* c = &p->cpu;
    WWPAudioState* st = ensure_audio(p);
    uint32_t idx = (va - WWP_COM_DSOUND_BASE) / 4u;

    // IDirectSound methods (0..10)
    if (idx < 32u) {
        switch (idx) {
        case 0: { // QueryInterface
            uint32_t ppv = wwp_arg(c, 2);
            if (ppv) mem_wr32(c->mem, ppv, wwp_arg(c, 0));
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 1: wwp_ret(c, 1, 2u); return true; // AddRef
        case 2: wwp_ret(c, 1, 1u); return true; // Release
        case 3: { // CreateSoundBuffer(this, pcDSBufferDesc, ppDSBuffer, pUnkOuter)
            uint32_t desc_va = wwp_arg(c, 1), pp_out = wwp_arg(c, 2);
            uint32_t flags = desc_va ? mem_rd32(c->mem, desc_va + 4u) : 0u;
            uint32_t buf_bytes = desc_va ? mem_rd32(c->mem, desc_va + 8u) : 0u;
            uint32_t wfx_va = desc_va ? mem_rd32(c->mem, desc_va + 16u) : 0u;
            pthread_mutex_lock(&st->lock);
            int slot = alloc_dsb(p, st);
            if (slot < 0) {
                pthread_mutex_unlock(&st->lock);
                wwp_ret(c, 4, 0x8007000eu);
                return true;
            }
            WWPDsBuffer* b = &st->bufs[slot];
            b->is_primary = ((flags & 1u) != 0u); // DSBCAPS_PRIMARYBUFFER
            if (wfx_va) {
                b->channels = mem_rd16(c->mem, wfx_va + 2u);
                b->sample_rate = mem_rd32(c->mem, wfx_va + 4u);
                b->bits_per_sample = mem_rd16(c->mem, wfx_va + 14u);
                b->freq = b->sample_rate;
            }
            if (!b->is_primary) {
                if (buf_bytes == 0) buf_bytes = 4096u;
                b->data_va = wwp_heap_alloc(p, buf_bytes, true);
                b->data_size = buf_bytes;
                b->owns_data = true;
            }
            if (pp_out) mem_wr32(c->mem, pp_out, b->obj_va);
            pthread_mutex_unlock(&st->lock);
            wwp_ret(c, 4, 0u);
            return true;
        }
        case 4: { // GetCaps(this, pDSCaps)
            uint32_t caps = wwp_arg(c, 1);
            if (caps) {
                uint32_t sz = mem_rd32(c->mem, caps);
                if (sz > 4 && sz <= 128) memset(c->mem + caps + 4u, 0, sz - 4u);
                mem_wr32(c->mem, caps + 4u, 0x00000fffu); // flags: primary/secondary 8/16 stereo/mono
                mem_wr32(c->mem, caps + 8u, 100u);        // min secondary rate
                mem_wr32(c->mem, caps + 12u, 100000u);    // max secondary rate
                mem_wr32(c->mem, caps + 16u, 1u);         // primary buffers
                mem_wr32(c->mem, caps + 20u, 64u);        // max hw mixing all
                mem_wr32(c->mem, caps + 24u, 64u);
                mem_wr32(c->mem, caps + 28u, 64u);
            }
            wwp_ret(c, 2, 0u);
            return true;
        }
        case 5: { // DuplicateSoundBuffer(this, pOrig, ppDup)
            uint32_t orig_va = wwp_arg(c, 1), pp_out = wwp_arg(c, 2);
            pthread_mutex_lock(&st->lock);
            WWPDsBuffer* orig = get_dsb(p, orig_va);
            int slot = orig ? alloc_dsb(p, st) : -1;
            if (slot < 0) {
                pthread_mutex_unlock(&st->lock);
                wwp_ret(c, 3, 0x8007000eu);
                return true;
            }
            WWPDsBuffer* dup = &st->bufs[slot];
            dup->data_va = orig->data_va;
            dup->data_size = orig->data_size;
            dup->owns_data = false;
            dup->channels = orig->channels;
            dup->sample_rate = orig->sample_rate;
            dup->bits_per_sample = orig->bits_per_sample;
            dup->freq = orig->freq;
            dup->volume_mb = orig->volume_mb;
            dup->pan_mb = orig->pan_mb;
            dup->gain_l = orig->gain_l;
            dup->gain_r = orig->gain_r;
            if (pp_out) mem_wr32(c->mem, pp_out, dup->obj_va);
            pthread_mutex_unlock(&st->lock);
            wwp_ret(c, 3, 0u);
            return true;
        }
        case 6: wwp_ret(c, 3, 0u); return true; // SetCooperativeLevel
        case 7: wwp_ret(c, 1, 0u); return true; // Compact
        case 8: { uint32_t out = wwp_arg(c, 1); if (out) mem_wr32(c->mem, out, 6u); wwp_ret(c, 2, 0u); return true; } // GetSpeakerConfig (STEREO)
        case 9: wwp_ret(c, 2, 0u); return true; // SetSpeakerConfig
        case 10: wwp_ret(c, 2, 0u); return true; // Initialize
        default: return false;
        }
    }

    // IDirectSoundBuffer methods (32..52)
    uint32_t m = idx - DSB_VT_OFF;
    uint32_t this_va = wwp_arg(c, 0);
    switch (m) {
    case 0: { // QueryInterface
        uint32_t ppv = wwp_arg(c, 2);
        if (ppv) mem_wr32(c->mem, ppv, this_va);
        wwp_ret(c, 3, 0u);
        return true;
    }
    case 1: { // AddRef
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        uint32_t r = b ? (uint32_t)(++b->refcount) : 1u;
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 1, r);
        return true;
    }
    case 2: { // Release
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        uint32_t r = 0u;
        if (b) {
            r = (uint32_t)(--b->refcount);
            if (b->refcount <= 0) {
                b->playing = false;
                if (b->owns_data && b->data_va) wwp_heap_free(p, b->data_va);
                if (b->obj_va) wwp_heap_free(p, b->obj_va);
                b->used = false;
                r = 0u;
            }
        }
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 1, r);
        return true;
    }
    case 3: { // GetCaps
        uint32_t caps = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (caps && b) {
            mem_wr32(c->mem, caps + 4u, b->is_primary ? 1u : 0x000000e0u);
            mem_wr32(c->mem, caps + 8u, b->data_size);
        }
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 4: { // GetCurrentPosition(this, pdwPlay, pdwWrite)
        uint32_t pplay = wwp_arg(c, 1), pwrite = wwp_arg(c, 2);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        uint32_t pos = 0u, wpos = 0u;
        if (b && b->data_size > 0) {
            uint32_t fb = (b->channels ? b->channels : 1u) * (b->bits_per_sample == 8 ? 1u : 2u);
            pos = ((uint32_t)b->play_frame * fb) % b->data_size;
            wpos = (pos + 2048u) % b->data_size;
        }
        pthread_mutex_unlock(&st->lock);
        if (pplay) mem_wr32(c->mem, pplay, pos);
        if (pwrite) mem_wr32(c->mem, pwrite, wpos);
        wwp_ret(c, 3, 0u);
        return true;
    }
    case 5: { // GetFormat(this, pwfx, dwSizeAlloc, pdwWritten)
        uint32_t wfx = wwp_arg(c, 1), alloc = wwp_arg(c, 2), pwr = wwp_arg(c, 3);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (wfx && alloc >= 18u && b) {
            uint16_t ch = (uint16_t)(b->channels ? b->channels : 2u);
            uint32_t sr = b->sample_rate ? b->sample_rate : 22050u;
            uint16_t bps = (uint16_t)(b->bits_per_sample ? b->bits_per_sample : 16u);
            uint16_t ba = (uint16_t)(ch * (bps / 8u));
            mem_wr16(c->mem, wfx + 0u, 1u); // WAVE_FORMAT_PCM
            mem_wr16(c->mem, wfx + 2u, ch);
            mem_wr32(c->mem, wfx + 4u, sr);
            mem_wr32(c->mem, wfx + 8u, sr * ba);
            mem_wr16(c->mem, wfx + 12u, ba);
            mem_wr16(c->mem, wfx + 14u, bps);
            mem_wr16(c->mem, wfx + 16u, 0u);
        }
        pthread_mutex_unlock(&st->lock);
        if (pwr) mem_wr32(c->mem, pwr, 18u);
        wwp_ret(c, 4, 0u);
        return true;
    }
    case 6: { // GetVolume
        uint32_t out = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (out && b) mem_wr32(c->mem, out, (uint32_t)b->volume_mb);
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 7: { // GetPan
        uint32_t out = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (out && b) mem_wr32(c->mem, out, (uint32_t)b->pan_mb);
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 8: { // GetFrequency
        uint32_t out = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (out && b) mem_wr32(c->mem, out, b->freq);
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 9: { // GetStatus
        uint32_t out = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        uint32_t status = 0u;
        if (b && b->playing) status |= 1u | (b->looping ? 4u : 0u);
        pthread_mutex_unlock(&st->lock);
        if (out) mem_wr32(c->mem, out, status);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 10: wwp_ret(c, 3, 0u); return true; // Initialize
    case 11: { // Lock(this, dwOffset, dwBytes, pp1, pb1, pp2, pb2, dwFlags)
        uint32_t off = wwp_arg(c, 1), bytes = wwp_arg(c, 2);
        uint32_t pp1 = wwp_arg(c, 3), pb1 = wwp_arg(c, 4), pp2 = wwp_arg(c, 5), pb2 = wwp_arg(c, 6);
        uint32_t flags = wwp_arg(c, 7);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (!b || !b->data_va || !b->data_size) {
            pthread_mutex_unlock(&st->lock);
            wwp_ret(c, 8, 0x80070057u);
            return true;
        }
        if (flags & 2u) { off = 0; bytes = b->data_size; } // DSBLOCK_ENTIREBUFFER
        if (flags & 1u) { // DSBLOCK_FROMWRITECURSOR
            uint32_t fb = (b->channels ? b->channels : 1u) * (b->bits_per_sample == 8 ? 1u : 2u);
            off = (((uint32_t)b->play_frame * fb) + 2048u) % b->data_size;
        }
        off %= b->data_size;
        if (bytes > b->data_size) bytes = b->data_size;
        uint32_t n1 = b->data_size - off;
        if (n1 > bytes) n1 = bytes;
        uint32_t n2 = bytes - n1;
        if (pp1) mem_wr32(c->mem, pp1, b->data_va + off);
        if (pb1) mem_wr32(c->mem, pb1, n1);
        if (pp2) mem_wr32(c->mem, pp2, n2 ? b->data_va : 0u);
        if (pb2) mem_wr32(c->mem, pb2, n2);
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 8, 0u);
        return true;
    }
    case 12: { // Play(this, dwReserved1, dwPriority, dwFlags)
        uint32_t flags = wwp_arg(c, 3);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (b) {
            b->playing = true;
            b->looping = ((flags & 1u) != 0u);
            st->active_play_calls++;
        }
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 4, 0u);
        return true;
    }
    case 13: { // SetCurrentPosition
        uint32_t pos = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (b && b->data_size > 0) {
            uint32_t fb = (b->channels ? b->channels : 1u) * (b->bits_per_sample == 8 ? 1u : 2u);
            b->play_frame = (double)((pos % b->data_size) / fb);
        }
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 14: { // SetFormat
        uint32_t wfx = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (b && wfx) {
            b->channels = mem_rd16(c->mem, wfx + 2u);
            b->sample_rate = mem_rd32(c->mem, wfx + 4u);
            b->bits_per_sample = mem_rd16(c->mem, wfx + 14u);
            b->freq = b->sample_rate;
        }
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 15: { // SetVolume
        int32_t vol = (int32_t)wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (b) { b->volume_mb = vol; update_dsb_gains(b); }
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 16: { // SetPan
        int32_t pan = (int32_t)wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (b) { b->pan_mb = pan; update_dsb_gains(b); }
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 17: { // SetFrequency
        uint32_t freq = wwp_arg(c, 1);
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (b) b->freq = freq ? freq : b->sample_rate;
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 2, 0u);
        return true;
    }
    case 18: { // Stop
        pthread_mutex_lock(&st->lock);
        WWPDsBuffer* b = get_dsb(p, this_va);
        if (b) b->playing = false;
        pthread_mutex_unlock(&st->lock);
        wwp_ret(c, 1, 0u);
        return true;
    }
    case 19: wwp_ret(c, 5, 0u); return true; // Unlock
    case 20: wwp_ret(c, 1, 0u); return true; // Restore
    default: return false;
    }
}

// ---------------- WinMM mmio* (supports raw .wav + transparent lossless .flac -> RIFF WAV) ----------------
static WWPMmioFile* get_mmio(WWPAudioState* st, uint32_t h) {
    if (h < 0x7100u || h >= 0x7100u + WWP_MMIO_MAX_FILES) return NULL;
    WWPMmioFile* f = &st->mmio[h - 0x7100u];
    return f->used ? f : NULL;
}

static size_t mmio_read_bytes(WWPMmioFile* f, void* dst, size_t n) {
    if (f->mem_buf) {
        size_t avail = (f->mem_pos < f->mem_size) ? (f->mem_size - f->mem_pos) : 0;
        if (n > avail) n = avail;
        if (n) { memcpy(dst, f->mem_buf + f->mem_pos, n); f->mem_pos += n; }
        return n;
    }
    return f->fp ? fread(dst, 1, n, f->fp) : 0;
}

static long mmio_seek_bytes(WWPMmioFile* f, long off, int origin) {
    if (f->mem_buf) {
        long target = 0;
        if (origin == SEEK_SET) target = off;
        else if (origin == SEEK_CUR) target = (long)f->mem_pos + off;
        else if (origin == SEEK_END) target = (long)f->mem_size + off;
        if (target < 0) target = 0;
        if ((size_t)target > f->mem_size) target = (long)f->mem_size;
        f->mem_pos = (size_t)target;
        return target;
    }
    if (!f->fp) return -1;
    if (fseek(f->fp, off, origin) != 0) return -1;
    return ftell(f->fp);
}

static long mmio_tell_bytes(WWPMmioFile* f) {
    if (f->mem_buf) return (long)f->mem_pos;
    return f->fp ? ftell(f->fp) : -1;
}

bool wwp_audio_decode_to_wav(const uint8_t* compressed, size_t len, uint8_t** out_wav, size_t* out_size) {
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 0, 0);
    ma_decoder dec;
    if (ma_decoder_init_memory(compressed, len, &cfg, &dec) != MA_SUCCESS) return false;
    ma_uint64 total_frames = 0;
    ma_decoder_get_length_in_pcm_frames(&dec, &total_frames);
    uint32_t ch = dec.outputChannels ? dec.outputChannels : 2u;
    uint32_t sr = dec.outputSampleRate ? dec.outputSampleRate : 44100u;
    uint32_t frame_bytes = ch * 2u;
    size_t cap_frames = total_frames ? (size_t)total_frames : 65536u;
    uint8_t* wav = (uint8_t*)malloc(44u + cap_frames * frame_bytes);
    if (!wav) { ma_decoder_uninit(&dec); return false; }

    size_t got_frames = 0;
    for (;;) {
        if (got_frames + 8192u > cap_frames) {
            cap_frames = cap_frames * 2u + 8192u;
            uint8_t* nw = (uint8_t*)realloc(wav, 44u + cap_frames * frame_bytes);
            if (!nw) { free(wav); ma_decoder_uninit(&dec); return false; }
            wav = nw;
        }
        ma_uint64 r = 0;
        ma_result res = ma_decoder_read_pcm_frames(&dec, wav + 44u + got_frames * frame_bytes, 8192u, &r);
        got_frames += (size_t)r;
        if (r == 0 || res != MA_SUCCESS) break;
    }
    ma_decoder_uninit(&dec);

    uint32_t data_bytes = (uint32_t)(got_frames * frame_bytes);
    uint32_t riff_size = 36u + data_bytes;
    uint32_t byte_rate = sr * frame_bytes;
    memcpy(wav + 0, "RIFF", 4);
    wav[4] = (uint8_t)(riff_size); wav[5] = (uint8_t)(riff_size >> 8);
    wav[6] = (uint8_t)(riff_size >> 16); wav[7] = (uint8_t)(riff_size >> 24);
    memcpy(wav + 8, "WAVEfmt ", 8);
    uint32_t fmt_sz = 16u;
    memcpy(wav + 16, &fmt_sz, 4);
    uint16_t audio_fmt = 1u, nch16 = (uint16_t)ch, ba16 = (uint16_t)frame_bytes, bps16 = 16u;
    memcpy(wav + 20, &audio_fmt, 2);
    memcpy(wav + 22, &nch16, 2);
    memcpy(wav + 24, &sr, 4);
    memcpy(wav + 28, &byte_rate, 4);
    memcpy(wav + 32, &ba16, 2);
    memcpy(wav + 34, &bps16, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &data_bytes, 4);

    *out_wav = wav;
    *out_size = 44u + data_bytes;
    return true;
}

bool wwp_audio_call(WWPProcess* p, const char* dll, const char* name) {
    CpuContext* c = &p->cpu;
    WWPAudioState* st = ensure_audio(p);

    if (!strcasecmp(dll, "WINMM.dll")) {
        if (!strcmp(name, "timeGetTime")) { wwp_ret(c, 0, wwp_now_ms(p)); return true; }
        if (!strcmp(name, "timeBeginPeriod") || !strcmp(name, "timeEndPeriod")) { wwp_ret(c, 1, 0u); return true; }
        if (!strcmp(name, "timeGetDevCaps")) {
            uint32_t caps = wwp_arg(c, 0);
            if (caps) { mem_wr32(c->mem, caps + 0, 1u); mem_wr32(c->mem, caps + 4, 1000000u); }
            wwp_ret(c, 2, 0u);
            return true;
        }
        if (!strcmp(name, "timeSetEvent")) {
            uint32_t delay = wwp_arg(c, 0), cb = wwp_arg(c, 2), user = wwp_arg(c, 3), event = wwp_arg(c, 4);
            static uint32_t next_mm_timer = 1;
            uint32_t id = next_mm_timer++;
            for (int i = 0; i < WWP_MAX_TIMERS; i++) {
                if (!p->timers[i].active) {
                    p->timers[i].active = true;
                    p->timers[i].hwnd = 0;
                    p->timers[i].id = id;
                    p->timers[i].period_ms = delay ? delay : 10u;
                    p->timers[i].next_fire_ms = wwp_now_ms(p) + p->timers[i].period_ms;
                    p->timers[i].callback = cb;
                    p->timers[i].user_data = user;
                    p->timers[i].is_mm_timer = true;
                    p->timers[i].oneshot = ((event & 1u) == 0u);
                    break;
                }
            }
            wwp_ret(c, 5, id);
            return true;
        }
        if (!strcmp(name, "timeKillEvent")) {
            uint32_t id = wwp_arg(c, 0);
            for (int i = 0; i < WWP_MAX_TIMERS; i++) {
                if (p->timers[i].active && p->timers[i].is_mm_timer && p->timers[i].id == id) {
                    p->timers[i].active = false;
                }
            }
            wwp_ret(c, 1, 0u);
            return true;
        }
        if (!strcmp(name, "mmioOpenA")) {
            uint32_t fn_va = wwp_arg(c, 0);
            const char* fn = fn_va ? (const char*)(c->mem + fn_va) : "";
            int slot = -1;
            for (int i = 0; i < WWP_MMIO_MAX_FILES; i++) if (!st->mmio[i].used) { slot = i; break; }
            if (slot < 0) { wwp_ret(c, 3, 0u); return true; }
            WWPMmioFile* mf = &st->mmio[slot];
            memset(mf, 0, sizeof(*mf));
            mf->fp = wwp_vfs_open_read(p, fn);
            if (mf->fp) {
                mf->used = true;
                wwp_ret(c, 3, 0x7100u + (uint32_t)slot);
                return true;
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        if (!strcmp(name, "mmioClose")) {
            WWPMmioFile* mf = get_mmio(st, wwp_arg(c, 0));
            if (mf) {
                if (mf->fp) fclose(mf->fp);
                free(mf->mem_buf);
                memset(mf, 0, sizeof(*mf));
            }
            wwp_ret(c, 2, 0u);
            return true;
        }
        if (!strcmp(name, "mmioRead")) {
            WWPMmioFile* mf = get_mmio(st, wwp_arg(c, 0));
            uint32_t dst = wwp_arg(c, 1), n = wwp_arg(c, 2);
            if (!mf || !dst) { wwp_ret(c, 3, 0xffffffffu); return true; }
            size_t got = mmio_read_bytes(mf, c->mem + dst, n);
            wwp_ret(c, 3, (uint32_t)got);
            return true;
        }
        if (!strcmp(name, "mmioSeek")) {
            WWPMmioFile* mf = get_mmio(st, wwp_arg(c, 0));
            int32_t off = (int32_t)wwp_arg(c, 1);
            int orig = (int)wwp_arg(c, 2);
            if (!mf) { wwp_ret(c, 3, 0xffffffffu); return true; }
            long r = mmio_seek_bytes(mf, off, orig);
            wwp_ret(c, 3, (uint32_t)r);
            return true;
        }
        if (!strcmp(name, "mmioDescend")) {
            WWPMmioFile* mf = get_mmio(st, wwp_arg(c, 0));
            uint32_t ck_va = wwp_arg(c, 1), par_va = wwp_arg(c, 2), flags = wwp_arg(c, 3);
            if (!mf || !ck_va) { wwp_ret(c, 4, 265u); return true; }
            uint32_t want_ckid = mem_rd32(c->mem, ck_va + 0u);
            uint32_t want_fcc = mem_rd32(c->mem, ck_va + 8u);
            long limit = 0x7fffffffL;
            if (par_va) {
                long pd = (long)mem_rd32(c->mem, par_va + 12u);
                long ps = (long)mem_rd32(c->mem, par_va + 4u);
                limit = pd + ps;
            }
            for (;;) {
                long pos = mmio_tell_bytes(mf);
                if (pos < 0 || pos + 8 > limit) { wwp_ret(c, 4, 265u); return true; }
                uint8_t hdr[8];
                if (mmio_read_bytes(mf, hdr, 8) != 8) { wwp_ret(c, 4, 265u); return true; }
                uint32_t ckid = hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
                uint32_t cksz = hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
                if ((flags & 0x20u) || (flags & 0x40u)) { // MMIO_FINDRIFF (0x20) or MMIO_FINDLIST (0x40)
                    uint32_t want_hdr = (flags & 0x20u) ? 0x46464952u : 0x5453494cu;
                    if (ckid == want_hdr) {
                        uint8_t fcc_b[4];
                        if (mmio_read_bytes(mf, fcc_b, 4) != 4) { wwp_ret(c, 4, 265u); return true; }
                        uint32_t fcc = fcc_b[0] | ((uint32_t)fcc_b[1] << 8) | ((uint32_t)fcc_b[2] << 16) | ((uint32_t)fcc_b[3] << 24);
                        if (!want_fcc || fcc == want_fcc) {
                            mem_wr32(c->mem, ck_va + 0u, ckid);
                            mem_wr32(c->mem, ck_va + 4u, cksz);
                            mem_wr32(c->mem, ck_va + 8u, fcc);
                            // Per Win32 MMCKINFO spec: dwDataOffset is offset of data portion (pos + 8,
                            // i.e. start of fccType), while file pointer rests at pos + 12.
                            mem_wr32(c->mem, ck_va + 12u, (uint32_t)(pos + 8));
                            mem_wr32(c->mem, ck_va + 16u, 0u);
                            wwp_ret(c, 4, 0u);
                            return true;
                        }
                    }
                } else if (flags & 0x10u) { // MMIO_FINDCHUNK
                    if (ckid == want_ckid) {
                        mem_wr32(c->mem, ck_va + 0u, ckid);
                        mem_wr32(c->mem, ck_va + 4u, cksz);
                        if (ckid == 0x46464952u || ckid == 0x5453494cu) {
                            uint8_t fcc_b[4];
                            if (mmio_read_bytes(mf, fcc_b, 4) != 4) { wwp_ret(c, 4, 265u); return true; }
                            uint32_t fcc = fcc_b[0] | ((uint32_t)fcc_b[1] << 8) | ((uint32_t)fcc_b[2] << 16) | ((uint32_t)fcc_b[3] << 24);
                            mem_wr32(c->mem, ck_va + 8u, fcc);
                        }
                        mem_wr32(c->mem, ck_va + 12u, (uint32_t)(pos + 8));
                        mem_wr32(c->mem, ck_va + 16u, 0u);
                        wwp_ret(c, 4, 0u);
                        return true;
                    }
                } else {
                    // flags == 0: descend into next chunk; RIFF/LIST consume 4-byte fccType,
                    // while dwDataOffset is always pos + 8 per Win32 MMCKINFO.
                    mem_wr32(c->mem, ck_va + 0u, ckid);
                    mem_wr32(c->mem, ck_va + 4u, cksz);
                    if (ckid == 0x46464952u || ckid == 0x5453494cu) {
                        uint8_t fcc_b[4];
                        if (mmio_read_bytes(mf, fcc_b, 4) != 4) { wwp_ret(c, 4, 265u); return true; }
                        uint32_t fcc = fcc_b[0] | ((uint32_t)fcc_b[1] << 8) | ((uint32_t)fcc_b[2] << 16) | ((uint32_t)fcc_b[3] << 24);
                        mem_wr32(c->mem, ck_va + 8u, fcc);
                    }
                    mem_wr32(c->mem, ck_va + 12u, (uint32_t)(pos + 8));
                    mem_wr32(c->mem, ck_va + 16u, 0u);
                    wwp_ret(c, 4, 0u);
                    return true;
                }
                long next_pos = pos + 8 + (long)((cksz + 1u) & ~1u);
                if (mmio_seek_bytes(mf, next_pos, SEEK_SET) < 0) { wwp_ret(c, 4, 265u); return true; }
            }
        }
        if (!strcmp(name, "PlaySoundA")) {
            wwp_ret(c, 3, 1u);
            return true;
        }
        if (!strcmp(name, "mciSendCommandA")) {
            wwp_ret(c, 4, 0u);
            return true;
        }
        if (!strcmp(name, "mmioAscend")) {
            WWPMmioFile* mf = get_mmio(st, wwp_arg(c, 0));
            uint32_t ck_va = wwp_arg(c, 1);
            if (mf && ck_va) {
                uint32_t cksz = mem_rd32(c->mem, ck_va + 4u);
                uint32_t doff = mem_rd32(c->mem, ck_va + 12u);
                mmio_seek_bytes(mf, (long)(doff + ((cksz + 1u) & ~1u)), SEEK_SET);
            }
            wwp_ret(c, 3, 0u);
            return true;
        }
        return false;
    }

    if (!strcasecmp(dll, "DSOUND.dll")) {
        if (!strcmp(name, "ord_1") || !strcmp(name, "DirectSoundCreate")) {
            uint32_t ppds = wwp_arg(c, 1);
            if (!st->ds_vtbl_va) {
                st->ds_vtbl_va = wwp_heap_alloc(p, 16u * 4u, true);
                for (uint32_t i = 0; i < 11u; i++) {
                    mem_wr32(c->mem, st->ds_vtbl_va + i * 4u, WWP_COM_DSOUND_BASE + (DS_VT_OFF + i) * 4u);
                }
                st->dsb_vtbl_va = wwp_heap_alloc(p, 24u * 4u, true);
                for (uint32_t i = 0; i < 21u; i++) {
                    mem_wr32(c->mem, st->dsb_vtbl_va + i * 4u, WWP_COM_DSOUND_BASE + (DSB_VT_OFF + i) * 4u);
                }
                st->ds_obj_va = wwp_heap_alloc(p, 8, false);
                mem_wr32(c->mem, st->ds_obj_va + 0u, st->ds_vtbl_va);
                mem_wr32(c->mem, st->ds_obj_va + 4u, 0u);
            }
            start_audio_device_if_needed(p, st);
            if (ppds) mem_wr32(c->mem, ppds, st->ds_obj_va);
            wwp_ret(c, 3, 0u); // DS_OK
            return true;
        }
    }
    return false;
}
