// SPDX-License-Identifier: MIT
/*
 * libhermeskms without a driver: what it refuses, and that a refusal leaves
 * no descriptor behind and no output argument set. tests/libhermeskms.c
 * covers the capture cycle in a guest with the driver loaded.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include "hermeskms.h"

static int failures;

#define CHECK(cond, what)                                                 \
	do {                                                              \
		if (!(cond)) {                                            \
			fprintf(stderr, "FAIL (line %d): %s\n", __LINE__, \
				(what));                                  \
			failures++;                                       \
		}                                                         \
	} while (0)

static int count_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *entry;
	int n = 0;

	if (!dir)
		return -1;
	while ((entry = readdir(dir)))
		n += entry->d_name[0] != '.';
	closedir(dir);
	return n;
}

int main(void)
{
	struct hermeskms_device *dev = (struct hermeskms_device *)1;
	struct hermeskms_frame *frame = (struct hermeskms_frame *)1;
	const struct hermeskms_credentials credentials = { { 1, 2 }, 1, 0 };
	uint64_t value = 0;
	int base = count_fds();
	int fds[2];

	CHECK(hermeskms_open("/dev/null", &dev) == -ENODEV, "/dev/null is not a DRM node");
	CHECK(!dev, "a refused open returns no device");
	CHECK(hermeskms_open("/nonexistent/card0", &dev) == -ENOENT, "a missing node");
	CHECK(hermeskms_open(NULL, &dev) == -EINVAL, "no path");
	CHECK(hermeskms_open("/dev/null", NULL) == -EINVAL, "no result pointer");

	CHECK(pipe2(fds, O_CLOEXEC) == 0, "make a pipe");
	CHECK(hermeskms_adopt_fd(fds[0], &dev) == -ENODEV, "a pipe is not a DRM node");
	CHECK(fcntl(fds[0], F_GETFD) >= 0, "a refused descriptor stays open");
	close(fds[0]);
	close(fds[1]);
	CHECK(hermeskms_adopt_fd(-1, &dev) == -EBADF, "a negative descriptor");
	CHECK(count_fds() == base, "refusals leave no descriptor behind");

	CHECK(hermeskms_fd(NULL) == -EINVAL, "fd of nothing");
	CHECK(!hermeskms_version(NULL) && !hermeskms_caps(NULL), "info of nothing");
	CHECK(!hermeskms_has_cap(NULL, HERMES_KMS_CAP_FRAME_ACQUIRE), "caps of nothing");
	CHECK(hermeskms_select_output(NULL, 0) == -EINVAL, "select on nothing");
	CHECK(hermeskms_bind(NULL, &credentials) == -EINVAL, "bind on nothing");
	CHECK(hermeskms_unbind(NULL) == -EINVAL, "unbind on nothing");
	CHECK(hermeskms_wait_frame(NULL, 0, 0, &value) == -EINVAL, "wait on nothing");
	CHECK(hermeskms_acquire(NULL, 0, &frame) == -EINVAL, "acquire on nothing");
	CHECK(!frame, "a refused acquire returns no frame");
	CHECK(hermeskms_acquire(NULL, 0, NULL) == -EINVAL, "acquire into nothing");

	CHECK(!hermeskms_frame_info(NULL) && !hermeskms_frame_color(NULL) &&
	      !hermeskms_frame_held(NULL), "frame info of nothing");
	CHECK(hermeskms_frame_wait(NULL, 0) == -EINVAL, "wait for nothing");
	CHECK(hermeskms_frame_superseded(NULL, &value) == -EINVAL, "age of nothing");
	CHECK(hermeskms_frame_release(NULL) == -EINVAL, "release nothing");
	hermeskms_close(NULL);

	if (failures) {
		fprintf(stderr, "libhermeskms host checks: %d failed\n", failures);
		return 1;
	}
	return 0;
}
