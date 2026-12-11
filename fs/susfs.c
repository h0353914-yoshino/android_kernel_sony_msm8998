// SPDX-License-Identifier: GPL-2.0-only
/*
 * 使用 simonpunk/susfs4ksu kernel-4.19 的 v1.5.5 使用者空間 ABI。
 * 檔案規則依 superblock 與 inode 編號配對，避免跨檔案系統誤判。
 */
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/mm.h>
#include <linux/namei.h>
#include <linux/nsproxy.h>
#include <linux/sched/task.h>
#include <linux/seq_file.h>
#include <linux/utsname.h>
#include <linux/slab.h>
#include <linux/susfs.h>
#include <linux/uaccess.h>
#include "../drivers/kernelsu/policy/allowlist.h"
#include "../drivers/kernelsu/feature/kernel_umount.h"
#include "internal.h"
#include "pnode.h"

#define SUSFS_ADD_PATH			0x55550
#define SUSFS_ADD_MOUNT			0x55560
#define SUSFS_ADD_KSTAT			0x55570
#define SUSFS_UPDATE_KSTAT		0x55571
#define SUSFS_ADD_KSTAT_STATIC		0x55572
#define SUSFS_ADD_TRY_UMOUNT		0x55580
#define SUSFS_SET_UNAME			0x55590
#define SUSFS_ENABLE_LOG		0x555a0
#define SUSFS_SET_CMDLINE		0x555b0
#define SUSFS_ADD_OPEN_REDIRECT		0x555c0
#define SUSFS_RUN_TRY_UMOUNT		0x555d0
#define SUSFS_CMDLINE_LEN		4096
#define SUSFS_SHOW_VERSION		0x555e1
#define SUSFS_SHOW_FEATURES		0x555e2
#define SUSFS_ADD_MAP			0x60020
#define SUSFS_SHOW_VARIANT		0x555e3

struct susfs_path_arg {
	unsigned long ino;
	char path[SUSFS_PATH_LEN];
};

struct susfs_mount_arg {
	char path[SUSFS_PATH_LEN];
	unsigned long dev;
};

struct susfs_kstat_arg {
	bool is_static;
	unsigned long ino;
	char path[SUSFS_PATH_LEN];
	unsigned long fake_ino;
	unsigned long dev;
	unsigned int nlink;
	long long size;
	long atime_sec, mtime_sec, ctime_sec;
	long atime_nsec, mtime_nsec, ctime_nsec;
	unsigned long blksize;
	unsigned long long blocks;
};

struct susfs_rule {
	struct hlist_node node;
	const struct super_block *sb;
	unsigned long ino;
	bool hide;
	struct susfs_kstat_arg kstat;
};

struct susfs_uname_arg {
	char release[__NEW_UTS_LEN + 1];
	char version[__NEW_UTS_LEN + 1];
};

struct susfs_umount_arg {
	char path[SUSFS_PATH_LEN];
	int mode;
};

struct susfs_redirect_arg {
	unsigned long ino;
	char source[SUSFS_PATH_LEN];
	char target[SUSFS_PATH_LEN];
};

struct susfs_redirect {
	struct hlist_node node;
	const struct super_block *sb;
	unsigned long ino;
	char target[SUSFS_PATH_LEN];
};

struct susfs_map {
	struct hlist_node node;
	const struct super_block *sb;
	unsigned long ino;
};

static DEFINE_HASHTABLE(susfs_rules, 8);
static DEFINE_HASHTABLE(susfs_maps, 8);
static DEFINE_HASHTABLE(susfs_redirects, 8);
static DEFINE_MUTEX(susfs_view_lock);
static struct susfs_uname_arg susfs_uname;
static char *susfs_cmdline;
static bool susfs_logging;
static bool susfs_has_redirects;
static bool susfs_has_maps;

bool is_ksu_domain(void);
static DEFINE_SPINLOCK(susfs_lock);
static bool susfs_has_rules;

bool susfs_filter_current(void)
{
	uid_t uid = __kuid_val(current_uid());

	return is_isolated_process(uid) ||
	       (is_appuid(uid) && ksu_uid_should_umount(uid));
}
EXPORT_SYMBOL_GPL(susfs_filter_current);

bool susfs_hidden_ino(const struct super_block *sb, u64 ino)
{
	struct susfs_rule *rule;
	bool hidden = false;

	if (!READ_ONCE(susfs_has_rules))
		return false;

	spin_lock(&susfs_lock);
	hash_for_each_possible(susfs_rules, rule, node, ino) {
		if (rule->hide && rule->sb == sb && rule->ino == ino) {
			hidden = true;
			break;
		}
	}
	spin_unlock(&susfs_lock);

	return hidden && susfs_filter_current();
}

void susfs_spoof_stat(const struct inode *inode, struct kstat *stat)
{
	struct susfs_rule *rule;

	if (!READ_ONCE(susfs_has_rules) || !susfs_filter_current())
		return;

	spin_lock(&susfs_lock);
	hash_for_each_possible(susfs_rules, rule, node, inode->i_ino) {
		const struct susfs_kstat_arg *data = &rule->kstat;

		if (rule->hide || rule->sb != inode->i_sb ||
		    rule->ino != inode->i_ino)
			continue;

		stat->dev = huge_decode_dev(data->dev);
		stat->ino = data->fake_ino;
		stat->nlink = data->nlink;
		stat->size = data->size;
		stat->atime = (struct timespec64){ data->atime_sec, data->atime_nsec };
		stat->mtime = (struct timespec64){ data->mtime_sec, data->mtime_nsec };
		stat->ctime = (struct timespec64){ data->ctime_sec, data->ctime_nsec };
		stat->blksize = data->blksize;
		stat->blocks = data->blocks;
		break;
	}
	spin_unlock(&susfs_lock);
}

void susfs_forget_inode(const struct inode *inode)
{
	struct susfs_rule *rule;
	struct hlist_node *tmp;
	struct susfs_redirect *redirect;
	struct susfs_map *map;

	if (!READ_ONCE(susfs_has_rules) && !READ_ONCE(susfs_has_redirects) &&
	    !READ_ONCE(susfs_has_maps))
		return;

	spin_lock(&susfs_lock);
	hash_for_each_possible_safe(susfs_rules, rule, tmp, node, inode->i_ino) {
		if (rule->sb == inode->i_sb && rule->ino == inode->i_ino) {
			hash_del(&rule->node);
			kfree(rule);
		}
	}
	hash_for_each_possible_safe(susfs_redirects, redirect, tmp, node, inode->i_ino) {
		if (redirect->sb == inode->i_sb && redirect->ino == inode->i_ino) {
			hash_del(&redirect->node);
			kfree(redirect);
		}
	}
	hash_for_each_possible_safe(susfs_maps, map, tmp, node, inode->i_ino) {
		if (map->sb == inode->i_sb && map->ino == inode->i_ino) {
			hash_del(&map->node);
			kfree(map);
		}
	}
	spin_unlock(&susfs_lock);
}

void susfs_forget_super(const struct super_block *sb)
{
	struct susfs_rule *rule;
	struct hlist_node *tmp;
	HLIST_HEAD(removed);
	int bucket;

	struct susfs_redirect *redirect;
	struct susfs_map *map;

	spin_lock(&susfs_lock);
	hash_for_each_safe(susfs_rules, bucket, tmp, rule, node) {
		if (rule->sb == sb) {
			hash_del(&rule->node);
			hlist_add_head(&rule->node, &removed);
		}
	}
	hash_for_each_safe(susfs_redirects, bucket, tmp, redirect, node) {
		if (redirect->sb == sb) {
			hash_del(&redirect->node);
			kfree(redirect);
		}
	}
	hash_for_each_safe(susfs_maps, bucket, tmp, map, node) {
		if (map->sb == sb) {
			hash_del(&map->node);
			kfree(map);
		}
	}
	spin_unlock(&susfs_lock);

	hlist_for_each_entry_safe(rule, tmp, &removed, node)
		kfree(rule);
}

static int susfs_set_rule(const char *name, const struct susfs_kstat_arg *data,
			  bool update)
{
	struct susfs_rule *rule, *found = NULL, *new_rule;
	struct inode *inode;
	struct path path;
	bool hide = !data;
	int bucket, ret;

	if (name[0] != '/' || !memchr(name, '\0', SUSFS_PATH_LEN))
		return -EINVAL;

	ret = kern_path(name, LOOKUP_FOLLOW, &path);
	if (ret)
		return ret;

	inode = d_backing_inode(path.dentry);
	new_rule = kzalloc(sizeof(*new_rule), GFP_KERNEL);
	if (!new_rule) {
		ret = -ENOMEM;
		goto out_path;
	}
	new_rule->sb = inode->i_sb;
	new_rule->ino = inode->i_ino;
	new_rule->hide = hide;

	spin_lock(&susfs_lock);
	if (!hide) {
		hash_for_each(susfs_rules, bucket, rule, node) {
			if (!rule->hide && !strcmp(rule->kstat.path, name)) {
				found = rule;
				break;
			}
		}
		if (update && !found) {
			ret = -ENOENT;
			goto out_unlock;
		}
		new_rule->kstat = update ? found->kstat : *data;
		if (update && data->size > 0)
			new_rule->kstat.size = data->size;
		if (update && data->blocks > 0)
			new_rule->kstat.blocks = data->blocks;
	} else {
		hash_for_each_possible(susfs_rules, rule, node, inode->i_ino) {
			if (rule->hide && rule->sb == inode->i_sb &&
			    rule->ino == inode->i_ino)
				goto out_unlock;
		}
	}
	if (found) {
		hash_del(&found->node);
		kfree(found);
	}
	hash_add(susfs_rules, &new_rule->node, new_rule->ino);
	WRITE_ONCE(susfs_has_rules, true);
	new_rule = NULL;
out_unlock:
	spin_unlock(&susfs_lock);
	kfree(new_rule);
out_path:
	path_put(&path);
	return ret;
}

static int susfs_add_mount(const struct susfs_mount_arg __user *arg)
{
	struct susfs_mount_arg data;
	struct path path;
	int ret;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	if (data.path[0] != '/' || !memchr(data.path, '\0', sizeof(data.path)))
		return -EINVAL;

	ret = kern_path(data.path, LOOKUP_FOLLOW, &path);
	if (ret)
		return ret;
	if (path.dentry != path.mnt->mnt_root)
		ret = -EINVAL;
	else
		WRITE_ONCE(real_mount(path.mnt)->susfs_hidden, true);
	path_put(&path);
	return ret;
}

static bool susfs_path_below(const char *path, const char *parent)
{
	size_t len = strlen(parent);

	return !strncmp(path, parent, len) &&
	       (path[len] == '/' || !path[len]);
}

static bool susfs_file_exists(const char *name)
{
	struct path path;

	if (kern_path(name, 0, &path))
		return false;
	path_put(&path);
	return true;
}

static bool susfs_default_target(const char *name)
{
	static const char * const targets[] = {
		"/data/adb/modules", "/debug_ramdisk", "/system", "/system_ext",
		"/vendor", "/product", "/odm",
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(targets); i++)
		if (susfs_path_below(name, targets[i]))
			return true;
	return false;
}

bool susfs_auto_default(const struct path *target)
{
	char *buffer, *name;
	bool hide = false;

	if (!is_ksu_domain() ||
	    susfs_file_exists("/data/adb/susfs_no_auto_add_sus_ksu_default_mount"))
		return false;

	buffer = kmalloc(SUSFS_PATH_LEN, GFP_KERNEL);
	if (!buffer)
		return false;

	name = d_path(target, buffer, SUSFS_PATH_LEN);
	if (!IS_ERR(name))
		hide = susfs_default_target(name);
	kfree(buffer);
	return hide;
}

static int susfs_add_umount(const char *name, unsigned int flags)
{
	struct mount_entry *entry, *new_entry;
	int ret = 0;

	if (name[0] != '/' || !name[1])
		return -EINVAL;

	new_entry = kzalloc(sizeof(*new_entry), GFP_KERNEL);
	if (!new_entry)
		return -ENOMEM;
	new_entry->umountable = kstrdup(name, GFP_KERNEL);
	if (!new_entry->umountable) {
		kfree(new_entry);
		return -ENOMEM;
	}
	new_entry->flags = flags;

	down_write(&mount_list_lock);
	list_for_each_entry(entry, &mount_list, list) {
		if (!strcmp(entry->umountable, name)) {
			ret = entry->flags == flags ? 0 : -EEXIST;
			goto out;
		}
	}
	list_add(&new_entry->list, &mount_list);
	new_entry = NULL;
out:
	up_write(&mount_list_lock);
	if (new_entry) {
		kfree(new_entry->umountable);
		kfree(new_entry);
	}
	return ret;
}

#define SUSFS_MAGIC_WORKDIR "/debug_ramdisk/workdir"

unsigned int susfs_auto_bind(const struct path *source, const struct path *target,
			     char name[SUSFS_PATH_LEN])
{
	char buffer[SUSFS_PATH_LEN];
	char *from, *to;
	unsigned int actions = 0;

	if (!is_ksu_domain())
		return 0;

	from = d_path(source, buffer, sizeof(buffer));
	if (IS_ERR(from) || (!susfs_path_below(from, "/data/adb/modules") &&
			     !susfs_path_below(from, SUSFS_MAGIC_WORKDIR)))
		return 0;

	to = d_path(target, name, SUSFS_PATH_LEN);
	if (IS_ERR(to))
		return 0;
	if (!susfs_file_exists("/data/adb/susfs_no_auto_add_sus_bind_mount"))
		actions |= SUSFS_BIND_HIDE;
	if (susfs_path_below(to, SUSFS_MAGIC_WORKDIR))
		to += strlen(SUSFS_MAGIC_WORKDIR);
	if (*to && !susfs_file_exists("/data/adb/susfs_no_auto_add_try_umount_for_bind_mount")) {
		memmove(name, to, strlen(to) + 1);
		actions |= SUSFS_BIND_UMOUNT;
	}
	return actions;
}

void susfs_auto_umount(const char *name)
{
	int ret = susfs_add_umount(name, MNT_DETACH);

	if (!ret && READ_ONCE(susfs_logging))
		pr_info("susfs: 自動加入卸載 %s\n", name);
}

static int susfs_run_umount(void)
{
	struct mount_entry *entry;
	struct path path;

	if (current->nsproxy->mnt_ns == init_task.nsproxy->mnt_ns)
		return -EPERM;

	down_read(&mount_list_lock);
	list_for_each_entry(entry, &mount_list, list) {
		if (kern_path(entry->umountable, 0, &path))
			continue;
		if (path.dentry == path.mnt->mnt_root &&
		    !IS_MNT_SHARED(real_mount(path.mnt)))
			path_umount(&path, entry->flags);
		else
			path_put(&path);
	}
	up_read(&mount_list_lock);
	return 0;
}

static int susfs_set_uname(const struct susfs_uname_arg __user *arg)
{
	struct susfs_uname_arg data;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	data.release[__NEW_UTS_LEN] = '\0';
	data.version[__NEW_UTS_LEN] = '\0';
	mutex_lock(&susfs_view_lock);
	susfs_uname = data;
	mutex_unlock(&susfs_view_lock);
	return 0;
}

void susfs_spoof_uname(struct new_utsname *name)
{
	mutex_lock(&susfs_view_lock);
	if (susfs_uname.release[0] && strcmp(susfs_uname.release, "default"))
		strscpy(name->release, susfs_uname.release, sizeof(name->release));
	if (susfs_uname.version[0] && strcmp(susfs_uname.version, "default"))
		strscpy(name->version, susfs_uname.version, sizeof(name->version));
	mutex_unlock(&susfs_view_lock);
}

static int susfs_set_cmdline(const char __user *arg)
{
	char *data, *old;

	data = strndup_user(arg, SUSFS_CMDLINE_LEN);
	if (IS_ERR(data))
		return PTR_ERR(data);
	mutex_lock(&susfs_view_lock);
	old = susfs_cmdline;
	susfs_cmdline = data;
	mutex_unlock(&susfs_view_lock);
	kfree(old);
	return 0;
}

bool susfs_show_cmdline(struct seq_file *m)
{
	bool spoofed;

	mutex_lock(&susfs_view_lock);
	spoofed = susfs_cmdline && *susfs_cmdline;
	if (spoofed) {
		seq_puts(m, susfs_cmdline);
		if (susfs_cmdline[strlen(susfs_cmdline) - 1] != '\n')
			seq_putc(m, '\n');
	}
	mutex_unlock(&susfs_view_lock);
	return spoofed;
}

static int susfs_add_redirect(const struct susfs_redirect_arg __user *arg)
{
	struct susfs_redirect_arg data;
	struct susfs_redirect *entry, *new_entry;
	struct path source, target;
	struct inode *inode;
	int ret;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;
	if (data.source[0] != '/' || data.target[0] != '/' ||
	    !memchr(data.source, '\0', sizeof(data.source)) ||
	    !memchr(data.target, '\0', sizeof(data.target)))
		return -EINVAL;
	ret = kern_path(data.source, LOOKUP_FOLLOW, &source);
	if (ret)
		return ret;
	ret = kern_path(data.target, LOOKUP_FOLLOW, &target);
	if (ret)
		goto out_source;
	inode = d_backing_inode(source.dentry);
	if (!S_ISREG(inode->i_mode) || !S_ISREG(d_backing_inode(target.dentry)->i_mode)) {
		ret = -EINVAL;
		goto out_target;
	}

	new_entry = kzalloc(sizeof(*new_entry), GFP_KERNEL);
	if (!new_entry) {
		ret = -ENOMEM;
		goto out_target;
	}
	new_entry->sb = inode->i_sb;
	new_entry->ino = inode->i_ino;
	strscpy(new_entry->target, data.target, sizeof(new_entry->target));

	spin_lock(&susfs_lock);
	hash_for_each_possible(susfs_redirects, entry, node, inode->i_ino) {
		if (entry->sb == inode->i_sb && entry->ino == inode->i_ino) {
			hash_del(&entry->node);
			kfree(entry);
			break;
		}
	}
	hash_add(susfs_redirects, &new_entry->node, new_entry->ino);
	WRITE_ONCE(susfs_has_redirects, true);
	spin_unlock(&susfs_lock);
out_target:
	path_put(&target);
out_source:
	path_put(&source);
	return ret;
}

struct filename *susfs_redirect_file(const struct inode *inode)
{
	struct susfs_redirect *entry;
	char target[SUSFS_PATH_LEN] = {};

	if (!READ_ONCE(susfs_has_redirects) || __kuid_val(current_uid()) >= 2000)
		return NULL;

	spin_lock(&susfs_lock);
	hash_for_each_possible(susfs_redirects, entry, node, inode->i_ino) {
		if (entry->sb == inode->i_sb && entry->ino == inode->i_ino) {
			strscpy(target, entry->target, sizeof(target));
			break;
		}
	}
	spin_unlock(&susfs_lock);

	return target[0] ? getname_kernel(target) : NULL;
}

static int susfs_add_map(const char __user *arg)
{
	struct susfs_map *entry, *rule;
	struct inode *inode;
	struct path path;
	char name[SUSFS_PATH_LEN];
	int ret;

	if (copy_from_user(name, arg, sizeof(name)))
		return -EFAULT;
	if (name[0] != '/' || !memchr(name, '\0', sizeof(name)))
		return -EINVAL;

	ret = kern_path(name, LOOKUP_FOLLOW, &path);
	if (ret)
		return ret;

	inode = d_backing_inode(path.dentry);
	if (!S_ISREG(inode->i_mode)) {
		ret = -EINVAL;
		goto out;
	}

	rule = kmalloc(sizeof(*rule), GFP_KERNEL);
	if (!rule) {
		ret = -ENOMEM;
		goto out;
	}
	rule->sb = inode->i_sb;
	rule->ino = inode->i_ino;

	spin_lock(&susfs_lock);
	hash_for_each_possible(susfs_maps, entry, node, rule->ino) {
		if (entry->sb == rule->sb && entry->ino == rule->ino)
			goto unlock;
	}
	hash_add(susfs_maps, &rule->node, rule->ino);
	WRITE_ONCE(susfs_has_maps, true);
	rule = NULL;
unlock:
	spin_unlock(&susfs_lock);
	kfree(rule);
	if (READ_ONCE(susfs_logging))
		pr_info("susfs: AS_FLAGS_SUS_MAP %s\n", name);
out:
	path_put(&path);
	return ret;
}

bool susfs_hidden_map(const struct vm_area_struct *vma)
{
	struct susfs_map *rule;
	const struct inode *inode;
	bool hidden = false;

	if (!READ_ONCE(susfs_has_maps) || !vma || !vma->vm_file)
		return false;

	inode = file_inode(vma->vm_file);
	spin_lock(&susfs_lock);
	hash_for_each_possible(susfs_maps, rule, node, inode->i_ino) {
		if (rule->sb == inode->i_sb && rule->ino == inode->i_ino) {
			hidden = true;
			break;
		}
	}
	spin_unlock(&susfs_lock);

	return hidden && susfs_filter_current();
}

static const char susfs_features[] =
	"CONFIG_KSU_SUSFS_SUS_PATH\n"
	"CONFIG_KSU_SUSFS_SUS_MOUNT\n"
	"CONFIG_KSU_SUSFS_AUTO_ADD_SUS_KSU_DEFAULT_MOUNT\n"
	"CONFIG_KSU_SUSFS_AUTO_ADD_SUS_BIND_MOUNT\n"
	"CONFIG_KSU_SUSFS_SUS_KSTAT\n"
#if IS_ENABLED(CONFIG_OVERLAY_FS)
	"CONFIG_KSU_SUSFS_SUS_OVERLAYFS\n"
#endif
	"CONFIG_KSU_SUSFS_TRY_UMOUNT\n"
	"CONFIG_KSU_SUSFS_AUTO_ADD_TRY_UMOUNT_FOR_BIND_MOUNT\n"
	"CONFIG_KSU_SUSFS_SPOOF_UNAME\n"
	"CONFIG_KSU_SUSFS_ENABLE_LOG\n"
	"CONFIG_KSU_SUSFS_HIDE_KSU_SUSFS_SYMBOLS\n"
	"CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG\n"
	"CONFIG_KSU_SUSFS_OPEN_REDIRECT\n"
	"CONFIG_KSU_SUSFS_HAS_MAGIC_MOUNT\n"
	"CONFIG_KSU_SUSFS_SUS_MAP\n";

int susfs_prctl(unsigned long cmd, unsigned long arg, unsigned long size,
		int __user *result)
{
	static const char version[] = "v1.5.12";
	static const char variant[] = "NON-GKI";
	/* SUSFS 1.5.4–1.5.7 的功能位元配置。 */
	const u64 features = (GENMASK_ULL(12, 0) & ~BIT_ULL(5)) | BIT_ULL(14) |
		(IS_ENABLED(CONFIG_OVERLAY_FS) ? BIT_ULL(5) : 0);
	void __user *ptr = (void __user *)arg;
	int ret;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) || !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!access_ok(VERIFY_WRITE, result, sizeof(*result)))
		return -EFAULT;

	switch (cmd) {
	case SUSFS_SHOW_VERSION:
		ret = copy_to_user(ptr, version, sizeof(version)) ? -EFAULT : 0;
		break;
	case SUSFS_SHOW_VARIANT:
		ret = copy_to_user(ptr, variant, sizeof(variant)) ? -EFAULT : 0;
		break;
	case SUSFS_SHOW_FEATURES:
		/* 舊工具用 arg4=0 請求 1.5.5 功能位元。 */
		if (!size)
			ret = copy_to_user(ptr, &features, sizeof(features)) ? -EFAULT : 0;
		else if (size < sizeof(susfs_features))
			ret = -ENOSPC;
		else
			ret = copy_to_user(ptr, susfs_features, sizeof(susfs_features)) ? -EFAULT : 0;
		break;
	case SUSFS_ADD_MAP:
		ret = susfs_add_map(ptr);
		break;
	case SUSFS_ADD_MOUNT:
		if (in_compat_syscall())
			return -EOPNOTSUPP;
		ret = susfs_add_mount(ptr);
		break;
	case SUSFS_ADD_PATH: {
		struct susfs_path_arg data;

		if (in_compat_syscall())
			return -EOPNOTSUPP;
		if (copy_from_user(&data, ptr, sizeof(data)))
			return -EFAULT;
		ret = susfs_set_rule(data.path, NULL, false);
		break;
	}
	case SUSFS_ADD_KSTAT:
	case SUSFS_ADD_KSTAT_STATIC:
	case SUSFS_UPDATE_KSTAT: {
		struct susfs_kstat_arg data;

		if (in_compat_syscall())
			return -EOPNOTSUPP;
		if (copy_from_user(&data, ptr, sizeof(data)))
			return -EFAULT;
		ret = susfs_set_rule(data.path, &data, cmd == SUSFS_UPDATE_KSTAT);
		break;
	}
	case SUSFS_ADD_TRY_UMOUNT: {
		struct susfs_umount_arg data;

		if (copy_from_user(&data, ptr, sizeof(data)))
			return -EFAULT;
		if (!memchr(data.path, '\0', sizeof(data.path)) || data.mode < 0 ||
		    data.mode > 1)
			ret = -EINVAL;
		else
			ret = susfs_add_umount(data.path, data.mode ? MNT_DETACH : 0);
		break;
	}
	case SUSFS_RUN_TRY_UMOUNT:
		ret = susfs_run_umount();
		break;
	case SUSFS_SET_UNAME:
		ret = susfs_set_uname(ptr);
		break;
	case SUSFS_SET_CMDLINE:
		ret = susfs_set_cmdline(ptr);
		break;
	case SUSFS_ENABLE_LOG:
		ret = arg <= 1 ? 0 : -EINVAL;
		if (!ret)
			WRITE_ONCE(susfs_logging, arg);
		break;
	case SUSFS_ADD_OPEN_REDIRECT:
		if (in_compat_syscall())
			return -EOPNOTSUPP;
		ret = susfs_add_redirect(ptr);
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (READ_ONCE(susfs_logging) && cmd < SUSFS_SHOW_VERSION)
		pr_info("susfs: 指令 %#lx 回傳 %d\n", cmd, ret);
	return put_user(ret, result) ? -EFAULT : 0;
}
