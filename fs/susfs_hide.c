// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in SUSFS: LKM-compatible runtime controls
 *
 *   /proc/susfs_hide_modules - hide kernel module names from /proc/modules,
 *                              /proc/kallsyms and (for app UIDs) /sys/module/<name>
 *   /proc/susfs_hide_mounts  - mount prefixes that count as "ours" when
 *                              hide_sus_mnts_for_non_su_procs is enabled
 *
 * The command / read format follows the susfs4ksu LKM fork (susfs_hide_syms.c,
 * sus_mount.c) so FinaSU and the LKM SUSFS manager can drive the built-in
 * implementation without changes.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/dcache.h>
#include <linux/namei.h>
#include <linux/mount.h>
#include <linux/limits.h>
#include <linux/atomic.h>
#include <linux/susfs.h>
#include <linux/susfs_def.h>

/* ------------------------------------------------------------------ */
/* /proc/susfs_hide_modules                                           */
/* ------------------------------------------------------------------ */

#define SUSFS_HIDE_MODULES_MAX 16
#define SUSFS_HIDE_MODULES_CMDLINE (SUSFS_HIDE_MODULES_MAX * (MODULE_NAME_LEN + 1) + 96)

static char susfs_hide_mods[SUSFS_HIDE_MODULES_MAX][MODULE_NAME_LEN];
static char susfs_hide_mods_applied[SUSFS_HIDE_MODULES_MAX][MODULE_NAME_LEN];
static int susfs_n_hide_mods;
static int susfs_n_hide_mods_applied;
static DEFINE_SPINLOCK(susfs_hide_mods_lock);
static DEFINE_MUTEX(susfs_hide_mods_cmd_lock);
static atomic_t susfs_hide_mod_proc_skipped = ATOMIC_INIT(0);
static atomic_t susfs_hide_mod_kallsyms_skipped = ATOMIC_INIT(0);
static atomic_t susfs_hide_mod_sysfs_added = ATOMIC_INIT(0);
static atomic_t susfs_hide_mod_sysfs_failed = ATOMIC_INIT(0);

bool susfs_hide_module_name_match(const char *name)
{
	unsigned long flags;
	bool hit = false;
	int i, n;

	if (!name || !name[0] || !READ_ONCE(susfs_n_hide_mods))
		return false;
	spin_lock_irqsave(&susfs_hide_mods_lock, flags);
	n = susfs_n_hide_mods;
	for (i = 0; i < n; i++) {
		if (!strcmp(susfs_hide_mods[i], name)) {
			hit = true;
			break;
		}
	}
	spin_unlock_irqrestore(&susfs_hide_mods_lock, flags);
	return hit;
}

void susfs_hide_module_proc_skipped(void)
{
	atomic_inc(&susfs_hide_mod_proc_skipped);
}

void susfs_hide_module_kallsyms_skipped(void)
{
	atomic_inc(&susfs_hide_mod_kallsyms_skipped);
}

static void susfs_hide_mods_sysfs_set(const char *name, bool hide)
{
	char path[MODULE_NAME_LEN + 16];
	struct path p;
	struct inode *inode;

	snprintf(path, sizeof(path), "/sys/module/%s", name);
	if (kern_path(path, LOOKUP_FOLLOW, &p)) {
		if (hide)
			atomic_inc(&susfs_hide_mod_sysfs_failed);
		return;
	}
	inode = d_backing_inode(p.dentry);
	if (inode && inode->i_mapping) {
		if (hide) {
			susfs_inode_set_flag(inode, AS_FLAGS_HIDE_MODULE);
			if (susfs_n_hide_mods_applied < SUSFS_HIDE_MODULES_MAX)
				strscpy(susfs_hide_mods_applied[susfs_n_hide_mods_applied++],
					name, MODULE_NAME_LEN);
			atomic_inc(&susfs_hide_mod_sysfs_added);
		} else {
			clear_bit(AS_FLAGS_HIDE_MODULE, &inode->i_mapping->flags);
		}
	} else if (hide) {
		atomic_inc(&susfs_hide_mod_sysfs_failed);
	}
	path_put(&p);
}

static void susfs_hide_mods_sync_sysfs(void)
{
	char (*names)[MODULE_NAME_LEN];
	unsigned long flags;
	int i, n;

	/* Drop rules from the previous list first. */
	for (i = 0; i < susfs_n_hide_mods_applied; i++)
		susfs_hide_mods_sysfs_set(susfs_hide_mods_applied[i], false);
	susfs_n_hide_mods_applied = 0;
	atomic_set(&susfs_hide_mod_sysfs_added, 0);
	atomic_set(&susfs_hide_mod_sysfs_failed, 0);

	names = kcalloc(SUSFS_HIDE_MODULES_MAX, MODULE_NAME_LEN, GFP_KERNEL);
	if (!names)
		return;
	spin_lock_irqsave(&susfs_hide_mods_lock, flags);
	n = susfs_n_hide_mods;
	for (i = 0; i < n; i++)
		memcpy(names[i], susfs_hide_mods[i], MODULE_NAME_LEN);
	spin_unlock_irqrestore(&susfs_hide_mods_lock, flags);

	for (i = 0; i < n; i++)
		susfs_hide_mods_sysfs_set(names[i], true);
	kfree(names);
}

static int susfs_hide_mods_parse(const char *val, char dst[][MODULE_NAME_LEN], int max)
{
	const char *p = val;
	int n = 0;

	while (*p) {
		const char *tok;
		int len;

		while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r')
			p++;
		if (!*p)
			break;
		tok = p;
		while (*p && *p != ' ' && *p != ',' && *p != '\t' && *p != '\n' && *p != '\r')
			p++;
		len = (int)(p - tok);
		if (len <= 0)
			continue;
		if (len >= MODULE_NAME_LEN)
			return -ENAMETOOLONG;
		if (n >= max)
			return -ENOSPC;
		memcpy(dst[n], tok, len);
		dst[n][len] = '\0';
		n++;
	}
	return n;
}

static void susfs_hide_mods_commit(char dst[][MODULE_NAME_LEN], int n)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&susfs_hide_mods_lock, flags);
	memset(susfs_hide_mods, 0, sizeof(susfs_hide_mods));
	for (i = 0; i < n && i < SUSFS_HIDE_MODULES_MAX; i++)
		memcpy(susfs_hide_mods[i], dst[i], MODULE_NAME_LEN);
	susfs_n_hide_mods = i;
	spin_unlock_irqrestore(&susfs_hide_mods_lock, flags);
	susfs_hide_mods_sync_sysfs();
}

static int susfs_hide_mods_command(const char *val)
{
	char *cmd, (*staged)[MODULE_NAME_LEN];
	const char *arg;
	int i, n, rc = 0;

	cmd = kstrdup(val, GFP_KERNEL);
	staged = kcalloc(SUSFS_HIDE_MODULES_MAX, MODULE_NAME_LEN, GFP_KERNEL);
	if (!cmd || !staged) {
		rc = -ENOMEM;
		goto out;
	}
	for (i = (int)strlen(cmd) - 1; i >= 0 && (cmd[i] == '\n' || cmd[i] == '\r' || cmd[i] == ' '); i--)
		cmd[i] = '\0';

	mutex_lock(&susfs_hide_mods_cmd_lock);

	if (!strcmp(cmd, "clear")) {
		susfs_hide_mods_commit(staged, 0);
		goto unlock;
	}

	if (!strncmp(cmd, "set ", 4)) {
		n = susfs_hide_mods_parse(cmd + 4, staged, SUSFS_HIDE_MODULES_MAX);
		if (n < 0) {
			rc = n;
			goto unlock;
		}
		susfs_hide_mods_commit(staged, n);
		goto unlock;
	}

	if (!strncmp(cmd, "add ", 4) || !strncmp(cmd, "del ", 4)) {
		bool adding = (cmd[0] == 'a');
		bool found = false;
		unsigned long flags;

		arg = cmd + 4;
		while (*arg == ' ')
			arg++;
		if (!*arg || strlen(arg) >= MODULE_NAME_LEN) {
			rc = -EINVAL;
			goto unlock;
		}

		spin_lock_irqsave(&susfs_hide_mods_lock, flags);
		n = susfs_n_hide_mods;
		if (n > SUSFS_HIDE_MODULES_MAX)
			n = SUSFS_HIDE_MODULES_MAX;
		for (i = 0; i < n; i++)
			memcpy(staged[i], susfs_hide_mods[i], MODULE_NAME_LEN);
		spin_unlock_irqrestore(&susfs_hide_mods_lock, flags);

		for (i = 0; i < n; i++) {
			if (strcmp(staged[i], arg))
				continue;
			found = true;
			if (adding)
				goto unlock;	/* already listed */
			memmove(&staged[i], &staged[i + 1],
				(size_t)(n - i - 1) * MODULE_NAME_LEN);
			n--;
			break;
		}
		if (adding) {
			if (found)
				goto unlock;
			if (n >= SUSFS_HIDE_MODULES_MAX) {
				rc = -ENOSPC;
				goto unlock;
			}
			strscpy(staged[n], arg, MODULE_NAME_LEN);
			n++;
		} else if (!found) {
			rc = -ENOENT;
			goto unlock;
		}
		susfs_hide_mods_commit(staged, n);
		goto unlock;
	}

	rc = -EINVAL;
unlock:
	mutex_unlock(&susfs_hide_mods_cmd_lock);
out:
	kfree(cmd);
	kfree(staged);
	return rc;
}

static void susfs_hide_mods_format(char *buf, size_t size)
{
	unsigned long flags;
	int n = 0, i;

	spin_lock_irqsave(&susfs_hide_mods_lock, flags);
	n += scnprintf(buf + n, size - n,
		"hide_modules: %d/%d name(s), /sys/module rules=%d (failed=%d), "
		"/proc/modules lines removed=%d, kallsyms lines removed=%d\n",
		susfs_n_hide_mods, SUSFS_HIDE_MODULES_MAX,
		atomic_read(&susfs_hide_mod_sysfs_added),
		atomic_read(&susfs_hide_mod_sysfs_failed),
		atomic_read(&susfs_hide_mod_proc_skipped),
		atomic_read(&susfs_hide_mod_kallsyms_skipped));
	n += scnprintf(buf + n, size - n, "names:");
	for (i = 0; i < susfs_n_hide_mods && n < (int)size - 80; i++)
		n += scnprintf(buf + n, size - n, " %s", susfs_hide_mods[i]);
	scnprintf(buf + n, size - n, "\n");
	spin_unlock_irqrestore(&susfs_hide_mods_lock, flags);
}

static int susfs_hide_modules_proc_show(struct seq_file *m, void *v)
{
	char buf[1024];

	susfs_hide_mods_format(buf, sizeof(buf));
	seq_puts(m, buf);
	return 0;
}

static int susfs_hide_modules_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, susfs_hide_modules_proc_show, NULL);
}

static ssize_t susfs_hide_modules_proc_write(struct file *file, const char __user *ubuf,
					     size_t len, loff_t *off)
{
	char *cmd;
	int rc;

	if (len == 0)
		return 0;
	if (len >= SUSFS_HIDE_MODULES_CMDLINE)
		return -EINVAL;
	cmd = memdup_user_nul(ubuf, len);
	if (IS_ERR(cmd))
		return PTR_ERR(cmd);
	rc = susfs_hide_mods_command(cmd);
	kfree(cmd);
	return rc ? rc : (ssize_t)len;
}

static const struct proc_ops susfs_hide_modules_proc_ops = {
	.proc_open	= susfs_hide_modules_proc_open,
	.proc_read	= seq_read,
	.proc_write	= susfs_hide_modules_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* ------------------------------------------------------------------ */
/* /proc/susfs_hide_mounts                                            */
/* ------------------------------------------------------------------ */

#define SUSFS_HIDE_MOUNTS_MAX 64
#define SUSFS_HIDE_MOUNT_PREFIX_LEN 128
#define SUSFS_HIDE_MOUNTS_CMDLINE (SUSFS_HIDE_MOUNTS_MAX * (SUSFS_HIDE_MOUNT_PREFIX_LEN + 2) + 32)

static char susfs_mount_prefixes[SUSFS_HIDE_MOUNTS_MAX][SUSFS_HIDE_MOUNT_PREFIX_LEN];
static int susfs_n_mount_prefixes;
static DEFINE_SPINLOCK(susfs_hide_mounts_lock);
static DEFINE_MUTEX(susfs_hide_mounts_cmd_lock);

static const char *const susfs_mount_prefix_defaults[] = {
	"/data/adb/",
	"/data/local/tmp/",
};

static bool susfs_mount_prefix_match(const char *s)
{
	unsigned long flags;
	bool hit = false;
	int i, n;

	if (!s || !s[0])
		return false;
	spin_lock_irqsave(&susfs_hide_mounts_lock, flags);
	n = susfs_n_mount_prefixes;
	for (i = 0; i < n; i++) {
		size_t len = strlen(susfs_mount_prefixes[i]);

		if (len && !strncmp(s, susfs_mount_prefixes[i], len)) {
			hit = true;
			break;
		}
	}
	spin_unlock_irqrestore(&susfs_hide_mounts_lock, flags);
	return hit;
}

/*
 * Called from the built-in SUSFS show_vfsmnt/show_mountinfo/show_vfsstat when
 * hide_sus_mnts_for_non_su_procs is active and the reader is a non-su process.
 * Mounts created by KSU already carry mnt_id >= DEFAULT_KSU_MNT_ID; the prefix
 * table additionally hides mounts whose source or mountpoint starts with a
 * configured prefix (containers under /data/adb, /data/local/tmp, ...).
 */
bool susfs_mount_hidden_by_prefix(const char *devname, const struct vfsmount *mnt)
{
	struct path p;
	char *buf, *path;
	bool hidden = false;

	if (!READ_ONCE(susfs_n_mount_prefixes))
		return false;
	if (devname && susfs_mount_prefix_match(devname))
		return true;
	if (!mnt || !mnt->mnt_root)
		return false;
	buf = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!buf)
		return false;
	p.dentry = mnt->mnt_root;
	p.mnt = (struct vfsmount *)mnt;
	path = d_path(&p, buf, PATH_MAX);
	if (!IS_ERR(path) && path && susfs_mount_prefix_match(path))
		hidden = true;
	kfree(buf);
	return hidden;
}

static int susfs_mount_prefixes_parse(const char *val,
				      char dst[][SUSFS_HIDE_MOUNT_PREFIX_LEN], int max)
{
	const char *p = val;
	int n = 0;

	while (*p) {
		const char *tok;
		int len;

		while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r')
			p++;
		if (!*p)
			break;
		tok = p;
		while (*p && *p != ' ' && *p != ',' && *p != '\t' && *p != '\n' && *p != '\r')
			p++;
		len = (int)(p - tok);
		if (len <= 0)
			continue;
		if (len >= SUSFS_HIDE_MOUNT_PREFIX_LEN)
			return -ENAMETOOLONG;
		if (n >= max)
			return -ENOSPC;
		memcpy(dst[n], tok, len);
		dst[n][len] = '\0';
		n++;
	}
	return n;
}

static void susfs_mount_prefixes_commit(char dst[][SUSFS_HIDE_MOUNT_PREFIX_LEN], int n)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&susfs_hide_mounts_lock, flags);
	memset(susfs_mount_prefixes, 0, sizeof(susfs_mount_prefixes));
	for (i = 0; i < n && i < SUSFS_HIDE_MOUNTS_MAX; i++)
		memcpy(susfs_mount_prefixes[i], dst[i], SUSFS_HIDE_MOUNT_PREFIX_LEN);
	susfs_n_mount_prefixes = i;
	spin_unlock_irqrestore(&susfs_hide_mounts_lock, flags);
}

static void susfs_mount_prefixes_commit_defaults(void)
{
	char (*staged)[SUSFS_HIDE_MOUNT_PREFIX_LEN];
	int i, n = ARRAY_SIZE(susfs_mount_prefix_defaults);

	staged = kcalloc(SUSFS_HIDE_MOUNTS_MAX, SUSFS_HIDE_MOUNT_PREFIX_LEN, GFP_KERNEL);
	if (!staged)
		return;
	for (i = 0; i < n; i++)
		strscpy(staged[i], susfs_mount_prefix_defaults[i], SUSFS_HIDE_MOUNT_PREFIX_LEN);
	susfs_mount_prefixes_commit(staged, n);
	kfree(staged);
}

static int susfs_mount_prefixes_command(const char *val)
{
	char *cmd, (*staged)[SUSFS_HIDE_MOUNT_PREFIX_LEN];
	const char *arg;
	int i, n, rc = 0;

	cmd = kstrdup(val, GFP_KERNEL);
	staged = kcalloc(SUSFS_HIDE_MOUNTS_MAX, SUSFS_HIDE_MOUNT_PREFIX_LEN, GFP_KERNEL);
	if (!cmd || !staged) {
		rc = -ENOMEM;
		goto out;
	}
	for (i = (int)strlen(cmd) - 1; i >= 0 && (cmd[i] == '\n' || cmd[i] == '\r' || cmd[i] == ' '); i--)
		cmd[i] = '\0';

	mutex_lock(&susfs_hide_mounts_cmd_lock);

	if (!strcmp(cmd, "reset")) {
		susfs_mount_prefixes_commit_defaults();
		goto unlock;
	}
	if (!strcmp(cmd, "clear")) {
		susfs_mount_prefixes_commit(staged, 0);
		goto unlock;
	}
	if (!strncmp(cmd, "set ", 4)) {
		n = susfs_mount_prefixes_parse(cmd + 4, staged, SUSFS_HIDE_MOUNTS_MAX);
		if (n < 0) {
			rc = n;
			goto unlock;
		}
		susfs_mount_prefixes_commit(staged, n);
		goto unlock;
	}
	if (!strncmp(cmd, "add ", 4) || !strncmp(cmd, "del ", 4)) {
		bool adding = (cmd[0] == 'a');
		bool found = false;
		unsigned long flags;

		arg = cmd + 4;
		while (*arg == ' ')
			arg++;
		if (!*arg || strlen(arg) >= SUSFS_HIDE_MOUNT_PREFIX_LEN) {
			rc = -EINVAL;
			goto unlock;
		}
		spin_lock_irqsave(&susfs_hide_mounts_lock, flags);
		n = susfs_n_mount_prefixes;
		if (n > SUSFS_HIDE_MOUNTS_MAX)
			n = SUSFS_HIDE_MOUNTS_MAX;
		for (i = 0; i < n; i++)
			memcpy(staged[i], susfs_mount_prefixes[i], SUSFS_HIDE_MOUNT_PREFIX_LEN);
		spin_unlock_irqrestore(&susfs_hide_mounts_lock, flags);

		for (i = 0; i < n; i++) {
			if (strcmp(staged[i], arg))
				continue;
			found = true;
			if (adding)
				goto unlock;
			memmove(&staged[i], &staged[i + 1],
				(size_t)(n - i - 1) * SUSFS_HIDE_MOUNT_PREFIX_LEN);
			n--;
			break;
		}
		if (adding) {
			if (found)
				goto unlock;
			if (n >= SUSFS_HIDE_MOUNTS_MAX) {
				rc = -ENOSPC;
				goto unlock;
			}
			strscpy(staged[n], arg, SUSFS_HIDE_MOUNT_PREFIX_LEN);
			n++;
		} else if (!found) {
			rc = -ENOENT;
			goto unlock;
		}
		susfs_mount_prefixes_commit(staged, n);
		goto unlock;
	}
	rc = -EINVAL;
unlock:
	mutex_unlock(&susfs_hide_mounts_cmd_lock);
out:
	kfree(cmd);
	kfree(staged);
	return rc;
}

static void susfs_mount_prefixes_format(char *buf, size_t size)
{
	unsigned long flags;
	int n = 0, i;

	spin_lock_irqsave(&susfs_hide_mounts_lock, flags);
	n += scnprintf(buf + n, size - n,
		"mount prefixes: %d/%d, rescans=0, recorded=0, hidden_by_identity=0, learned_ids=0\n",
		susfs_n_mount_prefixes, SUSFS_HIDE_MOUNTS_MAX);
	n += scnprintf(buf + n, size - n, "prefixes:");
	for (i = 0; i < susfs_n_mount_prefixes && n < (int)size - (SUSFS_HIDE_MOUNT_PREFIX_LEN + 8); i++)
		n += scnprintf(buf + n, size - n, " %s", susfs_mount_prefixes[i]);
	scnprintf(buf + n, size - n, "\n");
	spin_unlock_irqrestore(&susfs_hide_mounts_lock, flags);
}

static int susfs_hide_mounts_proc_show(struct seq_file *m, void *v)
{
	char *buf = kzalloc(SUSFS_HIDE_MOUNTS_CMDLINE, GFP_KERNEL);

	if (!buf)
		return -ENOMEM;
	susfs_mount_prefixes_format(buf, SUSFS_HIDE_MOUNTS_CMDLINE);
	seq_puts(m, buf);
	kfree(buf);
	return 0;
}

static int susfs_hide_mounts_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, susfs_hide_mounts_proc_show, NULL);
}

static ssize_t susfs_hide_mounts_proc_write(struct file *file, const char __user *ubuf,
					    size_t len, loff_t *off)
{
	char *cmd;
	int rc;

	if (len == 0)
		return 0;
	if (len >= SUSFS_HIDE_MOUNTS_CMDLINE)
		return -EINVAL;
	cmd = memdup_user_nul(ubuf, len);
	if (IS_ERR(cmd))
		return PTR_ERR(cmd);
	rc = susfs_mount_prefixes_command(cmd);
	kfree(cmd);
	return rc ? rc : (ssize_t)len;
}

static const struct proc_ops susfs_hide_mounts_proc_ops = {
	.proc_open	= susfs_hide_mounts_proc_open,
	.proc_read	= seq_read,
	.proc_write	= susfs_hide_mounts_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

void susfs_hide_init(void)
{
	struct proc_dir_entry *e;

	susfs_mount_prefixes_commit_defaults();

	e = proc_create("susfs_hide_modules", 0644, NULL, &susfs_hide_modules_proc_ops);
	if (!e)
		pr_warn("susfs: failed to create /proc/susfs_hide_modules\n");
	e = proc_create("susfs_hide_mounts", 0644, NULL, &susfs_hide_mounts_proc_ops);
	if (!e)
		pr_warn("susfs: failed to create /proc/susfs_hide_mounts\n");
}
