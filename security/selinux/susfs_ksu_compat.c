// SPDX-License-Identifier: GPL-2.0
/*
 * KernelSU/SUSFS compatibility helpers for haydn 6.18.
 *
 * SUSFS v2.4.0 was ported from the HoshinoNeko (MiYume) 5.4 kernel.  Its
 * hooks expect a few symbols that KernelSU normally provides when built
 * in-tree (BakaSU): susfs_is_current_ksu_domain(), setup_selinux(),
 * ksu_cred, susfs_ksu_sid and susfs_priv_app_sid.  haydn uses
 * SukiSU-Nova as an external kernelsu.ko, so those symbols are not in
 * vmlinux.  This file provides equivalent helpers using the in-tree
 * SELinux credential blob, plus the SUSFS reboot(2) command dispatcher
 * that SukiSU-Nova's ksud speaks.
 *
 * Fixes applied to the original bridge:
 *  - setresuid marking runs only after commit_creds() succeeds, only for
 *    real app uids (>= 10000) that KernelSU would umount modules for, and
 *    never marks system uids (< 10000) or ksu-domain processes.
 *  - cached SELinux SIDs are refreshed whenever a policy is loaded.
 *  - reboot(2) SUSFS commands terminate the syscall directly; unknown or
 *    disabled commands write ERR_CMD_NOT_SUPPORTED (126) into payload->err
 *    so ksud reports failure instead of a fake success.
 */
#include <linux/compiler.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kallsyms.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/susfs.h>
#include <linux/susfs_def.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>

#include "objsec.h"

#define SUSFS_KSU_DOMAIN "u:r:ksu:s0"
#define SUSFS_PRIV_APP_DOMAIN "u:r:priv_app:s0:c512,c768"
#define SUSFS_ERR_CMD_NOT_SUPPORTED 126

extern struct work_struct susfs_extra_works;
extern void susfs_start_sdcard_monitor_fn(void);

u32 susfs_ksu_sid;
u32 susfs_priv_app_sid;
struct cred *ksu_cred;

static u32 susfs_cached_su_sid;

void setup_selinux(const char *domain, struct cred *cred);

static u32 susfs_sid_for_context(const char *ctx)
{
	u32 sid = 0;

	if (!ctx)
		return 0;
	if (security_secctx_to_secid(ctx, strlen(ctx), &sid))
		return 0;
	return sid;
}

static void susfs_cache_sids(void)
{
	u32 sid;

	sid = susfs_sid_for_context(SUSFS_KSU_DOMAIN);
	if (sid) {
		susfs_cached_su_sid = sid;
		susfs_ksu_sid = sid;
	}
	sid = susfs_sid_for_context(SUSFS_PRIV_APP_DOMAIN);
	if (sid)
		susfs_priv_app_sid = sid;
}

/*
 * Called after the SELinux policy has been reloaded (sel_write_load()).
 * A policy reload can renumber SIDs, so cached values must be resolved
 * again instead of being kept forever.
 */
void susfs_ksu_refresh_sids(void)
{
	u32 sid;

	sid = susfs_sid_for_context(SUSFS_KSU_DOMAIN);
	if (sid) {
		susfs_cached_su_sid = sid;
		susfs_ksu_sid = sid;
	} else {
		susfs_cached_su_sid = 0;
		susfs_ksu_sid = 0;
	}
	sid = susfs_sid_for_context(SUSFS_PRIV_APP_DOMAIN);
	if (sid)
		susfs_priv_app_sid = sid;
	else
		susfs_priv_app_sid = 0;
	if (ksu_cred && susfs_cached_su_sid)
		setup_selinux(SUSFS_KSU_DOMAIN, ksu_cred);
}

bool susfs_is_current_ksu_domain(void)
{
	const struct cred *cred = current_cred();
	struct cred_security_struct *tsec;
	u32 sid;

	/*
	 * This helper is called from atomic contexts (e.g. get_anon_bdev()
	 * under sb_lock).  Never resolve security contexts here: only compare
	 * against the SID cached by susfs_compat_late_work_fn() in process
	 * context.  Until the policy is loaded and cached, return false.
	 */
	if (!susfs_cached_su_sid || !cred->security)
		return false;
	tsec = selinux_cred(cred);
	if (!tsec)
		return false;
	sid = tsec->sid;
	return sid == susfs_cached_su_sid;
}

void setup_selinux(const char *domain, struct cred *cred)
{
	struct cred_security_struct *tsec;
	u32 sid;
	int err;

	if (!cred || !domain || !cred->security)
		return;
	tsec = selinux_cred(cred);
	if (!tsec)
		return;
	err = security_secctx_to_secid(domain, strlen(domain), &sid);
	if (err)
		return;
	if (!strcmp(domain, SUSFS_KSU_DOMAIN)) {
		susfs_cached_su_sid = sid;
		susfs_ksu_sid = sid;
	}
	tsec->sid = sid;
	tsec->create_sid = 0;
	tsec->keycreate_sid = 0;
	tsec->sockcreate_sid = 0;
}

/*
 * KernelSU's ksu_uid_should_umount() lives in kernelsu.ko (LKM).  Resolve
 * it lazily through kallsyms (which also walks module symbols) so built-in
 * SUSFS follows KernelSU's umount policy: su-granted apps and the manager
 * are not marked, while ordinary apps are.  If kernelsu.ko is not loaded
 * yet, fall back to the uid >= 10000 rule.
 */
static bool (*susfs_ksu_uid_should_umount_fn)(uid_t uid);

static bool __nocfi noinline susfs_call_ksu_uid_should_umount(uid_t uid)
{
	return susfs_ksu_uid_should_umount_fn(uid);
}

static bool susfs_ksu_uid_should_umount(uid_t uid)
{
	unsigned long addr;

	if (unlikely(!READ_ONCE(susfs_ksu_uid_should_umount_fn))) {
		addr = kallsyms_lookup_name("ksu_uid_should_umount");
		if (!addr)
			return true;
		WRITE_ONCE(susfs_ksu_uid_should_umount_fn,
			   (bool (*)(uid_t))addr);
	}
	return susfs_call_ksu_uid_should_umount(uid);
}

/*
 * Mirror of BakaSU's ksu_handle_setresuid() SUSFS part.  Called from
 * __sys_setresuid() after commit_creds() succeeded, so current_uid() is
 * the new uid.
 *
 * Only real app processes (uid >= 10000) that KernelSU would umount
 * modules for are marked umounted/no_su.  System uids (< 10000) and
 * ksu-domain processes are never marked; stale flags are cleared.
 */
void susfs_handle_setresuid(uid_t ruid, uid_t euid, uid_t suid)
{
	uid_t uid = current_uid().val;

	(void)ruid;
	(void)euid;
	(void)suid;

	/* process context: safe place to resolve the ksu SID after policy load */
	if (!susfs_cached_su_sid)
		susfs_cache_sids();

	if (uid < 10000 || susfs_is_current_ksu_domain() ||
	    !susfs_ksu_uid_should_umount(uid)) {
		susfs_clear_current_proc_no_su();
		susfs_clear_current_proc_umounted();
		susfs_clear_current_proc_umounted_for_zygote_next();
		return;
	}

	susfs_set_current_proc_no_su();
	susfs_set_current_proc_umounted();
	if (!work_pending(&susfs_extra_works))
		schedule_work(&susfs_extra_works);
}

static void susfs_compat_late_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(susfs_compat_late_work, susfs_compat_late_work_fn);

static void susfs_compat_late_work_fn(struct work_struct *work)
{
	static int tries;

	if (!susfs_cached_su_sid)
		susfs_cache_sids();
	if (!susfs_cached_su_sid) {
		if (++tries < 120)
			schedule_delayed_work(&susfs_compat_late_work, msecs_to_jiffies(2000));
		return;
	}

	if (ksu_cred)
		setup_selinux(SUSFS_KSU_DOMAIN, ksu_cred);
	susfs_start_sdcard_monitor_fn();
}

static int __init susfs_compat_init(void)
{
	pr_info("susfs: haydn 6.18 compat init\n");
	ksu_cred = prepare_creds();
	susfs_init();
	schedule_delayed_work(&susfs_compat_late_work, msecs_to_jiffies(2000));
	return 0;
}
late_initcall(susfs_compat_init);

/*
 * SUSFS reboot(2) command dispatcher.  SukiSU-Nova's ksud sends
 * reboot(0xDEADBEEF, 0xFAFAFAFA, cmd, payload) directly to the kernel;
 * without BakaSU's supercall hook we decode it here.
 */
static int susfs_cmd_err_offset(unsigned int cmd, size_t *off)
{
	switch (cmd) {
#ifdef CONFIG_KSU_SUSFS_SUS_PATH
	case CMD_SUSFS_ADD_SUS_PATH:
	case CMD_SUSFS_ADD_SUS_PATH_LOOP:
		*off = offsetof(struct st_susfs_sus_path, err);
		return 0;
	case CMD_SUSFS_SET_SUS_PATH_UID_FILTER:
		*off = offsetof(struct st_susfs_sus_path_uid_filter, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SUS_MOUNT
	case CMD_SUSFS_HIDE_SUS_MNTS_FOR_NON_SU_PROCS:
		*off = offsetof(struct st_susfs_hide_sus_mnts_for_non_su_procs, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SUS_KSTAT
	case CMD_SUSFS_ADD_SUS_KSTAT:
	case CMD_SUSFS_ADD_SUS_KSTAT_STATICALLY:
	case CMD_SUSFS_UPDATE_SUS_KSTAT:
		*off = offsetof(struct st_susfs_sus_kstat, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SPOOF_UNAME
	case CMD_SUSFS_SET_UNAME:
		*off = offsetof(struct st_susfs_uname, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_ENABLE_LOG
	case CMD_SUSFS_ENABLE_LOG:
		*off = offsetof(struct st_susfs_log, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG
	case CMD_SUSFS_SET_CMDLINE_OR_BOOTCONFIG:
		*off = offsetof(struct st_susfs_spoof_cmdline_or_bootconfig, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_OPEN_REDIRECT
	case CMD_SUSFS_ADD_OPEN_REDIRECT:
		*off = offsetof(struct st_susfs_open_redirect, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SUS_MAP
	case CMD_SUSFS_ADD_SUS_MAP:
		*off = offsetof(struct st_susfs_sus_map, err);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_PRIORITY_UID_FILTER
	case CMD_SUSFS_SET_PRIORITY_UID_FILTER:
		*off = offsetof(struct st_susfs_priority_uid_filter, err);
		return 0;
#endif
	case CMD_SUSFS_ENABLE_AVC_LOG_SPOOFING:
		*off = offsetof(struct st_susfs_avc_log_spoofing, err);
		return 0;
	case CMD_SUSFS_SHOW_ENABLED_FEATURES:
		*off = offsetof(struct st_susfs_enabled_features, err);
		return 0;
	case CMD_SUSFS_SHOW_VARIANT:
		*off = offsetof(struct st_susfs_variant, err);
		return 0;
	case CMD_SUSFS_SHOW_VERSION:
		*off = offsetof(struct st_susfs_version, err);
		return 0;
	default:
		return -ENOTTY;
	}
}

static int susfs_handle_cmd(unsigned int cmd, void __user **arg)
{
	switch (cmd) {
#ifdef CONFIG_KSU_SUSFS_SUS_PATH
	case CMD_SUSFS_ADD_SUS_PATH:
		susfs_add_sus_path(arg);
		return 0;
	case CMD_SUSFS_ADD_SUS_PATH_LOOP:
		susfs_add_sus_path_loop(arg);
		return 0;
	case CMD_SUSFS_SET_SUS_PATH_UID_FILTER:
		susfs_set_sus_path_uid_filter(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SUS_MOUNT
	case CMD_SUSFS_HIDE_SUS_MNTS_FOR_NON_SU_PROCS:
		susfs_set_hide_sus_mnts_for_non_su_procs(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SUS_KSTAT
	case CMD_SUSFS_ADD_SUS_KSTAT:
	case CMD_SUSFS_ADD_SUS_KSTAT_STATICALLY:
		susfs_add_sus_kstat(arg);
		return 0;
	case CMD_SUSFS_UPDATE_SUS_KSTAT:
		susfs_update_sus_kstat(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SPOOF_UNAME
	case CMD_SUSFS_SET_UNAME:
		susfs_set_uname(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_ENABLE_LOG
	case CMD_SUSFS_ENABLE_LOG:
		susfs_enable_log(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG
	case CMD_SUSFS_SET_CMDLINE_OR_BOOTCONFIG:
		susfs_set_cmdline_or_bootconfig(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_OPEN_REDIRECT
	case CMD_SUSFS_ADD_OPEN_REDIRECT:
		susfs_add_open_redirect(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_SUS_MAP
	case CMD_SUSFS_ADD_SUS_MAP:
		susfs_add_sus_map(arg);
		return 0;
#endif
#ifdef CONFIG_KSU_SUSFS_PRIORITY_UID_FILTER
	case CMD_SUSFS_SET_PRIORITY_UID_FILTER:
		susfs_set_priority_uid_filter(arg);
		return 0;
#endif
	case CMD_SUSFS_ENABLE_AVC_LOG_SPOOFING:
		susfs_set_avc_log_spoofing(arg);
		return 0;
	case CMD_SUSFS_SHOW_ENABLED_FEATURES:
		susfs_get_enabled_features(arg);
		return 0;
	case CMD_SUSFS_SHOW_VARIANT:
		susfs_show_variant(arg);
		return 0;
	case CMD_SUSFS_SHOW_VERSION:
		susfs_show_version(arg);
		return 0;
	default: {
		size_t off;
		int err = SUSFS_ERR_CMD_NOT_SUPPORTED;

		if (susfs_cmd_err_offset(cmd, &off))
			return -ENOTTY;
		if (!arg || !*arg)
			return -EINVAL;
		if (copy_to_user((char __user *)(*arg) + off, &err,
				 sizeof(err)))
			return -EFAULT;
		return 0;
	}
	}
}

int susfs_handle_sys_reboot(int magic1, int magic2, unsigned int cmd,
			    void __user **arg)
{
	if (magic1 != 0xDEADBEEF || magic2 != 0xFAFAFAFA)
		return -EINVAL;
	if (current_uid().val != 0)
		return -EPERM;
	return susfs_handle_cmd(cmd, arg);
}
