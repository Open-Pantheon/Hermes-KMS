// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The luminance that an output's EDID states.
 *
 * A client that knows the screen its picture ends up on says so when it connects
 * the output, and may change its mind later. Check that a compositor reads those
 * values and no others: not the last session's, not half of a refused request,
 * and not what lies behind the shorter structure of an older client.
 *
 * Needs a free Hermes-KMS card. The arguments are the codes that the card's own
 * EDID has, or "sdr" for a card without HDR: run it from
 * scripts/vm-hdr-luminance-test.sh.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm/hermes_kms_drm.h"

static int failures;

#define CHECK(condition, ...)                                              \
	do {                                                               \
		bool passed = (condition);                                 \
									   \
		printf("%s: ", passed ? "ok" : "FAIL");                    \
		printf(__VA_ARGS__);                                       \
		putchar('\n');                                             \
		failures += !passed;                                       \
	} while (0)

#define DIE(what)                                                          \
	do {                                                               \
		fprintf(stderr, "hdr-luminance: %s: %s\n", what, strerror(errno)); \
		exit(1);                                                   \
	} while (0)

/* SET_OUTPUT's structure before it had luminance. */
struct old_set_output {
	uint32_t enabled, width, height, refresh_hz, flags, result_flags;
	uint64_t session_id;
};

#define OLD_SET_OUTPUT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_HERMES_KMS_SET_OUTPUT, struct old_set_output)

static int card = -1, owner = -1;
static uint32_t connector_id;
/* The luminance codes of the card's own EDID, as text. */
static char card_codes[32];
static bool sdr_card;

static int open_render(void)
{
	char *render = drmGetRenderDeviceNameFromFd(card);
	int fd = render ? open(render, O_RDWR | O_CLOEXEC) : -1;

	free(render);
	return fd;
}

static void open_card(void)
{
	struct drm_hermes_kms_identity id;

	for (int i = 0; i < 64 && card < 0; i++) {
		drmVersionPtr version;
		char path[64];
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		version = drmGetVersion(fd);
		if (version && !strcmp(version->name, "hermes-kms"))
			card = fd;
		else
			close(fd);
		drmFreeVersion(version);
	}
	if (card < 0)
		DIE("no Hermes-KMS card");
	owner = open_render();
	if (owner < 0 || ioctl(owner, DRM_IOCTL_HERMES_KMS_GET_IDENTITY, &id))
		DIE("the card's render node");
	connector_id = id.connector_id;
}

/* The error, or 0. Connection changes are rate limited, so wait for a turn. */
static int set_output(int fd, unsigned long command, void *request)
{
	while (ioctl(fd, command, request)) {
		if (errno != EAGAIN)
			return errno;
		usleep(100000);
	}
	return 0;
}

static struct drm_hermes_kms_set_output luminance(uint32_t max, uint32_t average, uint32_t min)
{
	return (struct drm_hermes_kms_set_output){
		.enabled = 1, .width = 1280, .height = 720, .refresh_hz = 60,
		.flags = HERMES_KMS_SET_OUTPUT_HDR_LUMINANCE,
		.hdr_max_luminance = max,
		.hdr_max_frame_average_luminance = average,
		.hdr_min_luminance = min,
	};
}

/*
 * Probe the connector as a compositor does, and write the luminance codes of its
 * EDID to @codes: "none" without any, "sdr" without an HDR block.
 */
static void read_codes(char codes[32])
{
	drmModeConnector *connector = drmModeGetConnector(card, connector_id);
	drmModePropertyBlobRes *blob = NULL;
	uint8_t sum = 0;

	if (!connector)
		DIE("probing the connector");
	for (int i = 0; i < connector->count_props; i++) {
		drmModePropertyRes *prop = drmModeGetProperty(card, connector->props[i]);

		if (prop && !strcmp(prop->name, "EDID") && connector->prop_values[i])
			blob = drmModeGetPropertyBlob(card, connector->prop_values[i]);
		drmModeFreeProperty(prop);
	}
	drmModeFreeConnector(connector);
	if (!blob || blob->length < 128 || blob->length % 128)
		DIE("no EDID");
	for (uint32_t i = 0; i < blob->length; i++)
		sum += ((uint8_t *)blob->data)[i];
	if (sum)
		DIE("the EDID's checksums");

	strcpy(codes, "sdr");
	if (blob->length == 256) {
		const uint8_t *cta = (uint8_t *)blob->data + 128;

		/* The data blocks go from byte 4 to the offset in byte 2. */
		for (unsigned int at = 4; at < cta[2]; at += 1 + (cta[at] & 31)) {
			unsigned int count = cta[at] & 31;
			int length = 0;

			if (cta[at] >> 5 != 7 || cta[at + 1] != 6)
				continue;
			strcpy(codes, "none");
			for (unsigned int i = 4; i <= count; i++)
				length += sprintf(codes + length, "%s%u", i > 4 ? " " : "",
						  cta[at + i]);
		}
	}
	drmModeFreePropertyBlob(blob);
}

static void expect_codes(const char *codes, const char *what)
{
	char got[32];

	read_codes(got);
	if (sdr_card)
		codes = "sdr";
	CHECK(!strcmp(got, codes), "%s: codes %s, expected %s", what, got, codes);
}

static uint64_t hotplugs(void)
{
	struct drm_hermes_kms_metrics metrics;

	if (ioctl(owner, DRM_IOCTL_HERMES_KMS_GET_METRICS, &metrics))
		DIE("GET_METRICS");
	return metrics.hotplug_event_count;
}

static void check_values(void)
{
	/* The codes are from the formulas in CTA-861.3, worked out apart from the driver. */
	static const struct {
		uint32_t max, average, min;
		const char *codes;
	} cases[] = {
		{ 1000, 500, 5, "138 106 2" },
		{ 1000, 1000, 0, "138 138" },
		{ 1000, 0, 500, "138 0 19" },
		{ 400, 0, 0, "96" },
		{ 100, 52, 10000, "32 1 255" },
		{ 10000, 10000, 1000000, "244 244 255" },
		{ 0, 0, 0, "none" },
	};
	const uint32_t applied = HERMES_KMS_SET_OUTPUT_RESULT_HDR_LUMINANCE;
	uint64_t session = 0;

	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct drm_hermes_kms_set_output request =
			luminance(cases[i].max, cases[i].average, cases[i].min);
		char what[64];
		int ret = set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request);

		snprintf(what, sizeof(what), "max %u, average %u, min %u", cases[i].max,
			 cases[i].average, cases[i].min);
		CHECK(!ret && !(request.result_flags & applied) == sdr_card,
		      "%s is taken%s (%s, result 0x%x)", what,
		      sdr_card ? " and reported as not shown" : "", strerror(ret),
		      request.result_flags);
		CHECK(!session || request.session_id == session, "in the same session");
		session = request.session_id;
		expect_codes(cases[i].codes, what);
	}
}

static void check_changes(void)
{
	struct drm_hermes_kms_set_output request = luminance(600, 300, 0);
	struct drm_hermes_kms_set_output plain = luminance(0, 0, 0);
	uint64_t before;

	if (set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request))
		DIE("SET_OUTPUT");
	before = hotplugs();
	set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request);
	CHECK(hotplugs() == before, "the same values again send no hotplug");
	request = luminance(700, 300, 0);
	set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request);
	CHECK(hotplugs() == before + !sdr_card, "%s",
	      sdr_card ? "an SDR card has nothing to announce" : "other values send one");

	/* The fields mean nothing without the flag. */
	plain.flags = 0;
	plain.hdr_max_luminance = 9999;
	CHECK(!set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &plain) &&
	      !(plain.result_flags & HERMES_KMS_SET_OUTPUT_RESULT_HDR_LUMINANCE),
	      "without the flag the card's own values apply");
	expect_codes(card_codes, "without the flag");
}

static void check_refusals(void)
{
	struct {
		const char *what;
		struct drm_hermes_kms_set_output request;
	} cases[] = {
		{ "a peak below 100", luminance(99, 0, 0) },
		{ "a peak above 10000", luminance(10001, 0, 0) },
		{ "an average below 52", luminance(1000, 51, 0) },
		{ "an average above the peak", luminance(1000, 1001, 0) },
		{ "a minimum above a hundredth of the peak", luminance(1000, 0, 100001) },
		{ "an average without a peak", luminance(0, 500, 0) },
		{ "a minimum without a peak", luminance(0, 0, 5) },
		{ "every bit set", luminance(~0U, ~0U, ~0U) },
		{ "SDR-only with luminance", luminance(1000, 0, 0) },
		{ "a reserved field in use", luminance(1000, 0, 0) },
		{ "luminance on disable", luminance(1000, 0, 0) },
	};
	struct drm_hermes_kms_set_output good = luminance(1000, 500, 5);
	uint64_t before;

	cases[8].request.flags |= HERMES_KMS_SET_OUTPUT_SDR_ONLY;
	cases[9].request.reserved = 1;
	cases[10].request.enabled = 0;
	if (set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &good))
		DIE("SET_OUTPUT");
	before = hotplugs();
	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		int ret = set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT,
				     &cases[i].request);

		CHECK(ret == EINVAL, "%s is refused (%s)", cases[i].what, strerror(ret));
	}
	CHECK(hotplugs() == before, "none of them sent a hotplug");
	expect_codes("138 106 2", "after the refusals");
}

static void check_old_clients(void)
{
	/* What an old client has on its stack behind the structure is not ours. */
	struct {
		struct old_set_output request;
		uint32_t behind[4];
	} old = {
		.request = { .enabled = 1, .width = 1280, .height = 720, .refresh_hz = 60 },
		.behind = { ~0U, ~0U, ~0U, ~0U },
	};
	int ret = set_output(owner, OLD_SET_OUTPUT, &old.request);

	CHECK(!ret && old.request.session_id, "the 32-byte structure still works (%s)",
	      strerror(ret));
	CHECK(old.behind[0] == ~0U && old.behind[3] == ~0U, "and nothing is written behind it");
	expect_codes(card_codes, "an old client");
}

static void check_next_session(void)
{
	struct drm_hermes_kms_set_output request = luminance(1000, 500, 5);

	if (set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request))
		DIE("SET_OUTPUT");
	close(owner);
	owner = open_render();
	request = luminance(0, 0, 0);
	request.flags = 0;
	if (owner < 0 || set_output(owner, DRM_IOCTL_HERMES_KMS_SET_OUTPUT, &request))
		DIE("the next session");
	expect_codes(card_codes, "the next session");
}

int main(int argc, char **argv)
{
	struct drm_hermes_kms_caps caps;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 2)
		return 2;
	snprintf(card_codes, sizeof(card_codes), "%s", argv[1]);
	sdr_card = !strcmp(card_codes, "sdr");

	open_card();
	if (ioctl(owner, DRM_IOCTL_HERMES_KMS_GET_CAPS, &caps))
		DIE("GET_CAPS");
	CHECK(caps.flags & HERMES_KMS_CAP_HDR_LUMINANCE, "the driver offers HDR luminance");
	check_values();
	check_changes();
	check_refusals();
	check_old_clients();
	check_next_session();

	printf("%s\n", failures ? "RESULT: FAIL" : "RESULT: PASS");
	return failures != 0;
}
