// SPDX-License-Identifier: GPL-2.0

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define DRM_COMMAND_BASE 0x40
#define RKNPU_LLM_TZ_UAPI_VERSION 1
#define RKNPU_LLM_TZ_SESSION_ID_SIZE 32
#define RKNPU_LLM_TZ_SHA256_SIZE 32
#define RKNPU_SUBMIT 0x01
#define RKNPU_LLM_TZ_PREPARE_SESSION 0x06
#define RKNPU_LLM_TZ_GET_MEASUREMENT 0x07
#define RKNPU_LLM_TZ_ACTIVATE_SESSION 0x08
#define RKNPU_LLM_TZ_CLOSE_SESSION 0x09

struct rknpu_llm_tz_prepare_session {
	uint32_t version;
	uint32_t flags;
	uint8_t driver_session_id[RKNPU_LLM_TZ_SESSION_ID_SIZE];
	uint32_t reserved[8];
};

struct rknpu_llm_tz_measurement {
	uint32_t version;
	uint32_t flags;
	uint8_t driver_session_id[RKNPU_LLM_TZ_SESSION_ID_SIZE];
	uint32_t driver_version_code;
	uint32_t reserved0;
	uint64_t text_start;
	uint64_t text_size;
	uint8_t text_sha256[RKNPU_LLM_TZ_SHA256_SIZE];
	uint32_t reserved[8];
};

struct rknpu_llm_tz_session_control {
	uint32_t version;
	uint32_t flags;
	uint8_t driver_session_id[RKNPU_LLM_TZ_SESSION_ID_SIZE];
	uint32_t reserved[8];
};

struct rknpu_subcore_task {
	uint32_t task_start;
	uint32_t task_number;
};

struct rknpu_submit {
	uint32_t flags;
	uint32_t timeout;
	uint32_t task_start;
	uint32_t task_number;
	uint32_t task_counter;
	int32_t priority;
	uint64_t task_obj_addr;
	uint32_t iommu_domain_id;
	uint32_t reserved;
	uint64_t task_base_addr;
	int64_t hw_elapse_time;
	uint32_t core_mask;
	int32_t fence_fd;
	struct rknpu_subcore_task subcore_task[5];
};

#define DRM_IOCTL_RKNPU_SUBMIT \
	_IOWR('d', DRM_COMMAND_BASE + RKNPU_SUBMIT, struct rknpu_submit)
#define DRM_IOCTL_RKNPU_LLM_TZ_PREPARE_SESSION \
	_IOWR('d', DRM_COMMAND_BASE + RKNPU_LLM_TZ_PREPARE_SESSION, \
	      struct rknpu_llm_tz_prepare_session)
#define DRM_IOCTL_RKNPU_LLM_TZ_GET_MEASUREMENT \
	_IOWR('d', DRM_COMMAND_BASE + RKNPU_LLM_TZ_GET_MEASUREMENT, \
	      struct rknpu_llm_tz_measurement)
#define DRM_IOCTL_RKNPU_LLM_TZ_ACTIVATE_SESSION \
	_IOWR('d', DRM_COMMAND_BASE + RKNPU_LLM_TZ_ACTIVATE_SESSION, \
	      struct rknpu_llm_tz_session_control)
#define DRM_IOCTL_RKNPU_LLM_TZ_CLOSE_SESSION \
	_IOWR('d', DRM_COMMAND_BASE + RKNPU_LLM_TZ_CLOSE_SESSION, \
	      struct rknpu_llm_tz_session_control)

static int open_render_node(void)
{
	DIR *dir;
	struct dirent *ent;
	char path[128];
	int fd = -1;

	dir = opendir("/dev/dri");
	if (!dir) {
		perror("opendir /dev/dri");
		return -1;
	}

	while ((ent = readdir(dir)) != NULL) {
		if (strncmp(ent->d_name, "renderD", 7) != 0)
			continue;
		if (strlen(ent->d_name) + strlen("/dev/dri/") >= sizeof(path))
			continue;

		snprintf(path, sizeof(path), "/dev/dri/%s", ent->d_name);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd >= 0) {
			printf("opened %s\n", path);
			break;
		}
	}

	closedir(dir);
	if (fd < 0)
		fprintf(stderr, "no usable /dev/dri/renderD* node found\n");

	return fd;
}

static int prepare(int fd, struct rknpu_llm_tz_prepare_session *args)
{
	memset(args, 0, sizeof(*args));
	args->version = RKNPU_LLM_TZ_UAPI_VERSION;
	return ioctl(fd, DRM_IOCTL_RKNPU_LLM_TZ_PREPARE_SESSION, args);
}

static int get_measurement(int fd, struct rknpu_llm_tz_measurement *args)
{
	memset(args, 0, sizeof(*args));
	args->version = RKNPU_LLM_TZ_UAPI_VERSION;
	return ioctl(fd, DRM_IOCTL_RKNPU_LLM_TZ_GET_MEASUREMENT, args);
}

static int control_session(int fd, unsigned long request,
			   const uint8_t session_id[RKNPU_LLM_TZ_SESSION_ID_SIZE])
{
	struct rknpu_llm_tz_session_control args;

	memset(&args, 0, sizeof(args));
	args.version = RKNPU_LLM_TZ_UAPI_VERSION;
	memcpy(args.driver_session_id, session_id, sizeof(args.driver_session_id));
	return ioctl(fd, request, &args);
}

static int submit_invalid_job(int fd)
{
	struct rknpu_submit args;

	memset(&args, 0, sizeof(args));
	return ioctl(fd, DRM_IOCTL_RKNPU_SUBMIT, &args);
}

static int expect_errno(const char *name, int got, int expected)
{
	if (got != expected) {
		fprintf(stderr, "%s: expected errno %d (%s), got %d (%s)\n",
			name, expected, strerror(expected), got, strerror(got));
		return 1;
	}

	printf("%s: got expected errno %d (%s)\n", name, got,
	       strerror(got));
	return 0;
}

static int expect_external_submit_rejected(void)
{
	pid_t pid;
	int status;

	fflush(NULL);
	pid = fork();
	if (pid < 0) {
		perror("fork external submit tester");
		return 1;
	}

	if (pid == 0) {
		int fd;
		int ret;
		int saved_errno;

		fd = open_render_node();
		if (fd < 0)
			_exit(2);

		ret = submit_invalid_job(fd);
		saved_errno = errno;
		close(fd);

		if (!ret) {
			fprintf(stderr, "external-tgid SUBMIT while ACTIVE unexpectedly succeeded\n");
			fflush(stderr);
			_exit(3);
		}
		if (saved_errno != EACCES) {
			fprintf(stderr,
				"external-tgid SUBMIT while ACTIVE: expected errno %d (%s), got %d (%s)\n",
				EACCES, strerror(EACCES), saved_errno,
				strerror(saved_errno));
			fflush(stderr);
			_exit(4);
		}

		printf("external-tgid SUBMIT while ACTIVE: got expected errno %d (%s)\n",
		       saved_errno, strerror(saved_errno));
		fflush(stdout);
		_exit(0);
	}

	if (waitpid(pid, &status, 0) < 0) {
		perror("waitpid external submit tester");
		return 1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "external-tgid SUBMIT while ACTIVE test failed\n");
		return 1;
	}

	return 0;
}

static int session_id_nonzero(const uint8_t id[RKNPU_LLM_TZ_SESSION_ID_SIZE])
{
	size_t i;

	for (i = 0; i < RKNPU_LLM_TZ_SESSION_ID_SIZE; i++) {
		if (id[i])
			return 1;
	}

	return 0;
}

static int sha256_nonzero(const uint8_t hash[RKNPU_LLM_TZ_SHA256_SIZE])
{
	size_t i;

	for (i = 0; i < RKNPU_LLM_TZ_SHA256_SIZE; i++) {
		if (hash[i])
			return 1;
	}

	return 0;
}

static void print_hash(const uint8_t hash[RKNPU_LLM_TZ_SHA256_SIZE])
{
	size_t i;

	for (i = 0; i < RKNPU_LLM_TZ_SHA256_SIZE; i++)
		printf("%02x", hash[i]);
}

int main(void)
{
	struct rknpu_llm_tz_prepare_session args;
	struct rknpu_llm_tz_measurement measurement;
	struct rknpu_llm_tz_measurement measurement2;
	uint8_t session_id[RKNPU_LLM_TZ_SESSION_ID_SIZE];
	int fd1;
	int fd2;
	int ret;
	int failed = 0;

	fd1 = open_render_node();
	if (fd1 < 0)
		return 1;

	ret = get_measurement(fd1, &measurement);
	if (!ret)
		failed++;
	else
		failed += expect_errno("pre-prepare GET_MEASUREMENT", errno,
				       EPERM);

	ret = prepare(fd1, &args);
	if (ret) {
		perror("first PREPARE_SESSION");
		close(fd1);
		return 1;
	}

	if (!session_id_nonzero(args.driver_session_id)) {
		fprintf(stderr, "first PREPARE_SESSION returned zero session id\n");
		close(fd1);
		return 1;
	}
	printf("first PREPARE_SESSION: ok\n");
	memcpy(session_id, args.driver_session_id, sizeof(session_id));

	ret = get_measurement(fd1, &measurement);
	if (ret) {
		perror("owner GET_MEASUREMENT");
		close(fd1);
		return 1;
	}

	if (measurement.version != RKNPU_LLM_TZ_UAPI_VERSION ||
	    memcmp(measurement.driver_session_id, args.driver_session_id,
		   RKNPU_LLM_TZ_SESSION_ID_SIZE) ||
	    !measurement.driver_version_code || !measurement.text_start ||
	    !measurement.text_size || !sha256_nonzero(measurement.text_sha256)) {
		fprintf(stderr, "owner GET_MEASUREMENT returned invalid data\n");
		close(fd1);
		return 1;
	}

	printf("owner GET_MEASUREMENT: text_start=0x%llx text_size=%llu sha256=",
	       (unsigned long long)measurement.text_start,
	       (unsigned long long)measurement.text_size);
	print_hash(measurement.text_sha256);
	printf("\n");

	ret = get_measurement(fd1, &measurement2);
	if (ret) {
		perror("repeat GET_MEASUREMENT");
		close(fd1);
		return 1;
	}
	if (memcmp(measurement.text_sha256, measurement2.text_sha256,
		   RKNPU_LLM_TZ_SHA256_SIZE)) {
		fprintf(stderr, "repeat GET_MEASUREMENT hash changed\n");
		close(fd1);
		return 1;
	}
	printf("repeat GET_MEASUREMENT: ok\n");

	ret = control_session(fd1, DRM_IOCTL_RKNPU_LLM_TZ_ACTIVATE_SESSION,
			      session_id);
	if (ret) {
		perror("owner ACTIVATE_SESSION");
		close(fd1);
		return 1;
	}
	printf("owner ACTIVATE_SESSION: ok\n");

	ret = control_session(fd1, DRM_IOCTL_RKNPU_LLM_TZ_ACTIVATE_SESSION,
			      session_id);
	if (!ret)
		failed++;
	else
		failed += expect_errno("repeat ACTIVATE_SESSION", errno,
				       EALREADY);

	failed += expect_external_submit_rejected();

	ret = prepare(fd1, &args);
	if (!ret)
		failed++;
	else
		failed += expect_errno("same-fd PREPARE_SESSION", errno,
				       EALREADY);

	fd2 = open_render_node();
	if (fd2 < 0) {
		close(fd1);
		return 1;
	}

	ret = get_measurement(fd2, &measurement);
	if (!ret)
		failed++;
	else
		failed += expect_errno("second-fd GET_MEASUREMENT", errno,
				       EACCES);

	ret = prepare(fd2, &args);
	if (!ret)
		failed++;
	else
		failed += expect_errno("second-fd PREPARE_SESSION", errno,
				       EBUSY);
	close(fd2);

	ret = control_session(fd1, DRM_IOCTL_RKNPU_LLM_TZ_CLOSE_SESSION,
			      session_id);
	if (ret) {
		perror("owner CLOSE_SESSION");
		close(fd1);
		return 1;
	}
	printf("owner CLOSE_SESSION: ok\n");
	close(fd1);

	fd2 = open_render_node();
	if (fd2 < 0)
		return 1;

	ret = prepare(fd2, &args);
	if (ret) {
		perror("post-close PREPARE_SESSION");
		failed++;
	} else {
		printf("post-close PREPARE_SESSION: ok\n");
	}
	close(fd2);

	if (failed) {
		fprintf(stderr, "PREPARE_SESSION test failed\n");
		return 1;
	}

	printf("PREPARE_SESSION test passed\n");
	return 0;
}
