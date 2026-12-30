// SPDX-License-Identifier: MIT
/* Interrupt the fence wait at known times, without signals or scheduler jitter. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static unsigned int calls;
static int timeouts[4];

static int test_clock_gettime(clockid_t clock, struct timespec *now)
{
	/* Cross a second boundary, then expire during the third interruption. */
	const struct timespec times[] = {
		{ 1, 980000000 }, { 2, 15500000 }, { 2, 50500000 }, { 2, 80000000 },
	};

	if (clock != CLOCK_MONOTONIC || calls >= sizeof(times) / sizeof(times[0]))
		abort();
	*now = times[calls];
	return 0;
}

static int test_poll(struct pollfd *fds, nfds_t n, int timeout)
{
	if (n != 1 || fds->events != POLLIN || calls >= sizeof(timeouts) / sizeof(timeouts[0]))
		abort();
	timeouts[calls++] = timeout;
	if (timeout == 0)
		return 0;
	errno = calls < 4 ? EINTR : EIO;
	return -1;
}

/* Keep the fake clock and the private frame layout out of the public API. */
#define clock_gettime test_clock_gettime
#define poll test_poll
#include "../lib/hermeskms.c"

int main(void)
{
	struct hermeskms_frame frame = { 0 };

	frame.data.frame.flags = HERMES_KMS_FRAME_SYNC_FILE_VALID;
	if (hermeskms_frame_wait(&frame, 100) != -ETIMEDOUT || calls != 3 ||
	    timeouts[0] != 100 || timeouts[1] != 65 || timeouts[2] != 30) {
		fprintf(stderr, "interrupted fence wait did not preserve its deadline\n");
		return 1;
	}
	calls = 0;
	if (hermeskms_frame_wait(&frame, 0) != -ETIMEDOUT || calls != 1 || timeouts[0] != 0) {
		fprintf(stderr, "zero timeout did not poll exactly once\n");
		return 1;
	}
	calls = 0;
	if (hermeskms_frame_wait(&frame, -1) != -EIO || calls != 4 ||
	    timeouts[0] != -1 || timeouts[1] != -1 || timeouts[2] != -1 || timeouts[3] != -1) {
		fprintf(stderr, "unlimited wait did not retry until a non-EINTR error\n");
		return 1;
	}
	return 0;
}
