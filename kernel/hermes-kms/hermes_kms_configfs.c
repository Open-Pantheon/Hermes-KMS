// SPDX-License-Identifier: GPL-2.0
/*
 * configfs: create and remove Hermes cards at runtime.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_formats.h"

/* ------------------------------------------------------------------------- */
/* configfs: create and remove Hermes cards at runtime                        */
/* ------------------------------------------------------------------------- */

/*
 * A virtual display driver whose topology is fixed at module load can only
 * offer a pre-allocated pool, and changing that pool means reloading a module
 * a compositor is holding. configfs is how vkms solved the same problem
 * upstream, and it is what lets a host add exactly the cards it needs, when it
 * needs them:
 *
 *	mkdir  /sys/kernel/config/hermes-kms/stream-1
 *	echo 1 > /sys/kernel/config/hermes-kms/stream-1/outputs
 *	echo session > /sys/kernel/config/hermes-kms/stream-1/role
 *	echo 3 > /sys/kernel/config/hermes-kms/stream-1/session_index
 *	echo 1 > /sys/kernel/config/hermes-kms/stream-1/enabled
 *	cat    /sys/kernel/config/hermes-kms/stream-1/card
 *	rmdir  /sys/kernel/config/hermes-kms/stream-1
 *
 * Everything a card's identity needs is settable before it is enabled, so a
 * dynamically created session card lands on the same udev seat and private
 * broker as a pool card would. The topology attributes are read-only while the
 * card exists, because the KMS object graph is built once at probe.
 *
 * The card and render_node attributes report the device nodes the card got, so
 * a controller can find what it just created without racing udev.
 */

#if IS_ENABLED(CONFIG_CONFIGFS_FS)

#define HERMES_KMS_MAX_DEVICE_ID 255

struct hermes_kms_config_device {
	struct config_group group;
	/* Serialises attribute access against create/destroy. */
	struct mutex lock;
	struct platform_device *pdev;
	int device_id;
	unsigned int outputs;
	unsigned int role;
	unsigned int session_index;
	unsigned int access_uid;
	struct hermes_kms_display_config display;
	bool enabled;
	bool hdr_explicit;
};

static bool hermes_kms_configfs_registered;

static struct hermes_kms_config_device *
to_hermes_kms_config_device(struct config_item *item)
{
	return container_of(to_config_group(item),
			    struct hermes_kms_config_device, group);
}

static const char *hermes_kms_role_name(unsigned int role)
{
	switch (role) {
	case HERMES_KMS_DEVICE_ROLE_HOST:
		return "host";
	case HERMES_KMS_DEVICE_ROLE_SESSION:
		return "session";
	default:
		return "general";
	}
}

static int hermes_kms_parse_role(const char *page, unsigned int *role)
{
	if (sysfs_streq(page, "general"))
		*role = HERMES_KMS_DEVICE_ROLE_GENERAL;
	else if (sysfs_streq(page, "host"))
		*role = HERMES_KMS_DEVICE_ROLE_HOST;
	else if (sysfs_streq(page, "session"))
		*role = HERMES_KMS_DEVICE_ROLE_SESSION;
	else
		return -EINVAL;

	return 0;
}

/* Caller holds cfg->lock. */
static int hermes_kms_config_create(struct hermes_kms_config_device *cfg)
{
	const struct hermes_kms_device_config data = {
		.outputs = cfg->outputs,
		.role = cfg->role,
		.session_index = cfg->session_index,
		.access_uid = cfg->access_uid,
		.display = cfg->display,
	};
	struct platform_device *pdev;
	int id;
	int ret;
	bool session_reserved = false;

	if (cfg->role == HERMES_KMS_DEVICE_ROLE_SESSION) {
		mutex_lock(&hermes_kms_session_lock);
		if (test_bit(cfg->session_index, &hermes_kms_session_indices)) {
			mutex_unlock(&hermes_kms_session_lock);
			return -EBUSY;
		}
		set_bit(cfg->session_index, &hermes_kms_session_indices);
		mutex_unlock(&hermes_kms_session_lock);
		session_reserved = true;
	}

	id = ida_alloc_max(&hermes_kms_device_ida, HERMES_KMS_MAX_DEVICE_ID,
			   GFP_KERNEL);
	if (id < 0) {
		ret = id;
		goto err_release_session;
	}

	pdev = platform_device_alloc(HERMES_KMS_DRIVER_NAME, id);
	if (!pdev) {
		ret = -ENOMEM;
		goto err_free_id;
	}

	ret = platform_device_add_data(pdev, &data, sizeof(data));
	if (ret)
		goto err_put_device;

	ret = platform_device_add(pdev);
	if (ret)
		goto err_put_device;

	/*
	 * platform_device_add() succeeds even when probe fails, leaving an
	 * unbound device and no DRM card. Report that as an error rather than
	 * an "enabled" card that does not exist.
	 */
	if (!pdev->dev.driver) {
		platform_device_unregister(pdev);
		ret = -ENODEV;
		goto err_free_id;
	}

	cfg->pdev = pdev;
	cfg->device_id = id;
	return 0;

err_put_device:
	platform_device_put(pdev);
err_free_id:
	ida_free(&hermes_kms_device_ida, id);

err_release_session:
	if (session_reserved) {
		mutex_lock(&hermes_kms_session_lock);
		clear_bit(cfg->session_index, &hermes_kms_session_indices);
		mutex_unlock(&hermes_kms_session_lock);
	}
	return ret;
}

/* Caller holds cfg->lock. */
static void hermes_kms_config_destroy(struct hermes_kms_config_device *cfg)
{
	if (!cfg->pdev)
		return;

	platform_device_unregister(cfg->pdev);
	ida_free(&hermes_kms_device_ida, cfg->device_id);
	if (cfg->role == HERMES_KMS_DEVICE_ROLE_SESSION) {
		mutex_lock(&hermes_kms_session_lock);
		clear_bit(cfg->session_index, &hermes_kms_session_indices);
		mutex_unlock(&hermes_kms_session_lock);
	}
	cfg->pdev = NULL;
	cfg->device_id = -1;
}

static ssize_t hermes_kms_config_outputs_show(struct config_item *item,
					      char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;

	mutex_lock(&cfg->lock);
	value = cfg->outputs;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%u\n", value);
}

static ssize_t hermes_kms_config_outputs_store(struct config_item *item,
					       const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;
	int ret;

	ret = kstrtouint(page, 0, &value);
	if (ret)
		return ret;
	if (value < 1 || value > HERMES_KMS_MAX_OUTPUTS)
		return -EINVAL;

	mutex_lock(&cfg->lock);
	/* The KMS object graph is built once, at probe. */
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->outputs = value;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_role_show(struct config_item *item, char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int role;

	mutex_lock(&cfg->lock);
	role = cfg->role;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%s\n", hermes_kms_role_name(role));
}

static ssize_t hermes_kms_config_role_store(struct config_item *item,
					    const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int role;
	int ret;

	ret = hermes_kms_parse_role(page, &role);
	if (ret)
		return ret;

	mutex_lock(&cfg->lock);
	/* udev reads the role when the DRM card uevent fires. */
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->role = role;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_session_index_show(struct config_item *item,
						    char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;

	mutex_lock(&cfg->lock);
	value = cfg->session_index;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%u\n", value);
}

static ssize_t hermes_kms_config_session_index_store(struct config_item *item,
						     const char *page,
						     size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;
	int ret;

	ret = kstrtouint(page, 0, &value);
	if (ret)
		return ret;
	if (value > HERMES_KMS_MAX_SESSION_DEVICES)
		return -EINVAL;

	mutex_lock(&cfg->lock);
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->session_index = value;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_access_uid_show(struct config_item *item,
						char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;

	mutex_lock(&cfg->lock);
	value = cfg->access_uid;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%u\n", value);
}

static ssize_t hermes_kms_config_access_uid_store(struct config_item *item,
						  const char *page,
						  size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	unsigned int value;
	int ret;

	ret = kstrtouint(page, 0, &value);
	if (ret)
		return ret;
	/*
	 * Reject (unsigned)-1, which is the "invalid uid" sentinel, and leave 0
	 * meaning "no uid named": root already reaches every node through
	 * CAP_DAC_OVERRIDE, so naming it would say nothing.
	 */
	if (value == (unsigned int)-1)
		return -EINVAL;

	mutex_lock(&cfg->lock);
	/* udev reads the attribute when the render-node uevent fires. */
	if (cfg->enabled)
		ret = -EBUSY;
	else
		cfg->access_uid = value;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static bool hermes_kms_config_display_valid(
	const struct hermes_kms_config_device *cfg);

static ssize_t hermes_kms_config_enabled_show(struct config_item *item,
					      char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	bool enabled;

	mutex_lock(&cfg->lock);
	enabled = cfg->enabled;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%d\n", enabled);
}

static ssize_t hermes_kms_config_enabled_store(struct config_item *item,
					       const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	bool enabled;
	int ret = 0;

	if (kstrtobool(page, &enabled))
		return -EINVAL;

	mutex_lock(&cfg->lock);
	if (enabled && !cfg->enabled) {
		if (cfg->role == HERMES_KMS_DEVICE_ROLE_SESSION &&
		    !cfg->session_index) {
			/*
			 * udev maps hermes-kms-<session_index> to a seat and a
			 * private broker; index 0 would land on none of them.
			 */
			ret = -EINVAL;
		} else if (!hermes_kms_config_display_valid(cfg)) {
			ret = -EINVAL;
		} else {
			ret = hermes_kms_config_create(cfg);
		}
	} else if (!enabled && cfg->enabled) {
		hermes_kms_config_destroy(cfg);
	}
	if (!ret)
		cfg->enabled = enabled;
	mutex_unlock(&cfg->lock);

	return ret ? ret : (ssize_t)count;
}

static ssize_t hermes_kms_config_card_show(struct config_item *item, char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	struct hermes_kms_device *hdev;
	ssize_t ret;

	mutex_lock(&cfg->lock);
	hdev = cfg->pdev ? platform_get_drvdata(cfg->pdev) : NULL;
	ret = hdev ? sysfs_emit(page, "card%d\n", hdev->drm.primary->index) :
		     sysfs_emit(page, "\n");
	mutex_unlock(&cfg->lock);

	return ret;
}

static ssize_t hermes_kms_config_render_node_show(struct config_item *item,
						  char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	struct hermes_kms_device *hdev;
	ssize_t ret;

	mutex_lock(&cfg->lock);
	hdev = cfg->pdev ? platform_get_drvdata(cfg->pdev) : NULL;
	ret = hdev && hdev->drm.render ?
		      sysfs_emit(page, "renderD%d\n", hdev->drm.render->index) :
		      sysfs_emit(page, "\n");
	mutex_unlock(&cfg->lock);

	return ret;
}

static ssize_t hermes_kms_config_device_index_show(struct config_item *item,
						   char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	int value;

	mutex_lock(&cfg->lock);
	value = cfg->device_id;
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%d\n", value);
}

/* Attribute @name, kept in @field of the display configuration. */
#define HERMES_KMS_CONFIG_U32_FIELD_ATTR(name, field, valid)               \
static ssize_t hermes_kms_config_##name##_show(struct config_item *item,    \
					      char *page)                      \
{                                                                          \
	struct hermes_kms_config_device *cfg =                               \
		to_hermes_kms_config_device(item);                             \
	u32 value;                                                             \
	mutex_lock(&cfg->lock);                                               \
	value = cfg->display.field;                                           \
	mutex_unlock(&cfg->lock);                                             \
	return sysfs_emit(page, "%u\n", value);                              \
}                                                                          \
static ssize_t hermes_kms_config_##name##_store(struct config_item *item,   \
					       const char *page, size_t count)   \
{                                                                          \
	struct hermes_kms_config_device *cfg =                               \
		to_hermes_kms_config_device(item);                             \
	unsigned int value;                                                   \
	int ret = kstrtouint(page, 0, &value);                                 \
	if (ret)                                                               \
		return ret;                                                     \
	if (!(valid))                                                         \
		return -EINVAL;                                                \
	mutex_lock(&cfg->lock);                                               \
	if (cfg->enabled)                                                      \
		ret = -EBUSY;                                                  \
	else                                                                   \
		cfg->display.field = value;                                    \
	mutex_unlock(&cfg->lock);                                             \
	return ret ? ret : (ssize_t)count;                                    \
}

#define HERMES_KMS_CONFIG_U32_VALIDATED_ATTR(name, valid) \
	HERMES_KMS_CONFIG_U32_FIELD_ATTR(name, name, valid)

#define HERMES_KMS_CONFIG_U32_ATTR(name, low, high) \
	HERMES_KMS_CONFIG_U32_VALIDATED_ATTR(name, value >= (low) && value <= (high))

HERMES_KMS_CONFIG_U32_ATTR(min_width, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(min_height, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(max_width, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(max_height, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(max_refresh_hz, 1, 1000)
HERMES_KMS_CONFIG_U32_ATTR(initial_width, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(initial_height, 64, 16384)
HERMES_KMS_CONFIG_U32_ATTR(initial_refresh_hz, 1, 1000)
HERMES_KMS_CONFIG_U32_ATTR(physical_width_mm, 0, 2550)
HERMES_KMS_CONFIG_U32_ATTR(physical_height_mm, 0, 2550)
HERMES_KMS_CONFIG_U32_VALIDATED_ATTR(color_depth, hermes_kms_color_depth_supported(value))
HERMES_KMS_CONFIG_U32_ATTR(serial_base, 0, INT_MAX - HERMES_KMS_MAX_OUTPUTS)
/* How the three fit together is judged when the card is enabled. */
HERMES_KMS_CONFIG_U32_FIELD_ATTR(hdr_max_luminance, hdr_luminance.max,
				 !value || (value >= HERMES_KMS_HDR_MIN_PEAK &&
					    value <= HERMES_KMS_HDR_MAX_PEAK))
HERMES_KMS_CONFIG_U32_FIELD_ATTR(hdr_max_frame_average_luminance,
				 hdr_luminance.max_frame_average,
				 !value || (value >= HERMES_KMS_HDR_MIN_AVERAGE &&
					    value <= HERMES_KMS_HDR_MAX_PEAK))
HERMES_KMS_CONFIG_U32_FIELD_ATTR(hdr_min_luminance, hdr_luminance.min,
				 value <= HERMES_KMS_HDR_MAX_PEAK * 100)

#define HERMES_KMS_CONFIG_BOOL_SHOW(name)                                 \
static ssize_t hermes_kms_config_##name##_show(struct config_item *item,    \
					       char *page)                     \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	bool value;                                                           \
	mutex_lock(&cfg->lock);                                              \
	value = cfg->display.name;                                           \
	mutex_unlock(&cfg->lock);                                            \
	return sysfs_emit(page, "%u\n", value);                             \
}

#define HERMES_KMS_CONFIG_BOOL_ATTR(name)                                 \
HERMES_KMS_CONFIG_BOOL_SHOW(name)                                         \
static ssize_t hermes_kms_config_##name##_store(struct config_item *item,  \
					       const char *page, size_t count)  \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	bool value;                                                           \
	int ret = kstrtobool(page, &value);                                   \
	if (ret)                                                              \
		return ret;                                                    \
	mutex_lock(&cfg->lock);                                              \
	if (cfg->enabled)                                                     \
		ret = -EBUSY;                                                 \
	else                                                                  \
		cfg->display.name = value;                                    \
	mutex_unlock(&cfg->lock);                                            \
	return ret ? ret : (ssize_t)count;                                   \
}

HERMES_KMS_CONFIG_BOOL_ATTR(initial_enabled)
HERMES_KMS_CONFIG_BOOL_ATTR(non_desktop)
HERMES_KMS_CONFIG_BOOL_ATTR(writeback)
HERMES_KMS_CONFIG_BOOL_ATTR(strict_modifiers)

/*
 * An inherited HDR default is dropped at probe when the mode range excludes the
 * CTA baseline. Show that, so that writing back what was read builds the same
 * card instead of asking for the HDR its range cannot carry.
 */
static ssize_t hermes_kms_config_hdr_enable_show(struct config_item *item,
						 char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	bool value;

	mutex_lock(&cfg->lock);
	value = cfg->display.hdr_enable &&
		(cfg->hdr_explicit ||
		 hermes_kms_hdr_range_supported(&cfg->display));
	mutex_unlock(&cfg->lock);

	return sysfs_emit(page, "%u\n", value);
}

static ssize_t hermes_kms_config_hdr_enable_store(struct config_item *item,
						 const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	bool value;
	int ret = kstrtobool(page, &value);

	if (ret)
		return ret;
	mutex_lock(&cfg->lock);
	if (cfg->enabled) {
		ret = -EBUSY;
	} else {
		cfg->display.hdr_enable = value;
		cfg->hdr_explicit = true;
	}
	mutex_unlock(&cfg->lock);
	return ret ? ret : (ssize_t)count;
}

static bool hermes_kms_valid_manufacturer(const char *value)
{
	return strlen(value) == 3 && value[0] >= 'A' && value[0] <= 'Z' &&
		value[1] >= 'A' && value[1] <= 'Z' &&
		value[2] >= 'A' && value[2] <= 'Z';
}

static bool hermes_kms_valid_monitor_name(const char *value)
{
	size_t i, len = strlen(value);

	if (!len || len > 12)
		return false;
	for (i = 0; i < len; i++)
		if (value[i] < 32 || value[i] > 126)
			return false;
	return true;
}

static bool hermes_kms_valid_output_prefix(const char *value)
{
	size_t i, len = strlen(value);

	if (!len || len > 20)
		return false;
	for (i = 0; i < len; i++)
		if (!((value[i] >= 'A' && value[i] <= 'Z') ||
		      (value[i] >= 'a' && value[i] <= 'z') ||
		      (value[i] >= '0' && value[i] <= '9') ||
		      value[i] == '-' || value[i] == '_'))
			return false;
	return true;
}

#define HERMES_KMS_CONFIG_STRING_ATTR(name, valid)                         \
static ssize_t hermes_kms_config_##name##_show(struct config_item *item,    \
					       char *page)                     \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	ssize_t ret;                                                          \
	mutex_lock(&cfg->lock);                                              \
	ret = sysfs_emit(page, "%s\n", cfg->display.name);                  \
	mutex_unlock(&cfg->lock);                                            \
	return ret;                                                           \
}                                                                         \
static ssize_t hermes_kms_config_##name##_store(struct config_item *item,  \
					       const char *page, size_t count)  \
{                                                                         \
	struct hermes_kms_config_device *cfg =                              \
		to_hermes_kms_config_device(item);                            \
	char value[sizeof(cfg->display.name)];                               \
	size_t len = count;                                                   \
	int ret = 0;                                                          \
	if (len && page[len - 1] == '\n')                                    \
		len--;                                                        \
	if (len >= sizeof(value))                                             \
		return -EINVAL;                                                \
	memcpy(value, page, len);                                             \
	value[len] = 0;                                                       \
	if (!(valid)(value))                                                  \
		return -EINVAL;                                                \
	mutex_lock(&cfg->lock);                                              \
	if (cfg->enabled)                                                     \
		ret = -EBUSY;                                                 \
	else                                                                  \
		strscpy(cfg->display.name, value,                           \
			sizeof(cfg->display.name));                            \
	mutex_unlock(&cfg->lock);                                            \
	return ret ? ret : (ssize_t)count;                                   \
}

HERMES_KMS_CONFIG_STRING_ATTR(manufacturer, hermes_kms_valid_manufacturer)
HERMES_KMS_CONFIG_STRING_ATTR(monitor_name, hermes_kms_valid_monitor_name)
HERMES_KMS_CONFIG_STRING_ATTR(output_prefix, hermes_kms_valid_output_prefix)

/* An optional :AR24+XR24 suffix applies to just this modifier. */
static int hermes_kms_parse_modifier_formats(char *list, u8 *mask)
{
	char *name;

	while ((name = strsep(&list, "+"))) {
		u8 bit;

		if (strlen(name) != 4)
			return -EINVAL;
		bit = hermes_kms_format_bit(fourcc_code(name[0], name[1],
						       name[2], name[3]));
		if (!bit || (*mask & bit))
			return -EINVAL;
		*mask |= bit;
	}
	return 0;
}

static ssize_t hermes_kms_config_scanout_modifiers_show(
	struct config_item *item, char *page)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	ssize_t used = 0;
	unsigned int i;

	mutex_lock(&cfg->lock);
	for (i = 1; i < HERMES_KMS_PLANE_MODIFIER_SLOTS &&
	     cfg->display.modifiers[i] != DRM_FORMAT_MOD_INVALID; i++) {
		unsigned int j;
		char separator = ':';

		used += sysfs_emit_at(page, used, "%s0x%llx",
				      i == 1 ? "" : ",",
				      cfg->display.modifiers[i]);
		for (j = 0; j < ARRAY_SIZE(hermes_kms_formats); j++) {
			__le32 name = cpu_to_le32(hermes_kms_formats[j]);

			if (!(cfg->display.modifier_formats[i] & BIT(j)))
				continue;
			used += sysfs_emit_at(page, used, "%c%.4s", separator,
					      (char *)&name);
			separator = '+';
		}
	}
	used += sysfs_emit_at(page, used, "\n");
	mutex_unlock(&cfg->lock);
	return used;
}

static ssize_t hermes_kms_config_scanout_modifiers_store(
	struct config_item *item, const char *page, size_t count)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);
	u64 parsed[HERMES_KMS_PLANE_MODIFIER_SLOTS] = {
		DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID,
	};
	u8 masks[HERMES_KMS_PLANE_MODIFIER_SLOTS] = {};
	char *input, *cursor, *part;
	unsigned int n = 1, j;
	int ret = 0;

	input = kmemdup_nul(page, count, GFP_KERNEL);
	if (!input)
		return -ENOMEM;
	cursor = strim(input);
	while (*cursor) {
		u64 modifier;

		part = strim(strsep(&cursor, ","));
		if (n >= HERMES_KMS_PLANE_MODIFIER_SLOTS - 1 ||
		    kstrtoull(strsep(&part, ":"), 0, &modifier) ||
		    !hermes_kms_modifier_listable(modifier) ||
		    hermes_kms_parse_modifier_formats(part, &masks[n])) {
			ret = -EINVAL;
			goto out;
		}
		for (j = 0; j < n; j++)
			if (parsed[j] == modifier) {
				ret = -EINVAL;
				goto out;
			}
		parsed[n++] = modifier;
		if (!cursor)
			break;
		if (!*cursor) {
			ret = -EINVAL;
			goto out;
		}
	}
	parsed[n] = DRM_FORMAT_MOD_INVALID;
	mutex_lock(&cfg->lock);
	if (cfg->enabled)
		ret = -EBUSY;
	else {
		memcpy(cfg->display.modifiers, parsed, sizeof(parsed));
		memcpy(cfg->display.modifier_formats, masks, sizeof(masks));
	}
	mutex_unlock(&cfg->lock);
out:
	kfree(input);
	return ret ? ret : (ssize_t)count;
}

static bool hermes_kms_config_display_valid(
	const struct hermes_kms_config_device *cfg)
{
	const struct hermes_kms_display_config *d = &cfg->display;
	struct hermes_kms_edid_config edid_config = {
		.min_width = d->min_width,
		.min_height = d->min_height,
		.max_width = d->max_width,
		.max_height = d->max_height,
		.max_refresh_hz = d->max_refresh_hz,
		.preferred_width = d->initial_width,
		.preferred_height = d->initial_height,
		.preferred_refresh_hz = d->initial_refresh_hz,
	};
	u8 edid[HERMES_KMS_EDID_SIZE];

	if (d->min_width > d->max_width || d->min_height > d->max_height ||
	    d->min_width > 4095 || d->min_height > 4095 ||
	    (cfg->hdr_explicit && d->hdr_enable && !hermes_kms_hdr_range_supported(d)) ||
	    !hermes_kms_hdr_luminance_valid(&d->hdr_luminance) ||
	    (!!d->physical_width_mm != !!d->physical_height_mm) ||
	    !hermes_kms_valid_requested_mode(d, d->initial_width,
					     d->initial_height,
					     (u64)d->initial_refresh_hz * 1000) ||
	    (d->serial_base && d->serial_base > INT_MAX - cfg->outputs + 1))
		return false;

	hermes_kms_build_edid(edid, d->serial_base, &edid_config);
	return edid[HERMES_KMS_EDID_DTD_OFFSET] ||
	       edid[HERMES_KMS_EDID_DTD_OFFSET + 1];
}

CONFIGFS_ATTR(hermes_kms_config_, outputs);
CONFIGFS_ATTR(hermes_kms_config_, role);
CONFIGFS_ATTR(hermes_kms_config_, session_index);
CONFIGFS_ATTR(hermes_kms_config_, access_uid);
CONFIGFS_ATTR(hermes_kms_config_, min_width);
CONFIGFS_ATTR(hermes_kms_config_, min_height);
CONFIGFS_ATTR(hermes_kms_config_, max_width);
CONFIGFS_ATTR(hermes_kms_config_, max_height);
CONFIGFS_ATTR(hermes_kms_config_, max_refresh_hz);
CONFIGFS_ATTR(hermes_kms_config_, initial_width);
CONFIGFS_ATTR(hermes_kms_config_, initial_height);
CONFIGFS_ATTR(hermes_kms_config_, initial_refresh_hz);
CONFIGFS_ATTR(hermes_kms_config_, physical_width_mm);
CONFIGFS_ATTR(hermes_kms_config_, physical_height_mm);
CONFIGFS_ATTR(hermes_kms_config_, color_depth);
CONFIGFS_ATTR(hermes_kms_config_, initial_enabled);
CONFIGFS_ATTR(hermes_kms_config_, non_desktop);
CONFIGFS_ATTR(hermes_kms_config_, hdr_enable);
CONFIGFS_ATTR(hermes_kms_config_, hdr_max_luminance);
CONFIGFS_ATTR(hermes_kms_config_, hdr_max_frame_average_luminance);
CONFIGFS_ATTR(hermes_kms_config_, hdr_min_luminance);
CONFIGFS_ATTR(hermes_kms_config_, writeback);
CONFIGFS_ATTR(hermes_kms_config_, strict_modifiers);
CONFIGFS_ATTR(hermes_kms_config_, serial_base);
CONFIGFS_ATTR(hermes_kms_config_, manufacturer);
CONFIGFS_ATTR(hermes_kms_config_, monitor_name);
CONFIGFS_ATTR(hermes_kms_config_, output_prefix);
CONFIGFS_ATTR(hermes_kms_config_, scanout_modifiers);
CONFIGFS_ATTR(hermes_kms_config_, enabled);
CONFIGFS_ATTR_RO(hermes_kms_config_, card);
CONFIGFS_ATTR_RO(hermes_kms_config_, render_node);
CONFIGFS_ATTR_RO(hermes_kms_config_, device_index);

static struct configfs_attribute *hermes_kms_config_attrs[] = {
	&hermes_kms_config_attr_outputs,
	&hermes_kms_config_attr_role,
	&hermes_kms_config_attr_session_index,
	&hermes_kms_config_attr_access_uid,
	&hermes_kms_config_attr_min_width,
	&hermes_kms_config_attr_min_height,
	&hermes_kms_config_attr_max_width,
	&hermes_kms_config_attr_max_height,
	&hermes_kms_config_attr_max_refresh_hz,
	&hermes_kms_config_attr_initial_width,
	&hermes_kms_config_attr_initial_height,
	&hermes_kms_config_attr_initial_refresh_hz,
	&hermes_kms_config_attr_physical_width_mm,
	&hermes_kms_config_attr_physical_height_mm,
	&hermes_kms_config_attr_color_depth,
	&hermes_kms_config_attr_initial_enabled,
	&hermes_kms_config_attr_non_desktop,
	&hermes_kms_config_attr_hdr_enable,
	&hermes_kms_config_attr_hdr_max_luminance,
	&hermes_kms_config_attr_hdr_max_frame_average_luminance,
	&hermes_kms_config_attr_hdr_min_luminance,
	&hermes_kms_config_attr_writeback,
	&hermes_kms_config_attr_strict_modifiers,
	&hermes_kms_config_attr_serial_base,
	&hermes_kms_config_attr_manufacturer,
	&hermes_kms_config_attr_monitor_name,
	&hermes_kms_config_attr_output_prefix,
	&hermes_kms_config_attr_scanout_modifiers,
	&hermes_kms_config_attr_enabled,
	&hermes_kms_config_attr_card,
	&hermes_kms_config_attr_render_node,
	&hermes_kms_config_attr_device_index,
	NULL,
};

static void hermes_kms_config_release(struct config_item *item)
{
	struct hermes_kms_config_device *cfg = to_hermes_kms_config_device(item);

	/* An rmdir on a live card removes it, as a hot-unplug would. */
	mutex_lock(&cfg->lock);
	hermes_kms_config_destroy(cfg);
	mutex_unlock(&cfg->lock);

	mutex_destroy(&cfg->lock);
	kfree(cfg);
}

static struct configfs_item_operations hermes_kms_config_item_ops = {
	.release = hermes_kms_config_release,
};

static const struct config_item_type hermes_kms_config_device_type = {
	.ct_attrs = hermes_kms_config_attrs,
	.ct_item_ops = &hermes_kms_config_item_ops,
	.ct_owner = THIS_MODULE,
};

/* Stable across boots and independent of the order configfs cards appear. */
VISIBLE_IF_TESTED u32 hermes_kms_serial_from_name(const char *name)
{
	u32 hash = 2166136261u;
	const unsigned char *p = (const unsigned char *)name;

	while (*p) {
		hash ^= *p++;
		hash *= 16777619u;
	}
	return 1 + hash % (INT_MAX - HERMES_KMS_MAX_OUTPUTS);
}

static struct config_group *hermes_kms_config_make_group(
	struct config_group *group, const char *name)
{
	struct hermes_kms_config_device *cfg;

	cfg = kzalloc(sizeof(*cfg), GFP_KERNEL);
	if (!cfg)
		return ERR_PTR(-ENOMEM);

	mutex_init(&cfg->lock);
	cfg->device_id = -1;
	cfg->outputs = HERMES_KMS_DEFAULT_OUTPUTS;
	cfg->role = HERMES_KMS_DEVICE_ROLE_GENERAL;
	hermes_kms_default_display_config(&cfg->display, true);
	cfg->display.serial_base = hermes_kms_serial_from_name(name);
	config_group_init_type_name(&cfg->group, name,
				    &hermes_kms_config_device_type);

	return &cfg->group;
}

static struct configfs_group_operations hermes_kms_config_group_ops = {
	.make_group = hermes_kms_config_make_group,
};

static const struct config_item_type hermes_kms_config_root_type = {
	.ct_group_ops = &hermes_kms_config_group_ops,
	.ct_owner = THIS_MODULE,
};

static struct configfs_subsystem hermes_kms_configfs_subsys = {
	.su_group = {
		.cg_item = {
			.ci_namebuf = HERMES_KMS_DRIVER_NAME,
			.ci_type = &hermes_kms_config_root_type,
		},
	},
	.su_mutex = __MUTEX_INITIALIZER(hermes_kms_configfs_subsys.su_mutex),
};

void hermes_kms_configfs_register(void)
{
	int ret;

	config_group_init(&hermes_kms_configfs_subsys.su_group);
	ret = configfs_register_subsystem(&hermes_kms_configfs_subsys);
	if (ret) {
		/*
		 * The statically configured cards still work, so this is a lost
		 * capability rather than a failed module load.
		 */
		pr_warn("%s: cannot register configfs subsystem (%d); runtime card creation is unavailable\n",
			HERMES_KMS_DRIVER_NAME, ret);
		return;
	}
	hermes_kms_configfs_registered = true;
}

void hermes_kms_configfs_unregister(void)
{
	if (hermes_kms_configfs_registered)
		configfs_unregister_subsystem(&hermes_kms_configfs_subsys);
	hermes_kms_configfs_registered = false;
}

bool hermes_kms_dynamic_devices_available(void)
{
	return hermes_kms_configfs_registered;
}

#endif /* CONFIG_CONFIGFS_FS */
