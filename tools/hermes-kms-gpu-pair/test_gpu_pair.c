// SPDX-License-Identifier: MIT
/* Unit test for hermes_kms_gpu_pair_rewrite() with a fake sysfs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <xf86drm.h>
#include <gbm.h>
#include <drm_fourcc.h>

int hermes_kms_gpu_pair_rewrite(drmDevicePtr *devs, int count);
int hermes_kms_gpu_pair_missing(drmDevicePtr *devs, int count);
int hermes_kms_gpu_pair_unfold(drmDevicePtr *devs, int count, int max);
#include <stdbool.h>
bool hermes_kms_gpu_pair_strip_preload(const char *in, char *out, size_t size);
bool hermes_kms_gpu_pair_choose(drmDevicePtr *devs, int count, char *path, size_t size);
bool hermes_kms_gpu_pair_verify(int fd);

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* Stands in for libdrm's: the PCI bus of whatever GPU is behind a descriptor. */
static int opened_bus;

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
	struct fake {
		drmDevice dev;
		drmPciBusInfo bus;
	} *fake;

	(void)fd;
	(void)flags;
	if (opened_bus < 0)
		return -ENODEV;
	fake = calloc(1, sizeof(*fake));
	if (!fake)
		return -ENOMEM;
	fake->bus.bus = (uint8_t)opened_bus;
	fake->dev.bustype = DRM_BUS_PCI;
	fake->dev.businfo.pci = &fake->bus;
	*device = &fake->dev;
	return 0;
}

/* Nodes renumbered between the compositor's device list and its GBM device.
 * `gpu` has been reported to it; `hermes_node` is a Hermes-KMS card. */
static void test_renumbering(drmDevicePtr gpu, const char *hermes_node)
{
	drmPciBusInfo other_bus = { .bus = (uint8_t)(gpu->businfo.pci->bus + 1) };
	char *was = gpu->nodes[DRM_NODE_RENDER];
	char *other_nodes[DRM_NODE_MAX] = { 0 };
	drmDevice other = { .nodes = other_nodes, .available_nodes = 1 << DRM_NODE_RENDER, .bustype = DRM_BUS_PCI };
	drmDevicePtr both[] = { &other, gpu }, gone[] = { &other };
	char path[64];
	int fd;

	/* Another GPU now has the paired one's name. Neither an explicit name nor
	 * being first in the list makes it the GPU the compositor was told about. */
	other.businfo.pci = &other_bus;
	other_nodes[DRM_NODE_RENDER] = was;
	gpu->nodes[DRM_NODE_RENDER] = "/dev/random";
	for (int explicit = 0; explicit < 2; explicit++) {
		if (explicit)
			setenv("HERMES_KMS_PAIR_GPU", was, 1);
		CHECK(hermes_kms_gpu_pair_choose(both, 2, path, sizeof(path)));
		CHECK(strcmp(path, "/dev/random") == 0);
		CHECK(!hermes_kms_gpu_pair_choose(gone, 1, path, sizeof(path)));
	}
	unsetenv("HERMES_KMS_PAIR_GPU");
	gpu->nodes[DRM_NODE_RENDER] = was;

	/* Renumbered between the lookup and the open: the descriptor tells. */
	fd = open(was, O_RDWR);
	opened_bus = gpu->businfo.pci->bus;
	CHECK(hermes_kms_gpu_pair_verify(fd));
	opened_bus = other_bus.bus;
	CHECK(!hermes_kms_gpu_pair_verify(fd));
	opened_bus = -1;
	CHECK(!hermes_kms_gpu_pair_verify(fd));
	close(fd);
	opened_bus = gpu->businfo.pci->bus;
	fd = open(hermes_node, O_RDWR);
	CHECK(!hermes_kms_gpu_pair_verify(fd));
	close(fd);
}

struct gbm_bo *hermes_kms_gpu_pair_alloc(__typeof__(&gbm_bo_create_with_modifiers2), bool,
					 struct gbm_device *, uint32_t, uint32_t, uint32_t,
					 const uint64_t *, unsigned int, uint32_t);

static int calls, succeed_at;
static uint64_t fake_bo;
static uint32_t first_flags;
static uint64_t layouts[] = { UINT64_C(0x0300000000e08014), DRM_FORMAT_MOD_LINEAR };

static struct gbm_bo *fake_alloc(struct gbm_device *gbm, uint32_t w, uint32_t h,
				 uint32_t format, const uint64_t *mods,
				 unsigned int count, uint32_t flags)
{
	CHECK(gbm == NULL && w == 2560 && h == 1440 && format == DRM_FORMAT_XRGB8888);
	CHECK(mods == layouts && count == 2);
	CHECK(flags == (calls ? first_flags & ~GBM_BO_USE_SCANOUT : first_flags));
	return ++calls == succeed_at ? (struct gbm_bo *)&fake_bo : NULL;
}

static void test_alloc(bool routed, uint32_t flags, int success, int attempts)
{
	calls = 0;
	succeed_at = success;
	first_flags = flags;
	struct gbm_bo *bo = hermes_kms_gpu_pair_alloc(fake_alloc, routed, NULL, 2560, 1440,
						     DRM_FORMAT_XRGB8888, layouts, 2, flags);
	CHECK(calls == attempts);
	CHECK(!!bo == (success > 0 && success <= attempts));
}

int main(void)
{
	const uint32_t flags = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
	test_alloc(true, flags, 1, 1);
	test_alloc(true, flags, 2, 2);
	test_alloc(true, flags | GBM_BO_USE_LINEAR, 0, 2);
	test_alloc(false, flags, 2, 1);
	test_alloc(true, GBM_BO_USE_SCANOUT, 2, 1);
	test_alloc(true, GBM_BO_USE_RENDERING, 2, 1);
	layouts[1] = DRM_FORMAT_MOD_INVALID;
	test_alloc(true, flags, 2, 1);
	/* /dev/null (1:3) plays a Hermes-KMS card, /dev/zero (1:5) the GPU render node,
	 * /dev/full (1:7) another platform device that is not Hermes-KMS. */
	char root[] = "/tmp/hkp-sysfs-XXXXXX";
	char path[512];
	FILE *f;

	if (!mkdtemp(root))
		return 2;
	snprintf(path, sizeof(path), "mkdir -p %s/dev/char/1:3/device", root);
	if (system(path) != 0)
		return 2;
	snprintf(path, sizeof(path), "%s/dev/char/1:3/device/hermes_kms_role", root);
	f = fopen(path, "w");
	fputs("session\n", f);
	fclose(f);
	setenv("HERMES_KMS_PAIR_SYSFS", root, 1);

	char kept[256];
	CHECK(hermes_kms_gpu_pair_strip_preload("/usr/lib/hermes-kms/libhermes-kms-gpu-pair.so", kept, sizeof(kept)));
	CHECK(strcmp(kept, "") == 0);
	CHECK(hermes_kms_gpu_pair_strip_preload("/a/x.so:/b/libhermes-kms-gpu-pair.so  /c/y.so", kept, sizeof(kept)));
	CHECK(strcmp(kept, "/a/x.so /c/y.so") == 0);
	CHECK(!hermes_kms_gpu_pair_strip_preload("/a/libhermes-kms-gpu-pair.so.1 /b/xlibhermes-kms-gpu-pair.so", kept, sizeof(kept)));
	CHECK(strcmp(kept, "/a/libhermes-kms-gpu-pair.so.1 /b/xlibhermes-kms-gpu-pair.so") == 0);
	/* Loaded by LD_PRELOAD for this test, the library has already left it. */
	CHECK(!getenv("LD_PRELOAD") || !strstr(getenv("LD_PRELOAD"), "libhermes-kms-gpu-pair.so"));

	drmPciBusInfo gpu_bus = { .domain = 0, .bus = 3, .dev = 0, .func = 0 };
	drmPciDeviceInfo gpu_info = { .vendor_id = 0x1002, .device_id = 0x7550 };
	char *gpu_nodes[DRM_NODE_MAX] = { 0 };
	char *hermes_nodes[DRM_NODE_MAX] = { 0 };
	char *other_nodes[DRM_NODE_MAX] = { 0 };
	gpu_nodes[DRM_NODE_RENDER] = "/dev/zero";
	hermes_nodes[DRM_NODE_PRIMARY] = "/dev/null";
	other_nodes[DRM_NODE_PRIMARY] = "/dev/full";

	drmDevice gpu = { .nodes = gpu_nodes, .available_nodes = 1 << DRM_NODE_RENDER, .bustype = DRM_BUS_PCI };
	gpu.businfo.pci = &gpu_bus;
	gpu.deviceinfo.pci = &gpu_info;
	drmDevice hermes = { .nodes = hermes_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevice other = { .nodes = other_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevicePtr list[] = { &hermes, &other, &gpu };
	char chosen[64];
	int unpaired = open("/dev/zero", O_RDWR);

	/* Nothing reported yet: the configured node, or the first GPU. */
	CHECK(hermes_kms_gpu_pair_choose(list, 3, chosen, sizeof(chosen)) && !strcmp(chosen, "/dev/zero"));
	setenv("HERMES_KMS_PAIR_GPU", "/dev/random", 1);
	CHECK(hermes_kms_gpu_pair_choose(list, 3, chosen, sizeof(chosen)) && !strcmp(chosen, "/dev/random"));
	unsetenv("HERMES_KMS_PAIR_GPU");
	CHECK(hermes_kms_gpu_pair_verify(unpaired));
	close(unpaired);

	CHECK(hermes_kms_gpu_pair_rewrite(list, 3) == 1);
	CHECK(hermes.bustype == DRM_BUS_PCI);
	CHECK(hermes.businfo.pci == &gpu_bus);
	CHECK(hermes.deviceinfo.pci == &gpu_info);
	CHECK(drmDevicesEqual(&hermes, &gpu) == 1);
	CHECK(other.bustype == DRM_BUS_PLATFORM);
	CHECK(drmDevicesEqual(&other, &gpu) == 0);
	/* The card is on the GPU's bus now, and first in the list. */
	hermes_nodes[DRM_NODE_RENDER] = "/dev/null";
	hermes.available_nodes |= 1 << DRM_NODE_RENDER;
	CHECK(hermes_kms_gpu_pair_choose(list, 3, chosen, sizeof(chosen)) && !strcmp(chosen, "/dev/zero"));
	test_renumbering(&gpu, "/dev/null");

	/* An explicit GPU that isn't in the list: nothing changes. */
	drmDevice hermes2 = { .nodes = hermes_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevicePtr list2[] = { &hermes2, &gpu };
	setenv("HERMES_KMS_PAIR_GPU", "/dev/random", 1);
	CHECK(hermes_kms_gpu_pair_rewrite(list2, 2) == 0);
	CHECK(hermes2.bustype == DRM_BUS_PLATFORM);
	/* The explicit GPU named correctly. */
	setenv("HERMES_KMS_PAIR_GPU", "/dev/zero", 1);
	CHECK(hermes_kms_gpu_pair_rewrite(list2, 2) == 1);
	unsetenv("HERMES_KMS_PAIR_GPU");

	/* No GPU at all: nothing changes. */
	drmDevice hermes3 = { .nodes = hermes_nodes, .available_nodes = 1 << DRM_NODE_PRIMARY, .bustype = DRM_BUS_PLATFORM };
	drmDevicePtr list3[] = { &hermes3, &other };
	CHECK(hermes_kms_gpu_pair_rewrite(list3, 2) == 0);
	CHECK(hermes_kms_gpu_pair_rewrite(NULL, 0) == 0);

	/* Trace: a failed atomic ioctl on a "Hermes-KMS" fd is decoded and the
	 * caller still sees the original failure and errno. /dev/null is the
	 * fake card (sysfs 1:3 above); the real ioctl fails with ENOTTY. */
	{
		uint32_t objs[2] = { 38, 42 }, counts[2] = { 2, 1 }, props[3] = { 1, 2, 3 };
		uint64_t values[3] = { 1920, 1080, 0 };
		struct drm_mode_atomic a = {
			.flags = DRM_MODE_ATOMIC_TEST_ONLY, .count_objs = 2,
			.objs_ptr = (uintptr_t)objs, .count_props_ptr = (uintptr_t)counts,
			.props_ptr = (uintptr_t)props, .prop_values_ptr = (uintptr_t)values,
		};
		int fd = open("/dev/null", O_RDWR);

		setenv("HERMES_KMS_PAIR_TRACE", "1", 1);
		errno = 0;
		CHECK(drmIoctl(fd, DRM_IOCTL_MODE_ATOMIC, &a) == -1);
		CHECK(errno == ENOTTY || errno == EINVAL);
		unsetenv("HERMES_KMS_PAIR_TRACE");
		close(fd);

		/* The trace probe may miss the sysfs marker and set ENOENT.
		 * Compare the error to the same ioctl with tracing disabled. */
		fd = open("/dev/zero", O_RDWR);
		if (fd < 0)
			return 2;
		CHECK(drmIoctl(fd, DRM_IOCTL_MODE_ATOMIC, &a) == -1);
		int original_errno = errno;
		setenv("HERMES_KMS_PAIR_TRACE", "1", 1);
		CHECK(drmIoctl(fd, DRM_IOCTL_MODE_ATOMIC, &a) == -1);
		CHECK(errno == original_errno);
		unsetenv("HERMES_KMS_PAIR_TRACE");
		close(fd);
	}

	/* Folding: libdrm returned one entry for card2 (card3 folded into it).
	 * Needs real device nodes, so it runs only where mknod is allowed (root). */
	{
		char dev[300], sys[620], cmd[1400];
		int can_mknod;

		snprintf(dev, sizeof(dev), "%s/dri", root);
		snprintf(cmd, sizeof(cmd), "mkdir -p %s && mkdir -p %s/dev/char/226:2/device/drm/renderD130 "
			 "%s/dev/char/226:3/device/drm/renderD131 && echo host > %s/dev/char/226:2/device/hermes_kms_role "
			 "&& echo session > %s/dev/char/226:3/device/hermes_kms_role", dev, root, root, root, root);
		if (system(cmd) != 0)
			return 2;
		snprintf(sys, sizeof(sys), "%s/card2", dev);
		can_mknod = mknod(sys, S_IFCHR | 0600, makedev(226, 2)) == 0;
		if (!can_mknod) {
			puts("hermes-kms-gpu-pair: folding test skipped (mknod not permitted)");
		} else {
			char p3[620], r128[620], r130[620], r131[620];

			snprintf(p3, sizeof(p3), "%s/card3", dev);
			snprintf(r128, sizeof(r128), "%s/renderD128", dev);
			snprintf(r130, sizeof(r130), "%s/renderD130", dev);
			snprintf(r131, sizeof(r131), "%s/renderD131", dev);
			if (mknod(p3, S_IFCHR | 0600, makedev(226, 3)) || mknod(r128, S_IFCHR | 0600, makedev(226, 128)) ||
			    mknod(r130, S_IFCHR | 0600, makedev(226, 130)) || mknod(r131, S_IFCHR | 0600, makedev(226, 131)))
				return 2;
			setenv("HERMES_KMS_PAIR_DEVDIR", dev, 1);

			char *fold_nodes[DRM_NODE_MAX] = { 0 };
			char *g_nodes[DRM_NODE_MAX] = { 0 };
			fold_nodes[DRM_NODE_PRIMARY] = sys;
			fold_nodes[DRM_NODE_RENDER] = r130;
			g_nodes[DRM_NODE_RENDER] = r128;
			drmDevice folded = { .nodes = fold_nodes, .bustype = DRM_BUS_PLATFORM,
					     .available_nodes = (1 << DRM_NODE_PRIMARY) | (1 << DRM_NODE_RENDER) };
			drmDevice g = { .nodes = g_nodes, .available_nodes = 1 << DRM_NODE_RENDER, .bustype = DRM_BUS_PCI };
			g.businfo.pci = &gpu_bus;
			g.deviceinfo.pci = &gpu_info;
			drmDevicePtr fl[4] = { &folded, &g, NULL, NULL };

			CHECK(hermes_kms_gpu_pair_missing(fl, 2) == 1);
			CHECK(hermes_kms_gpu_pair_rewrite(fl, 2) == 1);
			CHECK(hermes_kms_gpu_pair_unfold(fl, 2, 2) == 0); /* no room */
			CHECK(hermes_kms_gpu_pair_unfold(fl, 2, 4) == 1);
			CHECK(fl[2] && strcmp(fl[2]->nodes[DRM_NODE_PRIMARY], p3) == 0);
			CHECK(fl[2] && strcmp(fl[2]->nodes[DRM_NODE_RENDER], r131) == 0);
			CHECK(fl[2] && fl[2]->bustype == DRM_BUS_PCI && drmDevicesEqual(fl[2], &g) == 1);
			CHECK(fl[2] && fl[2]->businfo.pci != &gpu_bus); /* copied, not borrowed */
			CHECK(hermes_kms_gpu_pair_missing(fl, 3) == 0);
			CHECK(hermes_kms_gpu_pair_unfold(fl, 3, 4) == 0); /* nothing left to add */
			drmFreeDevice(&fl[2]);
			CHECK(fl[2] == NULL);
			unsetenv("HERMES_KMS_PAIR_DEVDIR");
		}
	}

	snprintf(path, sizeof(path), "rm -rf %s", root);
	if (system(path) != 0)
		failures++;
	if (failures)
		return 1;
	puts("hermes-kms-gpu-pair: all tests passed");
	return 0;
}
