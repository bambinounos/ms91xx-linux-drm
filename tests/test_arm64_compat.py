#!/usr/bin/env python3
"""Regression test suite for ARM64 / NVIDIA PRIME / VMALLOC USB chunking &
partial FB_DAMAGE_CLIPS performance optimizations.

Validates:
1. msdisp_sg_table_has_valid_pages() rejects NULL-page scatterlists (e.g.
   NVIDIA CDMM CoherentGPUMemoryMode="driver" or PFN-only vidmem) without
   dereferencing NULL struct page*, and accepts valid page-backed sg_tables.
2. usb_hal_update_frame_damage(..., is_iomem=true) promotes the initial frame
   to a full copy, and on subsequent partial FB_DAMAGE_CLIPS updates copies
   ONLY the damaged sub-rectangle via memcpy_fromio() (e.g. 12.8 KB instead of
   8.29 MB on 1920x1080) without touching surrounding pixels.
3. Disjoint partial FB_DAMAGE_CLIPS updates interleaved with software cursor
   overlays cleanly restore old_cursor_buf without leaving ghost cursor trails,
   and horizontal L1-cache-friendly usb_hal_update_change_rects() detects exact
   change bounds.
4. usb_hal_image_to_yuv() L1-cached row-staged (yuv_row_buf) converter
   produces bit-for-bit identical YUV422 output compared to the reference
   byte-by-byte encoder.
5. usb_hal_send_bulk_chunks() splits USB_HAL_BUF_TYPE_VMALLOC transfers into
   64 KiB bulk URBs via chunk_buf (avoiding -110/ETIMEDOUT chip stalls when
   CmaTotal==0 or MAX_PAGE_ORDER==10) and aborts cleanly on short transfers.

Run with: python3 tests/test_arm64_compat.py
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GEM_SRC = ROOT / 'drm' / 'msdisp_drm_gem.c'
HAL_IF_SRC = ROOT / 'usb_hal' / 'usb_hal_interface.c'
HAL_TH_SRC = ROOT / 'usb_hal' / 'usb_hal_thread.c'
EVENT_HDR = ROOT / 'usb_hal' / 'usb_hal_event.h'


def extract_func(text: str, start_marker: str, end_marker: str) -> str:
    start = text.index(start_marker)
    end = text.index(end_marker, start)
    return text[start:end]


def main():
    gem_text = GEM_SRC.read_text()
    if_text = HAL_IF_SRC.read_text()
    th_text = HAL_TH_SRC.read_text()
    ev_hdr = EVENT_HDR.read_text()

    sg_valid_fn = extract_func(
        gem_text,
        'static bool msdisp_sg_table_has_valid_pages(',
        '\nuint32_t msdisp_drm_gem_object_handle_lookup(',
    )
    update_frame_fns = extract_func(
        if_text,
        'int usb_hal_update_frame(',
        '\nbool usb_hal_find_valid_pixman(',
    )
    draw_cursor_fn = extract_func(
        th_text,
        'static int usb_hal_dev_draw_cursor(',
        '\nstatic void usb_hal_image_to_yuv(',
    )
    yuv_fn = extract_func(
        th_text,
        'static void usb_hal_image_to_yuv(',
        '\nstatic void usb_hal_package_block(',
    )
    rect_fns = extract_func(
        th_text,
        'static bool usb_hal_compare_line(',
        '\nstatic int usb_hal_dev_send_frame(',
    )
    bulk_chunks_fn = extract_func(
        th_text,
        'static int usb_hal_send_bulk_chunks(',
        '\nstatic int usb_hal_dev_draw_cursor(',
    )

    harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef uint32_t __le32;
typedef uint64_t dma_addr_t;
typedef int64_t ktime_t;

#define EINVAL 22
#define EPERM 1
#define EBUSY 16
#define EIO 5
#define ENOMEM 12
#define ETIMEDOUT 110

#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define CHAR_RANGE(a) ((a) < 0 ? 0 : ((a) > 255 ? 255 : (a)))

/* Host-endian agnostic little-endian 32-bit packing for user-space test. */
static inline __le32 cpu_to_le32(u32 val)
{
    __le32 out;
    u8 bytes[4];
    bytes[0] = (u8)(val & 0xffu);
    bytes[1] = (u8)((val >> 8) & 0xffu);
    bytes[2] = (u8)((val >> 16) & 0xffu);
    bytes[3] = (u8)((val >> 24) & 0xffu);
    memcpy(&out, bytes, 4);
    return out;
}

/* Mock scatterlist & sg_table for PRIME page validation tests. */
struct page { int dummy; };
struct scatterlist {
    struct page *page;
    unsigned int length;
};
struct sg_table {
    struct scatterlist *sgl;
    unsigned int nents;
    unsigned int orig_nents;
};

#define sg_page(s) ((s)->page)
#define for_each_sg(sgl, sg, nr, _i) \
    for ((_i) = 0, (sg) = (sgl); (_i) < (nr); (_i)++, (sg)++)

SG_VALID_FN

/* Instrumented memcpy_fromio mock to verify ARM64 __iomem isolation. */
#define MSDISP_TEST_HAS_MEMCPY_FROMIO 1
#define __iomem

static size_t g_memcpy_fromio_calls = 0;
static size_t g_memcpy_fromio_bytes = 0;
static const void *g_forbidden_plain_memcpy_src = NULL;
static size_t g_forbidden_plain_memcpy_len = 0;

static void mock_memcpy_fromio(void *dst, const volatile void *src, size_t count)
{
    const u8 *s = (const u8 *)src;
    u8 *d = (u8 *)dst;
    g_memcpy_fromio_calls++;
    g_memcpy_fromio_bytes += count;
    for (size_t i = 0; i < count; i++)
        d[i] = s[i];
}
#define memcpy_fromio(dst, src, count) mock_memcpy_fromio((dst), (src), (count))

static void *checked_memcpy(void *dst, const void *src, size_t n)
{
    if (g_forbidden_plain_memcpy_src != NULL) {
        const uintptr_t f_start = (uintptr_t)g_forbidden_plain_memcpy_src;
        const uintptr_t f_end = f_start + g_forbidden_plain_memcpy_len;
        const uintptr_t s_start = (uintptr_t)src;
        const uintptr_t s_end = s_start + n;
        /* Plain memcpy() on __iomem MT_DEVICE_nGnRnE faults on ARM64! */
        assert(s_end <= f_start || s_start >= f_end);
    }
    return memcpy(dst, src, n);
}

#define DRM_FORMAT_XRGB8888 0x34325258
#define USB_HAL_COLOR_FORMAT_RGB 0
#define USB_HAL_COLOR_FORMAT_YUV 1
#define USB_HAL_COLOR_FORMAT_RGB888 1
#define USB_HAL_DEV_STATE_ENABLED 1
#define USB_HAL_DEV_STATE_DISABLED 2
#define USB_HAL_BUF_TYPE_USB 0
#define USB_HAL_BUF_TYPE_DMA 1
#define USB_HAL_BUF_TYPE_VMALLOC 3
#define USB_HAL_BUF_SIZE (8 * 1024 * 1024)
#define USB_HAL_CHUNK_SIZE (64 * 1024)
#define USB_HAL_MAX_ROW_PAIRS 2048
#define USB_HAL_CURSOR_WIDTH 64
#define USB_HAL_CURSOR_HEIGHT 64
#define USB_HAL_CURSOR_BUF_SIZE (64 * 64 * 4)

struct mutex { int dummy; };
typedef int spinlock_t;
typedef int wait_queue_head_t;
struct semaphore { int dummy; };

#define mutex_lock(m) ((void)(m))
#define mutex_unlock(m) ((void)(m))
#define mutex_trylock(m) (1)
#define wake_up_interruptible(wq) ((void)(wq))
#define up(s) ((void)(s))
#define ktime_get() ((ktime_t)0)
#define ktime_sub(a, b) ((a) - (b))
#define ktime_to_ms(t) (t)
#define dev_err(dev, ...) ((void)(dev))
#define dev_info(dev, ...) ((void)(dev))
#define dev_warn_ratelimited(dev, ...) ((void)(dev))
#define dev_err_ratelimited(dev, ...) ((void)(dev))

EVENT_HDR

struct usb_device { int dev; };
struct usb_hal_video_mode { u16 width, height, rate; u8 vic; };
struct usb_hal { void *private; };
struct usb_hal_buffer {
    u8 *buf;
    u32 size, len;
    dma_addr_t dma_addr;
    u32 type;
    struct mutex mutex;
    struct sg_table *sgt;
    u8 *chunk_buf;
    dma_addr_t chunk_dma;
    bool chunk_is_coherent;
};
struct usb_hal_cursor_buffer {
    bool valid;
    u8 *buf;
    int x, y, x1, y1, x2, y2;
    struct mutex mutex;
};
struct usb_hal_dev_frame_stat {
    u64 state_error, try_lock_fail, short_send;
};
struct usb_hal_change_rect { int left, right, top, bottom; };
struct usb_hal_dev {
    struct usb_hal *hal;
    struct usb_device *udev;
    void *fifo;
    struct usb_hal_video_mode mode;
    struct semaphore sema;
    wait_queue_head_t wait_queue;
    bool drm_enabled;
    bool has_valid_frame;
    unsigned char frame_index;
    struct usb_hal_buffer usb_buf;
    struct usb_hal_buffer desktop_buf;
    struct usb_hal_buffer image_buf;
    struct usb_hal_cursor_buffer cursor_buf;
    struct usb_hal_cursor_buffer old_cursor_buf;
    struct usb_hal_dev_frame_stat stat;
    int state;
    struct usb_hal_change_rect rect[2];
    struct usb_hal_change_rect pending_damage;
    bool has_pending_damage;
    __le32 *yuv_row_buf;
};

struct fourcc_format_desc { u32 fourcc; u8 color_fmt; u8 bpp; u8 vpack_in; };
static struct fourcc_format_desc g_desc = {
    DRM_FORMAT_XRGB8888, USB_HAL_COLOR_FORMAT_RGB, 32, USB_HAL_COLOR_FORMAT_RGB888
};
static struct fourcc_format_desc *usb_hal_find_desc(u32 fourcc)
{
    return (fourcc == DRM_FORMAT_XRGB8888) ? &g_desc : NULL;
}
static int usb_hal_yuv_copy(struct usb_hal_dev *d, u8 *b, u32 l, struct fourcc_format_desc *f)
{
    (void)d; (void)b; (void)l; (void)f;
    return 0;
}
static int usb_hal_queue_event(struct usb_hal_dev *d, const struct usb_hal_event *e)
{
    (void)d; (void)e;
    return 0;
}

/* Route plain memcpy inside extracted frame-update functions through checked_memcpy. */
#define memcpy checked_memcpy
UPDATE_FRAME_FNS
#undef memcpy

DRAW_CURSOR_FN
YUV_FN
RECT_FNS

/* URB mocks for usb_hal_send_bulk_chunks() verification. */
#define URB_NO_TRANSFER_DMA_MAP 0x0004
struct urb {
    struct usb_device *dev;
    unsigned int pipe;
    void *transfer_buffer;
    u32 transfer_buffer_length;
    dma_addr_t transfer_dma;
    unsigned int transfer_flags;
    unsigned int num_sgs;
    struct scatterlist *sg;
};

static void *usb_hal_api_blocking_completion = NULL;
static inline unsigned int usb_sndbulkpipe(struct usb_device *d, int ep)
{
    (void)d;
    return (unsigned int)ep;
}
static inline void usb_fill_bulk_urb(struct urb *u, struct usb_device *d,
                                     unsigned int pipe, void *buf, int len,
                                     void *complete_fn, void *ctx)
{
    (void)complete_fn;
    (void)ctx;
    u->dev = d;
    u->pipe = pipe;
    u->transfer_buffer = buf;
    u->transfer_buffer_length = (u32)len;
    u->transfer_flags = 0;
}

static u8 *g_captured_usb_stream = NULL;
static size_t g_captured_usb_len = 0;
static size_t g_urb_submit_count = 0;
static int g_short_on_call = -1;

static int usb_hal_start_wait_urb(struct urb *u, int timeout, int *actual_length)
{
    (void)timeout;
    assert(u->transfer_buffer != NULL);
    assert(u->transfer_buffer_length > 0);
    assert(u->transfer_buffer_length <= USB_HAL_CHUNK_SIZE);
    assert(u->num_sgs == 0 && u->sg == NULL);

    if (g_short_on_call >= 0 && (int)g_urb_submit_count == g_short_on_call) {
        *actual_length = (int)(u->transfer_buffer_length / 2);
        g_urb_submit_count++;
        return 0;
    }

    memcpy(g_captured_usb_stream + g_captured_usb_len,
           u->transfer_buffer, u->transfer_buffer_length);
    g_captured_usb_len += u->transfer_buffer_length;
    *actual_length = (int)u->transfer_buffer_length;
    g_urb_submit_count++;
    return 0;
}

BULK_CHUNKS_FN

static void reference_image_to_yuv_bytes(const u8 *desktop, int stride_px,
                                         int left, int top, int right, int bottom,
                                         u8 *out_buf)
{
    u8 *pdst = out_buf + 8;
    const u8 *pline = desktop + (top * stride_px * 4) + (left * 4);
    int bw = right - left;
    int bh = bottom - top;

    for (int row = 0; row < bh; row++) {
        const u8 *psrc = pline;
        for (int i = 0; i < bw; i += 2) {
            int b1 = *psrc++;
            int g1 = *psrc++;
            int r1 = *psrc++;
            psrc += 1;
            int b2 = *psrc++;
            int g2 = *psrc++;
            int r2 = *psrc++;
            psrc += 1;

            int y0 = ((263 * r1 + 516 * g1 + 97 * b1) >> 10) + 16;
            int u0 = ((-152 * r1 - 298 * g1 + 450 * b1) >> 10) + 128;
            int v0 = ((450 * r1 - 377 * g1 - 73 * b1) >> 10) + 128;

            int y1 = ((263 * r2 + 516 * g2 + 97 * b2) >> 10) + 16;
            u0 += ((-152 * r2 - 298 * g2 + 450 * b2) >> 10) + 128;
            v0 += ((450 * r2 - 377 * g2 - 73 * b2) >> 10) + 128;

            u0 >>= 1;
            v0 >>= 1;

            *pdst++ = (u8)CHAR_RANGE(u0);
            *pdst++ = (u8)CHAR_RANGE(y0);
            *pdst++ = (u8)CHAR_RANGE(v0);
            *pdst++ = (u8)CHAR_RANGE(y1);
        }
        pline += stride_px * 4;
    }
}

static void test_prime_sg_page_validation(void)
{
    struct page p0 = {0}, p1 = {0};
    struct scatterlist valid_sgl[2] = {
        { .page = &p0, .length = 4096 },
        { .page = &p1, .length = 4096 },
    };
    struct sg_table valid_sgt = { .sgl = valid_sgl, .nents = 1, .orig_nents = 2 };
    assert(msdisp_sg_table_has_valid_pages(&valid_sgt, 8192));
    assert(!msdisp_sg_table_has_valid_pages(&valid_sgt, 12288));

    struct scatterlist cdmm_sgl[2] = {
        { .page = &p0, .length = 4096 },
        { .page = NULL, .length = 4096 },
    };
    struct sg_table cdmm_sgt = { .sgl = cdmm_sgl, .nents = 1, .orig_nents = 2 };
    assert(!msdisp_sg_table_has_valid_pages(&cdmm_sgt, 8192));
    assert(!msdisp_sg_table_has_valid_pages(NULL, 4096));
    printf("PASS: PRIME sg_table page validation safely rejects CDMM/PFN-only NULL pages\n");
}

static void test_iomem_partial_damage_copy(void)
{
    /* Full 1920x1080 screen with padded pitch (7744 bytes/row). */
    const int W = 1920, H = 1080, PITCH = 7744;
    const size_t SRC_LEN = (size_t)PITCH * H;
    u8 *fake_iomem = malloc(SRC_LEN);
    struct usb_device udev = {0};
    struct usb_hal_dev dev = {0};
    struct usb_hal hal = { .private = &dev };
    assert(fake_iomem != NULL);
    for (size_t i = 0; i < SRC_LEN; i++)
        fake_iomem[i] = 0x22;

    dev.hal = &hal;
    dev.udev = &udev;
    dev.drm_enabled = true;
    dev.state = USB_HAL_DEV_STATE_ENABLED;
    dev.mode.width = W;
    dev.mode.height = H;
    dev.desktop_buf.buf = calloc(1, (size_t)W * H * 4);
    dev.old_cursor_buf.buf = calloc(1, USB_HAL_CURSOR_BUF_SIZE);
    assert(dev.desktop_buf.buf && dev.old_cursor_buf.buf);

    g_forbidden_plain_memcpy_src = fake_iomem;
    g_forbidden_plain_memcpy_len = SRC_LEN;

    /* 1. Initial frame (!has_valid_frame): even if caller passes a small clip
     *    (100, 200 -> 180, 240), driver MUST promote to a full-frame baseline copy! */
    g_memcpy_fromio_calls = 0;
    g_memcpy_fromio_bytes = 0;
    assert(usb_hal_update_frame_damage(&hal, fake_iomem, PITCH, (u32)SRC_LEN,
                                       DRM_FORMAT_XRGB8888, 0, true,
                                       100, 200, 180, 240) == 0);
    assert(dev.has_valid_frame);
    assert(g_memcpy_fromio_bytes == (size_t)W * H * 4);

    /* 2. Subsequent partial FB_DAMAGE_CLIPS update (80x40 clip = 12,800 bytes):
     *    MUST copy ONLY 40 rows x 320 bytes = 12,800 bytes (648x less __iomem IO!). */
    for (int r = 200; r < 240; r++)
        memset(fake_iomem + (size_t)r * PITCH + 100 * 4, 0xEE, 80 * 4);

    dev.has_pending_damage = false;
    g_memcpy_fromio_calls = 0;
    g_memcpy_fromio_bytes = 0;
    assert(usb_hal_update_frame_damage(&hal, fake_iomem, PITCH, (u32)SRC_LEN,
                                       DRM_FORMAT_XRGB8888, 0, true,
                                       100, 200, 180, 240) == 0);
    assert(g_memcpy_fromio_calls == 40);
    assert(g_memcpy_fromio_bytes == 80u * 40u * 4u);
    assert(dev.has_pending_damage);
    assert(dev.pending_damage.left == 100 && dev.pending_damage.top == 200);
    assert(dev.pending_damage.right == 180 && dev.pending_damage.bottom == 240);

    /* Verify updated clip pixels and untouched surrounding pixels. */
    assert(dev.desktop_buf.buf[(200 * W + 99) * 4] == 0x22);
    assert(dev.desktop_buf.buf[(200 * W + 100) * 4] == 0xEE);
    assert(dev.desktop_buf.buf[(239 * W + 179) * 4] == 0xEE);
    assert(dev.desktop_buf.buf[(239 * W + 180) * 4] == 0x22);

    g_forbidden_plain_memcpy_src = NULL;
    g_forbidden_plain_memcpy_len = 0;
    free(dev.old_cursor_buf.buf);
    free(dev.desktop_buf.buf);
    free(fake_iomem);
    printf("PASS: partial FB_DAMAGE_CLIPS copies only 12.8 KB instead of 8.29 MB over __iomem\n");
}

static void test_cursor_plus_partial_damage_no_ghost_trail(void)
{
    const int W = 640, H = 480;
    const size_t BYTES = (size_t)W * H * 4;
    struct usb_device udev = {0};
    struct usb_hal_dev dev = {0};
    struct usb_hal hal = { .private = &dev };
    u8 *gpu_fb = malloc(BYTES);
    assert(gpu_fb != NULL);
    memset(gpu_fb, 0x11, BYTES);

    dev.hal = &hal;
    dev.udev = &udev;
    dev.drm_enabled = true;
    dev.state = USB_HAL_DEV_STATE_ENABLED;
    dev.mode.width = W;
    dev.mode.height = H;
    dev.desktop_buf.buf = calloc(1, BYTES);
    dev.image_buf.buf = calloc(1, BYTES);
    dev.cursor_buf.buf = calloc(1, USB_HAL_CURSOR_BUF_SIZE);
    dev.old_cursor_buf.buf = calloc(1, USB_HAL_CURSOR_BUF_SIZE);
    assert(dev.desktop_buf.buf && dev.image_buf.buf && dev.cursor_buf.buf && dev.old_cursor_buf.buf);

    /* Opaque white 16x16 cursor bitmap at top-left of 64x64 cursor buffer. */
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            u8 *p = dev.cursor_buf.buf + (y * 64 + x) * 4;
            p[0] = 0xFF; p[1] = 0xFF; p[2] = 0xFF; p[3] = 0xFF;
        }
    }
    dev.cursor_buf.valid = true;
    dev.cursor_buf.x = 300;
    dev.cursor_buf.y = 200;
    dev.cursor_buf.x1 = 0;
    dev.cursor_buf.y1 = 0;
    dev.cursor_buf.x2 = 16;
    dev.cursor_buf.y2 = 16;

    /* Verify usb_hal_full_rects() arms full-frame rect[0..1] and pending_damage. */
    usb_hal_full_rects(&dev);
    assert(dev.has_pending_damage);
    assert(dev.pending_damage.left == 0 && dev.pending_damage.top == 0);
    assert(dev.pending_damage.right == W && dev.pending_damage.bottom == H);
    assert(dev.rect[0].right == W && dev.rect[1].bottom == H);

    /* Frame 1: Full initial frame + draw cursor at (300, 200). */
    usb_hal_clear_rect(&dev, 0);
    usb_hal_clear_rect(&dev, 1);
    assert(usb_hal_update_frame_damage(&hal, gpu_fb, W * 4, (u32)BYTES,
                                       DRM_FORMAT_XRGB8888, 0, false,
                                       0, 0, W, H) == 0);
    usb_hal_dev_draw_cursor(&dev);
    usb_hal_update_change_rects(&dev);
    assert(dev.image_buf.buf[(205 * W + 305) * 4] == 0xFF); /* Cursor visible */

    /* Frame 2: Partial FB_DAMAGE_CLIPS update far away at (20, 30 -> 60, 70)
     *          AND cursor moves to (400, 300)! Old cursor at (300, 200) MUST
     *          be completely erased back to 0x11 with ZERO ghost pixels! */
    for (int y = 30; y < 70; y++)
        memset(gpu_fb + (y * W + 20) * 4, 0x77, 40 * 4);

    assert(usb_hal_update_frame_damage(&hal, gpu_fb, W * 4, (u32)BYTES,
                                       DRM_FORMAT_XRGB8888, 0, false,
                                       20, 30, 60, 70) == 0);
    dev.cursor_buf.x = 400;
    dev.cursor_buf.y = 300;
    usb_hal_dev_draw_cursor(&dev);
    usb_hal_update_change_rects(&dev);

    /* Verify old cursor spot (300..316, 200..216) is clean 0x11 background! */
    for (int y = 200; y < 216; y++)
        for (int x = 300; x < 316; x++)
            assert(dev.image_buf.buf[(y * W + x) * 4] == 0x11);

    /* Verify partial damage spot (20..60, 30..70) updated to 0x77! */
    assert(dev.image_buf.buf[(40 * W + 35) * 4] == 0x77);
    /* Verify new cursor spot (400..416, 300..316) is 0xFF! */
    assert(dev.image_buf.buf[(305 * W + 405) * 4] == 0xFF);

    free(dev.old_cursor_buf.buf);
    free(dev.cursor_buf.buf);
    free(dev.image_buf.buf);
    free(dev.desktop_buf.buf);
    free(gpu_fb);
    printf("PASS: partial damage + cursor move leaves zero ghost cursor trails & exact horizontal diff\n");
}

static void test_packed_u32_yuv422_equivalence(void)
{
    const int W = 1366, H = 120;
    const size_t RGB_BYTES = (size_t)W * H * 4;
    const size_t YUV_BUF_BYTES = (size_t)W * H * 2 + 64;
    u8 *desktop = malloc(RGB_BYTES);
    u8 *out_staged = calloc(1, YUV_BUF_BYTES);
    u8 *out_direct = calloc(1, YUV_BUF_BYTES);
    u8 *out_ref = calloc(1, YUV_BUF_BYTES);
    __le32 *row_buf = calloc(USB_HAL_MAX_ROW_PAIRS, sizeof(__le32));
    assert(desktop && out_staged && out_direct && out_ref && row_buf);

    uint32_t seed = 0x12345678u;
    for (size_t i = 0; i < RGB_BYTES; i++) {
        seed = seed * 1664525u + 1013904223u;
        desktop[i] = (u8)(seed >> 24);
    }

    struct usb_hal_dev dev = {0};
    dev.mode.width = W;
    dev.mode.height = H;
    dev.frame_index = 0;
    dev.desktop_buf.buf = desktop;
    dev.rect[0].left = 4;
    dev.rect[0].top = 2;
    dev.rect[0].right = W;
    dev.rect[0].bottom = H - 2;

    /* Test L1-cached row-staged path (yuv_row_buf != NULL). */
    dev.usb_buf.buf = out_staged;
    dev.yuv_row_buf = row_buf;
    usb_hal_image_to_yuv(&dev);

    /* Test fallback direct path (yuv_row_buf == NULL). */
    dev.usb_buf.buf = out_direct;
    dev.yuv_row_buf = NULL;
    usb_hal_image_to_yuv(&dev);

    reference_image_to_yuv_bytes(desktop, W, 4, 2, W, H - 2, out_ref);

    u32 expected_len = (u32)((W - 4) * (H - 4) * 2 + 16);
    assert(dev.usb_buf.len == expected_len);
    assert(memcmp(out_staged + 8, out_ref + 8, expected_len - 16) == 0);
    assert(memcmp(out_direct + 8, out_ref + 8, expected_len - 16) == 0);

    free(row_buf);
    free(desktop);
    free(out_staged);
    free(out_direct);
    free(out_ref);
    printf("PASS: L1-cached row-staged & direct YUV422 converters match reference byte-for-byte\n");
}

static void test_vmalloc_64kb_urb_chunking(void)
{
    const u32 FRAME_LEN = 1920u * 1080u * 2u + 16u;
    struct usb_device udev = {0};
    struct usb_hal_dev dev = {0};
    struct urb urb = {0};

    dev.udev = &udev;
    dev.usb_buf.type = USB_HAL_BUF_TYPE_VMALLOC;
    dev.usb_buf.len = FRAME_LEN;
    dev.usb_buf.buf = malloc(FRAME_LEN);
    dev.usb_buf.chunk_buf = malloc(USB_HAL_CHUNK_SIZE);
    dev.usb_buf.chunk_dma = 0xdeadbeef0000ULL;
    dev.usb_buf.chunk_is_coherent = true;
    g_captured_usb_stream = malloc(FRAME_LEN);
    assert(dev.usb_buf.buf && dev.usb_buf.chunk_buf && g_captured_usb_stream);

    for (u32 i = 0; i < FRAME_LEN; i++)
        dev.usb_buf.buf[i] = (u8)((i * 17u + (i >> 11)) & 0xffu);

    g_captured_usb_len = 0;
    g_urb_submit_count = 0;
    g_short_on_call = -1;

    assert(usb_hal_send_bulk_chunks(&dev, &urb, 4) == 0);
    assert(g_urb_submit_count == (FRAME_LEN + USB_HAL_CHUNK_SIZE - 1) / USB_HAL_CHUNK_SIZE);
    assert(g_captured_usb_len == FRAME_LEN);
    assert(memcmp(g_captured_usb_stream, dev.usb_buf.buf, FRAME_LEN) == 0);
    assert((urb.transfer_flags & URB_NO_TRANSFER_DMA_MAP) != 0);

    dev.usb_buf.chunk_is_coherent = false;
    g_captured_usb_len = 0;
    g_urb_submit_count = 0;
    assert(usb_hal_send_bulk_chunks(&dev, &urb, 4) == 0);
    assert((urb.transfer_flags & URB_NO_TRANSFER_DMA_MAP) == 0);
    assert(memcmp(g_captured_usb_stream, dev.usb_buf.buf, FRAME_LEN) == 0);

    g_captured_usb_len = 0;
    g_urb_submit_count = 0;
    g_short_on_call = 10;
    assert(usb_hal_send_bulk_chunks(&dev, &urb, 4) == -EIO);
    assert(dev.stat.short_send == 1);
    assert(g_urb_submit_count == 11);

    free(g_captured_usb_stream);
    free(dev.usb_buf.chunk_buf);
    free(dev.usb_buf.buf);
    printf("PASS: VMALLOC fallback splits 4.15 MB frame into 64 KiB bulk URBs\n");
}

int main(void)
{
    test_prime_sg_page_validation();
    test_iomem_partial_damage_copy();
    test_cursor_plus_partial_damage_no_ghost_trail();
    test_packed_u32_yuv422_equivalence();
    test_vmalloc_64kb_urb_chunking();
    return 0;
}
'''
    harness = (
        harness
        .replace('SG_VALID_FN', sg_valid_fn)
        .replace('EVENT_HDR', ev_hdr)
        .replace('UPDATE_FRAME_FNS', update_frame_fns)
        .replace('DRAW_CURSOR_FN', draw_cursor_fn)
        .replace('YUV_FN', yuv_fn)
        .replace('RECT_FNS', rect_fns)
        .replace('BULK_CHUNKS_FN', bulk_chunks_fn)
    )

    with tempfile.TemporaryDirectory(prefix='msdisp-arm64-test-') as directory:
        c_file = Path(directory) / 'test.c'
        executable = Path(directory) / 'test'
        c_file.write_text(harness)
        subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + [
            '-std=c99', '-Wall', '-Wextra', '-Werror',
            str(c_file), '-o', str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True)


if __name__ == '__main__':
    main()
