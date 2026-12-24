/* Copyright (C) 2023 MacroSilicon Technology Co., Ltd.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * usb_hal_interface.c -- Drm driver for MacroSilicon chip 913x and 912x
 */
 
#include <linux/module.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/version.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/io.h>

#include <linux/mm_types.h>
#include <linux/usb.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/semaphore.h>
#include <linux/wait.h>
#include <linux/completion.h>
#include <linux/scatterlist.h>
#include <linux/kfifo.h>

#include <drm/drm_fourcc.h>

#include "usb_hal_edid.h"
#include "usb_hal_chip.h"
#include "usb_hal_interface.h"
#include "usb_hal_event.h"
#include "usb_hal_dev.h"
#include "usb_hal_thread.h"
#include "hal_adaptor.h"
#include "usb_device_hid.h"

static char *port_type_param = NULL;
module_param_named(port_type, port_type_param, charp, S_IRUGO);
MODULE_PARM_DESC(port_type,
	"Override video output port type globally or per VID:PID: "
	"<port> or [<vid>:<pid>:]<port>[,...] (0=CVBS 1=SVIDEO 2=VGA 3=YPBPR "
	"4=CVBS_SVIDEO 5=HDMI 6=DIGITAL, -1=autodetect; e.g. 2 or 534d:6021:2)");

#define USB_HAL_COLOR_FORMAT_RGB                0
#define USB_HAL_COLOR_FORMAT_YUV                1

#define MS913X_CUSTOM_TIMING_ADDR      0xfc50
#define MS912X_CUSTOM_TIMING_ADDR      0x1c00

struct fourcc_format_desc {
    u32 fourcc;
    u8 color_fmt;
    u8 bpp;
    u8 vpack_in;
};

struct yuv422p_pix {
    u8 u0;
    u8 y0;
    u8 v0;
    u8 y1;
};

static struct fourcc_format_desc g_support_arr[] = {
    {DRM_FORMAT_RGB565, USB_HAL_COLOR_FORMAT_RGB, 16, USB_HAL_COLOR_FORMAT_RGB565}, 
    {DRM_FORMAT_RGB888, USB_HAL_COLOR_FORMAT_RGB, 24, USB_HAL_COLOR_FORMAT_RGB888}, 
    {DRM_FORMAT_BGR888, USB_HAL_COLOR_FORMAT_RGB, 24, USB_HAL_COLOR_FORMAT_RGB888}, 
    {DRM_FORMAT_XRGB8888, USB_HAL_COLOR_FORMAT_RGB, 32, USB_HAL_COLOR_FORMAT_RGB888}, 
    {DRM_FORMAT_XBGR8888, USB_HAL_COLOR_FORMAT_RGB, 32, USB_HAL_COLOR_FORMAT_RGB888}, 
    {DRM_FORMAT_ARGB8888, USB_HAL_COLOR_FORMAT_RGB, 32, USB_HAL_COLOR_FORMAT_RGB888}, 
    {DRM_FORMAT_ABGR8888, USB_HAL_COLOR_FORMAT_RGB, 32, USB_HAL_COLOR_FORMAT_RGB888}, 
    {DRM_FORMAT_NV12, USB_HAL_COLOR_FORMAT_YUV, 12, USB_HAL_COLOR_FORMAT_YUV422},  
    {DRM_FORMAT_YUV420, USB_HAL_COLOR_FORMAT_YUV, 12, USB_HAL_COLOR_FORMAT_YUV422}
};

static int g_support_num = (sizeof(g_support_arr) / sizeof(struct fourcc_format_desc));

/* Enqueue complete 20-byte usb_hal_event records atomically.
 * A 1024-byte byte-stream kfifo holds 51 * 20 = 1020 bytes with 4 trailing
 * bytes left over; calling raw kfifo_in() when full writes a truncated 4-byte
 * fragment and permanently misaligns every subsequent kfifo_out() read. */
int usb_hal_queue_event(struct usb_hal_dev* usb_dev, const struct usb_hal_event* event)
{
    unsigned long flags;
    const unsigned int rec_size = sizeof(*event);
    struct usb_hal_event dropped;
    int queued = 0;

    if (!usb_dev || !usb_dev->fifo || !event) {
        return -EINVAL;
    }

    spin_lock_irqsave(&usb_dev->fifo_lock, flags);
    if (USB_HAL_EVENT_TYPE_UPDATE == event->base.type) {
        /* Keep headroom for ENABLE/DISABLE control transitions; desktop_buf
         * already holds the newest frame pixels, so coalescing extra UPDATE
         * notifications when the queue is nearly full loses no image data. */
        if (kfifo_avail(usb_dev->fifo) >= 4 * rec_size) {
            (void)kfifo_in(usb_dev->fifo, event, rec_size);
            queued = 1;
        }
    } else {
        while (kfifo_avail(usb_dev->fifo) < rec_size &&
               kfifo_len(usb_dev->fifo) >= rec_size) {
            if (!kfifo_out(usb_dev->fifo, &dropped, rec_size))
                break;
        }
        if (kfifo_avail(usb_dev->fifo) >= rec_size) {
            (void)kfifo_in(usb_dev->fifo, event, rec_size);
            queued = 1;
        }
    }
    spin_unlock_irqrestore(&usb_dev->fifo_lock, flags);

    return queued ? 0 : -ENOSPC;
}

int usb_hal_dequeue_event(struct usb_hal_dev* usb_dev, struct usb_hal_event* event)
{
    unsigned long flags;
    const unsigned int rec_size = sizeof(*event);
    unsigned int out_len = 0;

    if (!usb_dev || !usb_dev->fifo || !event) {
        return 0;
    }

    spin_lock_irqsave(&usb_dev->fifo_lock, flags);
    if (kfifo_len(usb_dev->fifo) >= rec_size) {
        out_len = kfifo_out(usb_dev->fifo, event, rec_size);
        if (out_len != rec_size) {
            kfifo_reset(usb_dev->fifo);
            out_len = 0;
        }
    } else if (!kfifo_is_empty(usb_dev->fifo)) {
        kfifo_reset(usb_dev->fifo);
    }
    spin_unlock_irqrestore(&usb_dev->fifo_lock, flags);

    return (out_len == rec_size) ? 1 : 0;
}

int usb_hal_get_hpd_status(struct usb_hal* hal, u32* status)
{
    struct usb_hal_dev* usb_dev;
    if (!hal || !status) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    return usb_dev->hal_dev->funcs->get_hpd_status(usb_dev->udev, status);
}

int usb_hal_get_edid(struct usb_hal* hal, int block, u8* buf, u32 len)
{
    struct usb_hal_dev* usb_dev;
    if (!hal || !buf) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    return usb_dev->hal_dev->funcs->get_edid(usb_dev->udev, hal->misc_timing, hal->detail_count,
        hal->chip_id, hal->port_type, hal->sdram_type, block, buf, len);
}

static int usb_hal_check_mode_for_custom_mode(struct usb_hal_dev* usb_dev,struct usb_hal_video_mode* mode)
{
    int ret = 1;
    int i;

    for (i = 0; i < usb_dev->custom_mode_cnt; i++) {
        if ((usb_dev->custom_mode[i].width == mode->width) && (usb_dev->custom_mode[i].height == mode->height) \
            && (usb_dev->custom_mode[i].rate == mode->rate)) {
                ret = 0;
                break;
            }
    }

    return ret;
}

/* may be called multi times, can't record log */
int usb_hal_video_mode_valid(struct usb_hal* hal, struct usb_hal_video_mode* mode)
{
    struct usb_hal_dev* usb_dev;
    u32 min_sram_size, sram_size;
    u8 rate, vic = 0;
    u16 width, height;
    int ret;

    if (!hal || !mode) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;

    // first check custom mode. if check success, return success, otherwise continue check
    ret = usb_hal_check_mode_for_custom_mode(usb_dev, mode);
    if (!ret) {
        return ret;
    }

    // check w&h is supported
    width = (u16)mode->width;
    height = (u16)mode->height;
    rate = (u8)mode->rate;
    ret = usb_dev->hal_dev->funcs->get_mode_vic(width, height, rate, &vic);
    if (ret) {
        //dev_err(&usb_dev->udev->dev, "mode is invalid! width:%d height:%d", mode->width, mode->height);
        return ret;
    }

    // check chip's sram size
    // min pix size is 2 bytes in mem, sdram is divided 2 frames, so min sram size is w * h * 2 * 2
    min_sram_size = (((u32)(mode->width * mode->height)) << 2);
    sram_size =  SDRAM_TYPE_TO_SIZE(hal->sdram_type);
    if (min_sram_size > sram_size) {
        //dev_err(&usb_dev->udev->dev, "mode is invalid! width:%d height:%d chip_type:%d\n", mode->width, mode->height, hal->sdram_type);
        return -EINVAL;
    }

    return 0;
}

static int usb_hal_get_vic_for_cunstom_mode(struct usb_hal_dev* usb_dev, u16 width, u16 height, u8 rate, u8* vic)
{
    int ret = 1;
    int i;

    for (i = 0; i < usb_dev->custom_mode_cnt; i++) {
        if ((usb_dev->custom_mode[i].width == width) && (usb_dev->custom_mode[i].height == height) \
            && (usb_dev->custom_mode[i].rate == rate)) {
                *vic = usb_dev->custom_mode[i].vic;
                ret = 0;
                break;
            }
    }

    return ret;
}

int usb_hal_get_vic(struct usb_hal* hal, u16 width, u16 height, u8 rate, u8* vic)
{
    int ret;
    struct usb_hal_dev* usb_dev;
    if (!hal || !vic) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    ret = usb_hal_get_vic_for_cunstom_mode(usb_dev, width, height, rate, vic);
    if (!ret) {
        return ret;
    }

    return usb_dev->hal_dev->funcs->get_mode_vic(width, height, rate, vic);
}

static struct fourcc_format_desc* usb_hal_find_desc(u32 fourcc)
{
    int i;
    struct fourcc_format_desc* desc = NULL;
    for (i = 0; i < g_support_num; i++) {
        if (g_support_arr[i].fourcc == fourcc) {
            desc = &g_support_arr[i];
            break;
        }
    }

    return desc;
}

unsigned int usb_hal_get_bpp_by_fourcc(u32 fourcc)
{
    struct fourcc_format_desc* desc = usb_hal_find_desc(fourcc);
    return desc ? desc->bpp : 0;
}

int usb_hal_is_support_fourcc(u32 fourcc)
{
    struct fourcc_format_desc* desc = usb_hal_find_desc(fourcc);

    return desc ? 1 : 0;
}

int usb_hal_enable(struct usb_hal* hal, struct usb_hal_video_mode* mode, u32 fourcc)
{
    struct usb_hal_dev* usb_dev;
    struct usb_hal_event event;
    u8 color_in;
    struct fourcc_format_desc* desc;

    if (!hal || !mode) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;

    if (usb_hal_video_mode_valid(hal, mode)) {
        dev_err(&usb_dev->udev->dev, "mode is invalid! width:%d height:%d chip_type:%d\n", mode->width, mode->height, hal->sdram_type);
        return -EINVAL;
    }

    if (!usb_hal_is_support_fourcc(fourcc)) {
        dev_err(&usb_dev->udev->dev, "invalid fourcc:0x%x!\n", fourcc);
        return -EINVAL;
    }

    mutex_lock(&usb_dev->usb_buf.mutex);
    if (usb_dev->mode.width != mode->width ||
        usb_dev->mode.height != mode->height) {
        usb_dev->has_valid_frame = false;
        usb_dev->has_pending_damage = false;
        mutex_lock(&usb_dev->cursor_buf.mutex);
        usb_dev->old_cursor_buf.valid = false;
        mutex_unlock(&usb_dev->cursor_buf.mutex);
    }
    usb_dev->mode = *mode;
    usb_dev->drm_enabled = true;
    mutex_unlock(&usb_dev->usb_buf.mutex);

    desc = usb_hal_find_desc(fourcc);
    usb_dev->color_out = ((desc->bpp > 16) ? USB_HAL_COLOR_FORMAT_RGB888 : USB_HAL_COLOR_FORMAT_RGB565);
    //usb_dev->vpack_in = desc->vpack_in;
    usb_dev->vpack_in = USB_HAL_COLOR_FORMAT_YUV422;


    color_in = ((usb_dev->vpack_out << 4) | usb_dev->vpack_in);

    memset(&event, 0, sizeof(event));
    event.base.type = USB_HAL_EVENT_TYPE_ENABLE;
	event.base.length =  sizeof(event);
    event.para.enable.width = mode->width;
    event.para.enable.height = mode->height;
    event.para.enable.vic = mode->vic;
    event.para.enable.trans_mode = usb_dev->trans_mode;
    event.para.enable.color_in = color_in;
    event.para.enable.color_out = usb_dev->color_out;

    usb_hal_queue_event(usb_dev, &event);
	wake_up_interruptible(&usb_dev->wait_queue);
	up(&usb_dev->sema);

    return 0;
}

int usb_hal_disable(struct usb_hal* hal)
{
    struct usb_hal_dev* usb_dev;
    struct usb_hal_event event;
    if (!hal) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;

    mutex_lock(&usb_dev->usb_buf.mutex);
    usb_dev->drm_enabled = false;
    mutex_unlock(&usb_dev->usb_buf.mutex);

    memset(&event, 0, sizeof(event));
    event.base.type = USB_HAL_EVENT_TYPE_DISABLE;
	event.base.length =  sizeof(event);
    usb_hal_queue_event(usb_dev, &event);
	wake_up_interruptible(&usb_dev->wait_queue);
	up(&usb_dev->sema);

    return 0;
}

int usb_hal_is_disabled(struct usb_hal* hal)
{
    struct usb_hal_dev* usb_dev;

    if (!hal) {
        return 1;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    return (USB_HAL_DEV_STATE_DISABLED == usb_dev->state) ? 1 : 0;
}

#if 0
static void usb_hal_rgb32_to_bgr888_line(u8 *dbuf, u8 *sbuf, unsigned int pixels, int is_rgb)
{
	unsigned int x;

    if (is_rgb) {
        for (x = 0; x < pixels; x++) {
            *dbuf++ = *sbuf;
            *dbuf++ = *(sbuf + 1);
            *dbuf++ = *(sbuf + 2);
            sbuf += 4;
	    }
    } else {
        for (x = 0; x < pixels; x++) {
            *dbuf++ = *(sbuf + 2);
            *dbuf++ = *(sbuf + 1);
            *dbuf++ = *sbuf;
            sbuf += 4;
	    }
    }
	
}

int usb_hal_cpy_rgb32_to_rgb24(char* src, char* dst, int pitch, int width, int height, int is_rgb)
{
    size_t linepixels = width;
	size_t dst_len = linepixels * 3;
	unsigned y, lines = height;
	int cpy_len = 0;

	for (y = 0; y < lines; y++) {
		usb_hal_rgb32_to_bgr888_line(dst, src, linepixels, is_rgb);
		cpy_len += dst_len;
		src += pitch;
		dst += dst_len;
	}

	return cpy_len;
}

static void usb_hal_cpy_bgr24_to_rgb24(char* src, char* dst, int pix_cnt)
{
	int i;
	for (i = 0; i < pix_cnt; i++){
		dst[i * 3] = src[i * 3 + 2];
		dst[i * 3 + 1] = src[i * 3 + 1];
		dst[i * 3 + 2] = src[i * 3];
	}
}

static int usb_hal_rgb_copy(struct usb_hal_dev* usb_dev, u8* buf, int pitch, u32 len, struct fourcc_format_desc* desc)
{
    int cpy_len;
    struct usb_hal_buffer* usb_buf = &usb_dev->desktop_buf;

    if ((DRM_FORMAT_RGB565 == desc->fourcc) || (DRM_FORMAT_RGB888 == desc->fourcc)) {
        memcpy(usb_buf->buf, buf, len);
        cpy_len = len;
    } else if (DRM_FORMAT_BGR888 == desc->fourcc) {
        usb_hal_cpy_bgr24_to_rgb24(buf, usb_buf->buf, usb_dev->mode.width * usb_dev->mode.height);
        cpy_len = len;
    } else {
        int is_rgb;
        is_rgb = ((DRM_FORMAT_XRGB8888 == desc->fourcc) || (DRM_FORMAT_ARGB8888 == desc->fourcc)) ? 1 : 0;
        cpy_len = usb_hal_cpy_rgb32_to_rgb24(buf, usb_buf->buf, pitch, usb_dev->mode.width, usb_dev->mode.height, is_rgb);
    }

    return cpy_len;
}
#endif

static void cpy_yplane_to_yuv422p(struct yuv422p_pix* dst, u8* ybuf, int width, int height)
{
    int i, j;

    for (i = 0; i < height; i += 1) {
        for (j = 0; j < width; j += 2) {
            dst->y0 = *ybuf;
            dst->y1 = *(ybuf + 1);
            ybuf += 2;
            dst++;
        }
    }
}

static void cpy_uvplane_to_yuv422p(struct yuv422p_pix* dst, u8* uvbuf, int width, int height, int dy)
{
    int i, j;

    for (i = 0; i < height / dy; i += 1) {
        for (j = 0; j < width / 2; j += 1) {
            dst->u0 = *uvbuf;
            dst->v0 = *(uvbuf + 1);
            uvbuf += 2;
            dst += 1;
        }
        dst += ((dy - 1) * width / 2);
    }
}

static void cpy_u_v_plane_to_yuv422p(struct yuv422p_pix* dst, u8* ubuf, u8* vbuf, int width, int height, int dy)
{
    int i, j;

    for (i = 0; i < height / dy; i += 1) {
        for (j = 0; j < width / 2; j += 1) {
            dst->u0 = *ubuf;
            dst->v0 = *vbuf;
            ubuf++;
            vbuf++;
            dst += 1;
        }
        dst += ((dy - 1) * width / 2);
    }
}

static void scale_up_linear(struct yuv422p_pix* dst, int width, int height)
{
    int i, j;
    struct yuv422p_pix *top, *bottom, *cur, *row, *prev_row, *next_row;

    for (i = 1; i < height - 1; i += 2) {
        prev_row = dst + (i - 1) * width / 2;
        row = dst + i * width / 2;
        next_row = dst + (i + 1) * width / 2;
        for (j = 0; j < width / 2; j++) {
            cur = row + j;
            top = prev_row + j;
            bottom = next_row + j;

            cur->u0 = ((u16)top->u0 + (u16)bottom->u0) / 2;
            cur->v0 = ((u16)top->v0 + (u16)bottom->v0) / 2;
        }
    }

    // process last row
    cur = dst + (height - 1) * width / 2;
    top = dst + (height - 2) * width / 2;
    for (i = 0; i < width / 2; i++) {
        cur->u0 = top->u0;
        cur->v0 = top->v0;
        cur++;
        top++;
    }
}

static int usb_hal_cpy_nv16_to_yuv422p(struct usb_hal_dev* usb_dev, u8* buf, u32 len)
{
    int width, height;
    u8 *uv_start;
    struct usb_hal_buffer* usb_buf = &usb_dev->usb_buf;
    struct yuv422p_pix* dst;

    width = usb_dev->mode.width;
    height = usb_dev->mode.height;

    dst = (struct yuv422p_pix*)usb_buf->buf;
    cpy_yplane_to_yuv422p(dst, buf, width, height);

    uv_start = (buf + width * height);
    cpy_uvplane_to_yuv422p(dst, uv_start, width, height, 1);
    
    return len;
}

static int usb_hal_cpy_nv12_to_yuv422p(struct usb_hal_dev* usb_dev, u8* buf, u32 len)
{
    int width, height;
    u8 *uv_start;
    struct usb_hal_buffer* usb_buf = &usb_dev->usb_buf;
    struct yuv422p_pix* dst;

    width = usb_dev->mode.width;
    height = usb_dev->mode.height;

    dst = (struct yuv422p_pix*)usb_buf->buf;
    cpy_yplane_to_yuv422p(dst, buf, width, height);

    uv_start = (buf + width * height);
    cpy_uvplane_to_yuv422p(dst, uv_start, width, height, 2);
    scale_up_linear(dst, width, height);

    return width * height * 2;
}

static int usb_hal_cpy_yuv420_to_yuv422p(struct usb_hal_dev* usb_dev, u8* buf, u32 len)
{
    int width, height;
    u8 *ubuf, *vbuf;
    struct usb_hal_buffer* usb_buf = &usb_dev->usb_buf;
    struct yuv422p_pix* dst;

    width = usb_dev->mode.width;
    height = usb_dev->mode.height;

    dst = (struct yuv422p_pix*)usb_buf->buf;
    cpy_yplane_to_yuv422p(dst, buf, width, height);

    ubuf = (buf + width * height);
    vbuf = ubuf + width * height / 4;
    cpy_u_v_plane_to_yuv422p(dst, ubuf, vbuf, width, height, 2);
    scale_up_linear(dst, width, height);

    return width * height * 2;
}

static int usb_hal_yuv_copy(struct usb_hal_dev* usb_dev, u8* buf, u32 len, struct fourcc_format_desc* desc)
{
    int cpy_len;

    switch (desc->fourcc)
    {
        case DRM_FORMAT_NV16:
            cpy_len = usb_hal_cpy_nv16_to_yuv422p(usb_dev, buf, len);
            break;
        case DRM_FORMAT_NV24:
            break;
        case DRM_FORMAT_NV12:
            cpy_len = usb_hal_cpy_nv12_to_yuv422p(usb_dev, buf, len);
            break;
        case DRM_FORMAT_YUV420:
            cpy_len = usb_hal_cpy_yuv420_to_yuv422p(usb_dev, buf, len);
            break;
        case DRM_FORMAT_YUV422:
            break;
        default:
            break;
    }

    return cpy_len;
}

int usb_hal_update_frame(struct usb_hal* hal, u8* buf, int pitch, u32 len, u32 fourcc, int try_lock);

#if !defined(__KERNEL__) && !defined(MSDISP_TEST_HAS_MEMCPY_FROMIO)
#define memcpy_fromio(dst, src, count) memcpy((dst), (const void *)(src), (count))
#define __iomem
#endif

static void usb_hal_mark_damage_locked(struct usb_hal_dev *usb_dev,
                                       int x1, int y1, int x2, int y2)
{
    if (x1 >= x2 || y1 >= y2)
        return;

    if (!usb_dev->has_pending_damage) {
        usb_dev->pending_damage.left = x1;
        usb_dev->pending_damage.top = y1;
        usb_dev->pending_damage.right = x2;
        usb_dev->pending_damage.bottom = y2;
        usb_dev->has_pending_damage = true;
    } else {
        usb_dev->pending_damage.left = min(usb_dev->pending_damage.left, x1);
        usb_dev->pending_damage.top = min(usb_dev->pending_damage.top, y1);
        usb_dev->pending_damage.right = max(usb_dev->pending_damage.right, x2);
        usb_dev->pending_damage.bottom = max(usb_dev->pending_damage.bottom, y2);
    }
}

static void usb_hal_restore_old_cursor_locked(struct usb_hal_dev *usb_dev)
{
    struct usb_hal_cursor_buffer *c = &usb_dev->old_cursor_buf;
    int img_stride = usb_dev->mode.width * 4;
    int row;

    if (!c->valid)
        return;

    if (c->y1 >= 0 && c->x1 >= 0 &&
        c->y2 <= usb_dev->mode.height &&
        c->x2 <= usb_dev->mode.width &&
        c->y1 < c->y2 && c->x1 < c->x2) {
        u8 *pimage = usb_dev->desktop_buf.buf + c->y1 * img_stride + c->x1 * 4;
        u8 *pold = c->buf;
        size_t row_bytes = (size_t)(c->x2 - c->x1) * 4;

        for (row = c->y1; row < c->y2; row++) {
            memcpy(pimage, pold, row_bytes);
            pimage += img_stride;
            pold += row_bytes;
        }
        usb_hal_mark_damage_locked(usb_dev, c->x1, c->y1, c->x2, c->y2);
    }
    c->valid = false;
}

int usb_hal_update_frame_damage(struct usb_hal* hal, u8* buf, int pitch, u32 len,
                                u32 fourcc, int try_lock, bool is_iomem,
                                int x1, int y1, int x2, int y2)
{
    int row;
    int cpy_len = 0;
    u8 *p_dst;

    ktime_t start_time;
    ktime_t end_time;
    s64 elapsed_ms;
    struct usb_hal_dev* usb_dev;
    struct fourcc_format_desc* desc;
    struct usb_hal_event event;
    struct usb_hal_buffer* usb_buf;
    struct usb_device* udev;

    if (!hal || !buf) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    udev = usb_dev->udev;

    usb_buf = &usb_dev->usb_buf;
    desc = usb_hal_find_desc(fourcc);
    if (!desc) {
        return -EINVAL;
    }

    start_time = ktime_get();
    if (try_lock) {
        int ret;
        ret = mutex_trylock(&usb_buf->mutex);
        if (!ret) {
            usb_dev->stat.try_lock_fail++;
            end_time = ktime_get();
            elapsed_ms = ktime_to_ms(ktime_sub(end_time, start_time));
            if(elapsed_ms > 30) {
		        dev_info(&udev->dev, "usb_hal_update_frame  try_lock mutex_lock failed  Elapsed time: %lld ms\n", elapsed_ms);
	        }
            return -EBUSY;
        }
    } else {
        mutex_lock(&usb_buf->mutex);
    }

    /* Accept and cache scanout frames as soon as DRM has enabled the pipeline
     * (usb_dev->drm_enabled), even while the async USB_HAL_EVENT_TYPE_ENABLE
     * sequence (~150-200 ms) is still running in the HAL kthread. */
    if (!usb_dev->drm_enabled && usb_dev->state != USB_HAL_DEV_STATE_ENABLED) {
        usb_dev->stat.state_error++;
        mutex_unlock(&usb_buf->mutex);
        return -EPERM;
    }

    if (USB_HAL_COLOR_FORMAT_RGB == desc->color_fmt) {
        int mode_w = usb_dev->mode.width;
        int mode_h = usb_dev->mode.height;
        u64 row_bytes = (u64)mode_w * 4;
        u64 need = row_bytes * mode_h;
        bool full_copy;

        if (!mode_w || !mode_h ||
            pitch <= 0 || (u64)pitch < row_bytes ||
            (u64)len < (u64)pitch * (mode_h - 1) + row_bytes ||
            need > USB_HAL_BUF_SIZE) {
            usb_dev->stat.state_error++;
            mutex_unlock(&usb_buf->mutex);
            dev_warn_ratelimited(&udev->dev, "drop frame: pitch:%d len:%u mode:%dx%d\n",
                                 pitch, len, mode_w, mode_h);
            return -EINVAL;
        }

        /* Force a full copy whenever desktop_buf does not yet hold a complete
         * baseline frame (initial modeset, resolution switch, resume). */
        if (!usb_dev->has_valid_frame || x1 < 0 || y1 < 0 ||
            x2 <= x1 || y2 <= y1) {
            x1 = 0;
            y1 = 0;
            x2 = mode_w;
            y2 = mode_h;
        } else {
            x1 = max(0, min(x1, mode_w));
            y1 = max(0, min(y1, mode_h));
            x2 = max(0, min(x2, mode_w));
            y2 = max(0, min(y2, mode_h));
            if (x1 >= x2 || y1 >= y2) {
                mutex_unlock(&usb_buf->mutex);
                return 0;
            }
        }

        full_copy = (x1 == 0 && y1 == 0 && x2 == mode_w && y2 == mode_h);

        mutex_lock(&usb_dev->cursor_buf.mutex);
        if (full_copy) {
            usb_dev->old_cursor_buf.valid = false;
        } else {
            /* Strip any software-composited cursor from desktop_buf before
             * patching a partial damage sub-rectangle so old cursor pixels
             * outside [x1..x2, y1..y2] never stay burned into desktop_buf. */
            usb_hal_restore_old_cursor_locked(usb_dev);
        }
        mutex_unlock(&usb_dev->cursor_buf.mutex);

        if (full_copy && pitch == mode_w * 4) {
            if (is_iomem)
                memcpy_fromio(usb_dev->desktop_buf.buf,
                              (const void __iomem *)buf, need);
            else
                memcpy(usb_dev->desktop_buf.buf, buf, need);
        } else {
            size_t clip_row_bytes = (size_t)(x2 - x1) * 4;
            const u8 *p_src = buf + (size_t)y1 * pitch + (size_t)x1 * 4;

            p_dst = usb_dev->desktop_buf.buf +
                    ((size_t)y1 * mode_w + (size_t)x1) * 4;
            for (row = y1; row < y2; row++) {
                if (is_iomem)
                    memcpy_fromio(p_dst, (const void __iomem *)p_src,
                                  clip_row_bytes);
                else
                    memcpy(p_dst, p_src, clip_row_bytes);
                p_dst += mode_w * 4;
                p_src += pitch;
            }
        }

        usb_hal_mark_damage_locked(usb_dev, x1, y1, x2, y2);
        cpy_len = (int)need;
    } else {
        u8 *yuv_src = buf;

        if (!usb_dev->mode.width || !usb_dev->mode.height ||
            (u64)usb_dev->mode.width * usb_dev->mode.height * 2 > USB_HAL_BUF_SIZE) {
            usb_dev->stat.state_error++;
            mutex_unlock(&usb_buf->mutex);
            return -EINVAL;
        }
        if (is_iomem) {
            if (len > USB_HAL_BUF_SIZE) {
                usb_dev->stat.state_error++;
                mutex_unlock(&usb_buf->mutex);
                return -EINVAL;
            }
            memcpy_fromio(usb_dev->desktop_buf.buf,
                          (const void __iomem *)buf, len);
            yuv_src = usb_dev->desktop_buf.buf;
        }
        mutex_lock(&usb_dev->cursor_buf.mutex);
        usb_dev->old_cursor_buf.valid = false;
        mutex_unlock(&usb_dev->cursor_buf.mutex);
        cpy_len = usb_hal_yuv_copy(usb_dev, yuv_src, len, desc);
        usb_hal_mark_damage_locked(usb_dev, 0, 0,
                                   usb_dev->mode.width, usb_dev->mode.height);
    }

    usb_dev->desktop_buf.len = cpy_len;
    usb_dev->has_valid_frame = true;
    mutex_unlock(&usb_buf->mutex);

    memset(&event, 0, sizeof(event));
    event.base.type = USB_HAL_EVENT_TYPE_UPDATE;
    event.base.length = sizeof(event);
    event.para.update.len = cpy_len;
    usb_hal_queue_event(usb_dev, &event);
	wake_up_interruptible(&usb_dev->wait_queue);
	up(&usb_dev->sema);

    return 0;
}

int usb_hal_update_frame_iomem(struct usb_hal* hal, u8* buf, int pitch, u32 len, u32 fourcc, int try_lock, bool is_iomem)
{
    return usb_hal_update_frame_damage(hal, buf, pitch, len, fourcc, try_lock,
                                       is_iomem, -1, -1, -1, -1);
}

int usb_hal_update_frame(struct usb_hal* hal, u8* buf, int pitch, u32 len, u32 fourcc, int try_lock)
{
    return usb_hal_update_frame_damage(hal, buf, pitch, len, fourcc, try_lock,
                                       false, -1, -1, -1, -1);
}

bool usb_hal_find_valid_pixman(u8* buf, int stride, int len)
{
    int index;
    u8 *pbuf = buf;
    for(index = 0; index < len; index++){
        if(pbuf[3] >= 64)
        {
            return true;
        }
        pbuf += stride;
    }
    return false;
}

int usb_hal_cursor_set(struct usb_hal* hal, u8* buf)
{
    u8 *pbuf;
    int x, y;
    int x1 = 0, y1 = 0, x2 = USB_HAL_CURSOR_WIDTH, y2 = USB_HAL_CURSOR_HEIGHT;
    struct usb_hal_dev* usb_dev;
    struct usb_hal_event event;
        
    if (!hal) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;

    /* Always cache the cursor bitmap into cursor_buf even if usb_dev->state
     * is not yet USB_HAL_DEV_STATE_ENABLED (e.g. during initial atomic modeset
     * when drm_atomic_helper_commit_planes runs before or concurrently with
     * the async USB_HAL_EVENT_TYPE_ENABLE handler). Otherwise the initial
     * cursor bitmap is dropped with -EPERM and never re-uploaded until the
     * cursor shape changes. */
    mutex_lock(&usb_dev->cursor_buf.mutex);
	if (NULL == buf){
		usb_dev->cursor_buf.valid = false;
		mutex_unlock(&usb_dev->cursor_buf.mutex);
		if (usb_dev->state == USB_HAL_DEV_STATE_ENABLED) {
			memset(&event, 0, sizeof(event));
			event.base.type = USB_HAL_EVENT_TYPE_UPDATE;
			event.base.length = sizeof(event);
			usb_hal_queue_event(usb_dev, &event);
			wake_up_interruptible(&usb_dev->wait_queue);
			up(&usb_dev->sema);
		}
		return 0;
	}

    memcpy(usb_dev->cursor_buf.buf, buf, USB_HAL_CURSOR_BUF_SIZE);
 
    pbuf = buf;
    for (x = 0; x < USB_HAL_CURSOR_WIDTH; x++) {
        if(usb_hal_find_valid_pixman(pbuf, 256, USB_HAL_CURSOR_HEIGHT))
        {
            x1 = x;
            break;
        }
        pbuf += 4;
    }

    pbuf = buf + (USB_HAL_CURSOR_WIDTH - 1) * 4;
    for (x = USB_HAL_CURSOR_WIDTH; x > x1; x--) {
        if(usb_hal_find_valid_pixman(pbuf, 256, USB_HAL_CURSOR_HEIGHT))
        {
            x2 = min(x + 1, USB_HAL_CURSOR_WIDTH);
            break;
        }
        pbuf -= 4;
    }
	
	if (x1 >= x2) {
    	usb_dev->cursor_buf.valid = false;
        mutex_unlock(&usb_dev->cursor_buf.mutex);
        return 0;
    }
	

    pbuf = buf + (x1 * 4);
    for (y = 0; y < USB_HAL_CURSOR_HEIGHT; y++) {
        if(usb_hal_find_valid_pixman(pbuf, 4, x2 - x1))
        {
            y1 = y;
            break;
        }
        pbuf += USB_HAL_CURSOR_WIDTH * 4;
    }

    pbuf = buf + USB_HAL_CURSOR_WIDTH * USB_HAL_CURSOR_HEIGHT * 4 - (USB_HAL_CURSOR_WIDTH - x1) * 4;
    for (y = USB_HAL_CURSOR_HEIGHT; y > y1; y--) {
        if(usb_hal_find_valid_pixman(pbuf, 4, x2 - x1))
        {
            y2 = min(y + 1, USB_HAL_CURSOR_HEIGHT);
            break;
        }
        pbuf -= USB_HAL_CURSOR_WIDTH * 4;
    }   

	if (y1 >= y2) {
		usb_dev->cursor_buf.valid = false;
        mutex_unlock(&usb_dev->cursor_buf.mutex);
        return 0;
	}
    
    //printk("x1 x2 y1 y2:%d %d %d %d\n", x1, x2, y1, y2);

    usb_dev->cursor_buf.x1 = x1;
    usb_dev->cursor_buf.x2 = x2;
    usb_dev->cursor_buf.y1 = y1;
    usb_dev->cursor_buf.y2 = y2;
    usb_dev->cursor_buf.valid = true;

    mutex_unlock(&usb_dev->cursor_buf.mutex);

    if (usb_dev->state == USB_HAL_DEV_STATE_ENABLED) {
        atomic_set(&usb_dev->mouse_moving, 1);
        wake_up_interruptible(&usb_dev->wait_queue);
        up(&usb_dev->sema);
    }

    return 0;
}

int usb_hal_cursor_move(struct usb_hal* hal, int x, int y)
{
    struct usb_hal_dev* usb_dev;

    if (!hal) {
       return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;

    mutex_lock(&usb_dev->cursor_buf.mutex);
    usb_dev->cursor_buf.x = x;
    usb_dev->cursor_buf.y = y;
    if (usb_dev->state == USB_HAL_DEV_STATE_ENABLED) {
        atomic_set(&usb_dev->mouse_moving, 1); 
    }
    usb_dev->mouse_updatetime = ktime_get();
    mutex_unlock(&usb_dev->cursor_buf.mutex);

    if (usb_dev->state == USB_HAL_DEV_STATE_ENABLED) {
        wake_up_interruptible(&usb_dev->wait_queue);
        up(&usb_dev->sema);
    } else {
        usb_dev->stat.state_error++;
    }

    return 0;
}


int usb_hal_add_custom_mode(struct usb_hal* hal, int width, int height, int rate, unsigned char vic)
{
    struct usb_hal_dev* usb_dev;

    if (!hal) {
        return -EINVAL;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    if (usb_dev->custom_mode_cnt >= USB_HAL_MAX_CUSTOM_MODE) {
        return -ERANGE;
    }

    usb_dev->custom_mode[usb_dev->custom_mode_cnt].width = width;
    usb_dev->custom_mode[usb_dev->custom_mode_cnt].height = height;
    usb_dev->custom_mode[usb_dev->custom_mode_cnt].rate = rate;
    usb_dev->custom_mode[usb_dev->custom_mode_cnt].vic = vic;
    usb_dev->custom_mode_cnt++;

    return 0;
}

void usb_hal_clear_custom_modes(struct usb_hal* hal)
{
    struct usb_hal_dev* usb_dev;

    if (!hal) {
        return;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    memset(usb_dev->custom_mode, 0, sizeof(usb_dev->custom_mode));
    usb_dev->custom_mode_cnt = 0;
}

static void usb_hal_free_buf(struct usb_hal_dev* usb_dev)
{
    if (!usb_dev->usb_buf.buf) {
        return;
    }

	switch (usb_dev->usb_buf.type) {
		case USB_HAL_BUF_TYPE_USB:
			usb_free_coherent(usb_dev->udev, usb_dev->usb_buf.size, usb_dev->usb_buf.buf, usb_dev->usb_buf.dma_addr);

            if (usb_dev->cursor_buf.buf)  vfree(usb_dev->cursor_buf.buf);
            if (usb_dev->old_cursor_buf.buf)  vfree(usb_dev->old_cursor_buf.buf);
            if (usb_dev->desktop_buf.buf)  vfree(usb_dev->desktop_buf.buf);
            if (usb_dev->image_buf.buf)  vfree(usb_dev->image_buf.buf);
			break;
		case USB_HAL_BUF_TYPE_VMALLOC:
			if (usb_dev->usb_buf.chunk_buf) {
				if (usb_dev->usb_buf.chunk_is_coherent)
					usb_free_coherent(usb_dev->udev, USB_HAL_CHUNK_SIZE,
							  usb_dev->usb_buf.chunk_buf,
							  usb_dev->usb_buf.chunk_dma);
				else
					kfree(usb_dev->usb_buf.chunk_buf);
				usb_dev->usb_buf.chunk_buf = NULL;
				usb_dev->usb_buf.chunk_is_coherent = false;
			}
			if (usb_dev->usb_buf.sgt) {
				sg_free_table(usb_dev->usb_buf.sgt);
				kfree(usb_dev->usb_buf.sgt);
				usb_dev->usb_buf.sgt = NULL;
			}
			vfree(usb_dev->usb_buf.buf);

            if (usb_dev->cursor_buf.buf)  vfree(usb_dev->cursor_buf.buf);
            if (usb_dev->old_cursor_buf.buf)  vfree(usb_dev->old_cursor_buf.buf);
            if (usb_dev->desktop_buf.buf)  vfree(usb_dev->desktop_buf.buf);
            if (usb_dev->image_buf.buf)  vfree(usb_dev->image_buf.buf);
			break;
		default:
			break;
	}
	usb_dev->usb_buf.buf = NULL;
    usb_dev->desktop_buf.buf = NULL;
   	usb_dev->cursor_buf.buf = NULL;
    usb_dev->old_cursor_buf.buf = NULL;
    usb_dev->image_buf.buf = NULL;
    if (usb_dev->yuv_row_buf) {
        kfree(usb_dev->yuv_row_buf);
        usb_dev->yuv_row_buf = NULL;
    }
}

static int usb_dev_vmalloc_image(struct usb_hal_dev* usb_dev)
{
	int ret = 0;
    struct usb_device* udev = usb_dev->udev;

    usb_dev->cursor_buf.valid = false;
    usb_dev->old_cursor_buf.valid = false;

	atomic_set(&usb_dev->mouse_moving, 0);
    usb_dev->update_time = ktime_get();

	usb_dev->cursor_buf.buf = vmalloc(USB_HAL_CURSOR_BUF_SIZE);
	if (!usb_dev->cursor_buf.buf) {
		dev_err(&udev->dev, "cursor_buf1 vmalloc failed!\n");
		ret = -ENOMEM;
		goto fail;
	}
    memset(usb_dev->cursor_buf.buf, 0, USB_HAL_CURSOR_BUF_SIZE);

	usb_dev->old_cursor_buf.buf = vmalloc(USB_HAL_CURSOR_BUF_SIZE);
	if (!usb_dev->old_cursor_buf.buf) {
		dev_err(&udev->dev, "cursor_buf2 vmalloc failed!\n");
		ret = -ENOMEM;
		goto fail;
	}
    memset(usb_dev->old_cursor_buf.buf, 0, USB_HAL_CURSOR_BUF_SIZE);

    usb_dev->desktop_buf.buf = vmalloc(USB_HAL_BUF_SIZE);
	if (!usb_dev->desktop_buf.buf) {
		dev_err(&udev->dev, "desktop_buf vmalloc failed!\n");
		ret = -ENOMEM;
		goto fail;
	}
	memset(usb_dev->desktop_buf.buf, 0, USB_HAL_BUF_SIZE);

    usb_dev->image_buf.buf = vmalloc(USB_HAL_BUF_SIZE);
	if (!usb_dev->image_buf.buf) {
		dev_err(&udev->dev, "image_buf vmalloc failed!\n");
		ret = -ENOMEM;
		goto fail;
	}
	memset(usb_dev->image_buf.buf, 0, USB_HAL_BUF_SIZE);

	usb_dev->yuv_row_buf = kmalloc_array(USB_HAL_MAX_ROW_PAIRS,
					     sizeof(__le32), GFP_KERNEL);
	if (!usb_dev->yuv_row_buf) {
		dev_err(&udev->dev, "yuv_row_buf kmalloc failed!\n");
		ret = -ENOMEM;
		goto fail;
	}

	if (!ret) {
		goto success;
	}

fail:
    if (usb_dev->yuv_row_buf) {
		kfree(usb_dev->yuv_row_buf);
		usb_dev->yuv_row_buf = NULL;
    }
    if (usb_dev->cursor_buf.buf) {
		vfree(usb_dev->cursor_buf.buf);
		usb_dev->cursor_buf.buf = NULL;        
    }

    if (usb_dev->old_cursor_buf.buf) {
		vfree(usb_dev->old_cursor_buf.buf);
		usb_dev->old_cursor_buf.buf = NULL;        
    }

    if (usb_dev->desktop_buf.buf) {
		vfree(usb_dev->desktop_buf.buf);
		usb_dev->desktop_buf.buf = NULL;
	}

    if (usb_dev->image_buf.buf) {
		vfree(usb_dev->image_buf.buf);
		usb_dev->image_buf.buf = NULL;
	}
	
success:
    return ret;
}

static int usb_dev_vmalloc_usb(struct usb_hal_dev* usb_dev)
{
	int ret = 0;
	int i;
	struct page **pages = NULL;
	unsigned int num_pages;
    struct usb_device* udev = usb_dev->udev;

	usb_dev->usb_buf.buf = vmalloc(USB_HAL_BUF_SIZE);
	if (!usb_dev->usb_buf.buf) {
		dev_err(&udev->dev, "vmalloc failed!\n");
		ret = -ENOMEM;
		goto fail;
	}
    memset(usb_dev->usb_buf.buf, 0, USB_HAL_BUF_SIZE);

	usb_dev->usb_buf.sgt = (struct sg_table* )kmalloc(sizeof(struct sg_table), GFP_KERNEL);
	if (!usb_dev->usb_buf.sgt) {
		dev_err(&udev->dev, "kmalloc sgt failed!\n");
		ret = -ENOMEM;
		goto fail;
	} 

	num_pages = (USB_HAL_BUF_SIZE >> PAGE_SHIFT);
	pages = kmalloc(sizeof(struct page*) * num_pages, GFP_KERNEL);
	if (!pages) {
		dev_err(&udev->dev, "kmalloc pages failed!\n");
		ret = -ENOMEM;
		goto fail;
	}

	for (i = 0; i < num_pages; i++) {
		pages[i] = vmalloc_to_page(usb_dev->usb_buf.buf + i * PAGE_SIZE);
	}

	ret = sg_alloc_table_from_pages(usb_dev->usb_buf.sgt, pages, num_pages, 0, USB_HAL_BUF_SIZE, 0);
	if (ret) {
		dev_err(&udev->dev, "alloc table from pages failed!\n");
		goto fail;
	}

	/* Allocate a 64 KB transfer bounce buffer so the VMALLOC fallback path
	 * splits bulk transfers into the same 64 KB chunks as the coherent USB
	 * path, avoiding -110/ETIMEDOUT chip stalls and sg_tablesize==0 failures. */
	usb_dev->usb_buf.chunk_buf = usb_alloc_coherent(udev, USB_HAL_CHUNK_SIZE,
							GFP_KERNEL,
							&usb_dev->usb_buf.chunk_dma);
	if (usb_dev->usb_buf.chunk_buf) {
		usb_dev->usb_buf.chunk_is_coherent = true;
	} else {
		usb_dev->usb_buf.chunk_buf = kmalloc(USB_HAL_CHUNK_SIZE, GFP_KERNEL);
		if (!usb_dev->usb_buf.chunk_buf) {
			dev_err(&udev->dev, "alloc 64KB chunk_buf failed!\n");
			sg_free_table(usb_dev->usb_buf.sgt);
			ret = -ENOMEM;
			goto fail;
		}
		usb_dev->usb_buf.chunk_is_coherent = false;
	}
	goto success;

fail:
	usb_dev->usb_buf.size = 0;
	usb_dev->usb_buf.len = 0;

	if (usb_dev->usb_buf.buf) {
		vfree(usb_dev->usb_buf.buf);
		usb_dev->usb_buf.buf = NULL;
	}

	if (usb_dev->usb_buf.sgt) {
		kfree(usb_dev->usb_buf.sgt);
		usb_dev->usb_buf.sgt = NULL;
	}
	
success:
	if (pages) {
		kfree(pages);
	}
	
	return ret;
}

static int usb_dev_alloc_buf(struct usb_hal_dev* usb_dev)
{
    struct usb_device* udev = usb_dev->udev;
	int ret = 0;

    ret = usb_dev_vmalloc_image(usb_dev);
	if (ret)
		return ret;

	usb_dev->usb_buf.size = USB_HAL_BUF_SIZE;
	usb_dev->usb_buf.len = USB_HAL_BUF_DEF_LEN;
	usb_dev->usb_buf.buf = usb_alloc_coherent(udev, USB_HAL_BUF_SIZE, GFP_KERNEL,
                     &usb_dev->usb_buf.dma_addr);
    if (usb_dev->usb_buf.buf) {
		usb_dev->usb_buf.type = USB_HAL_BUF_TYPE_USB;
		dev_info(&udev->dev, "buf type usb\n");
        return 0;
    }

	ret = usb_dev_vmalloc_usb(usb_dev);
	if (!ret) {
		usb_dev->usb_buf.type = USB_HAL_BUF_TYPE_VMALLOC;
		dev_info(&udev->dev, "buf type vmalloc (64KB chunked)\n");
		return 0;
	}

	if (usb_dev->cursor_buf.buf) {
		vfree(usb_dev->cursor_buf.buf);
		usb_dev->cursor_buf.buf = NULL;
	}
	if (usb_dev->old_cursor_buf.buf) {
		vfree(usb_dev->old_cursor_buf.buf);
		usb_dev->old_cursor_buf.buf = NULL;
	}
	if (usb_dev->desktop_buf.buf) {
		vfree(usb_dev->desktop_buf.buf);
		usb_dev->desktop_buf.buf = NULL;
	}
	if (usb_dev->image_buf.buf) {
		vfree(usb_dev->image_buf.buf);
		usb_dev->image_buf.buf = NULL;
	}
	if (usb_dev->yuv_row_buf) {
		kfree(usb_dev->yuv_row_buf);
		usb_dev->yuv_row_buf = NULL;
	}
    usb_dev->usb_buf.buf = NULL;
	usb_dev->usb_buf.size = 0;
	usb_dev->usb_buf.len = 0;
	return -ENOMEM;
}

static struct device * usb_hal_intf_get_dma_device(struct usb_interface *intf)
{
#if KERNEL_VERSION(4, 12, 0) <= LINUX_VERSION_CODE
	struct usb_device *udev = interface_to_usbdev(intf);
	struct device *dmadev;

	if (!udev->bus)
		return NULL;

	dmadev = get_device(udev->bus->sysdev);
	if (!dmadev || !dmadev->dma_mask) {
		put_device(dmadev);
		return NULL;
	}

	return dmadev;
#else
	return NULL;
#endif
}

static int usb_hal_resolve_port_type_override(const char *param_str, u16 vid, u16 pid)
{
	const char *p = param_str;
	int default_override = -1;

	if (!p || !*p)
		return -1;

	while (*p) {
		char tok[64];
		size_t len = 0;
		const char *comma;
		unsigned int m_vid = 0, m_pid = 0;
		int val = -1;
		char trailing = 0;

		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;
		if (!*p)
			break;

		comma = strchr(p, ',');
		len = comma ? (size_t)(comma - p) : strlen(p);
		while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
				   p[len - 1] == '\n' || p[len - 1] == '\r'))
			len--;

		if (len > 0 && len < sizeof(tok)) {
			memcpy(tok, p, len);
			tok[len] = '\0';

			if (strchr(tok, ':')) {
				if (sscanf(tok, "%x:%x:%d%c", &m_vid, &m_pid, &val, &trailing) == 3 &&
				    m_vid <= 0xffff && m_pid <= 0xffff) {
					if ((u16)m_vid == vid && (u16)m_pid == pid)
						return val;
				}
			} else {
				if (sscanf(tok, "%d%c", &val, &trailing) == 1)
					default_override = val;
			}
		}

		if (!comma)
			break;
		p = comma + 1;
	}

	return default_override;
}

int usb_hal_set_port_type(struct usb_hal* usb_hal, int new_port_type)
{
	struct usb_hal_dev* usb_dev;
	struct usb_device* udev;
	int ret;

	if (!usb_hal)
		return -EINVAL;

	usb_dev = (struct usb_hal_dev*)usb_hal->private;
	udev = usb_dev->udev;

	if (new_port_type < 0 || new_port_type >= VIDEO_PORT_MAX) {
		dev_err(&udev->dev, "port_type override %d out of range (0-%d)\n",
			new_port_type, VIDEO_PORT_MAX - 1);
		return -EINVAL;
	}

	dev_info(&udev->dev, "video port type overridden: %d -> %d\n",
		 usb_hal->port_type, new_port_type);
	usb_hal->port_type = (u8)new_port_type;

	/* Push the override into MS9132_XDATA_REG_VIDEO_PORT (xdata 0x31) too:
	 * on-chip firmware reads this volatile register when programming its
	 * video timing generator during the enable sequence. */
	ret = usb_dev->hal_dev->funcs->xdata_write_byte(udev,
			MS9132_XDATA_REG_VIDEO_PORT, (u8)new_port_type);
	if (ret) {
		dev_err(&udev->dev, "write video port register failed! ret=%d\n", ret);
		return -ENOENT;
	}

	return 0;
}

static int usb_dev_hal_init(struct usb_hal* usb_hal)
{
	int ret = 0;
	int resolved_port_override;
    struct usb_hal_dev* usb_dev = (struct usb_hal_dev*)usb_hal->private;
	struct usb_device *udev = usb_dev->udev;

	ret = usb_dev->hal_dev->funcs->get_chip_id(udev, &usb_hal->chip_id);
	if (ret) {
		dev_err(&udev->dev, "get chip id failed! ret=%d\n", ret);
		return -ENOENT;
	}

	ret = usb_dev->hal_dev->funcs->get_port_type(udev, &usb_hal->port_type);
	if (ret) {
		dev_err(&udev->dev, "get video port type failed! ret=%d\n", ret);
		return -ENOENT;
	}

	/* Some dongles report a bogus VIDEO_PORT_* in the chip's port register
	 * (e.g. 534d:6021 / MS912C reports 1 = SVIDEO on a physical VGA adapter).
	 * Resolve global or VID:PID-scoped port_type= rules so multi-adapter
	 * setups (such as an MS9132 HDMI monitor + an MS912C VGA dongle) only
	 * override the targeted device. */
	resolved_port_override = usb_hal_resolve_port_type_override(
		port_type_param,
		le16_to_cpu(udev->descriptor.idVendor),
		le16_to_cpu(udev->descriptor.idProduct));
	if (resolved_port_override >= 0) {
		ret = usb_hal_set_port_type(usb_hal, resolved_port_override);
		if (ret)
			return ret;
	}

	ret = usb_dev->hal_dev->funcs->get_sdram_type(udev, &usb_hal->sdram_type);
	if (ret) {
		dev_err(&udev->dev, "get sdram type failed! ret=%d\n", ret);
		return -ENOENT;
	}

    if (VIDEO_PORT_CVBS_SVIDEO == usb_hal->port_type) {
        ret = usb_hal_add_custom_mode(usb_hal, 720, 480, 60, _VFMT_CEA_02_720x480P_60HZ);
        if (ret) {
            dev_err(&udev->dev, "add 720*480 failed! ret=%d\n", ret);
        }
    }

	return usb_dev->hal_dev->funcs->init_dev(udev, usb_hal->chip_id, usb_hal->port_type, usb_hal->sdram_type);
}

struct usb_hal* usb_hal_init(struct usb_interface *interface, const struct usb_device_id *id, struct kfifo* fifo, u32 index)
{
    struct usb_device *udev = interface_to_usbdev(interface);
    struct usb_hal* usb_hal = NULL;
    struct usb_hal_dev* usb_dev = NULL;
    char name[32];
    int ret = 0;

    if (!interface || !id || !fifo) {
        printk("%s: null pointer!\n", __func__);
        return NULL;
    }

    usb_hal = kzalloc(sizeof(*usb_hal), GFP_KERNEL);
    if (!usb_hal) {
        dev_err(&udev->dev, "kzalloc usb_hal failed!\n");
        goto err;
    }

    usb_dev = kzalloc(sizeof(*usb_dev), GFP_KERNEL);
    if (!usb_dev) {
        dev_err(&udev->dev, "kzalloc usb_hal_dev failed!\n");
        goto err;
    }

    usb_dev->hal_dev = msdisp_hal_find_dev(id, udev);
    if (!usb_dev->hal_dev) {
        dev_err(&udev->dev, "Can't find hal dev! vid=0x%x pid=0x%x\n", id->idVendor, id->idProduct);
        goto err;
    }

    usb_hal->private = usb_dev;
    usb_hal->interface = interface;

    usb_dev->udev = udev;
    usb_dev->hal = usb_hal;
    usb_dev->fifo = fifo;
    usb_dev->index = index;
    usb_dev->vpack_out = USB_HAL_COLOR_FORMAT_YUV422;
    usb_dev->trans_mode = USB_HAL_TRANS_MODE_MANUAL_BLOCK;
    usb_dev->state = USB_HAL_DEV_STATE_UNKNOWN;



	usb_dev->dma_dev = usb_hal_intf_get_dma_device(interface);
	if (!usb_dev->dma_dev)
		dev_warn(&udev->dev, "buffer sharing not supported"); /* not an error */

    ret = usb_dev_hal_init(usb_hal);
	if (ret) {
		dev_err(&udev->dev, "usb dev hal init failed! ret=%d\n", ret);
        goto err;
	} else {
		dev_info(&udev->dev, "chip id:0x%x port:0x%x sdram:0x%x speed:%s\n",
			 usb_hal->chip_id, usb_hal->port_type, usb_hal->sdram_type,
			 usb_speed_string(udev->speed));
		if (udev->speed < USB_SPEED_SUPER) {
			dev_warn(&udev->dev,
				 "enumerated at %s (<5 Gbps SuperSpeed); 1080p full-frame updates will be bus-limited (~8-10 FPS). Reconnect USB-C cable firmly if the port assigned all high-speed lanes to DisplayPort.\n",
				 usb_speed_string(udev->speed));
		}
	}

    ret = usb_dev_alloc_buf(usb_dev);
    if (ret) {
        dev_err(&udev->dev, "alloc buf failed!\n");
		goto err;
    }

    usb_dev->state = USB_HAL_DEV_STATE_UNKNOWN;
	usb_dev->bus_status = MS9132_USB_BUS_STATUS_NORMAL;

    mutex_init(&usb_dev->usb_buf.mutex);
    mutex_init(&usb_dev->cursor_buf.mutex);
    spin_lock_init(&usb_dev->fifo_lock);
    
    sema_init(&usb_dev->sema, 1);
    init_waitqueue_head(&usb_dev->wait_queue);
    init_waitqueue_head(&usb_dev->suspend_wq);
    init_completion(&usb_dev->thread_done);

    memset(name, 0, 32);
	snprintf(name, 32, "msdisp%d_send", index);
	usb_dev->thread_run_flag = 1;
	usb_dev->thread = kthread_run(usb_hal_state_machine_entry, usb_hal, name);
	if (IS_ERR(usb_dev->thread)) {
		ret = PTR_ERR(usb_dev->thread);
		usb_dev->thread = NULL;
		dev_err(&udev->dev, "kthread_run failed! ret=%d\n", ret);
		usb_hal_free_buf(usb_dev);
		goto err;
	}

	usb_hal_sysfs_init(interface);
    goto out;

err:
    if (usb_dev && usb_dev->dma_dev) {
		put_device(usb_dev->dma_dev);
    }

    if (usb_dev) {
        kfree(usb_dev);
        usb_dev = NULL;
    }

    if (usb_hal) {
        kfree(usb_hal);
        usb_hal = NULL;
    }

out:
    printk("init usb_hal%d %s!\n", index, usb_hal ? "success" : "failed");
    return usb_hal;
}

void usb_hal_destroy(struct usb_hal* hal)
{
    struct usb_hal_dev* usb_dev = (struct usb_hal_dev*)hal->private;
    struct usb_interface *interface = hal->interface;
    int index = usb_dev->index;

    if (usb_dev->thread) {
        usb_hal_stop_thread(usb_dev);
        wait_for_completion(&usb_dev->thread_done);
        usb_dev->thread = NULL;
    }

	usb_hal_sysfs_exit(interface);
    mutex_lock(&usb_dev->usb_buf.mutex);
    usb_hal_free_buf(usb_dev);
	mutex_unlock(&usb_dev->usb_buf.mutex);
    if (usb_dev->dma_dev) {
		put_device(usb_dev->dma_dev);
	}
    kfree(usb_dev);
    kfree(hal);
	
	printk("dstroy usb_hal%d success!\n", index);
}

void usb_hal_init_gpio(struct usb_hal* hal)
{
    uint8_t value;
    uint8_t chip_id;
    struct usb_hal_dev* usb_dev;
    usb_dev = (struct usb_hal_dev*)hal->private;

    usb_dev->hal_dev->funcs->get_chip_id(usb_dev->udev, &chip_id);

    if (CHIP_ID_9132 == chip_id) {
        usb_dev->hal_dev->funcs->sfr_read_byte(usb_dev->udev, 0xB0, &value);
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xB0, (value & ~0x04));
        usb_dev->hal_dev->funcs->sfr_read_byte(usb_dev->udev, 0xA0, &value);
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xA0, (value | 0x04));

        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xC7, 0xD1);
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xC8, 0xC0);
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xCA, 0x00);         

        usb_dev->hal_dev->funcs->xdata_read_byte(usb_dev->udev, 0xF01F, &value);
        value |= 0x10;
        value &= ~0x80;
        usb_dev->hal_dev->funcs->xdata_write_byte(usb_dev->udev, 0xF01F, value);
    } else {
        usb_dev->hal_dev->funcs->sfr_read_byte(usb_dev->udev, 0xB0, &value);
        value |= 0xDC;
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xB0, value);

        usb_dev->hal_dev->funcs->sfr_read_byte(usb_dev->udev, 0xA0, &value);
        value &= ~0x18;
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xA0, value);

        usb_dev->hal_dev->funcs->sfr_read_byte(usb_dev->udev, 0xA0, &value);
        value |= ~0x04;
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xA0, value);

        usb_dev->hal_dev->funcs->xdata_read_byte(usb_dev->udev, 0xF016, &value);
        value &= ~0x04;
        usb_dev->hal_dev->funcs->xdata_write_byte(usb_dev->udev, 0xF016, value);
    }
}

void usb_hal_resume_gpio(struct usb_hal* hal)
{
    uint8_t value;
    uint8_t chip_id;
    struct usb_hal_dev* usb_dev;
    usb_dev = (struct usb_hal_dev*)hal->private;

    usb_dev->hal_dev->funcs->get_chip_id(usb_dev->udev, &chip_id);
    if (chip_id == CHIP_ID_9132) {
        usb_dev->hal_dev->funcs->xdata_read_byte(usb_dev->udev, 0xF01F, &value);
        value &= ~0x10;
        value &= ~0x80;
        usb_dev->hal_dev->funcs->xdata_write_byte(usb_dev->udev, 0xF01F, value);

        usb_dev->hal_dev->funcs->sfr_read_byte(usb_dev->udev, 0xB0, &value);
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xB0, (value | 0x3c));
        usb_dev->hal_dev->funcs->sfr_read_byte(usb_dev->udev, 0xB1, &value);
        usb_dev->hal_dev->funcs->sfr_write_byte(usb_dev->udev, 0xB1, (value | 0x3c));
    } else {
        //912x no need to resume
    }
}

void usb_hal_read_custom_timing(struct usb_hal* hal)
{
    int i;
    int ret;
	int count = 0, rate = 0;

    u8 data[32];
	u8 magic[8] = "modify";
	u16 base_addr;
    misctiming_t timing[2];

    struct usb_hal_dev* usb_dev;
    usb_dev = (struct usb_hal_dev*)hal->private;

	if(hal->chip_id == 0){ 
		base_addr = MS913X_CUSTOM_TIMING_ADDR;
	}else{
		base_addr = MS912X_CUSTOM_TIMING_ADDR;
	}

	usb_dev->hal_dev->funcs->read_flash(usb_dev->udev, base_addr, data, 7);
    if (memcmp(data, magic, 6) != 0){ 
        return;
    }

    if (data[6] == 0x31) count = 1;
    else if (data[6] == 0x32) count = 2;
    else return;

    usb_dev->hal_dev->funcs->read_flash(usb_dev->udev, base_addr + 0x10, data, sizeof(misctiming_t));
    memcpy(&timing[0], data, sizeof(misctiming_t));

    if (count == 2) {
        usb_dev->hal_dev->funcs->read_flash(usb_dev->udev, base_addr + 0x30, data, sizeof(misctiming_t));
        memcpy(&timing[1], data, sizeof(misctiming_t));
    }

    for (i = 0; i < count; i++) {
        rate = (timing[i].vfreq + 50) / 100;
        ret = usb_hal_add_custom_mode(hal, timing[i].hactive, timing[i].vactive, rate, timing[i].vic);
        if(!ret){
            printk("add mode:vic_%d %dx%d@%d success\n", timing[i].vic, timing[i].hactive, timing[i].vactive, rate);
        } else {
            printk("add mode:vic_%d %dx%d@%d failed\n", timing[i].vic, timing[i].hactive, timing[i].vactive, rate);
        }
    }

    hal->detail_count = count;
    memcpy(hal->misc_timing, timing, sizeof(timing));
}

void usb_hal_suspend(struct usb_hal* hal)
{
    struct usb_hal_dev* usb_dev;

    if (!hal || !hal->private) {
        return;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    WRITE_ONCE(usb_dev->thread_suspended, 0);
    WRITE_ONCE(usb_dev->bus_status, MS9132_USB_BUS_STATUS_SUSPEND);
    wake_up_interruptible(&usb_dev->wait_queue);
    wait_event_timeout(usb_dev->suspend_wq,
                       READ_ONCE(usb_dev->thread_suspended) ||
                       !usb_dev->thread_run_flag,
                       msecs_to_jiffies(3000));

    mutex_lock(&usb_dev->usb_buf.mutex);
    usb_dev->state = USB_HAL_DEV_STATE_DISABLED;
    usb_dev->first_buf_send = 0;
    mutex_unlock(&usb_dev->usb_buf.mutex);
}

void usb_hal_resume(struct usb_hal* hal, bool is_reset)
{
    struct usb_hal_dev* usb_dev;
    struct usb_device* udev;

    if (!hal || !hal->private) {
        return;
    }

    usb_dev = (struct usb_hal_dev*)hal->private;
    udev = usb_dev->udev;

    if (is_reset) {
        usb_hal_init_gpio(hal);
        usb_hal_resume_gpio(hal);
    }

    /* Re-apply video port selection (including any port_type= or sysfs override)
     * and port-specific registers in case volatile XDATA state reset across
     * system suspend or USB port reset. */
    (void)usb_dev->hal_dev->funcs->xdata_write_byte(udev,
            MS9132_XDATA_REG_VIDEO_PORT, hal->port_type);
    (void)usb_dev->hal_dev->funcs->init_dev(udev, hal->chip_id,
            hal->port_type, hal->sdram_type);

    mutex_lock(&usb_dev->usb_buf.mutex);
    usb_dev->state = USB_HAL_DEV_STATE_DISABLED;
    usb_dev->first_buf_send = 0;
    usb_dev->rect[0].left = 0;
    usb_dev->rect[0].top = 0;
    usb_dev->rect[0].right = usb_dev->mode.width;
    usb_dev->rect[0].bottom = usb_dev->mode.height;
    usb_dev->rect[1] = usb_dev->rect[0];
    usb_dev->pending_damage = usb_dev->rect[0];
    usb_dev->has_pending_damage = true;
    mutex_unlock(&usb_dev->usb_buf.mutex);

    WRITE_ONCE(usb_dev->bus_status, MS9132_USB_BUS_STATUS_NORMAL);
    wake_up_interruptible(&usb_dev->wait_queue);
}