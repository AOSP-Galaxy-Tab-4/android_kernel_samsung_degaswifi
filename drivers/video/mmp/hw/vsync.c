/*
 * linux/drivers/video/mmp/hw/vsync.c
 * vsync driver support
 *
 * Copyright (C) 2013 Marvell Technology Group Ltd.
 * Authors:  Yu Xu <yuxu@marvell.com>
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

#include <video/mmp_disp.h>

static int path_wait_vsync(struct mmp_path *path)
{
	struct mmp_vsync *vsync = &path->vsync;
	atomic_set(&vsync->ready, 0);
	return wait_event_interruptible_timeout(vsync->waitqueue,
		atomic_read(&vsync->ready), HZ / 20);
}

static int path_wait_special_vsync(struct mmp_path *path)
{
	struct mmp_vsync *vsync = &path->special_vsync;
	atomic_set(&vsync->ready, 0);
	return wait_event_interruptible_timeout(vsync->waitqueue,
		atomic_read(&vsync->ready), HZ / 20);
}

static void path_handle_irq(struct mmp_vsync *vsync)
{
	struct mmp_vsync_notifier_node *notifier_node;
	unsigned long flags;
	if (!atomic_read(&vsync->ready)) {
		atomic_set(&vsync->ready, 1);
		wake_up_all(&vsync->waitqueue);
	}

	spin_lock_irqsave(&vsync->notifier_lock, flags);
	list_for_each_entry(notifier_node, &vsync->notifier_list,
			node) {
		notifier_node->cb_notify(notifier_node->cb_data);
	}
	spin_unlock_irqrestore(&vsync->notifier_lock, flags);
}

void mmp_vsync_init(struct mmp_path *path)
{
	struct mmp_vsync *vsync = &path->vsync;
	struct mmp_vsync *special_vsync = &path->special_vsync;

	init_waitqueue_head(&vsync->waitqueue);
	path->ops.wait_vsync = path_wait_vsync;
	vsync->handle_irq = path_handle_irq;
	INIT_LIST_HEAD(&vsync->notifier_list);
	spin_lock_init(&vsync->notifier_lock);

	init_waitqueue_head(&special_vsync->waitqueue);
	path->ops.wait_special_vsync = path_wait_special_vsync;
	special_vsync->handle_irq = path_handle_irq;
	INIT_LIST_HEAD(&special_vsync->notifier_list);
	spin_lock_init(&special_vsync->notifier_lock);
}

static void clear_notifiers(struct mmp_vsync *vsync)
{
	struct mmp_vsync_notifier_node *node, *next;
	unsigned long flags;

	spin_lock_irqsave(&vsync->notifier_lock, flags);
	list_for_each_entry_safe(node, next, &vsync->notifier_list, node)
		list_del_init(&node->node);
	spin_unlock_irqrestore(&vsync->notifier_lock, flags);
}

void mmp_vsync_deinit(struct mmp_path *path)
{
	struct mmp_vsync *vsync = &path->vsync;
	struct mmp_vsync *special_vsync = &path->special_vsync;
	/* Each list has its own lock; special callbacks are not normal callbacks. */
	clear_notifiers(vsync);
	clear_notifiers(special_vsync);

	path->ops.wait_vsync = NULL;
	path->vsync.handle_irq = NULL;
	path->ops.wait_special_vsync = NULL;
	path->special_vsync.handle_irq = NULL;
}
