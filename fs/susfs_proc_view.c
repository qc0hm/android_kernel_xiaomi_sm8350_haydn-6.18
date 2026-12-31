// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SUSFS /proc view spoofing (proc_view) and compatibility
 * parameters under /sys/module/susfs_guard_lkm/parameters so userspace
 * SUSFS managers that expect the fork LKM interface can drive it.
 */
#include <linux/moduleparam.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/utsname.h>
#include <linux/susfs.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "susfs_guard_lkm."

#ifdef CONFIG_KSU_SUSFS_SPOOF_UNAME
#define SUSFS_PV_MAX (__NEW_UTS_LEN + 1)

static int susfs_pv_enabled;
static char susfs_pv_release[SUSFS_PV_MAX];
static char susfs_pv_version[SUSFS_PV_MAX];
static DEFINE_MUTEX(susfs_pv_lock);

static int susfs_pv_str_set(const char *val, const struct kernel_param *kp)
{
	char *dst = kp->arg;
	size_t len;

	if (!val)
		return -EINVAL;
	len = strnlen(val, SUSFS_PV_MAX);
	if (len >= SUSFS_PV_MAX)
		return -EINVAL;

	while (len > 0 && (val[len - 1] == '\n' || val[len - 1] == '\r' ||
			   val[len - 1] == ' ' || val[len - 1] == '\t'))
		len--;

	mutex_lock(&susfs_pv_lock);
	if (len == 0) {
		dst[0] = '\0';
	} else {
		memcpy(dst, val, len);
		dst[len] = '\0';
	}
	mutex_unlock(&susfs_pv_lock);
	return 0;
}

static int susfs_pv_str_get(char *buf, const struct kernel_param *kp)
{
	const char *src = kp->arg;
	int ret;

	mutex_lock(&susfs_pv_lock);
	ret = scnprintf(buf, 128, "%s\n", src);
	mutex_unlock(&susfs_pv_lock);
	return ret;
}

static const struct kernel_param_ops susfs_pv_str_ops = {
	.set = susfs_pv_str_set,
	.get = susfs_pv_str_get,
};

module_param_cb(proc_view_release, &susfs_pv_str_ops, susfs_pv_release, 0644);
module_param_cb(proc_view_version, &susfs_pv_str_ops, susfs_pv_version, 0644);

static int susfs_pv_set(const char *val, const struct kernel_param *kp)
{
	int v, ret;

	ret = kstrtoint(val, 0, &v);
	if (ret)
		return ret;
	if (v != 0 && v != 1)
		return -EINVAL;
	WRITE_ONCE(susfs_pv_enabled, v);
	return 0;
}

static int susfs_pv_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, 128, "%d\n", READ_ONCE(susfs_pv_enabled));
}

static const struct kernel_param_ops susfs_pv_ops = {
	.set = susfs_pv_set,
	.get = susfs_pv_get,
};

module_param_cb(proc_view, &susfs_pv_ops, NULL, 0644);

static int susfs_pv_status_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, 128, "enabled=%d version=1 osrelease=1 version_signature=0\n",
			 READ_ONCE(susfs_pv_enabled));
}

static const struct kernel_param_ops susfs_pv_status_ops = {
	.get = susfs_pv_status_get,
};

module_param_cb(proc_view_status, &susfs_pv_status_ops, NULL, 0444);

bool susfs_proc_view_active(void)
{
	return READ_ONCE(susfs_pv_enabled) != 0;
}

void susfs_proc_view_get_release(char *dst, size_t len)
{
	mutex_lock(&susfs_pv_lock);
	if (susfs_pv_release[0])
		strscpy(dst, susfs_pv_release, len);
	else
		strscpy(dst, utsname()->release, len);
	mutex_unlock(&susfs_pv_lock);
}

void susfs_proc_view_get_version(char *dst, size_t len)
{
	mutex_lock(&susfs_pv_lock);
	if (susfs_pv_version[0])
		strscpy(dst, susfs_pv_version, len);
	else
		strscpy(dst, utsname()->version, len);
	mutex_unlock(&susfs_pv_lock);
}
#endif /* CONFIG_KSU_SUSFS_SPOOF_UNAME */
