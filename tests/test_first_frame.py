#!/usr/bin/env python3
"""Exercise the actual no-damage and cursor branches with stubbed kernel calls."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def between(path, start, end):
    text = (ROOT / path).read_text()
    pos = text.index(start)
    return text[pos:text.index(end, pos)]


damage = between('drm/msdisp_drm_modeset.c', 'if (!drm_atomic_helper_damage_merged(',
                 '/* Count individual damage clips')
cursor = between('usb_hal/usb_hal_thread.c', 'if (USB_HAL_DEV_STATE_ENABLED != usb_dev->state) ',
                 'if (bupdate) {')
code = r'''
#include <assert.h>
#include <stdbool.h>
#define READ_ONCE(x) (x)
#define USB_HAL_DEV_STATE_ENABLED 1
#define atomic_set(p, x) (*(p) = (x))
#define ktime_get() 1
#define ktime_sub(x, y) ((x) - (y))
#define ktime_to_ms(x) (x)
#define mutex_lock(x) ((void)0)
#define mutex_unlock(x) ((void)0)
#define drm_atomic_helper_damage_merged(a,b,c) has_damage
static int atomic_cmpxchg(int *p, int old, int val) {
    int prev = *p;
    if (prev == old) *p = val;
    return prev;
}
struct device {
    int state, mouse_moving, has_valid_frame, update_time, frame_index;
    struct { int left, top, right, bottom; } rect[2];
    struct { int width, height; } mode;
};
static int sends;
static void tick(struct device *usb_dev, int usb_hal_idle_refresh_ms) {
    bool bupdate = false;
    int current_time;
    CURSOR_BRANCH
    if (bupdate) sends++;
}
struct hal;
struct ops { int (*update_frame)(struct hal *, void *, int, int, int, int, bool, int, int, int, int); };
struct hal { struct ops *funcs; };
static int upload(struct hal *h, void *p, int pitch, int len, int fmt, int lock,
                  bool io, int x, int y, int w, int ht) {
    assert(h && p && pitch == 7680 && len == pitch * 1080 && fmt == 42);
    assert(!lock && io && !x && !y && w == 1920 && ht == 1080);
    return -7; /* propagate HAL errors */
}
static int damage(int has_damage) {
    struct ops ops = { upload };
    struct hal hal = { &ops }, *usb_hal = &hal;
    struct { int format; } format = { 42 };
    struct { int pitches[1], width, height; void *unused; typeof(format) *format; } frame = {
        {7680}, 1920, 1080, 0, &format
    }, *fb = &frame;
    struct { bool vmap_is_iomem; } obj = { true };
    struct { typeof(obj) *obj; } ext = { &obj }, *efb = &ext;
    int len = 7680 * 1080;
    void *src = &frame;
    DAMAGE_BRANCH
    return 1;
}
int main(void) {
    struct device d = { .state = 1, .mode = {1920, 1080} };
    assert(damage(0) == -7 && damage(1) == 1);
    for (int i = 0; i < 100000; i++) {
        d.mouse_moving = 1;
        tick(&d, i & 1);
        assert(!d.mouse_moving && !sends);
    }
    d.state = 2; d.mouse_moving = 1; tick(&d, 0);
    assert(!d.mouse_moving && !sends);
    d.state = 1; d.has_valid_frame = 1; d.mouse_moving = 1;
    tick(&d, 0); tick(&d, 0); assert(sends == 1);
    tick(&d, 1); assert(sends == 2 && d.rect[0].right == 1920);
}
'''.replace('CURSOR_BRANCH', cursor).replace('DAMAGE_BRANCH', damage)

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'test'
    subprocess.run(shlex.split(os.getenv('CC', 'cc')) +
                   ['-std=gnu11', '-Wall', '-Werror', '-xc', '-', '-o', exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
print('PASS: first frame, cursor wakeups and idle refresh')
