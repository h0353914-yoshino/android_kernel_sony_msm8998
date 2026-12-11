/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SUSFS_H
#define _LINUX_SUSFS_H

#include <linux/fs.h>

#define SUSFS_PRCTL 0xdeadbeef
#define SUSFS_PATH_LEN 256
#define SUSFS_BIND_HIDE BIT(0)
#define SUSFS_BIND_UMOUNT BIT(1)

struct inode;
struct kstat;
struct super_block;
struct new_utsname;
struct vm_area_struct;
struct mm_struct;
struct seq_file;

#ifdef CONFIG_KSU_SUSFS
bool susfs_filter_current(void);
bool susfs_auto_default(const struct path *target);
unsigned int susfs_auto_bind(const struct path *source, const struct path *target,
			     char name[SUSFS_PATH_LEN]);
void susfs_auto_umount(const char *name);
void susfs_spoof_uname(struct new_utsname *name);
bool susfs_show_cmdline(struct seq_file *m);
struct filename *susfs_redirect_file(const struct inode *inode);
bool susfs_hidden_ino(const struct super_block *sb, u64 ino);
void susfs_spoof_stat(const struct inode *inode, struct kstat *stat);
void susfs_forget_inode(const struct inode *inode);
void susfs_forget_super(const struct super_block *sb);
int susfs_prctl(unsigned long cmd, unsigned long arg, unsigned long size,
		int __user *result);
bool susfs_hidden_map(const struct vm_area_struct *vma);
int susfs_access_proc_mem(struct mm_struct *mm, unsigned long addr, void *buf,
			  int len, unsigned int gup_flags);

static inline bool susfs_hidden_inode(const struct inode *inode)
{
	return inode && susfs_hidden_ino(inode->i_sb, inode->i_ino);
}
#else
static inline bool susfs_hidden_map(const struct vm_area_struct *vma)
{
	return false;
}

static inline bool susfs_hidden_inode(const struct inode *inode)
{
	return false;
}
#endif
#endif
