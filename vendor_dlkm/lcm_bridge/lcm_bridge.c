// SPDX-License-Identifier: GPL-2.0-only
// It heavily depends on midisp so its not easily reusable for other phones but thats life. 🐥
/*
 * Unified display ownership:
 *   SDR brightness  - framework only (SF -> composer -> panel0-backlight).  This
 *                     file never rescales or restores the DBV.
 *   HDR brightness  - display driver only (DRM DSPP HSIC -> clone x2.26, no HBM).
 *                     No kprobes: nothing observes or rewrites the DBV here.
 *   HBM             - Xiaomi's libmiBrightness/displayfeature HAL owns it. We dont
 *                     write mi_disp feature 1/22; oled_hbm / lcm_sre / bl_level are
 *                     store-only stubs for the vivo HAL (value + .events only).
 */
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uidgid.h>

#define MI_DISP_DIR	"/sys/class/mi_display/disp-DSI-0"
#define MI_DISP_PARAM_PATH	MI_DISP_DIR "/disp_param"
#define MI_DISP_FPS_PATH MI_DISP_DIR "/dynamic_fps"
#define MI_DISP_BUILD_ID_PATH MI_DISP_DIR "/panel_build_id"
#define MI_DISP_PANEL_INFO_PATH	MI_DISP_DIR "/panel_info"
#define MI_DISP_VSYNC_PATH	MI_DISP_DIR "/hw_vsync_info"
#define DRM_DSI_MODES_PATH	"/sys/class/drm/card0-DSI-1/modes"
#define MI_BACKLIGHT_DIR	"/sys/class/backlight/panel0-backlight"
#define MI_BACKLIGHT_BRIGHTNESS	MI_BACKLIGHT_DIR "/brightness"
#define MI_BACKLIGHT_MAX	MI_BACKLIGHT_DIR "/max_brightness"

static int high_te = 240;
module_param(high_te, int, 0644);
MODULE_PARM_DESC(high_te, "max TE rate reported in ltpo_mode (240 = vivo contract, 0 = derive from the measured TE, ~121 on fuxi)");
static bool dimming_bridge = true;
module_param(dimming_bridge, bool, 0644);
MODULE_PARM_DESC(dimming_bridge, "forward /sys/lcm/dimming_speed to mi_disp feature 0 (bool, sysfs reads Y/N; default: Y)");
static bool aod_bl_bridge = true;
static int aod_bl_min = 60;
module_param(aod_bl_min, int, 0644);
MODULE_PARM_DESC(aod_bl_min, "drop aod_bl_level writes below this DBV (default: 60; NightPearl's 21/0 settings writes)");
static int aod_bl_max = 1000;
module_param(aod_bl_max, int, 0644);
MODULE_PARM_DESC(aod_bl_max, "upper clamp for the forwarded AOD backlight (default: 1000, capped by panel max)");

#define MI_FEAT_DIMMING 0
/* read-only mirror of the displayfeature HAL's HBM state (this file never writes them) */
#define MI_FEAT_HBM 1
#define MI_FEAT_HBM_DBV 22
#define MI_FEAT_DC_MODE 8
#define LCM_BUF_MAX 256
MODULE_IMPORT_NS("ANDROID_GKI_VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");

static struct kset *lcm_kset;
static struct kset *lcm1_kset;
static struct kset *fingerprint_kset;
static struct kobject *lcm_event_kobj;
static DEFINE_MUTEX(lcm_lock);
static void lcm_emit_event(const char *node, const char *value);
static int mi_disp_read_int(const char *path, int def);
static int mi_disp_read_str(const char *path, char *out, size_t len);
static int mi_write_int_file(const char *path, int val);
static int drm_mode_fps(int *lo, int *hi);
static int measured_max_te(void);
static void lcm_apply_aod_bl(char *str);
static void lcm_apply_dimming(char *str);
static void lcm_apply_elec_sre(char *str, const char *node);
/*
 * Vivo's display stack identifies the panel by reading this node and matching it
 * against the "panel_name" entries of the /system/etc/LcmConfig json files
 * (LcmMapNit.json / LcmMapNit_16k.json / XdrBrightnessConfig.json) and the
 * /vendor/etc/vivo_display/disp_3dlut_<name>.json LUT.
 */
#define FUXI_PANEL_NAME "mdss_dsi_m3_38_0c_0a_dsc_cmd"
#define VIVO_PANEL_NAME "mdss_dsi_pd2243_amb678bu01_s6e3hc4_wqhd_cmd panel"
static char panel_name_val[LCM_BUF_MAX] = FUXI_PANEL_NAME;
static char ltpo_mode_val[LCM_BUF_MAX] = "high_te=240,ltpo_min_fps=60";
static char ltpo_cmd_val[LCM_BUF_MAX] = "";
static char hbm_max_brightness_val[LCM_BUF_MAX] = "";
static char panel_info_val[LCM_BUF_MAX] = "local_hbm=true";
// having 2x support_full_screen isnt bug, its deliberate fix, not sure how its done on origin os 7,
// but here nightpearl only accepts 1-3 as enabled, but SF uses 4 for ltpo refresh change that makes 
// aod refresh rate be 60 becouse we set ltpo_min_fps instead of 120 on 1-3.
// support_bl_change is rewritten by the aod_bl_bridge param (default Y = on):
// 1 makes NightPearlUI use its own AOD nit ladder (k5.a -> a6.l0 -> aod_bl_level).
static char aod_disp_info_val[LCM_BUF_MAX] =
	"support_1hz=0,aod_brightness=21,aod_high_brightness=243,"
	"aod_low_brightness=21,support_video_aod=0,"
	"support_full_screen=3,support_full_screen=4,fp_1hz_enable=0,"
	"full_screen_enable=0,support_bl_change=1";
static char oled_hbm_val[LCM_BUF_MAX] = "0";
static char bl_level_val[LCM_BUF_MAX] = "0";
static char aod_bl_level_val[LCM_BUF_MAX] = "0";
static int screen_on;
static char screen_on_val[LCM_BUF_MAX] = "0";
static char dimming_speed_val[LCM_BUF_MAX] = "60";
static char colour_gamut_val[LCM_BUF_MAX] = "0";
static char hdr10p_bl_remap_val[LCM_BUF_MAX] = "0";
static char error_info_val[LCM_BUF_MAX] = "fp_bl_errcheck=0";
static const char lcm_id_val[] = "0x00000000";
static char hbm_notify_enable_val[LCM_BUF_MAX] = "0";
static void lcm_event_release(struct kobject *kobj)
{
	kfree(kobj);
}
static struct kobj_type lcm_event_ktype = {
	.release = lcm_event_release,
};
static ssize_t lcm_show(char *buf, const char *val)
{
	ssize_t ret;
	mutex_lock(&lcm_lock);
	ret = sysfs_emit(buf, "%s\n", val);
	mutex_unlock(&lcm_lock);
	return ret;
}
static ssize_t lcm_store(const char *buf, size_t count, char *val, size_t size)
{
	size_t len;
	mutex_lock(&lcm_lock);
	len = min(count, size - 1);
	memcpy(val, buf, len);
	if (len && val[len - 1] == '\n')
		len--;
	val[len] = '\0';
	mutex_unlock(&lcm_lock);
	return count;
}
static void kv_set(char *dst, size_t size, const char *key, size_t klen,
		   const char *val, size_t vlen)
{
	size_t dlen;
	char *p = dst;
	while (p && *p) {
		int at_start = (p == dst) || p[-1] == ',' || p[-1] == '\n';
		if (at_start && strncmp(p, key, klen) == 0 && p[klen] == '=') {
			char *vstart = p + klen + 1;
			char *vend = vstart;
			while (*vend && *vend != ',' && *vend != '\n')
				vend++;
			if ((size_t)(vstart - dst) + vlen + strlen(vend) >= size)
				return;
			memmove(vstart + vlen, vend, strlen(vend) + 1);
			memcpy(vstart, val, vlen);
			return;
		}
		p = strpbrk(p, ",\n");
		if (p)
			p++;
	}
	dlen = strlen(dst);
	if (dlen + 1 + klen + 1 + vlen + 1 > size)
		return;
	if (dlen)
		dst[dlen++] = ',';
	memcpy(dst + dlen, key, klen);
	dst[dlen + klen] = '=';
	memcpy(dst + dlen + klen + 1, val, vlen);
	dst[dlen + klen + 1 + vlen] = '\0';
}
static ssize_t lcm_store_kv(const char *buf, size_t count, char *val, size_t size)
{
	const char *p = buf;
	mutex_lock(&lcm_lock);
	while (p && *p) {
		const char *end = p;
		while (*end && *end != ',' && *end != '\n' && *end != '\r' &&
		       *end != ' ' && *end != '\t')
			end++;
		if (end > p) {
			const char *eq = memchr(p, '=', end - p);
			if (eq && eq > p)
				kv_set(val, size, p, eq - p, eq + 1,
				       end - (eq + 1));
		}
		p = *end ? end + 1 : end;
		while (*p == ',' || *p == '\n' || *p == '\r' || *p == ' ' ||
		       *p == '\t')
			p++;
	}
	mutex_unlock(&lcm_lock);
	return count;
}
static int aod_bl_bridge_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);
	if (ret)
		return ret;
	mutex_lock(&lcm_lock);
	kv_set(aod_disp_info_val, sizeof(aod_disp_info_val),
	       "support_bl_change", sizeof("support_bl_change") - 1,
	       aod_bl_bridge ? "1" : "0", 1);
	mutex_unlock(&lcm_lock);
	pr_info("lcm_bridge: aod_bl_bridge=%d (restart com.vivo.nightpearl to apply)\n",
		aod_bl_bridge);
	return 0;
}
static const struct kernel_param_ops aod_bl_bridge_ops = {
	.set = aod_bl_bridge_set,
	.get = param_get_bool,
};
module_param_cb(aod_bl_bridge, &aod_bl_bridge_ops, &aod_bl_bridge, 0644);
MODULE_PARM_DESC(aod_bl_bridge, "forward /sys/lcm/aod_bl_level and advertise support_bl_change=1 (bool, sysfs reads Y/N; default: Y)");
#define LCM_RW_ATTR(_pfx, _name, _val)						\
static ssize_t _pfx##_show(struct kobject *kobj,				\
			   struct kobj_attribute *attr, char *buf)		\
{										\
	return lcm_show(buf, _val);						\
}										\
static ssize_t _pfx##_store(struct kobject *kobj,				\
			    struct kobj_attribute *attr,			\
			    const char *buf, size_t count)			\
{										\
	return lcm_store(buf, count, _val, sizeof(_val));			\
}										\
static struct kobj_attribute _pfx##_attr =					\
	__ATTR(_name, 0660, _pfx##_show, _pfx##_store)

#define LCM_RW_KV_ATTR(_pfx, _name, _val)					\
static ssize_t _pfx##_show(struct kobject *kobj,				\
			   struct kobj_attribute *attr, char *buf)		\
{										\
	return lcm_show(buf, _val);						\
}										\
static ssize_t _pfx##_store(struct kobject *kobj,				\
			    struct kobj_attribute *attr,			\
			    const char *buf, size_t count)			\
{										\
	return lcm_store_kv(buf, count, _val, sizeof(_val));			\
}										\
static struct kobj_attribute _pfx##_attr =					\
	__ATTR(_name, 0660, _pfx##_show, _pfx##_store)

static ssize_t panel_name_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	char info[256];
	char val[LCM_BUF_MAX];
	const char *p, *end;
	mutex_lock(&lcm_lock);
	if (panel_name_val[0]) {
		ssize_t ret = sysfs_emit(buf, "%s\n", panel_name_val);
		mutex_unlock(&lcm_lock);
		return ret;
	}
	mutex_unlock(&lcm_lock);
	if (!mi_disp_read_str(MI_DISP_PANEL_INFO_PATH, info, sizeof(info))) {
		p = strstr(info, "panel_name=");
		if (p) {
			p += strlen("panel_name=");
			end = p;
			while (*end && *end != ',' && *end != '\n' &&
			       *end != ' ')
				end++;
			if (end > p) {
				scnprintf(val, sizeof(val), "%.*s panel",
					  (int)(end - p), p);
				return lcm_show(buf, val);
			}
		}
	}
	return lcm_show(buf, NULL);
}
static ssize_t panel_name_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, panel_name_val, sizeof(panel_name_val));
}
static struct kobj_attribute panel_name_attr = __ATTR(panel_name, 0660, panel_name_show, panel_name_store);
static ssize_t hbm_max_brightness_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	int max;
	ssize_t ret;
	mutex_lock(&lcm_lock);
	if (hbm_max_brightness_val[0]) {
		ret = sysfs_emit(buf, "%s\n", hbm_max_brightness_val);
		mutex_unlock(&lcm_lock);
		return ret;
	}
	mutex_unlock(&lcm_lock);
	max = mi_disp_read_int(MI_BACKLIGHT_MAX, 0);
	return sysfs_emit(buf, "%d\n", max > 0 ? max : 0);
}
static ssize_t hbm_max_brightness_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, hbm_max_brightness_val,
			 sizeof(hbm_max_brightness_val));
}
static struct kobj_attribute hbm_max_brightness_attr = __ATTR(hbm_max_brightness, 0660, hbm_max_brightness_show, hbm_max_brightness_store);
static ssize_t ltpo_mode_report(char *buf, const char *fallback)
{
	char val[LCM_BUF_MAX];
	int lo, hi, te;
	if (drm_mode_fps(&lo, &hi))
		return lcm_show(buf, fallback);
	te = high_te;
	if (te <= 0) {
		te = measured_max_te();
		if (!te)
			te = hi;
	}
	scnprintf(val, sizeof(val), "high_te=%d,ltpo_min_fps=%d", te, lo);
	return lcm_show(buf, val);
}
static ssize_t ltpo_mode_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return ltpo_mode_report(buf, ltpo_mode_val);
}
static ssize_t ltpo_mode_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, ltpo_cmd_val, sizeof(ltpo_cmd_val));
	char req[LCM_BUF_MAX];
	mutex_lock(&lcm_lock);
	strscpy(req, ltpo_cmd_val, sizeof(req));
	mutex_unlock(&lcm_lock);
	pr_info("lcm_bridge: ltpo_mode request '%s' recorded (panel rates are read-only)\n", req);
	return ret;
}
static struct kobj_attribute ltpo_mode_attr = __ATTR(ltpo_mode, 0660, ltpo_mode_show, ltpo_mode_store);
static void mi_disp_set_feature(int id, int val);
LCM_RW_KV_ATTR(panel_info, panel_info, panel_info_val);
static ssize_t bl_level_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, bl_level_val);
}
static ssize_t bl_level_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, bl_level_val, sizeof(bl_level_val));
	lcm_emit_event("bl_level", bl_level_val);
	return ret;
}
static struct kobj_attribute bl_level_attr = __ATTR(bl_level, 0660, bl_level_show, bl_level_store);
static ssize_t aod_disp_info_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, aod_disp_info_val);
}
static ssize_t aod_disp_info_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store_kv(buf, count, aod_disp_info_val, sizeof(aod_disp_info_val));
}
static struct kobj_attribute aod_disp_info_attr = __ATTR(aod_disp_info, 0660, aod_disp_info_show, aod_disp_info_store);

static ssize_t aod_bl_level_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, aod_bl_level_val);
}

static ssize_t aod_bl_level_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, aod_bl_level_val, sizeof(aod_bl_level_val));
	lcm_apply_aod_bl(aod_bl_level_val);
	return ret;
}
static struct kobj_attribute aod_bl_level_attr = __ATTR(aod_bl_level, 0660, aod_bl_level_show, aod_bl_level_store);
static ssize_t screen_on_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, screen_on_val);
}
static ssize_t screen_on_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, screen_on_val, sizeof(screen_on_val));
	int v;
	if (kstrtoint(strim(screen_on_val), 10, &v))
		return ret;
	screen_on = v ? 1 : 0;
	return ret;
}
static struct kobj_attribute screen_on_attr = __ATTR(screen_on, 0660, screen_on_show, screen_on_store);
static ssize_t dimming_speed_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, dimming_speed_val);
}
static ssize_t dimming_speed_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, dimming_speed_val, sizeof(dimming_speed_val));
	lcm_apply_dimming(dimming_speed_val);
	return ret;
}
//lazy to hide more easter eggs
static struct kobj_attribute dimming_speed_attr = __ATTR(dimming_speed, 0660, dimming_speed_show, dimming_speed_store);
LCM_RW_ATTR(colour_gamut, colour_gamut, colour_gamut_val);
static ssize_t hdr10p_bl_remap_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, hdr10p_bl_remap_val);
}
static ssize_t hdr10p_bl_remap_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, hdr10p_bl_remap_val, sizeof(hdr10p_bl_remap_val));
}
static struct kobj_attribute hdr10p_bl_remap_attr =
	__ATTR(hdr10p_bl_remap, 0660, hdr10p_bl_remap_show, hdr10p_bl_remap_store);
LCM_RW_KV_ATTR(error_info, error_info, error_info_val);
static ssize_t lcm_id_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	char id[64];
	if (!mi_disp_read_str(MI_DISP_BUILD_ID_PATH, id, sizeof(id)) &&
	    strlen(id) >= 10 && strncmp(id, "Unsupported", 11))
		return lcm_show(buf, id);
	return lcm_show(buf, lcm_id_val);
}
static struct kobj_attribute lcm_id_attr = __ATTR(lcm_id, 0444, lcm_id_show, NULL);
static void lcm_emit_event(const char *node, const char *value)
{
	char node_env[64];
	char value_env[LCM_BUF_MAX + 16];
	char *envp[] = { node_env, value_env, NULL };
	snprintf(node_env, sizeof(node_env), "LCM_NODE=%s", node);
	snprintf(value_env, sizeof(value_env), "LCM_VALUE=%s", value);
	if (lcm_event_kobj) {
		int ret = kobject_uevent_env(lcm_event_kobj, KOBJ_CHANGE, envp);
		if (ret)
			pr_warn("lcm_bridge: %s uevent failed: %d\n", node,
				ret);
	}
}
static void mi_disp_write(const char *value)
{
	struct file *f;
	loff_t pos = 0;
	f = filp_open(MI_DISP_PARAM_PATH, O_WRONLY, 0);
	if (IS_ERR(f)) {
		pr_warn("lcm_bridge: open %s failed: %ld\n", MI_DISP_PARAM_PATH,
			PTR_ERR(f));
		return;
	}
	kernel_write(f, value, strlen(value), &pos);
	filp_close(f, NULL);
}
static int mi_write_int_file(const char *path, int val)
{
	struct file *f;
	char buf[16];
	int len;
	loff_t pos = 0;
	f = filp_open(path, O_WRONLY, 0);
	if (IS_ERR(f)) {
		pr_warn("lcm_bridge: open %s failed: %ld\n", path, PTR_ERR(f));
		return (int)PTR_ERR(f);
	}
	len = scnprintf(buf, sizeof(buf), "%d", val);
	kernel_write(f, buf, len, &pos);
	filp_close(f, NULL);

	return 0;
}
static void lcm_apply_aod_bl(char *str)
{
	int level, max, lo, hi;
	if (!aod_bl_bridge)
		return;
	if (kstrtoint(strim(str), 10, &level))
		return;
	lo = aod_bl_min > 0 ? aod_bl_min : 0;
	hi = aod_bl_max > 0 ? aod_bl_max : 4095;
	max = mi_disp_read_int(MI_BACKLIGHT_MAX, 0);
	if (max > 0 && hi > max)
		hi = max;
	if (hi < lo)
		hi = lo;
	if (level < lo) {
		pr_info("lcm_bridge: aod_bl_level %d below aod_bl_min %d, not forwarded\n",
			level, lo);
		return;
	}
	if (screen_on) {
		pr_info("lcm_bridge: aod_bl_level %d ignored while screen_on\n",
			level);
		return;
	}
	if (level > hi)
		level = hi;
	pr_info("lcm_bridge: aod_bl_level -> backlight %d\n", level);
	mi_write_int_file(MI_BACKLIGHT_BRIGHTNESS, level);
}
static int mi_disp_read_int(const char *path, int def)
{
	struct file *f;
	char buf[32];
	ssize_t n;
	loff_t pos = 0;
	int val;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return def;
	n = kernel_read(f, buf, sizeof(buf) - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0)
		return def;
	buf[n] = '\0';
	if (kstrtoint(strim(buf), 10, &val))
		return def;
	return val;
}
static int mi_disp_read_str(const char *path, char *out, size_t len)
{
	struct file *f;
	ssize_t n;
	loff_t pos = 0;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return -ENOENT;
	n = kernel_read(f, out, len - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0)
		return -EIO;
	out[n] = '\0';
	strim(out);
	return 0;
}
static int drm_mode_fps(int *lo, int *hi)
{
	struct file *f;
	char *buf;
	ssize_t n;
	loff_t pos = 0;
	size_t i;
	int min = 0, max = 0;
	f = filp_open(DRM_DSI_MODES_PATH, O_RDONLY, 0);
	if (IS_ERR(f))
		return (int)PTR_ERR(f);
	buf = kmalloc(4096, GFP_KERNEL);
	if (!buf) {
		filp_close(f, NULL);
		return -ENOMEM;
	}
	n = kernel_read(f, buf, 4095, &pos);
	filp_close(f, NULL);
	if (n <= 0) {
		kfree(buf);
		return -EIO;
	}
	buf[n] = '\0';
	for (i = 1; i < (size_t)n; i++) {
		size_t j;
		unsigned int v = 0;
		if (buf[i] != 'x' || buf[i - 1] < '0' || buf[i - 1] > '9')
			continue;
		j = i + 1;
		while (j < (size_t)n && buf[j] >= '0' && buf[j] <= '9') {
			v = v * 10 + (buf[j] - '0');
			j++;
		}
		if (j == i + 1 || v < 1 || v > 480)
			continue;
		if (!min || (int)v < min)
			min = (int)v;
		if ((int)v > max)
			max = (int)v;
	}
	kfree(buf);
	if (!max)
		return -ENOENT;
	*lo = min;
	*hi = max;
	return 0;
}
static int measured_max_te(void)
{
	char buf[160];
	const char *p;
	int period = 0;
	int te;
	if (mi_disp_read_str(MI_DISP_VSYNC_PATH, buf, sizeof(buf)))
		return 0;
	p = strstr(buf, "vsync_period_ns:");
	if (!p)
		return 0;
	p += strlen("vsync_period_ns:");
	if (kstrtoint(p, 10, &period) || period <= 0)
		return 0;
	te = (int)(1000000000ULL / (u64)period);
	return ((te + 5) / 10) * 10;
}
static void mi_disp_set_feature(int id, int val)
{
	char cmd[32];
	snprintf(cmd, sizeof(cmd), "%d %d", id, val);
	pr_info("lcm_bridge: disp feature %d = %d\n", id, val);
	mi_disp_write(cmd);
}
static void lcm_apply_dimming(char *str)
{
	int speed;
	if (!dimming_bridge)
		return;
	if (kstrtoint(strim(str), 10, &speed))
		return;
	pr_info("lcm_bridge: dimming_speed %d -> mi_disp dimming %d\n",
		speed, speed > 0);
	mi_disp_set_feature(MI_FEAT_DIMMING, speed > 0 ? 1 : 0);
}
static void lcm_apply_elec_sre(char *str, const char *node)
{
	int level;
	if (kstrtoint(strim(str), 10, &level))
		return;
	pr_info("lcm_bridge: %s %d -> dc_mode %d\n", node, level, level > 0);
	mi_disp_set_feature(MI_FEAT_DC_MODE, level > 0 ? 1 : 0);
}
static ssize_t oled_hbm_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, oled_hbm_val);
}
static ssize_t oled_hbm_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	char value[LCM_BUF_MAX];
	ssize_t ret;
	ret = lcm_store(buf, count, oled_hbm_val, sizeof(oled_hbm_val));
	mutex_lock(&lcm_lock);
	strncpy(value, oled_hbm_val, sizeof(value) - 1);
	value[sizeof(value) - 1] = '\0';
	mutex_unlock(&lcm_lock);
	lcm_emit_event("oled_hbm", value);
	return ret;
}
static struct kobj_attribute oled_hbm_attr = __ATTR(oled_hbm, 0660, oled_hbm_show, oled_hbm_store);
static ssize_t hbm_notify_enable_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, hbm_notify_enable_val);
}
static ssize_t hbm_notify_enable_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	char value[LCM_BUF_MAX];
	ssize_t ret;
	ret = lcm_store(buf, count, hbm_notify_enable_val, sizeof(hbm_notify_enable_val));
	mutex_lock(&lcm_lock);
	strncpy(value, hbm_notify_enable_val, sizeof(value) - 1);
	value[sizeof(value) - 1] = '\0';
	mutex_unlock(&lcm_lock);
	lcm_emit_event("hbm_notify_enable", value);
	return ret;
}
static struct kobj_attribute hbm_notify_enable_attr = __ATTR(hbm_notify_enable, 0660, hbm_notify_enable_show, hbm_notify_enable_store);
#define LCM_FPS_ATTR(_pfx)							\
static ssize_t _pfx##_show(struct kobject *kobj,				\
			   struct kobj_attribute *attr, char *buf)		\
{										\
	return sysfs_emit(buf, "%d\n",					\
			  mi_disp_read_int(MI_DISP_FPS_PATH, 120));		\
}										\
static struct kobj_attribute _pfx##_attr =					\
	__ATTR(refresh_monitor, 0444, _pfx##_show, NULL)
LCM_FPS_ATTR(refresh_monitor);
static ssize_t lcm_fps_show(struct kobject *kobj,
			    struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "fps=%dHz\n",
			  mi_disp_read_int(MI_DISP_FPS_PATH, 120));
}
static struct kobj_attribute lcm_fps_attr = __ATTR(lcm_fps, 0444, lcm_fps_show, NULL);
static char dc_dimming_val[LCM_BUF_MAX] = "0";
static int dc_dimming_applied = -1;
static ssize_t dc_dimming_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, dc_dimming_val);
}
static ssize_t dc_dimming_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, dc_dimming_val, sizeof(dc_dimming_val));
	int v;
	if (kstrtoint(strim(dc_dimming_val), 10, &v))
		return ret;
	v = v ? 1 : 0;
	if (v != dc_dimming_applied) {
		dc_dimming_applied = v;
		pr_info("lcm_bridge: dc_dimming -> feature %d = %d\n",
			MI_FEAT_DC_MODE, v);
		mi_disp_set_feature(MI_FEAT_DC_MODE, v);
	}
	return ret;
}
static struct kobj_attribute dc_dimming_attr = __ATTR(dc_dimming, 0660, dc_dimming_show, dc_dimming_store);
static enum led_brightness lcd_backlight_get(struct led_classdev *cdev);
static int lcd_backlight_set(struct led_classdev *cdev, enum led_brightness value);
static bool lcd_led_registered;
static struct led_classdev lcd_backlight_led = {
	.name = "lcd-backlight",
	.brightness_get = lcd_backlight_get,
	.brightness_set_blocking = lcd_backlight_set,
	.max_brightness = 4095,
};
static enum led_brightness lcd_backlight_get(struct led_classdev *cdev)
{
	return mi_disp_read_int(MI_BACKLIGHT_BRIGHTNESS, 0);
}
static int lcd_backlight_set(struct led_classdev *cdev,
			     enum led_brightness value)
{
	return mi_write_int_file(MI_BACKLIGHT_BRIGHTNESS, value);
}
static char oled_hbm1_val[LCM_BUF_MAX] = "0";
static char oled_ore_val[LCM_BUF_MAX] = "0";
static char oled_ore1_val[LCM_BUF_MAX] = "0";
static char bl_16k_enable_val[LCM_BUF_MAX] = "0";
static char dre_enable_val[LCM_BUF_MAX] = "0";
static char elec_sre_val[LCM_BUF_MAX] = "0";
static char elec_sre1_val[LCM_BUF_MAX] = "0";
static char extic_enable_val[LCM_BUF_MAX] = "0";
static char imei_ctl_val[LCM_BUF_MAX] = "0";
static char lcm_sre_val[LCM_BUF_MAX] = "0";
static char lcm_sre1_val[LCM_BUF_MAX] = "0";
static char lcm_sre_max_level_val[LCM_BUF_MAX] = "0";
static char lcm_sre_max_level1_val[LCM_BUF_MAX] = "0";
static char shutdown_flag_val[LCM_BUF_MAX] = "0";
static char sre_enable_val[LCM_BUF_MAX] = "0";
static char sre1_enable_val[LCM_BUF_MAX] = "0";
static char vivo_esd_check_enable_val[LCM_BUF_MAX] = "0";
static char vivo_esd_check_ps_val[LCM_BUF_MAX] = "0";
static ssize_t oled_hbm1_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, oled_hbm1_val);
}
static ssize_t oled_hbm1_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	char value[LCM_BUF_MAX];
	ssize_t ret;
	ret = lcm_store(buf, count, oled_hbm1_val, sizeof(oled_hbm1_val));
	mutex_lock(&lcm_lock);
	strncpy(value, oled_hbm1_val, sizeof(value) - 1);
	value[sizeof(value) - 1] = '\0';
	mutex_unlock(&lcm_lock);
	lcm_emit_event("oled_hbm1", value);
	return ret;
}
static struct kobj_attribute oled_hbm1_attr = __ATTR(oled_hbm1, 0660, oled_hbm1_show, oled_hbm1_store);
static int drm_mult_res(void)
{
	struct file *f;
	char *buf;
	ssize_t n;
	loff_t pos = 0;
	size_t i = 0;
	unsigned int seen[8];
	int cnt = 0;
	f = filp_open(DRM_DSI_MODES_PATH, O_RDONLY, 0);
	if (IS_ERR(f))
		return 0;
	buf = kmalloc(4096, GFP_KERNEL);
	if (!buf) {
		filp_close(f, NULL);
		return 0;
	}
	n = kernel_read(f, buf, 4095, &pos);
	filp_close(f, NULL);
	if (n <= 0)
		goto out;
	buf[n] = '\0';
	while (i < (size_t)n) {
		size_t j = i;
		size_t m;
		unsigned int w = 0, h = 0, key;
		int k, dup = 0;
		while (j < (size_t)n && buf[j] >= '0' && buf[j] <= '9') {
			w = w * 10 + (buf[j] - '0');
			j++;
		}
		if (j > i && j < (size_t)n && buf[j] == 'x') {
			m = j + 1;
			while (m < (size_t)n && buf[m] >= '0' &&
			       buf[m] <= '9') {
				h = h * 10 + (buf[m] - '0');
				m++;
			}
			if (m > j + 1 && w && h && h <= 0xffff) {
				key = (w << 16) | h;
				for (k = 0; k < cnt; k++)
					if (seen[k] == key)
						dup = 1;
				if (!dup && cnt < (int)ARRAY_SIZE(seen))
					seen[cnt++] = key;
			}
		}
		while (i < (size_t)n && buf[i] != '\n')
			i++;
		i++;
	}
out:
	kfree(buf);
	return cnt > 1;
}
static ssize_t panel_mult_res_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", drm_mult_res());
}
static struct kobj_attribute panel_mult_res_attr = __ATTR(panel_mult_res, 0444, panel_mult_res_show, NULL);
LCM_RW_ATTR(bl_16k_enable, bl_16k_enable, bl_16k_enable_val);
LCM_RW_ATTR(dre_enable, dre_enable, dre_enable_val);
static ssize_t elec_sre_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, elec_sre_val);
}
static ssize_t elec_sre_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, elec_sre_val, sizeof(elec_sre_val));
	lcm_apply_elec_sre(elec_sre_val, "elec_sre");
	return ret;
}
static struct kobj_attribute elec_sre_attr = __ATTR(elec_sre, 0660, elec_sre_show, elec_sre_store);
static ssize_t elec_sre1_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, elec_sre1_val);
}
static ssize_t elec_sre1_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, elec_sre1_val, sizeof(elec_sre1_val));
	lcm_apply_elec_sre(elec_sre1_val, "elec_sre1");
	return ret;
}
static struct kobj_attribute elec_sre1_attr = __ATTR(elec_sre1, 0660, elec_sre1_show, elec_sre1_store);
static ssize_t extic_enable_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "00\n");
}
static ssize_t extic_enable_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, extic_enable_val, sizeof(extic_enable_val));
}
static struct kobj_attribute extic_enable_attr = __ATTR(extic_enable, 0660, extic_enable_show, extic_enable_store);
LCM_RW_ATTR(imei_ctl, imei_ctl, imei_ctl_val);
static ssize_t lcm_sre_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, lcm_sre_val);
}
static ssize_t lcm_sre_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, lcm_sre_val, sizeof(lcm_sre_val));
	lcm_emit_event("lcm_sre", lcm_sre_val);
	return ret;
}
static struct kobj_attribute lcm_sre_attr = __ATTR(lcm_sre, 0660, lcm_sre_show, lcm_sre_store);
static ssize_t lcm_sre1_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, lcm_sre1_val);
}
static ssize_t lcm_sre1_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, lcm_sre1_val, sizeof(lcm_sre1_val));
	lcm_emit_event("lcm_sre1", lcm_sre1_val);
	return ret;
}
static struct kobj_attribute lcm_sre1_attr = __ATTR(lcm_sre1, 0660, lcm_sre1_show, lcm_sre1_store);
static ssize_t lcm_sre_max_level_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%02x\n", 6);
}
static ssize_t lcm_sre_max_level_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, lcm_sre_max_level_val, sizeof(lcm_sre_max_level_val));
}
static struct kobj_attribute lcm_sre_max_level_attr = __ATTR(lcm_sre_max_level, 0660, lcm_sre_max_level_show, lcm_sre_max_level_store);
static ssize_t lcm_sre_max_level1_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%02x\n", 6);
}
static ssize_t lcm_sre_max_level1_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, lcm_sre_max_level1_val, sizeof(lcm_sre_max_level1_val));
}
static struct kobj_attribute lcm_sre_max_level1_attr = __ATTR(lcm_sre_max_level1, 0660, lcm_sre_max_level1_show, lcm_sre_max_level1_store);
static ssize_t shutdown_flag_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return lcm_show(buf, shutdown_flag_val);
}
static ssize_t shutdown_flag_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	ssize_t ret = lcm_store(buf, count, shutdown_flag_val, sizeof(shutdown_flag_val));
	lcm_emit_event("shutdown_flag", shutdown_flag_val);
	return ret;
}
static struct kobj_attribute shutdown_flag_attr = __ATTR(shutdown_flag, 0660, shutdown_flag_show, shutdown_flag_store);
static ssize_t sre_enable_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "03\n");
}
static ssize_t sre_enable_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, sre_enable_val, sizeof(sre_enable_val));
}
static struct kobj_attribute sre_enable_attr = __ATTR(sre_enable, 0660, sre_enable_show, sre_enable_store);
static ssize_t sre1_enable_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "03\n");
}
static ssize_t sre1_enable_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, sre1_enable_val, sizeof(sre1_enable_val));
}
static struct kobj_attribute sre1_enable_attr = __ATTR(sre1_enable, 0660, sre1_enable_show, sre1_enable_store);
static ssize_t vivo_esd_check_enable_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "01\n");
}
static ssize_t vivo_esd_check_enable_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	return lcm_store(buf, count, vivo_esd_check_enable_val, sizeof(vivo_esd_check_enable_val));
}
static struct kobj_attribute vivo_esd_check_enable_attr = __ATTR(vivo_esd_check_enable, 0660, vivo_esd_check_enable_show, vivo_esd_check_enable_store);
LCM_RW_ATTR(oled_ore, oled_ore, oled_ore_val);
LCM_RW_ATTR(oled_ore1, oled_ore1, oled_ore1_val);
LCM_RW_ATTR(vivo_esd_check_ps, vivo_esd_check_ps, vivo_esd_check_ps_val);
/* read one feature value out of the mi_disp disp_param dump (read-only) */
static int mi_disp_feature_read(int id)
{
	struct file *f;
	char buf[1024];
	char key[32];
	char *p;
	ssize_t n;
	loff_t pos = 0;

	f = filp_open(MI_DISP_PARAM_PATH, O_RDONLY, 0);
	if (IS_ERR(f))
		return -1;
	n = kernel_read(f, buf, sizeof(buf) - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	snprintf(key, sizeof(key), "feature[%02d]:", id);
	p = strstr(buf, key);
	if (!p)
		return -1;
	p += strlen(key);
	while (*p == ' ')
		p++;
	return simple_strtol(p, NULL, 10);
}

/* HBM is owned by Xiaomi's displayfeature HAL: report its live feature 1/22 state */
static ssize_t hbm_status_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "owner=displayfeature-hal,hbm=%d,dbv=%d\n",
			  mi_disp_feature_read(MI_FEAT_HBM),
			  mi_disp_feature_read(MI_FEAT_HBM_DBV));
}
static struct kobj_attribute hbm_status_attr =
	__ATTR(hbm_status, 0444, hbm_status_show, NULL);
#define lcm1_attrs lcm_attrs
static struct kobj_attribute *lcm_attrs[] = {
	&panel_info_attr,
	&hbm_status_attr,
	&panel_name_attr,
	&hbm_max_brightness_attr,
	&aod_disp_info_attr,
	&oled_hbm_attr,
	&bl_level_attr,
	&aod_bl_level_attr,
	&screen_on_attr,
	&dimming_speed_attr,
	&error_info_attr,
	&lcm_id_attr,
	&refresh_monitor_attr,
	&colour_gamut_attr,
	&ltpo_mode_attr,
	&hdr10p_bl_remap_attr,
	&lcm_fps_attr,
	&dc_dimming_attr,
	&oled_hbm1_attr,
	&oled_ore_attr,
	&oled_ore1_attr,
	&panel_mult_res_attr,
	&bl_16k_enable_attr,
	&dre_enable_attr,
	&elec_sre_attr,
	&elec_sre1_attr,
	&extic_enable_attr,
	&imei_ctl_attr,
	&lcm_sre_attr,
	&lcm_sre1_attr,
	&lcm_sre_max_level_attr,
	&lcm_sre_max_level1_attr,
	&shutdown_flag_attr,
	&sre_enable_attr,
	&sre1_enable_attr,
	&vivo_esd_check_enable_attr,
	&vivo_esd_check_ps_attr,
};
static struct kobj_attribute *fp_attrs[] = {
	&hbm_notify_enable_attr,
};
#define LCM_GID_GRAPHICS 1003
static int lcm_add_attrs(struct kset *kset, struct kobj_attribute **attrs, int n)
{
	int i, ret;
	for (i = 0; i < n; i++) {
		kgid_t gid = KGIDT_INIT(1000);
		ret = sysfs_create_file(&kset->kobj, &attrs[i]->attr);
		if (ret) {
			pr_err("lcm_bridge: create %s failed: %d\n",
			       attrs[i]->attr.name, ret);
			while (--i >= 0)
				sysfs_remove_file(&kset->kobj, &attrs[i]->attr);
			return ret;
		}
		if (!strcmp(attrs[i]->attr.name, "colour_gamut") ||
		    !strcmp(attrs[i]->attr.name, "hdr10p_bl_remap"))
			gid = KGIDT_INIT(LCM_GID_GRAPHICS);
		ret = sysfs_file_change_owner(&kset->kobj,
					      attrs[i]->attr.name,
					      GLOBAL_ROOT_UID, gid);
		if (ret)
			pr_warn("lcm_bridge: chown %s failed: %d\n",
				attrs[i]->attr.name, ret);
	}
	return 0;
}
static void lcm_del_attrs(struct kset *kset, struct kobj_attribute **attrs, int n)
{
	int i;
	for (i = 0; i < n; i++)
		sysfs_remove_file(&kset->kobj, &attrs[i]->attr);
}
static void lcm_bridge_teardown(void)
{
	if (lcd_led_registered) {
		led_classdev_unregister(&lcd_backlight_led);
		lcd_led_registered = false;
	}
	if (lcm_event_kobj) {
		kobject_del(lcm_event_kobj);
		kobject_put(lcm_event_kobj);
		lcm_event_kobj = NULL;
	}
	if (fingerprint_kset) {
		lcm_del_attrs(fingerprint_kset, fp_attrs, ARRAY_SIZE(fp_attrs));
		kset_unregister(fingerprint_kset);
		fingerprint_kset = NULL;
	}
	if (lcm1_kset) {
		lcm_del_attrs(lcm1_kset, lcm1_attrs, ARRAY_SIZE(lcm1_attrs));
		kset_unregister(lcm1_kset);
		lcm1_kset = NULL;
	}
	if (lcm_kset) {
		lcm_del_attrs(lcm_kset, lcm_attrs, ARRAY_SIZE(lcm_attrs));
		kset_unregister(lcm_kset);
		lcm_kset = NULL;
	}
}
static int __init lcm_bridge_init(void)
{
	int ret;
	lcm_kset = kset_create_and_add("lcm", NULL, NULL);
	if (!lcm_kset) {
		pr_err("lcm_bridge: kset lcm failed\n");
		return -ENOMEM;
	}
	lcm_event_kobj = kzalloc(sizeof(*lcm_event_kobj), GFP_KERNEL);
	if (!lcm_event_kobj) {
		pr_err("lcm_bridge: event kobject alloc failed\n");
		ret = -ENOMEM;
		goto err;
	}
	kobject_init(lcm_event_kobj, &lcm_event_ktype);
	lcm_event_kobj->kset = lcm_kset;
	ret = kobject_add(lcm_event_kobj, &lcm_kset->kobj, ".events");
	if (ret) {
		pr_err("lcm_bridge: event kobject add failed: %d\n", ret);
		kobject_put(lcm_event_kobj);
		lcm_event_kobj = NULL;
		goto err;
	}
	lcm1_kset = kset_create_and_add("lcm1", NULL, NULL);
	if (!lcm1_kset) {
		pr_err("lcm_bridge: kset lcm1 failed\n");
		ret = -ENOMEM;
		goto err;
	}
	fingerprint_kset = kset_create_and_add("fingerprint", NULL, NULL);
	if (!fingerprint_kset) {
		pr_err("lcm_bridge: kset fingerprint failed\n");
		ret = -ENOMEM;
		goto err;
	}
	ret = lcm_add_attrs(lcm_kset, lcm_attrs, ARRAY_SIZE(lcm_attrs));
	if (ret)
		goto err;
	ret = lcm_add_attrs(lcm1_kset, lcm1_attrs, ARRAY_SIZE(lcm1_attrs));
	if (ret)
		goto err;
	ret = lcm_add_attrs(fingerprint_kset, fp_attrs, ARRAY_SIZE(fp_attrs));
	if (ret)
		goto err;
	{
		int max = mi_disp_read_int(MI_BACKLIGHT_MAX, 0);
		if (max > 0)
			lcd_backlight_led.max_brightness = max;
		if (led_classdev_register(NULL, &lcd_backlight_led))
			pr_warn("lcm_bridge: lcd-backlight LED registration failed\n");
		else
			lcd_led_registered = true;
	}
	pr_debug("lcm_bridge: /sys/lcm, /sys/lcm1, /sys/fingerprint ready\n");
	return 0;
err:
	lcm_bridge_teardown();
	return ret;
}
static void __exit lcm_bridge_exit(void)
{
	lcm_bridge_teardown();
}
module_init(lcm_bridge_init);
module_exit(lcm_bridge_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("/sys/lcm{,1} nodes for OriginOS (HBM only, no brightness arbiter)");
MODULE_AUTHOR("~jkoo");
