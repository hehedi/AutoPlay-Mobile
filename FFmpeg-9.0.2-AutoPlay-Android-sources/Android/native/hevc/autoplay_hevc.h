#ifndef AUTOPLAY_HEVC_H
#define AUTOPLAY_HEVC_H

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AP_HEVC_API __attribute__((visibility("default")))

typedef struct ApHevcDecoder ApHevcDecoder;

enum ApHevcStatus {
    AP_HEVC_OK = 0,
    AP_HEVC_AGAIN = 1,
    AP_HEVC_EOS = 2,
    AP_HEVC_INVALID = -1,
    AP_HEVC_MEMORY = -2,
    AP_HEVC_CODEC = -3,
    AP_HEVC_FORMAT = -4,
    AP_HEVC_SURFACE = -5,
    AP_HEVC_BOUNDS = -6,
};

typedef struct ApHevcFrame {
    int32_t width;
    int32_t height;
    int64_t pts_us;
    int32_t source_bit_depth;
    int32_t color_matrix;
    int32_t color_range;
    int32_t reserved;
} ApHevcFrame;

/* 同一实例由调用方串行使用。CSD 与单个 access unit 均使用 Annex-B，输入在调用内复制。 */
AP_HEVC_API int32_t ap_hevc_open(const uint8_t *csd, int32_t bytes, ApHevcDecoder **output);
/* 通用软件视频解码器入口：支持 hevc/h264/vp9/vp8/mpeg4/mpeg2video/prores/dnxhd/mjpeg/vc1，允许空 CSD 或长度前缀。 */
AP_HEVC_API int32_t ap_video_open(const char *codec_name, const uint8_t *csd, int32_t bytes, ApHevcDecoder **output);
AP_HEVC_API int32_t ap_hevc_send(ApHevcDecoder *decoder, const uint8_t *data, int32_t bytes,
                                int64_t pts_us, int32_t key);
/* 通用送包接口：不做 Annex-B 前缀限制，支持任意 FFmpeg 视频解码器访问单元。 */
AP_HEVC_API int32_t ap_video_send(ApHevcDecoder *decoder, const uint8_t *data, int32_t bytes,
                                 int64_t pts_us, int32_t key);
/* 成功时持有一帧，下一次 receive、flush 或 close 会释放。空地址/零长度 send 请求 drain。 */
AP_HEVC_API int32_t ap_hevc_receive(ApHevcDecoder *decoder, ApHevcFrame *output);
/* env 为调用线程的 JNIEnv*。surface 是 Java android.view.Surface，null 时显式解绑。 */
AP_HEVC_API int32_t ap_hevc_set_surface(ApHevcDecoder *decoder, void *env, void *surface);
/* 设置期望的最大呈现尺寸（保持宽高比且对齐偶数；传 0 表示原画尺寸），用于移动端回放分辨率档位。 */
AP_HEVC_API int32_t ap_hevc_set_output_size(ApHevcDecoder *decoder, int32_t max_width, int32_t max_height);
/* 动态配置内置 HDR→SDR 色调映射（enabled=1 为还原色映射，0 为原色直出；target_peak_nits=0 使用 203nit 参考，80..1000 为目标亮度档位）。 */
AP_HEVC_API int32_t ap_hevc_set_hdr_tone_map(ApHevcDecoder *decoder, int32_t enabled, float target_peak_nits);
/* 将当前帧以 RGBA8888 SDR 写入并提交到已设置的 Surface。 */
AP_HEVC_API int32_t ap_hevc_present(ApHevcDecoder *decoder);
/* 创建轻量级外部帧呈现转换器（复用于 MediaCodec Image/P010 -> RGBA8888 SDR 色调映射与杜比 IPT-C2 转换）。 */
AP_HEVC_API int32_t ap_surface_blitter_open(ApHevcDecoder **output);
/* pix_fmt_kind: 0=YUV420P, 1=NV12, 2=NV21, 3=P010LE (10-bit MSB 半平面), 4=YUV420P10LE (10-bit LSB 平面)。 */
AP_HEVC_API int32_t ap_surface_blitter_present(
    ApHevcDecoder *blitter,
    int32_t width, int32_t height, int32_t pix_fmt_kind,
    const uint8_t *y_ptr, int32_t y_stride,
    const uint8_t *u_ptr, int32_t u_stride,
    const uint8_t *v_ptr, int32_t v_stride,
    int32_t color_space, int32_t color_trc, int32_t color_primaries, int32_t color_range,
    int32_t dovi_profile);
/* 验收可将当前帧拷贝到调用方缓冲区。stride 和 capacity 均为字节。 */
AP_HEVC_API int32_t ap_hevc_copy_rgba(ApHevcDecoder *decoder, uint8_t *rgba,
                                     int32_t stride, size_t capacity);
AP_HEVC_API void ap_hevc_flush(ApHevcDecoder *decoder);
AP_HEVC_API void ap_hevc_close(ApHevcDecoder *decoder);
AP_HEVC_API const char *ap_hevc_last_error(const ApHevcDecoder *decoder);
AP_HEVC_API const char *ap_hevc_version(void);
AP_HEVC_API const char *ap_hevc_decoder_name(const ApHevcDecoder *decoder);

typedef struct ApDvdSource ApDvdSource;
typedef int (*ApDvdRead)(void *opaque, uint8_t *buffer, int length);
typedef int64_t (*ApDvdSeek)(void *opaque, int64_t offset, int whence);
/* PCM 数据只在回调期间有效。PTS 使用与视频帧相同的标题零点。 */
typedef void (*ApDvdAudio)(void *opaque, const int16_t *samples, int32_t frames, int32_t rate,
                           int32_t channels, int64_t pts_us);
typedef struct ApDvdAudioTrack {
    int32_t stream_id, sample_rate, channels;
} ApDvdAudioTrack;
typedef struct ApDvdSubtitle {
    int64_t start_us, end_us;
    int32_t canvas_width, canvas_height, x, y, width, height;
} ApDvdSubtitle;
/* BGRA 数据只在回调期间有效，使用同一 DVD 正文时间轴。 */
typedef void (*ApDvdSubtitleSink)(void *opaque, const ApDvdSubtitle *cue, const uint8_t *bgra);

/* DVD 使用调用方已授权的可定位节目流。保留源 PTS，相对标题首个可呈现时间归零。 */
AP_HEVC_API int32_t ap_dvd_open(ApDvdRead read, ApDvdSeek seek, void *opaque, ApDvdSource **output);
AP_HEVC_API int32_t ap_dvd_next(ApDvdSource *source, ApHevcFrame *frame);
/* 有界视频帧队列使交错的音频包可提前解复用。调用方按队首送显或丢弃。 */
AP_HEVC_API int32_t ap_dvd_queue_next(ApDvdSource *source, ApHevcFrame *frame);
AP_HEVC_API int32_t ap_dvd_queue_pop(ApDvdSource *source, int32_t present);
AP_HEVC_API int32_t ap_dvd_seek(ApDvdSource *source, int64_t target_us);
AP_HEVC_API int32_t ap_dvd_set_surface(ApDvdSource *source, void *env, void *surface);
AP_HEVC_API int32_t ap_dvd_present(ApDvdSource *source);
AP_HEVC_API int32_t ap_dvd_has_audio(ApDvdSource *source);
/* 枚举实际探测到的 DVD AC-3 私有子流。返回 1 表示成功，0 表示无此项。 */
AP_HEVC_API int32_t ap_dvd_read_audio_track(ApDvdSource *source, int32_t ordinal, ApDvdAudioTrack *track);
AP_HEVC_API int32_t ap_dvd_selected_audio(ApDvdSource *source);
/* 选择子流并替换音频解码器。调用方随后从同一标题时钟重新定位。 */
AP_HEVC_API int32_t ap_dvd_select_audio(ApDvdSource *source, int32_t stream_id);
AP_HEVC_API int32_t ap_dvd_bind_audio(ApDvdSource *source, ApDvdAudio sink, void *opaque);
AP_HEVC_API int32_t ap_dvd_get_fps(const ApDvdSource *source, int32_t *fps_num, int32_t *fps_den);
/* palette 为已核对的 PGC 16 色 Y/Cr/Cb 数组。sink 为空时关闭该路。 */
AP_HEVC_API int32_t ap_dvd_bind_subtitle(ApDvdSource *source, int32_t stream_id, const uint32_t *palette,
                                       ApDvdSubtitleSink sink, void *opaque);
/* 每个起点对应 16 个 Y/Cr/Cb 色值。起点是拼接标题的字节偏移，首项为零并严格递增。 */
AP_HEVC_API int32_t ap_dvd_bind_subtitle_ranges(ApDvdSource *source, int32_t stream_id, const int64_t *starts,
    const uint32_t *palettes, int32_t count, ApDvdSubtitleSink sink, void *opaque);
AP_HEVC_API const char *ap_dvd_last_error(const ApDvdSource *source);
AP_HEVC_API void ap_dvd_close(ApDvdSource *source);

/* 通用容器软件播放源（支持 MXF/MOV/MP4/MKV/TS/AVI/FLV 与多单声道相机 PCM 混音）。 */
typedef struct ApMediaSource ApMediaSource;
typedef struct ApMediaInfo {
    int32_t width;
    int32_t height;
    int32_t rotation_degrees;
    int32_t has_audio;
    int32_t audio_sample_rate;
    int32_t audio_channels;
    int64_t duration_us;
    char video_codec[32];
    char audio_codec[32];
    int32_t fps_num;
    int32_t fps_den;
    int32_t is_vfr;
    int32_t bit_depth;
    int32_t chroma_subsampling;
    int32_t color_primaries;
    int32_t color_trc;
    int32_t color_space;
    int32_t color_range;
    int32_t has_dovi;
    int32_t dovi_profile;
    int32_t reserved;
} ApMediaInfo;

typedef struct ApMediaAudioTrack {
    int32_t stream_index;
    int32_t sample_rate;
    int32_t channels;
    int32_t is_default;
    char codec_name[32];
    char language[32];
    char title[128];
} ApMediaAudioTrack;

AP_HEVC_API int32_t ap_media_open(ApDvdRead read, ApDvdSeek seek, void *opaque, int32_t video_only,
                                 ApMediaSource **output);
AP_HEVC_API int32_t ap_media_get_info(const ApMediaSource *source, ApMediaInfo *info);
AP_HEVC_API int32_t ap_media_get_audio_track_count(const ApMediaSource *source);
AP_HEVC_API int32_t ap_media_get_audio_track(const ApMediaSource *source, int32_t ordinal, ApMediaAudioTrack *track);
AP_HEVC_API int32_t ap_media_select_audio(ApMediaSource *source, int32_t stream_index);
AP_HEVC_API int32_t ap_media_set_output_size(ApMediaSource *source, int32_t max_width, int32_t max_height);
/* 动态调节软件解码压力档位（0=标准全量，1=跳过非参考环路滤波，2=跳过非关键帧环路滤波与非参考B帧），缓解 4K50/60 10-bit 4:2:2 掉帧。 */
AP_HEVC_API void ap_media_set_decode_pressure(ApMediaSource *source, int32_t level);
/* 动态调节容器软件解码器的内置 HDR 映射开关与目标峰值亮度（80..1000 nit，0 为默认 203 nit）。 */
AP_HEVC_API int32_t ap_media_set_hdr_tone_map(ApMediaSource *source, int32_t enabled, float target_peak_nits);
/* 按当前色调映射参数即时重绘最近一帧（供暂停态切换 HDR 亮度档位或原色/还原色时零寻道刷新画面）。 */
AP_HEVC_API int32_t ap_media_represent(ApMediaSource *source);
AP_HEVC_API int32_t ap_media_bind_audio(ApMediaSource *source, ApDvdAudio sink, void *opaque);
AP_HEVC_API int32_t ap_media_set_surface(ApMediaSource *source, void *env, void *surface);
AP_HEVC_API int32_t ap_media_queue_next(ApMediaSource *source, ApHevcFrame *frame);
AP_HEVC_API int32_t ap_media_queue_pop(ApMediaSource *source, int32_t present);
/* 从有界历史帧环中即时呈现目标时间戳之前的最近解码帧（供软件播放逐帧回退零重寻道使用）。 */
AP_HEVC_API int32_t ap_media_present_history(ApMediaSource *source, int64_t before_pts_us, ApHevcFrame *out_frame);
AP_HEVC_API int32_t ap_media_copy_rgba(ApMediaSource *source, uint8_t *rgba, int32_t stride, size_t capacity);
AP_HEVC_API int32_t ap_media_seek(ApMediaSource *source, int64_t target_us);
AP_HEVC_API const char *ap_media_last_error(const ApMediaSource *source);
AP_HEVC_API void ap_media_close(ApMediaSource *source);

/* 原生内嵌字幕探测、文本/ASS 抽取（含 MKV 字体附件）与 PGS/VobSub/DVB 位图流解码。 */
typedef struct ApSubTrackInfo {
    int32_t stream_index;
    int32_t is_bitmap;
    int32_t is_default;
    int32_t is_forced;
    char codec_name[32];
    char language[32];
    char title[128];
} ApSubTrackInfo;

typedef void (*ApSubTrackCallback)(void *opaque, const ApSubTrackInfo *track,
                                   const uint8_t *extradata, int32_t extradata_size);
typedef void (*ApSubFontCallback)(void *opaque, const char *name, const uint8_t *data, int32_t size);
typedef void (*ApSubTextCallback)(void *opaque, int64_t start_us, int64_t end_us,
                                  const uint8_t *utf8, int32_t bytes);

AP_HEVC_API int32_t ap_sub_probe(ApDvdRead read, ApDvdSeek seek, void *opaque,
                                ApSubTrackCallback on_track, ApSubFontCallback on_font, void *cb_opaque);
AP_HEVC_API int32_t ap_sub_extract_text(ApDvdRead read, ApDvdSeek seek, void *opaque,
                                       int32_t stream_index, ApSubTextCallback on_header,
                                       ApSubTextCallback on_event, void *cb_opaque);

typedef struct ApSubBitmapSource ApSubBitmapSource;
AP_HEVC_API int32_t ap_sub_bitmap_open(ApDvdRead read, ApDvdSeek seek, void *opaque,
                                      int32_t stream_index, ApSubBitmapSource **output);
AP_HEVC_API int32_t ap_sub_bitmap_seek(ApSubBitmapSource *source, int64_t target_us);
AP_HEVC_API int32_t ap_sub_bitmap_read(ApSubBitmapSource *source, ApDvdSubtitleSink sink, void *cb_opaque);
AP_HEVC_API int32_t ap_sub_text_read(ApSubBitmapSource *source, ApSubTextCallback on_event, void *cb_opaque);
AP_HEVC_API void ap_sub_bitmap_close(ApSubBitmapSource *source);

/* 仅解码音频流的 FFmpeg 伴随输出源：配合硬件视频解码器播放蓝光 TrueHD/DTS/AC-3/E-AC-3/多声道 LPCM 等系统不支持的音轨。 */
typedef struct ApAudioSource ApAudioSource;
AP_HEVC_API int32_t ap_audio_open(ApDvdRead read, ApDvdSeek seek, void *opaque, int32_t preferred_ordinal,
                                  ApAudioSource **output);
AP_HEVC_API int32_t ap_audio_track_count(const ApAudioSource *source);
AP_HEVC_API int32_t ap_audio_get_track(const ApAudioSource *source, int32_t ordinal, ApMediaAudioTrack *track);
AP_HEVC_API int32_t ap_audio_selected_stream(const ApAudioSource *source);
AP_HEVC_API int32_t ap_audio_select(ApAudioSource *source, int32_t stream_index);
AP_HEVC_API int32_t ap_audio_seek(ApAudioSource *source, int64_t target_us);
AP_HEVC_API int32_t ap_audio_read_pcm(ApAudioSource *source, ApDvdAudio sink, void *cb_opaque);
AP_HEVC_API const char *ap_audio_last_error(const ApAudioSource *source);
AP_HEVC_API void ap_audio_close(ApAudioSource *source);

/* 使用 FFmpeg 探测容器视频轨真实 HDR/杜比视界信令（弥补 Android MediaExtractor 在 M2TS/MKV 丢失 HEVC VUI/DOVI_CONF 的缺陷）。 */
typedef struct ApVideoHdrProbe {
    int32_t has_video;
    int32_t width;
    int32_t height;
    int32_t color_primaries;     /* AVColorPrimaries */
    int32_t color_trc;           /* AVColorTransferCharacteristic */
    int32_t color_space;         /* AVColorSpace */
    int32_t has_hdr10_plus;      /* 1 = 动态 HDR10+ 侧数据 */
    int32_t has_dovi;            /* 1 = 存在 DOVI_CONF 或 IPT_C2 */
    int32_t dovi_profile;
    int32_t dovi_level;
    int32_t dovi_bl_present;
    int32_t dovi_compat_id;
    char codec_name[32];
    int32_t fps_num;
    int32_t fps_den;
    int32_t is_vfr;
    int32_t bit_depth;
    int32_t chroma_subsampling;
    int32_t color_range;
} ApVideoHdrProbe;

AP_HEVC_API int32_t ap_probe_video_hdr(ApDvdRead read, ApDvdSeek seek, void *opaque, ApVideoHdrProbe *out_probe);

/* 硬解容器解复用桥（FFmpeg libavformat 解复用 + Annex-B 打包 + FFmpeg 音频软解 -> Android MediaCodec 硬解 + 原生 HDR SurfaceView）。 */
typedef struct ApDemuxSource ApDemuxSource;
typedef struct ApDemuxInfo {
    int32_t width;
    int32_t height;
    int32_t rotation_degrees;
    int32_t color_primaries;
    int32_t color_trc;
    int32_t color_space;
    int32_t color_range;
    int32_t has_dovi;
    int32_t dovi_profile;
    int32_t dovi_level;
    int32_t dovi_compat_id;
    int32_t has_hdr_static_info;
    uint8_t hdr_static_info[25];
    int32_t csd_size;
    int32_t has_audio;
    int32_t audio_sample_rate;
    int32_t audio_channels;
    int64_t duration_us;
    char video_codec[32];
    char audio_codec[32];
    int32_t fps_num;
    int32_t fps_den;
    int32_t is_vfr;
    int32_t bit_depth;
    int32_t chroma_subsampling;
    int32_t reserved;
} ApDemuxInfo;

typedef struct ApDemuxVideoPacket {
    const uint8_t *data;
    int32_t size;
    int64_t pts_us;
    int32_t is_keyframe;
} ApDemuxVideoPacket;

AP_HEVC_API int32_t ap_demux_open(ApDvdRead read, ApDvdSeek seek, void *opaque, int32_t preferred_audio_ordinal,
                                  ApDemuxSource **output);
AP_HEVC_API int32_t ap_demux_get_info(const ApDemuxSource *source, ApDemuxInfo *info);
AP_HEVC_API int32_t ap_demux_copy_csd(const ApDemuxSource *source, uint8_t *buffer, int32_t capacity);
AP_HEVC_API int32_t ap_demux_get_audio_track_count(const ApDemuxSource *source);
AP_HEVC_API int32_t ap_demux_get_audio_track(const ApDemuxSource *source, int32_t ordinal, ApMediaAudioTrack *track);
AP_HEVC_API int32_t ap_demux_selected_audio(const ApDemuxSource *source);
AP_HEVC_API int32_t ap_demux_select_audio(ApDemuxSource *source, int32_t stream_index);
AP_HEVC_API int32_t ap_demux_bind_audio(ApDemuxSource *source, ApDvdAudio sink, void *opaque);
AP_HEVC_API int32_t ap_demux_read_video_packet(ApDemuxSource *source, ApDemuxVideoPacket *out_packet);
AP_HEVC_API int32_t ap_demux_seek(ApDemuxSource *source, int64_t target_us);
AP_HEVC_API const char *ap_demux_last_error(const ApDemuxSource *source);
AP_HEVC_API void ap_demux_close(ApDemuxSource *source);

/* 持久化快速关键帧缩略图抽取器（支持 MKV/M2TS/MP4/HEVC/Hi10p/HDR10/杜比视界，复用 HDR/DV LUT，单帧 15~35ms）。 */
typedef struct ApThumbSource ApThumbSource;
AP_HEVC_API int32_t ap_thumb_open(ApDvdRead read, ApDvdSeek seek, void *opaque,
                                  int32_t max_width, int32_t max_height, ApThumbSource **output);
/* 向 MPEG-TS / M2TS 缩略图解复用器注入蓝光 CLPI EP-map 粗定位索引，避免二进制探测寻道。 */
AP_HEVC_API int32_t ap_thumb_seed_index(ApThumbSource *source, const int64_t *byte_offsets,
                                        const int64_t *pts_us, int32_t count);
/* 零 I/O 查询目标时间对应的前向最近关键帧时间戳（微秒），供上层按 GOP 键直接命中缓存跳过重复解码。 */
AP_HEVC_API int32_t ap_thumb_peek_keyframe_pts(ApThumbSource *source, int64_t target_us,
                                               int64_t *out_key_pts_us);
AP_HEVC_API int32_t ap_thumb_extract_keyframe(ApThumbSource *source, int64_t target_us,
                                              uint8_t *bgra, int32_t stride, size_t capacity,
                                              int32_t *out_width, int32_t *out_height, int64_t *out_pts_us);
/* 零像素交换直接输出 RGBA8888 缩略图，避免逐像素 R/B 交换开销。 */
AP_HEVC_API int32_t ap_thumb_extract_keyframe_rgba(ApThumbSource *source, int64_t target_us,
                                                   uint8_t *rgba, int32_t stride, size_t capacity,
                                                   int32_t *out_width, int32_t *out_height, int64_t *out_pts_us);
AP_HEVC_API void ap_thumb_close(ApThumbSource *source);

/* 直接 USB Host UVC 采集卡原生解码渲染与 usbdevfs 同步传输辅助（无需第三方 GPL 库）。 */
typedef struct ApUvcRenderer ApUvcRenderer;
/* format_kind: 0 = MJPEG, 1 = YUY2 (YUYV422), 2 = NV12, 3 = UYVY422 */
AP_HEVC_API int32_t ap_uvc_open(int32_t width, int32_t height, int32_t format_kind, ApUvcRenderer **output);
AP_HEVC_API int32_t ap_uvc_set_surface(ApUvcRenderer *renderer, void *env, void *surface);
AP_HEVC_API int32_t ap_uvc_submit_frame(ApUvcRenderer *renderer, const uint8_t *data, int32_t bytes,
                                        int32_t flip_h, int32_t flip_v);
AP_HEVC_API void ap_uvc_close(ApUvcRenderer *renderer);
/* 通过 Android UsbDeviceConnection.FileDescriptor 提交单次 usbdevfs ISO URB 并提取 UVC 负载（剥离 UVC 包头，支持 EOF 标志）。 */
AP_HEVC_API int32_t ap_uvc_iso_read(int32_t usb_fd, int32_t endpoint_addr, int32_t max_packet_size,
                                    int32_t packets_per_urb, uint8_t *out_buf, int32_t out_cap,
                                    int32_t timeout_ms, int32_t *out_flags);

/* ============================================================================
 * 高精度/多声道 PCM 输出协商（S16 / S24_3LE / S32 / F32，1/2/4/5.1/7.1 声道）
 * 及原生 AAudio Exclusive + USB Host UAC1/UAC2 同步音频输出接口。
 * ============================================================================ */
enum ApPcmSampleFormat {
    AP_PCM_S16 = 0,      /* 16-bit 有符号小端交错 */
    AP_PCM_S24_3LE = 1,  /* 24-bit 紧凑有符号小端交错（3 字节/样本） */
    AP_PCM_S32 = 2,      /* 32-bit 有符号小端交错 */
    AP_PCM_F32 = 3       /* 32-bit IEEE 浮点交错 */
};

typedef void (*ApPcmAudio)(void *opaque, const uint8_t *data, int32_t frames,
                           int32_t rate, int32_t channels, int32_t sample_fmt, int64_t pts_us);

/* 配置音频源/解复用器/软解容器的目标输出格式（target_rate/target_channels 传 0 表示保持源参数）。 */
AP_HEVC_API int32_t ap_audio_set_output_format(ApAudioSource *source, int32_t target_rate,
                                               int32_t target_channels, int32_t sample_fmt);
AP_HEVC_API int32_t ap_audio_get_source_format(const ApAudioSource *source, int32_t *out_rate,
                                               int32_t *out_channels, int32_t *out_bits,
                                               int64_t *out_duration_us);
AP_HEVC_API int32_t ap_audio_read_pcm_ex(ApAudioSource *source, ApPcmAudio sink, void *cb_opaque);

AP_HEVC_API int32_t ap_demux_set_output_format(ApDemuxSource *source, int32_t target_rate,
                                               int32_t target_channels, int32_t sample_fmt);
AP_HEVC_API int32_t ap_demux_bind_audio_ex(ApDemuxSource *source, ApPcmAudio sink, void *opaque);

AP_HEVC_API int32_t ap_media_set_output_format(ApMediaSource *source, int32_t target_rate,
                                               int32_t target_channels, int32_t sample_fmt);
AP_HEVC_API int32_t ap_media_bind_audio_ex(ApMediaSource *source, ApPcmAudio sink, void *opaque);

/* DVD AC-3 多声道输出上限（0 或 2 = 立体声下混；6 = 允许 5.1 透传）。 */
AP_HEVC_API int32_t ap_dvd_set_output_channels(ApDvdSource *source, int32_t max_channels);

/* 原生 AAudio 独占/低延迟流（运行时 dlopen libaaudio.so，API 26–36 零新增链接依赖）。 */
typedef struct ApAAudioStream ApAAudioStream;
typedef struct ApAAudioInfo {
    int32_t actual_rate;
    int32_t actual_channels;
    int32_t actual_sample_fmt;
    int32_t actual_exclusive;
    int32_t is_mmap;
    int32_t frames_per_burst;
    int32_t hw_rate;
    int32_t hw_channels;
    int32_t hw_sample_fmt;
    int32_t disconnected;
    int32_t xrun_count;
} ApAAudioInfo;

AP_HEVC_API int32_t ap_aaudio_is_available(void);
AP_HEVC_API int32_t ap_aaudio_open(int32_t device_id, int32_t sample_rate, int32_t channels,
                                   int32_t sample_fmt, int32_t exclusive, int32_t low_latency,
                                   ApAAudioStream **output);
AP_HEVC_API int32_t ap_aaudio_get_info(const ApAAudioStream *stream, ApAAudioInfo *info);
AP_HEVC_API int32_t ap_aaudio_start(ApAAudioStream *stream);
AP_HEVC_API int32_t ap_aaudio_pause(ApAAudioStream *stream);
AP_HEVC_API int32_t ap_aaudio_flush(ApAAudioStream *stream);
AP_HEVC_API int32_t ap_aaudio_write(ApAAudioStream *stream, const uint8_t *data,
                                    int32_t frames, int32_t timeout_ms);
AP_HEVC_API void ap_aaudio_set_gain(ApAAudioStream *stream, float gain);
AP_HEVC_API int32_t ap_aaudio_get_played_frames(const ApAAudioStream *stream,
                                                int64_t *out_frames, int64_t *out_latency_us);
AP_HEVC_API void ap_aaudio_close(ApAAudioStream *stream);

/* 原生 USB Host UAC 1.0 / UAC 2.0 同步等时音频流（直接驱动 usbdevfs 8-URB 环）。 */
typedef struct ApUsbUacStream ApUsbUacStream;
typedef struct ApUsbUacConfig {
    int32_t usb_fd;
    int32_t interface_num;
    int32_t alt_setting;
    int32_t out_endpoint;
    int32_t feedback_endpoint;
    int32_t max_packet_size;
    int32_t is_high_speed;
    int32_t b_interval;
    int32_t sample_rate;
    int32_t channels;
    int32_t sample_fmt;
    int32_t subframe_bytes;
} ApUsbUacConfig;

AP_HEVC_API int32_t ap_usb_uac_set_interface(int32_t usb_fd, int32_t interface_num, int32_t alt_setting);
AP_HEVC_API int32_t ap_usb_uac_open(const ApUsbUacConfig *cfg, ApUsbUacStream **output);
AP_HEVC_API int32_t ap_usb_uac_write(ApUsbUacStream *stream, const uint8_t *data,
                                     int32_t frames, int32_t timeout_ms);
AP_HEVC_API void ap_usb_uac_set_paused(ApUsbUacStream *stream, int32_t paused);
AP_HEVC_API void ap_usb_uac_flush(ApUsbUacStream *stream);
AP_HEVC_API void ap_usb_uac_set_gain(ApUsbUacStream *stream, float gain);
AP_HEVC_API int32_t ap_usb_uac_get_status(const ApUsbUacStream *stream, int64_t *out_played_frames,
                                          int64_t *out_latency_us, int32_t *out_disconnected);
AP_HEVC_API void ap_usb_uac_close(ApUsbUacStream *stream);

#if defined(__cplusplus)
}
#endif
#endif
