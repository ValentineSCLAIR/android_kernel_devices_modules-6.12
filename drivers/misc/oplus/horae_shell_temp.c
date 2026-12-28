// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2019-2021 Oplus. All rights reserved.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

enum {
	SHELL_FRONT = 0,
	SHELL_FRAME,
	SHELL_BACK,
	SHELL_MAX,
};

static DEFINE_SPINLOCK(horae_lock);
static int shell_temp[SHELL_MAX];

#define BUF_LEN		256
static ssize_t proc_shell_write(struct file *filp, const char __user *buf,
				size_t count, loff_t *pos)
{
	int ret, temp, len;
	unsigned int index = 0;
	char tmp[BUF_LEN + 1];
	unsigned long flags;

	if (count == 0)
		return 0;

	len = count > BUF_LEN ? BUF_LEN : count;

	ret = copy_from_user(tmp, buf, len);
	if (ret) {
		pr_err("copy_from_user failed, ret=%d\n", ret);
		return count;
	}

	if (tmp[len - 1] == '\n')
		tmp[len - 1] = '\0';
	else
		tmp[len] = '\0';

	ret = sscanf(tmp, "%d %d", &index, &temp);
	if (ret < 2) {
		pr_err("write failed, ret=%d\n", ret);
		return count;
	}

	if (index >= SHELL_MAX) {
		pr_err("write invalid para\n");
		return count;
	}

	spin_lock_irqsave(&horae_lock, flags);
	shell_temp[index] = temp;
	spin_unlock_irqrestore(&horae_lock, flags);

	return count;
}

static int proc_shell_show(struct seq_file *m, void *v)
{
	int temp = INT_MIN;
	int index;
	unsigned long flags;

	spin_lock_irqsave(&horae_lock, flags);
	for (index = 0; index < SHELL_MAX; index++) {
		if (shell_temp[index] > temp)
			temp = shell_temp[index];
	}
	spin_unlock_irqrestore(&horae_lock, flags);
	seq_printf(m, "%d", temp);
	return 0;
}

static int proc_shell_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_shell_show, NULL);
}

static const struct proc_ops proc_shell_fops = {
	.proc_open = proc_shell_open,
	.proc_write = proc_shell_write,
	.proc_read = seq_read,
	.proc_release = single_release,
	.proc_lseek = seq_lseek,
};

static int __init horae_shell_init(void)
{
	if (!proc_create("shell-temp", 0666, NULL, &proc_shell_fops))
		return -ENOMEM;

	return 0;
}

static void __exit horae_shell_exit(void)
{
	remove_proc_entry("shell-temp", NULL);
}

module_init(horae_shell_init);
module_exit(horae_shell_exit);
MODULE_DESCRIPTION("OPlus shell temperature, set by the horae service");
MODULE_LICENSE("GPL v2");
