/*
 * linux/drivers/video/mmp/fb/fence.c
 * Framebuffer driver for Marvell Display controller.
 *
 * Copyright (C) 2012 Marvell Technology Group Ltd.
 * Authors: Xiaolong Ye <yexl@marvell.com>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <linux/uaccess.h>
#include <linux/fb.h>
#include <linux/file.h>
#include <linux/string.h>
#include <video/mmp_trace.h>
#include "mmpfb.h"
#include "sync.h"
#include "sw_sync.h"

static int is_addr_same(struct mmp_addr *addr1, struct mmp_addr *addr2)
{
	int i;
	for (i = 0; i < 6; i++) {
		if (addr1->phys[i] != addr2->phys[i])
			return 0;
	}
	return 1;
}

/* create a new timeline */
int mmpfb_fence_sync_open(struct fb_info *info)
{
	struct mmpfb_info *fbi = info->par;
	struct sw_sync_timeline *timeline;
	char task_comm[TASK_COMM_LEN];

	mutex_lock(&fbi->fence_mutex);
	get_task_comm(task_comm, current);
	timeline = sw_sync_timeline_create(task_comm);
	if (timeline == NULL) {
		mutex_unlock(&fbi->fence_mutex);
		return -ENOMEM;
	}
	fbi->fence_timeline = timeline;
	memset(&fbi->fence_surface, 0, sizeof(fbi->fence_surface));
	fbi->fence_next_frame_id = 1;
	fbi->fence_commit_id = 1;
	mutex_unlock(&fbi->fence_mutex);
	return 0;
}
EXPORT_SYMBOL_GPL(mmpfb_fence_sync_open);

/* destroy timeline and free the buffer waitlist */
int mmpfb_fence_sync_release(struct fb_info *info)
{
	struct mmpfb_info *fbi = info->par;
	struct sw_sync_timeline *timeline;

	mutex_lock(&fbi->fence_mutex);
	timeline = fbi->fence_timeline;
	fbi->fence_timeline = NULL;
	if (timeline)
		sync_timeline_destroy(&timeline->obj);
	mutex_unlock(&fbi->fence_mutex);
	return 0;
}
EXPORT_SYMBOL_GPL(mmpfb_fence_sync_release);

/*
 * create a new fence each time when userspace filp a buffer, bind
 * a unused fd with this fence and return this fd to the userspace.
 */
int mmpfb_ioctl_flip_fence(struct fb_info *info, unsigned long arg)
{
	void __user *argp = (void __user *)arg;
	struct mmpfb_info *fbi = info->par;
	struct mmp_surface surface;
	struct sw_sync_timeline *timeline = fbi->fence_timeline;
	int fd;
	int err;
	struct sync_pt *pt;
	struct sync_fence *fence;

	if (copy_from_user(&surface, argp, sizeof(struct mmp_surface))) {
		return -EFAULT;
	}

	trace_surface(fbi->overlay->id, &surface);

	if (!is_addr_same(&fbi->fence_surface.addr, &surface.addr)) {
		fd = get_unused_fd();
		if (fd < 0)
			return fd;
		mutex_lock(&fbi->fence_mutex);
		/* Publish the sequence/address only once the result reaches userspace.
		 * Allocation or user-copy failures must leave submission state intact.
		 */
		pt = sw_sync_pt_create(timeline, fbi->fence_next_frame_id + 1);
		if (pt == NULL) {
			err = -ENOMEM;
			goto err;
		}

		fence = sync_fence_create("fence", pt);
		if (fence == NULL) {
			sync_pt_free(pt);
			err = -ENOMEM;
			goto err;
		}

		surface.fence_fd = fd;
		if (copy_to_user((void __user *)arg, &surface,
					sizeof(struct mmp_surface))) {
			/* The fence owns pt after sync_fence_create succeeds. */
			sync_fence_put(fence);
			err = -EFAULT;
			goto err;
		}

		sync_fence_install(fence, fd);
		fbi->fence_surface = surface;
		fbi->fence_next_frame_id++;
		mutex_unlock(&fbi->fence_mutex);
	}

	check_pitch(&surface);
	mmp_overlay_set_surface(fbi->overlay, &surface.win, &surface.addr);

	return 0;
err:
	mutex_unlock(&fbi->fence_mutex);
	put_unused_fd(fd);
	return err;
}
EXPORT_SYMBOL_GPL(mmpfb_ioctl_flip_fence);

/*
 * The donor framebuffer post uses phys[0] only for packed RGB. Its remaining
 * phys[] words are not initialized by that binary and are NOT plane addresses
 * in this restricted ABI. Do not pass them to hardware. Metadata, descriptor
 * and flags ARE initialized, and must describe the supported linear format.
 */
static int galcore5_surface_to_legacy(struct mmpfb_info *fbi,
		const struct mmp_surface_galcore5 *src, struct mmp_surface *dst)
{
	const struct mmp_win *win = &src->win;
	u64 frame_bytes, offset;
	unsigned int stride;
	int i;

	if (fbi->id != 0 || fbi->fb_size <= 0 || !fbi->fb_start_dma)
		return -ENODEV;
	if (src->flag != WAIT_VSYNC || src->descriptor != -1 ||
			src->fence_fd != -1)
		return -EINVAL;
	for (i = 0; i < 3; i++)
		if (src->hdr_addr[i] || src->hdr_size[i])
			return -EOPNOTSUPP;
	switch (win->pix_fmt) {
	case PIXFMT_RGB565:
	case PIXFMT_BGR565:
	case PIXFMT_RGB888PACK:
	case PIXFMT_BGR888PACK:
	case PIXFMT_RGB888UNPACK:
	case PIXFMT_BGR888UNPACK:
	case PIXFMT_RGBA888:
	case PIXFMT_BGRA888:
		break;
	default:
		return -EOPNOTSUPP;
	}
	stride = pixfmt_to_stride(win->pix_fmt);
	/*
	 * The donor's Android-format -> MMP enum mapping is not the legacy PXA
	 * controller's channel-order contract. fbdev's negotiated bitfields are
	 * authoritative for its own framebuffer pages (the donor allocates from
	 * exactly that mapping). For example Android RGBA byte order R:0/B:16
	 * is PIXFMT_BGRA888 in this legacy controller, not donor PIXFMT_RGBA888.
	 */
	if (fbi->pix_fmt < PIXFMT_RGB565 || fbi->pix_fmt > PIXFMT_BGRA888 ||
			fbi->pix_fmt == PIXFMT_RGB1555 ||
			fbi->pix_fmt == PIXFMT_BGR1555 ||
			(unsigned int)pixfmt_to_stride(fbi->pix_fmt) != stride)
		return -EINVAL;
	if (!win->xsrc || !win->ysrc ||
			win->xsrc != fbi->fb_info->var.xres ||
			win->ysrc != fbi->fb_info->var.yres ||
			win->xdst != win->xsrc || win->ydst != win->ysrc ||
			win->xpos || win->ypos ||
			stride * 8 != fbi->fb_info->var.bits_per_pixel ||
			win->pitch[0] != fbi->fb_info->fix.line_length ||
			(u64)win->xsrc * stride > win->pitch[0] ||
			win->pitch[1] || win->pitch[2])
		return -EINVAL;

	frame_bytes = (u64)win->pitch[0] * win->ysrc;
	if (!frame_bytes || frame_bytes > (u64)fbi->fb_size ||
			src->phys[0] < (u64)fbi->fb_start_dma)
		return -EINVAL;
	offset = (u64)src->phys[0] - fbi->fb_start_dma;
	/* The fd owns the fbdev allocation, not arbitrary physical/GPU memory. */
	if (offset > (u64)fbi->fb_size - frame_bytes ||
			(u32)offset % (u32)frame_bytes ||
			(u64)src->phys[0] + frame_bytes > (1ULL << 32))
		return -EINVAL;

	memset(dst, 0, sizeof(*dst));
	dst->win = *win;
	dst->win.pix_fmt = fbi->pix_fmt;
	/* The matched donor does not initialize these unused crop words either. */
	dst->win.left_crop = dst->win.right_crop = 0;
	dst->win.up_crop = dst->win.bottom_crop = 0;
	dst->addr.phys[0] = src->phys[0];
	dst->flag = src->flag;
	dst->fence_fd = -1;
	return 0;
}

int mmpfb_ioctl_flip_galcore5(struct fb_info *info, unsigned long arg)
{
	struct mmpfb_info *fbi = info->par;
	struct mmp_surface_galcore5 donor;
	struct mmp_surface surface;
	struct sync_pt *pt;
	struct sync_fence *fence;
	int fd, ret;

	BUILD_BUG_ON(sizeof(struct mmp_surface) != 68);
	BUILD_BUG_ON(sizeof(struct mmp_surface_galcore5) != 96);
	BUILD_BUG_ON(offsetof(struct mmp_surface_galcore5, flag) != 84);
	BUILD_BUG_ON(offsetof(struct mmp_surface_galcore5, fence_fd) != 88);
	BUILD_BUG_ON(offsetof(struct mmp_surface_galcore5, descriptor) != 92);

	if (copy_from_user(&donor, (void __user *)arg, sizeof(donor)))
		return -EFAULT;
	ret = galcore5_surface_to_legacy(fbi, &donor, &surface);
	if (ret)
		return ret;
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	mutex_lock(&fbi->fence_mutex);
	if (!fbi->fence_timeline) {
		ret = -ENODEV;
		goto err_fd;
	}
	if (fbi->fence_next_frame_id >= UINT_MAX - 1) {
		ret = -EOVERFLOW;
		goto err_fd;
	}
	/* Every submission gets its own point, even for a repeated address. */
	pt = sw_sync_pt_create(fbi->fence_timeline, fbi->fence_next_frame_id + 1);
	if (!pt) {
		ret = -ENOMEM;
		goto err_fd;
	}
	fence = sync_fence_create("mmp-galcore5", pt);
	if (!fence) {
		sync_pt_free(pt);
		ret = -ENOMEM;
		goto err_fd;
	}
	donor.fence_fd = fd;
	if (copy_to_user((void __user *)arg, &donor, sizeof(donor))) {
		ret = -EFAULT;
		goto err_fence;
	}
	ret = mmp_overlay_set_surface(fbi->overlay, &surface.win, &surface.addr);
	/* Legacy set_surface returns phys[0] on success, not a zero status. */
	if (ret < 0)
		goto err_fence;
	sync_fence_install(fence, fd);
	fbi->fence_surface = surface;
	fbi->fence_next_frame_id++;
	mutex_unlock(&fbi->fence_mutex);
	return 0;

err_fence:
	sync_fence_put(fence);
err_fd:
	mutex_unlock(&fbi->fence_mutex);
	put_unused_fd(fd);
	return ret;
}

void mmpfb_overlay_fence_work(struct work_struct *work)
{
	struct mmpfb_vsync *vsync =
	       container_of(work, struct mmpfb_vsync, fence_work);
	struct mmpfb_info *fbi =
	       container_of(vsync, struct mmpfb_info, vsync);
	struct sw_sync_timeline *timeline;

	/* Last close destroys the timeline under this same mutex. */
	mutex_lock(&fbi->fence_mutex);
	timeline = fbi->fence_timeline;
	if (!atomic_read(&fbi->op_count) || !timeline)
		goto out;

	/*
	 *  init next_frame_id = 1, when flip one frame, next_frame_id = 2,
	 *  fence_commit_id = 2; When VSYNC comes, if time_line.value <
	 *  fence_commit_id-1, then set time_line.value = fence_commit_id
	 * -1, and signal to release PT(previous timeline point).
	 */
	trace_fence(&timeline->obj, fbi->overlay->id, fbi->fence_commit_id,
		fbi->fence_next_frame_id, 0);
	if (timeline->value < (fbi->fence_commit_id - 1)) {
		timeline->value = fbi->fence_commit_id - 1;
		sync_timeline_signal(&timeline->obj);
	}
out:
	mutex_unlock(&fbi->fence_mutex);
}
EXPORT_SYMBOL_GPL(mmpfb_overlay_fence_work);

/* when DMA off, need to call the fuction to signal all the waiting fence */
void mmpfb_fence_pause(struct mmpfb_info *fbi)
{
	struct sw_sync_timeline *timeline;

	mutex_lock(&fbi->fence_mutex);
	timeline = fbi->fence_timeline;
	if (!timeline)
		goto out;
	fbi->fence_next_frame_id += 1;
	fbi->fence_commit_id = fbi->fence_next_frame_id;
	trace_fence(&timeline->obj, fbi->overlay->id, fbi->fence_commit_id,
		fbi->fence_next_frame_id, 1);
out:
	mutex_unlock(&fbi->fence_mutex);
}
EXPORT_SYMBOL_GPL(mmpfb_fence_pause);

void mmpfb_fence_store_commit_id(struct mmpfb_info *fbi)
{
	struct fb_info *info;
	struct mmpfb_info *tfbi;
	int i = 0;

	do {
		info = registered_fb[i++];
		if (info) {
			tfbi = info->par;
			mutex_lock(&tfbi->fence_mutex);
			tfbi->fence_commit_id = tfbi->fence_next_frame_id;
			mutex_unlock(&tfbi->fence_mutex);
		}
	} while (info);
}
EXPORT_SYMBOL_GPL(mmpfb_fence_store_commit_id);
