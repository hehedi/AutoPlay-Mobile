#include "autoplay_hevc.h"

#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/common.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/rational.h>
#include <libswresample/swresample.h>

#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 复用 autoplay_hevc.c 中的同一视频帧转换与 ANativeWindow 提交路径。 */
extern ApHevcDecoder *ap_internal_alloc_decoder_from_stream(const AVStream *stream, char *err_buf, size_t err_cap);
extern ApHevcDecoder *ap_internal_alloc_thumb_decoder_from_stream(const AVStream *stream, char *err_buf, size_t err_cap);
extern void ap_internal_get_output_size(const ApHevcDecoder *decoder, int32_t *out_w, int32_t *out_h);
extern void ap_internal_set_skip_nonkey(ApHevcDecoder *decoder, bool nonkey_only);
extern void ap_internal_set_decode_pressure(ApHevcDecoder *decoder, int32_t level);
extern int32_t ap_internal_send_avpacket(ApHevcDecoder *decoder, const AVPacket *packet);
extern AVFrame *ap_internal_frame(ApHevcDecoder *decoder);
extern void ap_internal_set_frame_available(ApHevcDecoder *decoder, bool available);
extern int32_t ap_internal_present_frame(ApHevcDecoder *decoder, const AVFrame *frame);
extern int32_t ap_internal_copy_frame_rgba(ApHevcDecoder *decoder, const AVFrame *frame, uint8_t *rgba,
                                           int32_t stride, size_t capacity);
extern int32_t ap_internal_set_error(ApHevcDecoder *decoder, int32_t code, const char *msg, int native_err);

static void extract_stream_fps(const AVFormatContext *fmt, const AVStream *vst,
                               int32_t *out_num, int32_t *out_den, int32_t *out_vfr)
{
    *out_num = 0;
    *out_den = 0;
    *out_vfr = 0;
    if (!vst) return;
    AVRational avg = vst->avg_frame_rate;
    AVRational real = vst->r_frame_rate;
    double avg_f = (avg.num > 0 && avg.den > 0) ? (double)avg.num / (double)avg.den : 0.0;
    double real_f = (real.num > 0 && real.den > 0) ? (double)real.num / (double)real.den : 0.0;

    AVRational chosen = { 0, 1 };
    if (avg_f >= 1.0 && avg_f <= 240.0) {
        chosen = avg;
    } else if (fmt) {
        AVRational g = av_guess_frame_rate((AVFormatContext *)fmt, (AVStream *)vst, NULL);
        double gf = (g.num > 0 && g.den > 0) ? (double)g.num / (double)g.den : 0.0;
        if (gf >= 1.0 && gf <= 240.0) chosen = g;
    }
    if ((chosen.num <= 0 || chosen.den <= 0) && real_f >= 1.0 && real_f <= 240.0)
        chosen = real;

    if (chosen.num > 0 && chosen.den > 0) {
        *out_num = chosen.num;
        *out_den = chosen.den;
    }
    /* 当平均帧率与基准帧率存在显著偏差（如动画 VFR 23.976/29.97 混切或 1000fps 时基）时标记 VFR。 */
    if (avg_f >= 1.0 && avg_f <= 240.0) {
        if (real_f > 240.0) {
            *out_vfr = 1;
        } else if (real_f >= 1.0 && fabs(avg_f - real_f) / avg_f > 0.015) {
            *out_vfr = 1;
        }
    }
}

static void extract_pix_fmt_traits(const AVCodecParameters *par, int32_t *out_bits, int32_t *out_chroma)
{
    *out_bits = 8;
    *out_chroma = 420;
    if (!par) return;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((enum AVPixelFormat)par->format);
    if (desc && desc->nb_components > 0) {
        if (desc->comp[0].depth >= 8) *out_bits = desc->comp[0].depth;
        if (desc->log2_chroma_w == 0 && desc->log2_chroma_h == 0) *out_chroma = 444;
        else if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 0) *out_chroma = 422;
        else *out_chroma = 420;
        return;
    }
    /* 容器尚未解析 pixel_format 时回退至编码 profile 兜底（覆盖 H.264 Hi10p / High 4:4:4 与 HEVC Main10）。 */
    if (par->codec_id == AV_CODEC_ID_H264) {
        if (par->profile == AV_PROFILE_H264_HIGH_444 ||
            par->profile == AV_PROFILE_H264_HIGH_444_PREDICTIVE ||
            par->profile == AV_PROFILE_H264_HIGH_444_INTRA) {
            *out_bits = 10;
            *out_chroma = 444;
        } else if (par->profile == AV_PROFILE_H264_HIGH_422 ||
                   par->profile == AV_PROFILE_H264_HIGH_422_INTRA) {
            *out_bits = 10;
            *out_chroma = 422;
        } else if (par->profile == AV_PROFILE_H264_HIGH_10 ||
                   par->profile == AV_PROFILE_H264_HIGH_10_INTRA) {
            *out_bits = 10;
        }
    } else if (par->codec_id == AV_CODEC_ID_HEVC) {
        if (par->profile == AV_PROFILE_HEVC_MAIN_10 || par->profile == AV_PROFILE_HEVC_REXT)
            *out_bits = 10;
    }
}

enum {
    AP_MEDIA_IO_BUFFER = 262144,
    AP_MEDIA_VIDEO_QUEUE = 16,
    AP_MEDIA_HISTORY_RING = 8,
    AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES = 8192
};

struct ApMediaSource {
    AVFormatContext *format;
    AVIOContext *io;
    ApHevcDecoder *video;
    AVPacket *packet;
    pthread_mutex_t queue_lock;
    bool queue_lock_init;
    AVFrame *queued[AP_MEDIA_VIDEO_QUEUE];
    int64_t queued_pts_us[AP_MEDIA_VIDEO_QUEUE];
    unsigned queue_head;
    unsigned queue_count;
    AVFrame *present_frame;
    AVFrame *history[AP_MEDIA_HISTORY_RING];
    int64_t history_pts_us[AP_MEDIA_HISTORY_RING];
    unsigned history_next;
    unsigned history_count;

    int video_stream;
    int audio_stream;
    int audio_stream_pair; /* 多单声道相机容器（如 Sony FX6 MXF 4×1ch PCM）的第二声道流 */
    AVCodecContext *audio_codec;
    AVCodecContext *audio_codec_pair;
    AVFrame *audio_frame;
    AVFrame *audio_frame_pair;
    struct SwrContext *swr;
    int swr_in_rate;
    int32_t audio_out_rate;
    int32_t audio_req_rate;
    int32_t audio_req_channels;
    int32_t audio_req_fmt;
    int32_t audio_out_channels;
    int32_t audio_out_fmt;
    bool audio_fmt_configured;
    enum AVSampleFormat swr_in_fmt;
    AVChannelLayout swr_in_layout;
    ApDvdAudio audio_sink;
    void *audio_opaque;
    ApPcmAudio audio_sink_ex;
    void *audio_opaque_ex;
    uint8_t *audio_ex_buf;
    size_t audio_ex_cap;
    uint8_t *audio_pack_buf;
    size_t audio_pack_cap;
    int16_t audio_scratch[AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES * 2];
    int16_t mono_left[AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES];
    int mono_left_frames;
    int64_t mono_left_pts;
    int16_t mono_right[AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES];
    int mono_right_frames;

    int64_t origin_us;
    int64_t last_video_pts_us;
    int64_t duration_us;
    int32_t rotation_degrees;
    bool drained;
    char error[192];
};

static int32_t compute_stream_rotation(const AVStream *stream)
{
    const AVPacketSideData *sd = av_packet_side_data_get(
        stream->codecpar->coded_side_data,
        stream->codecpar->nb_coded_side_data,
        AV_PKT_DATA_DISPLAYMATRIX);
    if (!sd || sd->size < 9 * (int)sizeof(int32_t))
        return 0;
    double theta = av_display_rotation_get((const int32_t *)sd->data);
    if (isnan(theta)) return 0;
    /* FFmpeg 返回逆时针角度，转换为顺时针 0/90/180/270。 */
    int deg = (int)llround(-theta) % 360;
    if (deg < 0) deg += 360;
    if (deg >= 45 && deg < 135) return 90;
    if (deg >= 135 && deg < 225) return 180;
    if (deg >= 225 && deg < 315) return 270;
    return 0;
}

static bool open_custom_avformat_filtered(ApDvdRead read_cb, ApDvdSeek seek_cb, void *opaque,
                                          AVFormatContext **out_fmt, AVIOContext **out_io,
                                          int64_t max_analyze_us, int64_t probesize_bytes,
                                          enum AVMediaType keep_only_type,
                                          char *err_buf, size_t err_cap)
{
    *out_fmt = NULL;
    *out_io = NULL;
    uint8_t *io_buf = av_malloc(AP_MEDIA_IO_BUFFER);
    if (!io_buf) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Out of memory allocating AVIO buffer");
        return false;
    }
    AVIOContext *io = avio_alloc_context(io_buf, AP_MEDIA_IO_BUFFER, 0, opaque, read_cb, NULL, seek_cb);
    if (!io) {
        av_free(io_buf);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Failed to allocate AVIO context");
        return false;
    }
    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) {
        av_freep(&io->buffer);
        avio_context_free(&io);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Failed to allocate AVFormat context");
        return false;
    }
    fmt->pb = io;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (max_analyze_us > 0) {
        fmt->max_analyze_duration = max_analyze_us;
        fmt->probesize = probesize_bytes > 0 ? probesize_bytes : (4 * 1024 * 1024);
    } else {
        /* 4K UHD 蓝光原盘码率可达 80~100 Mbps，适当放宽探测窗口确保 HEVC/TrueHD/PCM/PGS 流探测完整。 */
        fmt->max_analyze_duration = 6000000;
        fmt->probesize = 10 * 1024 * 1024;
    }
    int status = avformat_open_input(&fmt, NULL, NULL, NULL);
    if (status < 0) {
        char msg[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        av_strerror(status, msg, sizeof(msg));
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Open container failed: %s (%d)", msg, status);
        av_freep(&io->buffer);
        avio_context_free(&io);
        return false;
    }
    if (keep_only_type != AVMEDIA_TYPE_UNKNOWN) {
        /* 仅丢弃肯定无关的流（例如蓝光空 PGS 字幕/附件）；当探测音轨时保留视频与未知私有流，
         * 确保 4K UHD M2TS 私有音轨 PID（TrueHD/DTS-HD/LPCM）、容器原点与 MKV 视频 Cues 索引完整可用。 */
        for (unsigned i = 0; i < fmt->nb_streams; i++) {
            enum AVMediaType t = fmt->streams[i]->codecpar->codec_type;
            if (keep_only_type == AVMEDIA_TYPE_AUDIO) {
                if (t == AVMEDIA_TYPE_SUBTITLE || t == AVMEDIA_TYPE_ATTACHMENT || t == AVMEDIA_TYPE_DATA)
                    fmt->streams[i]->discard = AVDISCARD_ALL;
            } else if (t != keep_only_type) {
                fmt->streams[i]->discard = AVDISCARD_ALL;
            }
        }
    }
    status = avformat_find_stream_info(fmt, NULL);
    if (status < 0) {
        char msg[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        av_strerror(status, msg, sizeof(msg));
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "Probe container streams failed: %s (%d)", msg, status);
        avformat_close_input(&fmt);
        av_freep(&io->buffer);
        avio_context_free(&io);
        return false;
    }
    *out_fmt = fmt;
    *out_io = io;
    return true;
}

static bool open_custom_avformat(ApDvdRead read_cb, ApDvdSeek seek_cb, void *opaque,
                                 AVFormatContext **out_fmt, AVIOContext **out_io,
                                 int64_t max_analyze_us, char *err_buf, size_t err_cap)
{
    return open_custom_avformat_filtered(read_cb, seek_cb, opaque, out_fmt, out_io,
                                         max_analyze_us, 0, AVMEDIA_TYPE_UNKNOWN, err_buf, err_cap);
}

static inline int16_t clamp_float_to_s16(float v)
{
    if (isnan(v)) return 0;
    if (v >= 1.0f) return 32767;
    if (v <= -1.0f) return -32768;
    return (int16_t)(v * 32767.0f);
}

static float read_sample_f32(const AVFrame *f, int ch, int i)
{
    int channels = f->ch_layout.nb_channels;
    if (channels <= 0) return 0.0f;
    if (ch >= channels) ch = channels - 1;
    switch ((enum AVSampleFormat)f->format) {
    case AV_SAMPLE_FMT_FLTP:
        return ((const float *)f->extended_data[ch])[i];
    case AV_SAMPLE_FMT_FLT:
        return ((const float *)f->data[0])[i * channels + ch];
    case AV_SAMPLE_FMT_DBLP:
        return (float)((const double *)f->extended_data[ch])[i];
    case AV_SAMPLE_FMT_DBL:
        return (float)((const double *)f->data[0])[i * channels + ch];
    case AV_SAMPLE_FMT_S16P:
        return ((const int16_t *)f->extended_data[ch])[i] / 32768.0f;
    case AV_SAMPLE_FMT_S16:
        return ((const int16_t *)f->data[0])[i * channels + ch] / 32768.0f;
    case AV_SAMPLE_FMT_S32P:
        return (float)(((const int32_t *)f->extended_data[ch])[i] / 2147483648.0);
    case AV_SAMPLE_FMT_S32:
        return (float)(((const int32_t *)f->data[0])[i * channels + ch] / 2147483648.0);
    case AV_SAMPLE_FMT_U8P:
        return (((int)f->extended_data[ch][i]) - 128) / 128.0f;
    case AV_SAMPLE_FMT_U8:
        return (((int)f->data[0][i * channels + ch]) - 128) / 128.0f;
    default:
        return 0.0f;
    }
}

static void make_output_channel_layout(int channels, AVChannelLayout *out)
{
    memset(out, 0, sizeof(*out));
    switch (channels) {
    case 1: *out = (AVChannelLayout)AV_CHANNEL_LAYOUT_MONO; break;
    case 2: *out = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO; break;
    case 4: *out = (AVChannelLayout)AV_CHANNEL_LAYOUT_QUAD; break;
    case 6: *out = (AVChannelLayout)AV_CHANNEL_LAYOUT_5POINT1; break;
    case 8: *out = (AVChannelLayout)AV_CHANNEL_LAYOUT_7POINT1; break;
    default: av_channel_layout_default(out, (channels >= 1 && channels <= 8) ? channels : 2); break;
    }
}

static int32_t normalize_output_channels(int32_t req_channels, int32_t in_channels, bool configured)
{
    if (req_channels >= 1 && req_channels <= 8) {
        if (req_channels == 1 || req_channels == 2 || req_channels == 4 || req_channels == 6 || req_channels == 8)
            return req_channels;
        return req_channels > 6 ? 8 : (req_channels > 4 ? 6 : 2);
    }
    if (!configured) return 2;
    if (in_channels <= 1) return 1;
    if (in_channels == 2) return 2;
    if (in_channels <= 4) return 4;
    if (in_channels <= 6) return 6;
    return 8;
}

static int32_t normalize_output_rate(int32_t req_rate, int32_t in_rate, bool configured)
{
    if (req_rate >= 8000 && req_rate <= 768000) return req_rate;
    if (configured) return (in_rate >= 8000 && in_rate <= 768000) ? in_rate : 48000;
    return (in_rate >= 8000 && in_rate <= 48000) ? in_rate : 48000;
}

static enum AVSampleFormat pcm_fmt_to_swr_fmt(int32_t sample_fmt)
{
    switch (sample_fmt) {
    case AP_PCM_S24_3LE:
    case AP_PCM_S32: return AV_SAMPLE_FMT_S32;
    case AP_PCM_F32: return AV_SAMPLE_FMT_FLT;
    case AP_PCM_S16:
    default: return AV_SAMPLE_FMT_S16;
    }
}

static int32_t swr_fmt_bytes(enum AVSampleFormat fmt)
{
    switch (fmt) {
    case AV_SAMPLE_FMT_S32:
    case AV_SAMPLE_FMT_FLT: return 4;
    case AV_SAMPLE_FMT_S16:
    default: return 2;
    }
}

static bool ensure_dyn_buf(uint8_t **buf, size_t *cap, size_t need)
{
    if (*cap >= need) return true;
    size_t next = (*cap == 0) ? 65536 : *cap;
    while (next < need) {
        if (next > (size_t)16 * 1024 * 1024) return false;
        next *= 2;
    }
    uint8_t *mem = (uint8_t *)av_realloc(*buf, next);
    if (!mem) return false;
    *buf = mem;
    *cap = next;
    return true;
}

static bool init_normalized_swr(struct SwrContext **out_swr,
                                const AVChannelLayout *in_layout, enum AVSampleFormat in_fmt, int in_rate,
                                int out_channels, int32_t out_pcm_fmt, int out_rate)
{
    AVChannelLayout out_layout;
    make_output_channel_layout(out_channels, &out_layout);
    enum AVSampleFormat swr_out_fmt = pcm_fmt_to_swr_fmt(out_pcm_fmt);
    struct SwrContext *swr = NULL;
    if (swr_alloc_set_opts2(&swr, &out_layout, swr_out_fmt, out_rate,
                            in_layout, in_fmt, in_rate, 0, NULL) < 0 || !swr) {
        av_channel_layout_uninit(&out_layout);
        return false;
    }
    /* 多声道向少声道下混（例如 5.1/7.1 -> 2.0）强制归一化系数，彻底消除 ITU 矩阵叠加削波。 */
    if (in_layout->nb_channels > out_layout.nb_channels) {
        (void)av_opt_set_double(swr, "rematrix_maxval", 1.0, 0);
    }
    /* 同采样率、同声道数且整型位深保持/无损升位（S16->S24/S32 或 S32P->S32）禁用抖动噪声，保证位精确输出。 */
    bool same_rate_ch = (in_rate == out_rate && in_layout->nb_channels == out_layout.nb_channels);
    bool int_lossless = same_rate_ch && (
        ((in_fmt == AV_SAMPLE_FMT_S16 || in_fmt == AV_SAMPLE_FMT_S16P) &&
         (swr_out_fmt == AV_SAMPLE_FMT_S16 || swr_out_fmt == AV_SAMPLE_FMT_S32)) ||
        ((in_fmt == AV_SAMPLE_FMT_S32 || in_fmt == AV_SAMPLE_FMT_S32P) &&
         swr_out_fmt == AV_SAMPLE_FMT_S32));
    if (int_lossless) {
        (void)av_opt_set_int(swr, "dither_method", SWR_DITHER_NONE, 0);
    }
    if (swr_init(swr) < 0) {
        swr_free(&swr);
        av_channel_layout_uninit(&out_layout);
        return false;
    }
    av_channel_layout_uninit(&out_layout);
    *out_swr = swr;
    return true;
}

static void pack_s32_to_s24_3le(const int32_t *src, uint8_t *dst, int total_samples)
{
    for (int i = 0; i < total_samples; i++) {
        uint32_t v = (uint32_t)src[i];
        dst[i * 3] = (uint8_t)((v >> 8) & 0xFFu);
        dst[i * 3 + 1] = (uint8_t)((v >> 16) & 0xFFu);
        dst[i * 3 + 2] = (uint8_t)((v >> 24) & 0xFFu);
    }
}

static bool ensure_swr_stereo(ApMediaSource *src, const AVFrame *frame)
{
    AVChannelLayout in_layout = { 0 };
    if (frame->ch_layout.nb_channels <= 0) return false;
    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&in_layout, frame->ch_layout.nb_channels);
    } else if (av_channel_layout_copy(&in_layout, &frame->ch_layout) < 0) {
        return false;
    }

    bool use_ex = src->audio_sink_ex != NULL;
    int32_t target_rate = normalize_output_rate(src->audio_req_rate, frame->sample_rate, src->audio_fmt_configured || use_ex);
    int32_t target_ch = use_ex ? normalize_output_channels(src->audio_req_channels, in_layout.nb_channels, src->audio_fmt_configured || use_ex) : 2;
    int32_t target_fmt = use_ex ? src->audio_req_fmt : AP_PCM_S16;
    if (src->swr &&
        src->swr_in_rate == frame->sample_rate &&
        src->audio_out_rate == target_rate &&
        src->audio_out_channels == target_ch &&
        src->audio_out_fmt == target_fmt &&
        src->swr_in_fmt == (enum AVSampleFormat)frame->format &&
        av_channel_layout_compare(&src->swr_in_layout, &in_layout) == 0) {
        av_channel_layout_uninit(&in_layout);
        return true;
    }

    swr_free(&src->swr);
    av_channel_layout_uninit(&src->swr_in_layout);
    if (!init_normalized_swr(&src->swr, &in_layout, (enum AVSampleFormat)frame->format, frame->sample_rate,
                             target_ch, target_fmt, target_rate)) {
        av_channel_layout_uninit(&in_layout);
        return false;
    }
    src->swr_in_rate = frame->sample_rate;
    src->audio_out_rate = target_rate;
    src->audio_out_channels = target_ch;
    src->audio_out_fmt = target_fmt;
    src->swr_in_fmt = (enum AVSampleFormat)frame->format;
    src->swr_in_layout = in_layout;
    return true;
}

static void emit_stereo_pcm(ApMediaSource *src, const AVFrame *frame, const AVStream *stream)
{
    if ((!src->audio_sink && !src->audio_sink_ex) || frame->nb_samples <= 0 || frame->sample_rate <= 0)
        return;
    int64_t pts_us = 0;
    int64_t raw_pts = frame->best_effort_timestamp;
    if (raw_pts != AV_NOPTS_VALUE) {
        int64_t abs_us = av_rescale_q(raw_pts, stream->time_base, AV_TIME_BASE_Q);
        if (src->origin_us == AV_NOPTS_VALUE) src->origin_us = abs_us;
        pts_us = abs_us - src->origin_us;
        if (pts_us < 0) pts_us = 0;
    }

    /* 优先使用 libswresample 进行规范化 ITU 多声道下混与位精确/高精度格式转换。 */
    if (ensure_swr_stereo(src, frame)) {
        int out_rate = src->audio_out_rate > 0 ? src->audio_out_rate : 48000;
        int out_ch = src->audio_out_channels > 0 ? src->audio_out_channels : 2;
        int out_fmt = src->audio_out_fmt;
        int swr_bps = swr_fmt_bytes(pcm_fmt_to_swr_fmt(out_fmt));
        size_t need = (size_t)AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES * (size_t)out_ch * (size_t)swr_bps;
        uint8_t *out_buf = NULL;
        if (src->audio_sink_ex) {
            if (!ensure_dyn_buf(&src->audio_ex_buf, &src->audio_ex_cap, need)) return;
            out_buf = src->audio_ex_buf;
            if (out_fmt == AP_PCM_S24_3LE &&
                !ensure_dyn_buf(&src->audio_pack_buf, &src->audio_pack_cap, (size_t)AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES * (size_t)out_ch * 3u))
                return;
        } else {
            out_buf = (uint8_t *)src->audio_scratch;
        }
        uint8_t *out_planes[1] = { out_buf };
        int64_t cur_pts = pts_us;
        int converted = swr_convert(src->swr, out_planes, AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES,
                                    (const uint8_t *const *)frame->extended_data, frame->nb_samples);
        if (converted > 0) {
            if (src->audio_sink_ex) {
                if (out_fmt == AP_PCM_S24_3LE) {
                    pack_s32_to_s24_3le((const int32_t *)out_buf, src->audio_pack_buf, converted * out_ch);
                    src->audio_sink_ex(src->audio_opaque_ex, src->audio_pack_buf, converted, out_rate, out_ch, out_fmt, cur_pts);
                } else {
                    src->audio_sink_ex(src->audio_opaque_ex, out_buf, converted, out_rate, out_ch, out_fmt, cur_pts);
                }
            } else {
                src->audio_sink(src->audio_opaque, (const int16_t *)out_buf, converted, out_rate, 2, cur_pts);
            }
            cur_pts += ((int64_t)converted * 1000000LL) / out_rate;
            while (swr_get_out_samples(src->swr, 0) > 0) {
                int extra = swr_convert(src->swr, out_planes, AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES, NULL, 0);
                if (extra <= 0) break;
                if (src->audio_sink_ex) {
                    if (out_fmt == AP_PCM_S24_3LE) {
                        pack_s32_to_s24_3le((const int32_t *)out_buf, src->audio_pack_buf, extra * out_ch);
                        src->audio_sink_ex(src->audio_opaque_ex, src->audio_pack_buf, extra, out_rate, out_ch, out_fmt, cur_pts);
                    } else {
                        src->audio_sink_ex(src->audio_opaque_ex, out_buf, extra, out_rate, out_ch, out_fmt, cur_pts);
                    }
                } else {
                    src->audio_sink(src->audio_opaque, (const int16_t *)out_buf, extra, out_rate, 2, cur_pts);
                }
                cur_pts += ((int64_t)extra * 1000000LL) / out_rate;
            }
            return;
        }
    }

    if (!src->audio_sink) return;

    int channels = frame->ch_layout.nb_channels;
    int total = frame->nb_samples;
    int offset = 0;
    while (offset < total) {
        int chunk = total - offset;
        if (chunk > AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES) chunk = AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES;
        for (int i = 0; i < chunk; i++) {
            int idx = offset + i;
            float left = read_sample_f32(frame, 0, idx);
            float right = channels >= 2 ? read_sample_f32(frame, 1, idx) : left;
            if (channels == 3) {
                float center = read_sample_f32(frame, 2, idx) * 0.707f;
                left = (left + center) * 0.707f;
                right = (right + center) * 0.707f;
            } else if (channels == 4) {
                float sl = read_sample_f32(frame, 2, idx) * 0.707f;
                float sr = read_sample_f32(frame, 3, idx) * 0.707f;
                left = (left + sl) * 0.707f;
                right = (right + sr) * 0.707f;
            } else if (channels >= 6) {
                float center = read_sample_f32(frame, 2, idx) * 0.707f;
                float sl = read_sample_f32(frame, 4, idx) * 0.5f;
                float sr = read_sample_f32(frame, 5, idx) * 0.5f;
                if (channels >= 8) {
                    sl += read_sample_f32(frame, 6, idx) * 0.5f;
                    sr += read_sample_f32(frame, 7, idx) * 0.5f;
                } else if (channels == 7) {
                    float bc = read_sample_f32(frame, 6, idx) * 0.5f;
                    sl += bc;
                    sr += bc;
                }
                left = (left + center + sl) * 0.6f;
                right = (right + center + sr) * 0.6f;
            }
            src->audio_scratch[i * 2] = clamp_float_to_s16(left);
            src->audio_scratch[i * 2 + 1] = clamp_float_to_s16(right);
        }
        int64_t chunk_pts = pts_us + av_rescale_q(offset, (AVRational){ 1, frame->sample_rate }, AV_TIME_BASE_Q);
        src->audio_sink(src->audio_opaque, src->audio_scratch, chunk, frame->sample_rate, 2, chunk_pts);
        offset += chunk;
    }
}

static void flush_paired_mono_pcm(ApMediaSource *src, int sample_rate)
{
    if ((!src->audio_sink && !src->audio_sink_ex) || sample_rate <= 0) return;
    int count = src->mono_left_frames < src->mono_right_frames ? src->mono_left_frames : src->mono_right_frames;
    if (count <= 0) return;
    for (int i = 0; i < count; i++) {
        src->audio_scratch[i * 2] = src->mono_left[i];
        src->audio_scratch[i * 2 + 1] = src->mono_right[i];
    }
    if (src->audio_sink_ex)
        src->audio_sink_ex(src->audio_opaque_ex, (const uint8_t *)src->audio_scratch, count, sample_rate, 2, AP_PCM_S16, src->mono_left_pts);
    else
        src->audio_sink(src->audio_opaque, src->audio_scratch, count, sample_rate, 2, src->mono_left_pts);
    int rem_l = src->mono_left_frames - count;
    int rem_r = src->mono_right_frames - count;
    if (rem_l > 0) memmove(src->mono_left, src->mono_left + count, (size_t)rem_l * sizeof(int16_t));
    if (rem_r > 0) memmove(src->mono_right, src->mono_right + count, (size_t)rem_r * sizeof(int16_t));
    src->mono_left_frames = rem_l;
    src->mono_right_frames = rem_r;
    src->mono_left_pts += av_rescale_q(count, (AVRational){ 1, sample_rate }, AV_TIME_BASE_Q);
}

static void decode_media_audio_packet(ApMediaSource *src, int stream_idx, const AVPacket *pkt)
{
    if (!src->audio_sink && !src->audio_sink_ex) return;
    bool is_pair = (stream_idx == src->audio_stream_pair && src->audio_codec_pair != NULL);
    AVCodecContext *codec = is_pair ? src->audio_codec_pair : src->audio_codec;
    AVFrame *frame = is_pair ? src->audio_frame_pair : src->audio_frame;
    if (!codec || !frame) return;
    if (avcodec_send_packet(codec, pkt) < 0) return;
    const AVStream *stream = src->format->streams[stream_idx];
    while (avcodec_receive_frame(codec, frame) == 0) {
        if (src->audio_codec_pair != NULL) {
            int64_t pts_us = 0;
            if (frame->best_effort_timestamp != AV_NOPTS_VALUE) {
                int64_t abs_us = av_rescale_q(frame->best_effort_timestamp, stream->time_base, AV_TIME_BASE_Q);
                if (src->origin_us == AV_NOPTS_VALUE) src->origin_us = abs_us;
                pts_us = abs_us - src->origin_us;
                if (pts_us < 0) pts_us = 0;
            }
            int16_t *dst = is_pair ? src->mono_right : src->mono_left;
            int *dst_len = is_pair ? &src->mono_right_frames : &src->mono_left_frames;
            if (!is_pair && *dst_len == 0) src->mono_left_pts = pts_us;
            int avail = AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES - *dst_len;
            int take = frame->nb_samples < avail ? frame->nb_samples : avail;
            for (int i = 0; i < take; i++)
                dst[*dst_len + i] = clamp_float_to_s16(read_sample_f32(frame, 0, i));
            *dst_len += take;
            flush_paired_mono_pcm(src, frame->sample_rate);
        } else {
            emit_stereo_pcm(src, frame, stream);
        }
        av_frame_unref(frame);
    }
}

int32_t ap_media_open(ApDvdRead read, ApDvdSeek seek, void *opaque, int32_t video_only, ApMediaSource **output)
{
    if (!read || !seek || !output) return AP_HEVC_INVALID;
    *output = NULL;
    ApMediaSource *src = av_mallocz(sizeof(*src));
    if (!src) return AP_HEVC_MEMORY;
    src->video_stream = -1;
    src->audio_stream = -1;
    src->audio_stream_pair = -1;
    src->origin_us = AV_NOPTS_VALUE;
    src->last_video_pts_us = AV_NOPTS_VALUE;
    pthread_mutex_init(&src->queue_lock, NULL);
    src->queue_lock_init = true;

    /* 探测前即丢弃 DATA(rtmd/tmcd/gpmd)/ATTACHMENT/SUBTITLE 流，避免高码率相机素材探测阻塞。 */
    if (!open_custom_avformat_filtered(read, seek, opaque, &src->format, &src->io,
                                       2500000, 6 * 1024 * 1024, AVMEDIA_TYPE_AUDIO,
                                       src->error, sizeof(src->error))) {
        ap_media_close(src);
        return AP_HEVC_CODEC;
    }

    /* 优先选择非封面图、最高分辨率的主视频轨（跳过 4K UHD 蓝光次级杜比视界增强层 PID 0x1015）。 */
    int64_t best_pixels = -1;
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        AVStream *st = src->format->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) continue;
        if (st->disposition & AV_DISPOSITION_ATTACHED_PIC) continue;
        if (!avcodec_find_decoder(st->codecpar->codec_id)) continue;
        int64_t pixels = (int64_t)st->codecpar->width * (int64_t)st->codecpar->height;
        /* 蓝光标准主视频固定在 PID 0x1011，次级 DV 增强层固定在 PID 0x1015。 */
        if (st->id == 0x1011) pixels += INT64_C(1) << 40;
        else if (st->id >= 0x1012 && st->id <= 0x101f && best_pixels >= 0) continue;
        if (st->disposition & AV_DISPOSITION_DEFAULT) pixels += 1;
        if (src->video_stream < 0 || pixels > best_pixels) {
            src->video_stream = (int)i;
            best_pixels = pixels;
        }
    }
    if (src->video_stream < 0) {
        ap_media_close(src);
        return AP_HEVC_CODEC;
    }

    AVStream *vst = src->format->streams[src->video_stream];
    src->video = ap_internal_alloc_decoder_from_stream(vst, src->error, sizeof(src->error));
    if (!src->video) {
        ap_media_close(src);
        return AP_HEVC_CODEC;
    }
    src->rotation_degrees = compute_stream_rotation(vst);
    if (src->format->duration != AV_NOPTS_VALUE && src->format->duration > 0)
        src->duration_us = src->format->duration;
    else if (vst->duration != AV_NOPTS_VALUE && vst->duration > 0)
        src->duration_us = av_rescale_q(vst->duration, vst->time_base, AV_TIME_BASE_Q);

    if (!video_only) {
        for (unsigned i = 0; i < src->format->nb_streams; i++) {
            AVStream *st = src->format->streams[i];
            if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
            const AVCodec *ac = avcodec_find_decoder(st->codecpar->codec_id);
            if (!ac) continue;
            AVCodecContext *actx = avcodec_alloc_context3(ac);
            if (!actx) break;
            if (avcodec_parameters_to_context(actx, st->codecpar) >= 0 && avcodec_open2(actx, ac, NULL) >= 0) {
                src->audio_stream = (int)i;
                src->audio_codec = actx;
                src->audio_frame = av_frame_alloc();
                break;
            }
            avcodec_free_context(&actx);
        }
        /* 若主音轨是单声道且紧随同采样率单声道轨（如 Sony FX6 MXF 的 4×1ch PCM24），自动配对为立体声 L/R。 */
        if (src->audio_stream >= 0 && src->audio_codec &&
            src->format->streams[src->audio_stream]->codecpar->ch_layout.nb_channels == 1) {
            int base_rate = src->format->streams[src->audio_stream]->codecpar->sample_rate;
            for (unsigned i = (unsigned)src->audio_stream + 1; i < src->format->nb_streams; i++) {
                AVStream *st = src->format->streams[i];
                if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
                if (st->codecpar->ch_layout.nb_channels != 1 || st->codecpar->sample_rate != base_rate) continue;
                const AVCodec *ac = avcodec_find_decoder(st->codecpar->codec_id);
                if (!ac) continue;
                AVCodecContext *actx = avcodec_alloc_context3(ac);
                if (!actx) break;
                if (avcodec_parameters_to_context(actx, st->codecpar) >= 0 && avcodec_open2(actx, ac, NULL) >= 0) {
                    src->audio_stream_pair = (int)i;
                    src->audio_codec_pair = actx;
                    src->audio_frame_pair = av_frame_alloc();
                    break;
                }
                avcodec_free_context(&actx);
            }
        }
    }

    /* 丢弃无关流（例如 Sony rtmd、SMPTE 436M anc 与未选中轨道），减少 I/O 负担。 */
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        int idx = (int)i;
        if (idx != src->video_stream && idx != src->audio_stream && idx != src->audio_stream_pair)
            src->format->streams[i]->discard = AVDISCARD_ALL;
    }

    src->packet = av_packet_alloc();
    if (!src->packet) {
        ap_media_close(src);
        return AP_HEVC_MEMORY;
    }

    *output = src;
    return AP_HEVC_OK;
}

int32_t ap_media_get_info(const ApMediaSource *source, ApMediaInfo *info)
{
    if (!source || !info || source->video_stream < 0) return AP_HEVC_INVALID;
    memset(info, 0, sizeof(*info));
    const AVStream *vst = source->format->streams[source->video_stream];
    info->width = vst->codecpar->width;
    info->height = vst->codecpar->height;
    info->rotation_degrees = source->rotation_degrees;
    info->duration_us = source->duration_us;
    extract_stream_fps(source->format, vst, &info->fps_num, &info->fps_den, &info->is_vfr);
    extract_pix_fmt_traits(vst->codecpar, &info->bit_depth, &info->chroma_subsampling);
    info->color_primaries = (int32_t)vst->codecpar->color_primaries;
    info->color_trc = (int32_t)vst->codecpar->color_trc;
    info->color_space = (int32_t)vst->codecpar->color_space;
    info->color_range = (int32_t)vst->codecpar->color_range;
    const AVPacketSideData *dovi_sd = av_packet_side_data_get(
        vst->codecpar->coded_side_data, vst->codecpar->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
    if (dovi_sd && dovi_sd->data && dovi_sd->size >= sizeof(AVDOVIDecoderConfigurationRecord)) {
        const AVDOVIDecoderConfigurationRecord *cfg = (const AVDOVIDecoderConfigurationRecord *)dovi_sd->data;
        info->has_dovi = 1;
        info->dovi_profile = (int32_t)cfg->dv_profile;
    } else if (vst->codecpar->color_space == AVCOL_SPC_IPT_C2 || vst->codecpar->color_space == AVCOL_SPC_ICTCP) {
        info->has_dovi = 1;
        info->dovi_profile = 5;
    }
    const char *vname = ap_hevc_decoder_name(source->video);
    if (vname) snprintf(info->video_codec, sizeof(info->video_codec), "%s", vname);
    if (source->audio_stream >= 0 && source->audio_codec) {
        const AVStream *ast = source->format->streams[source->audio_stream];
        info->has_audio = 1;
        int raw_rate = ast->codecpar->sample_rate;
        info->audio_sample_rate = (raw_rate >= 8000 && raw_rate <= 48000) ? raw_rate : 48000;
        info->audio_channels = source->audio_codec_pair ? 2 : ast->codecpar->ch_layout.nb_channels;
        if (source->audio_codec->codec && source->audio_codec->codec->name)
            snprintf(info->audio_codec, sizeof(info->audio_codec), "%s", source->audio_codec->codec->name);
    }
    return AP_HEVC_OK;
}

int32_t ap_media_get_audio_track_count(const ApMediaSource *source)
{
    if (!source || !source->format) return 0;
    int32_t count = 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        const AVStream *st = source->format->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && avcodec_find_decoder(st->codecpar->codec_id))
            count++;
    }
    return count;
}

int32_t ap_media_get_audio_track(const ApMediaSource *source, int32_t ordinal, ApMediaAudioTrack *track)
{
    if (!source || !source->format || !track || ordinal < 0) return 0;
    int32_t seen = 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        const AVStream *st = source->format->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        const AVCodec *ac = avcodec_find_decoder(st->codecpar->codec_id);
        if (!ac) continue;
        if (seen++ != ordinal) continue;
        memset(track, 0, sizeof(*track));
        track->stream_index = (int32_t)i;
        track->sample_rate = st->codecpar->sample_rate;
        track->channels = st->codecpar->ch_layout.nb_channels;
        track->is_default = (st->disposition & AV_DISPOSITION_DEFAULT) ? 1 : 0;
        if (ac->name) snprintf(track->codec_name, sizeof(track->codec_name), "%s", ac->name);
        const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
        if (lang && lang->value) snprintf(track->language, sizeof(track->language), "%s", lang->value);
        const AVDictionaryEntry *title = av_dict_get(st->metadata, "title", NULL, 0);
        if (title && title->value) snprintf(track->title, sizeof(track->title), "%s", title->value);
        return 1;
    }
    return 0;
}

int32_t ap_media_select_audio(ApMediaSource *source, int32_t stream_index)
{
    if (!source || !source->format || stream_index < 0 || (unsigned)stream_index >= source->format->nb_streams)
        return AP_HEVC_INVALID;
    AVStream *st = source->format->streams[stream_index];
    if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) return AP_HEVC_INVALID;
    const AVCodec *ac = avcodec_find_decoder(st->codecpar->codec_id);
    if (!ac) return AP_HEVC_CODEC;
    AVCodecContext *actx = avcodec_alloc_context3(ac);
    if (!actx) return AP_HEVC_MEMORY;
    if (avcodec_parameters_to_context(actx, st->codecpar) < 0 || avcodec_open2(actx, ac, NULL) < 0) {
        avcodec_free_context(&actx);
        return AP_HEVC_CODEC;
    }
    if (!source->audio_frame) source->audio_frame = av_frame_alloc();
    if (!source->audio_frame) {
        avcodec_free_context(&actx);
        return AP_HEVC_MEMORY;
    }
    avcodec_free_context(&source->audio_codec);
    avcodec_free_context(&source->audio_codec_pair);
    av_frame_free(&source->audio_frame_pair);
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    source->audio_stream = stream_index;
    source->audio_stream_pair = -1;
    source->audio_codec = actx;
    source->mono_left_frames = 0;
    source->mono_right_frames = 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        int idx = (int)i;
        source->format->streams[i]->discard =
            (idx == source->video_stream || idx == source->audio_stream) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
    return AP_HEVC_OK;
}

int32_t ap_media_set_output_size(ApMediaSource *source, int32_t max_width, int32_t max_height)
{
    return source ? ap_hevc_set_output_size(source->video, max_width, max_height) : AP_HEVC_INVALID;
}

void ap_media_set_decode_pressure(ApMediaSource *source, int32_t level)
{
    if (source && source->video)
        ap_internal_set_decode_pressure(source->video, level);
}

int32_t ap_media_set_hdr_tone_map(ApMediaSource *source, int32_t enabled, float target_peak_nits)
{
    return (source && source->video)
        ? ap_hevc_set_hdr_tone_map(source->video, enabled, target_peak_nits)
        : AP_HEVC_INVALID;
}

int32_t ap_media_represent(ApMediaSource *source)
{
    if (!source || !source->video || !source->present_frame || !source->present_frame->data[0])
        return AP_HEVC_AGAIN;
    return ap_internal_present_frame(source->video, source->present_frame);
}

int32_t ap_media_bind_audio(ApMediaSource *source, ApDvdAudio sink, void *opaque)
{
    if (!source || !source->audio_codec) return 0;
    source->audio_sink = sink;
    source->audio_opaque = opaque;
    return 1;
}

int32_t ap_media_set_output_format(ApMediaSource *source, int32_t target_rate, int32_t target_channels, int32_t sample_fmt)
{
    if (!source) return AP_HEVC_INVALID;
    source->audio_req_rate = target_rate > 0 ? target_rate : 0;
    source->audio_req_channels = target_channels > 0 ? target_channels : 0;
    source->audio_req_fmt = (sample_fmt >= AP_PCM_S16 && sample_fmt <= AP_PCM_F32) ? sample_fmt : AP_PCM_S16;
    source->audio_fmt_configured = true;
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    return AP_HEVC_OK;
}

int32_t ap_media_bind_audio_ex(ApMediaSource *source, ApPcmAudio sink, void *opaque)
{
    if (!source || !source->audio_codec) return 0;
    source->audio_sink_ex = sink;
    source->audio_opaque_ex = opaque;
    return 1;
}

int32_t ap_media_set_surface(ApMediaSource *source, void *env, void *surface)
{
    return source ? ap_hevc_set_surface(source->video, env, surface) : AP_HEVC_INVALID;
}

static int32_t media_next_frame(ApMediaSource *src, ApHevcFrame *frame)
{
    AVStream *vst = src->format->streams[src->video_stream];
    for (int attempt = 0; attempt < 8192; attempt++) {
        int32_t received = ap_hevc_receive(src->video, frame);
        if (received == AP_HEVC_OK) {
            int64_t ts_us;
            if (frame->pts_us != AV_NOPTS_VALUE) {
                int64_t abs_us = av_rescale_q(frame->pts_us, vst->time_base, AV_TIME_BASE_Q);
                if (src->origin_us == AV_NOPTS_VALUE) src->origin_us = abs_us;
                ts_us = abs_us - src->origin_us;
                if (ts_us < 0) ts_us = 0;
            } else if (src->last_video_pts_us != AV_NOPTS_VALUE) {
                AVRational fps = av_guess_frame_rate(src->format, vst, ap_internal_frame(src->video));
                int64_t step = (fps.num > 0 && fps.den > 0) ? av_rescale_q(1, av_inv_q(fps), AV_TIME_BASE_Q) : 33333;
                ts_us = src->last_video_pts_us + step;
            } else {
                ts_us = 0;
            }
            src->last_video_pts_us = ts_us;
            frame->pts_us = ts_us;
            return AP_HEVC_OK;
        }
        if (received != AP_HEVC_AGAIN) return received;
        if (src->drained) return AP_HEVC_EOS;

        int read = av_read_frame(src->format, src->packet);
        if (read == AVERROR_EOF) {
            src->drained = true;
            if (src->audio_codec) decode_media_audio_packet(src, src->audio_stream, NULL);
            if (src->audio_codec_pair) decode_media_audio_packet(src, src->audio_stream_pair, NULL);
            int32_t sent = ap_internal_send_avpacket(src->video, NULL);
            if (sent < 0) return sent;
            continue;
        }
        if (read < 0) return ap_internal_set_error(src->video, AP_HEVC_CODEC, "Container read packet failed", read);

        int idx = src->packet->stream_index;
        int32_t send = AP_HEVC_OK;
        if (idx == src->video_stream) {
            send = ap_internal_send_avpacket(src->video, src->packet);
        } else if (idx == src->audio_stream || idx == src->audio_stream_pair) {
            decode_media_audio_packet(src, idx, src->packet);
        }
        av_packet_unref(src->packet);
        if (send < 0 && send != AP_HEVC_AGAIN) return send;
    }
    return ap_internal_set_error(src->video, AP_HEVC_CODEC, "Container did not yield video frame within packet budget", 0);
}

int32_t ap_media_queue_next(ApMediaSource *source, ApHevcFrame *frame)
{
    if (!source || !frame) return AP_HEVC_INVALID;
    pthread_mutex_lock(&source->queue_lock);
    const bool full = source->queue_count >= AP_MEDIA_VIDEO_QUEUE;
    pthread_mutex_unlock(&source->queue_lock);
    if (full) return AP_HEVC_AGAIN;

    int32_t status = media_next_frame(source, frame);
    if (status != AP_HEVC_OK) return status;

    pthread_mutex_lock(&source->queue_lock);
    if (source->queue_count >= AP_MEDIA_VIDEO_QUEUE) {
        ap_internal_set_frame_available(source->video, false);
        av_frame_unref(ap_internal_frame(source->video));
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_AGAIN;
    }
    unsigned slot = (source->queue_head + source->queue_count) % AP_MEDIA_VIDEO_QUEUE;
    AVFrame *hold = source->queued[slot];
    if (!hold) hold = source->queued[slot] = av_frame_alloc();
    if (!hold) {
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_MEMORY;
    }
    av_frame_move_ref(hold, ap_internal_frame(source->video));
    source->queued_pts_us[slot] = frame->pts_us;
    ap_internal_set_frame_available(source->video, false);
    source->queue_count++;
    pthread_mutex_unlock(&source->queue_lock);
    return AP_HEVC_OK;
}

static void record_media_history(ApMediaSource *source, const AVFrame *presented, int64_t pts_us)
{
    if (!source || !presented || pts_us < 0) return;
    unsigned slot = source->history_next % AP_MEDIA_HISTORY_RING;
    if (!source->history[slot]) source->history[slot] = av_frame_alloc();
    if (!source->history[slot]) return;
    av_frame_unref(source->history[slot]);
    if (av_frame_ref(source->history[slot], presented) == 0) {
        source->history_pts_us[slot] = pts_us;
        source->history_next = (slot + 1) % AP_MEDIA_HISTORY_RING;
        if (source->history_count < AP_MEDIA_HISTORY_RING) source->history_count++;
    }
}

int32_t ap_media_queue_pop(ApMediaSource *source, int32_t present)
{
    if (!source) return AP_HEVC_INVALID;
    pthread_mutex_lock(&source->queue_lock);
    if (source->queue_count == 0) {
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_INVALID;
    }
    AVFrame *hold = source->queued[source->queue_head];
    int64_t pts_us = source->queued_pts_us[source->queue_head];
    source->queue_head = (source->queue_head + 1) % AP_MEDIA_VIDEO_QUEUE;
    source->queue_count--;
    if (!present) {
        av_frame_unref(hold);
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_OK;
    }
    if (!source->present_frame) source->present_frame = av_frame_alloc();
    if (!source->present_frame) {
        av_frame_unref(hold);
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_MEMORY;
    }
    av_frame_unref(source->present_frame);
    av_frame_move_ref(source->present_frame, hold);
    pthread_mutex_unlock(&source->queue_lock);

    /* 在释放 queue_lock 后渲染呈现，与解码线程完全解耦并行！ */
    int32_t status = ap_internal_present_frame(source->video, source->present_frame);
    if (status == AP_HEVC_OK) {
        pthread_mutex_lock(&source->queue_lock);
        record_media_history(source, source->present_frame, pts_us);
        pthread_mutex_unlock(&source->queue_lock);
    }
    return status;
}

int32_t ap_media_present_history(ApMediaSource *source, int64_t before_pts_us, ApHevcFrame *out_frame)
{
    if (!source) return AP_HEVC_AGAIN;
    pthread_mutex_lock(&source->queue_lock);
    if (source->history_count == 0) {
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_AGAIN;
    }
    int best = -1;
    int64_t best_pts = -1;
    for (unsigned i = 0; i < source->history_count; i++) {
        AVFrame *f = source->history[i];
        int64_t p = source->history_pts_us[i];
        if (!f || !f->data[0]) continue;
        if (p < before_pts_us - 1000 && p > best_pts) {
            best = (int)i;
            best_pts = p;
        }
    }
    if (best < 0) {
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_AGAIN;
    }
    if (!source->present_frame) source->present_frame = av_frame_alloc();
    if (!source->present_frame) {
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_MEMORY;
    }
    av_frame_unref(source->present_frame);
    if (av_frame_ref(source->present_frame, source->history[best]) < 0) {
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_MEMORY;
    }
    pthread_mutex_unlock(&source->queue_lock);

    int32_t status = ap_internal_present_frame(source->video, source->present_frame);
    if (status == AP_HEVC_OK && out_frame) {
        memset(out_frame, 0, sizeof(*out_frame));
        out_frame->width = source->present_frame->width;
        out_frame->height = source->present_frame->height;
        out_frame->pts_us = best_pts;
    }
    return status;
}

int32_t ap_media_copy_rgba(ApMediaSource *source, uint8_t *rgba, int32_t stride, size_t capacity)
{
    if (!source) return AP_HEVC_INVALID;
    pthread_mutex_lock(&source->queue_lock);
    if (source->queue_count == 0) {
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_INVALID;
    }
    AVFrame *hold = source->queued[source->queue_head];
    source->queue_head = (source->queue_head + 1) % AP_MEDIA_VIDEO_QUEUE;
    source->queue_count--;
    if (!source->present_frame) source->present_frame = av_frame_alloc();
    if (!source->present_frame) {
        av_frame_unref(hold);
        pthread_mutex_unlock(&source->queue_lock);
        return AP_HEVC_MEMORY;
    }
    av_frame_unref(source->present_frame);
    av_frame_move_ref(source->present_frame, hold);
    pthread_mutex_unlock(&source->queue_lock);
    return ap_internal_copy_frame_rgba(source->video, source->present_frame, rgba, stride, capacity);
}

int32_t ap_media_seek(ApMediaSource *source, int64_t target_us)
{
    if (!source || target_us < 0) return AP_HEVC_INVALID;
    AVStream *vst = source->format->streams[source->video_stream];
    int64_t abs_us = (source->origin_us == AV_NOPTS_VALUE ? 0 : source->origin_us) + target_us;
    int64_t ts = av_rescale_q(abs_us, AV_TIME_BASE_Q, vst->time_base);
    int res = av_seek_frame(source->format, source->video_stream, ts, AVSEEK_FLAG_BACKWARD);
    if (res < 0)
        res = avformat_seek_file(source->format, -1, INT64_MIN, abs_us, abs_us, 0);
    if (res < 0)
        return ap_internal_set_error(source->video, AP_HEVC_CODEC, "Container seek failed", res);

    pthread_mutex_lock(&source->queue_lock);
    for (unsigned i = 0; i < AP_MEDIA_VIDEO_QUEUE; i++)
        if (source->queued[i]) av_frame_unref(source->queued[i]);
    for (unsigned i = 0; i < AP_MEDIA_HISTORY_RING; i++)
        if (source->history[i]) av_frame_unref(source->history[i]);
    source->queue_head = source->queue_count = 0;
    source->history_next = source->history_count = 0;
    pthread_mutex_unlock(&source->queue_lock);
    ap_hevc_flush(source->video);
    if (source->audio_codec) avcodec_flush_buffers(source->audio_codec);
    if (source->audio_codec_pair) avcodec_flush_buffers(source->audio_codec_pair);
    if (source->audio_frame) av_frame_unref(source->audio_frame);
    if (source->audio_frame_pair) av_frame_unref(source->audio_frame_pair);
    source->mono_left_frames = 0;
    source->mono_right_frames = 0;
    av_packet_unref(source->packet);
    source->last_video_pts_us = AV_NOPTS_VALUE;
    source->drained = false;
    return AP_HEVC_OK;
}

const char *ap_media_last_error(const ApMediaSource *source)
{
    if (!source) return "No software media source";
    const char *v = source->video ? ap_hevc_last_error(source->video) : NULL;
    return (v && v[0]) ? v : source->error;
}

void ap_media_close(ApMediaSource *source)
{
    if (!source) return;
    for (unsigned i = 0; i < AP_MEDIA_VIDEO_QUEUE; i++) av_frame_free(&source->queued[i]);
    for (unsigned i = 0; i < AP_MEDIA_HISTORY_RING; i++) av_frame_free(&source->history[i]);
    av_frame_free(&source->present_frame);
    if (source->queue_lock_init) pthread_mutex_destroy(&source->queue_lock);
    av_packet_free(&source->packet);
    avformat_close_input(&source->format);
    if (source->io) {
        av_freep(&source->io->buffer);
        avio_context_free(&source->io);
    }
    ap_hevc_close(source->video);
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    av_freep(&source->audio_ex_buf);
    av_freep(&source->audio_pack_buf);
    av_frame_free(&source->audio_frame);
    av_frame_free(&source->audio_frame_pair);
    avcodec_free_context(&source->audio_codec);
    avcodec_free_context(&source->audio_codec_pair);
    av_free(source);
}

/* =========================== 原生内嵌字幕探测 / 文本抽取 / 位图解码 =========================== */

static bool is_bitmap_subtitle_codec(enum AVCodecID id)
{
    return id == AV_CODEC_ID_HDMV_PGS_SUBTITLE ||
           id == AV_CODEC_ID_DVD_SUBTITLE ||
           id == AV_CODEC_ID_DVB_SUBTITLE ||
           id == AV_CODEC_ID_XSUB;
}

static bool is_font_attachment(const AVStream *st, const char **out_name)
{
    const AVDictionaryEntry *fn = av_dict_get(st->metadata, "filename", NULL, 0);
    const AVDictionaryEntry *mt = av_dict_get(st->metadata, "mimetype", NULL, 0);
    const char *name = fn ? fn->value : "";
    *out_name = name;
    if (mt && mt->value) {
        if (strstr(mt->value, "font") || strstr(mt->value, "truetype") || strstr(mt->value, "opentype"))
            return true;
    }
    size_t len = strlen(name);
    if (len >= 4) {
        const char *ext = name + len - 4;
        if (!strcasecmp(ext, ".ttf") || !strcasecmp(ext, ".otf") || !strcasecmp(ext, ".ttc"))
            return true;
    }
    return false;
}

int32_t ap_sub_probe(ApDvdRead read, ApDvdSeek seek, void *opaque,
                     ApSubTrackCallback on_track, ApSubFontCallback on_font, void *cb_opaque)
{
    if (!read || !seek) return AP_HEVC_INVALID;
    AVFormatContext *fmt = NULL;
    AVIOContext *io = NULL;
    char err[192] = { 0 };
    if (!open_custom_avformat(read, seek, opaque, &fmt, &io, 1500000, err, sizeof(err)))
        return AP_HEVC_CODEC;

    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        const AVStream *st = fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && on_track) {
            ApSubTrackInfo info;
            memset(&info, 0, sizeof(info));
            info.stream_index = (int32_t)i;
            info.is_bitmap = is_bitmap_subtitle_codec(st->codecpar->codec_id) ? 1 : 0;
            info.is_default = (st->disposition & AV_DISPOSITION_DEFAULT) ? 1 : 0;
            info.is_forced = (st->disposition & AV_DISPOSITION_FORCED) ? 1 : 0;
            const char *cname = avcodec_get_name(st->codecpar->codec_id);
            if (cname) snprintf(info.codec_name, sizeof(info.codec_name), "%s", cname);
            const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
            if (lang && lang->value) snprintf(info.language, sizeof(info.language), "%s", lang->value);
            const AVDictionaryEntry *title = av_dict_get(st->metadata, "title", NULL, 0);
            if (title && title->value) snprintf(info.title, sizeof(info.title), "%s", title->value);
            on_track(cb_opaque, &info, st->codecpar->extradata, st->codecpar->extradata_size);
        } else if (st->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT && on_font &&
                   st->codecpar->extradata && st->codecpar->extradata_size > 0 &&
                   st->codecpar->extradata_size <= 24 * 1024 * 1024) {
            const char *fname = NULL;
            if (is_font_attachment(st, &fname))
                on_font(cb_opaque, fname, st->codecpar->extradata, st->codecpar->extradata_size);
        }
    }

    avformat_close_input(&fmt);
    av_freep(&io->buffer);
    avio_context_free(&io);
    return AP_HEVC_OK;
}

int32_t ap_sub_extract_text(ApDvdRead read, ApDvdSeek seek, void *opaque,
                            int32_t stream_index, ApSubTextCallback on_header,
                            ApSubTextCallback on_event, void *cb_opaque)
{
    if (!read || !seek || !on_event || stream_index < 0) return AP_HEVC_INVALID;
    AVFormatContext *fmt = NULL;
    AVIOContext *io = NULL;
    char err[192] = { 0 };
    if (!open_custom_avformat(read, seek, opaque, &fmt, &io, 1500000, err, sizeof(err)))
        return AP_HEVC_CODEC;

    int32_t ret = AP_HEVC_OK;
    AVCodecContext *dec = NULL;
    AVPacket *pkt = NULL;

    if ((unsigned)stream_index >= fmt->nb_streams ||
        fmt->streams[stream_index]->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE ||
        is_bitmap_subtitle_codec(fmt->streams[stream_index]->codecpar->codec_id)) {
        ret = AP_HEVC_INVALID;
        goto done;
    }

    /* 计算容器/主视频时间轴原点，与播放器 0 起点对齐，消除非零 start_time 容器的字幕偏移。 */
    int64_t sub_origin_us = 0;
    if (fmt->start_time != AV_NOPTS_VALUE) {
        sub_origin_us = fmt->start_time;
    } else {
        int64_t earliest = AV_NOPTS_VALUE;
        for (unsigned i = 0; i < fmt->nb_streams; i++) {
            const AVStream *s = fmt->streams[i];
            if ((s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO || s->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) &&
                s->start_time != AV_NOPTS_VALUE) {
                int64_t us = av_rescale_q(s->start_time, s->time_base, AV_TIME_BASE_Q);
                if (earliest == AV_NOPTS_VALUE || us < earliest) earliest = us;
            }
        }
        if (earliest != AV_NOPTS_VALUE) sub_origin_us = earliest;
    }

    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        if ((int32_t)i != stream_index)
            fmt->streams[i]->discard = AVDISCARD_ALL;
    }

    AVStream *st = fmt->streams[stream_index];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) {
        ret = AP_HEVC_CODEC;
        goto done;
    }
    dec = avcodec_alloc_context3(codec);
    if (!dec || avcodec_parameters_to_context(dec, st->codecpar) < 0) {
        ret = AP_HEVC_CODEC;
        goto done;
    }
    dec->pkt_timebase = st->time_base;
    if (avcodec_open2(dec, codec, NULL) < 0) {
        ret = AP_HEVC_CODEC;
        goto done;
    }

    if (on_header) {
        if (dec->subtitle_header && dec->subtitle_header_size > 0)
            on_header(cb_opaque, 0, 0, dec->subtitle_header, dec->subtitle_header_size);
        else if (st->codecpar->extradata && st->codecpar->extradata_size > 0)
            on_header(cb_opaque, 0, 0, st->codecpar->extradata, st->codecpar->extradata_size);
    }

    pkt = av_packet_alloc();
    if (!pkt) {
        ret = AP_HEVC_MEMORY;
        goto done;
    }

    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == stream_index) {
            AVSubtitle sub;
            memset(&sub, 0, sizeof(sub));
            int got = 0;
            if (avcodec_decode_subtitle2(dec, &sub, &got, pkt) >= 0 && got) {
                int64_t raw_base_us = (pkt->pts != AV_NOPTS_VALUE)
                    ? av_rescale_q(pkt->pts, st->time_base, AV_TIME_BASE_Q)
                    : (sub.pts != AV_NOPTS_VALUE ? sub.pts : sub_origin_us);
                int64_t base_us = raw_base_us - sub_origin_us;
                if (base_us < 0) base_us = 0;
                int64_t start_us = base_us + (int64_t)sub.start_display_time * 1000;
                int64_t end_us;
                if (sub.end_display_time > sub.start_display_time && sub.end_display_time < 600000u)
                    end_us = base_us + (int64_t)sub.end_display_time * 1000;
                else if (pkt->duration > 0)
                    end_us = base_us + av_rescale_q(pkt->duration, st->time_base, AV_TIME_BASE_Q);
                else
                    end_us = start_us + 4000000;

                for (unsigned r = 0; r < sub.num_rects; r++) {
                    const AVSubtitleRect *rect = sub.rects[r];
                    if (!rect) continue;
                    const char *line = (rect->type == SUBTITLE_ASS && rect->ass) ? rect->ass : rect->text;
                    if (line && line[0])
                        on_event(cb_opaque, start_us, end_us, (const uint8_t *)line, (int32_t)strlen(line));
                }
                avsubtitle_free(&sub);
            }
        }
        av_packet_unref(pkt);
    }

done:
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    av_freep(&io->buffer);
    avio_context_free(&io);
    return ret;
}

struct ApSubBitmapSource {
    AVFormatContext *format;
    AVIOContext *io;
    AVCodecContext *codec;
    AVPacket *packet;
    int stream_index;
    int video_stream;
    int64_t origin_us;
    int canvas_width;
    int canvas_height;
};

int32_t ap_sub_bitmap_open(ApDvdRead read, ApDvdSeek seek, void *opaque,
                           int32_t stream_index, ApSubBitmapSource **output)
{
    if (!read || !seek || !output || stream_index < 0) return AP_HEVC_INVALID;
    *output = NULL;
    ApSubBitmapSource *src = av_mallocz(sizeof(*src));
    if (!src) return AP_HEVC_MEMORY;
    src->stream_index = stream_index;
    src->video_stream = -1;
    src->origin_us = 0;

    char err[192] = { 0 };
    if (!open_custom_avformat(read, seek, opaque, &src->format, &src->io, 1500000, err, sizeof(err))) {
        ap_sub_bitmap_close(src);
        return AP_HEVC_CODEC;
    }
    if ((unsigned)stream_index >= src->format->nb_streams ||
        src->format->streams[stream_index]->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) {
        ap_sub_bitmap_close(src);
        return AP_HEVC_INVALID;
    }

    int fallback_w = 1920, fallback_h = 1080;
    int64_t earliest = AV_NOPTS_VALUE;
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        AVStream *st = src->format->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            if (src->video_stream < 0) src->video_stream = (int)i;
            if (st->codecpar->width > 0 && st->codecpar->height > 0) {
                fallback_w = st->codecpar->width;
                fallback_h = st->codecpar->height;
            }
        }
        if ((st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO || st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) &&
            st->start_time != AV_NOPTS_VALUE) {
            int64_t us = av_rescale_q(st->start_time, st->time_base, AV_TIME_BASE_Q);
            if (earliest == AV_NOPTS_VALUE || us < earliest) earliest = us;
        }
        if ((int32_t)i != stream_index)
            st->discard = AVDISCARD_ALL;
    }
    if (src->format->start_time != AV_NOPTS_VALUE)
        src->origin_us = src->format->start_time;
    else if (earliest != AV_NOPTS_VALUE)
        src->origin_us = earliest;

    AVStream *sub_st = src->format->streams[stream_index];
    src->canvas_width = sub_st->codecpar->width > 0 ? sub_st->codecpar->width : fallback_w;
    src->canvas_height = sub_st->codecpar->height > 0 ? sub_st->codecpar->height : fallback_h;

    const AVCodec *codec = avcodec_find_decoder(sub_st->codecpar->codec_id);
    if (!codec) {
        ap_sub_bitmap_close(src);
        return AP_HEVC_CODEC;
    }
    src->codec = avcodec_alloc_context3(codec);
    src->packet = av_packet_alloc();
    if (!src->codec || !src->packet ||
        avcodec_parameters_to_context(src->codec, sub_st->codecpar) < 0) {
        ap_sub_bitmap_close(src);
        return AP_HEVC_CODEC;
    }
    src->codec->pkt_timebase = sub_st->time_base;
    if (avcodec_open2(src->codec, codec, NULL) < 0) {
        ap_sub_bitmap_close(src);
        return AP_HEVC_CODEC;
    }

    *output = src;
    return AP_HEVC_OK;
}

int32_t ap_sub_bitmap_seek(ApSubBitmapSource *source, int64_t target_us)
{
    if (!source || target_us < 0) return AP_HEVC_INVALID;
    int64_t abs_us = source->origin_us + target_us;
    int res = -1;
    /* MKV Cues 仅索引视频关键帧，优先通过主视频流索引做 O(1) 定位，彻底避免从字节 0 线性扫描全片。 */
    if (source->video_stream >= 0) {
        AVStream *vst = source->format->streams[source->video_stream];
        int64_t vts = av_rescale_q(abs_us, AV_TIME_BASE_Q, vst->time_base);
        res = av_seek_frame(source->format, source->video_stream, vts, AVSEEK_FLAG_BACKWARD);
    }
    if (res < 0) {
        AVStream *st = source->format->streams[source->stream_index];
        int64_t ts = av_rescale_q(abs_us, AV_TIME_BASE_Q, st->time_base);
        res = av_seek_frame(source->format, source->stream_index, ts, AVSEEK_FLAG_BACKWARD);
    }
    if (res < 0)
        res = avformat_seek_file(source->format, -1, INT64_MIN, abs_us, abs_us, 0);
    avcodec_flush_buffers(source->codec);
    av_packet_unref(source->packet);
    return res >= 0 ? AP_HEVC_OK : AP_HEVC_CODEC;
}

int32_t ap_sub_bitmap_read(ApSubBitmapSource *source, ApDvdSubtitleSink sink, void *cb_opaque)
{
    if (!source || !sink) return AP_HEVC_INVALID;
    AVStream *st = source->format->streams[source->stream_index];
    for (int iter = 0; iter < 512; iter++) {
        int r = av_read_frame(source->format, source->packet);
        if (r == AVERROR_EOF) return AP_HEVC_EOS;
        if (r < 0) return AP_HEVC_CODEC;
        if (source->packet->stream_index != source->stream_index) {
            av_packet_unref(source->packet);
            continue;
        }
        AVSubtitle sub;
        memset(&sub, 0, sizeof(sub));
        int got = 0;
        int dec = avcodec_decode_subtitle2(source->codec, &sub, &got, source->packet);
        int64_t pkt_pts = source->packet->pts;
        int64_t pkt_dur = source->packet->duration;
        av_packet_unref(source->packet);
        if (dec < 0 || !got) continue;

        int64_t raw_base_us = (pkt_pts != AV_NOPTS_VALUE)
            ? av_rescale_q(pkt_pts, st->time_base, AV_TIME_BASE_Q)
            : (sub.pts != AV_NOPTS_VALUE ? sub.pts : source->origin_us);
        int64_t base_us = raw_base_us - source->origin_us;
        if (base_us < 0) base_us = 0;
        int64_t start_us = base_us + (int64_t)sub.start_display_time * 1000;
        int64_t end_us = (sub.end_display_time > sub.start_display_time && sub.end_display_time < 600000u)
            ? base_us + (int64_t)sub.end_display_time * 1000
            : (pkt_dur > 0 ? base_us + av_rescale_q(pkt_dur, st->time_base, AV_TIME_BASE_Q) : 0);

        int cw = source->codec->width > 0 ? source->codec->width : source->canvas_width;
        int ch = source->codec->height > 0 ? source->codec->height : source->canvas_height;

        if (sub.num_rects == 0) {
            /* 空字幕帧表示清除当前屏幕上的 PGS/DVB 位图。 */
            ApDvdSubtitle clear_cue = { start_us, start_us, cw, ch, 0, 0, 0, 0 };
            sink(cb_opaque, &clear_cue, NULL);
        } else {
            /* 将同一时间戳的多区域 PGS/DVB/VobSub 位图合成为单张紧凑外接框 BGRA，防止双行/上下分区字幕被后区域覆盖丢弃。 */
            int min_x = 0, min_y = 0, max_x = 0, max_y = 0;
            int valid_count = 0;
            for (unsigned i = 0; i < sub.num_rects; i++) {
                const AVSubtitleRect *rect = sub.rects[i];
                if (!rect || rect->type != SUBTITLE_BITMAP || rect->w <= 0 || rect->h <= 0 ||
                    rect->w > 4096 || rect->h > 4096 || !rect->data[0] || !rect->data[1])
                    continue;
                int rx0 = rect->x < 0 ? 0 : rect->x;
                int ry0 = rect->y < 0 ? 0 : rect->y;
                int rx1 = rect->x + rect->w;
                int ry1 = rect->y + rect->h;
                if (rx1 <= rx0 || ry1 <= ry0) continue;
                if (valid_count == 0) {
                    min_x = rx0; min_y = ry0; max_x = rx1; max_y = ry1;
                } else {
                    if (rx0 < min_x) min_x = rx0;
                    if (ry0 < min_y) min_y = ry0;
                    if (rx1 > max_x) max_x = rx1;
                    if (ry1 > max_y) max_y = ry1;
                }
                valid_count++;
            }
            if (valid_count > 0) {
                int uw = max_x - min_x;
                int uh = max_y - min_y;
                size_t bytes = (size_t)uw * (size_t)uh * 4;
                if (uw > 0 && uh > 0 && uw <= 4096 && uh <= 4096 && bytes <= 16u * 1024u * 1024u) {
                    uint8_t *bgra = av_mallocz(bytes);
                    if (bgra) {
                        for (unsigned i = 0; i < sub.num_rects; i++) {
                            const AVSubtitleRect *rect = sub.rects[i];
                            if (!rect || rect->type != SUBTITLE_BITMAP || rect->w <= 0 || rect->h <= 0 ||
                                rect->w > 4096 || rect->h > 4096 || !rect->data[0] || !rect->data[1])
                                continue;
                            const uint32_t *pal = (const uint32_t *)rect->data[1];
                            for (int y = 0; y < rect->h; y++) {
                                int dy = rect->y + y - min_y;
                                if (dy < 0 || dy >= uh) continue;
                                const uint8_t *src_row = rect->data[0] + (size_t)y * (size_t)rect->linesize[0];
                                uint8_t *dst_row = bgra + (size_t)dy * (size_t)uw * 4;
                                for (int x = 0; x < rect->w; x++) {
                                    int dx = rect->x + x - min_x;
                                    if (dx < 0 || dx >= uw) continue;
                                    uint32_t c = pal[src_row[x]];
                                    uint32_t sa = (c >> 24) & 0xFFu;
                                    if (sa == 0) continue;
                                    uint32_t sr = ((c >> 16) & 0xFFu);
                                    uint32_t sg = ((c >> 8) & 0xFFu);
                                    uint32_t sb = (c & 0xFFu);
                                    uint32_t pb = (sb * sa + 127u) / 255u;
                                    uint32_t pg = (sg * sa + 127u) / 255u;
                                    uint32_t pr = (sr * sa + 127u) / 255u;
                                    uint8_t *px = dst_row + (size_t)dx * 4;
                                    if (sa == 255u || px[3] == 0) {
                                        px[0] = (uint8_t)pb;
                                        px[1] = (uint8_t)pg;
                                        px[2] = (uint8_t)pr;
                                        px[3] = (uint8_t)sa;
                                    } else {
                                        uint32_t inv = 255u - sa;
                                        px[0] = (uint8_t)(pb + (px[0] * inv + 127u) / 255u);
                                        px[1] = (uint8_t)(pg + (px[1] * inv + 127u) / 255u);
                                        px[2] = (uint8_t)(pr + (px[2] * inv + 127u) / 255u);
                                        px[3] = (uint8_t)(sa + (px[3] * inv + 127u) / 255u);
                                    }
                                }
                            }
                        }
                        ApDvdSubtitle cue = { start_us, end_us, cw, ch, min_x, min_y, uw, uh };
                        sink(cb_opaque, &cue, bgra);
                        av_free(bgra);
                    }
                }
            }
        }
        avsubtitle_free(&sub);
        return AP_HEVC_OK;
    }
    return AP_HEVC_AGAIN;
}

int32_t ap_sub_text_read(ApSubBitmapSource *source, ApSubTextCallback on_event, void *cb_opaque)
{
    if (!source || !on_event) return AP_HEVC_INVALID;
    AVStream *st = source->format->streams[source->stream_index];
    for (int iter = 0; iter < 512; iter++) {
        int r = av_read_frame(source->format, source->packet);
        if (r == AVERROR_EOF) return AP_HEVC_EOS;
        if (r < 0) return AP_HEVC_CODEC;
        if (source->packet->stream_index != source->stream_index) {
            av_packet_unref(source->packet);
            continue;
        }
        AVSubtitle sub;
        memset(&sub, 0, sizeof(sub));
        int got = 0;
        int dec = avcodec_decode_subtitle2(source->codec, &sub, &got, source->packet);
        int64_t pkt_pts = source->packet->pts;
        int64_t pkt_dur = source->packet->duration;
        av_packet_unref(source->packet);
        if (dec < 0 || !got) continue;

        int64_t raw_base_us = (pkt_pts != AV_NOPTS_VALUE)
            ? av_rescale_q(pkt_pts, st->time_base, AV_TIME_BASE_Q)
            : (sub.pts != AV_NOPTS_VALUE ? sub.pts : source->origin_us);
        int64_t base_us = raw_base_us - source->origin_us;
        if (base_us < 0) base_us = 0;
        int64_t start_us = base_us + (int64_t)sub.start_display_time * 1000;
        int64_t end_us;
        if (sub.end_display_time > sub.start_display_time && sub.end_display_time < 600000u)
            end_us = base_us + (int64_t)sub.end_display_time * 1000;
        else if (pkt_dur > 0)
            end_us = base_us + av_rescale_q(pkt_dur, st->time_base, AV_TIME_BASE_Q);
        else
            end_us = start_us + 4000000;

        for (unsigned i = 0; i < sub.num_rects; i++) {
            const AVSubtitleRect *rect = sub.rects[i];
            if (!rect) continue;
            const char *line = (rect->type == SUBTITLE_ASS && rect->ass) ? rect->ass : rect->text;
            if (line && line[0])
                on_event(cb_opaque, start_us, end_us, (const uint8_t *)line, (int32_t)strlen(line));
        }
        avsubtitle_free(&sub);
        return AP_HEVC_OK;
    }
    return AP_HEVC_AGAIN;
}

void ap_sub_bitmap_close(ApSubBitmapSource *source)
{
    if (!source) return;
    av_packet_free(&source->packet);
    avcodec_free_context(&source->codec);
    avformat_close_input(&source->format);
    if (source->io) {
        av_freep(&source->io->buffer);
        avio_context_free(&source->io);
    }
    av_free(source);
}

/* =========================================================================
 * 仅音频伴随解码器（ApAudioSource）：硬解视频 + FFmpeg 软解蓝光/MKV 音轨
 * 支持 TrueHD/MLP、DTS/DTS-HD、AC-3/E-AC-3、多声道/96kHz Blu-ray LPCM、FLAC 等，
 * 通过 libswresample 混音至立体声 S16LE（≤48kHz）并附带对齐视频原点的 PTS。
 * ========================================================================= */
struct ApAudioSource {
    AVFormatContext *format;
    AVIOContext *io;
    AVCodecContext *codec;
    AVPacket *packet;
    AVFrame *frame;
    struct SwrContext *swr;
    int swr_in_rate;
    enum AVSampleFormat swr_in_fmt;
    AVChannelLayout swr_in_layout;
    int audio_stream;
    int video_stream;
    int32_t out_rate;
    int32_t out_channels;
    int32_t out_fmt;
    int32_t req_rate;
    int32_t req_channels;
    int32_t req_fmt;
    bool fmt_configured;
    int64_t origin_us;
    int64_t last_pts_us;
    bool drained;
    char error[192];
    uint8_t *ex_buf;
    size_t ex_cap;
    uint8_t *pack_buf;
    size_t pack_cap;
    int16_t scratch[AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES * 2];
};

static bool audio_ensure_swr(ApAudioSource *src, const AVFrame *frame, bool use_ex)
{
    AVChannelLayout in_layout = { 0 };
    if (frame->ch_layout.nb_channels <= 0) return false;
    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        av_channel_layout_default(&in_layout, frame->ch_layout.nb_channels);
    } else if (av_channel_layout_copy(&in_layout, &frame->ch_layout) < 0) {
        return false;
    }

    int32_t target_rate = normalize_output_rate(src->req_rate, frame->sample_rate, src->fmt_configured || use_ex);
    int32_t target_ch = use_ex ? normalize_output_channels(src->req_channels, in_layout.nb_channels, src->fmt_configured || use_ex) : 2;
    int32_t target_fmt = use_ex ? src->req_fmt : AP_PCM_S16;
    if (src->swr &&
        src->swr_in_rate == frame->sample_rate &&
        src->out_rate == target_rate &&
        src->out_channels == target_ch &&
        src->out_fmt == target_fmt &&
        src->swr_in_fmt == (enum AVSampleFormat)frame->format &&
        av_channel_layout_compare(&src->swr_in_layout, &in_layout) == 0) {
        av_channel_layout_uninit(&in_layout);
        return true;
    }

    swr_free(&src->swr);
    av_channel_layout_uninit(&src->swr_in_layout);

    if (!init_normalized_swr(&src->swr, &in_layout, (enum AVSampleFormat)frame->format, frame->sample_rate,
                             target_ch, target_fmt, target_rate)) {
        av_channel_layout_uninit(&in_layout);
        return false;
    }
    src->swr_in_rate = frame->sample_rate;
    src->out_rate = target_rate;
    src->out_channels = target_ch;
    src->out_fmt = target_fmt;
    src->swr_in_fmt = (enum AVSampleFormat)frame->format;
    src->swr_in_layout = in_layout;
    return true;
}

static bool audio_open_stream(ApAudioSource *src, int stream_index)
{
    if (!src || !src->format || stream_index < 0 || (unsigned)stream_index >= src->format->nb_streams)
        return false;
    AVStream *st = src->format->streams[stream_index];
    if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) return false;
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) {
        snprintf(src->error, sizeof(src->error), "No FFmpeg audio decoder for codec id %d", (int)st->codecpar->codec_id);
        return false;
    }
    AVCodecContext *ctx = avcodec_alloc_context3(dec);
    if (!ctx) return false;
    if (avcodec_parameters_to_context(ctx, st->codecpar) < 0 || avcodec_open2(ctx, dec, NULL) < 0) {
        avcodec_free_context(&ctx);
        snprintf(src->error, sizeof(src->error), "Failed to open FFmpeg audio decoder %s", dec->name);
        return false;
    }
    avcodec_free_context(&src->codec);
    swr_free(&src->swr);
    av_channel_layout_uninit(&src->swr_in_layout);
    src->codec = ctx;
    src->audio_stream = stream_index;
    src->out_rate = (ctx->sample_rate >= 8000 && ctx->sample_rate <= 48000) ? ctx->sample_rate : 48000;
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        src->format->streams[i]->discard = ((int)i == stream_index) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
    return true;
}

int32_t ap_audio_open(ApDvdRead read, ApDvdSeek seek, void *opaque, int32_t preferred_ordinal, ApAudioSource **output)
{
    if (!read || !seek || !output) return AP_HEVC_INVALID;
    *output = NULL;
    ApAudioSource *src = av_mallocz(sizeof(ApAudioSource));
    if (!src) return AP_HEVC_MEMORY;
    src->audio_stream = -1;
    src->video_stream = -1;
    src->origin_us = AV_NOPTS_VALUE;
    src->last_pts_us = 0;
    src->out_rate = 48000;

    /* 探测阶段仅丢弃空 PGS/附件流，保留音视频流与 3s/8MiB 窗口以确保 4K UHD M2TS 私有音轨与 MKV Cues 完整就绪。 */
    if (!open_custom_avformat_filtered(read, seek, opaque, &src->format, &src->io,
                                       3000000, 8 * 1024 * 1024, AVMEDIA_TYPE_AUDIO,
                                       src->error, sizeof(src->error))) {
        av_free(src);
        return AP_HEVC_FORMAT;
    }

    int target_stream = -1;
    int seen = 0;
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        AVStream *st = src->format->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
            src->video_stream < 0) {
            src->video_stream = (int)i;
        }
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (preferred_ordinal >= 0 && seen == preferred_ordinal) {
                target_stream = (int)i;
            }
            seen++;
        }
    }
    if (target_stream < 0) {
        target_stream = av_find_best_stream(src->format, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    }
    if (target_stream < 0) {
        ap_audio_close(src);
        return AP_HEVC_FORMAT;
    }

    /* 以容器起点或最早视频/音频流起点作为 0 基准，确保音轨 PTS 与系统 MediaPlayer 视频时钟一致。 */
    if (src->format->start_time != AV_NOPTS_VALUE) {
        src->origin_us = src->format->start_time;
    } else {
        int64_t earliest = AV_NOPTS_VALUE;
        for (unsigned i = 0; i < src->format->nb_streams; i++) {
            AVStream *st = src->format->streams[i];
            if ((st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO || st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) &&
                st->start_time != AV_NOPTS_VALUE) {
                int64_t us = av_rescale_q(st->start_time, st->time_base, AV_TIME_BASE_Q);
                if (earliest == AV_NOPTS_VALUE || us < earliest) earliest = us;
            }
        }
        src->origin_us = earliest;
    }

    src->packet = av_packet_alloc();
    src->frame = av_frame_alloc();
    if (!src->packet || !src->frame || !audio_open_stream(src, target_stream)) {
        ap_audio_close(src);
        return AP_HEVC_CODEC;
    }

    *output = src;
    return AP_HEVC_OK;
}

int32_t ap_audio_track_count(const ApAudioSource *source)
{
    if (!source || !source->format) return 0;
    int32_t count = 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        if (source->format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) count++;
    }
    return count;
}

int32_t ap_audio_get_track(const ApAudioSource *source, int32_t ordinal, ApMediaAudioTrack *track)
{
    if (!source || !source->format || !track || ordinal < 0) return 0;
    memset(track, 0, sizeof(*track));
    int32_t seen = 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        const AVStream *st = source->format->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        if (seen++ != ordinal) continue;
        track->stream_index = (int32_t)i;
        track->sample_rate = st->codecpar->sample_rate;
        track->channels = st->codecpar->ch_layout.nb_channels;
        track->is_default = (st->disposition & AV_DISPOSITION_DEFAULT) ? 1 : 0;
        const AVCodecDescriptor *desc = avcodec_descriptor_get(st->codecpar->codec_id);
        if (desc && desc->name) snprintf(track->codec_name, sizeof(track->codec_name), "%s", desc->name);
        const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
        if (lang && lang->value) snprintf(track->language, sizeof(track->language), "%s", lang->value);
        const AVDictionaryEntry *title = av_dict_get(st->metadata, "title", NULL, 0);
        if (title && title->value) snprintf(track->title, sizeof(track->title), "%s", title->value);
        return 1;
    }
    return 0;
}

int32_t ap_audio_selected_stream(const ApAudioSource *source)
{
    return source ? source->audio_stream : -1;
}

int32_t ap_audio_select(ApAudioSource *source, int32_t stream_index)
{
    if (!source || !source->format) return AP_HEVC_INVALID;
    if (stream_index == source->audio_stream) return AP_HEVC_OK;
    return audio_open_stream(source, stream_index) ? AP_HEVC_OK : AP_HEVC_CODEC;
}

int32_t ap_audio_seek(ApAudioSource *source, int64_t target_us)
{
    if (!source || !source->format || target_us < 0) return AP_HEVC_INVALID;
    int64_t abs_us = (source->origin_us == AV_NOPTS_VALUE ? 0 : source->origin_us) + target_us;
    int res = -1;
    /* MKV Cues 几乎只索引视频轨，直接按主视频流索引执行 O(1) 定位，彻底根治跳转后从 00:00 线性扫流导致的音频断流。 */
    if (source->video_stream >= 0) {
        AVStream *vst = source->format->streams[source->video_stream];
        int64_t vts = av_rescale_q(abs_us, AV_TIME_BASE_Q, vst->time_base);
        res = av_seek_frame(source->format, source->video_stream, vts, AVSEEK_FLAG_BACKWARD);
    }
    if (res < 0)
        res = avformat_seek_file(source->format, -1, INT64_MIN, abs_us, abs_us, 0);
    if (res < 0 && source->audio_stream >= 0) {
        AVStream *st = source->format->streams[source->audio_stream];
        int64_t ts = av_rescale_q(abs_us, AV_TIME_BASE_Q, st->time_base);
        res = av_seek_frame(source->format, source->audio_stream, ts, AVSEEK_FLAG_BACKWARD);
    }
    if (source->codec) avcodec_flush_buffers(source->codec);
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    source->drained = false;
    source->last_pts_us = target_us;
    return res < 0 ? AP_HEVC_CODEC : AP_HEVC_OK;
}

int32_t ap_audio_set_output_format(ApAudioSource *source, int32_t target_rate, int32_t target_channels, int32_t sample_fmt)
{
    if (!source) return AP_HEVC_INVALID;
    source->req_rate = target_rate > 0 ? target_rate : 0;
    source->req_channels = target_channels > 0 ? target_channels : 0;
    source->req_fmt = (sample_fmt >= AP_PCM_S16 && sample_fmt <= AP_PCM_F32) ? sample_fmt : AP_PCM_S16;
    source->fmt_configured = true;
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    return AP_HEVC_OK;
}

int32_t ap_audio_get_source_format(const ApAudioSource *source, int32_t *out_rate,
                                   int32_t *out_channels, int32_t *out_bits, int64_t *out_duration_us)
{
    if (!source || !source->format || source->audio_stream < 0) return AP_HEVC_INVALID;
    const AVStream *st = source->format->streams[source->audio_stream];
    const AVCodecParameters *par = st->codecpar;
    if (out_rate) *out_rate = par->sample_rate;
    if (out_channels) *out_channels = par->ch_layout.nb_channels;
    if (out_bits) {
        int bits = par->bits_per_raw_sample;
        if (bits <= 0) bits = par->bits_per_coded_sample;
        if (bits <= 0 && source->codec) bits = source->codec->bits_per_raw_sample;
        if (bits <= 0 && source->codec) {
            int bps = av_get_bytes_per_sample(source->codec->sample_fmt);
            if (bps > 0) bits = bps * 8;
        }
        *out_bits = bits > 0 ? bits : 16;
    }
    if (out_duration_us) {
        int64_t dur = 0;
        if (source->format->duration != AV_NOPTS_VALUE && source->format->duration > 0)
            dur = source->format->duration;
        else if (st->duration != AV_NOPTS_VALUE && st->duration > 0)
            dur = av_rescale_q(st->duration, st->time_base, AV_TIME_BASE_Q);
        *out_duration_us = dur;
    }
    return AP_HEVC_OK;
}

static int32_t audio_drain_frames(ApAudioSource *src, ApDvdAudio sink, ApPcmAudio sink_ex, void *cb_opaque, bool *emitted)
{
    AVStream *st = src->format->streams[src->audio_stream];
    bool use_ex = sink_ex != NULL;
    while (true) {
        int r = avcodec_receive_frame(src->codec, src->frame);
        if (r == AVERROR(EAGAIN)) return AP_HEVC_AGAIN;
        if (r == AVERROR_EOF) return AP_HEVC_EOS;
        if (r < 0) return AP_HEVC_CODEC;

        if (src->frame->nb_samples > 0 && audio_ensure_swr(src, src->frame, use_ex)) {
            int64_t pts_us;
            int64_t raw_pts = src->frame->best_effort_timestamp;
            if (raw_pts != AV_NOPTS_VALUE) {
                int64_t abs_us = av_rescale_q(raw_pts, st->time_base, AV_TIME_BASE_Q);
                if (src->origin_us == AV_NOPTS_VALUE) src->origin_us = abs_us;
                pts_us = abs_us - src->origin_us;
                if (pts_us < 0) pts_us = 0;
            } else {
                pts_us = src->last_pts_us;
            }

            int max_out = AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES;
            int out_rate = src->out_rate > 0 ? src->out_rate : 48000;
            int out_ch = src->out_channels > 0 ? src->out_channels : 2;
            int out_fmt = src->out_fmt;
            uint8_t *out_buf = NULL;
            if (use_ex) {
                size_t need = (size_t)max_out * (size_t)out_ch * (size_t)swr_fmt_bytes(pcm_fmt_to_swr_fmt(out_fmt));
                if (!ensure_dyn_buf(&src->ex_buf, &src->ex_cap, need)) {
                    av_frame_unref(src->frame);
                    return AP_HEVC_MEMORY;
                }
                out_buf = src->ex_buf;
                if (out_fmt == AP_PCM_S24_3LE &&
                    !ensure_dyn_buf(&src->pack_buf, &src->pack_cap, (size_t)max_out * (size_t)out_ch * 3u)) {
                    av_frame_unref(src->frame);
                    return AP_HEVC_MEMORY;
                }
            } else {
                out_buf = (uint8_t *)src->scratch;
            }
            uint8_t *out_planes[1] = { out_buf };
            int64_t cur_pts = pts_us;
            int out_frames = swr_convert(src->swr, out_planes, max_out,
                                         (const uint8_t *const *)src->frame->extended_data,
                                         src->frame->nb_samples);
            if (out_frames > 0) {
                if (use_ex) {
                    if (out_fmt == AP_PCM_S24_3LE) {
                        pack_s32_to_s24_3le((const int32_t *)out_buf, src->pack_buf, out_frames * out_ch);
                        sink_ex(cb_opaque, src->pack_buf, out_frames, out_rate, out_ch, out_fmt, cur_pts);
                    } else {
                        sink_ex(cb_opaque, out_buf, out_frames, out_rate, out_ch, out_fmt, cur_pts);
                    }
                } else {
                    sink(cb_opaque, (const int16_t *)out_buf, out_frames, out_rate, 2, cur_pts);
                }
                cur_pts += ((int64_t)out_frames * 1000000LL) / out_rate;
                src->last_pts_us = cur_pts;
                *emitted = true;
                while (swr_get_out_samples(src->swr, 0) > 0) {
                    int extra = swr_convert(src->swr, out_planes, max_out, NULL, 0);
                    if (extra <= 0) break;
                    if (use_ex) {
                        if (out_fmt == AP_PCM_S24_3LE) {
                            pack_s32_to_s24_3le((const int32_t *)out_buf, src->pack_buf, extra * out_ch);
                            sink_ex(cb_opaque, src->pack_buf, extra, out_rate, out_ch, out_fmt, cur_pts);
                        } else {
                            sink_ex(cb_opaque, out_buf, extra, out_rate, out_ch, out_fmt, cur_pts);
                        }
                    } else {
                        sink(cb_opaque, (const int16_t *)out_buf, extra, out_rate, 2, cur_pts);
                    }
                    cur_pts += ((int64_t)extra * 1000000LL) / out_rate;
                    src->last_pts_us = cur_pts;
                }
            }
        }
        av_frame_unref(src->frame);
    }
}

static int32_t ap_audio_read_pcm_impl(ApAudioSource *source, ApDvdAudio sink, ApPcmAudio sink_ex, void *cb_opaque)
{
    if (!source || !source->codec || (!sink && !sink_ex)) return AP_HEVC_INVALID;
    bool emitted = false;
    int32_t st = audio_drain_frames(source, sink, sink_ex, cb_opaque, &emitted);
    if (emitted) return AP_HEVC_OK;
    if (st == AP_HEVC_EOS) return AP_HEVC_EOS;
    if (source->drained) return AP_HEVC_EOS;

    for (int iter = 0; iter < 512; iter++) {
        int r = av_read_frame(source->format, source->packet);
        if (r == AVERROR_EOF) {
            source->drained = true;
            avcodec_send_packet(source->codec, NULL);
            st = audio_drain_frames(source, sink, sink_ex, cb_opaque, &emitted);
            return emitted ? AP_HEVC_OK : AP_HEVC_EOS;
        }
        if (r < 0) return AP_HEVC_CODEC;
        if (source->packet->stream_index != source->audio_stream) {
            av_packet_unref(source->packet);
            continue;
        }
        int send = avcodec_send_packet(source->codec, source->packet);
        av_packet_unref(source->packet);
        if (send < 0 && send != AVERROR(EAGAIN)) continue;
        st = audio_drain_frames(source, sink, sink_ex, cb_opaque, &emitted);
        if (emitted) return AP_HEVC_OK;
        if (st == AP_HEVC_EOS) return AP_HEVC_EOS;
    }
    return AP_HEVC_AGAIN;
}

int32_t ap_audio_read_pcm(ApAudioSource *source, ApDvdAudio sink, void *cb_opaque)
{
    return ap_audio_read_pcm_impl(source, sink, NULL, cb_opaque);
}

int32_t ap_audio_read_pcm_ex(ApAudioSource *source, ApPcmAudio sink, void *cb_opaque)
{
    return ap_audio_read_pcm_impl(source, NULL, sink, cb_opaque);
}

const char *ap_audio_last_error(const ApAudioSource *source)
{
    return (source && source->error[0]) ? source->error : "Audio decode failed";
}

void ap_audio_close(ApAudioSource *source)
{
    if (!source) return;
    av_packet_free(&source->packet);
    av_frame_free(&source->frame);
    avcodec_free_context(&source->codec);
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    av_freep(&source->ex_buf);
    av_freep(&source->pack_buf);
    avformat_close_input(&source->format);
    if (source->io) {
        av_freep(&source->io->buffer);
        avio_context_free(&source->io);
    }
    av_free(source);
}

int32_t ap_probe_video_hdr(ApDvdRead read, ApDvdSeek seek, void *opaque, ApVideoHdrProbe *out_probe)
{
    if (!read || !seek || !out_probe) return AP_HEVC_INVALID;
    memset(out_probe, 0, sizeof(*out_probe));

    AVFormatContext *fmt = NULL;
    AVIOContext *io = NULL;
    char err[128] = { 0 };
    if (!open_custom_avformat_filtered(read, seek, opaque, &fmt, &io,
                                       800000, 1024 * 1024, AVMEDIA_TYPE_VIDEO,
                                       err, sizeof(err))) {
        return AP_HEVC_FORMAT;
    }

    int primary_video = -1;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        const AVStream *st = fmt->streams[i];
        const AVCodecParameters *par = st->codecpar;
        if (par->codec_type != AVMEDIA_TYPE_VIDEO || (st->disposition & AV_DISPOSITION_ATTACHED_PIC))
            continue;
        if (par->codec_id == AV_CODEC_ID_MJPEG || par->codec_id == AV_CODEC_ID_PNG)
            continue;
        if (primary_video < 0) primary_video = (int)i;

        /* 优先从编码器侧数据读取标准 DOVI_CONF 与 HDR10+ 声明（覆盖 MKV/MP4/MOV/M2TS 双层）。 */
        const AVPacketSideData *dovi_sd = av_packet_side_data_get(
            par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
        if (dovi_sd && dovi_sd->data && dovi_sd->size >= sizeof(AVDOVIDecoderConfigurationRecord)) {
            const AVDOVIDecoderConfigurationRecord *cfg = (const AVDOVIDecoderConfigurationRecord *)dovi_sd->data;
            out_probe->has_dovi = 1;
            out_probe->dovi_profile = (int32_t)cfg->dv_profile;
            out_probe->dovi_level = (int32_t)cfg->dv_level;
            out_probe->dovi_bl_present = (int32_t)cfg->bl_present_flag;
            out_probe->dovi_compat_id = (int32_t)cfg->dv_bl_signal_compatibility_id;
        }
        const AVPacketSideData *hdr10p_sd = av_packet_side_data_get(
            par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DYNAMIC_HDR10_PLUS);
        if (hdr10p_sd && hdr10p_sd->data && hdr10p_sd->size > 0) {
            out_probe->has_hdr10_plus = 1;
        }
        if (par->color_space == AVCOL_SPC_IPT_C2 || par->color_space == AVCOL_SPC_ICTCP) {
            out_probe->has_dovi = 1;
            if (out_probe->dovi_profile == 0) out_probe->dovi_profile = 5;
        }
    }

    if (primary_video >= 0) {
        const AVStream *vst = fmt->streams[primary_video];
        const AVCodecParameters *par = vst->codecpar;
        out_probe->has_video = 1;
        out_probe->width = par->width;
        out_probe->height = par->height;
        out_probe->color_primaries = (int32_t)par->color_primaries;
        out_probe->color_trc = (int32_t)par->color_trc;
        out_probe->color_space = (int32_t)par->color_space;
        out_probe->color_range = (int32_t)par->color_range;
        extract_stream_fps(fmt, vst, &out_probe->fps_num, &out_probe->fps_den, &out_probe->is_vfr);
        extract_pix_fmt_traits(par, &out_probe->bit_depth, &out_probe->chroma_subsampling);
        const AVCodecDescriptor *desc = avcodec_descriptor_get(par->codec_id);
        if (desc && desc->name)
            snprintf(out_probe->codec_name, sizeof(out_probe->codec_name), "%s", desc->name);
        else if (par->codec_tag == MKTAG('d', 'a', 'v', '1') || par->codec_tag == MKTAG('a', 'v', '0', '1'))
            snprintf(out_probe->codec_name, sizeof(out_probe->codec_name), "av1");
    }

    avformat_close_input(&fmt);
    if (io) {
        av_freep(&io->buffer);
        avio_context_free(&io);
    }
    return out_probe->has_video ? AP_HEVC_OK : AP_HEVC_FORMAT;
}

/* =========================================================================
 * 硬解容器解复用源（ApDemuxSource）：单流同时输出 Annex-B 视频包（供 Android
 * 硬件 MediaCodec + 原生 HDR SurfaceView）与 FFmpeg 软解 PCM 音频（TrueHD/DTS-HD/
 * AC-3/E-AC-3/FLAC/多声道 LPCM），零重复网络连接、零 CPU 视频解码与色调映射。
 * ========================================================================= */
struct ApDemuxSource {
    AVFormatContext *format;
    AVIOContext *io;
    AVPacket *packet;
    int video_stream;
    int audio_stream;
    int audio_stream_pair; /* 多单声道相机容器（如 Sony FX6 MXF 4×1ch PCM）第二声道配对 */
    int nal_length_size; /* 0 = 原始透传 / Annex-B；1..4 = AVCC/HVCC 长度前缀需转 Annex-B */
    uint8_t *csd;
    int32_t csd_size;
    uint8_t *annexb_buf;
    size_t annexb_cap;

    AVCodecContext *audio_codec;
    AVCodecContext *audio_codec_pair;
    AVFrame *audio_frame;
    AVFrame *audio_frame_pair;
    struct SwrContext *swr;
    int swr_in_rate;
    int32_t audio_out_rate;
    int32_t audio_req_rate;
    int32_t audio_req_channels;
    int32_t audio_req_fmt;
    int32_t audio_out_channels;
    int32_t audio_out_fmt;
    bool audio_fmt_configured;
    enum AVSampleFormat swr_in_fmt;
    AVChannelLayout swr_in_layout;
    ApDvdAudio audio_sink;
    void *audio_opaque;
    ApPcmAudio audio_sink_ex;
    void *audio_opaque_ex;
    uint8_t *audio_ex_buf;
    size_t audio_ex_cap;
    uint8_t *audio_pack_buf;
    size_t audio_pack_cap;
    int16_t audio_scratch[AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES * 2];
    /* 蓝光 TrueHD（40 帧/包，1200 次/秒）与 PCM_BLURAY（240 帧/包，200 次/秒）在原生层聚合至 ~20ms（960 帧）再回调，
     * 将跨 JNI 回调与 AudioTrack.Write 频次降低 4~24 倍，根治高码率蓝光音轨队列拥堵与时钟跳变。 */
    int16_t audio_coal[4096 * 2];
    int audio_coal_frames;
    int audio_coal_rate;
    int64_t audio_coal_pts;
    int16_t mono_left[AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES];
    int mono_left_frames;
    int64_t mono_left_pts;
    int16_t mono_right[AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES];
    int mono_right_frames;

    int64_t origin_us;
    int64_t last_video_pts_us;
    int64_t last_audio_pts_us;
    int64_t video_pts_dts_offset_us;
    int has_video_pts_dts_offset;
    int64_t duration_us;
    int32_t rotation_degrees;
    int32_t has_dovi;
    int32_t dovi_profile;
    int32_t dovi_level;
    int32_t dovi_compat_id;
    int32_t has_hdr_static_info;
    uint8_t hdr_static_info[25];
    bool prepend_csd_next;
    char error[192];
};

static bool demux_ensure_buf(uint8_t **buf, size_t *cap, size_t need)
{
    if (*cap >= need) return true;
    size_t next = (*cap == 0) ? 65536 : *cap;
    while (next < need) {
        if (next > (size_t)64 * 1024 * 1024) return false;
        next *= 2;
    }
    uint8_t *mem = av_realloc(*buf, next);
    if (!mem) return false;
    *buf = mem;
    *cap = next;
    return true;
}

static bool demux_append_nal(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *nal, size_t nal_len)
{
    if (nal_len == 0) return true;
    if (!demux_ensure_buf(buf, cap, *len + 4 + nal_len)) return false;
    uint8_t *p = *buf + *len;
    p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 1;
    memcpy(p + 4, nal, nal_len);
    *len += 4 + nal_len;
    return true;
}

static void demux_build_csd(ApDemuxSource *src, const AVCodecParameters *par)
{
    const uint8_t *ex = par->extradata;
    const int ex_size = par->extradata_size;
    if (!ex || ex_size <= 0) return;

    /* 若已是 Annex-B 起始码（00 00 01 或 00 00 00 01），直接复制。 */
    if ((ex_size >= 4 && ex[0] == 0 && ex[1] == 0 && ex[2] == 0 && ex[3] == 1) ||
        (ex_size >= 3 && ex[0] == 0 && ex[1] == 0 && ex[2] == 1)) {
        src->csd = av_malloc((size_t)ex_size);
        if (src->csd) {
            memcpy(src->csd, ex, (size_t)ex_size);
            src->csd_size = ex_size;
        }
        src->nal_length_size = 0;
        return;
    }

    if (par->codec_id == AV_CODEC_ID_H264 && ex_size >= 7 && ex[0] == 1) {
        src->nal_length_size = (ex[4] & 0x03) + 1;
        uint8_t *out = NULL;
        size_t len = 0, cap = 0;
        int pos = 5;
        int num_sps = ex[pos++] & 0x1F;
        for (int i = 0; i < num_sps && pos + 2 <= ex_size; i++) {
            int nlen = (ex[pos] << 8) | ex[pos + 1];
            pos += 2;
            if (pos + nlen > ex_size) break;
            if (!demux_append_nal(&out, &len, &cap, ex + pos, (size_t)nlen)) break;
            pos += nlen;
        }
        if (pos < ex_size) {
            int num_pps = ex[pos++];
            for (int i = 0; i < num_pps && pos + 2 <= ex_size; i++) {
                int nlen = (ex[pos] << 8) | ex[pos + 1];
                pos += 2;
                if (pos + nlen > ex_size) break;
                if (!demux_append_nal(&out, &len, &cap, ex + pos, (size_t)nlen)) break;
                pos += nlen;
            }
        }
        src->csd = out;
        src->csd_size = (int32_t)len;
        return;
    }

    if (par->codec_id == AV_CODEC_ID_HEVC && ex_size >= 23 && ex[0] == 1) {
        src->nal_length_size = (ex[21] & 0x03) + 1;
        int num_arrays = ex[22];
        int pos = 23;
        uint8_t *out = NULL;
        size_t len = 0, cap = 0;
        for (int a = 0; a < num_arrays && pos + 3 <= ex_size; a++) {
            pos++; /* array_completeness + nal_unit_type */
            int num_nals = (ex[pos] << 8) | ex[pos + 1];
            pos += 2;
            for (int n = 0; n < num_nals && pos + 2 <= ex_size; n++) {
                int nlen = (ex[pos] << 8) | ex[pos + 1];
                pos += 2;
                if (pos + nlen > ex_size) break;
                if (!demux_append_nal(&out, &len, &cap, ex + pos, (size_t)nlen)) break;
                pos += nlen;
            }
        }
        src->csd = out;
        src->csd_size = (int32_t)len;
        return;
    }

    /* VP9/AV1 等直接透传原始 extradata。 */
    src->csd = av_malloc((size_t)ex_size);
    if (src->csd) {
        memcpy(src->csd, ex, (size_t)ex_size);
        src->csd_size = ex_size;
    }
    src->nal_length_size = 0;
}

static uint16_t clamp_u16_round(double v)
{
    if (isnan(v) || v <= 0.0) return 0;
    if (v >= 65535.0) return 65535;
    return (uint16_t)llround(v);
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void demux_extract_hdr_static_info(ApDemuxSource *src, const AVCodecParameters *par)
{
    const AVPacketSideData *md_sd = av_packet_side_data_get(
        par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
    const AVPacketSideData *cll_sd = av_packet_side_data_get(
        par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
    if (!md_sd && !cll_sd) return;

    uint8_t *b = src->hdr_static_info;
    memset(b, 0, 25);
    b[0] = 0; /* Static Metadata Type 1 */
    bool any = false;
    if (md_sd && md_sd->size >= sizeof(AVMasteringDisplayMetadata)) {
        const AVMasteringDisplayMetadata *md = (const AVMasteringDisplayMetadata *)md_sd->data;
        if (md->has_primaries) {
            /* CTA-861.3 顺序：display_primaries_x/y[0]=R, [1]=G, [2]=B（单位 0.00002）。 */
            write_le16(b + 1,  clamp_u16_round(av_q2d(md->display_primaries[0][0]) * 50000.0));
            write_le16(b + 3,  clamp_u16_round(av_q2d(md->display_primaries[0][1]) * 50000.0));
            write_le16(b + 5,  clamp_u16_round(av_q2d(md->display_primaries[1][0]) * 50000.0));
            write_le16(b + 7,  clamp_u16_round(av_q2d(md->display_primaries[1][1]) * 50000.0));
            write_le16(b + 9,  clamp_u16_round(av_q2d(md->display_primaries[2][0]) * 50000.0));
            write_le16(b + 11, clamp_u16_round(av_q2d(md->display_primaries[2][1]) * 50000.0));
            write_le16(b + 13, clamp_u16_round(av_q2d(md->white_point[0]) * 50000.0));
            write_le16(b + 15, clamp_u16_round(av_q2d(md->white_point[1]) * 50000.0));
            any = true;
        }
        if (md->has_luminance) {
            write_le16(b + 17, clamp_u16_round(av_q2d(md->max_luminance)));
            write_le16(b + 19, clamp_u16_round(av_q2d(md->min_luminance) * 10000.0));
            any = true;
        }
    }
    if (cll_sd && cll_sd->size >= sizeof(AVContentLightMetadata)) {
        const AVContentLightMetadata *cll = (const AVContentLightMetadata *)cll_sd->data;
        write_le16(b + 21, (uint16_t)(cll->MaxCLL > 65535u ? 65535u : cll->MaxCLL));
        write_le16(b + 23, (uint16_t)(cll->MaxFALL > 65535u ? 65535u : cll->MaxFALL));
        any = true;
    }
    if (any) src->has_hdr_static_info = 1;
}

static bool demux_ensure_swr(ApDemuxSource *src, const AVFrame *frame)
{
    AVChannelLayout in_layout = { 0 };
    if (frame->ch_layout.nb_channels <= 0) return false;
    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
        av_channel_layout_default(&in_layout, frame->ch_layout.nb_channels);
    else if (av_channel_layout_copy(&in_layout, &frame->ch_layout) < 0)
        return false;

    bool use_ex = src->audio_sink_ex != NULL;
    int32_t target_rate = normalize_output_rate(src->audio_req_rate, frame->sample_rate, src->audio_fmt_configured || use_ex);
    int32_t target_ch = use_ex ? normalize_output_channels(src->audio_req_channels, in_layout.nb_channels, src->audio_fmt_configured || use_ex) : 2;
    int32_t target_fmt = use_ex ? src->audio_req_fmt : AP_PCM_S16;
    if (src->swr &&
        src->swr_in_rate == frame->sample_rate &&
        src->audio_out_rate == target_rate &&
        src->audio_out_channels == target_ch &&
        src->audio_out_fmt == target_fmt &&
        src->swr_in_fmt == (enum AVSampleFormat)frame->format &&
        av_channel_layout_compare(&src->swr_in_layout, &in_layout) == 0) {
        av_channel_layout_uninit(&in_layout);
        return true;
    }

    swr_free(&src->swr);
    av_channel_layout_uninit(&src->swr_in_layout);
    if (!init_normalized_swr(&src->swr, &in_layout, (enum AVSampleFormat)frame->format, frame->sample_rate,
                             target_ch, target_fmt, target_rate)) {
        av_channel_layout_uninit(&in_layout);
        return false;
    }
    src->swr_in_rate = frame->sample_rate;
    src->audio_out_rate = target_rate;
    src->audio_out_channels = target_ch;
    src->audio_out_fmt = target_fmt;
    src->swr_in_fmt = (enum AVSampleFormat)frame->format;
    src->swr_in_layout = in_layout;
    return true;
}

static bool demux_open_audio_stream(ApDemuxSource *src, int stream_index)
{
    avcodec_free_context(&src->audio_codec);
    avcodec_free_context(&src->audio_codec_pair);
    av_frame_free(&src->audio_frame_pair);
    swr_free(&src->swr);
    av_channel_layout_uninit(&src->swr_in_layout);
    src->audio_stream = -1;
    src->audio_stream_pair = -1;
    src->mono_left_frames = 0;
    src->mono_right_frames = 0;
    src->audio_coal_frames = 0;
    src->audio_coal_rate = 0;
    src->audio_coal_pts = 0;
    if (stream_index < 0 || (unsigned)stream_index >= src->format->nb_streams) return false;
    AVStream *st = src->format->streams[stream_index];
    if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) return false;
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) return false;
    AVCodecContext *ctx = avcodec_alloc_context3(dec);
    if (!ctx) return false;
    if (avcodec_parameters_to_context(ctx, st->codecpar) < 0 || avcodec_open2(ctx, dec, NULL) < 0) {
        avcodec_free_context(&ctx);
        return false;
    }
    src->audio_codec = ctx;
    src->audio_stream = stream_index;
    src->audio_out_rate = (ctx->sample_rate >= 8000 && ctx->sample_rate <= 48000) ? ctx->sample_rate : 48000;
    /* 单声道同采样率多轨相机素材（如 Sony FX6 MXF 4×1ch PCM24）自动将紧邻音轨配对为立体声 L/R。 */
    if (st->codecpar->ch_layout.nb_channels == 1) {
        int base_rate = st->codecpar->sample_rate;
        for (unsigned i = (unsigned)stream_index + 1; i < src->format->nb_streams; i++) {
            AVStream *pst = src->format->streams[i];
            if (pst->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
            if (pst->codecpar->ch_layout.nb_channels != 1 || pst->codecpar->sample_rate != base_rate) continue;
            const AVCodec *pdec = avcodec_find_decoder(pst->codecpar->codec_id);
            if (!pdec) continue;
            AVCodecContext *pctx = avcodec_alloc_context3(pdec);
            if (!pctx) break;
            if (avcodec_parameters_to_context(pctx, pst->codecpar) >= 0 && avcodec_open2(pctx, pdec, NULL) >= 0) {
                src->audio_stream_pair = (int)i;
                src->audio_codec_pair = pctx;
                src->audio_frame_pair = av_frame_alloc();
                break;
            }
            avcodec_free_context(&pctx);
        }
    }
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        int idx = (int)i;
        src->format->streams[i]->discard =
            (idx == src->video_stream || idx == src->audio_stream || idx == src->audio_stream_pair)
                ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
    return true;
}

static void demux_flush_paired_mono(ApDemuxSource *src, int sample_rate)
{
    if ((!src->audio_sink && !src->audio_sink_ex) || sample_rate <= 0) return;
    int count = src->mono_left_frames < src->mono_right_frames ? src->mono_left_frames : src->mono_right_frames;
    if (count <= 0) return;
    for (int i = 0; i < count; i++) {
        src->audio_scratch[i * 2] = src->mono_left[i];
        src->audio_scratch[i * 2 + 1] = src->mono_right[i];
    }
    if (src->audio_sink_ex)
        src->audio_sink_ex(src->audio_opaque_ex, (const uint8_t *)src->audio_scratch, count, sample_rate, 2, AP_PCM_S16, src->mono_left_pts);
    else
        src->audio_sink(src->audio_opaque, src->audio_scratch, count, sample_rate, 2, src->mono_left_pts);
    int rem_l = src->mono_left_frames - count;
    int rem_r = src->mono_right_frames - count;
    if (rem_l > 0) memmove(src->mono_left, src->mono_left + count, (size_t)rem_l * sizeof(int16_t));
    if (rem_r > 0) memmove(src->mono_right, src->mono_right + count, (size_t)rem_r * sizeof(int16_t));
    src->mono_left_frames = rem_l;
    src->mono_right_frames = rem_r;
    src->mono_left_pts += av_rescale_q(count, (AVRational){ 1, sample_rate }, AV_TIME_BASE_Q);
    src->last_audio_pts_us = src->mono_left_pts;
}

static void demux_flush_audio_coal(ApDemuxSource *src)
{
    if (!src || src->audio_coal_frames <= 0) return;
    if (src->audio_sink && src->audio_coal_rate > 0) {
        src->audio_sink(src->audio_opaque, src->audio_coal, src->audio_coal_frames, src->audio_coal_rate, 2, src->audio_coal_pts);
    }
    src->audio_coal_frames = 0;
}

static void demux_push_audio_coal(ApDemuxSource *src, const int16_t *pcm, int frames, int rate, int64_t pts_us)
{
    if (!src || !src->audio_sink || !pcm || frames <= 0 || rate <= 0) return;
    const int target_frames = (rate >= 40000) ? 960 : (rate / 50 > 256 ? rate / 50 : 256); /* ~20ms */
    if (src->audio_coal_frames > 0) {
        int64_t expected_pts = src->audio_coal_pts + ((int64_t)src->audio_coal_frames * 1000000LL) / rate;
        int64_t gap = pts_us - expected_pts;
        if (gap < 0) gap = -gap;
        if (src->audio_coal_rate != rate || gap > 40000 || src->audio_coal_frames + frames > 4096) {
            demux_flush_audio_coal(src);
        }
    }
    if (frames >= target_frames && src->audio_coal_frames == 0) {
        src->audio_sink(src->audio_opaque, pcm, frames, rate, 2, pts_us);
        return;
    }
    if (src->audio_coal_frames == 0) {
        src->audio_coal_pts = pts_us;
        src->audio_coal_rate = rate;
    }
    int offset = 0;
    while (offset < frames) {
        int avail = 4096 - src->audio_coal_frames;
        int take = (frames - offset) < avail ? (frames - offset) : avail;
        memcpy(src->audio_coal + src->audio_coal_frames * 2, pcm + offset * 2, (size_t)take * 2 * sizeof(int16_t));
        src->audio_coal_frames += take;
        offset += take;
        if (src->audio_coal_frames >= target_frames) {
            demux_flush_audio_coal(src);
            if (offset < frames) {
                src->audio_coal_pts = pts_us + ((int64_t)offset * 1000000LL) / rate;
                src->audio_coal_rate = rate;
            }
        }
    }
}

static void demux_decode_audio_packet(ApDemuxSource *src, int stream_idx, const AVPacket *pkt)
{
    if (!src->audio_sink && !src->audio_sink_ex) return;
    bool is_pair = (stream_idx == src->audio_stream_pair && src->audio_codec_pair != NULL);
    AVCodecContext *codec = is_pair ? src->audio_codec_pair : src->audio_codec;
    AVFrame *frame = is_pair ? src->audio_frame_pair : src->audio_frame;
    if (!codec || !frame) return;
    if (avcodec_send_packet(codec, pkt) < 0) return;
    AVStream *st = src->format->streams[stream_idx];
    while (avcodec_receive_frame(codec, frame) == 0) {
        if (frame->nb_samples <= 0) {
            av_frame_unref(frame);
            continue;
        }
        int64_t pts_us;
        int64_t raw_pts = frame->best_effort_timestamp;
        if (raw_pts != AV_NOPTS_VALUE) {
            int64_t abs_us = av_rescale_q(raw_pts, st->time_base, AV_TIME_BASE_Q);
            if (src->origin_us == AV_NOPTS_VALUE) src->origin_us = abs_us;
            pts_us = abs_us - src->origin_us;
            if (pts_us < 0) pts_us = 0;
        } else {
            pts_us = src->last_audio_pts_us;
        }
        if (src->audio_codec_pair != NULL) {
            int16_t *dst = is_pair ? src->mono_right : src->mono_left;
            int *dst_len = is_pair ? &src->mono_right_frames : &src->mono_left_frames;
            if (!is_pair && *dst_len == 0) src->mono_left_pts = pts_us;
            int avail = AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES - *dst_len;
            int take = frame->nb_samples < avail ? frame->nb_samples : avail;
            for (int i = 0; i < take; i++)
                dst[*dst_len + i] = clamp_float_to_s16(read_sample_f32(frame, 0, i));
            *dst_len += take;
            demux_flush_paired_mono(src, frame->sample_rate > 0 ? frame->sample_rate : src->audio_out_rate);
            av_frame_unref(frame);
            continue;
        }
        if (!demux_ensure_swr(src, frame)) {
            av_frame_unref(frame);
            continue;
        }
        int out_rate = src->audio_out_rate > 0 ? src->audio_out_rate : 48000;
        int out_ch = src->audio_out_channels > 0 ? src->audio_out_channels : 2;
        int out_fmt = src->audio_out_fmt;
        uint8_t *out_buf = NULL;
        if (src->audio_sink_ex) {
            size_t need = (size_t)AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES * (size_t)out_ch * (size_t)swr_fmt_bytes(pcm_fmt_to_swr_fmt(out_fmt));
            if (!ensure_dyn_buf(&src->audio_ex_buf, &src->audio_ex_cap, need)) {
                av_frame_unref(frame);
                continue;
            }
            out_buf = src->audio_ex_buf;
            if (out_fmt == AP_PCM_S24_3LE &&
                !ensure_dyn_buf(&src->audio_pack_buf, &src->audio_pack_cap, (size_t)AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES * (size_t)out_ch * 3u)) {
                av_frame_unref(frame);
                continue;
            }
        } else {
            out_buf = (uint8_t *)src->audio_scratch;
        }
        uint8_t *out_planes[1] = { out_buf };
        int64_t cur_pts = pts_us;
        int out_frames = swr_convert(src->swr, out_planes, AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES,
                                     (const uint8_t *const *)frame->extended_data,
                                     frame->nb_samples);
        if (out_frames > 0) {
            if (src->audio_sink_ex) {
                if (out_fmt == AP_PCM_S24_3LE) {
                    pack_s32_to_s24_3le((const int32_t *)out_buf, src->audio_pack_buf, out_frames * out_ch);
                    src->audio_sink_ex(src->audio_opaque_ex, src->audio_pack_buf, out_frames, out_rate, out_ch, out_fmt, cur_pts);
                } else {
                    src->audio_sink_ex(src->audio_opaque_ex, out_buf, out_frames, out_rate, out_ch, out_fmt, cur_pts);
                }
            } else {
                demux_push_audio_coal(src, (const int16_t *)out_buf, out_frames, out_rate, cur_pts);
            }
            cur_pts += ((int64_t)out_frames * 1000000LL) / out_rate;
            src->last_audio_pts_us = cur_pts;
            while (swr_get_out_samples(src->swr, 0) > 0) {
                int extra = swr_convert(src->swr, out_planes, AP_MEDIA_MAX_AUDIO_FRAME_SAMPLES, NULL, 0);
                if (extra <= 0) break;
                if (src->audio_sink_ex) {
                    if (out_fmt == AP_PCM_S24_3LE) {
                        pack_s32_to_s24_3le((const int32_t *)out_buf, src->audio_pack_buf, extra * out_ch);
                        src->audio_sink_ex(src->audio_opaque_ex, src->audio_pack_buf, extra, out_rate, out_ch, out_fmt, cur_pts);
                    } else {
                        src->audio_sink_ex(src->audio_opaque_ex, out_buf, extra, out_rate, out_ch, out_fmt, cur_pts);
                    }
                } else {
                    demux_push_audio_coal(src, (const int16_t *)out_buf, extra, out_rate, cur_pts);
                }
                cur_pts += ((int64_t)extra * 1000000LL) / out_rate;
                src->last_audio_pts_us = cur_pts;
            }
        }
        av_frame_unref(frame);
    }
}

int32_t ap_demux_open(ApDvdRead read, ApDvdSeek seek, void *opaque, int32_t preferred_audio_ordinal,
                      ApDemuxSource **output)
{
    if (!read || !seek || !output) return AP_HEVC_INVALID;
    *output = NULL;
    ApDemuxSource *src = av_mallocz(sizeof(*src));
    if (!src) return AP_HEVC_MEMORY;
    src->video_stream = -1;
    src->audio_stream = -1;
    src->audio_stream_pair = -1;
    src->origin_us = AV_NOPTS_VALUE;
    src->audio_out_rate = 48000;

    if (!open_custom_avformat_filtered(read, seek, opaque, &src->format, &src->io,
                                       3500000, 10 * 1024 * 1024, AVMEDIA_TYPE_AUDIO,
                                       src->error, sizeof(src->error))) {
        av_free(src);
        return AP_HEVC_FORMAT;
    }

    int vidx = av_find_best_stream(src->format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (vidx < 0 || (src->format->streams[vidx]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
        vidx = -1;
        for (unsigned i = 0; i < src->format->nb_streams; i++) {
            const AVStream *st = src->format->streams[i];
            if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
                st->codecpar->codec_id != AV_CODEC_ID_MJPEG && st->codecpar->codec_id != AV_CODEC_ID_PNG) {
                vidx = (int)i;
                break;
            }
        }
    }
    if (vidx < 0) {
        snprintf(src->error, sizeof(src->error), "No video stream found");
        ap_demux_close(src);
        return AP_HEVC_FORMAT;
    }
    src->video_stream = vidx;

    const AVStream *vst = src->format->streams[vidx];
    const AVCodecParameters *vpar = vst->codecpar;
    src->rotation_degrees = compute_stream_rotation(vst);
    demux_build_csd(src, vpar);
    src->prepend_csd_next = (src->csd_size > 0 && (vpar->codec_id == AV_CODEC_ID_H264 || vpar->codec_id == AV_CODEC_ID_HEVC));
    demux_extract_hdr_static_info(src, vpar);

    /* 读取全视频流的 DOVI 配置（覆盖双层/单层）。 */
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        const AVCodecParameters *p = src->format->streams[i]->codecpar;
        if (p->codec_type != AVMEDIA_TYPE_VIDEO) continue;
        const AVPacketSideData *dovi_sd = av_packet_side_data_get(
            p->coded_side_data, p->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
        if (dovi_sd && dovi_sd->data && dovi_sd->size >= sizeof(AVDOVIDecoderConfigurationRecord)) {
            const AVDOVIDecoderConfigurationRecord *cfg = (const AVDOVIDecoderConfigurationRecord *)dovi_sd->data;
            src->has_dovi = 1;
            src->dovi_profile = (int32_t)cfg->dv_profile;
            src->dovi_level = (int32_t)cfg->dv_level;
            src->dovi_compat_id = (int32_t)cfg->dv_bl_signal_compatibility_id;
        } else if (p->color_space == AVCOL_SPC_IPT_C2 || p->color_space == AVCOL_SPC_ICTCP) {
            src->has_dovi = 1;
            if (src->dovi_profile == 0) src->dovi_profile = 5;
        }
    }

    int target_audio = -1;
    int seen_audio = 0;
    for (unsigned i = 0; i < src->format->nb_streams; i++) {
        if (src->format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (preferred_audio_ordinal >= 0 && seen_audio == preferred_audio_ordinal) {
                target_audio = (int)i;
                break;
            }
            seen_audio++;
        }
    }
    if (target_audio < 0)
        target_audio = av_find_best_stream(src->format, AVMEDIA_TYPE_AUDIO, -1, vidx, NULL, 0);

    if (src->format->start_time != AV_NOPTS_VALUE) {
        src->origin_us = src->format->start_time;
    } else if (vst->start_time != AV_NOPTS_VALUE) {
        src->origin_us = av_rescale_q(vst->start_time, vst->time_base, AV_TIME_BASE_Q);
    }

    if (src->format->duration != AV_NOPTS_VALUE && src->format->duration > 0)
        src->duration_us = src->format->duration;
    else if (vst->duration != AV_NOPTS_VALUE && vst->duration > 0)
        src->duration_us = av_rescale_q(vst->duration, vst->time_base, AV_TIME_BASE_Q);

    src->packet = av_packet_alloc();
    src->audio_frame = av_frame_alloc();
    if (!src->packet || !src->audio_frame) {
        ap_demux_close(src);
        return AP_HEVC_MEMORY;
    }

    if (target_audio >= 0) {
        demux_open_audio_stream(src, target_audio);
    } else {
        for (unsigned i = 0; i < src->format->nb_streams; i++)
            src->format->streams[i]->discard = ((int)i == src->video_stream) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }

    *output = src;
    return AP_HEVC_OK;
}

int32_t ap_demux_get_info(const ApDemuxSource *source, ApDemuxInfo *info)
{
    if (!source || !info || !source->format || source->video_stream < 0) return AP_HEVC_INVALID;
    memset(info, 0, sizeof(*info));
    const AVStream *vst = source->format->streams[source->video_stream];
    const AVCodecParameters *vp = vst->codecpar;
    info->width = vp->width;
    info->height = vp->height;
    info->rotation_degrees = source->rotation_degrees;
    info->color_primaries = (int32_t)vp->color_primaries;
    info->color_trc = (int32_t)vp->color_trc;
    info->color_space = (int32_t)vp->color_space;
    info->color_range = (int32_t)vp->color_range;
    info->has_dovi = source->has_dovi;
    info->dovi_profile = source->dovi_profile;
    info->dovi_level = source->dovi_level;
    info->dovi_compat_id = source->dovi_compat_id;
    info->has_hdr_static_info = source->has_hdr_static_info;
    if (source->has_hdr_static_info)
        memcpy(info->hdr_static_info, source->hdr_static_info, 25);
    info->csd_size = source->csd_size;
    info->duration_us = source->duration_us;
    extract_stream_fps(source->format, vst, &info->fps_num, &info->fps_den, &info->is_vfr);
    extract_pix_fmt_traits(vp, &info->bit_depth, &info->chroma_subsampling);
    const AVCodecDescriptor *vdesc = avcodec_descriptor_get(vp->codec_id);
    if (vdesc && vdesc->name) snprintf(info->video_codec, sizeof(info->video_codec), "%s", vdesc->name);
    else if (vp->codec_tag == MKTAG('d', 'a', 'v', '1') || vp->codec_tag == MKTAG('a', 'v', '0', '1'))
        snprintf(info->video_codec, sizeof(info->video_codec), "av1");

    if (source->audio_stream >= 0 && source->audio_codec) {
        const AVCodecParameters *ap = source->format->streams[source->audio_stream]->codecpar;
        info->has_audio = 1;
        info->audio_sample_rate = source->audio_out_rate;
        info->audio_channels = source->audio_codec_pair ? 2 : (ap->ch_layout.nb_channels > 0 ? ap->ch_layout.nb_channels : 2);
        const AVCodecDescriptor *adesc = avcodec_descriptor_get(ap->codec_id);
        if (adesc && adesc->name) snprintf(info->audio_codec, sizeof(info->audio_codec), "%s", adesc->name);
    }
    return AP_HEVC_OK;
}

int32_t ap_demux_copy_csd(const ApDemuxSource *source, uint8_t *buffer, int32_t capacity)
{
    if (!source || !buffer || capacity < source->csd_size) return AP_HEVC_INVALID;
    if (source->csd_size > 0 && source->csd)
        memcpy(buffer, source->csd, (size_t)source->csd_size);
    return source->csd_size;
}

int32_t ap_demux_get_audio_track_count(const ApDemuxSource *source)
{
    if (!source || !source->format) return 0;
    int32_t count = 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++)
        if (source->format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) count++;
    return count;
}

int32_t ap_demux_get_audio_track(const ApDemuxSource *source, int32_t ordinal, ApMediaAudioTrack *track)
{
    if (!source || !source->format || !track || ordinal < 0) return 0;
    memset(track, 0, sizeof(*track));
    int32_t seen = 0;
    for (unsigned i = 0; i < source->format->nb_streams; i++) {
        const AVStream *st = source->format->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        if (seen++ != ordinal) continue;
        track->stream_index = (int32_t)i;
        track->sample_rate = st->codecpar->sample_rate;
        track->channels = st->codecpar->ch_layout.nb_channels;
        track->is_default = (st->disposition & AV_DISPOSITION_DEFAULT) ? 1 : 0;
        const AVCodecDescriptor *desc = avcodec_descriptor_get(st->codecpar->codec_id);
        if (desc && desc->name) snprintf(track->codec_name, sizeof(track->codec_name), "%s", desc->name);
        const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
        if (lang && lang->value) snprintf(track->language, sizeof(track->language), "%s", lang->value);
        const AVDictionaryEntry *title = av_dict_get(st->metadata, "title", NULL, 0);
        if (title && title->value) snprintf(track->title, sizeof(track->title), "%s", title->value);
        return 1;
    }
    return 0;
}

int32_t ap_demux_selected_audio(const ApDemuxSource *source)
{
    return source ? source->audio_stream : -1;
}

int32_t ap_demux_select_audio(ApDemuxSource *source, int32_t stream_index)
{
    if (!source || !source->format) return AP_HEVC_INVALID;
    if (stream_index == source->audio_stream) return AP_HEVC_OK;
    return demux_open_audio_stream(source, stream_index) ? AP_HEVC_OK : AP_HEVC_CODEC;
}

int32_t ap_demux_bind_audio(ApDemuxSource *source, ApDvdAudio sink, void *opaque)
{
    if (!source) return AP_HEVC_INVALID;
    source->audio_sink = sink;
    source->audio_opaque = opaque;
    return AP_HEVC_OK;
}

int32_t ap_demux_set_output_format(ApDemuxSource *source, int32_t target_rate, int32_t target_channels, int32_t sample_fmt)
{
    if (!source) return AP_HEVC_INVALID;
    source->audio_req_rate = target_rate > 0 ? target_rate : 0;
    source->audio_req_channels = target_channels > 0 ? target_channels : 0;
    source->audio_req_fmt = (sample_fmt >= AP_PCM_S16 && sample_fmt <= AP_PCM_F32) ? sample_fmt : AP_PCM_S16;
    source->audio_fmt_configured = true;
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    return AP_HEVC_OK;
}

int32_t ap_demux_bind_audio_ex(ApDemuxSource *source, ApPcmAudio sink, void *opaque)
{
    if (!source) return AP_HEVC_INVALID;
    source->audio_sink_ex = sink;
    source->audio_opaque_ex = opaque;
    return AP_HEVC_OK;
}

int32_t ap_demux_read_video_packet(ApDemuxSource *source, ApDemuxVideoPacket *out_packet)
{
    if (!source || !source->format || !out_packet) return AP_HEVC_INVALID;
    memset(out_packet, 0, sizeof(*out_packet));
    AVStream *vst = source->format->streams[source->video_stream];

    for (int iter = 0; iter < 512; iter++) {
        av_packet_unref(source->packet);
        int r = av_read_frame(source->format, source->packet);
        if (r == AVERROR_EOF) {
            demux_flush_audio_coal(source);
            return AP_HEVC_EOS;
        }
        if (r < 0) return AP_HEVC_CODEC;

        if (source->packet->stream_index == source->audio_stream ||
            source->packet->stream_index == source->audio_stream_pair) {
            demux_decode_audio_packet(source, source->packet->stream_index, source->packet);
            continue;
        }
        if (source->packet->stream_index != source->video_stream || source->packet->size <= 0)
            continue;

        /* 蓝光 MPEG-TS/M2TS B 帧常省略 PES PTS 仅保留 DTS：若直接用 raw DTS 送入 MediaCodec，
         * 解码重排后的输出时间戳会整体滞后音频 2~4 帧（83~167ms）触发丢帧雪崩。
         * 记录 PTS-DTS 重排偏移并在缺 PTS 时补回偏移量，确保 B 帧呈现时间精准对齐音频时钟。 */
        int64_t pts_us;
        if (source->packet->pts != AV_NOPTS_VALUE) {
            int64_t abs_pts_us = av_rescale_q(source->packet->pts, vst->time_base, AV_TIME_BASE_Q);
            if (source->packet->dts != AV_NOPTS_VALUE) {
                int64_t abs_dts_us = av_rescale_q(source->packet->dts, vst->time_base, AV_TIME_BASE_Q);
                int64_t diff = abs_pts_us - abs_dts_us;
                if (diff >= 0 && diff <= 500000) {
                    if (!source->has_video_pts_dts_offset || diff < source->video_pts_dts_offset_us) {
                        source->video_pts_dts_offset_us = diff;
                        source->has_video_pts_dts_offset = 1;
                    }
                }
            }
            if (source->origin_us == AV_NOPTS_VALUE) source->origin_us = abs_pts_us;
            pts_us = abs_pts_us - source->origin_us;
            if (pts_us < 0) pts_us = 0;
            source->last_video_pts_us = pts_us;
        } else if (source->packet->dts != AV_NOPTS_VALUE) {
            int64_t abs_dts_us = av_rescale_q(source->packet->dts, vst->time_base, AV_TIME_BASE_Q);
            int64_t est_abs_pts = abs_dts_us + (source->has_video_pts_dts_offset ? source->video_pts_dts_offset_us : 0);
            if (source->origin_us == AV_NOPTS_VALUE) source->origin_us = est_abs_pts;
            pts_us = est_abs_pts - source->origin_us;
            if (pts_us < 0) pts_us = 0;
            source->last_video_pts_us = pts_us;
        } else {
            pts_us = source->last_video_pts_us;
        }
        int32_t is_key = (source->packet->flags & AV_PKT_FLAG_KEY) ? 1 : 0;

        if (source->nal_length_size > 0) {
            const uint8_t *p = source->packet->data;
            const int end = source->packet->size;
            int pos = 0;
            size_t out_len = 0;
            if (is_key && source->prepend_csd_next && source->csd && source->csd_size > 0) {
                if (!demux_ensure_buf(&source->annexb_buf, &source->annexb_cap, (size_t)source->csd_size))
                    return AP_HEVC_MEMORY;
                memcpy(source->annexb_buf, source->csd, (size_t)source->csd_size);
                out_len = (size_t)source->csd_size;
                source->prepend_csd_next = false;
            }
            while (pos + source->nal_length_size <= end) {
                uint32_t nlen = 0;
                for (int b = 0; b < source->nal_length_size; b++)
                    nlen = (nlen << 8) | p[pos + b];
                pos += source->nal_length_size;
                if (nlen == 0 || pos + (int)nlen > end) break;
                if (!demux_append_nal(&source->annexb_buf, &out_len, &source->annexb_cap, p + pos, nlen))
                    return AP_HEVC_MEMORY;
                pos += (int)nlen;
            }
            if (out_len == 0) continue;
            out_packet->data = source->annexb_buf;
            out_packet->size = (int32_t)out_len;
        } else {
            out_packet->data = source->packet->data;
            out_packet->size = source->packet->size;
        }
        out_packet->pts_us = pts_us;
        out_packet->is_keyframe = is_key;
        return AP_HEVC_OK;
    }
    return AP_HEVC_AGAIN;
}

int32_t ap_demux_seek(ApDemuxSource *source, int64_t target_us)
{
    if (!source || !source->format || target_us < 0) return AP_HEVC_INVALID;
    int64_t abs_us = (source->origin_us == AV_NOPTS_VALUE ? 0 : source->origin_us) + target_us;
    AVStream *vst = source->format->streams[source->video_stream];
    int64_t vts = av_rescale_q(abs_us, AV_TIME_BASE_Q, vst->time_base);
    int res = av_seek_frame(source->format, source->video_stream, vts, AVSEEK_FLAG_BACKWARD);
    if (res < 0)
        res = avformat_seek_file(source->format, -1, INT64_MIN, abs_us, abs_us, 0);
    if (source->audio_codec) avcodec_flush_buffers(source->audio_codec);
    if (source->audio_codec_pair) avcodec_flush_buffers(source->audio_codec_pair);
    source->mono_left_frames = 0;
    source->mono_right_frames = 0;
    source->audio_coal_frames = 0;
    source->audio_coal_rate = 0;
    source->audio_coal_pts = 0;
    source->has_video_pts_dts_offset = 0;
    source->video_pts_dts_offset_us = 0;
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    av_packet_unref(source->packet);
    source->last_video_pts_us = target_us;
    source->last_audio_pts_us = target_us;
    source->prepend_csd_next = true;
    return res < 0 ? AP_HEVC_CODEC : AP_HEVC_OK;
}

const char *ap_demux_last_error(const ApDemuxSource *source)
{
    return (source && source->error[0]) ? source->error : "Demux failed";
}

void ap_demux_close(ApDemuxSource *source)
{
    if (!source) return;
    av_packet_free(&source->packet);
    av_frame_free(&source->audio_frame);
    av_frame_free(&source->audio_frame_pair);
    avcodec_free_context(&source->audio_codec);
    avcodec_free_context(&source->audio_codec_pair);
    swr_free(&source->swr);
    av_channel_layout_uninit(&source->swr_in_layout);
    av_freep(&source->audio_ex_buf);
    av_freep(&source->audio_pack_buf);
    av_free(source->csd);
    av_free(source->annexb_buf);
    avformat_close_input(&source->format);
    if (source->io) {
        av_freep(&source->io->buffer);
        avio_context_free(&source->io);
    }
    av_free(source);
}

/* =========================================================================
 * 持久化快速关键帧缩略图抽取器（ApThumbSource）
 * 仅解复用主视频轨并跳过非关键帧与环路滤波，同时复用 HDR10/HLG/杜比视界 P5 LUT。
 * ========================================================================= */
struct ApThumbSource {
    AVFormatContext *format;
    AVIOContext *io;
    ApHevcDecoder *video;
    AVPacket *packet;
    int video_stream;
    int64_t origin_us;
    int32_t max_width;
    int32_t max_height;
};

int32_t ap_thumb_open(ApDvdRead read, ApDvdSeek seek, void *opaque,
                      int32_t max_width, int32_t max_height, ApThumbSource **output)
{
    if (!read || !seek || !output || max_width <= 0 || max_height <= 0)
        return AP_HEVC_INVALID;
    *output = NULL;
    ApThumbSource *src = av_mallocz(sizeof(*src));
    if (!src) return AP_HEVC_MEMORY;
    src->video_stream = -1;
    src->origin_us = AV_NOPTS_VALUE;
    src->max_width = max_width;
    src->max_height = max_height;

    char err[192] = { 0 };
    /* 优先以轻量 1 MiB / 0.8s 探针快速打开 MP4/MKV；仅在未识别视频轨时再扩展至 3 MiB / 1.5s 兜底（如大包头 TS/M2TS）。 */
    bool opened = open_custom_avformat_filtered(read, seek, opaque, &src->format, &src->io,
                                                800000, 1024 * 1024, AVMEDIA_TYPE_VIDEO,
                                                err, sizeof(err));
    int vidx = -1;
    if (opened) {
        vidx = av_find_best_stream(src->format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        if (vidx < 0 || (src->format->streams[vidx]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            vidx = -1;
            for (unsigned i = 0; i < src->format->nb_streams; i++) {
                const AVStream *st = src->format->streams[i];
                if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
                    st->codecpar->codec_id != AV_CODEC_ID_MJPEG && st->codecpar->codec_id != AV_CODEC_ID_PNG) {
                    vidx = (int)i;
                    break;
                }
            }
        }
    }
    if (!opened || vidx < 0) {
        avformat_close_input(&src->format);
        if (src->io) {
            av_freep(&src->io->buffer);
            avio_context_free(&src->io);
        }
        (void)seek(opaque, 0, SEEK_SET);
        if (!open_custom_avformat_filtered(read, seek, opaque, &src->format, &src->io,
                                           1500000, 3 * 1024 * 1024, AVMEDIA_TYPE_VIDEO,
                                           err, sizeof(err))) {
            av_free(src);
            return AP_HEVC_FORMAT;
        }
        vidx = av_find_best_stream(src->format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        if (vidx < 0 || (src->format->streams[vidx]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            vidx = -1;
            for (unsigned i = 0; i < src->format->nb_streams; i++) {
                const AVStream *st = src->format->streams[i];
                if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
                    st->codecpar->codec_id != AV_CODEC_ID_MJPEG && st->codecpar->codec_id != AV_CODEC_ID_PNG) {
                    vidx = (int)i;
                    break;
                }
            }
        }
    }
    if (vidx < 0) {
        ap_thumb_close(src);
        return AP_HEVC_FORMAT;
    }
    src->video_stream = vidx;
    for (unsigned i = 0; i < src->format->nb_streams; i++)
        src->format->streams[i]->discard = ((int)i == vidx) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;

    const AVStream *vst = src->format->streams[vidx];
    src->video = ap_internal_alloc_thumb_decoder_from_stream(vst, err, sizeof(err));
    src->packet = av_packet_alloc();
    if (!src->video || !src->packet) {
        ap_thumb_close(src);
        return AP_HEVC_CODEC;
    }
    (void)ap_hevc_set_output_size(src->video, max_width, max_height);
    if (src->format->start_time != AV_NOPTS_VALUE)
        src->origin_us = src->format->start_time;
    else if (vst->start_time != AV_NOPTS_VALUE)
        src->origin_us = av_rescale_q(vst->start_time, vst->time_base, AV_TIME_BASE_Q);
    else
        src->origin_us = 0;

    *output = src;
    return AP_HEVC_OK;
}

int32_t ap_thumb_seed_index(ApThumbSource *source, const int64_t *byte_offsets,
                            const int64_t *pts_us, int32_t count)
{
    if (!source || !source->format || source->video_stream < 0 || !byte_offsets || !pts_us || count <= 0)
        return AP_HEVC_INVALID;
    AVStream *vst = source->format->streams[source->video_stream];
    int64_t origin = (source->origin_us == AV_NOPTS_VALUE ? 0 : source->origin_us);
    int32_t limit = count > 8192 ? 8192 : count;
    int32_t added = 0;
    for (int32_t i = 0; i < limit; i++) {
        if (byte_offsets[i] < 0 || pts_us[i] < 0) continue;
        int64_t ts = av_rescale_q(origin + pts_us[i], AV_TIME_BASE_Q, vst->time_base);
        if (av_add_index_entry(vst, byte_offsets[i], ts, 0, 0, AVINDEX_KEYFRAME) >= 0)
            added++;
    }
    return added > 0 ? AP_HEVC_OK : AP_HEVC_AGAIN;
}

int32_t ap_thumb_peek_keyframe_pts(ApThumbSource *source, int64_t target_us, int64_t *out_key_pts_us)
{
    if (!source || !source->format || source->video_stream < 0 || !out_key_pts_us || target_us < 0)
        return AP_HEVC_INVALID;
    AVStream *vst = source->format->streams[source->video_stream];
    int64_t origin = (source->origin_us == AV_NOPTS_VALUE ? 0 : source->origin_us);
    int64_t ts = av_rescale_q(origin + target_us, AV_TIME_BASE_Q, vst->time_base);
    int idx = av_index_search_timestamp(vst, ts, AVSEEK_FLAG_BACKWARD);
    if (idx < 0) return AP_HEVC_AGAIN;
    const AVIndexEntry *entry = avformat_index_get_entry(vst, idx);
    if (!entry || entry->timestamp == AV_NOPTS_VALUE) return AP_HEVC_AGAIN;
    int64_t key_us = av_rescale_q(entry->timestamp, vst->time_base, AV_TIME_BASE_Q) - origin;
    if (key_us < 0) key_us = 0;
    *out_key_pts_us = key_us;
    return AP_HEVC_OK;
}

static int32_t ap_thumb_extract_keyframe_impl(ApThumbSource *source, int64_t target_us,
                                              uint8_t *dst, int32_t stride, size_t capacity,
                                              int32_t *out_width, int32_t *out_height, int64_t *out_pts_us,
                                              bool swap_to_bgra)
{
    if (!source || !source->format || !source->video || !dst || target_us < 0)
        return AP_HEVC_INVALID;
    AVStream *vst = source->format->streams[source->video_stream];
    int64_t abs_us = (source->origin_us == AV_NOPTS_VALUE ? 0 : source->origin_us) + target_us;
    int64_t ts = av_rescale_q(abs_us, AV_TIME_BASE_Q, vst->time_base);

    int res = av_seek_frame(source->format, source->video_stream, ts, AVSEEK_FLAG_BACKWARD);
    if (res < 0)
        res = avformat_seek_file(source->format, -1, INT64_MIN, abs_us, abs_us, 0);
    if (res < 0)
        return AP_HEVC_CODEC;

    /* 第一趟严格前置过滤非关键帧（零多余送包，单帧 10~25ms）；若容器未打 KEY 标志，再允许常规帧兜底。 */
    for (int pass = 0; pass < 2; pass++) {
        ap_internal_set_skip_nonkey(source->video, pass == 0);
        ap_hevc_flush(source->video);
        if (pass == 1) {
            (void)av_seek_frame(source->format, source->video_stream, ts, AVSEEK_FLAG_BACKWARD);
        }
        ApHevcFrame frame = { 0 };
        bool got_frame = false;
        int packets_read = 0;
        const int packet_limit = pass == 0 ? 96 : 128;
        while (packets_read < packet_limit) {
            av_packet_unref(source->packet);
            int r = av_read_frame(source->format, source->packet);
            if (r == AVERROR_EOF) {
                (void)ap_internal_send_avpacket(source->video, NULL);
                if (ap_hevc_receive(source->video, &frame) == AP_HEVC_OK) got_frame = true;
                break;
            }
            if (r < 0) break;
            if (source->packet->stream_index != source->video_stream) continue;
            packets_read++;
            if (pass == 0 && !(source->packet->flags & AV_PKT_FLAG_KEY)) continue;
            int32_t sent = ap_internal_send_avpacket(source->video, source->packet);
            if (sent < 0 && sent != AP_HEVC_AGAIN) continue;
            int32_t rec = ap_hevc_receive(source->video, &frame);
            if (rec == AP_HEVC_OK) {
                got_frame = true;
                break;
            }
        }
        if (!got_frame) {
            (void)ap_internal_send_avpacket(source->video, NULL);
            if (ap_hevc_receive(source->video, &frame) == AP_HEVC_OK) got_frame = true;
        }
        if (!got_frame) continue;

        int32_t copy_res = ap_hevc_copy_rgba(source->video, dst, stride, capacity);
        if (copy_res != AP_HEVC_OK) return copy_res;
        int32_t ow = 0, oh = 0;
        ap_internal_get_output_size(source->video, &ow, &oh);
        if (swap_to_bgra) {
            for (int y = 0; y < oh; y++) {
                uint8_t *row = dst + (size_t)y * (size_t)stride;
                for (int x = 0; x < ow; x++) {
                    uint8_t tmp = row[0];
                    row[0] = row[2];
                    row[2] = tmp;
                    row += 4;
                }
            }
        }
        if (out_width) *out_width = ow;
        if (out_height) *out_height = oh;
        if (out_pts_us) {
            int64_t fpts = 0;
            if (frame.pts_us != AV_NOPTS_VALUE) {
                int64_t fabs_us = av_rescale_q(frame.pts_us, vst->time_base, AV_TIME_BASE_Q);
                fpts = fabs_us - (source->origin_us == AV_NOPTS_VALUE ? 0 : source->origin_us);
                if (fpts < 0) fpts = 0;
            } else {
                fpts = target_us;
            }
            *out_pts_us = fpts;
        }
        return AP_HEVC_OK;
    }
    return AP_HEVC_AGAIN;
}

int32_t ap_thumb_extract_keyframe(ApThumbSource *source, int64_t target_us,
                                  uint8_t *bgra, int32_t stride, size_t capacity,
                                  int32_t *out_width, int32_t *out_height, int64_t *out_pts_us)
{
    return ap_thumb_extract_keyframe_impl(source, target_us, bgra, stride, capacity,
                                          out_width, out_height, out_pts_us, true);
}

int32_t ap_thumb_extract_keyframe_rgba(ApThumbSource *source, int64_t target_us,
                                       uint8_t *rgba, int32_t stride, size_t capacity,
                                       int32_t *out_width, int32_t *out_height, int64_t *out_pts_us)
{
    return ap_thumb_extract_keyframe_impl(source, target_us, rgba, stride, capacity,
                                          out_width, out_height, out_pts_us, false);
}

void ap_thumb_close(ApThumbSource *source)
{
    if (!source) return;
    av_packet_free(&source->packet);
    avformat_close_input(&source->format);
    if (source->io) {
        av_freep(&source->io->buffer);
        avio_context_free(&source->io);
    }
    ap_hevc_close(source->video);
    av_free(source);
}
