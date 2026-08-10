/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_RKNPU_CAPTURE_H_
#define __LINUX_RKNPU_CAPTURE_H_

#include <linux/mutex.h>
#include <linux/types.h>

struct dentry;
struct drm_file;
struct rknpu_device;
struct rknpu_submit;

struct rknpu_capture {
	struct mutex lock;
	struct dentry *file;
	void *data;
	size_t size;
	unsigned int id;
};

int rknpu_capture_init(struct rknpu_device *rknpu_dev);
void rknpu_capture_remove(struct rknpu_device *rknpu_dev);
void rknpu_capture_task(struct rknpu_device *rknpu_dev,
			struct drm_file *file_priv,
			struct rknpu_submit *args);

#endif
