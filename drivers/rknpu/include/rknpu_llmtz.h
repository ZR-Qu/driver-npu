/* SPDX-License-Identifier: GPL-2.0 */
/*
 * LLM-TZ session helpers for the Rockchip RKNPU driver.
 */

#ifndef __LINUX_RKNPU_LLMTZ_H_
#define __LINUX_RKNPU_LLMTZ_H_

struct drm_device;
struct drm_file;
struct rknpu_device;

void rknpu_llmtz_init(struct rknpu_device *rknpu_dev);
void rknpu_llmtz_release_file(struct rknpu_device *rknpu_dev,
			      struct drm_file *file_priv);
void rknpu_llmtz_log_submit_probe(struct rknpu_device *rknpu_dev,
				  struct drm_file *file_priv);
int rknpu_llmtz_check_submit(struct rknpu_device *rknpu_dev);

int rknpu_llmtz_prepare_session_ioctl(struct drm_device *dev, void *data,
				      struct drm_file *file_priv);
int rknpu_llmtz_get_measurement_ioctl(struct drm_device *dev, void *data,
				      struct drm_file *file_priv);
int rknpu_llmtz_activate_session_ioctl(struct drm_device *dev, void *data,
				       struct drm_file *file_priv);
int rknpu_llmtz_close_session_ioctl(struct drm_device *dev, void *data,
				    struct drm_file *file_priv);

#endif /* __LINUX_RKNPU_LLMTZ_H_ */
