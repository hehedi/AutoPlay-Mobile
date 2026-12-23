#include "autoplay_hevc.h"

#include <android/data_space.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/colorspace.h>
#include <libavutil/common.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#include <dlfcn.h>
#include <errno.h>
#include <linux/usbdevice_fs.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ANativeWindow_setBuffersDataSpace 于 Android 9 (API 28) 引入；API 26–27 默认 RGBA_8888 即 sRGB，通过 dlsym 在 API 28+ 保持完全一致行为。 */
typedef int32_t (*ap_set_dataspace_fn)(ANativeWindow *, int32_t);
static pthread_once_t g_dataspace_once = PTHREAD_ONCE_INIT;
static ap_set_dataspace_fn g_set_dataspace_fn = NULL;

static void resolve_set_dataspace(void)
{
    void *handle = dlopen("libnativewindow.so", RTLD_NOW | RTLD_NOLOAD);
    if (!handle) handle = dlopen("libnativewindow.so", RTLD_NOW | RTLD_LOCAL);
    if (!handle) return;
    void *sym = dlsym(handle, "ANativeWindow_setBuffersDataSpace");
    if (sym) memcpy(&g_set_dataspace_fn, &sym, sizeof(g_set_dataspace_fn));
    dlclose(handle);
}

static int32_t set_window_dataspace_compat(ANativeWindow *window, int32_t data_space)
{
    pthread_once(&g_dataspace_once, resolve_set_dataspace);
    return g_set_dataspace_fn ? g_set_dataspace_fn(window, data_space) : 0;
}

static int detect_decode_threads(void)
{
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores < 4) return 4;
    if (cores > 8) return 8;
    return (int)cores;
}

enum {
    AP_MAX_WIDTH = 8192,
    AP_MAX_HEIGHT = 8192,
    AP_MAX_CSD = 2 * 1024 * 1024,
    AP_MAX_SAMPLE = 32 * 1024 * 1024,
    AP_DVD_VIDEO_QUEUE = 20
};
static const int64_t AP_MAX_PIXELS = INT64_C(8192) * INT64_C(4320);

_Static_assert(sizeof(ApHevcFrame) == 32, "ApHevcFrame ABI size");
_Static_assert(offsetof(ApHevcFrame, pts_us) == 8, "ApHevcFrame ABI timestamp");

enum {
    AP_SLICE_WORKERS = 3,
    AP_SLICE_MAX = 4
};

typedef void (*ap_slice_fn)(void *ctx, int slice_index, int total_slices, uint8_t *row_buf);

typedef struct ApSlicePool ApSlicePool;
typedef struct ApSliceWorkerArg {
    ApSlicePool *pool;
    int index;
} ApSliceWorkerArg;

/* 持久化 4 线程分片渲染池与行/缩放查找表缓存：彻底消除每帧 pthread_create/join 与 av_malloc/free 抖动。 */
struct ApSlicePool {
    pthread_mutex_t mu;
    pthread_cond_t cv_work;
    pthread_cond_t cv_done;
    pthread_t workers[AP_SLICE_WORKERS];
    ApSliceWorkerArg args[AP_SLICE_WORKERS];
    bool started[AP_SLICE_WORKERS];
    bool stop;
    ap_slice_fn fn;
    void *ctx;
    uint64_t generation;
    int active_slices;
    int pending;
    uint8_t *row_bufs[AP_SLICE_MAX];
    size_t row_buf_cap;
    int *sx_lut;
    int *cx_lut;
    int lut_out_w;
    int lut_src_w;
    int lut_sub_x;
};

typedef struct ApFrameColorMode {
    bool tonemap_pq;
    bool tonemap_hlg;
    bool tonemap_dovi_ipt;
    bool bt2020_gamut;
} ApFrameColorMode;

struct ApHevcDecoder {
    AVCodecContext *codec;
    AVPacket *packet;
    AVFrame *frame;
    struct SwsContext *scale;
    ANativeWindow *window;
    int window_width;
    int window_height;
    _Atomic int32_t max_out_width;
    _Atomic int32_t max_out_height;
    _Atomic int32_t desired_pressure;
    _Atomic int32_t hdr_tonemap_bypass;
    _Atomic int32_t hdr_target_peak_nits;
    int32_t applied_pressure;
    int out_width;
    int out_height;
    int scale_width;
    int scale_height;
    int scale_out_width;
    int scale_out_height;
    enum AVPixelFormat scale_format;
    enum AVColorRange scale_range;
    enum AVColorSpace scale_matrix;
    uint8_t *rgba_stage;
    size_t rgba_stage_cap;
    ApSlicePool *slice_pool;
    bool dvd;
    int32_t stream_dovi_profile;
    char error[192];
    bool frame_available;
};

static uint8_t g_pq_sdr_lut[256];
static uint8_t g_hlg_sdr_lut[256];
static float g_pq_lin_256[256];
static float g_hlg_lin_256[256];
static float g_pq_lin_4096[4096];
static float g_hlg_lin_4096[4096];
static uint8_t g_lin_to_srgb_4096[4096];
static bool g_hdr_luts_ready;

static double pq_eotf_normalized(double v)
{
    const double m1 = 0.1593017578125;
    const double m2 = 78.84375;
    const double c1 = 0.8359375;
    const double c2 = 18.8515625;
    const double c3 = 18.6875;
    if (v <= 0.0) return 0.0;
    if (v >= 1.0) return 10000.0 / 203.0;
    double vp = pow(v, 1.0 / m2);
    double num = vp - c1;
    if (num < 0.0) num = 0.0;
    double den = c2 - c3 * vp;
    return den > 1e-9 ? pow(num / den, 1.0 / m1) * (10000.0 / 203.0) : 0.0;
}

static void init_hdr_sdr_luts(void)
{
    if (g_hdr_luts_ready) return;
    /* 预计算 PQ (SMPTE 2084) 与 HLG 线性光/色调映射查找表，零逐像素 pow/exp 开销。 */
    for (int i = 0; i < 4096; i++) {
        double v = i / 4095.0;
        g_pq_lin_4096[i] = (float)pq_eotf_normalized(v);
        const double a = 0.17883277;
        const double b = 0.28466892;
        const double c = 0.55991073;
        double lin_hlg = v <= 0.5 ? (v * v) / 3.0 : (exp((v - c) / a) + b) / 12.0;
        g_hlg_lin_4096[i] = (float)(lin_hlg * 2.4);
        double srgb = v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
        int out = (int)(srgb * 255.0 + 0.5);
        g_lin_to_srgb_4096[i] = (uint8_t)(out < 0 ? 0 : (out > 255 ? 255 : out));
    }
    for (int i = 0; i < 256; i++) {
        double v = i / 255.0;
        double lin_pq = pq_eotf_normalized(v);
        g_pq_lin_256[i] = (float)lin_pq;
        double tm_pq = lin_pq / (1.0 + lin_pq * 0.85);
        if (tm_pq > 1.0) tm_pq = 1.0;
        double srgb_pq = tm_pq <= 0.0031308 ? tm_pq * 12.92 : 1.055 * pow(tm_pq, 1.0 / 2.4) - 0.055;
        int out_pq = (int)(srgb_pq * 255.0 + 0.5);
        g_pq_sdr_lut[i] = (uint8_t)(out_pq < 0 ? 0 : (out_pq > 255 ? 255 : out_pq));

        /* HLG 逆 OETF -> 2.4x 场景亮度基准 */
        const double a = 0.17883277;
        const double b = 0.28466892;
        const double c = 0.55991073;
        double lin_hlg = v <= 0.5 ? (v * v) / 3.0 : (exp((v - c) / a) + b) / 12.0;
        lin_hlg *= 2.4;
        g_hlg_lin_256[i] = (float)lin_hlg;
        double tm_hlg = lin_hlg / (1.0 + lin_hlg * 0.65);
        if (tm_hlg > 1.0) tm_hlg = 1.0;
        double srgb_hlg = tm_hlg <= 0.0031308 ? tm_hlg * 12.92 : 1.055 * pow(tm_hlg, 1.0 / 2.4) - 0.055;
        int out_hlg = (int)(srgb_hlg * 255.0 + 0.5);
        g_hlg_sdr_lut[i] = (uint8_t)(out_hlg < 0 ? 0 : (out_hlg > 255 ? 255 : out_hlg));
    }
    g_hdr_luts_ready = true;
}

static void *ap_slice_worker_main(void *arg)
{
    ApSliceWorkerArg *wa = (ApSliceWorkerArg *)arg;
    ApSlicePool *pool = wa->pool;
    const int idx = wa->index;
    uint64_t seen_gen = 0;
    pthread_mutex_lock(&pool->mu);
    for (;;) {
        while (!pool->stop && pool->generation == seen_gen)
            pthread_cond_wait(&pool->cv_work, &pool->mu);
        if (pool->stop) break;
        seen_gen = pool->generation;
        if (idx < pool->active_slices) {
            ap_slice_fn fn = pool->fn;
            void *ctx = pool->ctx;
            const int total = pool->active_slices;
            uint8_t *row_buf = pool->row_bufs[idx];
            pthread_mutex_unlock(&pool->mu);
            fn(ctx, idx, total, row_buf);
            pthread_mutex_lock(&pool->mu);
            pool->pending--;
            if (pool->pending == 0)
                pthread_cond_signal(&pool->cv_done);
        }
    }
    pthread_mutex_unlock(&pool->mu);
    return NULL;
}

static ApSlicePool *ap_ensure_slice_pool(ApHevcDecoder *decoder, size_t row_bytes, bool need_workers)
{
    ApSlicePool *pool = decoder->slice_pool;
    if (!pool) {
        pool = av_mallocz(sizeof(*pool));
        if (!pool) return NULL;
        pthread_mutex_init(&pool->mu, NULL);
        pthread_cond_init(&pool->cv_work, NULL);
        pthread_cond_init(&pool->cv_done, NULL);
        decoder->slice_pool = pool;
    }
    if (pool->row_buf_cap < row_bytes) {
        size_t alloc_bytes = row_bytes < 4096 ? 4096 : row_bytes;
        for (int i = 0; i < AP_SLICE_MAX; i++) {
            uint8_t *nb = av_malloc(alloc_bytes);
            if (!nb) return NULL;
            av_free(pool->row_bufs[i]);
            pool->row_bufs[i] = nb;
        }
        pool->row_buf_cap = alloc_bytes;
    }
    if (need_workers) {
        for (int i = 0; i < AP_SLICE_WORKERS; i++) {
            if (!pool->started[i]) {
                pool->args[i].pool = pool;
                pool->args[i].index = i + 1;
                if (pthread_create(&pool->workers[i], NULL, ap_slice_worker_main, &pool->args[i]) == 0)
                    pool->started[i] = true;
            }
        }
    }
    return pool;
}

static bool ap_slice_pool_ensure_luts(ApSlicePool *pool, int src_w, int out_w, int sub_x)
{
    if (pool->sx_lut && pool->cx_lut &&
        pool->lut_out_w == out_w && pool->lut_src_w == src_w && pool->lut_sub_x == sub_x)
        return true;
    int *sx = av_malloc((size_t)out_w * sizeof(int));
    int *cx = av_malloc((size_t)out_w * sizeof(int));
    if (!sx || !cx) {
        av_free(sx);
        av_free(cx);
        return false;
    }
    const int cw = (src_w + sub_x) >> sub_x;
    for (int x = 0; x < out_w; x++) {
        int s = (int)(((int64_t)x * src_w) / out_w);
        if (s >= src_w) s = src_w - 1;
        int c = s >> sub_x;
        if (c >= cw) c = cw - 1;
        sx[x] = s;
        cx[x] = c;
    }
    av_free(pool->sx_lut);
    av_free(pool->cx_lut);
    pool->sx_lut = sx;
    pool->cx_lut = cx;
    pool->lut_out_w = out_w;
    pool->lut_src_w = src_w;
    pool->lut_sub_x = sub_x;
    return true;
}

static void ap_slice_pool_run(ApSlicePool *pool, int slices, ap_slice_fn fn, void *ctx)
{
    if (slices <= 1) {
        fn(ctx, 0, 1, pool->row_bufs[0]);
        return;
    }
    if (slices > AP_SLICE_MAX) slices = AP_SLICE_MAX;
    int dispatched = 0;
    pthread_mutex_lock(&pool->mu);
    for (int i = 1; i < slices; i++) {
        if (pool->started[i - 1]) dispatched++;
    }
    if (dispatched > 0) {
        pool->fn = fn;
        pool->ctx = ctx;
        pool->active_slices = slices;
        pool->pending = dispatched;
        pool->generation++;
        pthread_cond_broadcast(&pool->cv_work);
    }
    pthread_mutex_unlock(&pool->mu);

    fn(ctx, 0, slices, pool->row_bufs[0]);
    for (int i = 1; i < slices; i++) {
        if (!pool->started[i - 1])
            fn(ctx, i, slices, pool->row_bufs[i]);
    }
    if (dispatched > 0) {
        pthread_mutex_lock(&pool->mu);
        while (pool->pending > 0)
            pthread_cond_wait(&pool->cv_done, &pool->mu);
        pthread_mutex_unlock(&pool->mu);
    }
}

static void ap_destroy_slice_pool(ApSlicePool *pool)
{
    if (!pool) return;
    pthread_mutex_lock(&pool->mu);
    pool->stop = true;
    pthread_cond_broadcast(&pool->cv_work);
    pthread_mutex_unlock(&pool->mu);
    for (int i = 0; i < AP_SLICE_WORKERS; i++) {
        if (pool->started[i]) pthread_join(pool->workers[i], NULL);
    }
    pthread_cond_destroy(&pool->cv_done);
    pthread_cond_destroy(&pool->cv_work);
    pthread_mutex_destroy(&pool->mu);
    for (int i = 0; i < AP_SLICE_MAX; i++) av_free(pool->row_bufs[i]);
    av_free(pool->sx_lut);
    av_free(pool->cx_lut);
    av_free(pool);
}

static void compute_target_size(const ApHevcDecoder *decoder, int src_w, int src_h, int *out_w, int *out_h)
{
    int mw = atomic_load_explicit(&decoder->max_out_width, memory_order_relaxed);
    int mh = atomic_load_explicit(&decoder->max_out_height, memory_order_relaxed);
    if (mw <= 0 || mh <= 0 || (src_w <= mw && src_h <= mh)) {
        *out_w = src_w;
        *out_h = src_h;
        return;
    }
    double sx = (double)mw / (double)src_w;
    double sy = (double)mh / (double)src_h;
    double scale = sx < sy ? sx : sy;
    int w = (int)(src_w * scale + 0.5);
    int h = (int)(src_h * scale + 0.5);
    w &= ~1;
    h &= ~1;
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    if (w > src_w) w = src_w;
    if (h > src_h) h = src_h;
    *out_w = w;
    *out_h = h;
}

static inline uint8_t linear_to_srgb_u8(float x)
{
    if (x <= 0.0f) return 0;
    if (x >= 1.0f) return 255;
    int idx = (int)(x * 4095.0f + 0.5f);
    if (idx < 0) idx = 0;
    if (idx > 4095) idx = 4095;
    return g_lin_to_srgb_4096[idx];
}

static inline void tonemap_bt709_linear_to_rgba(float r, float g, float b, float knee, uint8_t *dst)
{
    /* 1) 亮度保持型色域回拉：超 BT.709 负分量向同亮度中性灰柔和收敛，杜绝强饱和高光色相偏转。 */
    float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    if (lum <= 1e-6f) {
        dst[0] = 0;
        dst[1] = 0;
        dst[2] = 0;
        dst[3] = 255;
        return;
    }
    float min_c = r < g ? (r < b ? r : b) : (g < b ? g : b);
    if (min_c < 0.0f) {
        float t = lum / (lum - min_c);
        r = lum + (r - lum) * t;
        g = lum + (g - lum) * t;
        b = lum + (b - lum) * t;
    }
    /* 2) C1 连续平滑肩部色调映射：膝点以下 1:1 保真中灰与肤色，高光按有理肩部无剪裁滚落至 1.0。 */
    float lum_tm = lum;
    if (lum > knee) {
        float x = lum - knee;
        float head = 1.0f - knee;
        lum_tm = knee + head * (x / (x + head));
        float ratio = lum_tm / lum;
        r *= ratio;
        g *= ratio;
        b *= ratio;
    }
    /* 3) 亮部单通道超 1.0 时同样按同亮度柔化去饱和，避免高光色块硬裁。 */
    float max_c = r > g ? (r > b ? r : b) : (g > b ? g : b);
    if (max_c > 1.0f && max_c > lum_tm + 1e-5f) {
        float s = (1.0f - lum_tm) / (max_c - lum_tm);
        if (s < 0.0f) s = 0.0f;
        r = lum_tm + (r - lum_tm) * s;
        g = lum_tm + (g - lum_tm) * s;
        b = lum_tm + (b - lum_tm) * s;
    }
    dst[0] = linear_to_srgb_u8(r);
    dst[1] = linear_to_srgb_u8(g);
    dst[2] = linear_to_srgb_u8(b);
    dst[3] = 255;
}

static int32_t set_error(ApHevcDecoder *decoder, int32_t result, const char *operation, int native_error)
{
    if (decoder) {
        char message[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        if (native_error < 0 && av_strerror(native_error, message, sizeof(message)) == 0)
            snprintf(decoder->error, sizeof(decoder->error), "%s: %s (%d)", operation, message, native_error);
        else if (native_error)
            snprintf(decoder->error, sizeof(decoder->error), "%s (%d)", operation, native_error);
        else
            snprintf(decoder->error, sizeof(decoder->error), "%s", operation);
    }
    return result;
}

static int32_t codec_result(ApHevcDecoder *decoder, int result, const char *operation)
{
    if (result == 0)
        return AP_HEVC_OK;
    if (result == AVERROR(EAGAIN))
        return AP_HEVC_AGAIN;
    if (result == AVERROR_EOF)
        return AP_HEVC_EOS;
    return set_error(decoder, result == AVERROR(ENOMEM) ? AP_HEVC_MEMORY : AP_HEVC_CODEC, operation, result);
}

static bool starts_with_nal(const uint8_t *data, int32_t bytes)
{
    if (!data || bytes < 5 || data[0] || data[1])
        return false;
    return data[2] == 1 || (bytes >= 6 && data[2] == 0 && data[3] == 1);
}

int32_t ap_video_open(const char *codec_name, const uint8_t *csd, int32_t bytes, ApHevcDecoder **output)
{
    if (!output || !codec_name || !codec_name[0])
        return AP_HEVC_INVALID;
    *output = NULL;
    if (bytes < 0 || bytes > AP_MAX_CSD)
        return AP_HEVC_BOUNDS;
    if (bytes > 0 && !csd)
        return AP_HEVC_INVALID;

    const AVCodec *codec = avcodec_find_decoder_by_name(codec_name);
    if (!codec)
        return AP_HEVC_CODEC;

    ApHevcDecoder *decoder = av_mallocz(sizeof(*decoder));
    if (!decoder)
        return AP_HEVC_MEMORY;
    decoder->codec = avcodec_alloc_context3(codec);
    decoder->frame = av_frame_alloc();
    decoder->packet = av_packet_alloc();
    if (!decoder->codec || !decoder->frame || !decoder->packet) {
        ap_hevc_close(decoder);
        return AP_HEVC_MEMORY;
    }

    AVCodecContext *ctx = decoder->codec;
    if (bytes > 0) {
        ctx->extradata = av_mallocz((size_t)bytes + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!ctx->extradata) {
            ap_hevc_close(decoder);
            return AP_HEVC_MEMORY;
        }
        memcpy(ctx->extradata, csd, (size_t)bytes);
        ctx->extradata_size = bytes;
    }
    ctx->pkt_timebase = (AVRational){ 1, 1000000 };
    ctx->max_pixels = AP_MAX_PIXELS;
    ctx->thread_count = detect_decode_threads();
    ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    int status = avcodec_open2(ctx, codec, NULL);
    if (status < 0) {
        ap_hevc_close(decoder);
        return status == AVERROR(ENOMEM) ? AP_HEVC_MEMORY : AP_HEVC_CODEC;
    }

    *output = decoder;
    return AP_HEVC_OK;
}

int32_t ap_hevc_open(const uint8_t *csd, int32_t bytes, ApHevcDecoder **output)
{
    if (!output)
        return AP_HEVC_INVALID;
    *output = NULL;
    if (bytes > AP_MAX_CSD)
        return AP_HEVC_BOUNDS;
    if (!starts_with_nal(csd, bytes))
        return AP_HEVC_INVALID;
    return ap_video_open("hevc", csd, bytes, output);
}

int32_t ap_video_send(ApHevcDecoder *decoder, const uint8_t *data, int32_t bytes, int64_t pts_us, int32_t key)
{
    if (!decoder)
        return AP_HEVC_INVALID;
    decoder->error[0] = 0;
    if (!data && bytes == 0 && key == 0)
        return codec_result(decoder, avcodec_send_packet(decoder->codec, NULL), "Video drain");
    if (bytes <= 0 || !data || pts_us == AV_NOPTS_VALUE || (key != 0 && key != 1))
        return set_error(decoder, AP_HEVC_INVALID, "Video access unit, timestamp or key flag is invalid", 0);
    if (bytes > AP_MAX_SAMPLE)
        return set_error(decoder, AP_HEVC_BOUNDS, "Video access unit exceeds 32 MiB", 0);

    AVPacket *packet = decoder->packet;
    int result = av_new_packet(packet, bytes);
    if (result < 0)
        return codec_result(decoder, result, "Video allocate packet");
    memcpy(packet->data, data, (size_t)bytes);
    packet->pts = pts_us;
    packet->dts = AV_NOPTS_VALUE;
    if (key)
        packet->flags |= AV_PKT_FLAG_KEY;
    result = avcodec_send_packet(decoder->codec, packet);
    av_packet_unref(packet);
    return codec_result(decoder, result, "Video send packet");
}

int32_t ap_hevc_send(ApHevcDecoder *decoder, const uint8_t *data, int32_t bytes, int64_t pts_us, int32_t key)
{
    if (!decoder)
        return AP_HEVC_INVALID;
    if (!data && bytes == 0 && key == 0)
        return ap_video_send(decoder, NULL, 0, pts_us, 0);
    if (!starts_with_nal(data, bytes))
        return set_error(decoder, AP_HEVC_INVALID, "HEVC access unit must use Annex-B", 0);
    return ap_video_send(decoder, data, bytes, pts_us, key);
}

static bool has_hdr_metadata(const AVFrame *frame)
{
    return av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) ||
           av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL) ||
           av_frame_get_side_data(frame, AV_FRAME_DATA_DYNAMIC_HDR_PLUS) ||
           av_frame_get_side_data(frame, AV_FRAME_DATA_DYNAMIC_HDR_VIVID) ||
           av_frame_get_side_data(frame, AV_FRAME_DATA_DYNAMIC_HDR_SMPTE_2094_APP5) ||
           av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_RPU_BUFFER) ||
           av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_METADATA);
}

static int pixel_bit_depth(enum AVPixelFormat fmt, bool *is_jpeg_full)
{
    *is_jpeg_full = false;
    switch (fmt) {
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_YUVJ440P:
        *is_jpeg_full = true;
        return 8;
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUV444P:
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_NV21:
    case AV_PIX_FMT_RGBA:
    case AV_PIX_FMT_BGRA:
    case AV_PIX_FMT_RGB24:
    case AV_PIX_FMT_BGR24:
    case AV_PIX_FMT_GRAY8:
        return 8;
    case AV_PIX_FMT_YUV420P10LE:
    case AV_PIX_FMT_YUV422P10LE:
    case AV_PIX_FMT_YUV444P10LE:
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_YUV420P10BE:
    case AV_PIX_FMT_YUV422P10BE:
        return 10;
    case AV_PIX_FMT_YUV420P12LE:
    case AV_PIX_FMT_YUV422P12LE:
    case AV_PIX_FMT_YUV444P12LE:
        return 12;
    default:
        return 0;
    }
}

static enum AVPixelFormat normalize_sws_format(enum AVPixelFormat fmt)
{
    switch (fmt) {
    case AV_PIX_FMT_YUVJ420P: return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_YUVJ422P: return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_YUVJ444P: return AV_PIX_FMT_YUV444P;
    case AV_PIX_FMT_YUVJ440P: return AV_PIX_FMT_YUV440P;
    default: return fmt;
    }
}

static inline float resolve_hdr_exposure_scale(const ApHevcDecoder *decoder)
{
    int32_t peak = atomic_load_explicit(&decoder->hdr_target_peak_nits, memory_order_relaxed);
    if (peak < 80 || peak > 1000) return 1.0f;
    return 203.0f / (float)peak;
}

static ApFrameColorMode resolve_frame_color_mode(const ApHevcDecoder *decoder, const AVFrame *frame)
{
    ApFrameColorMode mode = { false, false, false, false };
    if (decoder->dvd || atomic_load_explicit(&decoder->hdr_tonemap_bypass, memory_order_relaxed) != 0)
        return mode;

    const AVFrameSideData *dovi_sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_METADATA);
    if (dovi_sd && dovi_sd->size >= sizeof(AVDOVIMetadata)) {
        const AVDOVIMetadata *dovi = (const AVDOVIMetadata *)dovi_sd->data;
        const AVDOVIColorMetadata *dcolor = av_dovi_get_color(dovi);
        if (dcolor->signal_color_space == 2 ||
            frame->colorspace == AVCOL_SPC_IPT_C2 ||
            frame->colorspace == AVCOL_SPC_ICTCP) {
            mode.tonemap_dovi_ipt = true;
            mode.bt2020_gamut = true;
        } else if (frame->color_trc == AVCOL_TRC_ARIB_STD_B67) {
            /* 杜比视界 Profile 8.4 / 10.4 使用 HLG 兼容层，禁止误走 PQ 映射。 */
            mode.tonemap_hlg = true;
            mode.bt2020_gamut = true;
        } else {
            mode.tonemap_pq = true;
            mode.bt2020_gamut = true;
        }
        init_hdr_sdr_luts();
        return mode;
    }

    if (frame->colorspace == AVCOL_SPC_IPT_C2 || frame->colorspace == AVCOL_SPC_ICTCP ||
        decoder->stream_dovi_profile == 5) {
        mode.tonemap_dovi_ipt = true;
        mode.bt2020_gamut = true;
        init_hdr_sdr_luts();
        return mode;
    }

    if (frame->color_trc == AVCOL_TRC_SMPTE2084) {
        mode.tonemap_pq = true;
        mode.bt2020_gamut =
            frame->color_primaries == AVCOL_PRI_BT2020 ||
            frame->colorspace == AVCOL_SPC_BT2020_NCL ||
            frame->colorspace == AVCOL_SPC_BT2020_CL;
        init_hdr_sdr_luts();
    } else if (frame->color_trc == AVCOL_TRC_ARIB_STD_B67) {
        mode.tonemap_hlg = true;
        mode.bt2020_gamut =
            frame->color_primaries == AVCOL_PRI_BT2020 ||
            frame->colorspace == AVCOL_SPC_BT2020_NCL ||
            frame->colorspace == AVCOL_SPC_BT2020_CL;
        init_hdr_sdr_luts();
    }
    return mode;
}

static int32_t verify_frame(ApHevcDecoder *decoder, ApHevcFrame *output)
{
    AVFrame *frame = decoder->frame;
    if (frame->width <= 0 || frame->width > AP_MAX_WIDTH || frame->height <= 0 || frame->height > AP_MAX_HEIGHT ||
        (int64_t)frame->width * frame->height > AP_MAX_PIXELS)
        return set_error(decoder, AP_HEVC_BOUNDS, "Video frame exceeds supported dimensions", 0);

    bool jpeg_full = false;
    int bits = pixel_bit_depth((enum AVPixelFormat)frame->format, &jpeg_full);
    if (bits == 0) {
        snprintf(decoder->error, sizeof(decoder->error), "Unsupported software video pixel format=%d", frame->format);
        return AP_HEVC_FORMAT;
    }

    if (decoder->dvd) {
        if (bits != 8 || frame->width > 720 || frame->height > 576 || has_hdr_metadata(frame))
            return set_error(decoder, AP_HEVC_FORMAT, "DVD video must be 8-bit SD MPEG-2", 0);
        if (frame->colorspace == AVCOL_SPC_UNSPECIFIED)
            frame->colorspace = frame->height > 480 ? AVCOL_SPC_BT470BG : AVCOL_SPC_SMPTE170M;
        if (frame->color_range == AVCOL_RANGE_UNSPECIFIED) frame->color_range = AVCOL_RANGE_MPEG;
    } else {
        /* 相机原片（如 Sony A7M5/FX3/A7S3 10-bit 4:2:2）常见未显式标注色彩矩阵或全范围 pc，按分辨率与格式补全默认值。 */
        if (jpeg_full)
            frame->color_range = AVCOL_RANGE_JPEG;
        else if (frame->color_range == AVCOL_RANGE_UNSPECIFIED)
            frame->color_range = AVCOL_RANGE_MPEG;

        if (frame->colorspace == AVCOL_SPC_UNSPECIFIED) {
            bool is_hd_or_above = frame->width >= 1280 || frame->height >= 720;
            frame->colorspace = is_hd_or_above ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
        }
    }

    if (frame->flags & AV_FRAME_FLAG_CORRUPT)
        return set_error(decoder, AP_HEVC_CODEC, "Decoded video frame is corrupt", 0);

    *output = (ApHevcFrame) {
        .width = frame->width,
        .height = frame->height,
        .pts_us = frame->best_effort_timestamp,
        .source_bit_depth = bits,
        .color_matrix = frame->colorspace,
        .color_range = frame->color_range,
    };
    return AP_HEVC_OK;
}

int32_t ap_hevc_receive(ApHevcDecoder *decoder, ApHevcFrame *output)
{
    if (!decoder || !output)
        return AP_HEVC_INVALID;
    *output = (ApHevcFrame){ 0 };
    decoder->error[0] = 0;
    decoder->frame_available = false;
    av_frame_unref(decoder->frame);
    int32_t status = codec_result(decoder, avcodec_receive_frame(decoder->codec, decoder->frame), "Video receive frame");
    if (status == AP_HEVC_OK) {
        status = verify_frame(decoder, output);
        decoder->frame_available = status == AP_HEVC_OK;
        if (!decoder->frame_available)
            av_frame_unref(decoder->frame);
    }
    return status;
}

static void mat3_mul(const double a[9], const double b[9], double out[9])
{
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            out[r * 3 + c] = a[r * 3 + 0] * b[0 * 3 + c] +
                             a[r * 3 + 1] * b[1 * 3 + c] +
                             a[r * 3 + 2] * b[2 * 3 + c];
        }
    }
}

static bool supports_dovi_ipt_direct(enum AVPixelFormat fmt)
{
    switch (fmt) {
    case AV_PIX_FMT_YUV420P10LE:
    case AV_PIX_FMT_YUV422P10LE:
    case AV_PIX_FMT_YUV444P10LE:
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUV444P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_NV21:
        return true;
    default:
        return false;
    }
}

static float eval_dovi_mmr(const AVDOVIReshapingCurve *curve, int piece, double denom,
                           float s0, float s1, float s2)
{
    double acc = (double)curve->mmr_constant[piece] / denom;
    int order = curve->mmr_order[piece];
    if (order > 3) order = 3;
    double p0 = s0, p1 = s1, p2 = s2;
    double p01 = s0 * s1, p02 = s0 * s2, p12 = s1 * s2, p012 = p01 * s2;
    double b0 = p0, b1 = p1, b2 = p2, b01 = p01, b02 = p02, b12 = p12, b012 = p012;
    for (int k = 0; k < order; k++) {
        const int64_t *co = curve->mmr_coef[piece][k];
        acc += ((double)co[0] * b0 + (double)co[1] * b1 + (double)co[2] * b2 +
                (double)co[3] * b01 + (double)co[4] * b02 + (double)co[5] * b12 +
                (double)co[6] * b012) / denom;
        b0 *= p0; b1 *= p1; b2 *= p2;
        b01 *= p01; b02 *= p02; b12 *= p12; b012 *= p012;
    }
    if (acc < 0.0) acc = 0.0;
    if (acc > 1.0) acc = 1.0;
    return (float)acc;
}

static int find_dovi_piece(const AVDOVIReshapingCurve *curve, int val)
{
    int pieces = (int)curve->num_pivots - 1;
    if (pieces <= 1) return 0;
    if (pieces > AV_DOVI_MAX_PIECES) pieces = AV_DOVI_MAX_PIECES;
    for (int p = 0; p < pieces; p++) {
        if (val <= (int)curve->pivots[p + 1]) return p;
    }
    return pieces - 1;
}

/* 将 Dolby Vision Profile 5 (IPTPQc2) 10-bit/8-bit YUV 帧按 RPU 重塑曲线与矩阵准确映射至 sRGB RGBA8888。 */
static int32_t write_dovi_ipt_rgba(ApHevcDecoder *decoder, const AVFrame *frame, uint8_t *rgba, int stride, int out_w, int out_h)
{
    const enum AVPixelFormat fmt = (enum AVPixelFormat)frame->format;
    const int src_w = frame->width;
    const int src_h = frame->height;
    const bool is_10bit = (fmt == AV_PIX_FMT_YUV420P10LE || fmt == AV_PIX_FMT_YUV422P10LE ||
                           fmt == AV_PIX_FMT_YUV444P10LE || fmt == AV_PIX_FMT_P010LE);
    const bool is_semi = (fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_NV21 || fmt == AV_PIX_FMT_P010LE);
    const bool is_nv21 = (fmt == AV_PIX_FMT_NV21);
    const bool is_p010 = (fmt == AV_PIX_FMT_P010LE);
    const int sub_x = (fmt == AV_PIX_FMT_YUV444P10LE || fmt == AV_PIX_FMT_YUV444P || fmt == AV_PIX_FMT_YUVJ444P) ? 0 : 1;
    const int sub_y = (fmt == AV_PIX_FMT_YUV420P10LE || fmt == AV_PIX_FMT_P010LE ||
                       fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_NV12 ||
                       fmt == AV_PIX_FMT_NV21) ? 1 : 0;

    /* 默认标准 IPTPQc2 -> LMS_PQ 与逆串扰矩阵（RPU 缺失或无自定义矩阵时兜底）。 */
    double ycc2rgb[9] = {
        1.0,  799.0 / 8192.0,  1681.0 / 8192.0,
        1.0, -933.0 / 8192.0,  1091.0 / 8192.0,
        1.0,  267.0 / 8192.0, -5545.0 / 8192.0
    };
    double ycc_off[3] = { 0.0, 0.5, 0.5 };
    double rgb2lms[9] = {
        17081.0 / 16384.0,  -349.0 / 16384.0,  -349.0 / 16384.0,
         -349.0 / 16384.0, 17081.0 / 16384.0,  -349.0 / 16384.0,
         -349.0 / 16384.0,  -349.0 / 16384.0, 17081.0 / 16384.0
    };

    const AVDOVIDataMapping *mapping = NULL;
    double coef_denom = (double)(1LL << 23);
    int bl_bits = is_10bit ? 10 : 8;
    const AVFrameSideData *dovi_sd = av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_METADATA);
    if (dovi_sd && dovi_sd->size >= sizeof(AVDOVIMetadata)) {
        const AVDOVIMetadata *dovi = (const AVDOVIMetadata *)dovi_sd->data;
        const AVDOVIRpuDataHeader *hdr = av_dovi_get_header(dovi);
        const AVDOVIColorMetadata *color = av_dovi_get_color(dovi);
        mapping = av_dovi_get_mapping(dovi);
        if (hdr->coef_log2_denom >= 1 && hdr->coef_log2_denom <= 40)
            coef_denom = (double)(1LL << hdr->coef_log2_denom);
        if (hdr->bl_bit_depth >= 8 && hdr->bl_bit_depth <= 12)
            bl_bits = hdr->bl_bit_depth;
        if (color->signal_color_space == 2 && color->ycc_to_rgb_matrix[0].den != 0) {
            for (int i = 0; i < 9; i++) {
                ycc2rgb[i] = av_q2d(color->ycc_to_rgb_matrix[i]);
                rgb2lms[i] = av_q2d(color->rgb_to_lms_matrix[i]);
            }
            for (int i = 0; i < 3; i++)
                ycc_off[i] = av_q2d(color->ycc_to_rgb_offset[i]);
        }
    }

    /* 预乘线性光矩阵：M_total = M_bt2020_to_bt709 * M_lms_to_bt2020_nocross * M_rgb2lms_rpu。
     * 遵循 FFmpeg dovi_meta.h / libplacebo 规范：RPU 的 rgb_to_lms_matrix 已包含逆串扰矩阵，
     * 后续必须使用无串扰 Hunt-Pointer-Estevez BT.2020 LMS->RGB 逆矩阵，禁止叠加 4% BT.2100 串扰导致过饱和偏色。 */
    static const double m_lms_to_bt2020[9] = {
         3.0645373943489687, -2.1660878423801795,  0.1015504480312105,
        -0.6561518664426473,  1.7855893045289786, -0.1294374380863312,
         0.0173611775268291, -0.0472450578766201,  1.0298838803497909
    };
    static const double m_bt2020_to_bt709[9] = {
         1.6604910021084354, -0.5876411387885495, -0.0728498633198858,
        -0.1245504745215907,  1.1328998971259603, -0.0083494226043695,
        -0.0181507633549053, -0.1005788980080074,  1.1187296613629127
    };
    double m_tmp[9], m_total_d[9];
    mat3_mul(m_lms_to_bt2020, rgb2lms, m_tmp);
    mat3_mul(m_bt2020_to_bt709, m_tmp, m_total_d);
    const double exposure_scale = (double)resolve_hdr_exposure_scale(decoder);
    float m_ycc[9], m_tot[9], off_f[3];
    for (int i = 0; i < 9; i++) {
        m_ycc[i] = (float)ycc2rgb[i];
        m_tot[i] = (float)(m_total_d[i] * exposure_scale);
    }
    for (int i = 0; i < 3; i++) off_f[i] = (float)ycc_off[i];

    /* 预计算 10-bit (1024 项) 多项式重塑查找表；若存在 MMR 片元则动态按三通道求值。 */
    const int lut_max = is_10bit ? 1023 : 255;
    const double inv_bl = 1.0 / (double)((1 << bl_bits) - 1);
    float poly_lut[3][1024];
    bool has_mmr[3] = { false, false, false };
    for (int c = 0; c < 3; c++) {
        if (mapping && mapping->curves[c].num_pivots >= 2) {
            const AVDOVIReshapingCurve *cv = &mapping->curves[c];
            int pieces = (int)cv->num_pivots - 1;
            if (pieces > AV_DOVI_MAX_PIECES) pieces = AV_DOVI_MAX_PIECES;
            for (int p = 0; p < pieces; p++) {
                if (cv->mapping_idc[p] == AV_DOVI_MAPPING_MMR) has_mmr[c] = true;
            }
            for (int v = 0; v <= lut_max; v++) {
                int pv = is_10bit ? v : ((v * ((1 << bl_bits) - 1) + 127) / 255);
                int p = find_dovi_piece(cv, pv);
                double x = (double)pv * inv_bl;
                double y;
                if (cv->mapping_idc[p] == AV_DOVI_MAPPING_POLYNOMIAL) {
                    double c0 = (double)cv->poly_coef[p][0] / coef_denom;
                    double c1 = (double)cv->poly_coef[p][1] / coef_denom;
                    double c2 = cv->poly_order[p] >= 2 ? (double)cv->poly_coef[p][2] / coef_denom : 0.0;
                    y = c0 + x * (c1 + x * c2);
                } else {
                    y = x;
                }
                if (y < 0.0) y = 0.0;
                if (y > 1.0) y = 1.0;
                poly_lut[c][v] = (float)y;
            }
        } else {
            for (int v = 0; v <= lut_max; v++)
                poly_lut[c][v] = (float)v / (float)lut_max;
        }
    }

    const bool any_mmr = has_mmr[0] || has_mmr[1] || has_mmr[2];
    const float inv_sample = 1.0f / (float)lut_max;
    const int cw = (src_w + sub_x) >> sub_x;
    const int ch = (src_h + sub_y) >> sub_y;
    const bool one_to_one = (out_w == src_w && out_h == src_h);
    const size_t row_bytes = (size_t)out_w * 4;
    ApSlicePool *pool = ap_ensure_slice_pool(decoder, row_bytes, false);
    if (!pool) return AP_HEVC_MEMORY;
    if (!one_to_one && !ap_slice_pool_ensure_luts(pool, src_w, out_w, sub_x))
        return AP_HEVC_MEMORY;
    const int *sx_lut = one_to_one ? NULL : pool->sx_lut;
    const int *cx_lut = one_to_one ? NULL : pool->cx_lut;
    uint8_t *row_buf = pool->row_bufs[0];

    for (int y = 0; y < out_h; y++) {
        int sy = one_to_one ? y : (int)(((int64_t)y * src_h) / out_h);
        if (sy >= src_h) sy = src_h - 1;
        int cy = sy >> sub_y;
        if (cy >= ch) cy = ch - 1;
        uint8_t *dst_row = rgba + (size_t)y * (size_t)stride;

        const uint8_t *y8 = frame->data[0] + (ptrdiff_t)sy * (ptrdiff_t)frame->linesize[0];
        const uint8_t *u8 = frame->data[1] + (ptrdiff_t)cy * (ptrdiff_t)frame->linesize[1];
        const uint8_t *v8 = is_semi ? NULL : (frame->data[2] + (ptrdiff_t)cy * (ptrdiff_t)frame->linesize[2]);
        const uint16_t *y16 = (const uint16_t *)y8;
        const uint16_t *u16 = (const uint16_t *)u8;
        const uint16_t *v16 = (const uint16_t *)v8;

        for (int x = 0; x < out_w; x++) {
            int sx = one_to_one ? x : sx_lut[x];
            int cx = one_to_one ? (x >> sub_x) : cx_lut[x];
            if (cx >= cw) cx = cw - 1;

            int raw0, raw1, raw2;
            if (is_10bit) {
                if (is_p010) {
                    raw0 = (y16[sx] >> 6) & 1023;
                    raw1 = (u16[cx * 2] >> 6) & 1023;
                    raw2 = (u16[cx * 2 + 1] >> 6) & 1023;
                } else {
                    raw0 = y16[sx] & 1023;
                    raw1 = u16[cx] & 1023;
                    raw2 = v16[cx] & 1023;
                }
            } else {
                raw0 = y8[sx];
                if (is_semi) {
                    raw1 = u8[cx * 2 + (is_nv21 ? 1 : 0)];
                    raw2 = u8[cx * 2 + (is_nv21 ? 0 : 1)];
                } else {
                    raw1 = u8[cx];
                    raw2 = v8[cx];
                }
            }

            float i_val = poly_lut[0][raw0];
            float p_val = poly_lut[1][raw1];
            float t_val = poly_lut[2][raw2];
            if (any_mmr && mapping) {
                float s0 = raw0 * inv_sample;
                float s1 = raw1 * inv_sample;
                float s2 = raw2 * inv_sample;
                if (has_mmr[0]) {
                    int p = find_dovi_piece(&mapping->curves[0], raw0);
                    if (mapping->curves[0].mapping_idc[p] == AV_DOVI_MAPPING_MMR)
                        i_val = eval_dovi_mmr(&mapping->curves[0], p, coef_denom, s0, s1, s2);
                }
                if (has_mmr[1]) {
                    int p = find_dovi_piece(&mapping->curves[1], raw1);
                    if (mapping->curves[1].mapping_idc[p] == AV_DOVI_MAPPING_MMR)
                        p_val = eval_dovi_mmr(&mapping->curves[1], p, coef_denom, s0, s1, s2);
                }
                if (has_mmr[2]) {
                    int p = find_dovi_piece(&mapping->curves[2], raw2);
                    if (mapping->curves[2].mapping_idc[p] == AV_DOVI_MAPPING_MMR)
                        t_val = eval_dovi_mmr(&mapping->curves[2], p, coef_denom, s0, s1, s2);
                }
            }

            float ci = i_val - off_f[0];
            float cp = p_val - off_f[1];
            float ct = t_val - off_f[2];

            float l_pq = m_ycc[0] * ci + m_ycc[1] * cp + m_ycc[2] * ct;
            float m_pq = m_ycc[3] * ci + m_ycc[4] * cp + m_ycc[5] * ct;
            float s_pq = m_ycc[6] * ci + m_ycc[7] * cp + m_ycc[8] * ct;

            int li = (int)(l_pq * 4095.0f + 0.5f);
            int mi = (int)(m_pq * 4095.0f + 0.5f);
            int si = (int)(s_pq * 4095.0f + 0.5f);
            li = li < 0 ? 0 : (li > 4095 ? 4095 : li);
            mi = mi < 0 ? 0 : (mi > 4095 ? 4095 : mi);
            si = si < 0 ? 0 : (si > 4095 ? 4095 : si);

            float ll = g_pq_lin_4096[li];
            float ml = g_pq_lin_4096[mi];
            float sl = g_pq_lin_4096[si];

            float r709 = m_tot[0] * ll + m_tot[1] * ml + m_tot[2] * sl;
            float g709 = m_tot[3] * ll + m_tot[4] * ml + m_tot[5] * sl;
            float b709 = m_tot[6] * ll + m_tot[7] * ml + m_tot[8] * sl;
            tonemap_bt709_linear_to_rgba(r709, g709, b709, 0.60f, row_buf + (size_t)x * 4);
        }
        memcpy(dst_row, row_buf, row_bytes);
    }
    return AP_HEVC_OK;
}

static inline uint8_t clamp_u8_i32(int32_t v)
{
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

typedef enum SdrYuvKind {
    SDR_YUV_8_PLANAR = 0,
    SDR_YUV_8_NV12 = 1,
    SDR_YUV_8_NV21 = 2,
    SDR_YUV_10_PLANAR = 3,
    SDR_YUV_10_P010 = 4,
    SDR_YUV_12_PLANAR = 5
} SdrYuvKind;

static bool supports_sdr_yuv_direct(enum AVPixelFormat fmt)
{
    switch (fmt) {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUV422P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUV444P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_NV21:
    case AV_PIX_FMT_YUV420P10LE:
    case AV_PIX_FMT_YUV422P10LE:
    case AV_PIX_FMT_YUV444P10LE:
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_YUV420P12LE:
    case AV_PIX_FMT_YUV422P12LE:
    case AV_PIX_FMT_YUV444P12LE:
        return true;
    default:
        return false;
    }
}

typedef struct SdrSliceCtx {
    const AVFrame *frame;
    uint8_t *rgba;
    int stride, src_w, src_h, out_w, out_h, cw, ch, sub_x, sub_y;
    SdrYuvKind kind;
    bool one_to_one;
    int32_t y_off, c_off, c_y, c_rv, c_gu, c_gv, c_bu, bias, shift;
    const int *sx_lut;
    const int *cx_lut;
} SdrSliceCtx;

static void sdr_slice_worker(void *arg, int slice_idx, int total_slices, uint8_t *row_buf)
{
    const SdrSliceCtx *c = (const SdrSliceCtx *)arg;
    const int y0 = (c->out_h * slice_idx) / total_slices;
    const int y1 = (c->out_h * (slice_idx + 1)) / total_slices;
    const size_t row_bytes = (size_t)c->out_w * 4;
    const int32_t y_off = c->y_off, c_off = c->c_off;
    const int32_t c_y = c->c_y, c_rv = c->c_rv, c_gu = c->c_gu, c_gv = c->c_gv, c_bu = c->c_bu;
    const int32_t bias = c->bias, shift = c->shift;
    const int out_w = c->out_w;
    const int cw = c->cw;
    const int sub_x = c->sub_x;
    const bool one_to_one = c->one_to_one;
    const int *sx_lut = c->sx_lut;
    const int *cx_lut = c->cx_lut;

    for (int y = y0; y < y1; y++) {
        int sy = one_to_one ? y : (int)(((int64_t)y * c->src_h) / c->out_h);
        if (sy >= c->src_h) sy = c->src_h - 1;
        int cy = sy >> c->sub_y;
        if (cy >= c->ch) cy = c->ch - 1;
        uint8_t *dst_row = c->rgba + (size_t)y * (size_t)c->stride;
        const uint8_t *y8 = c->frame->data[0] + (ptrdiff_t)sy * (ptrdiff_t)c->frame->linesize[0];
        const uint8_t *u8 = c->frame->data[1] + (ptrdiff_t)cy * (ptrdiff_t)c->frame->linesize[1];
        const uint8_t *v8 = (c->kind == SDR_YUV_8_NV12 || c->kind == SDR_YUV_8_NV21 || c->kind == SDR_YUV_10_P010)
            ? NULL : (c->frame->data[2] + (ptrdiff_t)cy * (ptrdiff_t)c->frame->linesize[2]);

        switch (c->kind) {
        case SDR_YUV_8_PLANAR:
            if (one_to_one) {
                for (int x = 0; x < out_w; x++) {
                    int cx = x >> sub_x;
                    if (cx >= cw) cx = cw - 1;
                    int32_t dy = ((int32_t)y8[x] - y_off) * c_y + bias;
                    int32_t du = (int32_t)u8[cx] - c_off;
                    int32_t dv = (int32_t)v8[cx] - c_off;
                    uint8_t *p = row_buf + (size_t)x * 4;
                    p[0] = clamp_u8_i32((dy + c_rv * dv) >> shift);
                    p[1] = clamp_u8_i32((dy + c_gu * du + c_gv * dv) >> shift);
                    p[2] = clamp_u8_i32((dy + c_bu * du) >> shift);
                    p[3] = 255;
                }
            } else {
                for (int x = 0; x < out_w; x++) {
                    int sx = sx_lut[x], cx = cx_lut[x];
                    int32_t dy = ((int32_t)y8[sx] - y_off) * c_y + bias;
                    int32_t du = (int32_t)u8[cx] - c_off;
                    int32_t dv = (int32_t)v8[cx] - c_off;
                    uint8_t *p = row_buf + (size_t)x * 4;
                    p[0] = clamp_u8_i32((dy + c_rv * dv) >> shift);
                    p[1] = clamp_u8_i32((dy + c_gu * du + c_gv * dv) >> shift);
                    p[2] = clamp_u8_i32((dy + c_bu * du) >> shift);
                    p[3] = 255;
                }
            }
            break;
        case SDR_YUV_8_NV12:
        case SDR_YUV_8_NV21: {
            const int u_off = (c->kind == SDR_YUV_8_NV21) ? 1 : 0;
            const int v_off = 1 - u_off;
            for (int x = 0; x < out_w; x++) {
                int sx = one_to_one ? x : sx_lut[x];
                int cx = one_to_one ? (x >> sub_x) : cx_lut[x];
                if (cx >= cw) cx = cw - 1;
                int32_t dy = ((int32_t)y8[sx] - y_off) * c_y + bias;
                int32_t du = (int32_t)u8[cx * 2 + u_off] - c_off;
                int32_t dv = (int32_t)u8[cx * 2 + v_off] - c_off;
                uint8_t *p = row_buf + (size_t)x * 4;
                p[0] = clamp_u8_i32((dy + c_rv * dv) >> shift);
                p[1] = clamp_u8_i32((dy + c_gu * du + c_gv * dv) >> shift);
                p[2] = clamp_u8_i32((dy + c_bu * du) >> shift);
                p[3] = 255;
            }
            break;
        }
        case SDR_YUV_10_PLANAR: {
            const uint16_t *y16 = (const uint16_t *)y8;
            const uint16_t *u16 = (const uint16_t *)u8;
            const uint16_t *v16 = (const uint16_t *)v8;
            if (one_to_one) {
                for (int x = 0; x < out_w; x++) {
                    int cx = x >> sub_x;
                    if (cx >= cw) cx = cw - 1;
                    int32_t dy = ((int32_t)(y16[x] & 1023) - y_off) * c_y + bias;
                    int32_t du = (int32_t)(u16[cx] & 1023) - c_off;
                    int32_t dv = (int32_t)(v16[cx] & 1023) - c_off;
                    uint8_t *p = row_buf + (size_t)x * 4;
                    p[0] = clamp_u8_i32((dy + c_rv * dv) >> shift);
                    p[1] = clamp_u8_i32((dy + c_gu * du + c_gv * dv) >> shift);
                    p[2] = clamp_u8_i32((dy + c_bu * du) >> shift);
                    p[3] = 255;
                }
            } else {
                for (int x = 0; x < out_w; x++) {
                    int sx = sx_lut[x], cx = cx_lut[x];
                    int32_t dy = ((int32_t)(y16[sx] & 1023) - y_off) * c_y + bias;
                    int32_t du = (int32_t)(u16[cx] & 1023) - c_off;
                    int32_t dv = (int32_t)(v16[cx] & 1023) - c_off;
                    uint8_t *p = row_buf + (size_t)x * 4;
                    p[0] = clamp_u8_i32((dy + c_rv * dv) >> shift);
                    p[1] = clamp_u8_i32((dy + c_gu * du + c_gv * dv) >> shift);
                    p[2] = clamp_u8_i32((dy + c_bu * du) >> shift);
                    p[3] = 255;
                }
            }
            break;
        }
        case SDR_YUV_10_P010: {
            const uint16_t *y16 = (const uint16_t *)y8;
            const uint16_t *u16 = (const uint16_t *)u8;
            for (int x = 0; x < out_w; x++) {
                int sx = one_to_one ? x : sx_lut[x];
                int cx = one_to_one ? (x >> sub_x) : cx_lut[x];
                if (cx >= cw) cx = cw - 1;
                int32_t dy = ((int32_t)((y16[sx] >> 6) & 1023) - y_off) * c_y + bias;
                int32_t du = (int32_t)((u16[cx * 2] >> 6) & 1023) - c_off;
                int32_t dv = (int32_t)((u16[cx * 2 + 1] >> 6) & 1023) - c_off;
                uint8_t *p = row_buf + (size_t)x * 4;
                p[0] = clamp_u8_i32((dy + c_rv * dv) >> shift);
                p[1] = clamp_u8_i32((dy + c_gu * du + c_gv * dv) >> shift);
                p[2] = clamp_u8_i32((dy + c_bu * du) >> shift);
                p[3] = 255;
            }
            break;
        }
        case SDR_YUV_12_PLANAR: {
            const uint16_t *y16 = (const uint16_t *)y8;
            const uint16_t *u16 = (const uint16_t *)u8;
            const uint16_t *v16 = (const uint16_t *)v8;
            for (int x = 0; x < out_w; x++) {
                int sx = one_to_one ? x : sx_lut[x];
                int cx = one_to_one ? (x >> sub_x) : cx_lut[x];
                if (cx >= cw) cx = cw - 1;
                int32_t dy = ((int32_t)((y16[sx] & 4095) >> 2) - y_off) * c_y + bias;
                int32_t du = (int32_t)((u16[cx] & 4095) >> 2) - c_off;
                int32_t dv = (int32_t)((v16[cx] & 4095) >> 2) - c_off;
                uint8_t *p = row_buf + (size_t)x * 4;
                p[0] = clamp_u8_i32((dy + c_rv * dv) >> shift);
                p[1] = clamp_u8_i32((dy + c_gu * du + c_gv * dv) >> shift);
                p[2] = clamp_u8_i32((dy + c_bu * du) >> shift);
                p[3] = 255;
            }
            break;
        }
        }
        memcpy(dst_row, row_buf, row_bytes);
    }
}

/* 8/10/12-bit SDR/Log 相机素材（含 Sony FX3/FX6/A7S3 4:2:2、ProRes、DNxHR）持久化 4 线程定点 YUV->RGBA 直通，
 * 逐行写入 L1 缓冲再整行 memcpy 至 WC 显存，绕过单线程 sws_scale 直写显存瓶颈。 */
static int32_t write_sdr_yuv_rgba(ApHevcDecoder *decoder, const AVFrame *frame, uint8_t *rgba, int stride, int out_w, int out_h)
{
    const enum AVPixelFormat fmt = (enum AVPixelFormat)frame->format;
    const int src_w = frame->width;
    const int src_h = frame->height;
    SdrYuvKind kind;
    int sub_x = 1, sub_y = 1;
    bool is_8bit = true;
    switch (fmt) {
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P: kind = SDR_YUV_8_PLANAR; sub_x = 1; sub_y = 1; break;
    case AV_PIX_FMT_YUV422P: case AV_PIX_FMT_YUVJ422P: kind = SDR_YUV_8_PLANAR; sub_x = 1; sub_y = 0; break;
    case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P: kind = SDR_YUV_8_PLANAR; sub_x = 0; sub_y = 0; break;
    case AV_PIX_FMT_NV12: kind = SDR_YUV_8_NV12; sub_x = 1; sub_y = 1; break;
    case AV_PIX_FMT_NV21: kind = SDR_YUV_8_NV21; sub_x = 1; sub_y = 1; break;
    case AV_PIX_FMT_YUV420P10LE: kind = SDR_YUV_10_PLANAR; sub_x = 1; sub_y = 1; is_8bit = false; break;
    case AV_PIX_FMT_YUV422P10LE: kind = SDR_YUV_10_PLANAR; sub_x = 1; sub_y = 0; is_8bit = false; break;
    case AV_PIX_FMT_YUV444P10LE: kind = SDR_YUV_10_PLANAR; sub_x = 0; sub_y = 0; is_8bit = false; break;
    case AV_PIX_FMT_P010LE: kind = SDR_YUV_10_P010; sub_x = 1; sub_y = 1; is_8bit = false; break;
    case AV_PIX_FMT_YUV420P12LE: kind = SDR_YUV_12_PLANAR; sub_x = 1; sub_y = 1; is_8bit = false; break;
    case AV_PIX_FMT_YUV422P12LE: kind = SDR_YUV_12_PLANAR; sub_x = 1; sub_y = 0; is_8bit = false; break;
    case AV_PIX_FMT_YUV444P12LE: kind = SDR_YUV_12_PLANAR; sub_x = 0; sub_y = 0; is_8bit = false; break;
    default: return AP_HEVC_FORMAT;
    }

    const bool full_range = (frame->color_range == AVCOL_RANGE_JPEG) ||
        fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUVJ422P || fmt == AV_PIX_FMT_YUVJ444P;
    double cr_r = 1.574800, cb_g = -0.187324, cr_g = -0.468124, cb_b = 1.855600; /* BT.709 */
    if (frame->colorspace == AVCOL_SPC_BT2020_NCL || frame->colorspace == AVCOL_SPC_BT2020_CL) {
        cr_r = 1.474600; cb_g = -0.164553; cr_g = -0.571353; cb_b = 1.881400;
    } else if (frame->colorspace == AVCOL_SPC_BT470BG || frame->colorspace == AVCOL_SPC_SMPTE170M) {
        cr_r = 1.402000; cb_g = -0.344136; cr_g = -0.714136; cb_b = 1.772000;
    }

    const int shift = is_8bit ? 14 : 16;
    const double fp_scale = (double)(1 << shift);
    const double y_div = is_8bit ? (full_range ? 255.0 : 219.0) : (full_range ? 1023.0 : 876.0);
    const double c_div = is_8bit ? (full_range ? 255.0 : 224.0) : (full_range ? 1023.0 : 896.0);
    const double y_mul = (255.0 / y_div) * fp_scale;
    const double c_mul = (255.0 / c_div) * fp_scale;

    const bool one_to_one = (out_w == src_w && out_h == src_h);
    const int slices = ((int64_t)out_w * out_h >= 640 * 360) ? AP_SLICE_MAX : 1;
    ApSlicePool *pool = ap_ensure_slice_pool(decoder, (size_t)out_w * 4, slices > 1);
    if (!pool) return AP_HEVC_MEMORY;
    if (!one_to_one && !ap_slice_pool_ensure_luts(pool, src_w, out_w, sub_x))
        return AP_HEVC_MEMORY;

    SdrSliceCtx ctx = {
        .frame = frame,
        .rgba = rgba,
        .stride = stride,
        .src_w = src_w,
        .src_h = src_h,
        .out_w = out_w,
        .out_h = out_h,
        .cw = (src_w + sub_x) >> sub_x,
        .ch = (src_h + sub_y) >> sub_y,
        .sub_x = sub_x,
        .sub_y = sub_y,
        .kind = kind,
        .one_to_one = one_to_one,
        .y_off = full_range ? 0 : (is_8bit ? 16 : 64),
        .c_off = is_8bit ? 128 : 512,
        .c_y = (int32_t)llround(y_mul),
        .c_rv = (int32_t)llround(c_mul * cr_r),
        .c_gu = (int32_t)llround(c_mul * cb_g),
        .c_gv = (int32_t)llround(c_mul * cr_g),
        .c_bu = (int32_t)llround(c_mul * cb_b),
        .bias = 1 << (shift - 1),
        .shift = shift,
        .sx_lut = one_to_one ? NULL : pool->sx_lut,
        .cx_lut = one_to_one ? NULL : pool->cx_lut
    };
    ap_slice_pool_run(pool, slices, sdr_slice_worker, &ctx);
    return AP_HEVC_OK;
}

static bool supports_hdr10_yuv_direct(enum AVPixelFormat fmt)
{
    return fmt == AV_PIX_FMT_YUV420P10LE || fmt == AV_PIX_FMT_YUV422P10LE ||
           fmt == AV_PIX_FMT_YUV444P10LE || fmt == AV_PIX_FMT_P010LE;
}

typedef struct Hdr10SliceCtx {
    const AVFrame *frame;
    uint8_t *rgba;
    int stride, src_w, src_h, out_w, out_h, cw, ch, sub_x, sub_y;
    bool is_p010, one_to_one, convert_2020;
    float y_off, y_inv, c_inv, cr_r, cb_g, cr_g, cb_b, knee, exposure_scale;
    const float *lin_lut;
    const int *sx_lut;
    const int *cx_lut;
} Hdr10SliceCtx;

static void hdr10_slice_worker(void *arg, int slice_idx, int total_slices, uint8_t *row_buf)
{
    const Hdr10SliceCtx *c = (const Hdr10SliceCtx *)arg;
    const int y0 = (c->out_h * slice_idx) / total_slices;
    const int y1 = (c->out_h * (slice_idx + 1)) / total_slices;
    const size_t row_bytes = (size_t)c->out_w * 4;
    for (int y = y0; y < y1; y++) {
        int sy = c->one_to_one ? y : (int)(((int64_t)y * c->src_h) / c->out_h);
        if (sy >= c->src_h) sy = c->src_h - 1;
        int cy = sy >> c->sub_y;
        if (cy >= c->ch) cy = c->ch - 1;
        uint8_t *dst_row = c->rgba + (size_t)y * (size_t)c->stride;
        const uint16_t *y16 = (const uint16_t *)(c->frame->data[0] + (ptrdiff_t)sy * (ptrdiff_t)c->frame->linesize[0]);
        const uint16_t *u16 = (const uint16_t *)(c->frame->data[1] + (ptrdiff_t)cy * (ptrdiff_t)c->frame->linesize[1]);
        const uint16_t *v16 = c->is_p010 ? NULL : (const uint16_t *)(c->frame->data[2] + (ptrdiff_t)cy * (ptrdiff_t)c->frame->linesize[2]);

        for (int x = 0; x < c->out_w; x++) {
            int sx = c->one_to_one ? x : c->sx_lut[x];
            int cx = c->one_to_one ? (x >> c->sub_x) : c->cx_lut[x];
            if (cx >= c->cw) cx = c->cw - 1;

            int raw_y, raw_u, raw_v;
            if (c->is_p010) {
                raw_y = (y16[sx] >> 6) & 1023;
                raw_u = (u16[cx * 2] >> 6) & 1023;
                raw_v = (u16[cx * 2 + 1] >> 6) & 1023;
            } else {
                raw_y = y16[sx] & 1023;
                raw_u = u16[cx] & 1023;
                raw_v = v16[cx] & 1023;
            }

            float fy = (raw_y - c->y_off) * c->y_inv;
            float fu = (raw_u - 512.0f) * c->c_inv;
            float fv = (raw_v - 512.0f) * c->c_inv;
            float rn = fy + c->cr_r * fv;
            float gn = fy + c->cb_g * fu + c->cr_g * fv;
            float bn = fy + c->cb_b * fu;

            int ri = (int)(rn * 4095.0f + 0.5f);
            int gi = (int)(gn * 4095.0f + 0.5f);
            int bi = (int)(bn * 4095.0f + 0.5f);
            ri = ri < 0 ? 0 : (ri > 4095 ? 4095 : ri);
            gi = gi < 0 ? 0 : (gi > 4095 ? 4095 : gi);
            bi = bi < 0 ? 0 : (bi > 4095 ? 4095 : bi);

            float rl = c->lin_lut[ri] * c->exposure_scale;
            float gl = c->lin_lut[gi] * c->exposure_scale;
            float bl = c->lin_lut[bi] * c->exposure_scale;
            if (c->convert_2020) {
                float r709 =  1.660491f * rl - 0.587641f * gl - 0.072850f * bl;
                float g709 = -0.124550f * rl + 1.132900f * gl - 0.008349f * bl;
                float b709 = -0.018151f * rl - 0.100579f * gl + 1.118730f * bl;
                tonemap_bt709_linear_to_rgba(r709, g709, b709, c->knee, row_buf + (size_t)x * 4);
            } else {
                tonemap_bt709_linear_to_rgba(rl, gl, bl, c->knee, row_buf + (size_t)x * 4);
            }
        }
        memcpy(dst_row, row_buf, row_bytes);
    }
}

/* 10-bit PQ/HLG（含杜比视界 P7/P8 与 Sony FX3 HLG 10-bit 4:2:2）持久化 4 线程分片查表映射至 sRGB RGBA8888。 */
static int32_t write_hdr10_yuv_rgba(ApHevcDecoder *decoder, const AVFrame *frame, const ApFrameColorMode *mode,
                                    uint8_t *rgba, int stride, int out_w, int out_h)
{
    const enum AVPixelFormat fmt = (enum AVPixelFormat)frame->format;
    const int src_w = frame->width;
    const int src_h = frame->height;
    const bool is_p010 = (fmt == AV_PIX_FMT_P010LE);
    const int sub_x = (fmt == AV_PIX_FMT_YUV444P10LE) ? 0 : 1;
    const int sub_y = (fmt == AV_PIX_FMT_YUV420P10LE || fmt == AV_PIX_FMT_P010LE) ? 1 : 0;
    const bool full_range = (frame->color_range == AVCOL_RANGE_JPEG);
    const bool bt2020_yuv = mode->bt2020_gamut ||
                            frame->colorspace == AVCOL_SPC_BT2020_NCL ||
                            frame->colorspace == AVCOL_SPC_BT2020_CL;
    const bool one_to_one = (out_w == src_w && out_h == src_h);
    const int cw = (src_w + sub_x) >> sub_x;
    const int ch = (src_h + sub_y) >> sub_y;
    const int slices = ((int64_t)out_w * out_h >= 640 * 360) ? AP_SLICE_MAX : 1;
    ApSlicePool *pool = ap_ensure_slice_pool(decoder, (size_t)out_w * 4, slices > 1);
    if (!pool) return AP_HEVC_MEMORY;
    if (!one_to_one && !ap_slice_pool_ensure_luts(pool, src_w, out_w, sub_x))
        return AP_HEVC_MEMORY;

    Hdr10SliceCtx base = {
        .frame = frame,
        .rgba = rgba,
        .stride = stride,
        .src_w = src_w,
        .src_h = src_h,
        .out_w = out_w,
        .out_h = out_h,
        .cw = cw,
        .ch = ch,
        .sub_x = sub_x,
        .sub_y = sub_y,
        .is_p010 = is_p010,
        .one_to_one = one_to_one,
        .convert_2020 = mode->bt2020_gamut,
        .y_off = full_range ? 0.0f : 64.0f,
        .y_inv = full_range ? (1.0f / 1023.0f) : (1.0f / 876.0f),
        .c_inv = full_range ? (1.0f / 1023.0f) : (1.0f / 896.0f),
        .cr_r = bt2020_yuv ? 1.474600f : 1.574800f,
        .cb_g = bt2020_yuv ? -0.164553f : -0.187324f,
        .cr_g = bt2020_yuv ? -0.571353f : -0.468124f,
        .cb_b = bt2020_yuv ? 1.881400f : 1.855600f,
        .knee = mode->tonemap_pq ? 0.60f : 0.65f,
        .exposure_scale = resolve_hdr_exposure_scale(decoder),
        .lin_lut = mode->tonemap_pq ? g_pq_lin_4096 : g_hlg_lin_4096,
        .sx_lut = one_to_one ? NULL : pool->sx_lut,
        .cx_lut = one_to_one ? NULL : pool->cx_lut
    };
    ap_slice_pool_run(pool, slices, hdr10_slice_worker, &base);
    return AP_HEVC_OK;
}

static bool uses_direct_row_writer(const AVFrame *frame, const ApFrameColorMode *mode)
{
    const enum AVPixelFormat fmt = (enum AVPixelFormat)frame->format;
    if (mode->tonemap_dovi_ipt && supports_dovi_ipt_direct(fmt)) return true;
    if ((mode->tonemap_pq || mode->tonemap_hlg) && supports_hdr10_yuv_direct(fmt)) return true;
    if (!mode->tonemap_dovi_ipt && !mode->tonemap_pq && !mode->tonemap_hlg && supports_sdr_yuv_direct(fmt)) return true;
    return false;
}

static int32_t prepare_rgba_for_frame(ApHevcDecoder *decoder, const AVFrame *frame, ApFrameColorMode *out_mode)
{
    if (!frame || !frame->data[0] || frame->width <= 0 || frame->height <= 0)
        return set_error(decoder, AP_HEVC_INVALID, "No current video frame", 0);

    *out_mode = resolve_frame_color_mode(decoder, frame);
    compute_target_size(decoder, frame->width, frame->height, &decoder->out_width, &decoder->out_height);
    if (uses_direct_row_writer(frame, out_mode))
        return AP_HEVC_OK;

    const enum AVPixelFormat src_format = normalize_sws_format((enum AVPixelFormat)frame->format);
    if (decoder->scale && decoder->scale_width == frame->width && decoder->scale_height == frame->height &&
        decoder->scale_out_width == decoder->out_width && decoder->scale_out_height == decoder->out_height &&
        decoder->scale_format == src_format && decoder->scale_range == frame->color_range &&
        decoder->scale_matrix == frame->colorspace)
        return AP_HEVC_OK;
    decoder->scale = sws_getCachedContext(decoder->scale, frame->width, frame->height, src_format,
        decoder->out_width, decoder->out_height, AV_PIX_FMT_RGBA, SWS_FAST_BILINEAR, NULL, NULL, NULL);
    if (!decoder->scale)
        return set_error(decoder, AP_HEVC_MEMORY, "Create software video pixel converter", 0);

    int sws_cs = SWS_CS_ITU709;
    if (frame->colorspace == AVCOL_SPC_BT2020_NCL || frame->colorspace == AVCOL_SPC_BT2020_CL)
        sws_cs = SWS_CS_BT2020;
    else if (frame->colorspace == AVCOL_SPC_BT470BG || frame->colorspace == AVCOL_SPC_SMPTE170M)
        sws_cs = SWS_CS_ITU601;
    const int *matrix = sws_getCoefficients(sws_cs);
    sws_setColorspaceDetails(decoder->scale, matrix, frame->color_range == AVCOL_RANGE_JPEG,
                             matrix, 1, 0, 1 << 16, 1 << 16);
    decoder->scale_width = frame->width;
    decoder->scale_height = frame->height;
    decoder->scale_out_width = decoder->out_width;
    decoder->scale_out_height = decoder->out_height;
    decoder->scale_format = src_format;
    decoder->scale_range = frame->color_range;
    decoder->scale_matrix = frame->colorspace;
    return AP_HEVC_OK;
}

static int32_t write_rgba_for_frame(ApHevcDecoder *decoder, const AVFrame *frame, const ApFrameColorMode *mode,
                                    uint8_t *rgba, int stride)
{
    const int w = decoder->out_width;
    const int h = decoder->out_height;
    const enum AVPixelFormat fmt = (enum AVPixelFormat)frame->format;
    if (mode->tonemap_dovi_ipt && supports_dovi_ipt_direct(fmt))
        return write_dovi_ipt_rgba(decoder, frame, rgba, stride, w, h);
    if ((mode->tonemap_pq || mode->tonemap_hlg) && supports_hdr10_yuv_direct(fmt))
        return write_hdr10_yuv_rgba(decoder, frame, mode, rgba, stride, w, h);
    if (!mode->tonemap_dovi_ipt && !mode->tonemap_pq && !mode->tonemap_hlg && supports_sdr_yuv_direct(fmt))
        return write_sdr_yuv_rgba(decoder, frame, rgba, stride, w, h);

    uint8_t *planes[4] = { rgba, NULL, NULL, NULL };
    const int strides[4] = { stride, 0, 0, 0 };
    const int rows = sws_scale(decoder->scale, (const uint8_t *const *)frame->data, frame->linesize,
                               0, frame->height, planes, strides);
    if (rows != h)
        return set_error(decoder, AP_HEVC_FORMAT, "Convert complete RGBA video frame", rows);

    if (mode->tonemap_pq || mode->tonemap_hlg) {
        const float exposure_scale = resolve_hdr_exposure_scale(decoder);
        if (mode->bt2020_gamut) {
            const float *lin_lut = mode->tonemap_pq ? g_pq_lin_256 : g_hlg_lin_256;
            const float knee = mode->tonemap_pq ? 0.60f : 0.65f;
            for (int y = 0; y < h; y++) {
                uint8_t *row = rgba + (size_t)y * (size_t)stride;
                for (int x = 0; x < w; x++) {
                    float r2020 = lin_lut[row[0]] * exposure_scale;
                    float g2020 = lin_lut[row[1]] * exposure_scale;
                    float b2020 = lin_lut[row[2]] * exposure_scale;
                    float r709 =  1.660491f * r2020 - 0.587641f * g2020 - 0.072850f * b2020;
                    float g709 = -0.124550f * r2020 + 1.132900f * g2020 - 0.008349f * b2020;
                    float b709 = -0.018151f * r2020 - 0.100579f * g2020 + 1.118730f * b2020;
                    tonemap_bt709_linear_to_rgba(r709, g709, b709, knee, row);
                    row += 4;
                }
            }
        } else if (fabsf(exposure_scale - 1.0f) > 0.01f) {
            const float *lin_lut = mode->tonemap_pq ? g_pq_lin_256 : g_hlg_lin_256;
            const float knee = mode->tonemap_pq ? 0.60f : 0.65f;
            for (int y = 0; y < h; y++) {
                uint8_t *row = rgba + (size_t)y * (size_t)stride;
                for (int x = 0; x < w; x++) {
                    tonemap_bt709_linear_to_rgba(
                        lin_lut[row[0]] * exposure_scale,
                        lin_lut[row[1]] * exposure_scale,
                        lin_lut[row[2]] * exposure_scale,
                        knee, row);
                    row += 4;
                }
            }
        } else {
            const uint8_t *lut = mode->tonemap_pq ? g_pq_sdr_lut : g_hlg_sdr_lut;
            for (int y = 0; y < h; y++) {
                uint8_t *row = rgba + (size_t)y * (size_t)stride;
                for (int x = 0; x < w; x++) {
                    row[0] = lut[row[0]];
                    row[1] = lut[row[1]];
                    row[2] = lut[row[2]];
                    row += 4;
                }
            }
        }
    }
    return AP_HEVC_OK;
}

/* 供 autoplay_media_bridge.c 复用同一套 AVCodecContext + swscale + ANativeWindow 输出管道。 */
ApHevcDecoder *ap_internal_alloc_decoder_from_stream(const AVStream *stream, char *err_buf, size_t err_cap)
{
    const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "No FFmpeg decoder for video codec id=%d", stream->codecpar->codec_id);
        return NULL;
    }
    ApHevcDecoder *decoder = av_mallocz(sizeof(*decoder));
    if (!decoder) return NULL;
    decoder->codec = avcodec_alloc_context3(codec);
    decoder->frame = av_frame_alloc();
    decoder->packet = av_packet_alloc();
    if (!decoder->codec || !decoder->frame || !decoder->packet ||
        avcodec_parameters_to_context(decoder->codec, stream->codecpar) < 0) {
        ap_hevc_close(decoder);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Failed to initialize video decoder parameters");
        return NULL;
    }
    decoder->codec->max_pixels = AP_MAX_PIXELS;
    decoder->codec->pkt_timebase = stream->time_base;
    decoder->codec->thread_count = detect_decode_threads();
    decoder->codec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    if (codec->id == AV_CODEC_ID_HEVC ||
        (codec->id == AV_CODEC_ID_H264 && stream->codecpar->profile != AV_PROFILE_H264_HIGH_444_PREDICTIVE)) {
        decoder->codec->flags2 |= AV_CODEC_FLAG2_FAST;
    }
    const AVPacketSideData *dovi_sd = av_packet_side_data_get(
        stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
    if (dovi_sd && dovi_sd->data && dovi_sd->size >= sizeof(AVDOVIDecoderConfigurationRecord)) {
        const AVDOVIDecoderConfigurationRecord *cfg = (const AVDOVIDecoderConfigurationRecord *)dovi_sd->data;
        decoder->stream_dovi_profile = (int32_t)cfg->dv_profile;
    } else if (stream->codecpar->color_space == AVCOL_SPC_IPT_C2 ||
               stream->codecpar->color_space == AVCOL_SPC_ICTCP) {
        decoder->stream_dovi_profile = 5;
    }
    int status = avcodec_open2(decoder->codec, codec, NULL);
    if (status < 0) {
        if (err_buf && err_cap) {
            char msg[AV_ERROR_MAX_STRING_SIZE] = { 0 };
            av_strerror(status, msg, sizeof(msg));
            snprintf(err_buf, err_cap, "Open video decoder %s failed: %s", codec->name, msg);
        }
        ap_hevc_close(decoder);
        return NULL;
    }
    return decoder;
}

ApHevcDecoder *ap_internal_alloc_thumb_decoder_from_stream(const AVStream *stream, char *err_buf, size_t err_cap)
{
    const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "No FFmpeg decoder for thumb codec id=%d", stream->codecpar->codec_id);
        return NULL;
    }
    ApHevcDecoder *decoder = av_mallocz(sizeof(*decoder));
    if (!decoder) return NULL;
    decoder->codec = avcodec_alloc_context3(codec);
    decoder->frame = av_frame_alloc();
    decoder->packet = av_packet_alloc();
    if (!decoder->codec || !decoder->frame || !decoder->packet ||
        avcodec_parameters_to_context(decoder->codec, stream->codecpar) < 0) {
        ap_hevc_close(decoder);
        return NULL;
    }
    decoder->codec->max_pixels = AP_MAX_PIXELS;
    decoder->codec->pkt_timebase = stream->time_base;
    decoder->codec->thread_count = 4;
    decoder->codec->thread_type = FF_THREAD_SLICE;
    decoder->codec->skip_loop_filter = AVDISCARD_ALL;
    decoder->codec->skip_frame = AVDISCARD_NONKEY;
    decoder->codec->flags2 |= AV_CODEC_FLAG2_FAST;
    const AVPacketSideData *dovi_sd = av_packet_side_data_get(
        stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
    if (dovi_sd && dovi_sd->data && dovi_sd->size >= sizeof(AVDOVIDecoderConfigurationRecord)) {
        const AVDOVIDecoderConfigurationRecord *cfg = (const AVDOVIDecoderConfigurationRecord *)dovi_sd->data;
        decoder->stream_dovi_profile = (int32_t)cfg->dv_profile;
    } else if (stream->codecpar->color_space == AVCOL_SPC_IPT_C2 ||
               stream->codecpar->color_space == AVCOL_SPC_ICTCP) {
        decoder->stream_dovi_profile = 5;
    }
    if (avcodec_open2(decoder->codec, codec, NULL) < 0) {
        ap_hevc_close(decoder);
        return NULL;
    }
    return decoder;
}

void ap_internal_get_output_size(const ApHevcDecoder *decoder, int32_t *out_w, int32_t *out_h)
{
    if (!decoder) return;
    if (out_w) *out_w = decoder->out_width;
    if (out_h) *out_h = decoder->out_height;
}

void ap_internal_set_skip_nonkey(ApHevcDecoder *decoder, bool nonkey_only)
{
    if (decoder && decoder->codec)
        decoder->codec->skip_frame = nonkey_only ? AVDISCARD_NONKEY : AVDISCARD_DEFAULT;
}

void ap_internal_set_decode_pressure(ApHevcDecoder *decoder, int32_t level)
{
    if (!decoder) return;
    if (level < 0) level = 0;
    if (level > 2) level = 2;
    atomic_store_explicit(&decoder->desired_pressure, level, memory_order_relaxed);
}

static void apply_pending_decode_pressure(ApHevcDecoder *decoder)
{
    int32_t desired = atomic_load_explicit(&decoder->desired_pressure, memory_order_relaxed);
    if (desired == decoder->applied_pressure || !decoder->codec) return;
    decoder->applied_pressure = desired;
    if (desired == 0) {
        decoder->codec->skip_loop_filter = AVDISCARD_DEFAULT;
        decoder->codec->skip_frame = AVDISCARD_DEFAULT;
    } else if (desired == 1) {
        decoder->codec->skip_loop_filter = AVDISCARD_NONREF;
        decoder->codec->skip_frame = AVDISCARD_DEFAULT;
    } else {
        decoder->codec->skip_loop_filter = AVDISCARD_NONKEY;
        decoder->codec->skip_frame = AVDISCARD_NONREF;
    }
}

int32_t ap_internal_send_avpacket(ApHevcDecoder *decoder, const AVPacket *packet)
{
    if (!decoder) return AP_HEVC_INVALID;
    apply_pending_decode_pressure(decoder);
    return codec_result(decoder, avcodec_send_packet(decoder->codec, packet), "Container submit video packet");
}

AVFrame *ap_internal_frame(ApHevcDecoder *decoder) { return decoder ? decoder->frame : NULL; }
void ap_internal_set_frame_available(ApHevcDecoder *decoder, bool available) { if (decoder) decoder->frame_available = available; }
int32_t ap_internal_set_error(ApHevcDecoder *decoder, int32_t code, const char *msg, int native_err) { return set_error(decoder, code, msg, native_err); }

int32_t ap_hevc_set_output_size(ApHevcDecoder *decoder, int32_t max_width, int32_t max_height)
{
    if (!decoder)
        return AP_HEVC_INVALID;
    if (max_width < 0 || max_height < 0 || max_width > AP_MAX_WIDTH || max_height > AP_MAX_HEIGHT)
        return set_error(decoder, AP_HEVC_BOUNDS, "Invalid target video output size", 0);
    atomic_store_explicit(&decoder->max_out_width, max_width, memory_order_relaxed);
    atomic_store_explicit(&decoder->max_out_height, max_height, memory_order_relaxed);
    return AP_HEVC_OK;
}

int32_t ap_hevc_set_hdr_tone_map(ApHevcDecoder *decoder, int32_t enabled, float target_peak_nits)
{
    if (!decoder)
        return AP_HEVC_INVALID;
    atomic_store_explicit(&decoder->hdr_tonemap_bypass, enabled ? 0 : 1, memory_order_relaxed);
    int32_t peak = 0;
    if (isfinite(target_peak_nits) && target_peak_nits >= 80.0f) {
        float clamped = target_peak_nits > 1000.0f ? 1000.0f : target_peak_nits;
        peak = (int32_t)lroundf(clamped);
    }
    atomic_store_explicit(&decoder->hdr_target_peak_nits, peak, memory_order_relaxed);
    return AP_HEVC_OK;
}

int32_t ap_internal_copy_frame_rgba(ApHevcDecoder *decoder, const AVFrame *frame, uint8_t *rgba,
                                    int32_t stride, size_t capacity)
{
    if (!decoder || !frame || !rgba)
        return AP_HEVC_INVALID;
    ApFrameColorMode mode;
    const int32_t checked = prepare_rgba_for_frame(decoder, frame, &mode);
    if (checked != AP_HEVC_OK)
        return checked;
    if (stride < decoder->out_width * 4 || stride > 65536 || capacity / (size_t)stride < (size_t)decoder->out_height)
        return set_error(decoder, AP_HEVC_BOUNDS, "RGBA output buffer is too small", 0);
    return write_rgba_for_frame(decoder, frame, &mode, rgba, stride);
}

int32_t ap_hevc_copy_rgba(ApHevcDecoder *decoder, uint8_t *rgba, int32_t stride, size_t capacity)
{
    if (!decoder || !rgba)
        return AP_HEVC_INVALID;
    decoder->error[0] = 0;
    if (!decoder->frame_available)
        return set_error(decoder, AP_HEVC_INVALID, "No current video frame", 0);
    return ap_internal_copy_frame_rgba(decoder, decoder->frame, rgba, stride, capacity);
}

int32_t ap_hevc_set_surface(ApHevcDecoder *decoder, void *env, void *surface)
{
    if (!decoder)
        return AP_HEVC_INVALID;
    decoder->error[0] = 0;
    if (surface && !env)
        return set_error(decoder, AP_HEVC_INVALID, "A JNI environment is required to bind a Surface", 0);

    ANativeWindow *replacement = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    if (surface && !replacement)
        return set_error(decoder, AP_HEVC_SURFACE, "Could not acquire native HEVC window", 0);
    if (decoder->window)
        ANativeWindow_release(decoder->window);
    decoder->window = replacement;
    decoder->window_width = 0;
    decoder->window_height = 0;
    return AP_HEVC_OK;
}

/* 独立于 decoder->frame 的无锁呈现入口：允许解码线程与呈现线程并行运行。 */
int32_t ap_internal_present_frame(ApHevcDecoder *decoder, const AVFrame *frame)
{
    if (!decoder || !frame)
        return AP_HEVC_INVALID;
    if (!decoder->window)
        return set_error(decoder, AP_HEVC_SURFACE, "No native HEVC presentation window is bound", 0);

    ApFrameColorMode mode;
    int32_t status = prepare_rgba_for_frame(decoder, frame, &mode);
    if (status != AP_HEVC_OK)
        return status;

    const int target_w = decoder->out_width;
    const int target_h = decoder->out_height;
    if (decoder->window_width != target_w || decoder->window_height != target_h) {
        status = ANativeWindow_setBuffersGeometry(decoder->window, target_w, target_h, WINDOW_FORMAT_RGBA_8888);
        if (status != 0)
            return set_error(decoder, AP_HEVC_SURFACE, "Set native HEVC window RGBA8888 geometry", status);
        status = set_window_dataspace_compat(decoder->window, ADATASPACE_SRGB);
        if (status != 0)
            return set_error(decoder, AP_HEVC_SURFACE, "Set native HEVC window SDR dataspace", status);
        decoder->window_width = target_w;
        decoder->window_height = target_h;
    }

    /* 直通路径（SDR/Log 8/10/12-bit、HDR10/HLG 10-bit、杜比视界 P5）已在 L1 行缓冲拼齐再整行 memcpy 至 WC 显存；
     * 其余罕见像素格式（sws_scale 回退）一律先写入 RAM rgba_stage 再整块 memcpy，严禁 sws_scale 直写 WC 显存。 */
    const bool use_stage = !uses_direct_row_writer(frame, &mode);
    const size_t row_bytes = (size_t)target_w * 4;
    if (use_stage) {
        const size_t need = row_bytes * (size_t)target_h;
        if (decoder->rgba_stage_cap < need) {
            uint8_t *buf = av_malloc(need);
            if (!buf)
                return set_error(decoder, AP_HEVC_MEMORY, "Allocate RGBA staging buffer", 0);
            av_free(decoder->rgba_stage);
            decoder->rgba_stage = buf;
            decoder->rgba_stage_cap = need;
        }
        status = write_rgba_for_frame(decoder, frame, &mode, decoder->rgba_stage, (int)row_bytes);
        if (status != AP_HEVC_OK)
            return status;
    }

    ANativeWindow_Buffer buffer;
    status = ANativeWindow_lock(decoder->window, &buffer, NULL);
    if (status != 0)
        return set_error(decoder, AP_HEVC_SURFACE, "Lock native HEVC window", status);
    if (!buffer.bits || buffer.format != WINDOW_FORMAT_RGBA_8888 ||
        buffer.width != target_w || buffer.height != target_h ||
        buffer.stride < target_w || buffer.stride > 16384) {
        const int posted = ANativeWindow_unlockAndPost(decoder->window);
        return set_error(decoder, AP_HEVC_SURFACE, "Native HEVC window geometry changed during the lock", posted);
    }

    const int stride = buffer.stride * 4;
    if (use_stage) {
        uint8_t *dst = (uint8_t *)buffer.bits;
        const uint8_t *src = decoder->rgba_stage;
        if (stride == (int)row_bytes) {
            memcpy(dst, src, row_bytes * (size_t)target_h);
        } else {
            for (int y = 0; y < target_h; y++)
                memcpy(dst + (size_t)y * (size_t)stride, src + (size_t)y * row_bytes, row_bytes);
        }
        status = AP_HEVC_OK;
    } else {
        status = write_rgba_for_frame(decoder, frame, &mode, buffer.bits, stride);
        if (status != AP_HEVC_OK)
            memset(buffer.bits, 0, (size_t)stride * (size_t)buffer.height);
    }
    const int posted = ANativeWindow_unlockAndPost(decoder->window);
    if (status != AP_HEVC_OK)
        return status;
    return posted == 0 ? AP_HEVC_OK : set_error(decoder, AP_HEVC_SURFACE, "Post native HEVC frame", posted);
}

int32_t ap_hevc_present(ApHevcDecoder *decoder)
{
    if (!decoder)
        return AP_HEVC_INVALID;
    decoder->error[0] = 0;
    if (!decoder->frame_available)
        return set_error(decoder, AP_HEVC_INVALID, "No current video frame", 0);
    return ap_internal_present_frame(decoder, decoder->frame);
}

int32_t ap_surface_blitter_open(ApHevcDecoder **output)
{
    if (!output)
        return AP_HEVC_INVALID;
    *output = NULL;
    ApHevcDecoder *blitter = av_mallocz(sizeof(*blitter));
    if (!blitter)
        return AP_HEVC_MEMORY;
    blitter->frame = av_frame_alloc();
    if (!blitter->frame) {
        av_free(blitter);
        return AP_HEVC_MEMORY;
    }
    *output = blitter;
    return AP_HEVC_OK;
}

int32_t ap_surface_blitter_present(
    ApHevcDecoder *blitter,
    int32_t width, int32_t height, int32_t pix_fmt_kind,
    const uint8_t *y_ptr, int32_t y_stride,
    const uint8_t *u_ptr, int32_t u_stride,
    const uint8_t *v_ptr, int32_t v_stride,
    int32_t color_space, int32_t color_trc, int32_t color_primaries, int32_t color_range,
    int32_t dovi_profile)
{
    if (!blitter || !blitter->frame || !y_ptr || !u_ptr || width <= 0 || height <= 0 ||
        width > AP_MAX_WIDTH || height > AP_MAX_HEIGHT || y_stride <= 0 || u_stride <= 0)
        return AP_HEVC_INVALID;

    enum AVPixelFormat pix_fmt;
    switch (pix_fmt_kind) {
    case 0: pix_fmt = AV_PIX_FMT_YUV420P; if (!v_ptr || v_stride <= 0) return AP_HEVC_INVALID; break;
    case 1: pix_fmt = AV_PIX_FMT_NV12; break;
    case 2: pix_fmt = AV_PIX_FMT_NV21; break;
    case 3: pix_fmt = AV_PIX_FMT_P010LE; break;
    case 4: pix_fmt = AV_PIX_FMT_YUV420P10LE; if (!v_ptr || v_stride <= 0) return AP_HEVC_INVALID; break;
    default: return AP_HEVC_FORMAT;
    }

    AVFrame *f = blitter->frame;
    av_frame_unref(f);
    f->format = pix_fmt;
    f->width = width;
    f->height = height;
    f->data[0] = (uint8_t *)y_ptr;
    f->linesize[0] = y_stride;
    f->data[1] = (uint8_t *)u_ptr;
    f->linesize[1] = u_stride;
    if (pix_fmt == AV_PIX_FMT_YUV420P || pix_fmt == AV_PIX_FMT_YUV420P10LE) {
        f->data[2] = (uint8_t *)v_ptr;
        f->linesize[2] = v_stride;
    }
    f->colorspace = (enum AVColorSpace)color_space;
    f->color_trc = (enum AVColorTransferCharacteristic)color_trc;
    f->color_primaries = (enum AVColorPrimaries)color_primaries;
    f->color_range = (enum AVColorRange)color_range;
    if (f->color_range == AVCOL_RANGE_UNSPECIFIED)
        f->color_range = (f->colorspace == AVCOL_SPC_IPT_C2 || f->colorspace == AVCOL_SPC_ICTCP)
            ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    if (f->colorspace == AVCOL_SPC_UNSPECIFIED)
        f->colorspace = (f->color_primaries == AVCOL_PRI_BT2020 || f->color_trc == AVCOL_TRC_SMPTE2084 ||
                         f->color_trc == AVCOL_TRC_ARIB_STD_B67)
            ? AVCOL_SPC_BT2020_NCL : ((width >= 1280 || height >= 720) ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M);
    blitter->stream_dovi_profile = (f->colorspace == AVCOL_SPC_IPT_C2 || f->colorspace == AVCOL_SPC_ICTCP)
        ? 5 : dovi_profile;

    int32_t res = ap_internal_present_frame(blitter, f);
    f->data[0] = f->data[1] = f->data[2] = NULL;
    f->linesize[0] = f->linesize[1] = f->linesize[2] = 0;
    return res;
}

void ap_hevc_flush(ApHevcDecoder *decoder)
{
    if (decoder) {
        decoder->error[0] = 0;
        decoder->frame_available = false;
        av_frame_unref(decoder->frame);
        av_packet_unref(decoder->packet);
        avcodec_flush_buffers(decoder->codec);
    }
}

void ap_hevc_close(ApHevcDecoder *decoder)
{
    if (!decoder)
        return;
    if (decoder->window)
        ANativeWindow_release(decoder->window);
    ap_destroy_slice_pool(decoder->slice_pool);
    decoder->slice_pool = NULL;
    av_freep(&decoder->rgba_stage);
    decoder->rgba_stage_cap = 0;
    sws_freeContext(decoder->scale);
    av_frame_free(&decoder->frame);
    av_packet_free(&decoder->packet);
    avcodec_free_context(&decoder->codec);
    av_free(decoder);
}

const char *ap_hevc_last_error(const ApHevcDecoder *decoder)
{
    return decoder ? decoder->error : "No HEVC decoder";
}

const char *ap_hevc_version(void)
{
    return av_version_info();
}

const char *ap_hevc_decoder_name(const ApHevcDecoder *decoder)
{
    return decoder ? decoder->codec->codec->name : NULL;
}

typedef struct ApDvdPcm {
    int16_t samples[1536 * 6];
    int frames, rate, channels;
    int64_t pts;
} ApDvdPcm;

typedef struct ApDvdPaletteRange {
    int64_t start;
    uint32_t colors[16];
} ApDvdPaletteRange;

struct ApDvdSource {
    AVFormatContext *format;
    AVIOContext *io;
    ApHevcDecoder *video;
    AVPacket *packet;
    int stream;
    int64_t origin;
    int64_t last_timestamp;
    unsigned unclocked;
    bool audio;
    bool drained;
    int audio_stream;
    int32_t audio_max_channels;
    AVCodecContext *audio_codec;
    AVFrame *audio_frame;
    ApDvdAudio audio_sink;
    void *audio_opaque;
    ApDvdPcm audio_pending;
    int64_t audio_end;
    AVCodecContext *subtitle_codec;
    ApDvdSubtitleSink subtitle_sink;
    void *subtitle_opaque;
    int subtitle_id;
    int64_t subtitle_pts;
    ApDvdPaletteRange *subtitle_palettes;
    int subtitle_palette_count, subtitle_palette_index;
    AVFrame *queued[AP_DVD_VIDEO_QUEUE];
    unsigned queue_head, queue_count;
    ApDvdRead read;
    ApDvdSeek seek;
    void *opaque;
};

static void dvd_emit_audio(ApDvdSource *source, const ApDvdPcm *next)
{
    ApDvdPcm *pending = &source->audio_pending;
    if (!pending->frames) return;
    const int64_t duration = av_rescale(pending->frames, 1000000, pending->rate);
    if (source->audio_end != AV_NOPTS_VALUE && next &&
        pending->rate == next->rate && pending->channels == next->channels &&
        llabs(pending->pts - (source->audio_end + duration)) <= 1000 &&
        llabs(next->pts - pending->pts) <= 1000) {
        // MPEG-PS 的 PES 交界可能把后一个 AC-3 时标也写到前一块。仅在
        // “跳过一块、下一块同 PTS”成对确认后校正，真实时标空隙保留。
        pending->pts = source->audio_end;
    }
    source->audio_sink(source->audio_opaque, pending->samples,
        pending->frames, pending->rate, pending->channels, pending->pts);
    source->audio_end = pending->pts + duration;
    pending->frames = 0;
}

static bool dvd_supported_audio(const AVStream *stream)
{
    return stream->codecpar->codec_id == AV_CODEC_ID_AC3 && stream->id >= 0x80 && stream->id <= 0x87;
}

static bool dvd_open_audio(ApDvdSource *source, int index)
{
    const AVCodec *decoder = avcodec_find_decoder_by_name("ac3_fixed");
    if (!decoder || index < 0) return false;
    if (source->audio_codec && source->audio_stream == index) return true;
    const AVStream *stream = source->format->streams[index];
    AVCodecContext *codec = avcodec_alloc_context3(decoder);
    if (!codec) return false;
    if (avcodec_parameters_to_context(codec, stream->codecpar) < 0) goto fail;
    codec->pkt_timebase = stream->time_base;
    // 多声道的声像与衰减由 AC-3 解码器按片源混音系数处理；多声道设备直通 5.1，立体声设备下混。
    int max_ch = (source->audio_max_channels >= 6) ? 6 : 2;
    if (stream->codecpar->ch_layout.nb_channels > max_ch && av_opt_set(codec->priv_data, "downmix", "stereo", 0) < 0)
        goto fail;
    if (avcodec_open2(codec, decoder, NULL) < 0) goto fail;
    if (!source->audio_frame) source->audio_frame = av_frame_alloc();
    if (!source->audio_frame) goto fail;
    // 新解码器打开成功才释放当前轨，失败时仍能继续当前位置的原音轨。
    avcodec_free_context(&source->audio_codec);
    av_frame_unref(source->audio_frame);
    source->audio_codec = codec;
    source->audio_stream = index;
    source->audio_pending.frames = 0;
    source->audio_end = AV_NOPTS_VALUE;
    return true;
fail:
    avcodec_free_context(&codec);
    return false;
}

static void dvd_decode_audio(ApDvdSource *source, const AVPacket *packet)
{
    if (!source->audio_sink || !source->audio_codec) return;
    if (avcodec_send_packet(source->audio_codec, packet) < 0) {
        if (!packet) dvd_emit_audio(source, NULL);
        return;
    }
    AVFrame *frame = source->audio_frame;
    const AVStream *video = source->format->streams[source->stream];
    const AVStream *audio = source->format->streams[source->audio_stream];
    while (avcodec_receive_frame(source->audio_codec, frame) == 0) {
        const int channels = frame->ch_layout.nb_channels;
        const int64_t pts = frame->best_effort_timestamp;
        if (source->origin != AV_NOPTS_VALUE && pts != AV_NOPTS_VALUE && frame->format == AV_SAMPLE_FMT_S16P &&
            !(frame->flags & AV_FRAME_FLAG_CORRUPT) && channels >= 1 && channels <= 6 &&
            frame->sample_rate >= 8000 && frame->sample_rate <= 48000 &&
            frame->nb_samples > 0 && frame->nb_samples <= 1536) {
            ApDvdPcm pcm = {
                .frames = frame->nb_samples,
                .rate = frame->sample_rate,
                .channels = channels,
                .pts = av_rescale_q(pts, audio->time_base, AV_TIME_BASE_Q) -
                    av_rescale_q(source->origin, video->time_base, AV_TIME_BASE_Q)
            };
            for (int channel = 0; channel < channels; channel++) {
                const int16_t *plane = (const int16_t *)frame->extended_data[channel];
                for (int i = 0; i < frame->nb_samples; i++)
                    pcm.samples[i * channels + channel] = plane[i];
            }
            dvd_emit_audio(source, &pcm);
            source->audio_pending = pcm;
        }
        av_frame_unref(frame);
    }
    if (!packet) dvd_emit_audio(source, NULL);
}

static void dvd_flush_subtitle(ApDvdSource *source)
{
    if (source->subtitle_codec) avcodec_flush_buffers(source->subtitle_codec);
    source->subtitle_pts = AV_NOPTS_VALUE;
}

static AVCodecContext *dvd_make_subtitle_codec(const uint32_t *palette)
{
    const AVCodec *decoder = avcodec_find_decoder(AV_CODEC_ID_DVD_SUBTITLE);
    if (!decoder) return NULL;
    AVCodecContext *codec = avcodec_alloc_context3(decoder);
    if (!codec) return NULL;
    char rgb[16 * 8 + 1] = {0};
    for (int i = 0; i < 16; i++) {
        int y = ((palette[i] >> 16) & 255), cr = (palette[i] >> 8) & 255, cb = palette[i] & 255;
        int r_add, g_add, b_add;
        YUV_TO_RGB1_CCIR(cb, cr);
        // 采用桌面 FFmpeg DVDVideo 的 CLUT 转换，保留作者的颜色与独立 alpha。
        y = (y - 16) * FIX(255.0 / 219.0);
        const unsigned r = av_clip_uint8((y + r_add - 1024) >> SCALEBITS);
        const unsigned g = av_clip_uint8((y + g_add - 1024) >> SCALEBITS);
        const unsigned b = av_clip_uint8((y + b_add - 1024) >> SCALEBITS);
        snprintf(rgb + i * 8, sizeof(rgb) - i * 8, "%06x%s", (r << 16) | (g << 8) | b, i == 15 ? "" : ", ");
    }
    codec->pkt_timebase = (AVRational){1, 90000};
    codec->max_pixels = 720 * 576;
    if (av_opt_set(codec->priv_data, "palette", rgb, 0) < 0 || avcodec_open2(codec, decoder, NULL) < 0) {
        avcodec_free_context(&codec);
        return NULL;
    }
    return codec;
}

int32_t ap_dvd_bind_subtitle_ranges(ApDvdSource *source, int32_t stream_id, const int64_t *starts,
    const uint32_t *palettes, int32_t count, ApDvdSubtitleSink sink, void *opaque)
{
    if (!source) return 0;
    if (!sink) {
        avcodec_free_context(&source->subtitle_codec);
        av_freep(&source->subtitle_palettes);
        source->subtitle_sink = NULL;
        source->subtitle_pts = AV_NOPTS_VALUE;
        source->subtitle_palette_count = 0;
        return 1;
    }
    if (!starts || !palettes || count < 1 || count > 999 || starts[0] != 0 ||
        stream_id < 0x20 || stream_id > 0x3f) return 0;
    for (int i = 1; i < count; i++)
        if (starts[i] <= starts[i-1] || starts[i] % 2048 != 0) return 0;
    ApDvdPaletteRange *ranges = av_malloc_array(count, sizeof(*ranges));
    if (!ranges) return 0;
    AVCodecContext *codec = dvd_make_subtitle_codec(palettes);
    if (!codec) {
        av_free(ranges);
        return 0;
    }
    for (int i = 0; i < count; i++) {
        ranges[i].start = starts[i];
        memcpy(ranges[i].colors, palettes + i * 16, sizeof(ranges[i].colors));
    }
    avcodec_free_context(&source->subtitle_codec);
    av_freep(&source->subtitle_palettes);
    source->subtitle_codec = codec;
    source->subtitle_palettes = ranges;
    source->subtitle_palette_count = count;
    source->subtitle_palette_index = 0;
    source->subtitle_sink = sink;
    source->subtitle_opaque = opaque;
    source->subtitle_id = stream_id;
    source->subtitle_pts = AV_NOPTS_VALUE;
    return 1;
}

int32_t ap_dvd_bind_subtitle(ApDvdSource *source, int32_t stream_id, const uint32_t *palette,
                            ApDvdSubtitleSink sink, void *opaque)
{
    const int64_t start = 0;
    return ap_dvd_bind_subtitle_ranges(source, stream_id, &start, palette, 1, sink, opaque);
}

static bool dvd_use_subtitle_palette(ApDvdSource *source, int64_t packet_position)
{
    if (source->subtitle_palette_count == 1) return true;
    if (packet_position < 0) return false;
    int low = 0, high = source->subtitle_palette_count;
    while (low + 1 < high) {
        const int mid = low + (high - low) / 2;
        if (source->subtitle_palettes[mid].start <= packet_position) low = mid;
        else high = mid;
    }
    if (low == source->subtitle_palette_index) return true;
    AVCodecContext *codec = dvd_make_subtitle_codec(source->subtitle_palettes[low].colors);
    if (!codec) {
        av_log(source->format, AV_LOG_WARNING, "Could not open DVD subpicture palette range %d\n", low);
        return false;
    }
    avcodec_free_context(&source->subtitle_codec);
    source->subtitle_codec = codec;
    source->subtitle_palette_index = low;
    return true;
}

static void dvd_decode_subtitle(ApDvdSource *source, AVPacket *packet)
{
    if (!source->subtitle_codec || source->origin == AV_NOPTS_VALUE) return;
    const AVStream *stream = source->format->streams[packet->stream_index];
    if (stream->id != source->subtitle_id || stream->codecpar->codec_id != AV_CODEC_ID_DVD_SUBTITLE ||
        packet->size <= 0) return;
    // MPEG-PS 在字幕首个 PES 声明时标。dvdsub 会拼接后续 PES 的数据，
    // 但最后一次调用的 AVSubtitle.pts 只反映这次输入，续包通常无时标。
    if (packet->pts != AV_NOPTS_VALUE) {
        if (source->subtitle_pts != AV_NOPTS_VALUE) dvd_flush_subtitle(source);
        // 首包位置来自原 MPEG-PS 解复用器。跨 PES 续片使用同一首包色表，
        // 也不依赖定位时可能重置的 PTS 或当前画面时钟。
        if (!dvd_use_subtitle_palette(source, packet->pos)) return;
        source->subtitle_pts = packet->pts;
    } else if (source->subtitle_pts == AV_NOPTS_VALUE) {
        // 定位可能落入一个字幕的中间。没有首包便不能沿用上一个字幕的时间。
        return;
    }
    const int64_t pts = source->subtitle_pts;
    AVSubtitle subtitle = {0};
    int got = 0;
    int status = avcodec_decode_subtitle2(source->subtitle_codec, &subtitle, &got, packet);
    // 返回 0 且未产帧表示 dvdsub 正在等续包。完整透明或损坏字幕也会结束此次拼接。
    if (status != 0 || got) dvd_flush_subtitle(source);
    if (status >= 0 && got && subtitle.num_rects == 1 &&
        subtitle.end_display_time > subtitle.start_display_time) {
        const AVStream *video = source->format->streams[source->stream];
        const AVSubtitleRect *rect = subtitle.rects[0];
        const int width = video->codecpar->width, height = video->codecpar->height;
        if (rect && rect->type == SUBTITLE_BITMAP && rect->data[0] && rect->data[1] &&
            width > 0 && width <= 720 && height > 0 && height <= 576 &&
            rect->w > 0 && rect->h > 0 && rect->x >= 0 && rect->y >= 0 &&
            rect->x <= width - rect->w && rect->y <= height - rect->h && rect->linesize[0] >= rect->w &&
            rect->nb_colors > 0 && rect->nb_colors <= 256) {
            const int64_t time = av_rescale_q(pts, stream->time_base, AV_TIME_BASE_Q) -
                av_rescale_q(source->origin, video->time_base, AV_TIME_BASE_Q);
            const ApDvdSubtitle cue = {
                .start_us = time + (int64_t)subtitle.start_display_time * 1000,
                .end_us = time + (int64_t)subtitle.end_display_time * 1000,
                .canvas_width = width, .canvas_height = height,
                .x = rect->x, .y = rect->y, .width = rect->w, .height = rect->h
            };
            uint8_t *bgra = av_malloc_array((size_t)rect->w * rect->h, 4);
            if (bgra) {
                const uint32_t *colors = (const uint32_t *)rect->data[1];
                for (int y = 0; y < rect->h; y++) {
                    const uint8_t *row = rect->data[0] + (size_t)y * rect->linesize[0];
                    for (int x = 0; x < rect->w; x++) {
                        const uint32_t argb = row[x] < rect->nb_colors ? colors[row[x]] : 0;
                        memcpy(bgra + ((size_t)y * rect->w + x) * 4, &argb, 4);
                    }
                }
                source->subtitle_sink(source->subtitle_opaque, &cue, bgra);
                av_free(bgra);
            }
        }
    }
    avsubtitle_free(&subtitle);
}

static int dvd_read(void *opaque, uint8_t *buffer, int length)
{
    ApDvdSource *source = opaque;
    const int read = source->read(source->opaque, buffer, length);
    return read == 0 ? AVERROR_EOF : read < 0 || read > length ? AVERROR(EIO) : read;
}

static int64_t dvd_seek(void *opaque, int64_t offset, int whence)
{
    ApDvdSource *source = opaque;
    const int64_t position = source->seek(source->opaque, offset, whence);
    return position < 0 ? AVERROR(EIO) : position;
}

int32_t ap_dvd_open(ApDvdRead read, ApDvdSeek seek, void *opaque, ApDvdSource **output)
{
    if (!read || !seek || !output) return AP_HEVC_INVALID;
    *output = NULL;
    ApDvdSource *source = av_mallocz(sizeof(*source));
    if (!source) return AP_HEVC_MEMORY;
    source->read = read;
    source->seek = seek;
    source->opaque = opaque;
    source->stream = -1;
    source->audio_stream = -1;
    source->audio_end = AV_NOPTS_VALUE;
    source->last_timestamp = AV_NOPTS_VALUE;
    source->format = avformat_alloc_context();
    uint8_t *buffer = av_malloc(64 * 1024);
    if (buffer) {
        source->io = avio_alloc_context(buffer, 64 * 1024, 0, source, dvd_read, NULL, dvd_seek);
        if (!source->io) av_free(buffer);
    }
    source->packet = av_packet_alloc();
    if (!source->format || !source->io || !source->packet) {
        ap_dvd_close(source);
        return AP_HEVC_MEMORY;
    }
    source->format->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_GENPTS;
    source->format->pb = source->io;
    source->format->probesize = 4 * 1024 * 1024;
    source->format->max_analyze_duration = 2000000;
    const AVInputFormat *mpeg = av_find_input_format("mpeg");
    if (!mpeg || avformat_open_input(&source->format, NULL, mpeg, NULL) < 0 ||
        avformat_find_stream_info(source->format, NULL) < 0) {
        ap_dvd_close(source);
        return AP_HEVC_FORMAT;
    }
    int preferred_audio = -1;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        AVStream *stream = source->format->streams[i];
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) source->audio = true;
        if (dvd_supported_audio(stream) &&
            (preferred_audio < 0 ||
             ((stream->disposition & AV_DISPOSITION_DEFAULT) &&
              !(source->format->streams[preferred_audio]->disposition & AV_DISPOSITION_DEFAULT))))
            preferred_audio = (int)i;
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && stream->codecpar->codec_id == AV_CODEC_ID_MPEG2VIDEO &&
            source->stream < 0) source->stream = (int)i;
    }
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    if (!codec || source->stream < 0) {
        ap_dvd_close(source);
        return AP_HEVC_FORMAT;
    }
    AVStream *stream = source->format->streams[source->stream];
    source->origin = stream->start_time;
    ApHevcDecoder *video = source->video = av_mallocz(sizeof(*video));
    if (!video) {
        ap_dvd_close(source);
        return AP_HEVC_MEMORY;
    }
    video->dvd = true;
    video->codec = avcodec_alloc_context3(codec);
    video->frame = av_frame_alloc();
    video->packet = av_packet_alloc();
    if (!video->codec || !video->frame || !video->packet ||
        avcodec_parameters_to_context(video->codec, stream->codecpar) < 0) {
        ap_dvd_close(source);
        return AP_HEVC_MEMORY;
    }
    // MPEG-2 解码缓冲按 SIMD 对齐，实际可见尺寸仍在 verify_frame 中限制为 DVD SD。
    video->codec->max_pixels = 1024 * 640;
    video->codec->pkt_timebase = stream->time_base;
    if (avcodec_open2(video->codec, codec, NULL) < 0) {
        ap_dvd_close(source);
        return AP_HEVC_CODEC;
    }
    dvd_open_audio(source, preferred_audio);
    *output = source;
    return AP_HEVC_OK;
}

int32_t ap_dvd_next(ApDvdSource *source, ApHevcFrame *frame)
{
    if (!source || !frame) return AP_HEVC_INVALID;
    ApHevcDecoder *video = source->video;
    AVStream *stream = source->format->streams[source->stream];
    for (int attempt = 0; attempt < 4096; attempt++) {
        const int received = ap_hevc_receive(video, frame);
        if (received == AP_HEVC_OK) {
            int64_t timestamp = frame->pts_us;
            if (timestamp == AV_NOPTS_VALUE) {
                // 少数 DVD 的重排尾帧没有 PES 时标。须有上一帧已确认的时钟和原流给出的帧周期。
                const AVRational fps = av_guess_frame_rate(source->format, stream, video->frame);
                int64_t step = video->frame->duration;
                if (step <= 0 && fps.num > 0 && fps.den > 0)
                    step = av_rescale_q(1, av_inv_q(fps), stream->time_base);
                if (source->last_timestamp == AV_NOPTS_VALUE || step <= 0 || ++source->unclocked > 2)
                    continue;
                timestamp = source->last_timestamp + step;
            } else source->unclocked = 0;
            source->last_timestamp = timestamp;
            if (source->origin == AV_NOPTS_VALUE) source->origin = timestamp;
            frame->pts_us = av_rescale_q(timestamp - source->origin, stream->time_base, AV_TIME_BASE_Q);
            const AVRational ratio = video->frame->sample_aspect_ratio.num > 0
                ? video->frame->sample_aspect_ratio : stream->sample_aspect_ratio;
            if (ratio.num > 0 && ratio.den > 0) {
                int num = 0, den = 0;
                av_reduce(&num, &den, ratio.num, ratio.den, 65535);
                frame->reserved = (int32_t)(((uint32_t)num << 16) | (uint32_t)den);
            }
            return AP_HEVC_OK;
        }
        if (received != AP_HEVC_AGAIN) return received;
        if (source->drained) return AP_HEVC_EOS;
        const int read = av_read_frame(source->format, source->packet);
        if (read == AVERROR_EOF) {
            source->drained = true;
            dvd_decode_audio(source, NULL);
            const int sent = avcodec_send_packet(video->codec, NULL);
            if (sent < 0) return codec_result(video, sent, "DVD drain");
            continue;
        }
        if (read < 0) return codec_result(video, read, "DVD read program stream");
        int send = 0;
        if (source->packet->stream_index == source->stream)
            send = avcodec_send_packet(video->codec, source->packet);
        else if (source->packet->stream_index == source->audio_stream)
            dvd_decode_audio(source, source->packet);
        else dvd_decode_subtitle(source, source->packet);
        av_packet_unref(source->packet);
        if (send < 0) return codec_result(video, send, "DVD submit MPEG-2 packet");
    }
    return set_error(video, AP_HEVC_CODEC, "DVD program stream did not yield video within the packet budget", 0);
}

int32_t ap_dvd_seek(ApDvdSource *source, int64_t target_us)
{
    if (!source || target_us < 0 || target_us > INT64_C(360000000000)) return AP_HEVC_INVALID;
    AVStream *stream = source->format->streams[source->stream];
    const int64_t origin = source->origin == AV_NOPTS_VALUE ? 0 : source->origin;
    // MPEG-PS 的按字节定位可能落在目标 GOP 的尾部。预留一组 DVD 图像及
    // AC-3 解析器的恢复余量，调用方仍按原定位时间裁切音频和画面。
    const int64_t preroll = source->audio_codec ? 900000 : 0;
    const int64_t start = target_us > preroll ? target_us - preroll : 0;
    const int64_t target = origin + av_rescale_q(start, AV_TIME_BASE_Q, stream->time_base);
    if (source->subtitle_codec) {
        dvd_flush_subtitle(source);
        // 仅查找可能覆盖定位点的前置字幕包。不要预解这段画面或把旧 PCM 放入设备队列。
        const int64_t earlier = FFMAX(0, start - 10000000);
        const int64_t from = origin + av_rescale_q(earlier, AV_TIME_BASE_Q, stream->time_base);
        if (start > 0 && av_seek_frame(source->format, source->stream, from, AVSEEK_FLAG_BACKWARD) >= 0) {
            for (int i = 0; i < 8192 && av_read_frame(source->format, source->packet) >= 0; i++) {
                const bool reached = source->packet->stream_index == source->stream &&
                    source->packet->dts != AV_NOPTS_VALUE && source->packet->dts >= target;
                dvd_decode_subtitle(source, source->packet);
                av_packet_unref(source->packet);
                if (reached) break;
            }
        }
    }
    const int result = av_seek_frame(source->format, source->stream, target, AVSEEK_FLAG_BACKWARD);
    if (result < 0) return set_error(source->video, AP_HEVC_CODEC, "DVD seek program stream", result);
    for (unsigned i = 0; i < AP_DVD_VIDEO_QUEUE; i++)
        if (source->queued[i]) av_frame_unref(source->queued[i]);
    source->queue_head = source->queue_count = 0;
    ap_hevc_flush(source->video);
    if (source->audio_codec) avcodec_flush_buffers(source->audio_codec);
    dvd_flush_subtitle(source);
    if (source->audio_frame) av_frame_unref(source->audio_frame);
    source->audio_pending.frames = 0;
    source->audio_end = AV_NOPTS_VALUE;
    av_packet_unref(source->packet);
    source->last_timestamp = AV_NOPTS_VALUE;
    source->unclocked = 0;
    source->drained = false;
    return AP_HEVC_OK;
}

int32_t ap_dvd_queue_next(ApDvdSource *source, ApHevcFrame *frame)
{
    if (!source || source->queue_count == AP_DVD_VIDEO_QUEUE) return AP_HEVC_INVALID;
    const int32_t status = ap_dvd_next(source, frame);
    if (status != AP_HEVC_OK) return status;
    const unsigned slot = (source->queue_head + source->queue_count) % AP_DVD_VIDEO_QUEUE;
    AVFrame *hold = source->queued[slot];
    if (!hold) hold = source->queued[slot] = av_frame_alloc();
    if (!hold) return AP_HEVC_MEMORY;
    av_frame_move_ref(hold, source->video->frame);
    source->video->frame_available = false;
    source->queue_count++;
    return AP_HEVC_OK;
}

int32_t ap_dvd_queue_pop(ApDvdSource *source, int32_t present)
{
    if (!source || !source->queue_count) return AP_HEVC_INVALID;
    AVFrame *hold = source->queued[source->queue_head];
    source->queue_head = (source->queue_head + 1) % AP_DVD_VIDEO_QUEUE;
    source->queue_count--;
    if (!present) {
        av_frame_unref(hold);
        return AP_HEVC_OK;
    }
    AVFrame *frame = source->video->frame;
    av_frame_unref(frame);
    av_frame_move_ref(frame, hold);
    source->video->frame_available = true;
    return ap_hevc_present(source->video);
}

int32_t ap_dvd_set_surface(ApDvdSource *source, void *env, void *surface)
{
    return source ? ap_hevc_set_surface(source->video, env, surface) : AP_HEVC_INVALID;
}

int32_t ap_dvd_present(ApDvdSource *source)
{
    return source ? ap_hevc_present(source->video) : AP_HEVC_INVALID;
}

int32_t ap_dvd_has_audio(ApDvdSource *source) { return source && source->audio; }

int32_t ap_dvd_read_audio_track(ApDvdSource *source, int32_t ordinal, ApDvdAudioTrack *track)
{
    if (!source || !track || ordinal < 0 || ordinal > 7) return 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        const AVStream *stream = source->format->streams[i];
        if (!dvd_supported_audio(stream)) continue;
        if (ordinal-- != 0) continue;
        *track = (ApDvdAudioTrack) { stream->id, stream->codecpar->sample_rate, stream->codecpar->ch_layout.nb_channels };
        return 1;
    }
    return 0;
}

int32_t ap_dvd_selected_audio(ApDvdSource *source)
{
    return source && source->audio_stream >= 0 ? source->format->streams[source->audio_stream]->id : -1;
}

int32_t ap_dvd_select_audio(ApDvdSource *source, int32_t stream_id)
{
    if (!source || stream_id < 0x80 || stream_id > 0x87) return 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        const AVStream *stream = source->format->streams[i];
        if (stream->id == stream_id && dvd_supported_audio(stream))
            return dvd_open_audio(source, (int)i);
    }
    return 0;
}

int32_t ap_dvd_bind_audio(ApDvdSource *source, ApDvdAudio sink, void *opaque)
{
    if (!source || !source->audio_codec) return 0;
    source->audio_sink = sink;
    source->audio_opaque = opaque;
    return 1;
}

int32_t ap_dvd_set_output_channels(ApDvdSource *source, int32_t max_channels)
{
    if (!source) return AP_HEVC_INVALID;
    source->audio_max_channels = (max_channels >= 6) ? 6 : 2;
    if (source->audio_stream >= 0) {
        int current = source->audio_stream;
        avcodec_free_context(&source->audio_codec);
        source->audio_stream = -1;
        if (!dvd_open_audio(source, current)) return AP_HEVC_CODEC;
    }
    return AP_HEVC_OK;
}

int32_t ap_dvd_get_fps(const ApDvdSource *source, int32_t *fps_num, int32_t *fps_den)
{
    if (!source || !source->format || source->stream < 0 || !fps_num || !fps_den) return AP_HEVC_INVALID;
    const AVStream *st = source->format->streams[source->stream];
    AVRational r = st->avg_frame_rate;
    if (r.num <= 0 || r.den <= 0 || (double)r.num / r.den > 120.0)
        r = st->r_frame_rate;
    if (r.num <= 0 || r.den <= 0 || (double)r.num / r.den > 120.0) {
        /* 依据 PAL(576) / NTSC(480) 兜底标准 DVD 帧率。 */
        if (st->codecpar->height > 480) { r.num = 25; r.den = 1; }
        else { r.num = 30000; r.den = 1001; }
    }
    *fps_num = r.num;
    *fps_den = r.den;
    return AP_HEVC_OK;
}

const char *ap_dvd_last_error(const ApDvdSource *source)
{
    return source ? ap_hevc_last_error(source->video) : "Could not open DVD MPEG program stream";
}

void ap_dvd_close(ApDvdSource *source)
{
    if (!source) return;
    for (unsigned i = 0; i < AP_DVD_VIDEO_QUEUE; i++) av_frame_free(&source->queued[i]);
    av_packet_free(&source->packet);
    avformat_close_input(&source->format);
    if (source->io) {
        av_freep(&source->io->buffer);
        avio_context_free(&source->io);
    }
    ap_hevc_close(source->video);
    av_frame_free(&source->audio_frame);
    avcodec_free_context(&source->audio_codec);
    avcodec_free_context(&source->subtitle_codec);
    av_freep(&source->subtitle_palettes);
    av_free(source);
}

/* =========================================================================
 * 直接 USB Host UVC 采集卡原生解码渲染与 usbdevfs ISO 读取辅助
 * ========================================================================= */
struct ApUvcRenderer {
    int32_t width;
    int32_t height;
    int32_t format_kind; /* 0 = MJPEG, 1 = YUY2, 2 = NV12, 3 = UYVY */
    AVCodecContext *mjpeg;
    AVPacket *pkt;
    AVFrame *frame;
    struct SwsContext *sws;
    enum AVPixelFormat sws_fmt;
    int32_t sws_w;
    int32_t sws_h;
    ANativeWindow *window;
    int32_t win_w;
    int32_t win_h;
    uint8_t *rgba_stage;
    size_t rgba_stage_cap;
};

int32_t ap_uvc_open(int32_t width, int32_t height, int32_t format_kind, ApUvcRenderer **output)
{
    if (!output || width <= 0 || height <= 0 || width > 4096 || height > 2160 ||
        format_kind < 0 || format_kind > 3)
        return AP_HEVC_INVALID;
    *output = NULL;
    ApUvcRenderer *r = av_mallocz(sizeof(*r));
    if (!r) return AP_HEVC_MEMORY;
    r->width = width;
    r->height = height;
    r->format_kind = format_kind;
    r->sws_fmt = AV_PIX_FMT_NONE;

    if (format_kind == 0) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
        if (!codec) { ap_uvc_close(r); return AP_HEVC_CODEC; }
        r->mjpeg = avcodec_alloc_context3(codec);
        r->pkt = av_packet_alloc();
        r->frame = av_frame_alloc();
        if (!r->mjpeg || !r->pkt || !r->frame) { ap_uvc_close(r); return AP_HEVC_MEMORY; }
        r->mjpeg->thread_count = 2;
        r->mjpeg->thread_type = FF_THREAD_SLICE;
        r->mjpeg->flags2 |= AV_CODEC_FLAG2_FAST;
        if (avcodec_open2(r->mjpeg, codec, NULL) < 0) { ap_uvc_close(r); return AP_HEVC_CODEC; }
    }
    *output = r;
    return AP_HEVC_OK;
}

int32_t ap_uvc_set_surface(ApUvcRenderer *renderer, void *env, void *surface)
{
    if (!renderer) return AP_HEVC_INVALID;
    if (surface && !env) return AP_HEVC_INVALID;
    ANativeWindow *replacement = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    if (surface && !replacement) return AP_HEVC_SURFACE;
    if (renderer->window) ANativeWindow_release(renderer->window);
    renderer->window = replacement;
    renderer->win_w = 0;
    renderer->win_h = 0;
    return AP_HEVC_OK;
}

int32_t ap_uvc_submit_frame(ApUvcRenderer *renderer, const uint8_t *data, int32_t bytes,
                            int32_t flip_h, int32_t flip_v)
{
    if (!renderer || !data || bytes <= 0 || !renderer->window) return AP_HEVC_INVALID;

    const uint8_t *src_planes[4] = { NULL, NULL, NULL, NULL };
    int src_strides[4] = { 0, 0, 0, 0 };
    enum AVPixelFormat src_fmt = AV_PIX_FMT_NONE;
    int src_w = renderer->width;
    int src_h = renderer->height;
    bool full_range = false;

    if (renderer->format_kind == 0) {
        if (!renderer->mjpeg || !renderer->pkt || !renderer->frame) return AP_HEVC_INVALID;
        av_packet_unref(renderer->pkt);
        if (av_new_packet(renderer->pkt, bytes) < 0) return AP_HEVC_MEMORY;
        memcpy(renderer->pkt->data, data, (size_t)bytes);
        int sr = avcodec_send_packet(renderer->mjpeg, renderer->pkt);
        av_packet_unref(renderer->pkt);
        if (sr < 0) return AP_HEVC_AGAIN;
        av_frame_unref(renderer->frame);
        int rr = avcodec_receive_frame(renderer->mjpeg, renderer->frame);
        if (rr < 0) return AP_HEVC_AGAIN;
        src_w = renderer->frame->width;
        src_h = renderer->frame->height;
        if (src_w <= 0 || src_h <= 0 || src_w > 4096 || src_h > 2160) return AP_HEVC_FORMAT;
        enum AVPixelFormat raw_fmt = (enum AVPixelFormat)renderer->frame->format;
        bool jfull = false;
        (void)pixel_bit_depth(raw_fmt, &jfull);
        full_range = jfull || renderer->frame->color_range == AVCOL_RANGE_JPEG;
        src_fmt = normalize_sws_format(raw_fmt);
        for (int p = 0; p < 4; p++) {
            src_planes[p] = renderer->frame->data[p];
            src_strides[p] = renderer->frame->linesize[p];
        }
    } else if (renderer->format_kind == 1 || renderer->format_kind == 3) {
        int need = src_w * src_h * 2;
        if (bytes < need) return AP_HEVC_BOUNDS;
        src_fmt = (renderer->format_kind == 1) ? AV_PIX_FMT_YUYV422 : AV_PIX_FMT_UYVY422;
        src_planes[0] = data;
        src_strides[0] = src_w * 2;
    } else if (renderer->format_kind == 2) {
        int y_bytes = src_w * src_h;
        int need = y_bytes + y_bytes / 2;
        if (bytes < need) return AP_HEVC_BOUNDS;
        src_fmt = AV_PIX_FMT_NV12;
        src_planes[0] = data;
        src_planes[1] = data + y_bytes;
        src_strides[0] = src_w;
        src_strides[1] = src_w;
    } else {
        return AP_HEVC_FORMAT;
    }

    if (!renderer->sws || renderer->sws_w != src_w || renderer->sws_h != src_h || renderer->sws_fmt != src_fmt) {
        renderer->sws = sws_getCachedContext(renderer->sws, src_w, src_h, src_fmt,
            src_w, src_h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
        if (!renderer->sws) return AP_HEVC_MEMORY;
        const int *matrix = sws_getCoefficients(src_h >= 720 ? SWS_CS_ITU709 : SWS_CS_ITU601);
        sws_setColorspaceDetails(renderer->sws, matrix, full_range ? 1 : 0, matrix, 1, 0, 1 << 16, 1 << 16);
        renderer->sws_w = src_w;
        renderer->sws_h = src_h;
        renderer->sws_fmt = src_fmt;
    }

    if (renderer->win_w != src_w || renderer->win_h != src_h) {
        if (ANativeWindow_setBuffersGeometry(renderer->window, src_w, src_h, WINDOW_FORMAT_RGBA_8888) != 0)
            return AP_HEVC_SURFACE;
        (void)set_window_dataspace_compat(renderer->window, ADATASPACE_SRGB);
        renderer->win_w = src_w;
        renderer->win_h = src_h;
    }

    ANativeWindow_Buffer buf;
    if (ANativeWindow_lock(renderer->window, &buf, NULL) != 0) return AP_HEVC_SURFACE;
    if (!buf.bits || buf.width != src_w || buf.height != src_h || buf.stride < src_w) {
        ANativeWindow_unlockAndPost(renderer->window);
        return AP_HEVC_SURFACE;
    }
    const int dst_stride = buf.stride * 4;
    if (!flip_h && !flip_v) {
        uint8_t *dst_planes[4] = { (uint8_t *)buf.bits, NULL, NULL, NULL };
        int dst_strides[4] = { dst_stride, 0, 0, 0 };
        sws_scale(renderer->sws, src_planes, src_strides, 0, src_h, dst_planes, dst_strides);
    } else {
        size_t need = (size_t)src_w * (size_t)src_h * 4;
        if (renderer->rgba_stage_cap < need) {
            uint8_t *mem = av_malloc(need);
            if (!mem) {
                ANativeWindow_unlockAndPost(renderer->window);
                return AP_HEVC_MEMORY;
            }
            av_free(renderer->rgba_stage);
            renderer->rgba_stage = mem;
            renderer->rgba_stage_cap = need;
        }
        int stage_stride = src_w * 4;
        uint8_t *stage_planes[4] = { renderer->rgba_stage, NULL, NULL, NULL };
        int stage_strides[4] = { stage_stride, 0, 0, 0 };
        sws_scale(renderer->sws, src_planes, src_strides, 0, src_h, stage_planes, stage_strides);
        uint8_t *dst_base = (uint8_t *)buf.bits;
        for (int y = 0; y < src_h; y++) {
            int sy = flip_v ? (src_h - 1 - y) : y;
            const uint32_t *srow = (const uint32_t *)(renderer->rgba_stage + (size_t)sy * (size_t)stage_stride);
            uint32_t *drow = (uint32_t *)(dst_base + (size_t)y * (size_t)dst_stride);
            if (!flip_h) {
                memcpy(drow, srow, (size_t)stage_stride);
            } else {
                for (int x = 0; x < src_w; x++) drow[x] = srow[src_w - 1 - x];
            }
        }
    }
    return ANativeWindow_unlockAndPost(renderer->window) == 0 ? AP_HEVC_OK : AP_HEVC_SURFACE;
}

void ap_uvc_close(ApUvcRenderer *renderer)
{
    if (!renderer) return;
    if (renderer->window) ANativeWindow_release(renderer->window);
    av_freep(&renderer->rgba_stage);
    sws_freeContext(renderer->sws);
    av_frame_free(&renderer->frame);
    av_packet_free(&renderer->pkt);
    avcodec_free_context(&renderer->mjpeg);
    av_free(renderer);
}

int32_t ap_uvc_iso_read(int32_t usb_fd, int32_t endpoint_addr, int32_t max_packet_size,
                        int32_t packets_per_urb, uint8_t *out_buf, int32_t out_cap,
                        int32_t timeout_ms, int32_t *out_flags)
{
    if (usb_fd < 0 || max_packet_size <= 0 || max_packet_size > 32768 ||
        packets_per_urb <= 0 || packets_per_urb > 64 || !out_buf || out_cap <= 0)
        return AP_HEVC_INVALID;
    if (out_flags) *out_flags = 0;
    size_t raw_cap = (size_t)max_packet_size * (size_t)packets_per_urb;
    if (raw_cap > 4 * 1024 * 1024) return AP_HEVC_BOUNDS;

    size_t urb_size = sizeof(struct usbdevfs_urb) +
                      (size_t)packets_per_urb * sizeof(struct usbdevfs_iso_packet_desc);
    struct usbdevfs_urb *urb = calloc(1, urb_size);
    uint8_t *raw = malloc(raw_cap);
    if (!urb || !raw) {
        free(urb);
        free(raw);
        return AP_HEVC_MEMORY;
    }
    urb->type = USBDEVFS_URB_TYPE_ISO;
    urb->endpoint = (unsigned char)(endpoint_addr & 0xFF);
    urb->flags = USBDEVFS_URB_ISO_ASAP;
    urb->buffer = raw;
    urb->buffer_length = (int)raw_cap;
    urb->number_of_packets = packets_per_urb;
    for (int i = 0; i < packets_per_urb; i++)
        urb->iso_frame_desc[i].length = (unsigned int)max_packet_size;

    if (ioctl(usb_fd, USBDEVFS_SUBMITURB, urb) < 0) {
        free(urb);
        free(raw);
        return AP_HEVC_CODEC;
    }

    struct pollfd pfd = { .fd = usb_fd, .events = POLLOUT };
    int pr = poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : 250);
    struct usbdevfs_urb *reaped = NULL;
    if (pr <= 0 || ioctl(usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0) {
        (void)ioctl(usb_fd, USBDEVFS_DISCARDURB, urb);
        (void)ioctl(usb_fd, USBDEVFS_REAPURB, &reaped);
        free(urb);
        free(raw);
        return AP_HEVC_AGAIN;
    }

    /* 剥离每个 ISO 微帧的 UVC 负载头（bHeaderLength / bmHeaderInfo），将净负载拼接至 out_buf。 */
    int32_t written = 0;
    int32_t flags = 0;
    for (int i = 0; i < packets_per_urb; i++) {
        const struct usbdevfs_iso_packet_desc *desc = &urb->iso_frame_desc[i];
        if (desc->status != 0 || desc->actual_length < 2) continue;
        const uint8_t *pkt = raw + (size_t)i * (size_t)max_packet_size;
        uint32_t hdr_len = pkt[0];
        uint8_t bm = pkt[1];
        if (bm & 0x40) continue; /* UVC Error bit */
        if (hdr_len < 2 || hdr_len > desc->actual_length) continue;
        if (bm & 0x02) flags |= 1; /* UVC EOF bit */
        if (bm & 0x01) flags |= 2; /* UVC FID bit */
        uint32_t payload = desc->actual_length - hdr_len;
        if (payload > 0 && written + (int32_t)payload <= out_cap) {
            memcpy(out_buf + written, pkt + hdr_len, payload);
            written += (int32_t)payload;
        }
    }
    if (out_flags) *out_flags = flags;
    free(urb);
    free(raw);
    return written;
}
