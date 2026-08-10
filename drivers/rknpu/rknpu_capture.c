// SPDX-License-Identifier: GPL-2.0
#include <linux/debugfs.h>
#include <linux/io.h>
#include <linux/iosys-map.h>
#include <linux/moduleparam.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <drm/drm_file.h>

#include "rknpu_capture.h"
#include "rknpu_debugger.h"
#include "rknpu_drv.h"
#include "rknpu_gem.h"
#include "rknpu_ioctl.h"

#define RKNPU_CAPTURE_VERSION 2

static unsigned int capture_id;
module_param(capture_id, uint, 0600);
MODULE_PARM_DESC(capture_id,
		 "capture the first submitted task for each non-zero identifier");

struct rknpu_capture_header {
	u8 magic[8];
	u32 version;
	u32 header_size;
	u32 submit_size;
	u32 task_size;
	u32 task_count;
	u32 gem_size;
	u32 gem_count;
	u32 reserved;
	u64 task_offset;
	u64 task_object_size;
	u64 task_object_dma_addr;
	u64 task_object_iova_start;
	u64 command_object_size;
	u64 command_object_dma_addr;
	u64 command_object_iova_start;
	u64 regcmd_offset;
	u64 submit_offset;
	u64 tasks_offset;
	u64 gems_offset;
	u64 task_object_offset;
	u64 command_object_offset;
} __packed;

struct rknpu_capture_gem {
	u32 handle;
	u32 flags;
	u64 size;
	u64 dma_addr;
	u64 iova_start;
	u64 iova_size;
} __packed;

static struct rknpu_gem_object *
rknpu_capture_find_gem(struct drm_file *file_priv, u64 addr)
{
	struct drm_gem_object *gem;
	struct rknpu_gem_object *object;
	struct rknpu_gem_object *found = NULL;
	unsigned long flags;
	unsigned int handle;

	spin_lock_irqsave(&file_priv->table_lock, flags);
	idr_for_each_entry(&file_priv->object_idr, gem, handle) {
		object = to_rknpu_obj(gem);
		if (object->dma_addr && addr >= object->dma_addr &&
		    addr - object->dma_addr < object->size) {
			rknpu_gem_object_get(gem);
			found = object;
			break;
		}
	}
	spin_unlock_irqrestore(&file_priv->table_lock, flags);

	return found;
}

static struct rknpu_capture_gem *
rknpu_capture_gems(struct drm_file *file_priv, u32 *gem_count)
{
	struct rknpu_capture_gem *gems;
	struct drm_gem_object *gem;
	struct rknpu_gem_object *object;
	unsigned long flags;
	unsigned int handle;
	u32 count = 0;
	u32 index = 0;

	spin_lock_irqsave(&file_priv->table_lock, flags);
	idr_for_each_entry(&file_priv->object_idr, gem, handle)
		count++;
	spin_unlock_irqrestore(&file_priv->table_lock, flags);

	if (!count)
		return NULL;

	gems = kvmalloc_array(count, sizeof(*gems), GFP_KERNEL);
	if (!gems)
		return NULL;

	spin_lock_irqsave(&file_priv->table_lock, flags);
	idr_for_each_entry(&file_priv->object_idr, gem, handle) {
		if (index == count)
			break;
		object = to_rknpu_obj(gem);
		gems[index].handle = handle;
		gems[index].flags = object->flags;
		gems[index].size = object->size;
		gems[index].dma_addr = object->dma_addr;
		gems[index].iova_start = object->iova_start;
		gems[index].iova_size = object->iova_size;
		index++;
	}
	spin_unlock_irqrestore(&file_priv->table_lock, flags);

	*gem_count = index;
	return gems;
}

static ssize_t rknpu_capture_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	struct rknpu_capture *capture = file->private_data;
	ssize_t ret;

	mutex_lock(&capture->lock);
	ret = simple_read_from_buffer(buf, count, ppos, capture->data,
				      capture->size);
	mutex_unlock(&capture->lock);

	return ret;
}

static int rknpu_capture_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations rknpu_capture_fops = {
	.owner = THIS_MODULE,
	.open = rknpu_capture_open,
	.read = rknpu_capture_read,
	.llseek = default_llseek,
};

int rknpu_capture_init(struct rknpu_device *rknpu_dev)
{
	struct rknpu_capture *capture = &rknpu_dev->capture;

	mutex_init(&capture->lock);

#ifdef CONFIG_ROCKCHIP_RKNPU_DEBUG_FS
	if (!rknpu_dev->debugger.debugfs_dir)
		return -ENOENT;

	capture->file = debugfs_create_file("task_capture", 0400,
					    rknpu_dev->debugger.debugfs_dir,
					    capture, &rknpu_capture_fops);
	if (IS_ERR_OR_NULL(capture->file)) {
		capture->file = NULL;
		return -ENOMEM;
	}
#endif

	return 0;
}

void rknpu_capture_remove(struct rknpu_device *rknpu_dev)
{
	struct rknpu_capture *capture = &rknpu_dev->capture;

#ifdef CONFIG_ROCKCHIP_RKNPU_DEBUG_FS
	debugfs_remove(capture->file);
	capture->file = NULL;
#endif

	mutex_lock(&capture->lock);
	kvfree(capture->data);
	capture->data = NULL;
	capture->size = 0;
	mutex_unlock(&capture->lock);
}

void rknpu_capture_task(struct rknpu_device *rknpu_dev,
			struct drm_file *file_priv,
			struct rknpu_submit *args)
{
	struct rknpu_capture *capture = &rknpu_dev->capture;
	struct rknpu_gem_object *task_object;
	struct rknpu_gem_object *command_object = NULL;
	struct rknpu_capture_header *header;
	struct rknpu_capture_gem *gems = NULL;
	struct rknpu_task *tasks = NULL;
	struct iosys_map command_map = IOSYS_MAP_INIT_VADDR(NULL);
	size_t task_offset;
	size_t task_bytes;
	size_t gem_bytes;
	size_t submit_offset;
	size_t tasks_offset;
	size_t gems_offset;
	size_t task_object_offset;
	size_t command_object_offset;
	size_t total;
	void *data = NULL;
	u64 regcmd_addr = 0;
	u32 gem_count = 0;
	u32 i;
	int ret;
	bool command_mapped = false;
	unsigned int id = READ_ONCE(capture_id);

	if (!id || READ_ONCE(capture->id) == id || !file_priv)
		return;

	task_object =
		(struct rknpu_gem_object *)(uintptr_t)args->task_obj_addr;
	if (!task_object || !task_object->kv_addr || !task_object->size)
		return;

	if (check_mul_overflow((size_t)args->task_start,
			       sizeof(struct rknpu_task), &task_offset) ||
	    check_mul_overflow((size_t)args->task_number,
			       sizeof(struct rknpu_task), &task_bytes) ||
	    task_offset > task_object->size ||
	    task_bytes > task_object->size - task_offset)
		return;

	tasks = kvmalloc(task_bytes, GFP_KERNEL);
	if (!tasks)
		return;
	memcpy_fromio(tasks, task_object->kv_addr + task_offset, task_bytes);

	for (i = 0; i < args->task_number; i++) {
		if (!tasks[i].regcmd_addr)
			continue;
		if (!regcmd_addr)
			regcmd_addr = tasks[i].regcmd_addr;
	}
	if (!regcmd_addr)
		goto out;

	command_object = rknpu_capture_find_gem(file_priv, regcmd_addr);
	if (!command_object) {
		dev_warn(rknpu_dev->dev,
			 "capture id=%u: no GEM contains regcmd address %#llx\n",
			 id, regcmd_addr);
		goto out;
	}

	ret = drm_gem_vmap_unlocked(&command_object->base, &command_map);
	if (ret) {
		dev_warn(rknpu_dev->dev,
			 "capture id=%u: command GEM vmap failed: %d\n",
			 id, ret);
		goto out;
	}
	command_mapped = true;

	for (i = 0; i < args->task_number; i++) {
		if (!tasks[i].regcmd_addr)
			continue;
		if (tasks[i].regcmd_addr < command_object->dma_addr ||
		    tasks[i].regcmd_addr - command_object->dma_addr >=
			    command_object->size)
			goto out;
	}

	gems = rknpu_capture_gems(file_priv, &gem_count);
	if (!gems || !gem_count ||
	    check_mul_overflow((size_t)gem_count, sizeof(*gems), &gem_bytes))
		goto out;

	submit_offset = sizeof(*header);
	if (check_add_overflow(submit_offset, sizeof(*args), &tasks_offset) ||
	    check_add_overflow(tasks_offset, task_bytes, &gems_offset) ||
	    check_add_overflow(gems_offset, gem_bytes, &task_object_offset) ||
	    check_add_overflow(task_object_offset, task_object->size,
			       &command_object_offset) ||
	    check_add_overflow(command_object_offset, command_object->size,
			       &total))
		goto out;

	data = kvmalloc(total, GFP_KERNEL);
	if (!data)
		goto out;

	header = data;
	memset(header, 0, sizeof(*header));
	memcpy(header->magic, "RKCAP02", 7);
	header->version = RKNPU_CAPTURE_VERSION;
	header->header_size = sizeof(*header);
	header->submit_size = sizeof(*args);
	header->task_size = sizeof(struct rknpu_task);
	header->task_count = args->task_number;
	header->gem_size = sizeof(*gems);
	header->gem_count = gem_count;
	header->task_offset = task_offset;
	header->task_object_size = task_object->size;
	header->task_object_dma_addr = task_object->dma_addr;
	header->task_object_iova_start = task_object->iova_start;
	header->command_object_size = command_object->size;
	header->command_object_dma_addr = command_object->dma_addr;
	header->command_object_iova_start = command_object->iova_start;
	header->regcmd_offset = regcmd_addr - command_object->dma_addr;
	header->submit_offset = submit_offset;
	header->tasks_offset = tasks_offset;
	header->gems_offset = gems_offset;
	header->task_object_offset = task_object_offset;
	header->command_object_offset = command_object_offset;

	memcpy(data + submit_offset, args, sizeof(*args));
	memcpy(data + tasks_offset, tasks, task_bytes);
	memcpy(data + gems_offset, gems, gem_bytes);
	memcpy_fromio(data + task_object_offset, task_object->kv_addr,
		      task_object->size);
	iosys_map_memcpy_from(data + command_object_offset, &command_map, 0,
			      command_object->size);

	mutex_lock(&capture->lock);
	if (capture->id != id) {
		kvfree(capture->data);
		capture->data = data;
		capture->size = total;
		WRITE_ONCE(capture->id, id);
		data = NULL;
		dev_info(rknpu_dev->dev,
			 "captured task id=%u tasks=%u gems=%u command=%lu bytes\n",
			 id, args->task_number, gem_count,
			 command_object->size);
	}
	mutex_unlock(&capture->lock);

out:
	kvfree(data);
	kvfree(gems);
	kvfree(tasks);
	if (command_mapped)
		drm_gem_vunmap_unlocked(&command_object->base, &command_map);
	if (command_object)
		rknpu_gem_object_put(&command_object->base);
}
