// SPDX-License-Identifier: GPL-2.0
/*
 * session-isolation: check that Hermes-KMS keeps sessions apart, and that
 * revoking or ending one means what the UAPI promises.
 *
 * tests/hermes-session-lifecycle.c covers rotation and revocation on one
 * output. This covers the boundaries around a session instead:
 *
 *   public        what an unbound descriptor may see, before and during one
 *   forgery       malformed and forged binds, and what they count
 *   reserved      reserved words and unknown flags in every request
 *   outputs       two sessions on two outputs of one card
 *   devices       two sessions on two cards
 *   descriptors   descriptors sharing one open file, and a second open file
 *   revoked-fds   what a revoked consumer keeps, and what it can no longer get
 *   consumer-tokens  one token per consumer, and revoking one consumer alone
 *   replacement   a consumer of an ended session against the next session
 *   shared-buffer the counter for a buffer two sessions scan out
 *   export-counts what an acquire counts when its descriptors do not fit
 *   controller    which opener may claim an output, by uid
 *   stress        all of the session operations at once, from many threads
 *   removal       removing a card underneath a running capture
 *
 * The phases that check a limit of revocation are there so that the
 * documentation stays true: a DMA-BUF exported before a revocation still
 * reads the buffer until its holder closes it.
 *
 * Needs root in a disposable guest, the module loaded with devices=2
 * outputs=2, and configfs mounted for the removal phase;
 * scripts/vm-session-isolation-test.sh sets that up. It changes the mode of
 * the card nodes and the controller uid while it runs, and restores them.
 *
 *   session-isolation [--phase NAME]... [--stress-seconds N] [--list]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <drm/drm_fourcc.h>
#include <drm/hermes_kms_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* Neither needs an account: the driver compares kernel uids. */
#define UID_CONTROLLER 4242
#define UID_OTHER 4343

#define MAX_OUTPUTS 2
/* A wait no frame can satisfy, so only a revocation or a timeout ends it. */
#define NEVER (UINT64_MAX - 1)
/*
 * How long a wait may take to return after whatever should end it; the waits
 * themselves ask for ten seconds.
 */
#define WAKE_LIMIT_MS 2000

#define CONFIGFS_ROOT "/sys/kernel/config/hermes-kms"
#define REMOVAL_CARD CONFIGFS_ROOT "/session-isolation"

struct mode {
	unsigned int width, height, refresh;
};

static const struct mode MODE_A = { 1280, 720, 60 };
static const struct mode MODE_B = { 1920, 1080, 60 };

struct token {
	uint64_t value[2];
	uint64_t session_id;
	uint32_t output_index;
};

/* One output as the compositor drives it: connector, CRTC, two buffers. */
struct output_pipe {
	uint32_t connector_id;
	uint32_t crtc_id;
	uint32_t handle[2];
	uint32_t fb[2];
	uint64_t *map[2];
	size_t size[2];
	uint64_t mark[2];
	unsigned int front;
	bool lit;
};

struct card {
	char path[64];
	/* The first opener: DRM master, and the compositor of every phase. */
	int comp;
	unsigned int output_count;
	struct output_pipe pipe[MAX_OUTPUTS];
};

static struct card cards[2];
static int failures;
static const char *phase;
static uint64_t next_mark = 1;

static void report(bool ok, int line, const char *fmt, va_list ap)
{
	FILE *out = ok ? stdout : stderr;

	fprintf(out, ok ? "ok: " : "FAIL %s:%d: ", phase, line);
	vfprintf(out, fmt, ap);
	fputc('\n', out);
	if (!ok)
		failures++;
}

static void check(bool ok, int line, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	report(ok, line, fmt, ap);
	va_end(ap);
}

/* @ret and errno from a call: 0, or -1 with @want (0 meaning success). */
static void expect(int ret, int want, int line, const char *fmt, ...)
{
	int err = errno;
	bool ok = want ? ret < 0 && err == want : ret == 0;
	va_list ap;

	va_start(ap, fmt);
	report(ok, line, fmt, ap);
	va_end(ap);
	if (!ok)
		fprintf(stderr, "     expected %s, got %s\n",
			want ? strerror(want) : "success",
			ret ? strerror(err) : "success");
}

#define CHECK(cond, ...) check((cond), __LINE__, __VA_ARGS__)
#define EXPECT_OK(call, ...) expect((call), 0, __LINE__, __VA_ARGS__)
#define EXPECT_ERR(call, err, ...) expect((call), (err), __LINE__, __VA_ARGS__)

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static int count_fds(void)
{
	DIR *dir = opendir("/proc/self/fd");
	struct dirent *entry;
	int count = 0;

	if (!dir)
		return -1;
	while ((entry = readdir(dir)))
		if (entry->d_name[0] != '.')
			count++;
	closedir(dir);
	/* opendir's own descriptor. */
	return count - 1;
}

static int write_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	ssize_t written;
	int err;

	if (fd < 0)
		return -1;
	written = write(fd, text, strlen(text));
	err = errno;
	close(fd);
	if (written < 0) {
		errno = err;
		return -1;
	}
	return 0;
}

static int read_text(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t got;
	int err;

	if (fd < 0)
		return -1;
	got = read(fd, buf, len - 1);
	err = errno;
	close(fd);
	if (got < 0) {
		errno = err;
		return -1;
	}
	buf[got] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	return 0;
}

/* --- The UAPI --------------------------------------------------------- */

static bool is_hermes(int fd)
{
	drmVersionPtr version = drmGetVersion(fd);
	bool hermes = version && !strcmp(version->name, "hermes-kms");

	drmFreeVersion(version);
	return hermes;
}

static int open_ro(const struct card *card)
{
	return open(card->path, O_RDONLY | O_CLOEXEC);
}

static gid_t saved_groups[64];
static int saved_group_count;

/*
 * Act as an unprivileged user: its uid, a gid of the same number and no
 * supplementary groups, so that root's groups grant nothing a real user would
 * not have. Only while no other thread runs.
 */
static int become(uid_t uid)
{
	saved_group_count = getgroups(64, saved_groups);
	if (saved_group_count < 0 || setgroups(0, NULL) || setegid((gid_t)uid) ||
	    seteuid(uid))
		return -1;
	return 0;
}

static void become_root(void)
{
	if (seteuid(0) || setegid(0) ||
	    setgroups((size_t)saved_group_count, saved_groups)) {
		perror("session-isolation: returning to root");
		exit(1);
	}
}

/*
 * Open as another user. The driver checks the credentials a descriptor was
 * opened with, so they follow the descriptor wherever it goes afterwards.
 */
static int open_as(uid_t uid, const char *path, int flags)
{
	int fd = -1;
	int err;

	if (!become(uid))
		fd = open(path, flags | O_CLOEXEC);
	err = errno;
	become_root();
	errno = err;
	return fd;
}

static int select_output(int fd, unsigned int index)
{
	struct drm_hermes_kms_select_output request = { .output_index = index };

	return ioctl(fd, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &request);
}

/* Output changes are rate limited per output; wait those out. */
static int set_output(int fd, const struct mode *mode, uint64_t *session_id)
{
	for (int attempt = 0; attempt < 100; attempt++) {
		struct drm_hermes_kms_set_output request = { 0 };

		if (mode) {
			request.enabled = 1;
			request.width = mode->width;
			request.height = mode->height;
			request.refresh_hz = mode->refresh;
		}
		if (!ioctl(fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request)) {
			if (session_id)
				*session_id = request.session_id;
			return 0;
		}
		if (errno != EAGAIN)
			return -1;
		sleep_ms(50);
	}
	errno = EAGAIN;
	return -1;
}

static int claim(int fd, unsigned int index, uint64_t *session_id)
{
	if (index && select_output(fd, index))
		return -1;
	return set_output(fd, &MODE_A, session_id);
}

static int release(int fd)
{
	return set_output(fd, NULL, NULL);
}

static int session_op(int fd, uint32_t operation, struct token *out)
{
	struct drm_hermes_kms_session_access request = { .operation = operation };

	if (out)
		memset(out, 0, sizeof(*out));
	if (ioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request))
		return -1;
	if (out) {
		out->value[0] = request.token[0];
		out->value[1] = request.token[1];
		out->session_id = request.session_id;
		out->output_index = request.output_index;
	}
	return 0;
}

static struct drm_hermes_kms_session_access bind_request(const struct token *t)
{
	struct drm_hermes_kms_session_access request = {
		.operation = HERMES_KMS_SESSION_ACCESS_BIND,
		.session_id = t->session_id,
		.output_index = t->output_index,
	};

	request.token[0] = t->value[0];
	request.token[1] = t->value[1];
	return request;
}

static int access_raw(int fd, struct drm_hermes_kms_session_access request)
{
	return ioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request);
}

static int bind(int fd, const struct token *t)
{
	return access_raw(fd, bind_request(t));
}

static int get_token(int fd, struct token *t)
{
	return session_op(fd, HERMES_KMS_SESSION_ACCESS_GET_TOKEN, t);
}

static int unbind(int fd)
{
	return session_op(fd, HERMES_KMS_SESSION_ACCESS_UNBIND, NULL);
}

/* --- Consumer tokens (uapi >= 16) --- */

/* SESSION_ACCESS with only an operation and a token ID: the owner's calls. */
static int token_op(int fd, uint32_t operation, uint64_t token_id,
		    struct drm_hermes_kms_session_access *out)
{
	struct drm_hermes_kms_session_access request = {
		.operation = operation,
		.token_id = token_id,
	};
	int ret = ioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request);
	int err = errno;

	if (out)
		*out = request;
	errno = err;
	return ret;
}

static int issue(int fd, struct token *t, uint64_t *id)
{
	struct drm_hermes_kms_session_access request;

	memset(t, 0, sizeof(*t));
	*id = 0;
	if (token_op(fd, HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN, 0, &request))
		return -1;
	t->value[0] = request.token[0];
	t->value[1] = request.token[1];
	t->session_id = request.session_id;
	t->output_index = request.output_index;
	*id = request.token_id;
	return 0;
}

/* How many descriptors are bound with token @id, or UINT64_MAX. */
static uint64_t query(int fd, uint64_t id)
{
	struct drm_hermes_kms_session_access request;

	if (token_op(fd, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN, id, &request))
		return UINT64_MAX;
	return request.bound_count;
}

/* BIND, and the ID of the token it says the binding was made with. */
static int bind_id(int fd, const struct token *t, uint64_t *id)
{
	struct drm_hermes_kms_session_access request = bind_request(t);

	*id = UINT64_MAX;
	if (ioctl(fd, DRM_IOCTL_HERMES_KMS_SESSION_ACCESS, &request))
		return -1;
	*id = request.token_id;
	return 0;
}

static bool same_token(const uint64_t a[2], const uint64_t b[2])
{
	return a[0] == b[0] && a[1] == b[1];
}

static int get_status(int fd, struct drm_hermes_kms_status *status)
{
	memset(status, 0, sizeof(*status));
	return ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_STATUS, status);
}

static int status_ok(int fd)
{
	struct drm_hermes_kms_status status;

	return get_status(fd, &status);
}

static uint64_t bound_count(int owner)
{
	struct drm_hermes_kms_status status;

	return get_status(owner, &status) ? UINT64_MAX : status.bound_fd_count;
}

static uint64_t session_of(int fd)
{
	struct drm_hermes_kms_status status;

	return get_status(fd, &status) ? 0 : status.session_id;
}

static int get_metrics(int fd, struct drm_hermes_kms_metrics *metrics)
{
	memset(metrics, 0, sizeof(*metrics));
	return ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, metrics);
}

static int wait_frame(int fd, uint64_t after, uint32_t timeout_ms)
{
	struct drm_hermes_kms_wait_frame wait = {
		.after_sequence = after,
		.timeout_ms = timeout_ms,
	};

	return ioctl(fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait);
}

static int wait_update(int fd, uint64_t after, uint32_t timeout_ms)
{
	struct drm_hermes_kms_wait_update wait = {
		.after_frame_sequence = after,
		.after_cursor_sequence = after,
		.timeout_ms = timeout_ms,
	};

	return ioctl(fd, DRM_IOCTL_HERMES_KMS_WAIT_UPDATE, &wait);
}

static int acquire_frame(int fd, struct drm_hermes_kms_acquire_frame *frame)
{
	memset(frame, 0, sizeof(*frame));
	frame->flags = HERMES_KMS_FRAME_REQUEST_DMABUF |
		       HERMES_KMS_FRAME_REQUEST_SYNC_FILE;
	return ioctl(fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, frame);
}

static void close_frame(struct drm_hermes_kms_acquire_frame *frame)
{
	for (int i = 0; i < 4; i++)
		if (frame->dma_buf_fd[i] >= 0)
			close(frame->dma_buf_fd[i]);
	if (frame->sync_file_fd >= 0)
		close(frame->sync_file_fd);
}

static int acquire_cursor(int fd, struct drm_hermes_kms_acquire_cursor *cursor)
{
	memset(cursor, 0, sizeof(*cursor));
	cursor->flags = HERMES_KMS_CURSOR_REQUEST_DMABUF |
			HERMES_KMS_CURSOR_REQUEST_SYNC_FILE;
	return ioctl(fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, cursor);
}

static void close_cursor(struct drm_hermes_kms_acquire_cursor *cursor)
{
	for (int i = 0; i < 4; i++)
		if (cursor->dma_buf_fd[i] >= 0)
			close(cursor->dma_buf_fd[i]);
	if (cursor->sync_file_fd >= 0)
		close(cursor->sync_file_fd);
}

/* Acquire and close: did a protected export succeed, with errno if not. */
static int try_acquire(int fd)
{
	struct drm_hermes_kms_acquire_frame frame;

	if (acquire_frame(fd, &frame))
		return -1;
	close_frame(&frame);
	return 0;
}

static int try_acquire_cursor(int fd)
{
	struct drm_hermes_kms_acquire_cursor cursor;

	if (acquire_cursor(fd, &cursor))
		return -1;
	close_cursor(&cursor);
	return 0;
}

static int try_metrics(int fd)
{
	struct drm_hermes_kms_metrics metrics;

	return get_metrics(fd, &metrics);
}

/* --- The compositor ---------------------------------------------------- */

static int pipe_buffers(struct card *card, unsigned int index)
{
	struct output_pipe *p = &card->pipe[index];

	for (int b = 0; b < 2; b++) {
		struct drm_mode_create_dumb create = {
			.width = MODE_A.width,
			.height = MODE_A.height,
			.bpp = 32,
		};
		struct drm_mode_map_dumb map = { 0 };
		uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };
		void *mapped;

		if (p->map[b])
			continue;
		if (drmIoctl(card->comp, DRM_IOCTL_MODE_CREATE_DUMB, &create))
			return -1;
		p->handle[b] = create.handle;
		p->size[b] = create.size;
		handles[0] = create.handle;
		pitches[0] = create.pitch;
		if (drmModeAddFB2(card->comp, MODE_A.width, MODE_A.height,
				  DRM_FORMAT_XRGB8888, handles, pitches, offsets,
				  &p->fb[b], 0))
			return -1;
		map.handle = create.handle;
		if (drmIoctl(card->comp, DRM_IOCTL_MODE_MAP_DUMB, &map))
			return -1;
		mapped = mmap(NULL, create.size, PROT_READ | PROT_WRITE,
			      MAP_SHARED, card->comp, (off_t)map.offset);
		if (mapped == MAP_FAILED)
			return -1;
		p->map[b] = mapped;
		p->mark[b] = next_mark++;
		__atomic_store_n(p->map[b], p->mark[b], __ATOMIC_SEQ_CST);
	}
	return 0;
}

static void pipe_free(struct card *card, unsigned int index)
{
	struct output_pipe *p = &card->pipe[index];

	for (int b = 0; b < 2; b++) {
		struct drm_mode_destroy_dumb destroy = { .handle = p->handle[b] };

		if (p->map[b])
			munmap(p->map[b], p->size[b]);
		p->map[b] = NULL;
		if (p->fb[b])
			drmModeRmFB(card->comp, p->fb[b]);
		p->fb[b] = 0;
		if (p->handle[b])
			drmIoctl(card->comp, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
		p->handle[b] = 0;
	}
}

/* Scan @fb out on @index, with the mode the output's owner asked for. */
static int pipe_show(struct card *card, unsigned int index, uint32_t fb)
{
	struct output_pipe *p = &card->pipe[index];
	drmModeConnector *conn = drmModeGetConnector(card->comp, p->connector_id);
	drmModeModeInfo mode;
	bool found = false;
	int ret;

	if (!conn)
		return -1;
	for (int i = 0; i < conn->count_modes && !found; i++) {
		mode = conn->modes[i];
		found = mode.hdisplay == MODE_A.width &&
			mode.vdisplay == MODE_A.height &&
			mode.vrefresh == MODE_A.refresh;
	}
	drmModeFreeConnector(conn);
	if (!found) {
		errno = ENOENT;
		return -1;
	}
	ret = drmModeSetCrtc(card->comp, p->crtc_id, fb, 0, 0, &p->connector_id,
			     1, &mode);
	if (!ret)
		p->lit = true;
	return ret;
}

static int pipe_light(struct card *card, unsigned int index)
{
	struct output_pipe *p = &card->pipe[index];

	if (pipe_buffers(card, index))
		return -1;
	return pipe_show(card, index, p->fb[p->front]);
}

static void pipe_dark(struct card *card, unsigned int index)
{
	struct output_pipe *p = &card->pipe[index];

	if (p->lit)
		drmModeSetCrtc(card->comp, p->crtc_id, 0, 0, 0, NULL, 0, NULL);
	p->lit = false;
}

static void flip_done(int fd, unsigned int frame, unsigned int sec,
		      unsigned int usec, void *data)
{
	(void)fd;
	(void)frame;
	(void)sec;
	(void)usec;
	*(bool *)data = true;
}

/* Draw a new mark into the back buffer and flip to it. */
static int pipe_flip(struct card *card, unsigned int index)
{
	struct output_pipe *p = &card->pipe[index];
	drmEventContext events = {
		.version = 2,
		.page_flip_handler = flip_done,
	};
	unsigned int back = p->front ^ 1;
	bool done = false;

	p->mark[back] = next_mark++;
	__atomic_store_n(p->map[back], p->mark[back], __ATOMIC_SEQ_CST);
	if (drmModePageFlip(card->comp, p->crtc_id, p->fb[back],
			    DRM_MODE_PAGE_FLIP_EVENT, &done))
		return -1;
	while (!done) {
		struct pollfd pfd = { .fd = card->comp, .events = POLLIN };
		int ready = poll(&pfd, 1, 1000);

		if (ready <= 0) {
			if (!ready)
				errno = ETIMEDOUT;
			return -1;
		}
		if (drmHandleEvent(card->comp, &events))
			return -1;
	}
	p->front = back;
	return 0;
}

static int pipe_buffer_of(const struct output_pipe *p, uint32_t fb)
{
	for (int b = 0; b < 2; b++)
		if (p->fb[b] == fb)
			return b;
	return -1;
}

/* --- Waiting in another thread ----------------------------------------- */

struct waiter {
	pthread_t thread;
	int fd;
	bool update;
	atomic_bool started;
	int ret;
	int err;
	uint64_t end_ms;
	atomic_bool done;
};

static void *waiter_main(void *arg)
{
	struct waiter *w = arg;

	atomic_store(&w->started, true);
	w->ret = w->update ? wait_update(w->fd, NEVER, 10000) :
			     wait_frame(w->fd, NEVER, 10000);
	w->err = errno;
	w->end_ms = now_ms();
	atomic_store(&w->done, true);
	return NULL;
}

/* Start a wait no frame can end, and give it time to block. */
static int waiter_start(struct waiter *w, int fd, bool update)
{
	memset(w, 0, sizeof(*w));
	w->fd = fd;
	w->update = update;
	atomic_init(&w->started, false);
	atomic_init(&w->done, false);
	if (pthread_create(&w->thread, NULL, waiter_main, w))
		return -1;
	while (!atomic_load(&w->started))
		sleep_ms(1);
	sleep_ms(150);
	return 0;
}

/*
 * Join, and say whether the wait ended with @err no later than WAKE_LIMIT_MS
 * after @since, when the call that should end it returned.
 */
static bool waiter_ended(struct waiter *w, int err, uint64_t since)
{
	bool in_time;

	pthread_join(w->thread, NULL);
	in_time = w->end_ms <= since + WAKE_LIMIT_MS;
	if (w->ret == 0 || w->err != err || !in_time)
		fprintf(stderr, "     the wait returned %d (%s), %" PRId64 " ms after the call\n",
			w->ret, w->ret ? strerror(w->err) : "a frame",
			(int64_t)(w->end_ms - since));
	return w->ret < 0 && w->err == err && in_time;
}

/* Is the wait still blocked? For waits that nothing so far should end. */
static bool waiter_waiting(struct waiter *w)
{
	return !atomic_load(&w->done);
}

/* --- Phases ------------------------------------------------------------ */

static void phase_public(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_identity identity;
	struct drm_hermes_kms_status status;
	struct drm_hermes_kms_caps caps;
	int probe = open_ro(card);
	int owner = open_ro(card);
	int before = count_fds();
	uint64_t session = 0;

	EXPECT_OK(get_status(probe, &status), "an idle output's status is public");
	CHECK(!(status.flags & HERMES_KMS_STATUS_SESSION_OWNED) &&
		      !status.session_id,
	      "the idle output reports no session");

	EXPECT_OK(claim(owner, 0, &session), "an owner claims output 0");
	EXPECT_ERR(get_status(probe, &status), EACCES,
		   "a live session's status is not public");
	EXPECT_ERR(try_metrics(probe), EACCES, "nor are its metrics");
	EXPECT_ERR(wait_frame(probe, 0, 0), EACCES,
		   "an unbound descriptor cannot wait for its frames");
	EXPECT_ERR(wait_update(probe, 0, 0), EACCES, "nor for its updates");
	EXPECT_ERR(try_acquire(probe), EACCES, "nor acquire its frame");
	EXPECT_ERR(try_acquire_cursor(probe), EACCES, "nor its cursor");
	CHECK(count_fds() == before, "the refused acquires installed no descriptor");

	memset(&identity, 0, sizeof(identity));
	EXPECT_OK(ioctl(probe, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity),
		  "identity stays public during a session");
	memset(&caps, 0, sizeof(caps));
	EXPECT_OK(ioctl(probe, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps),
		  "so do the capabilities");

	EXPECT_OK(get_status(owner, &status), "the owner reads its status");
	CHECK(status.session_id == session &&
		      (status.flags & HERMES_KMS_STATUS_SESSION_OWNED),
	      "the owner sees its own session");
	EXPECT_OK(release(owner), "the owner ends its session");
	EXPECT_OK(get_status(probe, &status),
		  "the status is public again once the output is idle");
	CHECK(!(status.flags & HERMES_KMS_STATUS_SESSION_OWNED) &&
		      !status.session_id,
	      "and it shows no session");
	close(probe);
	close(owner);
}

static void phase_forgery(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_session_access request;
	struct drm_hermes_kms_metrics before, after;
	struct drm_hermes_kms_status status;
	struct token t, again;
	int owner = open_ro(card);
	int consumer = open_ro(card);
	unsigned int rejected = 0;
	unsigned int guessed = 0;
	unsigned int seed = (unsigned int)now_ms();

	if (claim(owner, 0, NULL) || get_token(owner, &t)) {
		CHECK(false, "set up a session: %s", strerror(errno));
		goto out;
	}
	get_metrics(owner, &before);

	/* Malformed requests are refused before any token is compared. */
	request = bind_request(&t);
	request.token[0] = request.token[1] = 0;
	EXPECT_ERR(access_raw(consumer, request), EINVAL, "a zero token is malformed");
	request = bind_request(&t);
	request.session_id = 0;
	EXPECT_ERR(access_raw(consumer, request), EINVAL, "so is session 0");
	request = bind_request(&t);
	request.output_index = card->output_count;
	EXPECT_ERR(access_raw(consumer, request), EINVAL,
		   "so is an output past the last");
	request.output_index = UINT32_MAX;
	EXPECT_ERR(access_raw(consumer, request), EINVAL,
		   "so is output UINT32_MAX");
	request = bind_request(&t);
	request.flags = 1;
	EXPECT_ERR(access_raw(consumer, request), EINVAL, "so is a flag");
	request = bind_request(&t);
	request.result_flags = HERMES_KMS_SESSION_ACCESS_RESULT_BOUND;
	EXPECT_ERR(access_raw(consumer, request), EINVAL,
		   "so is a result flag passed in");
	request = bind_request(&t);
	request.reserved[1] = 1;
	EXPECT_ERR(access_raw(consumer, request), EINVAL,
		   "so is its last reserved word");
	request = bind_request(&t);
	request.bound_count = 1;
	EXPECT_ERR(access_raw(consumer, request), EINVAL,
		   "so is a bound_count passed in, which is only an output");
	request = bind_request(&t);
	request.token_id = 1;
	EXPECT_ERR(access_raw(consumer, request), EINVAL,
		   "so is a token ID: BIND finds the token by its value");
	request = bind_request(&t);
	request.operation = 0;
	EXPECT_ERR(access_raw(consumer, request), EINVAL, "so is operation 0");
	request.operation = HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN + 1;
	EXPECT_ERR(access_raw(consumer, request), EINVAL,
		   "so is an operation past the last");
	request = bind_request(&t);
	request.operation = HERMES_KMS_SESSION_ACCESS_GET_TOKEN;
	EXPECT_ERR(access_raw(owner, request), EINVAL,
		   "GET_TOKEN with the token fields set is malformed, even for the owner");
	request.operation = HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN;
	EXPECT_ERR(access_raw(owner, request), EINVAL, "so is ROTATE_TOKEN");
	request.operation = HERMES_KMS_SESSION_ACCESS_UNBIND;
	EXPECT_ERR(access_raw(consumer, request), EINVAL, "so is UNBIND");

	/* Forged tokens are refused, and counted. */
	request = bind_request(&t);
	request.token[0] ^= 1;
	EXPECT_ERR(access_raw(consumer, request), EACCES,
		   "a token with its lowest bit flipped does not bind");
	rejected++;
	request = bind_request(&t);
	request.token[1] ^= 1ULL << 63;
	EXPECT_ERR(access_raw(consumer, request), EACCES,
		   "nor one with its highest bit flipped");
	rejected++;
	if (t.value[0] != t.value[1]) {
		request = bind_request(&t);
		request.token[0] = t.value[1];
		request.token[1] = t.value[0];
		EXPECT_ERR(access_raw(consumer, request), EACCES,
			   "nor one with its halves swapped");
		rejected++;
	}
	request = bind_request(&t);
	request.session_id++;
	EXPECT_ERR(access_raw(consumer, request), EACCES,
		   "the right token does not bind another session ID");
	rejected++;
	if (t.session_id > 1) {
		request = bind_request(&t);
		request.session_id--;
		EXPECT_ERR(access_raw(consumer, request), EACCES,
			   "nor an earlier session's ID");
		rejected++;
	}
	for (int i = 0; i < 2000; i++) {
		request = bind_request(&t);
		request.token[0] = ((uint64_t)rand_r(&seed) << 33) ^
				   ((uint64_t)rand_r(&seed) << 11) ^
				   (uint64_t)rand_r(&seed);
		/* Never zero, which would be malformed rather than forged. */
		request.token[1] = (((uint64_t)rand_r(&seed) << 33) ^
				    ((uint64_t)rand_r(&seed) << 11) ^
				    (uint64_t)rand_r(&seed)) | 1;
		if (!access_raw(consumer, request)) {
			guessed++;
			unbind(consumer);
		} else if (errno == EACCES) {
			rejected++;
		}
	}
	CHECK(!guessed, "none of 2000 random tokens binds");

	get_metrics(owner, &after);
	CHECK(after.bind_reject_count - before.bind_reject_count == rejected,
	      "bind_reject_count counted the %u forged tokens and none of the malformed requests (%" PRIu64 ")",
	      rejected, (uint64_t)(after.bind_reject_count - before.bind_reject_count));
	CHECK(after.bind_count == before.bind_count, "bind_count did not move");
	CHECK(bound_count(owner) == 0, "nothing is bound");
	EXPECT_OK(bind(consumer, &t), "the genuine token still binds afterwards");

	/* A bound consumer holds capture rights, not the owner's. */
	EXPECT_ERR(get_token(consumer, &again), EACCES,
		   "a consumer cannot read the session's token");
	EXPECT_ERR(session_op(consumer, HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN, NULL),
		   EACCES, "nor rotate it");
	EXPECT_ERR(session_op(consumer, HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, NULL),
		   EACCES, "nor revoke the session's bindings");
	EXPECT_OK(get_token(owner, &again), "the owner reads its token");
	CHECK(!memcmp(again.value, t.value, sizeof(t.value)),
	      "the refused operations left the token alone");
	EXPECT_ERR(release(consumer), EACCES, "a consumer cannot end the session");
	EXPECT_ERR(set_output(consumer, &MODE_B, NULL), EBUSY,
		   "nor reconfigure the output");
	EXPECT_OK(get_status(owner, &status), "the owner reads its status");
	CHECK(status.session_id == t.session_id &&
		      status.requested_width == MODE_A.width,
	      "the session and its mode are unchanged");
out:
	close(consumer);
	close(owner);
}

/* Each request below must fail with EINVAL, from a descriptor that has access. */
static void phase_reserved(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_wait_frame wait;
	struct drm_hermes_kms_wait_update update;
	struct drm_hermes_kms_acquire_frame frame;
	struct drm_hermes_kms_acquire_frame2 frame2;
	struct drm_hermes_kms_acquire_cursor cursor;
	struct drm_hermes_kms_select_output select;
	struct drm_hermes_kms_set_output set;
	struct drm_hermes_kms_caps caps = {0};
	struct token t;
	int owner = open_ro(card), c = open_ro(card);
	int before;

	if (claim(owner, 0, NULL) || get_token(owner, &t) || bind(c, &t) ||
	    pipe_light(card, 0) || pipe_flip(card, 0)) {
		CHECK(false, "set up a session with a frame: %s", strerror(errno));
		goto out;
	}
	EXPECT_OK(try_acquire(c), "a well-formed acquire works");
	before = count_fds();

#define REFUSED(fd, ioctl_nr, arg, what) \
	EXPECT_ERR(ioctl((fd), (ioctl_nr), (arg)), EINVAL, what)

	memset(&wait, 0, sizeof(wait));
	wait.flags = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait, "WAIT_FRAME with a flag");
	memset(&wait, 0, sizeof(wait));
	wait.reserved0 = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait, "WAIT_FRAME with reserved0");
	memset(&wait, 0, sizeof(wait));
	wait.reserved[5] = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait,
		"WAIT_FRAME with its last reserved word");

	memset(&update, 0, sizeof(update));
	update.flags = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_WAIT_UPDATE, &update, "WAIT_UPDATE with a flag");
	memset(&update, 0, sizeof(update));
	update.reserved0 = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_WAIT_UPDATE, &update, "WAIT_UPDATE with reserved0");
	memset(&update, 0, sizeof(update));
	update.reserved[4] = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_WAIT_UPDATE, &update,
		"WAIT_UPDATE with its last reserved word");

	memset(&frame, 0, sizeof(frame));
	frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF | (1ULL << 63);
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame,
		"ACQUIRE_FRAME with an unknown request flag");
	memset(&frame, 0, sizeof(frame));
	frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF;
	frame.reserved0 = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame,
		"ACQUIRE_FRAME with reserved0");
	memset(&frame, 0, sizeof(frame));
	frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF;
	frame.exporter[HERMES_KMS_EXPORTER_NAME_LEN - 1] = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame,
		"ACQUIRE_FRAME with a nonzero output exporter");
	memset(&frame, 0, sizeof(frame));
	frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF;
	frame.reserved[0] = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame,
		"ACQUIRE_FRAME with its reserved word");
	/* Reserved words before CAP_FRAME_CROP, and output only since. */
	for (int i = 0; i < 4; i++) {
		memset(&frame, 0, sizeof(frame));
		frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF;
		*(__u32 *[]){ &frame.crop_x, &frame.crop_y, &frame.crop_width,
			      &frame.crop_height }[i] = 1;
		REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame,
			"ACQUIRE_FRAME with a crop on input");
	}
	memset(&frame2, 0, sizeof(frame2));
	frame2.frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF;
	frame2.color.reserved[1] = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2, &frame2,
		"ACQUIRE_FRAME2 with anything in its colour output");

	memset(&cursor, 0, sizeof(cursor));
	cursor.flags = HERMES_KMS_CURSOR_REQUEST_DMABUF | (1ULL << 9);
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &cursor,
		"ACQUIRE_CURSOR with an unknown request flag");
	memset(&cursor, 0, sizeof(cursor));
	cursor.reserved_alignment = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &cursor,
		"ACQUIRE_CURSOR with its alignment word");
	memset(&cursor, 0, sizeof(cursor));
	cursor.reserved[5] = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR, &cursor,
		"ACQUIRE_CURSOR with its last reserved word");

	memset(&select, 0, sizeof(select));
	select.flags = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &select, "SELECT_OUTPUT with a flag");
	memset(&select, 0, sizeof(select));
	select.reserved[7] = 1;
	REFUSED(c, DRM_IOCTL_HERMES_KMS_SELECT_OUTPUT, &select,
		"SELECT_OUTPUT with its last reserved word");

	memset(&set, 0, sizeof(set));
	set.enabled = 1;
	set.flags = 1U << 31;
	REFUSED(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set,
		"SET_OUTPUT with an unknown flag");
	set.flags = HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ;
	REFUSED(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set,
		"SET_OUTPUT with zero millihertz");
	set.refresh_hz = 999;
	REFUSED(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set,
		"SET_OUTPUT below one Hz");
	EXPECT_OK(ioctl(owner, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps),
		  "read the card's refresh limit");
	set.refresh_hz = caps.max_refresh_hz * 1000U + 1;
	REFUSED(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set,
		"SET_OUTPUT one millihertz above the configured limit");
	set.flags = 0;
	set.refresh_hz = 4295027U; /* Would wrap to 59704 mHz in 32 bits. */
	REFUSED(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set,
		"SET_OUTPUT with overflowing whole Hz");
	memset(&set, 0, sizeof(set));
	set.flags = HERMES_KMS_SET_OUTPUT_SDR_ONLY;
	REFUSED(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set,
		"SET_OUTPUT disabling with a flag");
	memset(&set, 0, sizeof(set));
	set.enabled = 2;
	REFUSED(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &set,
		"SET_OUTPUT with enabled other than 0 or 1");
#undef REFUSED

	CHECK(count_fds() == before, "the refused requests installed no descriptor");
	CHECK(session_of(c) == t.session_id && session_of(owner) == t.session_id,
	      "and changed neither the binding nor the session");
out:
	pipe_dark(card, 0);
	close(c);
	close(owner);
}

/* Closing the exported fds does not acknowledge the read. */
static int hold_frame(int fd, bool color, struct drm_hermes_kms_release_frame *receipt)
{
	struct drm_hermes_kms_acquire_frame2 request = {0};
	struct drm_hermes_kms_acquire_frame *frame = &request.frame;

	frame->flags = HERMES_KMS_FRAME_REQUEST_DMABUF | HERMES_KMS_FRAME_REQUEST_HOLD;
	if (ioctl(fd, color ? DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2 :
		  DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &request))
		return -1;
	close_frame(frame);
	if (!(frame->flags & HERMES_KMS_FRAME_HELD) || !frame->hold_id) {
		errno = EPROTO;
		return -1;
	}
	memset(receipt, 0, sizeof(*receipt));
	receipt->sequence = frame->sequence;
	receipt->hold_id = frame->hold_id;
	return 0;
}

static int return_frame(int fd, struct drm_hermes_kms_release_frame *receipt)
{
	return ioctl(fd, DRM_IOCTL_HERMES_KMS_RELEASE_FRAME, receipt);
}

/* A readable request with no writable result must leave no resources behind. */
static void check_copy_failure(int owner, int fd, unsigned long cmd, uint64_t flags)
{
	struct drm_hermes_kms_metrics metrics = {0};
	size_t size = _IOC_SIZE(cmd);
	int before = count_fds();
	uint64_t *request;

	request = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (request == MAP_FAILED) {
		CHECK(false, "map acquire request");
		return;
	}
	/* All three requests start with the flags word. */
	*request = flags;
	if (mprotect(request, size, PROT_READ)) {
		CHECK(false, "make acquire result read-only");
	} else {
		EXPECT_ERR(ioctl(fd, cmd, request), EFAULT, "cannot copy acquire result %#lx", cmd);
		CHECK(before >= 0 && count_fds() == before, "failed copy installed no descriptors");
		CHECK(!get_metrics(owner, &metrics) && !metrics.active_frame_holds,
		      "failed copy left no active hold");
	}
	munmap(request, size);
}

static void check_acquire_delivery(struct card *card, int owner, int fd)
{
	struct drm_mode_create_dumb create = { .width = 64, .height = 64, .bpp = 32 };
	struct drm_mode_destroy_dumb destroy = {0};
	struct drm_hermes_kms_acquire_cursor cursor;
	struct drm_hermes_kms_acquire_frame frame;
	uint32_t crtc = card->pipe[0].crtc_id;
	uint64_t flags = HERMES_KMS_FRAME_REQUEST_DMABUF | HERMES_KMS_FRAME_REQUEST_SYNC_FILE;

#ifdef __i386__
	/* Pre-v11 packed frames have the same prefix through damage_y2. */
	unsigned long packed = DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_ACQUIRE_FRAME,
					unsigned char[172]);

	check_copy_failure(owner, fd, packed, flags);
	memset(&frame, 0, sizeof(frame));
	frame.flags = flags;
	frame.damage_y2 = UINT32_MAX;
	if (ioctl(fd, packed, &frame)) {
		CHECK(false, "acquire a packed v10 frame");
	} else {
		CHECK(frame.dma_buf_fd[0] >= 0 && frame.sync_file_fd >= 0,
		      "packed v10 returned both files");
		CHECK(frame.damage_y2 == 0, "packed v10 overwrote the last damage coordinate");
		close_frame(&frame);
	}
#endif
	flags |= HERMES_KMS_FRAME_REQUEST_HOLD;
	check_copy_failure(owner, fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, flags);
	check_copy_failure(owner, fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME2, flags);
	if (acquire_frame(fd, &frame)) {
		CHECK(false, "acquire again after a failed copy");
	} else {
		CHECK(!(frame.flags & HERMES_KMS_FRAME_DAMAGE_VALID),
		      "failed delivery does not advance damage history");
		close_frame(&frame);
	}

	if (drmIoctl(card->comp, DRM_IOCTL_MODE_CREATE_DUMB, &create)) {
		CHECK(false, "create cursor buffer");
		return;
	}
	destroy.handle = create.handle;
	EXPECT_OK(drmModeSetCursor(card->comp, crtc, create.handle, 64, 64), "show cursor");
	check_copy_failure(owner, fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_CURSOR,
			   HERMES_KMS_CURSOR_REQUEST_DMABUF | HERMES_KMS_CURSOR_REQUEST_SYNC_FILE);
	if (acquire_cursor(fd, &cursor)) {
		CHECK(false, "capture cursor after a failed copy");
	} else {
		CHECK(cursor.dma_buf_fd[0] >= 0 && cursor.sync_file_fd >= 0,
		      "cursor capture returned both files");
		close_cursor(&cursor);
	}
	EXPECT_OK(drmModeSetCursor(card->comp, crtc, 0, 0, 0), "hide cursor");
	drmIoctl(card->comp, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
}

static void phase_holds(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_release_frame a = {0}, b = {0}, stale;
	struct drm_hermes_kms_acquire_frame bad = { .flags = HERMES_KMS_FRAME_REQUEST_HOLD };
	struct drm_hermes_kms_metrics m = {0}, after = {0};
	struct drm_hermes_kms_caps caps = {0};
	struct token t, other;
	uint64_t token;
	int owner = open_ro(card), c = open_ro(card), second = open_ro(card);
	int before;

	if (claim(owner, 0, NULL) || get_token(owner, &t) || issue(owner, &other, &token) ||
	    bind(c, &t) || bind(second, &other) || pipe_light(card, 0) || pipe_flip(card, 0)) {
		CHECK(false, "set up two readers: %s", strerror(errno));
		goto out;
	}
	CHECK(!ioctl(owner, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps) &&
	      (caps.flags & HERMES_KMS_CAP_RELEASE_FRAME), "bounded retention advertised");
	EXPECT_ERR(ioctl(c, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &bad), EINVAL,
		   "metadata alone cannot hold a buffer");
	check_acquire_delivery(card, owner, c);
	int readers[HERMES_KMS_MAX_FRAME_HOLDS];
	unsigned int n = 0;

	for (; n < HERMES_KMS_MAX_FRAME_HOLDS; n++) {
		readers[n] = open_ro(card);
		if (bind(readers[n], &t) || hold_frame(readers[n], false, &stale)) {
			close(readers[n]);
			break;
		}
	}
	CHECK(n == HERMES_KMS_MAX_FRAME_HOLDS, "fill the bounded reader list");
	EXPECT_ERR(hold_frame(c, false, &a), ENOSPC, "an additional reader is refused");
	while (n)
		close(readers[--n]);
	EXPECT_OK(hold_frame(c, false, &a), "first reader holds the frame");
	before = count_fds();
	EXPECT_ERR(hold_frame(c, true, &stale), EBUSY, "only one outstanding hold per file");
	CHECK(count_fds() == before, "failed held acquire installed no descriptors");
	EXPECT_OK(hold_frame(second, true, &b), "colour acquire holds the same frame");
	CHECK(a.sequence == b.sequence && a.hold_id != b.hold_id, "distinct receipts");
	EXPECT_ERR(return_frame(second, &a), ESTALE, "another reader cannot return our frame");
	stale = a;
	stale.sequence++;
	EXPECT_ERR(return_frame(c, &stale), ESTALE, "wrong sequence leaves the hold intact");
	stale = a;
	stale.reserved[0] = 1;
	EXPECT_ERR(return_frame(c, &stale), EINVAL, "reserved release input refused");
	CHECK(!get_metrics(owner, &m) && m.active_frame_holds == 2, "both holds remain");
	CHECK(!return_frame(c, &a) && !a.result_flags, "first reader completes normally");
	EXPECT_ERR(return_frame(c, &a), ESTALE, "a release cannot be replayed");
	EXPECT_OK(hold_frame(c, false, &stale), "reacquire the same sequence");
	EXPECT_ERR(return_frame(c, &a), ESTALE, "old receipt cannot release the new read");
	EXPECT_OK(return_frame(c, &stale), "release the new read");
	EXPECT_OK(pipe_flip(card, 0), "flip completes even if the last reader never releases");
	CHECK(!get_metrics(owner, &after) && !after.active_frame_holds &&
	      after.expired_hold_count == m.expired_hold_count + 1 &&
	      after.deferred_flip_count == m.deferred_flip_count + 1,
	      "one extra vblank, one expired reader");
	CHECK(!return_frame(second, &b) && b.result_flags == HERMES_KMS_RELEASE_FRAME_EXPIRED,
	      "late reader must discard the frame");
	EXPECT_OK(hold_frame(c, false, &a), "session token holds");
	EXPECT_OK(hold_frame(second, false, &b), "consumer token holds");
	EXPECT_OK(token_op(owner, HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN, token, NULL),
		  "revoke the second reader");
	EXPECT_ERR(return_frame(second, &b), EACCES, "revoked reader loses release access");
	CHECK(!get_metrics(owner, &m) && m.active_frame_holds == 1, "only the first hold remains");
	EXPECT_OK(unbind(c), "unbind cancels the first hold");
	CHECK(!get_metrics(owner, &m) && !m.active_frame_holds, "no orphan on unbind");
	CHECK(!bind(c, &t) && !hold_frame(c, false, &a), "bind and hold before close");
	close(c);
	c = -1;
	CHECK(!get_metrics(owner, &m) && !m.active_frame_holds, "last close drops the hold");
	CHECK(!bind(second, &t) && !hold_frame(second, true, &b) &&
	      !hold_frame(owner, false, &a), "bound and owner holds coexist");
	EXPECT_OK(session_op(owner, HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, NULL),
		  "revoke every binding");
	CHECK(!get_metrics(owner, &m) && m.active_frame_holds == 1,
	      "revoking bindings preserves the owner's hold");
	pipe_dark(card, 0);
	CHECK(!return_frame(owner, &a) && a.result_flags == HERMES_KMS_RELEASE_FRAME_EXPIRED,
	      "a CRTC disable invalidates the read");
	CHECK(!get_metrics(owner, &m) && !m.active_frame_holds, "disable leaves no holds");
out:
	pipe_dark(card, 0);
	if (c >= 0)
		close(c);
	close(second);
	close(owner);
}

static void phase_outputs(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_metrics m0, m1, n0, n1;
	struct token ta, tb, forged, again;
	int oa = open_ro(card), ob = open_ro(card);
	int c = open_ro(card), d = open_ro(card), e = open_ro(card);

	if (claim(oa, 0, NULL) || claim(ob, 1, NULL) || get_token(oa, &ta) ||
	    get_token(ob, &tb)) {
		CHECK(false, "set up two sessions: %s", strerror(errno));
		goto out;
	}
	CHECK(ta.output_index == 0 && tb.output_index == 1,
	      "each owner's token names its own output");
	get_metrics(oa, &m0);
	get_metrics(ob, &m1);

	/* Another output's token, under every combination of ID and index. */
	forged = ta;
	forged.output_index = 1;
	forged.session_id = tb.session_id;
	EXPECT_ERR(bind(c, &forged), EACCES,
		   "output 0's token does not bind output 1, even with output 1's session ID");
	forged.session_id = ta.session_id;
	EXPECT_ERR(bind(c, &forged), EACCES, "nor with its own session ID");
	forged = tb;
	forged.output_index = 0;
	forged.session_id = ta.session_id;
	EXPECT_ERR(bind(c, &forged), EACCES,
		   "output 1's token does not bind output 0");
	get_metrics(oa, &n0);
	get_metrics(ob, &n1);
	CHECK(n0.bind_reject_count - m0.bind_reject_count == 1 &&
		      n1.bind_reject_count - m1.bind_reject_count == 2,
	      "each refusal is counted on the output it targeted");

	EXPECT_OK(bind(c, &ta), "a consumer binds output 0");
	EXPECT_ERR(select_output(c, 1), EACCES,
		   "it cannot select output 1 while another session owns it");
	CHECK(session_of(c) == ta.session_id,
	      "and the refusal left it bound to output 0");
	EXPECT_OK(bind(d, &tb), "a second consumer binds output 1");

	EXPECT_OK(bind(c, &tb), "the first consumer rebinds to output 1");
	CHECK(bound_count(oa) == 0 && bound_count(ob) == 2,
	      "the rebind released its binding to output 0");
	EXPECT_OK(bind(c, &ta), "and back to output 0");
	CHECK(bound_count(oa) == 1 && bound_count(ob) == 1,
	      "each output counts its own consumers");

	EXPECT_OK(session_op(oa, HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, &again),
		  "output 0's owner revokes its bindings");
	EXPECT_ERR(status_ok(c), EACCES, "its consumer lost access");
	EXPECT_OK(status_ok(d), "output 1's consumer kept access");
	CHECK(bound_count(ob) == 1, "output 1 still counts its consumer");
	EXPECT_OK(session_op(oa, HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN, NULL),
		  "output 0's owner rotates its token");
	EXPECT_OK(bind(e, &tb), "output 1's token still binds");

	EXPECT_ERR(select_output(oa, 1), EBUSY, "an owner cannot select another output");
	EXPECT_ERR(bind(oa, &tb), EBUSY, "nor bind another output's session");
	CHECK(session_of(oa) == ta.session_id, "and it still owns output 0");
	EXPECT_OK(get_token(ob, &again), "output 1's owner reads its token");
	CHECK(again.output_index == 1 && again.session_id == tb.session_id &&
		      !memcmp(again.value, tb.value, sizeof(tb.value)),
	      "output 0's revocation and rotation did not touch it");
out:
	close(c);
	close(d);
	close(e);
	close(oa);
	close(ob);
	c = open_ro(card);
	EXPECT_OK(status_ok(c), "closing both owners left output 0 idle");
	close(c);
}

static void phase_devices(void)
{
	struct token t0, t1, forged;
	int o0 = open_ro(&cards[0]), o1 = open_ro(&cards[1]);
	int on1 = open_ro(&cards[1]), on0 = open_ro(&cards[0]);
	struct drm_hermes_kms_status status;

	if (claim(o0, 0, NULL) || claim(o1, 0, NULL) || get_token(o0, &t0) ||
	    get_token(o1, &t1)) {
		CHECK(false, "set up a session on each card: %s", strerror(errno));
		goto out;
	}
	EXPECT_ERR(bind(on1, &t0), EACCES, "card 0's token does not bind card 1");
	forged = t0;
	forged.session_id = t1.session_id;
	EXPECT_ERR(bind(on1, &forged), EACCES,
		   "nor with card 1's session ID");
	EXPECT_ERR(bind(on0, &t1), EACCES, "card 1's token does not bind card 0");
	EXPECT_OK(bind(on1, &t1), "a consumer binds card 1");
	EXPECT_OK(bind(on0, &t0), "another binds card 0");

	EXPECT_OK(session_op(o0, HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, NULL),
		  "card 0's owner revokes its bindings");
	EXPECT_ERR(status_ok(on0), EACCES, "card 0's consumer lost access");
	EXPECT_OK(status_ok(on1), "card 1's consumer kept access");
	close(o0);
	o0 = -1;
	EXPECT_OK(get_status(on1, &status), "card 0's owner closed, and card 1's consumer still reads status");
	CHECK(status.session_id == t1.session_id &&
		      (status.flags & HERMES_KMS_STATUS_OUTPUT_ENABLED),
	      "card 1's session and output are unaffected");
out:
	if (o0 >= 0)
		close(o0);
	close(o1);
	close(on0);
	close(on1);
}

static void phase_descriptors(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_metrics before, after;
	struct token t, forged;
	int owner = open_ro(card);
	int c = open_ro(card);
	int other = open_ro(card);
	int copy = -1;
	pid_t child;
	int wstatus = 0;

	if (claim(owner, 0, NULL) || get_token(owner, &t)) {
		CHECK(false, "set up a session: %s", strerror(errno));
		goto out;
	}
	EXPECT_OK(bind(c, &t), "a consumer binds");
	copy = dup(c);
	EXPECT_OK(status_ok(copy), "a duplicate of its descriptor shares the binding");
	child = fork();
	if (child == 0)
		_exit(status_ok(c) ? 1 : 0);
	CHECK(child > 0 && waitpid(child, &wstatus, 0) == child &&
		      WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0,
	      "so does a child that inherited it");
	EXPECT_ERR(status_ok(other), EACCES,
		   "a second open of the card in the same process is not bound");
	CHECK(bound_count(owner) == 1, "duplicates count as one binding");

	EXPECT_OK(unbind(copy), "unbinding through the duplicate");
	EXPECT_ERR(status_ok(c), EACCES, "drops the original's access too");
	EXPECT_OK(bind(c, &t), "the consumer binds again");
	close(c);
	c = -1;
	EXPECT_OK(status_ok(copy),
		  "closing one descriptor keeps the binding while a duplicate is open");
	CHECK(bound_count(owner) == 1, "and it is still counted");
	close(copy);
	copy = -1;
	CHECK(bound_count(owner) == 0, "closing the last one releases it");

	/* bound_fd_count leaves the owner out, even if it binds itself. */
	forged = t;
	forged.value[0] ^= 1;
	EXPECT_ERR(bind(owner, &forged), EACCES,
		   "an owner's forged token is refused like anyone's");
	get_metrics(owner, &before);
	EXPECT_OK(bind(owner, &t), "an owner may bind its own session");
	get_metrics(owner, &after);
	CHECK(bound_count(owner) == 0 && after.bind_count == before.bind_count,
	      "which records no binding and counts no consumer");
	EXPECT_OK(unbind(owner), "nor does its UNBIND take anything away");
	CHECK(session_of(owner) == t.session_id, "it still owns the session");
out:
	if (copy >= 0)
		close(copy);
	if (c >= 0)
		close(c);
	close(other);
	close(owner);
}

static void phase_revoked_fds(void)
{
	struct card *card = &cards[0];
	struct output_pipe *p = &card->pipe[0];
	struct drm_hermes_kms_acquire_frame frame;
	struct waiter frame_waiter, update_waiter, owner_waiter;
	struct token t;
	struct stat dmabuf_stat;
	int owner = open_ro(card);
	int c = open_ro(card), w = open_ro(card), u = open_ro(card);
	uint64_t *view = MAP_FAILED;
	size_t view_size = 0;
	uint64_t since;
	int buffer;
	int before;
	bool have_frame = false;

	if (claim(owner, 0, NULL) || get_token(owner, &t) ||
	    pipe_light(card, 0) || pipe_flip(card, 0)) {
		CHECK(false, "set up a session with a frame: %s", strerror(errno));
		goto out;
	}
	if (bind(c, &t) || bind(w, &t) || bind(u, &t)) {
		CHECK(false, "bind three consumers: %s", strerror(errno));
		goto out;
	}
	EXPECT_OK(wait_frame(c, 0, 1000), "the consumer sees a frame");
	EXPECT_OK(acquire_frame(c, &frame), "and acquires it");
	have_frame = frame.flags & HERMES_KMS_FRAME_DMABUF_VALID;
	buffer = pipe_buffer_of(p, frame.framebuffer_id);
	CHECK(have_frame && buffer >= 0, "as one of the compositor's buffers");
	if (!have_frame || buffer < 0)
		goto out;
	view_size = p->size[buffer];
	view = mmap(NULL, view_size, PROT_READ, MAP_SHARED, frame.dma_buf_fd[0], 0);
	CHECK(view != MAP_FAILED && __atomic_load_n(view, __ATOMIC_SEQ_CST) ==
						p->mark[buffer],
	      "its DMA-BUF reads what the compositor drew");
	if (view == MAP_FAILED)
		goto out;

	if (waiter_start(&frame_waiter, w, false) ||
	    waiter_start(&update_waiter, u, true) ||
	    waiter_start(&owner_waiter, owner, false)) {
		CHECK(false, "start the waits");
		goto out;
	}
	EXPECT_OK(session_op(owner, HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, NULL),
		  "the owner revokes every binding");
	since = now_ms();
	CHECK(waiter_ended(&frame_waiter, EACCES, since),
	      "a consumer blocked in WAIT_FRAME is woken with EACCES");
	CHECK(waiter_ended(&update_waiter, EACCES, since),
	      "so is one blocked in WAIT_UPDATE");
	CHECK(waiter_ended(&owner_waiter, EACCES, since),
	      "and the owner's own wait, which it reissues");

	before = count_fds();
	EXPECT_ERR(try_acquire(c), EACCES, "the revoked consumer cannot acquire a frame");
	EXPECT_ERR(try_acquire_cursor(c), EACCES, "nor the cursor");
	EXPECT_ERR(wait_update(c, 0, 0), EACCES, "nor wait for updates");
	EXPECT_ERR(try_metrics(c), EACCES, "nor read metrics");
	CHECK(count_fds() == before, "and was handed no new descriptor");
	EXPECT_OK(wait_frame(owner, 0, 0), "the owner still captures");

	/*
	 * The documented limit: Linux cannot recall a descriptor that was already
	 * installed. The compositor drawing into the same buffer again shows
	 * through it.
	 */
	p->mark[buffer] = next_mark++;
	__atomic_store_n(p->map[buffer], p->mark[buffer], __ATOMIC_SEQ_CST);
	CHECK(fstat(frame.dma_buf_fd[0], &dmabuf_stat) == 0 &&
		      __atomic_load_n(view, __ATOMIC_SEQ_CST) == p->mark[buffer],
	      "limit: a DMA-BUF acquired before the revocation still reads the buffer");
	EXPECT_OK(get_token(owner, &t), "the owner reads the new token");
	EXPECT_OK(bind(c, &t), "which binds the consumer again");
	EXPECT_OK(try_acquire(c), "and it acquires again");
out:
	if (view != MAP_FAILED)
		munmap(view, view_size);
	if (have_frame)
		close_frame(&frame);
	pipe_dark(card, 0);
	close(c);
	close(w);
	close(u);
	close(owner);
}

#define MAX_TOKENS HERMES_KMS_MAX_CONSUMER_TOKENS

/*
 * One token per consumer: issuing up to the limit, counting each token's
 * bindings, and revoking one consumer while every other one, the owner and
 * the session carry on. Then what ROTATE_TOKEN, REVOKE_BINDINGS and a new
 * session do to the consumer tokens.
 */
static void phase_consumer_tokens(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_session_access request, result;
	struct drm_hermes_kms_metrics before, after;
	struct drm_hermes_kms_version version;
	struct drm_hermes_kms_caps caps;
	struct token s, rotated, replacement, other, forged, extra;
	struct token ct[MAX_TOKENS];
	struct waiter w1, w2, ws, wo;
	uint64_t id[MAX_TOKENS], extra_id = 0, got = 0, since;
	int owner = open_ro(card), owner1 = open_ro(card), probe = open_ro(card);
	int c1 = open_ro(card), c2 = open_ro(card), c3 = open_ro(card);
	int cs = open_ro(card);
	bool ordered = true, distinct = true, retired = true;
	unsigned int n;

	memset(&version, 0, sizeof(version));
	memset(&caps, 0, sizeof(caps));
	ioctl(probe, DRM_IOCTL_HERMES_KMS_GET_VERSION, &version);
	ioctl(probe, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps);
	CHECK(version.uapi_version >= 16 &&
		      (caps.flags & HERMES_KMS_CAP_CONSUMER_TOKENS),
	      "the driver offers consumer tokens (uapi %u)", version.uapi_version);

	if (claim(owner, 0, NULL) || get_token(owner, &s) ||
	    claim(owner1, 1, NULL) || get_token(owner1, &other) ||
	    pipe_light(card, 0) || pipe_flip(card, 0)) {
		CHECK(false, "set up two sessions, one with a frame: %s",
		      strerror(errno));
		goto out;
	}
	get_metrics(owner, &before);

	/* Only the owner issues, and at most MAX_TOKENS at once. */
	EXPECT_ERR(token_op(probe, HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN, 0, NULL),
		   EACCES, "an unbound descriptor cannot issue a token");
	EXPECT_OK(bind(cs, &s), "a consumer binds with the session token");
	EXPECT_ERR(token_op(cs, HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN, 0, NULL),
		   EACCES, "nor can a bound consumer");
	EXPECT_ERR(token_op(owner, HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN, 1, NULL),
		   EINVAL, "ISSUE_TOKEN takes no token ID");
	for (n = 0; n < MAX_TOKENS; n++) {
		if (issue(owner, &ct[n], &id[n]))
			break;
		ordered = ordered && id[n] == n + 1;
		distinct = distinct && !same_token(ct[n].value, s.value) &&
			   ct[n].session_id == s.session_id &&
			   ct[n].output_index == 0;
		for (unsigned int m = 0; m < n; m++)
			distinct = distinct && !same_token(ct[n].value, ct[m].value);
	}
	CHECK(n == MAX_TOKENS, "the owner issues %d consumer tokens (%u)",
	      MAX_TOKENS, n);
	if (n != MAX_TOKENS)
		goto out;
	CHECK(ordered, "numbered from 1, in order");
	CHECK(distinct,
	      "each one its own, for this session and output, and none the session token");
	EXPECT_ERR(issue(owner, &extra, &extra_id), ENOSPC,
		   "one more is refused while %d are live", MAX_TOKENS);

	/* Each binding counts against the token it was made with. */
	EXPECT_OK(bind_id(c1, &ct[0], &got), "a consumer binds with token 1");
	CHECK(got == id[0], "and BIND names token 1 (%" PRIu64 ")", got);
	EXPECT_OK(bind(c2, &ct[0]), "a second consumer binds with the same token");
	EXPECT_OK(bind_id(c3, &ct[1], &got), "a third binds with token 2");
	CHECK(got == id[1], "and BIND names token 2 (%" PRIu64 ")", got);
	EXPECT_OK(bind_id(cs, &s, &got), "the session token's consumer binds again");
	CHECK(got == 0, "and BIND names token 0, the session token (%" PRIu64 ")", got);
	CHECK(bound_count(owner) == 4, "four descriptors are bound");
	CHECK(query(owner, id[0]) == 2 && query(owner, id[1]) == 1 &&
		      query(owner, 0) == 1 && query(owner, id[2]) == 0,
	      "QUERY_TOKEN counts 2 on token 1, 1 on token 2, 1 on the session token and 0 on token 3");
	EXPECT_OK(bind_id(owner, &ct[0], &got), "the owner may bind with a consumer token");
	CHECK(query(owner, id[0]) == 2 && bound_count(owner) == 4,
	      "which counts the owner nowhere");
	EXPECT_ERR(token_op(c1, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN, id[0], NULL),
		   EACCES, "a consumer cannot query a token");
	EXPECT_ERR(token_op(c1, HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN, id[1], NULL),
		   EACCES, "nor revoke one, not even another consumer's");
	EXPECT_ERR(token_op(probe, HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN, 0, NULL),
		   EACCES, "nor can an unbound descriptor");
	CHECK(query(owner, id[1]) == 1, "token 2 keeps its binding");
	request = (struct drm_hermes_kms_session_access){
		.operation = HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN,
		.token_id = id[0],
		.session_id = s.session_id,
	};
	EXPECT_ERR(access_raw(owner, request), EINVAL,
		   "QUERY_TOKEN with a session ID is malformed");
	request.operation = HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN;
	EXPECT_ERR(access_raw(owner, request), EINVAL, "so is REVOKE_TOKEN");
	CHECK(query(owner, id[0]) == 2, "and the malformed revoke dropped nothing");
	EXPECT_ERR(token_op(owner, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN, 9999, NULL),
		   ENOENT, "a token never issued is unknown");
	forged = ct[0];
	forged.output_index = 1;
	forged.session_id = other.session_id;
	EXPECT_ERR(bind(probe, &forged), EACCES,
		   "output 0's consumer token does not bind output 1");
	EXPECT_ERR(token_op(owner1, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN, id[0], NULL),
		   ENOENT, "and output 1's owner does not know it");

	/* A binding moves with its descriptor. */
	EXPECT_OK(bind(c2, &ct[2]), "the second consumer rebinds with token 3");
	CHECK(query(owner, id[0]) == 1 && query(owner, id[2]) == 1,
	      "its binding moves from token 1 to token 3");
	EXPECT_OK(unbind(c2), "it unbinds");
	CHECK(query(owner, id[2]) == 0 && bound_count(owner) == 3,
	      "and token 3's count follows");
	EXPECT_OK(bind(c2, &ct[0]), "it binds with token 1 again");

	/* Revoking token 1 cuts off its two consumers and nobody else. */
	if (waiter_start(&w1, c1, false) || waiter_start(&w2, c3, true) ||
	    waiter_start(&ws, cs, false) || waiter_start(&wo, owner, false)) {
		CHECK(false, "start the waits");
		goto out;
	}
	EXPECT_OK(token_op(owner, HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN, id[0],
			   &result),
		  "the owner revokes token 1");
	since = now_ms();
	CHECK(result.result_flags == HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED &&
		      result.bound_count == 2 && result.token_id == id[0] &&
		      !result.token[0] && !result.token[1] &&
		      result.session_id == s.session_id,
	      "REVOKE_TOKEN reports the 2 bindings it dropped, and hands out no token");
	CHECK(waiter_ended(&w1, EACCES, since),
	      "token 1's blocked WAIT_FRAME ends with EACCES");
	sleep_ms(300);
	CHECK(waiter_waiting(&w2) && waiter_waiting(&ws) && waiter_waiting(&wo),
	      "the waits on token 2, on the session token and of the owner go on");
	EXPECT_ERR(try_acquire(c1), EACCES, "token 1's consumer cannot acquire");
	EXPECT_ERR(try_acquire(c2), EACCES, "nor can the other one it was given to");
	EXPECT_ERR(status_ok(c2), EACCES, "nor read status");
	EXPECT_OK(try_acquire(c3), "token 2's consumer still acquires");
	EXPECT_OK(try_acquire(cs), "so does the session token's");
	EXPECT_OK(try_acquire(owner), "and the owner");
	CHECK(bound_count(owner) == 2, "two descriptors are still bound");
	EXPECT_ERR(token_op(owner, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN, id[0], NULL),
		   ENOENT, "the revoked token is gone");
	EXPECT_ERR(token_op(owner, HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN, id[0], NULL),
		   ENOENT, "and cannot be revoked twice");
	EXPECT_ERR(bind(c1, &ct[0]), EACCES, "nor bind again");
	EXPECT_OK(issue(owner, &extra, &extra_id), "its slot takes a new token");
	CHECK(extra_id == MAX_TOKENS + 1 && !same_token(extra.value, ct[0].value),
	      "under a new ID, %" PRIu64 ": IDs are not reused", extra_id);
	EXPECT_ERR(issue(owner, &forged, &got), ENOSPC,
		   "and the session is full again");
	EXPECT_OK(bind(c1, &extra), "the new token binds");

	/* Rotating replaces the session token alone. */
	EXPECT_OK(session_op(owner, HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN, &rotated),
		  "the owner rotates the session token");
	sleep_ms(100);
	CHECK(waiter_waiting(&w2) && waiter_waiting(&ws) && waiter_waiting(&wo),
	      "which ends no wait");
	EXPECT_ERR(bind(probe, &s), EACCES, "the old session token binds nobody new");
	EXPECT_OK(bind(c2, &ct[3]), "the consumer tokens still bind");
	CHECK(query(owner, id[1]) == 1 && query(owner, 0) == 1 &&
		      query(owner, id[3]) == 1,
	      "and every binding, the session token's too, survives");

	/* Revoking the session token is revoking token 0. */
	EXPECT_OK(token_op(owner, HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN, 0, &result),
		  "the owner revokes the session token");
	since = now_ms();
	replacement = rotated;
	replacement.value[0] = result.token[0];
	replacement.value[1] = result.token[1];
	CHECK(result.result_flags == (HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED |
				      HERMES_KMS_SESSION_ACCESS_RESULT_TOKEN_VALID) &&
		      result.bound_count == 1 && result.token_id == 0 &&
		      (result.token[0] || result.token[1]) &&
		      !same_token(replacement.value, rotated.value),
	      "it drops the session token's one binding and returns a replacement");
	CHECK(waiter_ended(&ws, EACCES, since),
	      "the session token's blocked wait ends with EACCES");
	sleep_ms(300);
	CHECK(waiter_waiting(&w2) && waiter_waiting(&wo),
	      "token 2's and the owner's go on");
	EXPECT_ERR(try_acquire(cs), EACCES, "its consumer cannot acquire");
	EXPECT_OK(try_acquire(c3), "token 2's consumer still can");
	EXPECT_ERR(bind(cs, &rotated), EACCES, "the revoked session token does not bind");
	EXPECT_OK(bind(cs, &replacement), "its replacement does");
	CHECK(query(owner, 0) == 1 && query(owner, extra_id) == 1,
	      "and counts on token 0, beside token %" PRIu64 "'s binding", extra_id);

	/* REVOKE_BINDINGS takes every consumer token with it. */
	EXPECT_OK(session_op(owner, HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, NULL),
		  "the owner revokes every binding");
	since = now_ms();
	CHECK(waiter_ended(&w2, EACCES, since), "token 2's blocked WAIT_UPDATE ends");
	CHECK(waiter_ended(&wo, EACCES, since),
	      "and so does the owner's own wait, which it reissues");
	CHECK(bound_count(owner) == 0, "nothing is bound");
	for (n = 1; n < MAX_TOKENS; n++)
		retired = retired &&
			  token_op(owner, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN,
				   id[n], NULL) && errno == ENOENT;
	retired = retired &&
		  token_op(owner, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN, extra_id,
			   NULL) && errno == ENOENT;
	CHECK(retired, "every consumer token is retired");
	EXPECT_ERR(bind(c3, &ct[1]), EACCES, "token 2 binds nobody");
	EXPECT_OK(issue(owner, &extra, &extra_id), "a token issued afterwards");
	CHECK(extra_id == MAX_TOKENS + 2, "continues the numbering (%" PRIu64 ")",
	      extra_id);
	EXPECT_OK(bind(c3, &extra), "and binds");

	get_metrics(owner, &after);
	CHECK(after.consumer_token_issue_count - before.consumer_token_issue_count ==
			      MAX_TOKENS + 2 &&
		      after.consumer_token_revoke_count -
				      before.consumer_token_revoke_count == 2 &&
		      after.binding_revoke_count - before.binding_revoke_count == 1,
	      "the metrics count %d tokens issued, 2 revoked one by one and 1 REVOKE_BINDINGS",
	      MAX_TOKENS + 2);

	/* A new session starts with no consumer tokens and numbers from 1. */
	EXPECT_OK(release(owner), "the owner ends its session");
	EXPECT_ERR(try_acquire(c3), EACCES, "which ends every binding");
	EXPECT_OK(claim(owner, 0, NULL), "and claims the output again");
	EXPECT_ERR(token_op(owner, HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN, extra_id,
			    NULL),
		   ENOENT, "the old session's tokens are unknown to the new one");
	forged = extra;
	forged.session_id = session_of(owner);
	EXPECT_ERR(bind(c3, &forged), EACCES,
		   "and do not bind it, not even under its session ID");
	EXPECT_OK(issue(owner, &extra, &extra_id), "the new session issues a token");
	CHECK(extra_id == 1, "numbered 1 again (%" PRIu64 ")", extra_id);
	EXPECT_OK(bind_id(c3, &extra, &got), "which binds");
	CHECK(got == 1 && query(owner, 1) == 1, "and counts");
out:
	pipe_dark(card, 0);
	close(c1);
	close(c2);
	close(c3);
	close(cs);
	close(probe);
	close(owner1);
	close(owner);
}

/* End a session by @how, then check that nothing carries over to the next. */
static void replace_once(const char *how)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_acquire_frame frame;
	struct token old, fresh, forged;
	struct waiter waiter;
	int owner = open_ro(card), next = open_ro(card);
	int c = open_ro(card), w = open_ro(card);
	uint64_t ended, since, started = 0;
	bool by_close = !strcmp(how, "closing");

	printf("-- ending the session by %s\n", how);
	if (claim(owner, 0, &ended) || get_token(owner, &old) ||
	    pipe_light(card, 0) || pipe_flip(card, 0) || bind(c, &old) ||
	    bind(w, &old)) {
		CHECK(false, "set up a session with a frame: %s", strerror(errno));
		goto out;
	}
	EXPECT_OK(try_acquire(c), "a consumer acquires the session's frame");
	if (waiter_start(&waiter, w, false)) {
		CHECK(false, "start the wait");
		goto out;
	}

	/* End it, and start the next one, as fast as the driver allows. */
	if (by_close) {
		close(owner);
		owner = -1;
	} else {
		EXPECT_OK(release(owner), "the owner disconnects the output");
	}
	since = now_ms();
	EXPECT_OK(claim(next, 0, &started), "a new owner claims the output");
	CHECK(waiter_ended(&waiter, EACCES, since),
	      "the old session's blocked wait ends with EACCES, not the new session's frames");
	CHECK(started && started != ended,
	      "the new session has a new ID (%" PRIu64 " after %" PRIu64 ")",
	      started, ended);
	EXPECT_ERR(acquire_frame(next, &frame), ENODATA,
		   "the new session does not inherit the old session's last frame");
	EXPECT_OK(pipe_flip(card, 0), "the compositor draws for the new session");
	EXPECT_OK(try_acquire(next), "whose owner acquires it");
	EXPECT_ERR(status_ok(c), EACCES, "the old session's consumer cannot read status");
	EXPECT_ERR(try_acquire(c), EACCES, "nor acquire the new frame");
	EXPECT_ERR(wait_frame(c, 0, 0), EACCES, "nor wait for one");
	EXPECT_ERR(bind(c, &old), EACCES, "the old token does not bind");
	forged = old;
	forged.session_id = started;
	EXPECT_ERR(bind(c, &forged), EACCES, "not even with the new session's ID");
	EXPECT_OK(get_token(next, &fresh), "the new owner reads its token");
	CHECK(memcmp(fresh.value, old.value, sizeof(old.value)) != 0,
	      "which differs from the old one");
out:
	pipe_dark(card, 0);
	if (owner >= 0)
		close(owner);
	close(next);
	close(c);
	close(w);
}

static void phase_replacement(void)
{
	replace_once("disabling the output");
	replace_once("closing");
	replace_once("disabling the output");
	replace_once("closing");
}

static void phase_shared_buffer(void)
{
	struct card *card = &cards[0];
	struct drm_hermes_kms_metrics before, after;
	struct token t;
	int oa = open_ro(card), ob = open_ro(card), c = open_ro(card);

	if (claim(oa, 0, NULL) || claim(ob, 1, NULL) || get_token(oa, &t) ||
	    bind(c, &t) || pipe_light(card, 0) || pipe_light(card, 1)) {
		CHECK(false, "set up two sessions with frames: %s", strerror(errno));
		goto out;
	}
	get_metrics(oa, &before);
	EXPECT_OK(try_acquire(c), "a consumer acquires output 0's frame");
	get_metrics(oa, &after);
	CHECK(after.cross_session_buffer_export_count ==
		      before.cross_session_buffer_export_count,
	      "separate buffers are not counted as shared");

	EXPECT_OK(pipe_show(card, 1, card->pipe[0].fb[card->pipe[0].front]),
		  "the compositor shows output 0's buffer on output 1 as well");
	EXPECT_OK(try_acquire(c), "the consumer acquires output 0's frame");
	get_metrics(oa, &after);
	CHECK(after.cross_session_buffer_export_count ==
		      before.cross_session_buffer_export_count + 1,
	      "the export is counted as shared with another session");

	EXPECT_OK(pipe_show(card, 1, card->pipe[1].fb[card->pipe[1].front]),
		  "output 1 gets its own buffer back");
	get_metrics(oa, &before);
	EXPECT_OK(try_acquire(c), "the consumer acquires again");
	get_metrics(oa, &after);
	CHECK(after.cross_session_buffer_export_count ==
		      before.cross_session_buffer_export_count,
	      "and that export is not counted");
out:
	pipe_dark(card, 0);
	pipe_dark(card, 1);
	close(c);
	close(oa);
	close(ob);
}

/* Acquire while only @room more descriptors fit into the process. */
static int acquire_with_room(int fd, int room)
{
	struct rlimit limit, tight;
	int next = dup(fd), ret, err;

	if (next < 0 || close(next) || getrlimit(RLIMIT_NOFILE, &limit))
		return -1;
	tight = limit;
	tight.rlim_cur = next + room;
	if (setrlimit(RLIMIT_NOFILE, &tight))
		return -1;
	ret = try_acquire(fd);
	err = errno;
	setrlimit(RLIMIT_NOFILE, &limit);
	errno = err;
	return ret;
}

/* An acquire counts each of its two exports once, also when one fails. */
static void phase_export_counts(void)
{
	static const struct {
		const char *what;
		int room, dmabuf, dmabuf_fail, sync_file, sync_file_fail;
	} cases[] = {
		{ "both descriptors fit", 2, 1, 0, 1, 0 },
		{ "the sync_file does not fit", 1, 1, 0, 0, 1 },
		{ "no descriptor fits", 0, 0, 1, 0, 0 },
	};
	struct card *card = &cards[0];
	struct drm_hermes_kms_metrics before, after;
	int owner = open_ro(card);

	if (claim(owner, 0, NULL) || pipe_light(card, 0)) {
		CHECK(false, "set up a session with a frame: %s", strerror(errno));
		goto out;
	}
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		get_metrics(owner, &before);
		if (cases[i].room == 2)
			EXPECT_OK(acquire_with_room(owner, 2), "%s", cases[i].what);
		else
			EXPECT_ERR(acquire_with_room(owner, cases[i].room), EMFILE,
				   "%s", cases[i].what);
		get_metrics(owner, &after);
		CHECK(after.dmabuf_export_count - before.dmabuf_export_count ==
				      (uint64_t)cases[i].dmabuf &&
			      after.dmabuf_export_fail_count -
					      before.dmabuf_export_fail_count ==
				      (uint64_t)cases[i].dmabuf_fail,
		      "%s: the DMA-BUF export is counted", cases[i].what);
		CHECK(after.sync_file_export_count - before.sync_file_export_count ==
				      (uint64_t)cases[i].sync_file &&
			      after.sync_file_export_fail_count -
					      before.sync_file_export_fail_count ==
				      (uint64_t)cases[i].sync_file_fail,
		      "%s: the sync_file export is counted", cases[i].what);
	}
out:
	pipe_dark(card, 0);
	close(owner);
}

static int control_path(const struct card *card, char *path, size_t len)
{
	struct stat st;

	if (stat(card->path, &st))
		return -1;
	snprintf(path, len, "/sys/dev/char/%u:%u/device/hermes_kms_control_uid",
		 major(st.st_rdev), minor(st.st_rdev));
	return 0;
}

static void phase_controller(void)
{
	struct card *card = &cards[1];
	char control[128], value[32];
	struct stat node;
	struct token t;
	int fu = -1, fv = -1, fr = -1, fv2 = -1;

	if (control_path(card, control, sizeof(control)) || stat(card->path, &node) ||
	    chmod(card->path, node.st_mode | 0004)) {
		CHECK(false, "prepare %s: %s", card->path, strerror(errno));
		return;
	}
	EXPECT_OK(write_text(control, "4242"), "root sets the controller to uid 4242");
	CHECK(!read_text(control, value, sizeof(value)) && !strcmp(value, "4242"),
	      "and reads it back");
	EXPECT_ERR(write_text(control, "4294967295"), EINVAL,
		   "uid -1 spelled as a number is refused");
	EXPECT_ERR(write_text(control, "uid"), EINVAL, "so is a word");

	fv = open_as(UID_OTHER, card->path, O_RDONLY);
	fu = open_as(UID_CONTROLLER, card->path, O_RDONLY);
	fr = open(card->path, O_RDONLY | O_CLOEXEC);
	if (fu < 0 || fv < 0 || fr < 0) {
		CHECK(false, "open the card as three users: %s", strerror(errno));
		goto out;
	}
	EXPECT_ERR(claim(fv, 0, NULL), EACCES, "another uid cannot claim the output");
	EXPECT_OK(claim(fu, 0, NULL), "the controller uid can");
	EXPECT_OK(get_token(fu, &t), "and reads its token");
	EXPECT_OK(bind(fv, &t), "capture does not need the controller: the other uid binds");
	EXPECT_ERR(release(fv), EACCES, "but it cannot end the controller's session");

	EXPECT_OK(write_text(control, "4343"), "root moves the controller to uid 4343");
	EXPECT_OK(set_output(fu, &MODE_B, NULL),
		  "the running owner can still reconfigure its output");
	EXPECT_OK(release(fu), "and end its session");
	EXPECT_OK(unbind(fv), "the other uid drops its binding");
	EXPECT_OK(claim(fv, 0, NULL), "and, as the new controller, claims the output");
	EXPECT_OK(release(fv), "and releases it");

	/* The credentials are the opener's, wherever the descriptor goes. */
	EXPECT_OK(write_text(control, "4242"), "root moves the controller back to uid 4242");
	fv2 = open_as(UID_OTHER, card->path, O_RDONLY);
	EXPECT_ERR(claim(fv2, 0, NULL), EACCES,
		   "root calling through a descriptor uid 4343 opened cannot claim");
	if (become(UID_OTHER)) {
		CHECK(false, "become uid 4343: %s", strerror(errno));
		become_root();
		goto out;
	}
	EXPECT_OK(claim(fr, 0, NULL),
		  "uid 4343 calling through a descriptor root opened can");
	errno = 0;
	CHECK(write_text(control, "4343") < 0 && errno == EACCES,
	      "uid 4343 cannot change the controller");
	become_root();
	EXPECT_OK(release(fr), "root's descriptor releases the output");

	EXPECT_OK(write_text(control, "-1"), "root clears the controller");
	CHECK(!read_text(control, value, sizeof(value)) && !value[0],
	      "which reads back empty");
	EXPECT_OK(claim(fv2, 0, NULL), "with no controller any opener may claim");
	EXPECT_OK(release(fv2), "and release");
out:
	write_text(control, "-1");
	chmod(card->path, node.st_mode & 07777);
	if (fu >= 0)
		close(fu);
	if (fv >= 0)
		close(fv);
	if (fv2 >= 0)
		close(fv2);
	if (fr >= 0)
		close(fr);
}

/* --- Stress ------------------------------------------------------------ */

#define STRESS_CONSUMERS 6

static unsigned int stress_seconds = 3;

struct stress {
	struct card *card;
	atomic_bool stop;
	pthread_mutex_t lock;
	struct token token[2];
	int owner[2];
	/* Output 0's consumer tokens; an ID of 0 is a free slot. */
	struct token consumer[MAX_TOKENS];
	uint64_t consumer_id[MAX_TOKENS];
	/* What the driver's counters must have moved by, per output. */
	atomic_ulong binds[2], rejects[2], unbinds[2], revokes[2];
	atomic_ulong issues, token_revokes;
	atomic_ulong acquired, refused, waits, churns, flips;
	atomic_ulong longest_wait_ms;
	atomic_int unexpected;
	char why[160];
};

static void stress_unexpected(struct stress *s, const char *what, int err)
{
	if (atomic_fetch_add(&s->unexpected, 1) == 0) {
		pthread_mutex_lock(&s->lock);
		snprintf(s->why, sizeof(s->why), "%s: %s", what, strerror(err));
		pthread_mutex_unlock(&s->lock);
	}
}

/* Output 1's session token; for output 0, often one of its consumer tokens. */
static struct token stress_token(struct stress *s, unsigned int output,
				 unsigned int *seed)
{
	unsigned int slot = (unsigned int)rand_r(seed) % (2 * MAX_TOKENS);
	struct token t;

	pthread_mutex_lock(&s->lock);
	if (!output && slot < MAX_TOKENS && s->consumer_id[slot])
		t = s->consumer[slot];
	else
		t = s->token[output];
	pthread_mutex_unlock(&s->lock);
	return t;
}

/*
 * Issue a token into a free slot, or revoke the one a slot holds; the admin
 * is the only thread that does either, so the slots match the driver's.
 */
static int stress_token_op(struct stress *s, unsigned int slot)
{
	struct drm_hermes_kms_session_access result;
	struct token t;
	uint64_t id;

	pthread_mutex_lock(&s->lock);
	id = s->consumer_id[slot];
	pthread_mutex_unlock(&s->lock);
	if (!id) {
		if (issue(s->owner[0], &t, &id)) {
			stress_unexpected(s, "ISSUE_TOKEN", errno);
			return -1;
		}
		pthread_mutex_lock(&s->lock);
		s->consumer[slot] = t;
		s->consumer_id[slot] = id;
		pthread_mutex_unlock(&s->lock);
		atomic_fetch_add(&s->issues, 1);
		return 0;
	}
	/* Retire it before the driver does, so nobody picks it up afterwards. */
	pthread_mutex_lock(&s->lock);
	s->consumer_id[slot] = 0;
	pthread_mutex_unlock(&s->lock);
	if (token_op(s->owner[0], HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN, id,
		     &result)) {
		stress_unexpected(s, "REVOKE_TOKEN", errno);
		return -1;
	}
	atomic_fetch_add(&s->token_revokes, 1);
	return 0;
}

/* REVOKE_BINDINGS on output 0 retired every consumer token. */
static void stress_forget_consumer_tokens(struct stress *s)
{
	pthread_mutex_lock(&s->lock);
	memset(s->consumer_id, 0, sizeof(s->consumer_id));
	pthread_mutex_unlock(&s->lock);
}

static void stress_publish(struct stress *s, unsigned int output,
			   const struct token *t)
{
	pthread_mutex_lock(&s->lock);
	s->token[output] = *t;
	pthread_mutex_unlock(&s->lock);
}

static void *stress_producer(void *arg)
{
	struct stress *s = arg;

	while (!atomic_load(&s->stop)) {
		if (pipe_flip(s->card, 0)) {
			stress_unexpected(s, "page flip", errno);
			break;
		}
		atomic_fetch_add(&s->flips, 1);
	}
	return NULL;
}

/*
 * Rotate and revoke both sessions, and end and restart output 1's; issue and
 * revoke output 0's consumer tokens one by one, its session token among them.
 */
static void *stress_admin(void *arg)
{
	struct stress *s = arg;
	unsigned int seed = 7;
	uint64_t last_churn = now_ms();
	bool close_next = false;

	while (!atomic_load(&s->stop)) {
		unsigned int r = (unsigned int)rand_r(&seed) % 100;
		unsigned int output = r < 80 ? 0 : 1;
		bool revoke = (r % 10) < 4;
		struct drm_hermes_kms_session_access result;
		struct token t;

		if (r < 35) {
			if (stress_token_op(s, (unsigned int)rand_r(&seed) % MAX_TOKENS))
				break;
			sleep_ms((unsigned int)rand_r(&seed) % 3);
			continue;
		}
		if (r < 40) {
			if (token_op(s->owner[0], HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN,
				     0, &result)) {
				stress_unexpected(s, "REVOKE_TOKEN 0", errno);
				break;
			}
			pthread_mutex_lock(&s->lock);
			t = s->token[0];
			pthread_mutex_unlock(&s->lock);
			t.value[0] = result.token[0];
			t.value[1] = result.token[1];
			stress_publish(s, 0, &t);
			atomic_fetch_add(&s->token_revokes, 1);
			sleep_ms((unsigned int)rand_r(&seed) % 3);
			continue;
		}

		if (output == 1 && now_ms() - last_churn > 300) {
			/* A session end and a new claim: two of the ten changes a second. */
			if (close_next) {
				close(s->owner[1]);
				s->owner[1] = open_ro(s->card);
			} else if (release(s->owner[1])) {
				stress_unexpected(s, "ending output 1's session", errno);
			}
			close_next = !close_next;
			if (claim(s->owner[1], 1, NULL) || get_token(s->owner[1], &t)) {
				stress_unexpected(s, "claiming output 1", errno);
				break;
			}
			stress_publish(s, 1, &t);
			atomic_fetch_add(&s->churns, 1);
			last_churn = now_ms();
			continue;
		}
		if (session_op(s->owner[output],
			       revoke ? HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS :
					HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN,
			       &t)) {
			stress_unexpected(s, revoke ? "REVOKE_BINDINGS" : "ROTATE_TOKEN",
					  errno);
			break;
		}
		if (revoke)
			atomic_fetch_add(&s->revokes[output], 1);
		if (revoke && !output)
			stress_forget_consumer_tokens(s);
		stress_publish(s, output, &t);
		sleep_ms((unsigned int)rand_r(&seed) % 3);
	}
	return NULL;
}

struct stress_worker {
	struct stress *s;
	pthread_t thread;
	unsigned int seed;
};

static bool allowed(int err, const int *list)
{
	for (; *list; list++)
		if (err == *list)
			return true;
	return false;
}

/*
 * One consumer descriptor doing everything a consumer can, in random order.
 * @bound tracks the output the descriptor's binding points at, stale or not,
 * because that is what UNBIND counts; @selected the output it addresses.
 */
static void *stress_consumer(void *arg)
{
	static const int acquire_errors[] = { EACCES, ESTALE, ENODATA, 0 };
	static const int wait_errors[] = { EACCES, EAGAIN, ETIMEDOUT, 0 };
	struct stress_worker *worker = arg;
	struct stress *s = worker->s;
	int fd = open_ro(s->card);
	int bound = -1;
	unsigned int selected = 0;

	while (!atomic_load(&s->stop) && fd >= 0) {
		unsigned int r = (unsigned int)rand_r(&worker->seed) % 100;

		if (r < 30) {
			unsigned int output = rand_r(&worker->seed) % 4 ? 0 : 1;
			struct token t = stress_token(s, output, &worker->seed);

			if (!bind(fd, &t)) {
				atomic_fetch_add(&s->binds[output], 1);
				bound = (int)output;
				selected = output;
			} else if (errno == EACCES) {
				atomic_fetch_add(&s->rejects[output], 1);
			} else {
				stress_unexpected(s, "BIND", errno);
			}
		} else if (r < 37) {
			struct drm_hermes_kms_release_frame receipt;

			if (!hold_frame(fd, r & 1, &receipt)) {
				if (return_frame(fd, &receipt) && errno != EACCES)
					stress_unexpected(s, "RELEASE_FRAME", errno);
			} else if (!allowed(errno, acquire_errors)) {
				stress_unexpected(s, "ACQUIRE_FRAME with hold", errno);
			}
		} else if (r < 55) {
			struct drm_hermes_kms_acquire_frame frame;

			if (!acquire_frame(fd, &frame)) {
				if (!(frame.flags & HERMES_KMS_FRAME_DMABUF_VALID) ||
				    frame.dma_buf_fd[0] < 0)
					stress_unexpected(s, "ACQUIRE_FRAME without a DMA-BUF", 0);
				close_frame(&frame);
				atomic_fetch_add(&s->acquired, 1);
			} else if (allowed(errno, acquire_errors)) {
				atomic_fetch_add(&s->refused, 1);
			} else {
				stress_unexpected(s, "ACQUIRE_FRAME", errno);
			}
		} else if (r < 62) {
			struct drm_hermes_kms_acquire_cursor cursor;

			if (!acquire_cursor(fd, &cursor))
				close_cursor(&cursor);
			else if (!allowed(errno, acquire_errors))
				stress_unexpected(s, "ACQUIRE_CURSOR", errno);
		} else if (r < 77) {
			bool any = rand_r(&worker->seed) % 2;

			if (wait_frame(fd, any ? 0 : NEVER, any ? 0 : 2) &&
			    !allowed(errno, wait_errors))
				stress_unexpected(s, "WAIT_FRAME", errno);
		} else if (r < 85) {
			if (status_ok(fd) && errno != EACCES)
				stress_unexpected(s, "GET_STATUS", errno);
		} else if (r < 91) {
			if (unbind(fd)) {
				stress_unexpected(s, "UNBIND", errno);
			} else if (bound >= 0) {
				atomic_fetch_add(&s->unbinds[bound], 1);
				bound = -1;
			}
		} else if (r < 96) {
			unsigned int other = selected ^ 1;

			/* Succeeds only while output 1 is between sessions. */
			if (!select_output(fd, other)) {
				selected = other;
				bound = -1;
			} else if (errno != EACCES) {
				stress_unexpected(s, "SELECT_OUTPUT", errno);
			}
		} else {
			close(fd);
			fd = open_ro(s->card);
			bound = -1;
			selected = 0;
		}
	}
	if (fd < 0)
		stress_unexpected(s, "reopening the card", errno);
	else
		close(fd);
	return NULL;
}

/* A bound descriptor that waits for nothing: only revocations may end it. */
static void *stress_waiter(void *arg)
{
	struct stress_worker *worker = arg;
	struct stress *s = worker->s;
	int fd = open_ro(s->card);

	while (!atomic_load(&s->stop) && fd >= 0) {
		struct token t = stress_token(s, 0, &worker->seed);
		uint64_t start, elapsed;

		if (bind(fd, &t)) {
			if (errno != EACCES)
				stress_unexpected(s, "waiter BIND", errno);
			atomic_fetch_add(&s->rejects[0], 1);
			continue;
		}
		atomic_fetch_add(&s->binds[0], 1);
		start = now_ms();
		if (!wait_frame(fd, NEVER, 3000)) {
			stress_unexpected(s, "a wait for no frame returned one", 0);
		} else if (errno != EACCES) {
			stress_unexpected(s, "a wait during revocations", errno);
		}
		elapsed = now_ms() - start;
		atomic_fetch_add(&s->waits, 1);
		if (elapsed > atomic_load(&s->longest_wait_ms))
			atomic_store(&s->longest_wait_ms, elapsed);
	}
	if (fd >= 0)
		close(fd);
	return NULL;
}

static void phase_stress(void)
{
	struct stress *s = calloc(1, sizeof(*s));
	struct stress_worker workers[STRESS_CONSUMERS + 1];
	struct drm_hermes_kms_metrics before[2], after[2];
	pthread_t producer, admin;
	struct token t;
	int fresh[STRESS_CONSUMERS + 1];
	int fds_before, fds_after;
	uint64_t bound;
	bool ok = true;

	if (!s)
		return;
	s->card = &cards[0];
	pthread_mutex_init(&s->lock, NULL);
	s->owner[0] = open_ro(s->card);
	s->owner[1] = open_ro(s->card);
	if (claim(s->owner[0], 0, NULL) || claim(s->owner[1], 1, NULL) ||
	    get_token(s->owner[0], &s->token[0]) ||
	    get_token(s->owner[1], &s->token[1]) || pipe_light(s->card, 0)) {
		CHECK(false, "set up two sessions with frames: %s", strerror(errno));
		goto out;
	}
	get_metrics(s->owner[0], &before[0]);
	get_metrics(s->owner[1], &before[1]);
	fds_before = count_fds();

	printf("-- %d consumers, a waiter, an owner and a compositor, for %u s\n",
	       STRESS_CONSUMERS, stress_seconds);
	pthread_create(&producer, NULL, stress_producer, s);
	pthread_create(&admin, NULL, stress_admin, s);
	for (int i = 0; i <= STRESS_CONSUMERS; i++) {
		workers[i].s = s;
		workers[i].seed = 1000u + (unsigned int)i;
		pthread_create(&workers[i].thread, NULL,
			       i < STRESS_CONSUMERS ? stress_consumer : stress_waiter,
			       &workers[i]);
	}
	sleep_ms(stress_seconds * 1000);
	atomic_store(&s->stop, true);
	pthread_join(admin, NULL);
	for (int i = 0; i < STRESS_CONSUMERS; i++)
		pthread_join(workers[i].thread, NULL);

	/*
	 * Only the waiter can still be bound, blocked in its last wait, and
	 * nothing changes the bindings any more: each one has to be counted
	 * against exactly one live token.
	 */
	sleep_ms(100);
	bound = query(s->owner[0], 0);
	for (unsigned int k = 0; k < MAX_TOKENS; k++)
		if (s->consumer_id[k])
			bound += query(s->owner[0], s->consumer_id[k]);
	CHECK(bound == bound_count(s->owner[0]) && bound <= 1,
	      "the tokens' bindings add up to bound_fd_count (%" PRIu64 ")", bound);

	/* A waiter can sit in its last wait until a revocation ends it. */
	session_op(s->owner[0], HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS, NULL);
	atomic_fetch_add(&s->revokes[0], 1);
	pthread_join(workers[STRESS_CONSUMERS].thread, NULL);
	pthread_join(producer, NULL);
	fds_after = count_fds();

	printf("   %lu flips, %lu acquires, %lu refused, %lu binds, %lu revocations, %lu waits, %lu session restarts\n",
	       atomic_load(&s->flips), atomic_load(&s->acquired),
	       atomic_load(&s->refused),
	       atomic_load(&s->binds[0]) + atomic_load(&s->binds[1]),
	       atomic_load(&s->revokes[0]) + atomic_load(&s->revokes[1]),
	       atomic_load(&s->waits), atomic_load(&s->churns));
	printf("   %lu consumer tokens issued, %lu tokens revoked one by one\n",
	       atomic_load(&s->issues), atomic_load(&s->token_revokes));
	CHECK(!atomic_load(&s->unexpected), "no call failed unexpectedly%s%s",
	      s->why[0] ? ": " : "", s->why);
	CHECK(atomic_load(&s->acquired) > 0 && atomic_load(&s->refused) > 0 &&
		      atomic_load(&s->churns) > 0 && atomic_load(&s->issues) > 0 &&
		      atomic_load(&s->token_revokes) > 0,
	      "the run both acquired and was refused, across session restarts and token revocations");
	CHECK(fds_after == fds_before,
	      "no descriptor leaked (%d before, %d after)", fds_before, fds_after);
	CHECK(atomic_load(&s->longest_wait_ms) < WAKE_LIMIT_MS,
	      "no wait outlived the revocations (longest %lu ms)",
	      atomic_load(&s->longest_wait_ms));

	get_metrics(s->owner[0], &after[0]);
	get_metrics(s->owner[1], &after[1]);
	for (unsigned int o = 0; o < 2; o++) {
		ok = after[o].bind_count - before[o].bind_count ==
			     atomic_load(&s->binds[o]) &&
		     after[o].bind_reject_count - before[o].bind_reject_count ==
			     atomic_load(&s->rejects[o]) &&
		     after[o].unbind_count - before[o].unbind_count ==
			     atomic_load(&s->unbinds[o]) &&
		     after[o].binding_revoke_count - before[o].binding_revoke_count ==
			     atomic_load(&s->revokes[o]);
		if (!o)
			ok = ok &&
			     after[0].consumer_token_issue_count -
					     before[0].consumer_token_issue_count ==
				     atomic_load(&s->issues) &&
			     after[0].consumer_token_revoke_count -
					     before[0].consumer_token_revoke_count ==
				     atomic_load(&s->token_revokes);
		CHECK(!after[o].active_frame_holds, "output %u has no holds after stress", o);
		CHECK(ok, "output %u's binding counters match what the threads did", o);
		if (!ok)
			fprintf(stderr,
				"     bind %" PRIu64 "/%lu reject %" PRIu64 "/%lu unbind %" PRIu64 "/%lu revoke %" PRIu64 "/%lu\n",
				(uint64_t)(after[o].bind_count - before[o].bind_count),
				atomic_load(&s->binds[o]),
				(uint64_t)(after[o].bind_reject_count - before[o].bind_reject_count),
				atomic_load(&s->rejects[o]),
				(uint64_t)(after[o].unbind_count - before[o].unbind_count),
				atomic_load(&s->unbinds[o]),
				(uint64_t)(after[o].binding_revoke_count - before[o].binding_revoke_count),
				atomic_load(&s->revokes[o]));
		if (!ok && !o)
			fprintf(stderr, "     issued %" PRIu64 "/%lu revoked %" PRIu64 "/%lu\n",
				(uint64_t)(after[0].consumer_token_issue_count -
					   before[0].consumer_token_issue_count),
				atomic_load(&s->issues),
				(uint64_t)(after[0].consumer_token_revoke_count -
					   before[0].consumer_token_revoke_count),
				atomic_load(&s->token_revokes));
	}

	CHECK(bound_count(s->owner[0]) == 0, "the final revocation left nothing bound");
	get_token(s->owner[0], &t);
	for (int i = 0; i <= STRESS_CONSUMERS; i++) {
		fresh[i] = open_ro(s->card);
		bind(fresh[i], &t);
	}
	bound = bound_count(s->owner[0]);
	CHECK(bound == STRESS_CONSUMERS + 1,
	      "%d fresh consumers are counted as %" PRIu64, STRESS_CONSUMERS + 1, bound);
	for (int i = 0; i <= STRESS_CONSUMERS; i++)
		close(fresh[i]);
	CHECK(bound_count(s->owner[0]) == 0, "and closing them returns the count to 0");
out:
	pipe_dark(s->card, 0);
	close(s->owner[0]);
	close(s->owner[1]);
	pthread_mutex_destroy(&s->lock);
	free(s);
}

/* --- Removal ----------------------------------------------------------- */

struct hammer {
	pthread_t thread;
	int fd;
	atomic_bool stop;
	int last_err;
	unsigned long acquired;
	int unexpected;
};

static void *hammer_main(void *arg)
{
	static const int errors[] = { EACCES, ESTALE, ENODATA, ENODEV, 0 };
	struct hammer *h = arg;

	while (!atomic_load(&h->stop)) {
		if (!try_acquire(h->fd)) {
			h->acquired++;
			continue;
		}
		h->last_err = errno;
		if (!allowed(errno, errors))
			h->unexpected = errno;
		if (errno == ENODEV)
			break;
	}
	return NULL;
}

static void phase_removal(void)
{
	struct card card = { .comp = -1 };
	struct drm_hermes_kms_release_frame receipt = {0};
	struct drm_hermes_kms_acquire_frame frame;
	struct drm_hermes_kms_identity identity = { 0 };
	struct waiter consumer_waiter, owner_waiter;
	struct hammer hammer = { .fd = -1 };
	char name[32];
	struct token t;
	int owner = -1, c = -1, w = -1, refused = -1;
	uint64_t *view = MAP_FAILED;
	size_t view_size = 0;
	uint64_t mark = 0, since;
	bool have_frame = false, removed = false, waiting = false;
	int buffer;

	if (access(CONFIGFS_ROOT, F_OK)) {
		CHECK(false, "configfs is not mounted at %s", CONFIGFS_ROOT);
		return;
	}
	rmdir(REMOVAL_CARD);
	if (mkdir(REMOVAL_CARD, 0755) ||
	    write_text(REMOVAL_CARD "/outputs", "1") ||
	    write_text(REMOVAL_CARD "/access_uid", "4242") ||
	    write_text(REMOVAL_CARD "/enabled", "1") ||
	    read_text(REMOVAL_CARD "/card", name, sizeof(name)) || !name[0]) {
		CHECK(false, "create a card through configfs: %s", strerror(errno));
		goto out;
	}
	snprintf(card.path, sizeof(card.path), "/dev/dri/%s", name);
	for (int i = 0; i < 100 && access(card.path, F_OK); i++)
		sleep_ms(20);
	card.comp = open(card.path, O_RDWR | O_CLOEXEC);
	if (card.comp < 0 || drmSetMaster(card.comp) ||
	    ioctl(card.comp, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity)) {
		CHECK(false, "open %s as its compositor: %s", card.path, strerror(errno));
		goto out;
	}
	card.output_count = identity.output_count;
	card.pipe[0].connector_id = identity.connector_id;
	card.pipe[0].crtc_id = identity.crtc_id;
	chmod(card.path, 0604);

	/* A card made for one uid takes that uid as its controller. */
	refused = open_as(UID_OTHER, card.path, O_RDONLY);
	EXPECT_ERR(claim(refused, 0, NULL), EACCES,
		   "another uid cannot claim a card created for uid 4242");
	owner = open_as(UID_CONTROLLER, card.path, O_RDONLY);
	EXPECT_OK(claim(owner, 0, NULL), "uid 4242 can");
	c = open_ro(&card);
	w = open_ro(&card);
	hammer.fd = open_ro(&card);
	if (get_token(owner, &t) || bind(c, &t) || bind(w, &t) ||
	    bind(hammer.fd, &t) || pipe_light(&card, 0) || pipe_flip(&card, 0)) {
		CHECK(false, "set up a session with a frame: %s", strerror(errno));
		goto out;
	}
	EXPECT_OK(acquire_frame(c, &frame), "a consumer acquires a frame");
	have_frame = frame.flags & HERMES_KMS_FRAME_DMABUF_VALID;
	buffer = pipe_buffer_of(&card.pipe[0], frame.framebuffer_id);
	if (!have_frame || buffer < 0) {
		CHECK(false, "the frame came with one of the compositor's buffers");
		goto out;
	}
	mark = card.pipe[0].mark[buffer];
	view_size = card.pipe[0].size[buffer];
	view = mmap(NULL, view_size, PROT_READ, MAP_SHARED, frame.dma_buf_fd[0], 0);
	CHECK(view != MAP_FAILED, "and maps its DMA-BUF");
	if (view == MAP_FAILED)
		goto out;

	if (waiter_start(&consumer_waiter, w, false)) {
		CHECK(false, "start the waits");
		goto out;
	}
	if (waiter_start(&owner_waiter, owner, false)) {
		CHECK(false, "start the waits");
		pthread_join(consumer_waiter.thread, NULL);
		goto out;
	}
	waiting = true;
	atomic_init(&hammer.stop, false);
	pthread_create(&hammer.thread, NULL, hammer_main, &hammer);
	sleep_ms(100);

	EXPECT_OK(hold_frame(c, false, &receipt), "hold the current frame across device removal");
	/* Unmap the compositor's own buffers: removal tears those mappings down. */
	for (int b = 0; b < 2; b++) {
		munmap(card.pipe[0].map[b], card.pipe[0].size[b]);
		card.pipe[0].map[b] = NULL;
	}
	EXPECT_OK(rmdir(REMOVAL_CARD),
		  "the card is removed while it is captured, waited on and acquired from");
	removed = true;
	since = now_ms();
	CHECK(waiter_ended(&consumer_waiter, EACCES, since),
	      "the consumer's blocked wait ends with EACCES");
	CHECK(waiter_ended(&owner_waiter, EACCES, since), "so does the owner's");
	waiting = false;
	sleep_ms(100);
	atomic_store(&hammer.stop, true);
	pthread_join(hammer.thread, NULL);
	CHECK(!hammer.unexpected && hammer.last_err == ENODEV,
	      "a thread acquiring through the removal ends on ENODEV (%lu acquired%s%s)",
	      hammer.acquired, hammer.unexpected ? ", then " : "",
	      hammer.unexpected ? strerror(hammer.unexpected) : "");
	EXPECT_ERR(return_frame(c, &receipt), ENODEV, "removed device rejects a late release");
	EXPECT_ERR(status_ok(c), ENODEV, "every later call is refused with ENODEV");
	EXPECT_ERR(set_output(owner, &MODE_A, NULL), ENODEV, "including the owner's");
	EXPECT_ERR(try_acquire(c), ENODEV, "and acquiring");
	CHECK(__atomic_load_n(view, __ATOMIC_SEQ_CST) == mark,
	      "limit: a DMA-BUF exported before the removal still reads the frame");
out:
	if (waiting) {
		/* Only reached when the card could not be removed. */
		pthread_join(consumer_waiter.thread, NULL);
		pthread_join(owner_waiter.thread, NULL);
	}
	if (view != MAP_FAILED)
		munmap(view, view_size);
	if (have_frame)
		close_frame(&frame);
	for (int b = 0; b < 2; b++)
		if (card.pipe[0].map[b])
			munmap(card.pipe[0].map[b], card.pipe[0].size[b]);
	{
		int fds[] = { hammer.fd, owner, c, w, refused, card.comp };

		for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++)
			if (fds[i] >= 0)
				close(fds[i]);
	}
	if (!removed)
		rmdir(REMOVAL_CARD);
	CHECK(access(REMOVAL_CARD, F_OK) && errno == ENOENT,
	      "the card's configfs directory is gone");
}

/* --- Main -------------------------------------------------------------- */

static const struct {
	const char *name;
	void (*run)(void);
} phases[] = {
	{ "public", phase_public },
	{ "forgery", phase_forgery },
	{ "reserved", phase_reserved },
	{ "holds", phase_holds },
	{ "outputs", phase_outputs },
	{ "devices", phase_devices },
	{ "descriptors", phase_descriptors },
	{ "revoked-fds", phase_revoked_fds },
	{ "consumer-tokens", phase_consumer_tokens },
	{ "replacement", phase_replacement },
	{ "shared-buffer", phase_shared_buffer },
	{ "export-counts", phase_export_counts },
	{ "controller", phase_controller },
	{ "stress", phase_stress },
	{ "removal", phase_removal },
};

#define PHASE_COUNT (sizeof(phases) / sizeof(phases[0]))

static int discover(void)
{
	for (int i = 0; i < 64; i++) {
		struct drm_hermes_kms_identity identity = { 0 };
		char path[64];
		struct card *card;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!is_hermes(fd) ||
		    ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity) ||
		    identity.device_index >= 2 || cards[identity.device_index].path[0]) {
			close(fd);
			continue;
		}
		card = &cards[identity.device_index];
		snprintf(card->path, sizeof(card->path), "%s", path);
		card->comp = fd;
		card->output_count = identity.output_count;
		for (unsigned int o = 0; o < identity.output_count && o < MAX_OUTPUTS; o++) {
			if (select_output(fd, o) ||
			    ioctl(fd, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &identity))
				return -1;
			card->pipe[o].connector_id = identity.connector_id;
			card->pipe[o].crtc_id = identity.crtc_id;
		}
		if (select_output(fd, 0) || drmSetMaster(fd)) {
			fprintf(stderr, "session-isolation: cannot be DRM master of %s: %s\n",
				path, strerror(errno));
			return -1;
		}
	}
	if (!cards[0].path[0] || !cards[1].path[0] || cards[0].output_count < 2) {
		fprintf(stderr,
			"session-isolation: needs two Hermes-KMS cards with two outputs on the first (devices=2 outputs=2)\n");
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	bool selected[PHASE_COUNT] = { false };
	bool any = false;
	struct drm_hermes_kms_caps caps = { 0 };

	/* Keep ok lines and FAIL lines, which go to stderr, in order. */
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--list")) {
			for (size_t p = 0; p < PHASE_COUNT; p++)
				printf("%s\n", phases[p].name);
			return 0;
		} else if (!strcmp(argv[i], "--phase") && i + 1 < argc) {
			size_t p;

			for (p = 0; p < PHASE_COUNT && strcmp(phases[p].name, argv[i + 1]); p++)
				;
			if (p == PHASE_COUNT) {
				fprintf(stderr, "session-isolation: no phase %s\n", argv[i + 1]);
				return 2;
			}
			selected[p] = any = true;
			i++;
		} else if (!strcmp(argv[i], "--stress-seconds") && i + 1 < argc) {
			stress_seconds = (unsigned int)strtoul(argv[++i], NULL, 10);
			if (!stress_seconds || stress_seconds > 600)
				return 2;
		} else {
			fprintf(stderr,
				"usage: %s [--phase NAME]... [--stress-seconds N] [--list]\n",
				argv[0]);
			return 2;
		}
	}
	if (geteuid()) {
		fprintf(stderr, "session-isolation: run as root in a disposable guest\n");
		return 2;
	}
	if (discover())
		return 2;
	if (ioctl(cards[0].comp, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps) ||
	    !(caps.flags & HERMES_KMS_CAP_SESSION_LIFECYCLE)) {
		fprintf(stderr, "session-isolation: the driver lacks the v13 session lifecycle\n");
		return 2;
	}

	for (size_t p = 0; p < PHASE_COUNT; p++) {
		if (any && !selected[p])
			continue;
		phase = phases[p].name;
		printf("== %s\n", phase);
		phases[p].run();
	}
	for (unsigned int i = 0; i < 2; i++) {
		for (unsigned int o = 0; o < MAX_OUTPUTS; o++) {
			pipe_dark(&cards[i], o);
			pipe_free(&cards[i], o);
		}
		close(cards[i].comp);
	}
	printf("%s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
