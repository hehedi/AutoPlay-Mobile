#include "autoplay_hevc.h"

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ============================================================================
 * 运行时动态加载 libaaudio.so（API 26–36，零静态 DT_NEEDED 新增依赖）：
 * 提供真实 AAUDIO_SHARING_MODE_EXCLUSIVE（独占/MMAP 低延迟直通）与多声道/高比特
 * PCM 输出，使用无锁单生产单消费环形缓冲区确保实时音频回调零锁、零分配、零系统调用。
 * ============================================================================ */

typedef struct AAudioStreamBuilderStruct AAudioStreamBuilder;
typedef struct AAudioStreamStruct AAudioStream;

enum {
    AP_AAUDIO_OK = 0,
    AP_AAUDIO_DIRECTION_OUTPUT = 0,
    AP_AAUDIO_FORMAT_PCM_I16 = 1,
    AP_AAUDIO_FORMAT_PCM_FLOAT = 2,
    AP_AAUDIO_FORMAT_PCM_I24_PACKED = 3,
    AP_AAUDIO_FORMAT_PCM_I32 = 4,
    AP_AAUDIO_SHARING_MODE_EXCLUSIVE = 0,
    AP_AAUDIO_SHARING_MODE_SHARED = 1,
    AP_AAUDIO_PERFORMANCE_MODE_NONE = 10,
    AP_AAUDIO_PERFORMANCE_MODE_POWER_SAVING = 11,
    AP_AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12,
    AP_AAUDIO_USAGE_MEDIA = 1,
    AP_AAUDIO_CONTENT_TYPE_MUSIC = 2,
    AP_AAUDIO_CALLBACK_RESULT_CONTINUE = 0,
    AP_AAUDIO_CALLBACK_RESULT_STOP = 1,
    AP_AAUDIO_STREAM_STATE_STARTED = 4,
    AP_AAUDIO_STREAM_STATE_PAUSED = 6,
    AP_AAUDIO_STREAM_STATE_FLUSHED = 8,
    AP_AAUDIO_STREAM_STATE_STOPPED = 10,
    AP_AAUDIO_STREAM_STATE_DISCONNECTED = 13,
    AP_AAUDIO_CHANNEL_MONO = 0x00000001,
    AP_AAUDIO_CHANNEL_STEREO = 0x00000003,
    AP_AAUDIO_CHANNEL_QUAD = 0x00000033,
    AP_AAUDIO_CHANNEL_5POINT1 = 0x0000003F,
    AP_AAUDIO_CHANNEL_7POINT1 = 0x0000063F
};

typedef int32_t (*ApAAudioDataCallbackFn)(AAudioStream *stream, void *userData, void *audioData, int32_t numFrames);
typedef void (*ApAAudioErrorCallbackFn)(AAudioStream *stream, void *userData, int32_t error);

typedef struct ApAAudioSymbols {
    bool initialized;
    bool available;
    void *handle;
    int32_t (*createStreamBuilder)(AAudioStreamBuilder **builder);
    int32_t (*builder_delete)(AAudioStreamBuilder *builder);
    void (*builder_setDeviceId)(AAudioStreamBuilder *builder, int32_t deviceId);
    void (*builder_setDirection)(AAudioStreamBuilder *builder, int32_t direction);
    void (*builder_setSharingMode)(AAudioStreamBuilder *builder, int32_t sharingMode);
    void (*builder_setSampleRate)(AAudioStreamBuilder *builder, int32_t sampleRate);
    void (*builder_setChannelCount)(AAudioStreamBuilder *builder, int32_t channelCount);
    void (*builder_setChannelMask)(AAudioStreamBuilder *builder, uint32_t channelMask); /* API 32+ */
    void (*builder_setFormat)(AAudioStreamBuilder *builder, int32_t format);
    void (*builder_setPerformanceMode)(AAudioStreamBuilder *builder, int32_t mode);
    void (*builder_setUsage)(AAudioStreamBuilder *builder, int32_t usage); /* API 28+ */
    void (*builder_setContentType)(AAudioStreamBuilder *builder, int32_t contentType); /* API 28+ */
    void (*builder_setDataCallback)(AAudioStreamBuilder *builder, ApAAudioDataCallbackFn cb, void *userData);
    void (*builder_setErrorCallback)(AAudioStreamBuilder *builder, ApAAudioErrorCallbackFn cb, void *userData);
    int32_t (*builder_openStream)(AAudioStreamBuilder *builder, AAudioStream **stream);
    int32_t (*stream_close)(AAudioStream *stream);
    int32_t (*stream_requestStart)(AAudioStream *stream);
    int32_t (*stream_requestPause)(AAudioStream *stream);
    int32_t (*stream_requestFlush)(AAudioStream *stream);
    int32_t (*stream_requestStop)(AAudioStream *stream);
    int32_t (*stream_waitForStateChange)(AAudioStream *stream, int32_t inputState, int32_t *nextState, int64_t timeoutNanoseconds);
    int32_t (*stream_getState)(AAudioStream *stream);
    int32_t (*stream_getSampleRate)(AAudioStream *stream);
    int32_t (*stream_getChannelCount)(AAudioStream *stream);
    int32_t (*stream_getFormat)(AAudioStream *stream);
    int32_t (*stream_getSharingMode)(AAudioStream *stream);
    int32_t (*stream_getFramesPerBurst)(AAudioStream *stream);
    int32_t (*stream_getXRunCount)(AAudioStream *stream);
    int64_t (*stream_getFramesRead)(AAudioStream *stream);
    int64_t (*stream_getFramesWritten)(AAudioStream *stream);
    int32_t (*stream_getTimestamp)(AAudioStream *stream, clockid_t clockid, int64_t *framePosition, int64_t *timeNanoseconds);
    int32_t (*stream_getHardwareSampleRate)(AAudioStream *stream); /* API 34+ */
    int32_t (*stream_getHardwareChannelCount)(AAudioStream *stream); /* API 34+ */
    int32_t (*stream_getHardwareFormat)(AAudioStream *stream); /* API 34+ */
    bool (*stream_isMMapUsed)(AAudioStream *stream); /* optional internal/API symbol */
} ApAAudioSymbols;

static pthread_once_t g_aaudio_once = PTHREAD_ONCE_INIT;
static ApAAudioSymbols g_aaudio;

static void aaudio_load_once(void)
{
    g_aaudio.initialized = true;
    void *h = dlopen("libaaudio.so", RTLD_NOW);
    if (!h) return;
    g_aaudio.handle = h;
#define LOAD_SYM(field, name) g_aaudio.field = dlsym(h, name)
    LOAD_SYM(createStreamBuilder, "AAudio_createStreamBuilder");
    LOAD_SYM(builder_delete, "AAudioStreamBuilder_delete");
    LOAD_SYM(builder_setDeviceId, "AAudioStreamBuilder_setDeviceId");
    LOAD_SYM(builder_setDirection, "AAudioStreamBuilder_setDirection");
    LOAD_SYM(builder_setSharingMode, "AAudioStreamBuilder_setSharingMode");
    LOAD_SYM(builder_setSampleRate, "AAudioStreamBuilder_setSampleRate");
    LOAD_SYM(builder_setChannelCount, "AAudioStreamBuilder_setChannelCount");
    LOAD_SYM(builder_setChannelMask, "AAudioStreamBuilder_setChannelMask");
    LOAD_SYM(builder_setFormat, "AAudioStreamBuilder_setFormat");
    LOAD_SYM(builder_setPerformanceMode, "AAudioStreamBuilder_setPerformanceMode");
    LOAD_SYM(builder_setUsage, "AAudioStreamBuilder_setUsage");
    LOAD_SYM(builder_setContentType, "AAudioStreamBuilder_setContentType");
    LOAD_SYM(builder_setDataCallback, "AAudioStreamBuilder_setDataCallback");
    LOAD_SYM(builder_setErrorCallback, "AAudioStreamBuilder_setErrorCallback");
    LOAD_SYM(builder_openStream, "AAudioStreamBuilder_openStream");
    LOAD_SYM(stream_close, "AAudioStream_close");
    LOAD_SYM(stream_requestStart, "AAudioStream_requestStart");
    LOAD_SYM(stream_requestPause, "AAudioStream_requestPause");
    LOAD_SYM(stream_requestFlush, "AAudioStream_requestFlush");
    LOAD_SYM(stream_requestStop, "AAudioStream_requestStop");
    LOAD_SYM(stream_waitForStateChange, "AAudioStream_waitForStateChange");
    LOAD_SYM(stream_getState, "AAudioStream_getState");
    LOAD_SYM(stream_getSampleRate, "AAudioStream_getSampleRate");
    LOAD_SYM(stream_getChannelCount, "AAudioStream_getChannelCount");
    LOAD_SYM(stream_getFormat, "AAudioStream_getFormat");
    LOAD_SYM(stream_getSharingMode, "AAudioStream_getSharingMode");
    LOAD_SYM(stream_getFramesPerBurst, "AAudioStream_getFramesPerBurst");
    LOAD_SYM(stream_getXRunCount, "AAudioStream_getXRunCount");
    LOAD_SYM(stream_getFramesRead, "AAudioStream_getFramesRead");
    LOAD_SYM(stream_getFramesWritten, "AAudioStream_getFramesWritten");
    LOAD_SYM(stream_getTimestamp, "AAudioStream_getTimestamp");
    LOAD_SYM(stream_getHardwareSampleRate, "AAudioStream_getHardwareSampleRate");
    LOAD_SYM(stream_getHardwareChannelCount, "AAudioStream_getHardwareChannelCount");
    LOAD_SYM(stream_getHardwareFormat, "AAudioStream_getHardwareFormat");
    LOAD_SYM(stream_isMMapUsed, "AAudioStream_isMMapUsed");
#undef LOAD_SYM

    g_aaudio.available =
        g_aaudio.createStreamBuilder && g_aaudio.builder_delete &&
        g_aaudio.builder_setDirection && g_aaudio.builder_setSharingMode &&
        g_aaudio.builder_setSampleRate && g_aaudio.builder_setChannelCount &&
        g_aaudio.builder_setFormat && g_aaudio.builder_setPerformanceMode &&
        g_aaudio.builder_setDataCallback && g_aaudio.builder_setErrorCallback &&
        g_aaudio.builder_openStream && g_aaudio.stream_close &&
        g_aaudio.stream_requestStart && g_aaudio.stream_requestPause &&
        g_aaudio.stream_requestFlush && g_aaudio.stream_requestStop &&
        g_aaudio.stream_getSampleRate && g_aaudio.stream_getChannelCount &&
        g_aaudio.stream_getFormat && g_aaudio.stream_getSharingMode;
}

static bool aaudio_ensure_loaded(void)
{
    pthread_once(&g_aaudio_once, aaudio_load_once);
    return g_aaudio.available;
}

static int32_t pcm_fmt_to_aaudio(int32_t sample_fmt)
{
    switch (sample_fmt) {
    case AP_PCM_S16: return AP_AAUDIO_FORMAT_PCM_I16;
    case AP_PCM_S24_3LE: return AP_AAUDIO_FORMAT_PCM_I24_PACKED;
    case AP_PCM_S32: return AP_AAUDIO_FORMAT_PCM_I32;
    case AP_PCM_F32: return AP_AAUDIO_FORMAT_PCM_FLOAT;
    default: return AP_AAUDIO_FORMAT_PCM_I16;
    }
}

static int32_t aaudio_fmt_to_pcm(int32_t aa_fmt)
{
    switch (aa_fmt) {
    case AP_AAUDIO_FORMAT_PCM_I16: return AP_PCM_S16;
    case AP_AAUDIO_FORMAT_PCM_I24_PACKED: return AP_PCM_S24_3LE;
    case AP_AAUDIO_FORMAT_PCM_I32: return AP_PCM_S32;
    case AP_AAUDIO_FORMAT_PCM_FLOAT: return AP_PCM_F32;
    default: return AP_PCM_S16;
    }
}

static int32_t pcm_fmt_bytes(int32_t sample_fmt)
{
    switch (sample_fmt) {
    case AP_PCM_S16: return 2;
    case AP_PCM_S24_3LE: return 3;
    case AP_PCM_S32: return 4;
    case AP_PCM_F32: return 4;
    default: return 2;
    }
}

static uint32_t channels_to_aaudio_mask(int32_t channels)
{
    switch (channels) {
    case 1: return AP_AAUDIO_CHANNEL_MONO;
    case 2: return AP_AAUDIO_CHANNEL_STEREO;
    case 4: return AP_AAUDIO_CHANNEL_QUAD;
    case 6: return AP_AAUDIO_CHANNEL_5POINT1;
    case 8: return AP_AAUDIO_CHANNEL_7POINT1;
    default: return 0;
    }
}

struct ApAAudioStream {
    AAudioStream *stream;
    int32_t actual_rate;
    int32_t actual_channels;
    int32_t actual_fmt;
    int32_t frame_bytes;
    int32_t actual_exclusive;
    int32_t is_mmap;
    int32_t frames_per_burst;
    int32_t hw_rate;
    int32_t hw_channels;
    int32_t hw_fmt;

    /* 无锁 SPSC 字节环（大小必为 2 的幂次，实时回调只读 read_pos / write_pos）。 */
    uint8_t *ring;
    uint32_t ring_cap;
    uint32_t ring_mask;
    _Atomic uint64_t write_byte;
    _Atomic uint64_t read_byte;
    _Atomic uint64_t frames_consumed;
    _Atomic uint32_t gain_bits; /* float 位表示，1.0f 为位精确直通 */
    _Atomic int32_t disconnected;
    _Atomic int32_t last_error;
    _Atomic int32_t closing;
    _Atomic int32_t started;
};

static inline float load_gain_atomic(const ApAAudioStream *s)
{
    uint32_t bits = atomic_load_explicit(&s->gain_bits, memory_order_relaxed);
    float g = 1.0f;
    memcpy(&g, &bits, sizeof(g));
    return g;
}

static void apply_pcm_gain_inplace(uint8_t *buf, int32_t frames, int32_t channels, int32_t sample_fmt, float gain)
{
    if (gain >= 0.9999f) return;
    int32_t samples = frames * channels;
    if (gain <= 0.0001f) {
        memset(buf, 0, (size_t)samples * (size_t)pcm_fmt_bytes(sample_fmt));
        return;
    }
    switch (sample_fmt) {
    case AP_PCM_S16: {
        int16_t *p = (int16_t *)buf;
        for (int32_t i = 0; i < samples; i++) {
            float v = (float)p[i] * gain;
            if (v > 32767.0f) v = 32767.0f;
            else if (v < -32768.0f) v = -32768.0f;
            p[i] = (int16_t)lrintf(v);
        }
        break;
    }
    case AP_PCM_S24_3LE: {
        for (int32_t i = 0; i < samples; i++) {
            uint8_t *p = buf + (size_t)i * 3;
            int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (v & 0x00800000) v |= (int32_t)0xFF000000u;
            double scaled = (double)v * (double)gain;
            if (scaled > 8388607.0) scaled = 8388607.0;
            else if (scaled < -8388608.0) scaled = -8388608.0;
            int32_t o = (int32_t)llrint(scaled);
            p[0] = (uint8_t)(o & 0xFF);
            p[1] = (uint8_t)((o >> 8) & 0xFF);
            p[2] = (uint8_t)((o >> 16) & 0xFF);
        }
        break;
    }
    case AP_PCM_S32: {
        int32_t *p = (int32_t *)buf;
        for (int32_t i = 0; i < samples; i++) {
            double scaled = (double)p[i] * (double)gain;
            if (scaled > 2147483647.0) scaled = 2147483647.0;
            else if (scaled < -2147483648.0) scaled = -2147483648.0;
            p[i] = (int32_t)llrint(scaled);
        }
        break;
    }
    case AP_PCM_F32: {
        float *p = (float *)buf;
        for (int32_t i = 0; i < samples; i++) p[i] *= gain;
        break;
    }
    default:
        break;
    }
}

static int32_t aaudio_data_cb(AAudioStream *stream, void *userData, void *audioData, int32_t numFrames)
{
    (void)stream;
    ApAAudioStream *s = (ApAAudioStream *)userData;
    if (!s || !audioData || numFrames <= 0) return AP_AAUDIO_CALLBACK_RESULT_CONTINUE;
    if (atomic_load_explicit(&s->closing, memory_order_acquire))
        return AP_AAUDIO_CALLBACK_RESULT_STOP;

    uint32_t need = (uint32_t)numFrames * (uint32_t)s->frame_bytes;
    uint64_t r = atomic_load_explicit(&s->read_byte, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&s->write_byte, memory_order_acquire);
    uint64_t avail = w >= r ? (w - r) : 0;
    /* 对齐到整帧边界，杜绝采样错位或爆音。 */
    uint32_t take = avail < need ? (uint32_t)avail : need;
    take -= (take % (uint32_t)s->frame_bytes);

    uint8_t *dst = (uint8_t *)audioData;
    if (take > 0) {
        uint32_t pos = (uint32_t)(r & s->ring_mask);
        uint32_t first = s->ring_cap - pos;
        if (first > take) first = take;
        memcpy(dst, s->ring + pos, first);
        if (take > first)
            memcpy(dst + first, s->ring, take - first);
        atomic_store_explicit(&s->read_byte, r + take, memory_order_release);
        int32_t taken_frames = (int32_t)(take / (uint32_t)s->frame_bytes);
        float gain = load_gain_atomic(s);
        if (gain < 0.9999f)
            apply_pcm_gain_inplace(dst, taken_frames, s->actual_channels, s->actual_fmt, gain);
        atomic_fetch_add_explicit(&s->frames_consumed, (uint64_t)taken_frames, memory_order_relaxed);
    }
    if (take < need) {
        memset(dst + take, 0, need - take);
    }
    return AP_AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void aaudio_error_cb(AAudioStream *stream, void *userData, int32_t error)
{
    (void)stream;
    ApAAudioStream *s = (ApAAudioStream *)userData;
    if (!s) return;
    atomic_store_explicit(&s->last_error, error, memory_order_relaxed);
    atomic_store_explicit(&s->disconnected, 1, memory_order_release);
}

int32_t ap_aaudio_is_available(void)
{
    return aaudio_ensure_loaded() ? 1 : 0;
}

static uint32_t next_pow2_u32(uint32_t v)
{
    if (v <= 65536u) return 65536u;
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

int32_t ap_aaudio_open(int32_t device_id, int32_t sample_rate, int32_t channels, int32_t sample_fmt,
                       int32_t exclusive, int32_t low_latency, ApAAudioStream **output)
{
    if (!output || sample_rate < 8000 || sample_rate > 768000 || channels < 1 || channels > 8)
        return AP_HEVC_INVALID;
    *output = NULL;
    if (!aaudio_ensure_loaded()) return AP_HEVC_FORMAT;

    ApAAudioStream *s = (ApAAudioStream *)calloc(1, sizeof(*s));
    if (!s) return AP_HEVC_MEMORY;
    float unity = 1.0f;
    uint32_t unity_bits = 0;
    memcpy(&unity_bits, &unity, sizeof(unity));
    atomic_init(&s->gain_bits, unity_bits);
    atomic_init(&s->write_byte, 0);
    atomic_init(&s->read_byte, 0);
    atomic_init(&s->frames_consumed, 0);
    atomic_init(&s->disconnected, 0);
    atomic_init(&s->last_error, 0);
    atomic_init(&s->closing, 0);
    atomic_init(&s->started, 0);

    AAudioStreamBuilder *builder = NULL;
    if (g_aaudio.createStreamBuilder(&builder) != AP_AAUDIO_OK || !builder) {
        free(s);
        return AP_HEVC_CODEC;
    }

    g_aaudio.builder_setDirection(builder, AP_AAUDIO_DIRECTION_OUTPUT);
    if (device_id > 0 && g_aaudio.builder_setDeviceId)
        g_aaudio.builder_setDeviceId(builder, device_id);
    g_aaudio.builder_setSharingMode(builder, exclusive ? AP_AAUDIO_SHARING_MODE_EXCLUSIVE : AP_AAUDIO_SHARING_MODE_SHARED);
    g_aaudio.builder_setPerformanceMode(builder, low_latency ? AP_AAUDIO_PERFORMANCE_MODE_LOW_LATENCY : AP_AAUDIO_PERFORMANCE_MODE_NONE);
    if (g_aaudio.builder_setUsage)
        g_aaudio.builder_setUsage(builder, AP_AAUDIO_USAGE_MEDIA);
    if (g_aaudio.builder_setContentType)
        g_aaudio.builder_setContentType(builder, AP_AAUDIO_CONTENT_TYPE_MUSIC);
    g_aaudio.builder_setSampleRate(builder, sample_rate);
    uint32_t mask = channels_to_aaudio_mask(channels);
    if (channels > 2 && mask != 0 && g_aaudio.builder_setChannelMask)
        g_aaudio.builder_setChannelMask(builder, mask);
    else
        g_aaudio.builder_setChannelCount(builder, channels);
    g_aaudio.builder_setFormat(builder, pcm_fmt_to_aaudio(sample_fmt));
    g_aaudio.builder_setDataCallback(builder, aaudio_data_cb, s);
    g_aaudio.builder_setErrorCallback(builder, aaudio_error_cb, s);

    AAudioStream *stream = NULL;
    int32_t res = g_aaudio.builder_openStream(builder, &stream);
    if (res != AP_AAUDIO_OK && sample_fmt != AP_PCM_F32 && sample_fmt != AP_PCM_S16) {
        /* 部分旧 Android 8~11 音频 HAL 拒绝 I24/I32，回退 FLOAT（无损承载 24-bit 尾数）或 S16。 */
        g_aaudio.builder_setFormat(builder, AP_AAUDIO_FORMAT_PCM_FLOAT);
        res = g_aaudio.builder_openStream(builder, &stream);
        if (res != AP_AAUDIO_OK) {
            g_aaudio.builder_setFormat(builder, AP_AAUDIO_FORMAT_PCM_I16);
            res = g_aaudio.builder_openStream(builder, &stream);
        }
    }
    g_aaudio.builder_delete(builder);
    if (res != AP_AAUDIO_OK || !stream) {
        free(s);
        return AP_HEVC_CODEC;
    }

    s->stream = stream;
    s->actual_rate = g_aaudio.stream_getSampleRate(stream);
    s->actual_channels = g_aaudio.stream_getChannelCount(stream);
    s->actual_fmt = aaudio_fmt_to_pcm(g_aaudio.stream_getFormat(stream));
    s->frame_bytes = s->actual_channels * pcm_fmt_bytes(s->actual_fmt);
    if (s->frame_bytes <= 0) s->frame_bytes = 4;
    s->actual_exclusive = (g_aaudio.stream_getSharingMode(stream) == AP_AAUDIO_SHARING_MODE_EXCLUSIVE) ? 1 : 0;
    s->frames_per_burst = g_aaudio.stream_getFramesPerBurst ? g_aaudio.stream_getFramesPerBurst(stream) : 192;
    s->is_mmap = (g_aaudio.stream_isMMapUsed && g_aaudio.stream_isMMapUsed(stream)) ? 1 : 0;
    s->hw_rate = g_aaudio.stream_getHardwareSampleRate ? g_aaudio.stream_getHardwareSampleRate(stream) : 0;
    s->hw_channels = g_aaudio.stream_getHardwareChannelCount ? g_aaudio.stream_getHardwareChannelCount(stream) : 0;
    s->hw_fmt = g_aaudio.stream_getHardwareFormat ? aaudio_fmt_to_pcm(g_aaudio.stream_getHardwareFormat(stream)) : -1;

    /* 分配约 400ms 的 SPSC 环形缓冲区（钳制在 128 KiB ~ 4 MiB），确保 192kHz/32-bit/7.1 无抖动。 */
    uint64_t target_bytes = ((uint64_t)(s->actual_rate > 0 ? s->actual_rate : sample_rate) * (uint64_t)s->frame_bytes * 4u) / 10u;
    if (target_bytes < 131072u) target_bytes = 131072u;
    if (target_bytes > 4194304u) target_bytes = 4194304u;
    s->ring_cap = next_pow2_u32((uint32_t)target_bytes);
    s->ring_mask = s->ring_cap - 1u;
    s->ring = (uint8_t *)calloc(1, s->ring_cap);
    if (!s->ring) {
        g_aaudio.stream_close(stream);
        free(s);
        return AP_HEVC_MEMORY;
    }

    *output = s;
    return AP_HEVC_OK;
}

int32_t ap_aaudio_get_info(const ApAAudioStream *s, ApAAudioInfo *info)
{
    if (!s || !info) return AP_HEVC_INVALID;
    memset(info, 0, sizeof(*info));
    info->actual_rate = s->actual_rate;
    info->actual_channels = s->actual_channels;
    info->actual_sample_fmt = s->actual_fmt;
    info->actual_exclusive = s->actual_exclusive;
    info->is_mmap = s->is_mmap;
    info->frames_per_burst = s->frames_per_burst;
    info->hw_rate = s->hw_rate;
    info->hw_channels = s->hw_channels;
    info->hw_sample_fmt = s->hw_fmt;
    info->disconnected = atomic_load_explicit(&s->disconnected, memory_order_acquire);
    info->xrun_count = (s->stream && g_aaudio.stream_getXRunCount) ? g_aaudio.stream_getXRunCount(s->stream) : 0;
    return AP_HEVC_OK;
}

int32_t ap_aaudio_start(ApAAudioStream *s)
{
    if (!s || !s->stream) return AP_HEVC_INVALID;
    if (atomic_load_explicit(&s->disconnected, memory_order_acquire)) return AP_HEVC_SURFACE;
    int32_t r = g_aaudio.stream_requestStart(s->stream);
    if (r != AP_AAUDIO_OK) return AP_HEVC_CODEC;
    atomic_store_explicit(&s->started, 1, memory_order_release);
    return AP_HEVC_OK;
}

int32_t ap_aaudio_pause(ApAAudioStream *s)
{
    if (!s || !s->stream) return AP_HEVC_INVALID;
    int32_t r = g_aaudio.stream_requestPause(s->stream);
    atomic_store_explicit(&s->started, 0, memory_order_release);
    if (r == AP_AAUDIO_OK && g_aaudio.stream_waitForStateChange) {
        int32_t next = 0;
        (void)g_aaudio.stream_waitForStateChange(s->stream, AP_AAUDIO_STREAM_STATE_STARTED, &next, 250000000LL);
    }
    return r == AP_AAUDIO_OK ? AP_HEVC_OK : AP_HEVC_CODEC;
}

int32_t ap_aaudio_flush(ApAAudioStream *s)
{
    if (!s || !s->stream) return AP_HEVC_INVALID;
    if (atomic_load_explicit(&s->started, memory_order_acquire)) {
        (void)ap_aaudio_pause(s);
    }
    (void)g_aaudio.stream_requestFlush(s->stream);
    if (g_aaudio.stream_waitForStateChange) {
        int32_t next = 0;
        (void)g_aaudio.stream_waitForStateChange(s->stream, AP_AAUDIO_STREAM_STATE_PAUSED, &next, 250000000LL);
    }
    atomic_store_explicit(&s->read_byte, 0, memory_order_release);
    atomic_store_explicit(&s->write_byte, 0, memory_order_release);
    atomic_store_explicit(&s->frames_consumed, 0, memory_order_release);
    return AP_HEVC_OK;
}

int32_t ap_aaudio_write(ApAAudioStream *s, const uint8_t *data, int32_t frames, int32_t timeout_ms)
{
    if (!s || !data || frames <= 0 || s->frame_bytes <= 0) return AP_HEVC_INVALID;
    if (atomic_load_explicit(&s->closing, memory_order_acquire) ||
        atomic_load_explicit(&s->disconnected, memory_order_acquire))
        return AP_HEVC_SURFACE;

    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    int64_t deadline_ns = (int64_t)start_ts.tv_sec * 1000000000LL + start_ts.tv_nsec +
                          (int64_t)(timeout_ms > 0 ? timeout_ms : 250) * 1000000LL;

    int32_t total_written_frames = 0;
    while (total_written_frames < frames) {
        if (atomic_load_explicit(&s->closing, memory_order_acquire) ||
            atomic_load_explicit(&s->disconnected, memory_order_acquire))
            return total_written_frames > 0 ? total_written_frames : AP_HEVC_SURFACE;

        uint64_t w = atomic_load_explicit(&s->write_byte, memory_order_relaxed);
        uint64_t r = atomic_load_explicit(&s->read_byte, memory_order_acquire);
        uint64_t used = w >= r ? (w - r) : s->ring_cap;
        uint32_t free_bytes = used < s->ring_cap ? (uint32_t)(s->ring_cap - used) : 0;
        uint32_t free_frames = free_bytes / (uint32_t)s->frame_bytes;

        if (free_frames > 0) {
            uint32_t rem_frames = (uint32_t)(frames - total_written_frames);
            uint32_t push_frames = rem_frames < free_frames ? rem_frames : free_frames;
            uint32_t push_bytes = push_frames * (uint32_t)s->frame_bytes;
            const uint8_t *src = data + (size_t)total_written_frames * (size_t)s->frame_bytes;
            uint32_t pos = (uint32_t)(w & s->ring_mask);
            uint32_t first = s->ring_cap - pos;
            if (first > push_bytes) first = push_bytes;
            memcpy(s->ring + pos, src, first);
            if (push_bytes > first)
                memcpy(s->ring, src + first, push_bytes - first);
            atomic_store_explicit(&s->write_byte, w + push_bytes, memory_order_release);
            total_written_frames += (int32_t)push_frames;
            continue;
        }

        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t now_ns = (int64_t)now_ts.tv_sec * 1000000000LL + now_ts.tv_nsec;
        if (now_ns >= deadline_ns) break;
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 2000000L }; /* 2ms */
        nanosleep(&nap, NULL);
    }
    return total_written_frames;
}

void ap_aaudio_set_gain(ApAAudioStream *s, float gain)
{
    if (!s) return;
    if (!isfinite(gain)) gain = 1.0f;
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;
    uint32_t bits = 0;
    memcpy(&bits, &gain, sizeof(gain));
    atomic_store_explicit(&s->gain_bits, bits, memory_order_relaxed);
}

int32_t ap_aaudio_get_played_frames(const ApAAudioStream *s, int64_t *out_frames, int64_t *out_latency_us)
{
    if (!s || !out_frames) return AP_HEVC_INVALID;
    int64_t consumed = (int64_t)atomic_load_explicit(&s->frames_consumed, memory_order_relaxed);
    int64_t latency_us = 0;
    if (s->stream && g_aaudio.stream_getFramesRead && g_aaudio.stream_getFramesWritten && s->actual_rate > 0) {
        int64_t hw_read = g_aaudio.stream_getFramesRead(s->stream);
        int64_t hw_written = g_aaudio.stream_getFramesWritten(s->stream);
        int64_t hw_queued = hw_written > hw_read ? (hw_written - hw_read) : 0;
        if (hw_queued > 0 && hw_queued < s->actual_rate * 2)
            latency_us = (hw_queued * 1000000LL) / s->actual_rate;
        if (consumed > hw_queued) consumed -= hw_queued;
    }
    *out_frames = consumed;
    if (out_latency_us) *out_latency_us = latency_us;
    return AP_HEVC_OK;
}

void ap_aaudio_close(ApAAudioStream *s)
{
    if (!s) return;
    atomic_store_explicit(&s->closing, 1, memory_order_release);
    if (s->stream) {
        (void)g_aaudio.stream_requestStop(s->stream);
        (void)g_aaudio.stream_close(s->stream);
        s->stream = NULL;
    }
    free(s->ring);
    free(s);
}
