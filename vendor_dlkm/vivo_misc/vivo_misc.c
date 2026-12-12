// SPDX-License-Identifier: GPL-2.0-only
// vivo_misc - the vivo/OriginOS sysfs surface for random nodes.
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/kernfs.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define VM_STR_MAX 512
#define VM_RETRY_MS	2000
#define VM_RETRY_MAX 15
#define DRV_NAME "vivo_misc"
#define KGSL_DIR "class/kgsl/kgsl-3d0"
#define KGSL_GPUBUSY "/sys/class/kgsl/kgsl-3d0/gpubusy"
#define VM_KGSL_DIR "/sys/class/kgsl/kgsl-3d0/"
#define THP_ENABLED "/sys/kernel/mm/transparent_hugepage/enabled"
#define HUNG_TIMEOUT_PATH "/proc/sys/kernel/hung_task_timeout_secs"
#define HUNG_DEFAULT_TIMEOUT 120
#define SLEEP_STATS_UNAVAILABLE "unavailable: per-subsystem sleep stats live in SMEM, not exposed\n"

MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);

static int vm_read_file(const char *path, char *buf, size_t len)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	if (!buf || len < 2)
		return -EINVAL;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	n = kernel_read(f, buf, len - 1, &pos);
	filp_close(f, NULL);
	if (n < 0)
		return (int)n;
	buf[n] = '\0';
	return (int)n;
}
static int vm_write_file(const char *path, const char *buf, size_t len)
{
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	f = filp_open(path, O_WRONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	n = kernel_write(f, buf, len, &pos);
	filp_close(f, NULL);
	return n < 0 ? (int)n : 0;
}
//🐥
static long long vm_read_ll(const char *path, long long def)
{
	char buf[64];
	long long v;
	if (vm_read_file(path, buf, sizeof(buf)) <= 0)
		return def;
	if (kstrtoll(strim(buf), 10, &v))
		return def;
	return v;
}
static int vm_read_u64(const char *path, u64 *out) __maybe_unused;
static int vm_read_u64(const char *path, u64 *out)
{
	char buf[64];
	if (vm_read_file(path, buf, sizeof(buf)) <= 0)
		return -ENODATA;
	return kstrtoull(strim(buf), 10, out) ? -EINVAL : 0;
}
static bool meminfo_field(const char *buf, const char *key, u64 *out)
{
	size_t klen = strlen(key);
	const char *p = buf;
	while (p && *p) {
		if (!strncmp(p, key, klen) && p[klen] == ':') {
			const char *v = p + klen + 1;
			char num[24];
			size_t n = 0;
			while (*v == ' ' || *v == '\t')
				v++;
			while (*v >= '0' && *v <= '9' &&
			       n < sizeof(num) - 1)
				num[n++] = *v++;
			num[n] = '\0';
			if (!n || kstrtoull(num, 10, out))
				return false;
			return true;
		}
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	return false;
}
static int vm_read_pair(const char *path, u64 *a, u64 *b)
{
	char buf[96];
	char *p, *tok;
	u64 v[2];
	int i;
	if (vm_read_file(path, buf, sizeof(buf)) <= 0)
		return -ENODATA;
	p = strim(buf);
	for (i = 0; i < 2; i++) {
		while (*p == ' ' || *p == '\t')
			p++;
		tok = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n')
			p++;
		if (*p)
			*p++ = '\0';
		if (!*tok || kstrtoull(tok, 10, &v[i]))
			return -EINVAL;
	}
	*a = v[0];
	*b = v[1];
	return 0;
}
static struct kernfs_node *kernfs_walk(struct kernfs_node *root, const char *path)
{
	struct kernfs_node *kn, *next;
	const char *p = path;
	size_t len;
	char name[64];
	if (!root)
		return NULL;
	kn = root;
	kernfs_get(kn);
	while (*p) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		for (len = 0; p[len] && p[len] != '/'; len++)
			;
		if (!len || len >= sizeof(name))
			goto err;
		memcpy(name, p, len);
		name[len] = '\0';
		p += len;
		next = kernfs_find_and_get_ns(kn, name, NULL);
		if (!next)
			goto err;
		kernfs_put(kn);
		kn = next;
		while (kernfs_type(kn) == KERNFS_LINK) {
			next = kn->symlink.target_kn;
			if (!next)
				goto err;
			kernfs_get(next);
			kernfs_put(kn);
			kn = next;
		}
	}
	return kn;
err:
	kernfs_put(kn);
	return NULL;
}
static struct kernfs_node *sysfs_node(const char *path)
{
	struct kernfs_node *sys;
	if (!kernel_kobj || !kernel_kobj->sd)
		return NULL;
	sys = kernel_kobj->sd->parent;
	if (!sys)
		return NULL;
	return kernfs_walk(sys, path);
}
static struct kobject *kobj_of_node(struct kernfs_node *kn)
{
	struct kobject *kobj;
	if (!kn || kernfs_type(kn) != KERNFS_DIR || !kn->priv)
		return NULL;
	kobj = kn->priv;
	if (kobj->sd != kn)
		return NULL;
	kobject_get(kobj);
	return kobj;
}
static struct kobject *sysfs_kobject(const char *path)
{
	struct kernfs_node *kn;
	struct kobject *kobj;
	kn = sysfs_node(path);
	if (!kn)
		return NULL;
	kobj = kobj_of_node(kn);
	kernfs_put(kn);
	return kobj;
}
struct vm_dir {
	struct kobject *kobj;
	bool is_dev;
};
static int vm_dir_get(const char *path, struct vm_dir *out)
{
	struct kernfs_node *kn, *ue;
	struct kobject *kobj;
	memset(out, 0, sizeof(*out));
	kn = sysfs_node(path);
	if (!kn)
		return -ENOENT;
	kobj = kobj_of_node(kn);
	if (!kobj) {
		kernfs_put(kn);
		return -ENOENT;
	}
	ue = kernfs_find_and_get_ns(kn, "uevent", NULL);
	out->is_dev = ue != NULL;
	if (ue)
		kernfs_put(ue);
	out->kobj = kobj;
	kernfs_put(kn);
	return 0;
}
static DEFINE_MUTEX(vm_lock);
static struct kobject *thp_2m_kobj;

static ssize_t thp_2m_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	char v[64];
	if (vm_read_file(THP_ENABLED, v, sizeof(v)) <= 0)
		return sysfs_emit(buf, "never\n");
	return sysfs_emit(buf, "%s", v);
}

static ssize_t thp_2m_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	char v[16];
	size_t n = min(count, sizeof(v) - 1);
	memcpy(v, buf, n);
	v[n] = '\0';
	strim(v);
	if (strcmp(v, "always") && strcmp(v, "madvise") && strcmp(v, "never"))
		return -EINVAL;
	vm_write_file(THP_ENABLED, v, strlen(v));
	return count;
}
static struct kobj_attribute thp_2m_enabled_attr = __ATTR(enabled, 0644, thp_2m_show, thp_2m_store);
static struct proc_dir_entry *gpufreq_dir;
static struct proc_dir_entry *gpu_active_entry;
static struct proc_dir_entry *gpu_freq_entry;

static ssize_t gpu_active_proc_read(struct file *f, char __user *ubuf, size_t len, loff_t *ppos)
{
	char raw[64], out[32];
	unsigned long long idle = 0, total = 0;
	int n;
	n = vm_read_file(VM_KGSL_DIR "gpubusy", raw, sizeof(raw));
	if (n > 0 && sscanf(raw, "%llu %llu", &idle, &total) == 2 &&
	    total > idle)
		n = scnprintf(out, sizeof(out), "%llu\n", total - idle);
	else
		n = scnprintf(out, sizeof(out), "0\n");
	return simple_read_from_buffer(ubuf, len, ppos, out, n);
}
static const struct proc_ops gpu_active_proc_ops = {
	.proc_read = gpu_active_proc_read,
};
static ssize_t gpu_freq_proc_read(struct file *f, char __user *ubuf, size_t len, loff_t *ppos)
{
	char raw[512];
	int n = vm_read_file(VM_KGSL_DIR "gpu_available_frequencies", raw, sizeof(raw));
	if (n <= 0)
		n = scnprintf(raw, sizeof(raw), "\n");
	return simple_read_from_buffer(ubuf, len, ppos, raw, n);
}
static const struct proc_ops gpu_freq_proc_ops = {
	.proc_read = gpu_freq_proc_read,
};

struct vm_str_attr {
	struct kobj_attribute attr;
	char value[VM_STR_MAX];
};
static ssize_t vm_str_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct vm_str_attr *a = container_of(attr, struct vm_str_attr, attr);
	ssize_t ret;
	mutex_lock(&vm_lock);
	ret = a->value[0] ? sysfs_emit(buf, "%s\n", a->value): sysfs_emit(buf, "\n");
	mutex_unlock(&vm_lock);
	return ret;
}
static ssize_t vm_str_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct vm_str_attr *a = container_of(attr, struct vm_str_attr, attr);
	size_t len = min(count, sizeof(a->value) - 1);
	mutex_lock(&vm_lock);
	memcpy(a->value, buf, len);
	if (len && a->value[len - 1] == '\n')
		len--;
	a->value[len] = '\0';
	mutex_unlock(&vm_lock);
	return count;
}
struct vm_int_attr {
	struct kobj_attribute attr;
	int value;
};
static ssize_t vm_int_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct vm_int_attr *a = container_of(attr, struct vm_int_attr, attr);
	ssize_t ret;
	mutex_lock(&vm_lock);
	ret = sysfs_emit(buf, "%d\n", a->value);
	mutex_unlock(&vm_lock);
	return ret;
}
static ssize_t vm_int_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	struct vm_int_attr *a = container_of(attr, struct vm_int_attr, attr);
	char tmp[16];
	int v;
	size_t n = min(count, sizeof(tmp) - 1);
	memcpy(tmp, buf, n);
	tmp[n] = '\0';
	if (kstrtoint(strim(tmp), 0, &v))
		return -EINVAL;
	mutex_lock(&vm_lock);
	a->value = v;
	mutex_unlock(&vm_lock);
	return count;
}
#define VM_INT_ATTR(_name)						\
	static struct vm_int_attr _name = {				\
		.attr = __ATTR(_name, 0664, vm_int_show, vm_int_store),	\
		.value = 0,						\
	}

#define VM_STR_ATTR(_name)						\
	static struct vm_str_attr _name = {				\
		.attr = __ATTR(_name, 0664, vm_str_show, vm_str_store),	\
		.value = "",						\
	}
static int add_attrs(struct kobject *kobj, struct kobj_attribute **attrs, size_t n)
{
	size_t i;
	int ret;
	for (i = 0; i < n; i++) {
		ret = sysfs_create_file(kobj, &attrs[i]->attr);
		if (ret) {
			pr_err(DRV_NAME ": create %s failed: %d\n", attrs[i]->attr.name, ret);
			while (i--)
				sysfs_remove_file(kobj, &attrs[i]->attr);
			return ret;
		}
	}
	return 0;
}
static void del_attrs(struct kobject *kobj, struct kobj_attribute **attrs, size_t n)
{
	size_t i;
	for (i = 0; i < n; i++)
		sysfs_remove_file(kobj, &attrs[i]->attr);
}
static struct kobject *kobj_get_or_create(const char *path, struct kobject *parent)
{
	const char *name = strrchr(path, '/');
	struct kobject *kobj;
	name = name ? name + 1 : path;
	kobj = kobject_create_and_add(name, parent);
	if (kobj)
		return kobj;
	kobj = sysfs_kobject(path);
	if (kobj)
		pr_info(DRV_NAME ": /sys/%s exists, reusing it\n", path);
	return kobj;
}
static struct kobject *kgsl_kobj;
static bool kgsl_is_dev;
static int kgsl_active_time(u64 *active)
{
	u64 idle = 0, total = 0;
	if (vm_read_pair(KGSL_GPUBUSY, &idle, &total))
		return -ENODATA;
	if (total < idle)
		return -EINVAL;
	*active = total - idle;
	return 0;
}
static ssize_t gpu_active_time_str(char *buf)
{
	u64 active = 0;
	if (kgsl_active_time(&active))
		return sysfs_emit(buf, "0\n");
	return sysfs_emit(buf, "%llu\n", active);
}
static ssize_t gpu_active_time_dev_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return gpu_active_time_str(buf);
}
static ssize_t gpu_active_time_kobj_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return gpu_active_time_str(buf);
}
static struct device_attribute gpu_active_time_dev_attr = __ATTR(gpu_active_time, 0444, gpu_active_time_dev_show, NULL);
static struct kobj_attribute gpu_active_time_kobj_attr = __ATTR(gpu_active_time, 0444, gpu_active_time_kobj_show, NULL);
static bool kgsl_nodes_ready;
static void kgsl_create(void)
{
	struct vm_dir dir;
	int ret;
	if (kgsl_nodes_ready)
		return;
	if (vm_dir_get(KGSL_DIR, &dir)) {
		pr_debug(DRV_NAME ": %s not present yet\n", KGSL_DIR);
		return;
	}
	kgsl_is_dev = dir.is_dev;
	if (dir.is_dev)
		ret = sysfs_create_file(dir.kobj, &gpu_active_time_dev_attr.attr);
	else
		ret = sysfs_create_file(dir.kobj, &gpu_active_time_kobj_attr.attr);
	if (ret) {
		pr_warn(DRV_NAME ": create gpu_active_time failed: %d\n", ret);
		kobject_put(dir.kobj);
		return;
	}
	kgsl_kobj = dir.kobj;
	kgsl_nodes_ready = true;
	pr_info(DRV_NAME ": gpu_active_time added to %s (%s attributes)\n",
		KGSL_DIR, dir.is_dev ? "device" : "kobject");
}
static void kgsl_remove(void)
{
	if (!kgsl_kobj)
		return;
	if (kgsl_is_dev)
		sysfs_remove_file(kgsl_kobj, &gpu_active_time_dev_attr.attr);
	else
		sysfs_remove_file(kgsl_kobj, &gpu_active_time_kobj_attr.attr);
	kobject_put(kgsl_kobj);
	kgsl_kobj = NULL;
	kgsl_nodes_ready = false;
}
static ssize_t pagecache_stat_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	char *mem;
	u64 cached = 0, buffers = 0, active_file = 0, inactive_file = 0;
	u64 dirty = 0, writeback = 0;
	ssize_t ret;
	mem = kmalloc(8192, GFP_KERNEL);
	if (!mem)
		return -ENOMEM;
	if (vm_read_file("/proc/meminfo", mem, 8192) <= 0) {
		kfree(mem);
		return sysfs_emit(buf,
			"cached=0 buffers=0 active_file=0 inactive_file=0 dirty=0 writeback=0\n");
	}
	if (!meminfo_field(mem, "Cached", &cached) ||
	    !meminfo_field(mem, "Buffers", &buffers) ||
	    !meminfo_field(mem, "Active(file)", &active_file) ||
	    !meminfo_field(mem, "Inactive(file)", &inactive_file) ||
	    !meminfo_field(mem, "Dirty", &dirty) ||
	    !meminfo_field(mem, "Writeback", &writeback))
		pr_debug(DRV_NAME ": partial /proc/meminfo parse\n");
	ret = sysfs_emit(buf,
			 "cached=%llu buffers=%llu active_file=%llu inactive_file=%llu dirty=%llu writeback=%llu\n",
			 cached, buffers, active_file, inactive_file, dirty,
			 writeback);
	kfree(mem);
	return ret;
}
static struct kobj_attribute pagecache_stat_attr = __ATTR(pagecache_stat, 0444, pagecache_stat_show, NULL);
static struct kobject *pagecache_kobj;
static struct kobject *hung_ctl_kobj;
static int hung_saved_timeout = HUNG_DEFAULT_TIMEOUT;

VM_STR_ATTR(hung_task_whitelist);
VM_STR_ATTR(hung_task_criticallist);
VM_STR_ATTR(hung_task_keyword_whitelist);
VM_STR_ATTR(hung_task_keyword_criticallist);

static ssize_t hung_task_enable_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	long long v = vm_read_ll(HUNG_TIMEOUT_PATH, 0);
	return sysfs_emit(buf, "%d\n", v != 0);
}
static ssize_t hung_task_enable_store(struct kobject *kobj, struct kobj_attribute *attr, const char *buf, size_t count)
{
	char tmp[16], out[16];
	long long cur;
	int v, ret;
	size_t n = min(count, sizeof(tmp) - 1);
	memcpy(tmp, buf, n);
	tmp[n] = '\0';
	if (kstrtoint(strim(tmp), 10, &v))
		return -EINVAL;
	cur = vm_read_ll(HUNG_TIMEOUT_PATH, 0);
	if (cur > 0)
		hung_saved_timeout = (int)cur;
	if (v == 0) {
		snprintf(out, sizeof(out), "0\n");
	} else if (cur != 0) {
		return count;
	} else {
		if (hung_saved_timeout <= 0)
			hung_saved_timeout = HUNG_DEFAULT_TIMEOUT;
		snprintf(out, sizeof(out), "%d\n", hung_saved_timeout);
	}
	ret = vm_write_file(HUNG_TIMEOUT_PATH, out, strlen(out));
	if (ret)
		pr_warn(DRV_NAME ": write %s failed: %d\n", HUNG_TIMEOUT_PATH,
			ret);
	return ret ? ret : count;
}
// nothing to see here
static struct kobj_attribute hung_task_enable_attr = __ATTR(hung_task_enable, 0664, hung_task_enable_show, hung_task_enable_store);
static struct kobj_attribute *hung_ctl_attrs[] = {
	&hung_task_enable_attr,
	&hung_task_whitelist.attr,
	&hung_task_criticallist.attr,
	&hung_task_keyword_whitelist.attr,
	&hung_task_keyword_criticallist.attr,
};
static struct kobject *soc_sleep_kobj;
static struct kobject *sys_sleep_kobj;
static struct kobject *rpmh_stats_kobj;
static ssize_t sleep_stats_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, SLEEP_STATS_UNAVAILABLE);
}
static struct kobj_attribute soc_sleep_stats_attr = __ATTR(stats, 0444, sleep_stats_show, NULL);
static struct kobj_attribute system_sleep_stats_attr = __ATTR(stats, 0444, sleep_stats_show, NULL);
static struct kobj_attribute rpmh_master_stats_attr = __ATTR(master_stats, 0444, sleep_stats_show, NULL);
static struct kobject *vforce_kobj;
VM_INT_ATTR(func_set);
VM_INT_ATTR(get_forcedata);
static struct kobj_attribute *vforce_attrs[] = {
	&func_set.attr,
	&get_forcedata.attr,
};
static struct delayed_work vm_retry_work;
static int vm_retry_left = VM_RETRY_MAX;
static void vm_retry_fn(struct work_struct *work)
{
	kgsl_create();
	if (!kgsl_nodes_ready && --vm_retry_left > 0)
		schedule_delayed_work(&vm_retry_work, msecs_to_jiffies(VM_RETRY_MS));
}
static int __init vivo_misc_init(void)
{
	struct kobject *kernel_dir, *power_dir;
	kgsl_create();
	INIT_DELAYED_WORK(&vm_retry_work, vm_retry_fn);
	kernel_dir = sysfs_kobject("kernel");
	if (!kernel_dir) {
		pr_warn(DRV_NAME ": /sys/kernel kobject not found\n");
	} else {
		pagecache_kobj = kobj_get_or_create("kernel/pagecache_stat", kernel_dir);
		if (!pagecache_kobj ||
		    sysfs_create_file(pagecache_kobj, &pagecache_stat_attr.attr))
			pr_warn(DRV_NAME ": /sys/kernel/pagecache_stat failed\n");
		hung_ctl_kobj = kobj_get_or_create("kernel/hung_ctl", kernel_dir);
		if (!hung_ctl_kobj ||
		    add_attrs(hung_ctl_kobj, hung_ctl_attrs, ARRAY_SIZE(hung_ctl_attrs))) {
			pr_warn(DRV_NAME ": /sys/kernel/hung_ctl failed\n");
		} else {
			hung_saved_timeout =
				(int)vm_read_ll(HUNG_TIMEOUT_PATH, 0);
			if (hung_saved_timeout <= 0)
				hung_saved_timeout = HUNG_DEFAULT_TIMEOUT;
		}
		kobject_put(kernel_dir);
	}
	if (kernel_dir) {
		struct kobject *thp = sysfs_kobject("kernel/mm/transparent_hugepage");
		if (!thp) {
			pr_warn(DRV_NAME ": THP dir not found\n");
		} else {
			thp_2m_kobj = kobject_create_and_add("hugepages-2048kB", thp);
			if (!thp_2m_kobj ||
			    sysfs_create_file(thp_2m_kobj, &thp_2m_enabled_attr.attr))
				pr_warn(DRV_NAME ": THP hugepages-2048kB failed\n");
		}
	}
	gpufreq_dir = proc_mkdir("gpufreq", NULL);
	if (gpufreq_dir) {
		gpu_active_entry = proc_create("gpu_active_time", 0444, gpufreq_dir, &gpu_active_proc_ops);
		gpu_freq_entry = proc_create("gpu_freq_array", 0444, gpufreq_dir, &gpu_freq_proc_ops);
	}
	power_dir = sysfs_kobject("power");
	if (!power_dir) {
		pr_warn(DRV_NAME ": /sys/power kobject not found\n");
	} else {
		soc_sleep_kobj = kobj_get_or_create("power/soc_sleep", power_dir);
		sys_sleep_kobj = kobj_get_or_create("power/system_sleep", power_dir);
		rpmh_stats_kobj = kobj_get_or_create("power/rpmh_stats", power_dir);
		kobject_put(power_dir);
		if (!soc_sleep_kobj ||
		    sysfs_create_file(soc_sleep_kobj, &soc_sleep_stats_attr.attr))
			pr_warn(DRV_NAME ": /sys/power/soc_sleep/stats failed\n");
		if (!sys_sleep_kobj ||
		    sysfs_create_file(sys_sleep_kobj,
				      &system_sleep_stats_attr.attr))
			pr_warn(DRV_NAME ": /sys/power/system_sleep/stats failed\n");
		if (!rpmh_stats_kobj ||
		    sysfs_create_file(rpmh_stats_kobj,
				      &rpmh_master_stats_attr.attr))
			pr_warn(DRV_NAME ": /sys/power/rpmh_stats/master_stats failed\n");
	}
	vforce_kobj = kobj_get_or_create("vforce", NULL);
	if (!vforce_kobj ||
	    add_attrs(vforce_kobj, vforce_attrs, ARRAY_SIZE(vforce_attrs)))
		pr_warn(DRV_NAME ": /sys/vforce failed\n");
	if (!kgsl_nodes_ready)
		schedule_delayed_work(&vm_retry_work, msecs_to_jiffies(VM_RETRY_MS));
	pr_info(DRV_NAME ": nodes ready (kgsl=%d), sleep-stats nodes inert\n", kgsl_nodes_ready);
	return 0;
}
static void __exit vivo_misc_exit(void)
{
	cancel_delayed_work_sync(&vm_retry_work);
	if (gpu_freq_entry) {
		proc_remove(gpu_freq_entry);
		gpu_freq_entry = NULL;
	}
	if (gpu_active_entry) {
		proc_remove(gpu_active_entry);
		gpu_active_entry = NULL;
	}
	if (gpufreq_dir) {
		proc_remove(gpufreq_dir);
		gpufreq_dir = NULL;
	}
	if (thp_2m_kobj) {
		sysfs_remove_file(thp_2m_kobj, &thp_2m_enabled_attr.attr);
		kobject_put(thp_2m_kobj);
		thp_2m_kobj = NULL;
	}
	kgsl_remove();
	if (vforce_kobj) {
		del_attrs(vforce_kobj, vforce_attrs, ARRAY_SIZE(vforce_attrs));
		kobject_put(vforce_kobj);
		vforce_kobj = NULL;
	}
	if (rpmh_stats_kobj) {
		sysfs_remove_file(rpmh_stats_kobj, &rpmh_master_stats_attr.attr);
		kobject_put(rpmh_stats_kobj);
		rpmh_stats_kobj = NULL;
	}
	if (sys_sleep_kobj) {
		sysfs_remove_file(sys_sleep_kobj, &system_sleep_stats_attr.attr);
		kobject_put(sys_sleep_kobj);
		sys_sleep_kobj = NULL;
	}
	if (soc_sleep_kobj) {
		sysfs_remove_file(soc_sleep_kobj, &soc_sleep_stats_attr.attr);
		kobject_put(soc_sleep_kobj);
		soc_sleep_kobj = NULL;
	}
	if (hung_ctl_kobj) {
		del_attrs(hung_ctl_kobj, hung_ctl_attrs,
			  ARRAY_SIZE(hung_ctl_attrs));
		kobject_put(hung_ctl_kobj);
		hung_ctl_kobj = NULL;
	}
	if (pagecache_kobj) {
		sysfs_remove_file(pagecache_kobj, &pagecache_stat_attr.attr);
		kobject_put(pagecache_kobj);
		pagecache_kobj = NULL;
	}
}
module_init(vivo_misc_init);
module_exit(vivo_misc_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OriginOS nodes for fuxi");
MODULE_AUTHOR("~jkoo");
// miside :O
