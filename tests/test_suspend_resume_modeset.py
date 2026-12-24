#!/usr/bin/env python3
"""Regression test for Issue #12: inactivity suspend/resume blank screen,
async modeset frame caching, atomic 20-byte kfifo event framing in a 1024-byte
byte ring, and cursor restore bounds on resolution shrink.

Run with: python3 tests/test_suspend_resume_modeset.py
Requires a C compiler (CC, or cc). No kernel headers or hardware are needed.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HAL_IF_SRC = ROOT / 'usb_hal' / 'usb_hal_interface.c'
HAL_TH_SRC = ROOT / 'usb_hal' / 'usb_hal_thread.c'
EVENT_HDR = ROOT / 'usb_hal' / 'usb_hal_event.h'


def extract_func(text: str, start_marker: str, end_marker: str) -> str:
    start = text.index(start_marker)
    end = text.index(end_marker, start)
    return text[start:end]


def main():
    if_text = HAL_IF_SRC.read_text()
    th_text = HAL_TH_SRC.read_text()
    ev_hdr = EVENT_HDR.read_text()

    queue_fns = extract_func(
        if_text,
        'int usb_hal_queue_event(',
        '\nint usb_hal_get_hpd_status(',
    )
    enable_disable_fns = extract_func(
        if_text,
        'int usb_hal_enable(',
        '\nint usb_hal_is_disabled(',
    )
    update_frame_fn = extract_func(
        if_text,
        'int usb_hal_update_frame(',
        '\nbool usb_hal_find_valid_pixman(',
    )
    draw_cursor_fn = extract_func(
        th_text,
        'static int usb_hal_dev_draw_cursor(',
        '\nstatic void usb_hal_image_to_yuv(',
    )
    rect_fns = extract_func(
        th_text,
        'static bool usb_hal_compare_line(',
        '\nstatic int usb_hal_dev_send_frame(',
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
typedef int64_t ktime_t;

#define EINVAL 22
#define EPERM 1
#define EBUSY 16
#define ENOSPC 28

#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))

#define DRM_FORMAT_XRGB8888 0x34325258
#define USB_HAL_COLOR_FORMAT_RGB 0
#define USB_HAL_COLOR_FORMAT_YUV 1
#define USB_HAL_COLOR_FORMAT_RGB565 0
#define USB_HAL_COLOR_FORMAT_RGB888 1
#define USB_HAL_COLOR_FORMAT_YUV422 2

#define USB_HAL_DEV_STATE_UNKNOWN 0
#define USB_HAL_DEV_STATE_ENABLED 1
#define USB_HAL_DEV_STATE_DISABLED 2

#define USB_HAL_BUF_SIZE (8 * 1024 * 1024)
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
#define spin_lock_irqsave(l, f) do { (void)(l); (f) = 0; } while (0)
#define spin_unlock_irqrestore(l, f) do { (void)(l); (void)(f); } while (0)
#define wake_up_interruptible(wq) ((void)(wq))
#define up(s) ((void)(s))
#define ktime_get() ((ktime_t)0)
#define ktime_sub(a, b) ((a) - (b))
#define ktime_to_ms(t) (t)
#define dev_err(dev, ...) ((void)(dev))
#define dev_info(dev, ...) ((void)(dev))
#define dev_warn_ratelimited(dev, ...) ((void)(dev))

/* Faithful byte-stream kfifo matching Linux lib/kfifo.c truncation behavior. */
struct kfifo {
    unsigned char buf[1024];
    unsigned int in;
    unsigned int out;
};

static unsigned int kfifo_len(struct kfifo *f) { return f->in - f->out; }
static unsigned int kfifo_avail(struct kfifo *f) { return 1024u - kfifo_len(f); }
static int kfifo_is_empty(struct kfifo *f) { return f->in == f->out; }
static void kfifo_reset(struct kfifo *f) { f->in = f->out = 0; }

static unsigned int kfifo_in(struct kfifo *f, const void *src, unsigned int len)
{
    unsigned int avail = kfifo_avail(f);
    if (len > avail)
        len = avail; /* Exact Linux __kfifo_in partial-write behavior! */
    for (unsigned int i = 0; i < len; i++)
        f->buf[(f->in + i) & 1023u] = ((const unsigned char *)src)[i];
    f->in += len;
    return len;
}

static unsigned int kfifo_out(struct kfifo *f, void *dst, unsigned int len)
{
    unsigned int used = kfifo_len(f);
    if (len > used)
        len = used;
    for (unsigned int i = 0; i < len; i++)
        ((unsigned char *)dst)[i] = f->buf[(f->out + i) & 1023u];
    f->out += len;
    return len;
}

EVENT_HDR

struct usb_device { int dev; };
struct usb_hal_video_mode { u16 width, height, rate; u8 vic; };
struct usb_hal {
    void *private;
    u8 chip_id, port_type, sdram_type;
};
struct usb_hal_buffer {
    u8 *buf;
    u32 size, len;
    struct mutex mutex;
};
struct usb_hal_cursor_buffer {
    bool valid;
    u8 *buf;
    int x, y, x1, y1, x2, y2;
    struct mutex mutex;
};
struct usb_hal_dev_frame_stat {
    u64 state_error, try_lock_fail;
};
struct usb_hal_change_rect { int left, right, top, bottom; };
struct usb_hal_dev {
    struct usb_hal *hal;
    struct usb_device *udev;
    struct kfifo *fifo;
    struct usb_hal_video_mode mode;
    struct semaphore sema;
    spinlock_t fifo_lock;
    wait_queue_head_t wait_queue;
    bool drm_enabled;
    bool has_valid_frame;
    u8 vpack_in, vpack_out, color_out, trans_mode;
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
};

struct fourcc_format_desc { u32 fourcc; u8 color_fmt; u8 bpp; u8 vpack_in; };
static struct fourcc_format_desc g_desc = {
    DRM_FORMAT_XRGB8888, USB_HAL_COLOR_FORMAT_RGB, 32, USB_HAL_COLOR_FORMAT_RGB888
};
static struct fourcc_format_desc *usb_hal_find_desc(u32 fourcc)
{
    return (fourcc == DRM_FORMAT_XRGB8888) ? &g_desc : NULL;
}
static int usb_hal_video_mode_valid(struct usb_hal *hal, struct usb_hal_video_mode *mode)
{
    (void)hal;
    return (mode->width > 0 && mode->height > 0) ? 0 : -EINVAL;
}
static int usb_hal_is_support_fourcc(u32 fourcc)
{
    return fourcc == DRM_FORMAT_XRGB8888;
}
static int usb_hal_yuv_copy(struct usb_hal_dev *d, u8 *b, u32 l, struct fourcc_format_desc *f)
{
    (void)d; (void)b; (void)l; (void)f;
    return 0;
}

QUEUE_FNS
ENABLE_DISABLE_FNS
UPDATE_FRAME_FN
DRAW_CURSOR_FN
RECT_FNS

static void test_kfifo_20byte_alignment(void)
{
    struct kfifo fifo = {0};
    struct usb_hal_dev dev = { .fifo = &fifo };
    struct usb_hal_event ev = {0};

    assert(sizeof(struct usb_hal_event) == 20);
    assert(1024 % sizeof(struct usb_hal_event) == 4);

    /* Flood 200 UPDATE events into the 1024-byte ring, then push DISABLE + ENABLE. */
    for (int i = 0; i < 200; i++) {
        ev.base.type = USB_HAL_EVENT_TYPE_UPDATE;
        ev.base.length = sizeof(ev);
        ev.para.update.len = (unsigned int)(i + 1);
        usb_hal_queue_event(&dev, &ev);
        assert(kfifo_len(&fifo) % sizeof(ev) == 0);
    }

    ev.base.type = USB_HAL_EVENT_TYPE_DISABLE;
    ev.base.length = sizeof(ev);
    assert(usb_hal_queue_event(&dev, &ev) == 0);

    ev.base.type = USB_HAL_EVENT_TYPE_ENABLE;
    ev.base.length = sizeof(ev);
    ev.para.enable.width = 1280;
    ev.para.enable.height = 800;
    assert(usb_hal_queue_event(&dev, &ev) == 0);
    assert(kfifo_len(&fifo) % sizeof(ev) == 0);

    int seen_disable = 0, seen_enable = 0, total = 0;
    struct usb_hal_event out;
    while (usb_hal_dequeue_event(&dev, &out)) {
        assert(out.base.length == sizeof(out));
        if (out.base.type == USB_HAL_EVENT_TYPE_DISABLE)
            seen_disable++;
        else if (out.base.type == USB_HAL_EVENT_TYPE_ENABLE) {
            seen_enable++;
            assert(out.para.enable.width == 1280 && out.para.enable.height == 800);
        } else {
            assert(out.base.type == USB_HAL_EVENT_TYPE_UPDATE);
        }
        total++;
    }
    assert(total > 0 && seen_disable == 1 && seen_enable == 1);
    assert(kfifo_is_empty(&fifo));
    printf("PASS: 1024-byte kfifo preserves 20-byte event framing under flood\n");
}

static void test_inactivity_suspend_wake_frame_retention(void)
{
    const int W = 320, H = 200;
    const size_t BYTES = (size_t)W * H * 4;
    struct kfifo fifo = {0};
    struct usb_device udev = {0};
    struct usb_hal_dev dev = {0};
    struct usb_hal hal = { .private = &dev };
    dev.hal = &hal;
    dev.udev = &udev;
    dev.fifo = &fifo;
    dev.desktop_buf.buf = calloc(1, USB_HAL_BUF_SIZE);
    dev.image_buf.buf = calloc(1, USB_HAL_BUF_SIZE);
    dev.cursor_buf.buf = calloc(1, USB_HAL_CURSOR_BUF_SIZE);
    dev.old_cursor_buf.buf = calloc(1, USB_HAL_CURSOR_BUF_SIZE);
    assert(dev.desktop_buf.buf && dev.image_buf.buf);

    u8 *desktop_fb = malloc(BYTES);
    u8 *black_fb = calloc(1, BYTES);
    assert(desktop_fb && black_fb);
    memset(desktop_fb, 0xA5, BYTES);

    struct usb_hal_video_mode mode = { .width = W, .height = H, .rate = 60, .vic = 87 };

    /* 1. Active session before inactivity: image_buf and desktop_buf had desktop_fb,
     *    then GNOME faded to black_fb and disabled the CRTC for inactivity suspend. */
    assert(usb_hal_enable(&hal, &mode, DRM_FORMAT_XRGB8888) == 0);
    dev.state = USB_HAL_DEV_STATE_ENABLED;
    assert(usb_hal_update_frame(&hal, desktop_fb, W * 4, BYTES, DRM_FORMAT_XRGB8888, 0) == 0);
    memcpy(dev.image_buf.buf, desktop_fb, BYTES); /* Chip previously displayed desktop_fb */

    /* GNOME fades to black right before DPMS Off, then disables CRTC. */
    assert(usb_hal_update_frame(&hal, black_fb, W * 4, BYTES, DRM_FORMAT_XRGB8888, 0) == 0);
    assert(usb_hal_disable(&hal) == 0);
    dev.state = USB_HAL_DEV_STATE_DISABLED;
    usb_hal_clear_rect(&dev, 0);
    usb_hal_clear_rect(&dev, 1);
    kfifo_reset(&fifo);

    /* Verify frames are rejected while DRM CRTC is disabled. */
    assert(usb_hal_update_frame(&hal, desktop_fb, W * 4, BYTES, DRM_FORMAT_XRGB8888, 0) == -EPERM);

    /* 2. Wake from inactivity suspend: DRM enables CRTC and immediately commits
     *    desktop_fb BEFORE the async HAL thread sets dev.state = ENABLED! */
    assert(usb_hal_enable(&hal, &mode, DRM_FORMAT_XRGB8888) == 0);
    assert(dev.state == USB_HAL_DEV_STATE_DISABLED); /* Async kthread hasn't run yet! */
    assert(usb_hal_update_frame(&hal, desktop_fb, W * 4, BYTES, DRM_FORMAT_XRGB8888, 0) == 0);
    assert(dev.has_valid_frame);
    assert(memcmp(dev.desktop_buf.buf, desktop_fb, BYTES) == 0);

    /* 3. Even though image_buf STILL matches desktop_fb (0 diff in change_rects),
     *    do_enable calls usb_hal_full_rects(), forcing a full-frame upload! */
    usb_hal_full_rects(&dev);
    usb_hal_update_change_rects(&dev);
    assert(dev.rect[0].left == 0 && dev.rect[0].top == 0);
    assert(dev.rect[0].right == W && dev.rect[0].bottom == H);
    assert(dev.rect[1].left == 0 && dev.rect[1].top == 0);
    assert(dev.rect[1].right == W && dev.rect[1].bottom == H);

    free(desktop_fb);
    free(black_fb);
    free(dev.desktop_buf.buf);
    free(dev.image_buf.buf);
    free(dev.cursor_buf.buf);
    free(dev.old_cursor_buf.buf);
    printf("PASS: wakeup scanout frame retained across async enable & full_rects forced\n");
}

static void test_cursor_bounds_on_mode_shrink(void)
{
    struct usb_hal_dev dev = {0};
    dev.mode.width = 640;
    dev.mode.height = 480;
    dev.desktop_buf.buf = calloc(1, 640 * 480 * 4);
    dev.cursor_buf.buf = calloc(1, USB_HAL_CURSOR_BUF_SIZE);
    dev.old_cursor_buf.buf = calloc(1, USB_HAL_CURSOR_BUF_SIZE);
    assert(dev.desktop_buf.buf && dev.cursor_buf.buf && dev.old_cursor_buf.buf);

    /* Simulate stale old_cursor_buf coordinates from an earlier 1920x1080 mode. */
    dev.old_cursor_buf.valid = true;
    dev.old_cursor_buf.x1 = 1800;
    dev.old_cursor_buf.y1 = 950;
    dev.old_cursor_buf.x2 = 1832;
    dev.old_cursor_buf.y2 = 982;

    assert(usb_hal_dev_draw_cursor(&dev) == 0);
    assert(!dev.old_cursor_buf.valid);

    free(dev.desktop_buf.buf);
    free(dev.cursor_buf.buf);
    free(dev.old_cursor_buf.buf);
    printf("PASS: cursor restore safely clipped/discarded on mode shrink\n");
}

int main(void)
{
    test_kfifo_20byte_alignment();
    test_inactivity_suspend_wake_frame_retention();
    test_cursor_bounds_on_mode_shrink();
    return 0;
}
'''
    harness = (
        harness
        .replace('EVENT_HDR', ev_hdr)
        .replace('QUEUE_FNS', queue_fns)
        .replace('ENABLE_DISABLE_FNS', enable_disable_fns)
        .replace('UPDATE_FRAME_FN', update_frame_fn)
        .replace('DRAW_CURSOR_FN', draw_cursor_fn)
        .replace('RECT_FNS', rect_fns)
    )

    with tempfile.TemporaryDirectory(prefix='msdisp-suspend-test-') as directory:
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
