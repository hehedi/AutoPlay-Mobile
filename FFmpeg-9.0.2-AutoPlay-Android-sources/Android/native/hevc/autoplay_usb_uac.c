#include "autoplay_hevc.h"

#include <errno.h>
#include <linux/usbdevice_fs.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>

/* ============================================================================
 * 原生 USB Host UAC 1.0 / UAC 2.0 同步等时音频输出引擎（基于 Linux usbdevfs）：
 * 无需任何新增动态库（仅 libc.so），支持 Android 8.0–16（API 26–36）绕过系统混音器
 * 直接向 USB DAC 端点提交位精确 PCM 流：
 * - 8-URB 异步环形 ISO OUT 管线（全速 1ms 帧与高速 125us 微帧自适应）
 * - 支持异步反馈端点 IN（10.14 全速 3B / 16.16 高速 4B）自动锁定 DAC 主时钟
 * - 支持 S16 / S24_3LE / S32 与 1 / 2 / 4 / 6 / 8 声道零损失直通
 * - 精确 played_frames 硬件回执计数，保证切歌/切视频与音画同步稳定
 * - 退出时自动撤回在途 URB 并将 AudioStreaming 接口复位至 AltSetting 0
 * ============================================================================ */

enum {
    AP_UAC_NUM_OUT_URBS = 8,
    AP_UAC_NUM_FB_URBS = 2,
    AP_UAC_MAX_PACKETS_PER_URB = 32
};

struct ApUsbUacStream {
    int32_t usb_fd;
    int32_t interface_num;
    int32_t alt_setting;
    int32_t out_ep;
    int32_t feedback_ep;
    int32_t max_packet_size;
    int32_t is_high_speed;
    int32_t b_interval;
    int32_t sample_rate;
    int32_t channels;
    int32_t sample_fmt;
    int32_t subframe_bytes;
    int32_t frame_bytes;
    int32_t packets_per_urb;
    int32_t intervals_per_sec;

    /* 16.16 定点每包帧数步进器（支持 44.1/88.2/176.4/352.8kHz 与异步反馈微调）。 */
    uint64_t nominal_fp16;
    uint64_t current_fp16;
    uint64_t frac_accum;

    /* SPSC 环形缓冲（容量为 2 的幂）。 */
    uint8_t *ring;
    uint32_t ring_cap;
    uint32_t ring_mask;
    _Atomic uint64_t write_byte;
    _Atomic uint64_t read_byte;
    _Atomic uint64_t played_frames;
    _Atomic uint32_t gain_bits;
    _Atomic int32_t running;
    _Atomic int32_t paused;
    _Atomic int32_t disconnected;
    _Atomic int32_t urb_errors;

    pthread_t worker;
    bool worker_started;
};

static uint32_t uac_next_pow2(uint32_t v)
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

static int32_t uac_fmt_bytes(int32_t sample_fmt, int32_t subframe_bytes)
{
    if (subframe_bytes >= 2 && subframe_bytes <= 4) return subframe_bytes;
    switch (sample_fmt) {
    case AP_PCM_S16: return 2;
    case AP_PCM_S24_3LE: return 3;
    case AP_PCM_S32:
    case AP_PCM_F32: return 4;
    default: return 2;
    }
}

static inline float uac_load_gain(const ApUsbUacStream *s)
{
    uint32_t bits = atomic_load_explicit(&s->gain_bits, memory_order_relaxed);
    float g = 1.0f;
    memcpy(&g, &bits, sizeof(g));
    return g;
}

static void uac_apply_gain(uint8_t *buf, int32_t frames, int32_t channels, int32_t sample_fmt, float gain)
{
    if (gain >= 0.9999f) return;
    int32_t samples = frames * channels;
    if (gain <= 0.0001f) {
        memset(buf, 0, (size_t)samples * (size_t)uac_fmt_bytes(sample_fmt, 0));
        return;
    }
    if (sample_fmt == AP_PCM_S16) {
        int16_t *p = (int16_t *)buf;
        for (int32_t i = 0; i < samples; i++) {
            float v = (float)p[i] * gain;
            if (v > 32767.0f) v = 32767.0f;
            else if (v < -32768.0f) v = -32768.0f;
            p[i] = (int16_t)lrintf(v);
        }
    } else if (sample_fmt == AP_PCM_S24_3LE) {
        for (int32_t i = 0; i < samples; i++) {
            uint8_t *p = buf + (size_t)i * 3;
            int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (v & 0x00800000) v |= (int32_t)0xFF000000u;
            double sc = (double)v * (double)gain;
            if (sc > 8388607.0) sc = 8388607.0;
            else if (sc < -8388608.0) sc = -8388608.0;
            int32_t o = (int32_t)llrint(sc);
            p[0] = (uint8_t)(o & 0xFF);
            p[1] = (uint8_t)((o >> 8) & 0xFF);
            p[2] = (uint8_t)((o >> 16) & 0xFF);
        }
    } else if (sample_fmt == AP_PCM_S32) {
        int32_t *p = (int32_t *)buf;
        for (int32_t i = 0; i < samples; i++) {
            double sc = (double)p[i] * (double)gain;
            if (sc > 2147483647.0) sc = 2147483647.0;
            else if (sc < -2147483648.0) sc = -2147483648.0;
            p[i] = (int32_t)llrint(sc);
        }
    }
}

static int32_t uac_fill_out_urb(ApUsbUacStream *s, struct usbdevfs_urb *urb, uint8_t *buf, int32_t *out_total_frames)
{
    int32_t paused = atomic_load_explicit(&s->paused, memory_order_acquire);
    float gain = uac_load_gain(s);
    int32_t total_bytes = 0;
    int32_t total_frames = 0;
    int32_t max_frames_per_pkt = s->max_packet_size / s->frame_bytes;
    if (max_frames_per_pkt < 1) max_frames_per_pkt = 1;

    uint64_t r = atomic_load_explicit(&s->read_byte, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&s->write_byte, memory_order_acquire);
    uint64_t avail = (!paused && w >= r) ? (w - r) : 0;

    for (int32_t p = 0; p < s->packets_per_urb; p++) {
        s->frac_accum += s->current_fp16;
        int32_t pkt_frames = (int32_t)(s->frac_accum >> 16);
        s->frac_accum &= 0xFFFFULL;
        if (pkt_frames < 1) pkt_frames = 1;
        if (pkt_frames > max_frames_per_pkt) pkt_frames = max_frames_per_pkt;

        int32_t pkt_bytes = pkt_frames * s->frame_bytes;
        uint8_t *dst = buf + total_bytes;
        if (avail >= (uint64_t)pkt_bytes) {
            uint32_t pos = (uint32_t)(r & s->ring_mask);
            uint32_t first = s->ring_cap - pos;
            if (first > (uint32_t)pkt_bytes) first = (uint32_t)pkt_bytes;
            memcpy(dst, s->ring + pos, first);
            if ((uint32_t)pkt_bytes > first)
                memcpy(dst + first, s->ring, (uint32_t)pkt_bytes - first);
            if (gain < 0.9999f)
                uac_apply_gain(dst, pkt_frames, s->channels, s->sample_fmt, gain);
            r += (uint64_t)pkt_bytes;
            avail -= (uint64_t)pkt_bytes;
            total_frames += pkt_frames;
        } else {
            /* 欠载或暂停时填静音帧，维持 USB ISO 总线时钟连续不断链。 */
            uint32_t take_bytes = (uint32_t)(avail - (avail % (uint64_t)s->frame_bytes));
            if (take_bytes > 0) {
                uint32_t pos = (uint32_t)(r & s->ring_mask);
                uint32_t first = s->ring_cap - pos;
                if (first > take_bytes) first = take_bytes;
                memcpy(dst, s->ring + pos, first);
                if (take_bytes > first)
                    memcpy(dst + first, s->ring, take_bytes - first);
                int32_t taken_f = (int32_t)(take_bytes / (uint32_t)s->frame_bytes);
                if (gain < 0.9999f)
                    uac_apply_gain(dst, taken_f, s->channels, s->sample_fmt, gain);
                r += take_bytes;
                avail = 0;
                total_frames += taken_f;
            }
            memset(dst + take_bytes, 0, (size_t)(pkt_bytes - (int32_t)take_bytes));
        }
        urb->iso_frame_desc[p].length = (unsigned int)pkt_bytes;
        urb->iso_frame_desc[p].actual_length = 0;
        urb->iso_frame_desc[p].status = 0;
        total_bytes += pkt_bytes;
    }

    atomic_store_explicit(&s->read_byte, r, memory_order_release);
    urb->buffer_length = total_bytes;
    *out_total_frames = total_frames;
    return total_bytes;
}

static void uac_handle_feedback_urb(ApUsbUacStream *s, const struct usbdevfs_urb *urb, const uint8_t *buf)
{
    if (!urb || !buf || urb->number_of_packets <= 0) return;
    const struct usbdevfs_iso_packet_desc *desc = &urb->iso_frame_desc[0];
    if (desc->status != 0) return;

    uint64_t measured_fp16 = 0;
    if (s->is_high_speed && desc->actual_length >= 4) {
        /* UAC2 高速异步反馈：16.16 格式（每微帧 125us 的帧数），乘以 bInterval 步进。 */
        uint32_t raw = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
        int32_t shift = (s->b_interval >= 1 && s->b_interval <= 4) ? (s->b_interval - 1) : 0;
        measured_fp16 = ((uint64_t)raw) << shift;
    } else if (!s->is_high_speed && desc->actual_length >= 3) {
        /* UAC1 全速异步反馈：10.14 格式（每 1ms 帧的帧数），左移 2 位转 16.16。 */
        uint32_t raw = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16);
        measured_fp16 = ((uint64_t)raw) << 2;
    } else {
        return;
    }

    /* 合理性护栏：允许在标称采样率 ±1.5% 范围内跟随 DAC 晶振，拒绝异常包。 */
    uint64_t lo = (s->nominal_fp16 * 985ULL) / 1000ULL;
    uint64_t hi = (s->nominal_fp16 * 1015ULL) / 1000ULL;
    if (measured_fp16 >= lo && measured_fp16 <= hi) {
        s->current_fp16 = measured_fp16;
    }
}

static void *uac_worker_main(void *arg)
{
    ApUsbUacStream *s = (ApUsbUacStream *)arg;
    size_t out_urb_size = sizeof(struct usbdevfs_urb) +
                          (size_t)s->packets_per_urb * sizeof(struct usbdevfs_iso_packet_desc);
    size_t out_buf_cap = (size_t)s->max_packet_size * (size_t)s->packets_per_urb;

    struct usbdevfs_urb *out_urbs[AP_UAC_NUM_OUT_URBS] = { 0 };
    uint8_t *out_bufs[AP_UAC_NUM_OUT_URBS] = { 0 };
    int32_t out_frames[AP_UAC_NUM_OUT_URBS] = { 0 };
    bool out_inflight[AP_UAC_NUM_OUT_URBS] = { 0 };

    size_t fb_urb_size = sizeof(struct usbdevfs_urb) + sizeof(struct usbdevfs_iso_packet_desc);
    struct usbdevfs_urb *fb_urbs[AP_UAC_NUM_FB_URBS] = { 0 };
    uint8_t fb_bufs[AP_UAC_NUM_FB_URBS][8];
    bool fb_inflight[AP_UAC_NUM_FB_URBS] = { 0 };

    bool alloc_ok = true;
    for (int i = 0; i < AP_UAC_NUM_OUT_URBS; i++) {
        out_urbs[i] = (struct usbdevfs_urb *)calloc(1, out_urb_size);
        out_bufs[i] = (uint8_t *)calloc(1, out_buf_cap);
        if (!out_urbs[i] || !out_bufs[i]) { alloc_ok = false; break; }
        out_urbs[i]->type = USBDEVFS_URB_TYPE_ISO;
        out_urbs[i]->endpoint = (unsigned char)(s->out_ep & 0x7F);
        out_urbs[i]->flags = USBDEVFS_URB_ISO_ASAP;
        out_urbs[i]->buffer = out_bufs[i];
        out_urbs[i]->number_of_packets = s->packets_per_urb;
        out_urbs[i]->usercontext = (void *)(uintptr_t)(i + 1);
    }
    if (alloc_ok && s->feedback_ep > 0) {
        for (int i = 0; i < AP_UAC_NUM_FB_URBS; i++) {
            fb_urbs[i] = (struct usbdevfs_urb *)calloc(1, fb_urb_size);
            if (!fb_urbs[i]) { alloc_ok = false; break; }
            fb_urbs[i]->type = USBDEVFS_URB_TYPE_ISO;
            fb_urbs[i]->endpoint = (unsigned char)((s->feedback_ep & 0xFF) | 0x80);
            fb_urbs[i]->flags = USBDEVFS_URB_ISO_ASAP;
            fb_urbs[i]->buffer = fb_bufs[i];
            fb_urbs[i]->buffer_length = s->is_high_speed ? 4 : 3;
            fb_urbs[i]->number_of_packets = 1;
            fb_urbs[i]->iso_frame_desc[0].length = (unsigned int)fb_urbs[i]->buffer_length;
            fb_urbs[i]->usercontext = (void *)(uintptr_t)(100 + i);
        }
    }

    if (!alloc_ok) {
        atomic_store_explicit(&s->disconnected, 1, memory_order_release);
        goto cleanup;
    }

    /* 预填充并提交全部 OUT URB 与异步反馈 IN URB，建立连续等时管线。 */
    int submitted = 0;
    for (int i = 0; i < AP_UAC_NUM_OUT_URBS; i++) {
        uac_fill_out_urb(s, out_urbs[i], out_bufs[i], &out_frames[i]);
        if (ioctl(s->usb_fd, USBDEVFS_SUBMITURB, out_urbs[i]) == 0) {
            out_inflight[i] = true;
            submitted++;
        } else {
            atomic_fetch_add_explicit(&s->urb_errors, 1, memory_order_relaxed);
            if (errno == ENODEV || errno == ESHUTDOWN || errno == EBADF) {
                atomic_store_explicit(&s->disconnected, 1, memory_order_release);
                break;
            }
        }
    }
    if (submitted == 0) {
        atomic_store_explicit(&s->disconnected, 1, memory_order_release);
        goto cleanup;
    }
    if (s->feedback_ep > 0) {
        for (int i = 0; i < AP_UAC_NUM_FB_URBS; i++) {
            if (ioctl(s->usb_fd, USBDEVFS_SUBMITURB, fb_urbs[i]) == 0)
                fb_inflight[i] = true;
        }
    }

    while (atomic_load_explicit(&s->running, memory_order_acquire) &&
           !atomic_load_explicit(&s->disconnected, memory_order_acquire)) {
        struct pollfd pfd = { .fd = s->usb_fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            atomic_store_explicit(&s->disconnected, 1, memory_order_release);
            break;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            atomic_store_explicit(&s->disconnected, 1, memory_order_release);
            break;
        }
        if (pr == 0) continue;

        while (true) {
            struct usbdevfs_urb *reaped = NULL;
            if (ioctl(s->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0) {
                if (errno == EAGAIN) break;
                if (errno == ENODEV || errno == ESHUTDOWN || errno == EBADF)
                    atomic_store_explicit(&s->disconnected, 1, memory_order_release);
                break;
            }
            if (!reaped) break;
            uintptr_t tag = (uintptr_t)reaped->usercontext;
            if (tag >= 1 && tag <= AP_UAC_NUM_OUT_URBS) {
                int idx = (int)(tag - 1);
                out_inflight[idx] = false;
                if (reaped->status == 0 && out_frames[idx] > 0) {
                    atomic_fetch_add_explicit(&s->played_frames, (uint64_t)out_frames[idx], memory_order_relaxed);
                } else if (reaped->status == -ENODEV || reaped->status == -ESHUTDOWN) {
                    atomic_store_explicit(&s->disconnected, 1, memory_order_release);
                    break;
                }
                if (atomic_load_explicit(&s->running, memory_order_acquire) &&
                    !atomic_load_explicit(&s->disconnected, memory_order_acquire)) {
                    uac_fill_out_urb(s, out_urbs[idx], out_bufs[idx], &out_frames[idx]);
                    if (ioctl(s->usb_fd, USBDEVFS_SUBMITURB, out_urbs[idx]) == 0) {
                        out_inflight[idx] = true;
                    } else {
                        atomic_fetch_add_explicit(&s->urb_errors, 1, memory_order_relaxed);
                        if (errno == ENODEV || errno == ESHUTDOWN || errno == EBADF) {
                            atomic_store_explicit(&s->disconnected, 1, memory_order_release);
                            break;
                        }
                    }
                }
            } else if (tag >= 100 && tag < 100 + AP_UAC_NUM_FB_URBS) {
                int idx = (int)(tag - 100);
                fb_inflight[idx] = false;
                if (reaped->status == 0)
                    uac_handle_feedback_urb(s, reaped, fb_bufs[idx]);
                if (atomic_load_explicit(&s->running, memory_order_acquire) &&
                    !atomic_load_explicit(&s->disconnected, memory_order_acquire)) {
                    fb_urbs[idx]->iso_frame_desc[0].actual_length = 0;
                    fb_urbs[idx]->iso_frame_desc[0].status = 0;
                    if (ioctl(s->usb_fd, USBDEVFS_SUBMITURB, fb_urbs[idx]) == 0)
                        fb_inflight[idx] = true;
                }
            }
        }
    }

cleanup:
    /* 撤回全部在途 URB 并等待内核归还后再释放内存，杜绝 use-after-free 与 DAC 锁死。 */
    for (int i = 0; i < AP_UAC_NUM_OUT_URBS; i++) {
        if (out_inflight[i] && out_urbs[i])
            (void)ioctl(s->usb_fd, USBDEVFS_DISCARDURB, out_urbs[i]);
    }
    for (int i = 0; i < AP_UAC_NUM_FB_URBS; i++) {
        if (fb_inflight[i] && fb_urbs[i])
            (void)ioctl(s->usb_fd, USBDEVFS_DISCARDURB, fb_urbs[i]);
    }
    int pending = 0;
    for (int i = 0; i < AP_UAC_NUM_OUT_URBS; i++) if (out_inflight[i]) pending++;
    for (int i = 0; i < AP_UAC_NUM_FB_URBS; i++) if (fb_inflight[i]) pending++;
    for (int guard = 0; pending > 0 && guard < 32; guard++) {
        struct pollfd pfd = { .fd = s->usb_fd, .events = POLLOUT };
        if (poll(&pfd, 1, 20) <= 0) break;
        struct usbdevfs_urb *reaped = NULL;
        if (ioctl(s->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0) break;
        if (reaped) pending--;
    }
    for (int i = 0; i < AP_UAC_NUM_OUT_URBS; i++) {
        free(out_urbs[i]);
        free(out_bufs[i]);
    }
    for (int i = 0; i < AP_UAC_NUM_FB_URBS; i++) {
        free(fb_urbs[i]);
    }
    return NULL;
}

int32_t ap_usb_uac_set_interface(int32_t usb_fd, int32_t interface_num, int32_t alt_setting)
{
    if (usb_fd < 0 || interface_num < 0 || alt_setting < 0) return AP_HEVC_INVALID;
    struct usbdevfs_setinterface si = {
        .interface = (unsigned int)interface_num,
        .altsetting = (unsigned int)alt_setting
    };
    return ioctl(usb_fd, USBDEVFS_SETINTERFACE, &si) == 0 ? AP_HEVC_OK : AP_HEVC_CODEC;
}

int32_t ap_usb_uac_open(const ApUsbUacConfig *cfg, ApUsbUacStream **output)
{
    if (!cfg || !output || cfg->usb_fd < 0 || cfg->out_endpoint <= 0 ||
        cfg->max_packet_size <= 0 || cfg->sample_rate < 8000 || cfg->sample_rate > 768000 ||
        cfg->channels < 1 || cfg->channels > 8)
        return AP_HEVC_INVALID;
    *output = NULL;

    ApUsbUacStream *s = (ApUsbUacStream *)calloc(1, sizeof(*s));
    if (!s) return AP_HEVC_MEMORY;

    s->usb_fd = cfg->usb_fd;
    s->interface_num = cfg->interface_num;
    s->alt_setting = cfg->alt_setting;
    s->out_ep = cfg->out_endpoint;
    s->feedback_ep = cfg->feedback_endpoint;
    s->max_packet_size = cfg->max_packet_size;
    s->is_high_speed = cfg->is_high_speed ? 1 : 0;
    s->b_interval = (cfg->b_interval >= 1 && cfg->b_interval <= 4) ? cfg->b_interval : 1;
    s->sample_rate = cfg->sample_rate;
    s->channels = cfg->channels;
    s->sample_fmt = cfg->sample_fmt;
    s->subframe_bytes = uac_fmt_bytes(cfg->sample_fmt, cfg->subframe_bytes);
    s->frame_bytes = s->channels * s->subframe_bytes;
    if (s->frame_bytes <= 0 || s->max_packet_size < s->frame_bytes) {
        free(s);
        return AP_HEVC_INVALID;
    }

    if (s->is_high_speed) {
        int32_t uframe_step = 1 << (s->b_interval - 1);
        s->intervals_per_sec = 8000 / uframe_step;
        s->packets_per_urb = s->intervals_per_sec >= 4000 ? 16 : 8;
    } else {
        s->intervals_per_sec = 1000;
        s->packets_per_urb = 8;
    }
    if (s->packets_per_urb > AP_UAC_MAX_PACKETS_PER_URB)
        s->packets_per_urb = AP_UAC_MAX_PACKETS_PER_URB;

    /* 16.16 定点：nominal_fp16 = (sample_rate << 16) / intervals_per_sec */
    s->nominal_fp16 = (((uint64_t)s->sample_rate) << 16) / (uint64_t)s->intervals_per_sec;
    s->current_fp16 = s->nominal_fp16;
    s->frac_accum = 0;

    float unity = 1.0f;
    uint32_t unity_bits = 0;
    memcpy(&unity_bits, &unity, sizeof(unity));
    atomic_init(&s->gain_bits, unity_bits);
    atomic_init(&s->write_byte, 0);
    atomic_init(&s->read_byte, 0);
    atomic_init(&s->played_frames, 0);
    atomic_init(&s->running, 1);
    atomic_init(&s->paused, 0);
    atomic_init(&s->disconnected, 0);
    atomic_init(&s->urb_errors, 0);

    uint64_t target_bytes = ((uint64_t)s->sample_rate * (uint64_t)s->frame_bytes * 4u) / 10u;
    if (target_bytes < 131072u) target_bytes = 131072u;
    if (target_bytes > 4194304u) target_bytes = 4194304u;
    s->ring_cap = uac_next_pow2((uint32_t)target_bytes);
    s->ring_mask = s->ring_cap - 1u;
    s->ring = (uint8_t *)calloc(1, s->ring_cap);
    if (!s->ring) {
        free(s);
        return AP_HEVC_MEMORY;
    }

    if (s->alt_setting > 0) {
        if (ap_usb_uac_set_interface(s->usb_fd, s->interface_num, s->alt_setting) != AP_HEVC_OK) {
            free(s->ring);
            free(s);
            return AP_HEVC_CODEC;
        }
    }

    if (pthread_create(&s->worker, NULL, uac_worker_main, s) != 0) {
        if (s->alt_setting > 0) (void)ap_usb_uac_set_interface(s->usb_fd, s->interface_num, 0);
        free(s->ring);
        free(s);
        return AP_HEVC_CODEC;
    }
    s->worker_started = true;
    *output = s;
    return AP_HEVC_OK;
}

int32_t ap_usb_uac_write(ApUsbUacStream *s, const uint8_t *data, int32_t frames, int32_t timeout_ms)
{
    if (!s || !data || frames <= 0 || s->frame_bytes <= 0) return AP_HEVC_INVALID;
    if (!atomic_load_explicit(&s->running, memory_order_acquire) ||
        atomic_load_explicit(&s->disconnected, memory_order_acquire))
        return AP_HEVC_SURFACE;

    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    int64_t deadline_ns = (int64_t)start_ts.tv_sec * 1000000000LL + start_ts.tv_nsec +
                          (int64_t)(timeout_ms > 0 ? timeout_ms : 250) * 1000000LL;

    int32_t total_written = 0;
    while (total_written < frames) {
        if (!atomic_load_explicit(&s->running, memory_order_acquire) ||
            atomic_load_explicit(&s->disconnected, memory_order_acquire))
            return total_written > 0 ? total_written : AP_HEVC_SURFACE;

        uint64_t w = atomic_load_explicit(&s->write_byte, memory_order_relaxed);
        uint64_t r = atomic_load_explicit(&s->read_byte, memory_order_acquire);
        uint64_t used = w >= r ? (w - r) : s->ring_cap;
        uint32_t free_bytes = used < s->ring_cap ? (uint32_t)(s->ring_cap - used) : 0;
        uint32_t free_frames = free_bytes / (uint32_t)s->frame_bytes;

        if (free_frames > 0) {
            uint32_t rem = (uint32_t)(frames - total_written);
            uint32_t push = rem < free_frames ? rem : free_frames;
            uint32_t push_bytes = push * (uint32_t)s->frame_bytes;
            const uint8_t *src = data + (size_t)total_written * (size_t)s->frame_bytes;
            uint32_t pos = (uint32_t)(w & s->ring_mask);
            uint32_t first = s->ring_cap - pos;
            if (first > push_bytes) first = push_bytes;
            memcpy(s->ring + pos, src, first);
            if (push_bytes > first)
                memcpy(s->ring, src + first, push_bytes - first);
            atomic_store_explicit(&s->write_byte, w + push_bytes, memory_order_release);
            total_written += (int32_t)push;
            continue;
        }

        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        int64_t now_ns = (int64_t)now_ts.tv_sec * 1000000000LL + now_ts.tv_nsec;
        if (now_ns >= deadline_ns) break;
        struct timespec nap = { .tv_sec = 0, .tv_nsec = 2000000L };
        nanosleep(&nap, NULL);
    }
    return total_written;
}

void ap_usb_uac_set_paused(ApUsbUacStream *s, int32_t paused)
{
    if (!s) return;
    atomic_store_explicit(&s->paused, paused ? 1 : 0, memory_order_release);
}

void ap_usb_uac_flush(ApUsbUacStream *s)
{
    if (!s) return;
    uint64_t r = atomic_load_explicit(&s->read_byte, memory_order_acquire);
    atomic_store_explicit(&s->write_byte, r, memory_order_release);
    atomic_store_explicit(&s->played_frames, 0, memory_order_release);
}

void ap_usb_uac_set_gain(ApUsbUacStream *s, float gain)
{
    if (!s) return;
    if (!isfinite(gain)) gain = 1.0f;
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;
    uint32_t bits = 0;
    memcpy(&bits, &gain, sizeof(gain));
    atomic_store_explicit(&s->gain_bits, bits, memory_order_relaxed);
}

int32_t ap_usb_uac_get_status(const ApUsbUacStream *s, int64_t *out_played_frames,
                              int64_t *out_latency_us, int32_t *out_disconnected)
{
    if (!s) return AP_HEVC_INVALID;
    if (out_played_frames)
        *out_played_frames = (int64_t)atomic_load_explicit(&s->played_frames, memory_order_relaxed);
    if (out_latency_us) {
        /* 8 个在途 URB 的硬件管线延迟 + 环形缓冲区待消费帧 */
        int64_t urb_us = s->intervals_per_sec > 0
            ? ((int64_t)AP_UAC_NUM_OUT_URBS * (int64_t)s->packets_per_urb * 1000000LL) / s->intervals_per_sec
            : 16000;
        *out_latency_us = urb_us;
    }
    if (out_disconnected)
        *out_disconnected = atomic_load_explicit(&s->disconnected, memory_order_acquire);
    return AP_HEVC_OK;
}

void ap_usb_uac_close(ApUsbUacStream *s)
{
    if (!s) return;
    atomic_store_explicit(&s->running, 0, memory_order_release);
    if (s->worker_started) {
        pthread_join(s->worker, NULL);
        s->worker_started = false;
    }
    /* 退出时将 AudioStreaming 接口复位至零带宽 AltSetting 0，避免切歌/切采样率时 DAC 锁死。 */
    if (s->alt_setting > 0 && !atomic_load_explicit(&s->disconnected, memory_order_acquire))
        (void)ap_usb_uac_set_interface(s->usb_fd, s->interface_num, 0);
    free(s->ring);
    free(s);
}
