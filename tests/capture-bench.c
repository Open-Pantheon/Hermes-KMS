// SPDX-License-Identifier: GPL-2.0
/*
 * capture-bench: what capturing a Hermes-KMS output costs, without a GPU.
 *
 * Run it as root on an idle Hermes card, in a disposable guest
 * (scripts/vm-capture-bench.sh does). It is the card's compositor and its
 * capture client at once. A producer thread scans out BUFFERS framebuffers
 * in turn, one page flip per vblank, as a compositor's swapchain does. A
 * consumer thread waits for each frame with WAIT_FRAME, acquires it with
 * ACQUIRE_FRAME (DMA-BUF and sync_file), waits for the fence and closes
 * what it got. Each step is timed on its own; see usage().
 *
 * The DMA-BUFs it receives are compared by inode as well. A consumer that
 * keeps its imports (an encoder surface, an EGLImage) can reuse one only
 * while a framebuffer comes back as the DMA-BUF it got the first time; a
 * different one means importing the buffer again.
 *
 * Before each flip the producer writes the flip's number into the buffer, as
 * a compositor renders the next frame into a buffer the previous flip freed.
 * The consumer reads that number back when it has acquired the frame and
 * again --read-us later, as long as reading the frame would take it: a change
 * means the compositor started on the next frame before the consumer was
 * done. With --hold the consumer requests one extra vblank of protection
 * and checks that every overwrite was reported as expired.
 *
 * --source dumb scans out buffers the driver allocated, as a compositor
 * rendering on the CPU does. --source udmabuf scans out buffers imported
 * from another device, as a compositor rendering on a GPU does; udmabuf
 * stands in for the GPU.
 */
#define _GNU_SOURCE
#include <drm/drm_fourcc.h>
#include <drm/hermes_kms_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/udmabuf.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../tools/hermes_mode.h"

#define MAX_BUFFERS 8
/* Flips whose submission time the consumer can still look up. */
#define RING 1024

enum source { SOURCE_DUMB, SOURCE_UDMABUF };

struct options {
	const char *device;
	unsigned int buffers;
	unsigned int seconds;
	unsigned int width;
	unsigned int height;
	uint32_t millihz;
	bool hold;
	enum source source;
	const char *json;
	bool require_reuse;
	unsigned int read_us;
};

struct samples {
	uint64_t *ns;
	size_t count;
	size_t capacity;
};

struct identity {
	uint32_t framebuffer_id;
	ino_t inode;
};

struct bench {
	struct options opt;
	int fd;
	struct drm_hermes_kms_version version;
	uint32_t crtc_id;
	uint32_t connector_id;
	drmModeModeInfo mode;
	uint32_t pitch;
	uint32_t fb[MAX_BUFFERS];
	uint32_t handle[MAX_BUFFERS];
	int dmabuf[MAX_BUFFERS];
	/* Each buffer's first eight bytes: the flip that last drew it. */
	_Atomic uint64_t *mark[MAX_BUFFERS];
	size_t map_size[MAX_BUFFERS];
	bool crtc_active;
	bool output_enabled;
	uint64_t base_sequence;
	atomic_bool stop;

	/* When flip k was submitted, for the consumer's commit latency. */
	struct {
		_Atomic uint64_t flip;
		_Atomic uint64_t ns;
	} submitted[RING];

	/* Written by the producer, read once both threads have ended. */
	uint64_t flips;
	struct samples interval;
	struct samples flip_latency;
	int producer_errno;
	const char *producer_failure;

	/* Written by the consumer, read once both threads have ended. */
	struct samples commit;
	struct samples wakeup;
	struct samples acquire;
	struct samples fence;
	struct samples release;
	uint64_t frames;
	uint64_t missed;
	uint64_t stale;
	uint64_t unmatched;
	uint64_t first_exports;
	uint64_t reused;
	uint64_t reexported;
	uint64_t expired;
	uint64_t unreported;
	uint64_t deferred;
	uint64_t overwritten_before;
	uint64_t overwritten_during;
	uint64_t cpu_ns;
	struct identity seen[MAX_BUFFERS * 4];
	unsigned int seen_count;
	int consumer_errno;
	const char *consumer_failure;
};

static void usage(FILE *out, const char *argv0)
{
	fprintf(out,
		"usage: %s [options]\n"
		"  --device PATH       Hermes-KMS primary node (default: the first one)\n"
		"  --buffers N         framebuffers scanned out in turn, 1..%d (default 2)\n"
		"  --source dumb|udmabuf\n"
		"                      driver-allocated or imported buffers (default dumb)\n"
		"  --mode WxH@HZ       output mode (default 1920x1080@60)\n"
		"  --seconds N         duration (default 10)\n"
		"  --json FILE         also append the results to FILE, as one JSON object\n"
		"  --require-reuse     fail when a framebuffer came back as a new DMA-BUF\n"
		"  --hold              request bounded retention until RELEASE_FRAME (2+ buffers)\n"
		"  --read-us N         how long the consumer reads each frame (default 0)\n"
		"\n"
		"Stages, each timed on its own:\n"
		"  commit    page flip submitted -> the driver published the frame\n"
		"  wakeup    frame published -> the consumer's WAIT_FRAME returned\n"
		"  acquire   the ACQUIRE_FRAME ioctl, with a DMA-BUF and a sync_file\n"
		"  fence     the sync_file signalling (poll)\n"
		"  release   optional RELEASE_FRAME and closing the descriptors\n"
		"  flip      submission until the producer handles the event\n"
		"  interval  between page-flip completion events\n",
		argv0, MAX_BUFFERS);
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool samples_init(struct samples *s, size_t capacity)
{
	s->ns = calloc(capacity, sizeof(*s->ns));
	s->count = 0;
	s->capacity = s->ns ? capacity : 0;
	return s->ns != NULL;
}

static void sample(struct samples *s, uint64_t ns)
{
	if (s->count < s->capacity)
		s->ns[s->count++] = ns;
}

static int compare_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

struct summary {
	size_t count;
	double p50, p95, p99, max;
};

/* Nearest-rank percentiles, in microseconds. */
static struct summary summarize(struct samples *s)
{
	struct summary sum = { .count = s->count };

	if (!s->count)
		return sum;
	qsort(s->ns, s->count, sizeof(*s->ns), compare_u64);
#define RANK(p) (s->ns[(size_t)((p) * (double)(s->count - 1) + 0.5)] / 1000.0)
	sum.p50 = RANK(0.50);
	sum.p95 = RANK(0.95);
	sum.p99 = RANK(0.99);
	sum.max = s->ns[s->count - 1] / 1000.0;
#undef RANK
	return sum;
}

static int parse_uint(const char *text, unsigned int min, unsigned int max,
		      unsigned int *value)
{
	char *end = NULL;
	unsigned long parsed;

	if (!text || !*text || *text == '-')
		return -1;
	errno = 0;
	parsed = strtoul(text, &end, 10);
	if (errno || *end || parsed < min || parsed > max)
		return -1;
	*value = (unsigned int)parsed;
	return 0;
}

static int parse_options(int argc, char **argv, struct options *opt)
{
	static const struct option long_options[] = {
		{ "device", required_argument, NULL, 'd' },
		{ "buffers", required_argument, NULL, 'b' },
		{ "source", required_argument, NULL, 's' },
		{ "mode", required_argument, NULL, 'm' },
		{ "seconds", required_argument, NULL, 't' },
		{ "json", required_argument, NULL, 'j' },
		{ "require-reuse", no_argument, NULL, 'r' },
		{ "hold", no_argument, NULL, 'H' },
		{ "read-us", required_argument, NULL, 'u' },
		{ "help", no_argument, NULL, 'h' },
		{ 0 },
	};
	int c;

	*opt = (struct options){
		.buffers = 2,
		.seconds = 10,
		.width = 1920,
		.height = 1080,
		.millihz = 60000,
		.source = SOURCE_DUMB,
	};
	while ((c = getopt_long(argc, argv, "", long_options, NULL)) != -1) {
		switch (c) {
		case 'd':
			opt->device = optarg;
			break;
		case 'b':
			if (parse_uint(optarg, 1, MAX_BUFFERS, &opt->buffers))
				return -1;
			break;
		case 's':
			if (!strcmp(optarg, "dumb"))
				opt->source = SOURCE_DUMB;
			else if (!strcmp(optarg, "udmabuf"))
				opt->source = SOURCE_UDMABUF;
			else
				return -1;
			break;
		case 'H':
			opt->hold = true;
			break;
		case 'm':
			if (!hermes_parse_mode(optarg, &opt->width, &opt->height,
					       &opt->millihz) ||
			    opt->width > 16384 || opt->height > 16384 || opt->millihz > 1000000)
				return -1;
			break;
		case 't':
			if (parse_uint(optarg, 1, 3600, &opt->seconds))
				return -1;
			break;
		case 'j':
			opt->json = optarg;
			break;
		case 'r':
			opt->require_reuse = true;
			break;
		case 'u':
			if (parse_uint(optarg, 0, 1000000, &opt->read_us))
				return -1;
			break;
		case 'h':
			usage(stdout, argv[0]);
			exit(0);
		default:
			return -1;
		}
	}
	return optind == argc && (!opt->hold || opt->buffers > 1) ? 0 : -1;
}

static bool is_hermes(int fd)
{
	drmVersionPtr v = drmGetVersion(fd);
	bool ok = v && !strcmp(v->name, "hermes-kms");

	drmFreeVersion(v);
	return ok;
}

static int open_card(const char *path)
{
	char name[32];
	int fd;

	if (path) {
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd >= 0 && !is_hermes(fd)) {
			close(fd);
			errno = ENODEV;
			return -1;
		}
		return fd;
	}
	for (int i = 0; i < 64; i++) {
		snprintf(name, sizeof(name), "/dev/dri/card%d", i);
		fd = open(name, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (is_hermes(fd))
			return fd;
		close(fd);
	}
	errno = ENODEV;
	return -1;
}

static int fail(const char *what)
{
	fprintf(stderr, "capture-bench: %s: %s\n", what, strerror(errno));
	return -1;
}

/* The connector the output appeared on, its CRTC and the requested mode. */
static int find_pipe(struct bench *b)
{
	drmModeRes *res = drmModeGetResources(b->fd);
	drmModeConnector *conn = NULL;
	drmModeEncoder *enc = NULL;
	int ret = -1;

	if (!res)
		return fail("drmModeGetResources");
	for (int i = 0; i < res->count_connectors && !conn; i++) {
		conn = drmModeGetConnector(b->fd, res->connectors[i]);
		if (conn && (conn->connection != DRM_MODE_CONNECTED ||
			     !conn->count_modes || !conn->count_encoders)) {
			drmModeFreeConnector(conn);
			conn = NULL;
		}
	}
	if (!conn) {
		errno = ENODEV;
		fail("no connected connector");
		goto out;
	}
	b->connector_id = conn->connector_id;

	for (int i = 0; i < conn->count_modes; i++) {
		drmModeModeInfo *m = &conn->modes[i];

		if (m->hdisplay == b->opt.width && m->vdisplay == b->opt.height &&
		    (m->type & DRM_MODE_TYPE_PREFERRED) &&
		    m->clock == ((uint64_t)m->htotal * m->vtotal * b->opt.millihz +
				 500000) / 1000000) {
			b->mode = *m;
			break;
		}
	}
	if (!b->mode.clock) {
		errno = EINVAL;
		fail("no preferred mode matching the requested clock");
		goto out;
	}
	enc = drmModeGetEncoder(b->fd, conn->encoders[0]);
	if (!enc) {
		fail("drmModeGetEncoder");
		goto out;
	}
	for (int i = 0; i < res->count_crtcs; i++) {
		if (enc->possible_crtcs & (1u << i)) {
			b->crtc_id = res->crtcs[i];
			ret = 0;
			break;
		}
	}
	if (ret) {
		errno = ENODEV;
		fail("no CRTC for the connector");
	}
out:
	drmModeFreeEncoder(enc);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return ret;
}

static int create_dumb(struct bench *b, unsigned int i)
{
	struct drm_mode_create_dumb create = {
		.width = b->mode.hdisplay,
		.height = b->mode.vdisplay,
		.bpp = 32,
	};
	struct drm_mode_map_dumb map = { 0 };
	void *mapped;

	if (drmIoctl(b->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
		return fail("DRM_IOCTL_MODE_CREATE_DUMB");
	b->handle[i] = create.handle;
	b->pitch = create.pitch;
	map.handle = create.handle;
	if (drmIoctl(b->fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
		return fail("DRM_IOCTL_MODE_MAP_DUMB");
	mapped = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		      b->fd, (off_t)map.offset);
	if (mapped == MAP_FAILED)
		return fail("mapping the dumb buffer");
	b->mark[i] = mapped;
	b->map_size[i] = create.size;
	return 0;
}

static int create_udmabuf(struct bench *b, unsigned int i)
{
	long page = sysconf(_SC_PAGESIZE);
	uint32_t pitch = (b->mode.hdisplay * 4u + 255u) & ~255u;
	uint64_t size = (uint64_t)pitch * b->mode.vdisplay;
	struct udmabuf_create create = { 0 };
	int memfd, dev, ret = -1;
	void *mapped;

	size = (size + (uint64_t)page - 1) & ~((uint64_t)page - 1);
	memfd = memfd_create("capture-bench", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (memfd < 0)
		return fail("memfd_create");
	if (ftruncate(memfd, (off_t)size) ||
	    fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		fail("sizing the memfd");
		goto out_memfd;
	}
	dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
	if (dev < 0) {
		fail("/dev/udmabuf (CONFIG_UDMABUF)");
		goto out_memfd;
	}
	create.memfd = (uint32_t)memfd;
	create.flags = UDMABUF_FLAGS_CLOEXEC;
	create.size = size;
	b->dmabuf[i] = ioctl(dev, UDMABUF_CREATE, &create);
	close(dev);
	if (b->dmabuf[i] < 0) {
		fail("UDMABUF_CREATE");
		goto out_memfd;
	}
	if (drmPrimeFDToHandle(b->fd, b->dmabuf[i], &b->handle[i])) {
		fail("importing the udmabuf");
		goto out_memfd;
	}
	mapped = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
		      b->dmabuf[i], 0);
	if (mapped == MAP_FAILED) {
		fail("mapping the udmabuf");
		goto out_memfd;
	}
	b->mark[i] = mapped;
	b->map_size[i] = size;
	b->pitch = pitch;
	ret = 0;
out_memfd:
	close(memfd);
	return ret;
}

static int create_buffers(struct bench *b)
{
	for (unsigned int i = 0; i < b->opt.buffers; i++) {
		uint32_t handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };
		int ret = b->opt.source == SOURCE_DUMB ? create_dumb(b, i) :
							  create_udmabuf(b, i);

		if (ret)
			return ret;
		handles[0] = b->handle[i];
		pitches[0] = b->pitch;
		if (drmModeAddFB2(b->fd, b->mode.hdisplay, b->mode.vdisplay,
				  DRM_FORMAT_XRGB8888, handles, pitches, offsets,
				  &b->fb[i], 0))
			return fail("drmModeAddFB2");
	}
	return 0;
}

static void destroy_buffers(struct bench *b)
{
	for (unsigned int i = 0; i < MAX_BUFFERS; i++) {
		if (b->mark[i])
			munmap((void *)b->mark[i], b->map_size[i]);
		if (b->fb[i])
			drmModeRmFB(b->fd, b->fb[i]);
		if (b->handle[i]) {
			if (b->opt.source == SOURCE_DUMB) {
				struct drm_mode_destroy_dumb d = { .handle = b->handle[i] };

				drmIoctl(b->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
			} else {
				drmCloseBufferHandle(b->fd, b->handle[i]);
			}
		}
		if (b->dmabuf[i] >= 0)
			close(b->dmabuf[i]);
	}
}

static void flip_done(int fd, unsigned int frame, unsigned int sec,
		      unsigned int usec, void *data)
{
	(void)fd;
	(void)frame;
	*(uint64_t *)data = (uint64_t)sec * 1000000000ull + (uint64_t)usec * 1000ull;
}

static void *producer(void *arg)
{
	struct bench *b = arg;
	drmEventContext events = {
		.version = 2,
		.page_flip_handler = flip_done,
	};
	uint64_t last_event = 0;

	for (uint64_t k = 1; !atomic_load(&b->stop); k++) {
		uint64_t event_ns = 0;
		struct pollfd p = { .fd = b->fd, .events = POLLIN };

		uint64_t submitted = now_ns();

		atomic_store(&b->submitted[k % RING].ns, submitted);
		atomic_store_explicit(&b->submitted[k % RING].flip, k,
				      memory_order_release);
		/* Draw flip k into the buffer the flip before last let go of. */
		atomic_store(b->mark[k % b->opt.buffers], k);
		if (drmModePageFlip(b->fd, b->crtc_id, b->fb[k % b->opt.buffers],
				    DRM_MODE_PAGE_FLIP_EVENT, &event_ns)) {
			b->producer_errno = errno;
			b->producer_failure = "drmModePageFlip";
			break;
		}
		while (!event_ns) {
			int ret = poll(&p, 1, 3000);

			if (ret < 0 && errno == EINTR)
				continue;
			if (ret <= 0) {
				b->producer_errno = ret ? errno : ETIMEDOUT;
				b->producer_failure = "waiting for the flip event";
				goto out;
			}
			drmHandleEvent(b->fd, &events);
		}
		sample(&b->flip_latency, now_ns() - submitted);
		if (last_event)
			sample(&b->interval, event_ns - last_event);
		last_event = event_ns;
		b->flips = k;
	}
out:
	atomic_store(&b->stop, true);
	return NULL;
}

/* Whether a framebuffer came back as the DMA-BUF it was exported as before. */
static void track_identity(struct bench *b, uint32_t framebuffer_id, int fd)
{
	struct stat st;

	if (fstat(fd, &st))
		return;
	for (unsigned int i = 0; i < b->seen_count; i++) {
		if (b->seen[i].framebuffer_id != framebuffer_id)
			continue;
		if (b->seen[i].inode == st.st_ino) {
			b->reused++;
		} else {
			b->reexported++;
			b->seen[i].inode = st.st_ino;
		}
		return;
	}
	if (b->seen_count < sizeof(b->seen) / sizeof(b->seen[0]))
		b->seen[b->seen_count++] = (struct identity){ framebuffer_id, st.st_ino };
	b->first_exports++;
}

static int buffer_index(const struct bench *b, uint32_t framebuffer_id)
{
	for (unsigned int i = 0; i < b->opt.buffers; i++)
		if (b->fb[i] == framebuffer_id)
			return (int)i;
	return -1;
}

/*
 * The frame's buffer holds the number of the flip that drew it until the
 * producer draws a later frame into it. Look when the frame was acquired and
 * again once reading it would be done.
 */
static void read_frame(struct bench *b,
		       const struct drm_hermes_kms_acquire_frame *frame)
{
	int i = buffer_index(b, frame->framebuffer_id);
	uint64_t drawn = frame->sequence - b->base_sequence;
	struct timespec left = {
		.tv_sec = b->opt.read_us / 1000000,
		.tv_nsec = (long)(b->opt.read_us % 1000000) * 1000,
	};

	if (i < 0)
		return;
	if (atomic_load(b->mark[i]) != drawn) {
		b->overwritten_before++;
		return;
	}
	while (b->opt.read_us && nanosleep(&left, &left) && errno == EINTR)
		;
	if (atomic_load(b->mark[i]) != drawn)
		b->overwritten_during++;
}

static void *consumer(void *arg)
{
	struct bench *b = arg;
	uint64_t last = b->base_sequence;
	struct timespec cpu_start, cpu_end;

	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_start);
	while (!atomic_load(&b->stop)) {
		struct drm_hermes_kms_wait_frame wait = {
			.after_sequence = last,
			.timeout_ms = 100,
		};
		struct drm_hermes_kms_acquire_frame frame;
		uint64_t woke, start, end, k;

		if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait)) {
			if (errno == ETIMEDOUT || errno == EAGAIN || errno == EINTR)
				continue;
			b->consumer_errno = errno;
			b->consumer_failure = "WAIT_FRAME";
			break;
		}
		woke = now_ns();

		memset(&frame, 0, sizeof(frame));
		for (int i = 0; i < 4; i++)
			frame.dma_buf_fd[i] = -1;
		frame.sync_file_fd = -1;
		frame.flags = HERMES_KMS_FRAME_REQUEST_DMABUF |
			      HERMES_KMS_FRAME_REQUEST_SYNC_FILE;
		if (b->opt.hold)
			frame.flags |= HERMES_KMS_FRAME_REQUEST_HOLD;
		start = now_ns();
		if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_ACQUIRE_FRAME, &frame)) {
			/* A flip landed during the acquire: the contract is to retry. */
			if (errno == ESTALE) {
				b->stale++;
				continue;
			}
			b->consumer_errno = errno;
			b->consumer_failure = "ACQUIRE_FRAME";
			break;
		}
		end = now_ns();
		sample(&b->acquire, end - start);

		/* Flip k is the commit that published sequence base + k. */
		k = wait.sequence - b->base_sequence;
		if (atomic_load_explicit(&b->submitted[k % RING].flip,
					 memory_order_acquire) == k) {
			uint64_t submitted = atomic_load(&b->submitted[k % RING].ns);

			if (wait.timestamp_ns >= submitted)
				sample(&b->commit, wait.timestamp_ns - submitted);
		} else {
			b->unmatched++;
		}
		if (woke >= wait.timestamp_ns)
			sample(&b->wakeup, woke - wait.timestamp_ns);
		if (frame.sequence > last + 1)
			b->missed += frame.sequence - last - 1;
		last = frame.sequence;
		b->frames++;

		if ((frame.flags & HERMES_KMS_FRAME_DMABUF_VALID) &&
		    frame.dma_buf_fd[0] >= 0)
			track_identity(b, frame.framebuffer_id, frame.dma_buf_fd[0]);
		if ((frame.flags & HERMES_KMS_FRAME_SYNC_FILE_VALID) &&
		    frame.sync_file_fd >= 0) {
			struct pollfd p = { .fd = frame.sync_file_fd, .events = POLLIN };

			start = now_ns();
			while (poll(&p, 1, 1000) < 0 && errno == EINTR)
				;
			sample(&b->fence, now_ns() - start);
		}
		uint64_t before = b->overwritten_before + b->overwritten_during;

		read_frame(b, &frame);
		start = now_ns();
		if (b->opt.hold) {
			struct drm_hermes_kms_release_frame release = {
				.sequence = frame.sequence,
				.hold_id = frame.hold_id,
			};

			if (!(frame.flags & HERMES_KMS_FRAME_HELD) || !frame.hold_id) {
				b->consumer_failure = "missing hold receipt";
				b->consumer_errno = EPROTO;
			} else if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_RELEASE_FRAME, &release)) {
				b->consumer_failure = "RELEASE_FRAME";
				b->consumer_errno = errno;
			} else if (release.result_flags & HERMES_KMS_RELEASE_FRAME_EXPIRED) {
				b->expired++;
			} else if (before != b->overwritten_before + b->overwritten_during) {
				b->unreported++;
			}
		}
		for (int i = 0; i < 4; i++)
			if (frame.dma_buf_fd[i] >= 0)
				close(frame.dma_buf_fd[i]);
		if (frame.sync_file_fd >= 0)
			close(frame.sync_file_fd);
		sample(&b->release, now_ns() - start);
		if (b->consumer_failure)
			break;
	}
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end);
	b->cpu_ns = (uint64_t)(cpu_end.tv_sec - cpu_start.tv_sec) * 1000000000ull +
		    (uint64_t)cpu_end.tv_nsec - (uint64_t)cpu_start.tv_nsec;
	atomic_store(&b->stop, true);
	return NULL;
}

static void cpu_model(char *out, size_t len)
{
	FILE *f = fopen("/proc/cpuinfo", "r");
	char line[256];

	snprintf(out, len, "unknown");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *colon = strchr(line, ':');

		if (strncmp(line, "model name", 10) || !colon)
			continue;
		colon += 2;
		colon[strcspn(colon, "\n")] = '\0';
		snprintf(out, len, "%s", colon);
		break;
	}
	fclose(f);
}

static void json_string(FILE *out, const char *s)
{
	fputc('"', out);
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			fprintf(out, "\\%c", *s);
		else if ((unsigned char)*s < 0x20)
			fprintf(out, "\\u%04x", *s);
		else
			fputc(*s, out);
	}
	fputc('"', out);
}

static void report(struct bench *b, double elapsed, FILE *json)
{
	static const char *const names[] = {
		"commit", "wakeup", "acquire", "fence", "release", "interval", "flip",
	};
	struct samples *sets[] = {
		&b->commit, &b->wakeup, &b->acquire, &b->fence, &b->release,
		&b->interval, &b->flip_latency,
	};
	enum { stages = sizeof(sets) / sizeof(sets[0]) };
	struct summary sums[stages];
	struct utsname uts;
	char cpu[128];
	double cpu_us = b->frames ? b->cpu_ns / 1000.0 / (double)b->frames : 0;
	double period_us = 1e6 * b->mode.htotal * b->mode.vtotal /
			   (b->mode.clock * 1000.0);
	const char *source = b->opt.source == SOURCE_DUMB ? "dumb" : "udmabuf";

	uname(&uts);
	cpu_model(cpu, sizeof(cpu));
	for (int i = 0; i < stages; i++)
		sums[i] = summarize(sets[i]);

	if (json) {
		fprintf(json, "{\"kernel\":");
		json_string(json, uts.release);
		fprintf(json, ",\"machine\":");
		json_string(json, uts.machine);
		fprintf(json, ",\"cpu\":");
		json_string(json, cpu);
		fprintf(json, ",\"driver\":\"%u.%u.%u\",\"uapi\":%u",
			      b->version.driver_major, b->version.driver_minor,
			      b->version.driver_patch, b->version.uapi_version);
		fprintf(json, ",\"width\":%u,\"height\":%u,\"refresh\":%u,\"format\":\"XR24\",\"modifier\":0",
			      b->mode.hdisplay, b->mode.vdisplay, b->mode.vrefresh);
		fprintf(json, ",\"source\":\"%s\",\"buffers\":%u,\"consumers\":1,\"seconds\":%.1f",
			      source, b->opt.buffers, elapsed);
		fprintf(json, ",\"flips\":%" PRIu64 ",\"frames\":%" PRIu64
			      ",\"missed\":%" PRIu64 ",\"estale\":%" PRIu64
			      ",\"unmatched\":%" PRIu64,
			      b->flips, b->frames, b->missed, b->stale, b->unmatched);
		fprintf(json, ",\"dmabuf\":{\"first\":%" PRIu64 ",\"reused\":%" PRIu64
			      ",\"new\":%" PRIu64 "}",
			      b->first_exports, b->reused, b->reexported);
		fprintf(json, ",\"millihz\":%u,\"hold\":%s,\"expired\":%" PRIu64
			      ",\"deferred_flips\":%" PRIu64 ",\"unreported\":%" PRIu64,
			b->opt.millihz, b->opt.hold ? "true" : "false", b->expired,
			b->deferred, b->unreported);
		fprintf(json, ",\"read_us\":%u,\"overwritten\":{\"before_read\":%" PRIu64
			      ",\"during_read\":%" PRIu64 "}",
			b->opt.read_us, b->overwritten_before, b->overwritten_during);
		fprintf(json, ",\"consumer_cpu_us_per_frame\":%.2f,\"nominal_interval_us\":%.1f",
			      cpu_us, period_us);
		for (int i = 0; i < stages; i++)
			fprintf(json, ",\"%s_us\":{\"n\":%zu,\"p50\":%.1f,\"p95\":%.1f,\"p99\":%.1f,\"max\":%.1f}",
				      names[i], sums[i].count, sums[i].p50, sums[i].p95,
				      sums[i].p99, sums[i].max);
		fprintf(json, "}\n");
	}

	printf("Hermes-KMS capture benchmark\n");
	printf("  kernel    %s (%s), %s\n", uts.release, uts.machine, cpu);
	printf("  driver    %u.%u.%u, UAPI %u\n", b->version.driver_major,
	       b->version.driver_minor, b->version.driver_patch,
	       b->version.uapi_version);
	printf("  output    %ux%u@%.3f XRGB8888, linear\n", b->mode.hdisplay,
	       b->mode.vdisplay, b->opt.millihz / 1000.0);
	printf("  scanout   %u %s buffer%s, 1 consumer\n", b->opt.buffers, source,
	       b->opt.buffers == 1 ? "" : "s");
	printf("  run       %.1f s: %" PRIu64 " flips, %" PRIu64 " frames captured, %" PRIu64
	       " missed, %" PRIu64 " ESTALE retries\n",
	       elapsed, b->flips, b->frames, b->missed, b->stale);
	printf("\n  %-9s %9s %9s %9s %9s  (microseconds)\n", "stage", "p50", "p95",
	       "p99", "max");
	for (int i = 0; i < stages; i++)
		printf("  %-9s %9.1f %9.1f %9.1f %9.1f\n", names[i], sums[i].p50,
		       sums[i].p95, sums[i].p99, sums[i].max);
	printf("  (nominal interval %.1f)\n\n", period_us);
	printf("  consumer CPU  %.1f us per frame\n", cpu_us);
	printf("  DMA-BUFs      %" PRIu64 " acquires got the framebuffer's earlier DMA-BUF, %" PRIu64
	       " a new one (%" PRIu64 " first exports)\n",
	       b->reused, b->reexported, b->first_exports);
	if (b->opt.hold)
		printf("  holds         %" PRIu64 " flips deferred, %" PRIu64
		       " expired, %" PRIu64 " unreported overwrites\n",
		       b->deferred, b->expired, b->unreported);
	printf("  overwritten   %" PRIu64 " frames while read for %u us, %" PRIu64
	       " before the read began\n",
	       b->overwritten_during, b->opt.read_us, b->overwritten_before);
}

int main(int argc, char **argv)
{
	struct bench *b = calloc(1, sizeof(*b));
	struct drm_hermes_kms_set_output output = { 0 };
	struct drm_hermes_kms_caps caps = { 0 };
	struct drm_hermes_kms_metrics baseline = { 0 }, final = { 0 };
	struct drm_hermes_kms_wait_frame wait = { .timeout_ms = 1000 };
	pthread_t producer_thread, consumer_thread;
	FILE *json = NULL;
	size_t capacity;
	uint64_t started;
	double elapsed;
	int status = 1;

	if (!b)
		return 1;
	for (int i = 0; i < MAX_BUFFERS; i++)
		b->dmabuf[i] = -1;
	if (parse_options(argc, argv, &b->opt)) {
		usage(stderr, argv[0]);
		return 2;
	}
	capacity = (size_t)b->opt.seconds * (b->opt.millihz / 1000 + 10) + 64;
	if (!samples_init(&b->interval, capacity) ||
	    !samples_init(&b->flip_latency, capacity) ||
	    !samples_init(&b->commit, capacity) ||
	    !samples_init(&b->wakeup, capacity) ||
	    !samples_init(&b->acquire, capacity) ||
	    !samples_init(&b->fence, capacity) ||
	    !samples_init(&b->release, capacity))
		return 1;

	b->fd = open_card(b->opt.device);
	if (b->fd < 0) {
		fail("no Hermes-KMS card");
		return 1;
	}
	if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_GET_VERSION, &b->version)) {
		fail("GET_VERSION");
		goto out;
	}
	output.enabled = 1;
	output.width = b->opt.width;
	output.height = b->opt.height;
	if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps) ||
	    (b->opt.hold && !(caps.flags & HERMES_KMS_CAP_RELEASE_FRAME)) ||
	    (b->opt.millihz % 1000 && !(caps.flags & HERMES_KMS_CAP_REFRESH_MILLIHZ))) {
		fprintf(stderr, "capture-bench: requested driver capability unavailable\n");
		goto out;
	}
	output.refresh_hz = b->opt.millihz / 1000;
	if (b->opt.millihz % 1000) {
		output.flags = HERMES_KMS_SET_OUTPUT_REFRESH_MILLIHZ;
		output.refresh_hz = b->opt.millihz;
	}
	if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &output)) {
		fail("SET_OUTPUT");
		goto out;
	}
	b->output_enabled = true;
	if (drmSetMaster(b->fd)) {
		fail("drmSetMaster (is a compositor running on this card?)");
		goto out;
	}
	if (find_pipe(b) || create_buffers(b))
		goto out;
	if (drmModeSetCrtc(b->fd, b->crtc_id, b->fb[0], 0, 0, &b->connector_id, 1,
			   &b->mode)) {
		fail("drmModeSetCrtc");
		goto out;
	}
	b->crtc_active = true;
	/* The modeset's frame; every flip after it publishes the next one. */
	if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_WAIT_FRAME, &wait)) {
		fail("WAIT_FRAME for the first frame");
		goto out;
	}
	b->base_sequence = wait.sequence;
	if (b->opt.hold && ioctl(b->fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, &baseline)) {
		fail("GET_METRICS before capture");
		goto out;
	}

	started = now_ns();
	if (pthread_create(&consumer_thread, NULL, consumer, b)) {
		fail("starting the consumer");
		goto out;
	}
	if (pthread_create(&producer_thread, NULL, producer, b)) {
		atomic_store(&b->stop, true);
		pthread_join(consumer_thread, NULL);
		fail("starting the producer");
		goto out;
	}
	while (!atomic_load(&b->stop) &&
	       now_ns() - started < (uint64_t)b->opt.seconds * 1000000000ull)
		usleep(20000);
	atomic_store(&b->stop, true);
	pthread_join(producer_thread, NULL);
	pthread_join(consumer_thread, NULL);
	elapsed = (now_ns() - started) / 1e9;

	if (b->producer_failure || b->consumer_failure) {
		errno = b->producer_failure ? b->producer_errno : b->consumer_errno;
		fail(b->producer_failure ? b->producer_failure : b->consumer_failure);
		goto out;
	}
	if (b->opt.hold) {
		if (ioctl(b->fd, DRM_IOCTL_HERMES_KMS_GET_METRICS, &final)) {
			fail("GET_METRICS after capture");
			goto out;
		}
		b->deferred = final.deferred_flip_count - baseline.deferred_flip_count;
		if (final.active_frame_holds || final.expired_hold_count -
		    baseline.expired_hold_count != b->expired) {
			fprintf(stderr, "capture-bench: hold accounting mismatch\n");
			goto out;
		}
	}
	if (b->opt.json) {
		json = fopen(b->opt.json, "a");
		if (!json) {
			fail(b->opt.json);
			goto out;
		}
	}
	report(b, elapsed, json);
	if (json && fclose(json)) {
		fail(b->opt.json);
		goto out;
	}
	status = b->unreported ? 1 : 0;
	if (!b->frames) {
		fprintf(stderr, "capture-bench: no frame was captured\n");
		status = 1;
	}
	if (b->opt.require_reuse && b->reexported) {
		fprintf(stderr,
			"capture-bench: %" PRIu64 " acquires got a framebuffer as a new DMA-BUF\n",
			b->reexported);
		status = 1;
	}
out:
	if (b->crtc_active)
		drmModeSetCrtc(b->fd, b->crtc_id, 0, 0, 0, NULL, 0, NULL);
	destroy_buffers(b);
	if (b->output_enabled) {
		memset(&output, 0, sizeof(output));
		ioctl(b->fd, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &output);
	}
	close(b->fd);
	return status;
}
