// SPDX-License-Identifier: GPL-2.0
/*
 * LLM-TZ session helpers for the Rockchip RKNPU driver.
 */

#include <linux/errno.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <crypto/hash.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>

#include "rknpu_drv.h"
#include "rknpu_ioctl.h"
#include "rknpu_llmtz.h"

static int rknpu_llmtz_check_reserved(const u32 *reserved, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (reserved[i])
			return -EINVAL;
	}

	return 0;
}

static int rknpu_llmtz_hash_module_text(u64 *text_start, u64 *text_size,
					u8 out[RKNPU_LLM_TZ_SHA256_SIZE])
{
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	void *base;
	unsigned int size;
	int ret;

	base = THIS_MODULE->core_layout.base;
	size = THIS_MODULE->core_layout.text_size;
	if (!base || !size)
		return -ENODEV;

	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);

	desc = kzalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc) {
		crypto_free_shash(tfm);
		return -ENOMEM;
	}

	desc->tfm = tfm;
	ret = crypto_shash_digest(desc, base, size, out);
	kfree(desc);
	crypto_free_shash(tfm);
	if (ret)
		return ret;

	*text_start = (u64)(uintptr_t)base;
	*text_size = size;
	return 0;
}

static void rknpu_llmtz_reset_locked(struct rknpu_device *rknpu_dev)
{
	rknpu_dev->llmtz.state = RKNPU_LLMTZ_SESSION_IDLE;
	rknpu_dev->llmtz.owner = NULL;
	rknpu_dev->llmtz.owner_tgid = 0;
	rknpu_dev->llmtz.power_held = false;
	memset(rknpu_dev->llmtz.driver_session_id, 0,
	       sizeof(rknpu_dev->llmtz.driver_session_id));
}

static void rknpu_llmtz_lock_locked(struct rknpu_device *rknpu_dev)
{
	rknpu_dev->llmtz.state = RKNPU_LLMTZ_SESSION_LOCKED;
	rknpu_dev->llmtz.owner = NULL;
	rknpu_dev->llmtz.owner_tgid = 0;
	/* Keep the runtime-PM reference until the next boot. */
	rknpu_dev->llmtz.power_held = true;
	memset(rknpu_dev->llmtz.driver_session_id, 0,
	       sizeof(rknpu_dev->llmtz.driver_session_id));
}

static int rknpu_llmtz_validate_control(
	struct rknpu_llm_tz_session_control *args, u32 allowed_flags)
{
	if (!args)
		return -EINVAL;
	if (args->version != RKNPU_LLM_TZ_UAPI_VERSION ||
	    (args->flags & ~allowed_flags))
		return -EINVAL;
	return rknpu_llmtz_check_reserved(args->reserved,
					  ARRAY_SIZE(args->reserved));
}

void rknpu_llmtz_init(struct rknpu_device *rknpu_dev)
{
	mutex_init(&rknpu_dev->llmtz.lock);
	rknpu_llmtz_reset_locked(rknpu_dev);
}

void rknpu_llmtz_release_file(struct rknpu_device *rknpu_dev,
			      struct drm_file *file_priv)
{
	bool power_held = false;

	mutex_lock(&rknpu_dev->llmtz.lock);
	if (rknpu_dev->llmtz.owner == file_priv) {
		if (rknpu_dev->llmtz.state == RKNPU_LLMTZ_SESSION_ACTIVE) {
			LOG_DEV_WARN(rknpu_dev->dev,
				     "llm-tz owner released while active; locking until reboot\n");
			rknpu_llmtz_lock_locked(rknpu_dev);
		} else {
			power_held = rknpu_dev->llmtz.power_held;
			rknpu_llmtz_reset_locked(rknpu_dev);
		}
	}
	mutex_unlock(&rknpu_dev->llmtz.lock);

	if (power_held)
		rknpu_power_put(rknpu_dev);
}

void rknpu_llmtz_log_submit_probe(struct rknpu_device *rknpu_dev,
				  struct drm_file *file_priv)
{
	enum rknpu_llmtz_session_state state;
	struct drm_file *owner;

	mutex_lock(&rknpu_dev->llmtz.lock);
	state = rknpu_dev->llmtz.state;
	owner = rknpu_dev->llmtz.owner;
	mutex_unlock(&rknpu_dev->llmtz.lock);

	if (state == RKNPU_LLMTZ_SESSION_IDLE)
		return;

	LOG_DEV_INFO(rknpu_dev->dev,
		     "llm-tz submit probe: file=%px owner=%px state=%u pid=%d tgid=%d comm=%s\n",
		     file_priv, owner, state, current->pid, current->tgid,
		     current->comm);
}

int rknpu_llmtz_check_submit(struct rknpu_device *rknpu_dev)
{
	enum rknpu_llmtz_session_state state;
	pid_t owner_tgid;

	mutex_lock(&rknpu_dev->llmtz.lock);
	state = rknpu_dev->llmtz.state;
	owner_tgid = rknpu_dev->llmtz.owner_tgid;
	mutex_unlock(&rknpu_dev->llmtz.lock);

	if (state == RKNPU_LLMTZ_SESSION_IDLE)
		return 0;
	if (state == RKNPU_LLMTZ_SESSION_LOCKED)
		return -EIO;
	if (state == RKNPU_LLMTZ_SESSION_ACTIVE &&
	    current->tgid == owner_tgid)
		return 0;

	LOG_DEV_WARN(rknpu_dev->dev,
		     "llm-tz submit rejected: pid=%d tgid=%d owner_tgid=%d comm=%s\n",
		     current->pid, current->tgid, owner_tgid, current->comm);
	return -EACCES;
}

int rknpu_llmtz_prepare_session_ioctl(struct drm_device *dev, void *data,
				      struct drm_file *file_priv)
{
	struct rknpu_llm_tz_prepare_session *args = data;
	struct rknpu_device *rknpu_dev = dev_get_drvdata(dev->dev);
	int ret = 0;

	if (!args || !file_priv)
		return -EINVAL;

	if (args->version != RKNPU_LLM_TZ_UAPI_VERSION || args->flags)
		return -EINVAL;

	ret = rknpu_llmtz_check_reserved(args->reserved,
					 ARRAY_SIZE(args->reserved));
	if (ret)
		return ret;

	mutex_lock(&rknpu_dev->llmtz.lock);

	if (rknpu_dev->llmtz.state != RKNPU_LLMTZ_SESSION_IDLE) {
		ret = rknpu_dev->llmtz.owner == file_priv ? -EALREADY : -EBUSY;
		goto out_unlock;
	}

	get_random_bytes(rknpu_dev->llmtz.driver_session_id,
			 sizeof(rknpu_dev->llmtz.driver_session_id));
	rknpu_dev->llmtz.owner = file_priv;
	rknpu_dev->llmtz.owner_tgid = current->tgid;
	rknpu_dev->llmtz.state = RKNPU_LLMTZ_SESSION_PENDING;

	memcpy(args->driver_session_id, rknpu_dev->llmtz.driver_session_id,
	       sizeof(args->driver_session_id));

out_unlock:
	mutex_unlock(&rknpu_dev->llmtz.lock);
	return ret;
}

int rknpu_llmtz_activate_session_ioctl(struct drm_device *dev, void *data,
				       struct drm_file *file_priv)
{
	struct rknpu_llm_tz_session_control *args = data;
	struct rknpu_device *rknpu_dev = dev_get_drvdata(dev->dev);
	int ret;

	if (!file_priv)
		return -EINVAL;
	ret = rknpu_llmtz_validate_control(args, 0);
	if (ret)
		return ret;

	mutex_lock(&rknpu_dev->llmtz.lock);
	if (rknpu_dev->llmtz.state == RKNPU_LLMTZ_SESSION_IDLE) {
		ret = -EPERM;
		goto out_unlock;
	}
	if (rknpu_dev->llmtz.owner != file_priv) {
		ret = -EACCES;
		goto out_unlock;
	}
	if (memcmp(args->driver_session_id, rknpu_dev->llmtz.driver_session_id,
		   sizeof(args->driver_session_id)) != 0) {
		ret = -EINVAL;
		goto out_unlock;
	}
	if (rknpu_dev->llmtz.state == RKNPU_LLMTZ_SESSION_ACTIVE) {
		ret = -EALREADY;
		goto out_unlock;
	}

	ret = rknpu_power_get(rknpu_dev);
	if (ret < 0) {
		rknpu_power_put(rknpu_dev);
		goto out_unlock;
	}

	rknpu_dev->llmtz.power_held = true;
	rknpu_dev->llmtz.state = RKNPU_LLMTZ_SESSION_ACTIVE;
	ret = 0;

out_unlock:
	mutex_unlock(&rknpu_dev->llmtz.lock);
	return ret;
}

int rknpu_llmtz_close_session_ioctl(struct drm_device *dev, void *data,
				    struct drm_file *file_priv)
{
	struct rknpu_llm_tz_session_control *args = data;
	struct rknpu_device *rknpu_dev = dev_get_drvdata(dev->dev);
	bool power_held = false;
	int ret;

	if (!file_priv)
		return -EINVAL;
	ret = rknpu_llmtz_validate_control(args,
					  RKNPU_LLM_TZ_CLOSE_FATAL);
	if (ret)
		return ret;

	mutex_lock(&rknpu_dev->llmtz.lock);
	if (rknpu_dev->llmtz.state == RKNPU_LLMTZ_SESSION_IDLE) {
		ret = -EPERM;
		goto out_unlock;
	}
	if (rknpu_dev->llmtz.owner != file_priv) {
		ret = -EACCES;
		goto out_unlock;
	}
	if (memcmp(args->driver_session_id, rknpu_dev->llmtz.driver_session_id,
		   sizeof(args->driver_session_id)) != 0) {
		ret = -EINVAL;
		goto out_unlock;
	}
	if ((args->flags & RKNPU_LLM_TZ_CLOSE_FATAL) &&
	    rknpu_dev->llmtz.state != RKNPU_LLMTZ_SESSION_ACTIVE) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (args->flags & RKNPU_LLM_TZ_CLOSE_FATAL)
		rknpu_llmtz_lock_locked(rknpu_dev);
	else {
		power_held = rknpu_dev->llmtz.power_held;
		rknpu_llmtz_reset_locked(rknpu_dev);
	}
	ret = 0;

out_unlock:
	mutex_unlock(&rknpu_dev->llmtz.lock);
	if (power_held)
		rknpu_power_put(rknpu_dev);
	return ret;
}

int rknpu_llmtz_get_measurement_ioctl(struct drm_device *dev, void *data,
				      struct drm_file *file_priv)
{
	struct rknpu_llm_tz_measurement *args = data;
	struct rknpu_device *rknpu_dev = dev_get_drvdata(dev->dev);
	u8 driver_session_id[RKNPU_LLM_TZ_SESSION_ID_SIZE];
	int ret;

	if (!args || !file_priv)
		return -EINVAL;

	if (args->version != RKNPU_LLM_TZ_UAPI_VERSION || args->flags ||
	    args->reserved0)
		return -EINVAL;

	ret = rknpu_llmtz_check_reserved(args->reserved,
					 ARRAY_SIZE(args->reserved));
	if (ret)
		return ret;

	mutex_lock(&rknpu_dev->llmtz.lock);
	if (rknpu_dev->llmtz.state == RKNPU_LLMTZ_SESSION_IDLE) {
		ret = -EPERM;
		goto out_unlock;
	}

	if (rknpu_dev->llmtz.owner != file_priv) {
		ret = -EACCES;
		goto out_unlock;
	}

	memcpy(driver_session_id, rknpu_dev->llmtz.driver_session_id,
	       sizeof(driver_session_id));
	mutex_unlock(&rknpu_dev->llmtz.lock);

	memset(args, 0, sizeof(*args));
	args->version = RKNPU_LLM_TZ_UAPI_VERSION;
	memcpy(args->driver_session_id, driver_session_id,
	       sizeof(args->driver_session_id));
	args->driver_version_code = RKNPU_GET_DRV_VERSION_CODE(
		DRIVER_MAJOR, DRIVER_MINOR, DRIVER_PATCHLEVEL);

	return rknpu_llmtz_hash_module_text(&args->text_start, &args->text_size,
					    args->text_sha256);

out_unlock:
	mutex_unlock(&rknpu_dev->llmtz.lock);
	return ret;
}
