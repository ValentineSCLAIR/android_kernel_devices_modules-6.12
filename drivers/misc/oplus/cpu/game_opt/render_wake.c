// SPDX-License-Identifier: GPL-2.0-only
/*
 * /proc/game_opt/render_thread_info, for oiface.
 *
 * Write: the render threads of the game, "123 234". Nothing valid stops the count.
 * Read:  how often a thread of the game woke one of them since the last read, one
 *        "waker wakee count" per line. oiface expects exactly three numbers.
 */

#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#include "game_ctrl.h"

#define MAX_RENDER_THREADS 16
#define MAX_WAKE_PAIRS 64

struct wake_pair {
	pid_t waker;
	pid_t wakee;
	unsigned int count;
};

static DEFINE_RAW_SPINLOCK(wake_lock);
static pid_t render_tids[MAX_RENDER_THREADS];
static int render_num;
static pid_t render_tgid;
static struct wake_pair pairs[MAX_WAKE_PAIRS];
static int pair_num;

/* From the wakeup hook, with interrupts off */
void render_wake_stat(struct task_struct *wakee)
{
	unsigned long flags;
	int i;

	if (!READ_ONCE(render_num) || !in_task())
		return;
	if (current->tgid != READ_ONCE(render_tgid) || wakee->tgid != current->tgid)
		return;

	/* A missed count does less harm than waiting here */
	if (!raw_spin_trylock_irqsave(&wake_lock, flags))
		return;

	for (i = 0; i < render_num; i++)
		if (render_tids[i] == wakee->pid)
			break;
	if (i == render_num)
		goto unlock;

	for (i = 0; i < pair_num; i++)
		if (pairs[i].waker == current->pid && pairs[i].wakee == wakee->pid)
			break;
	if (i == pair_num) {
		if (pair_num == MAX_WAKE_PAIRS)
			goto unlock;
		pairs[i].waker = current->pid;
		pairs[i].wakee = wakee->pid;
		pairs[i].count = 0;
		pair_num++;
	}
	pairs[i].count++;
unlock:
	raw_spin_unlock_irqrestore(&wake_lock, flags);
}

static int render_thread_info_show(struct seq_file *m, void *v)
{
	struct wake_pair *p;
	unsigned long flags;
	int i, num;

	p = kmalloc(sizeof(pairs), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	raw_spin_lock_irqsave(&wake_lock, flags);
	num = pair_num;
	memcpy(p, pairs, num * sizeof(*p));
	pair_num = 0;
	raw_spin_unlock_irqrestore(&wake_lock, flags);

	for (i = 0; i < num; i++)
		seq_printf(m, "%d %d %u\n", p[i].waker, p[i].wakee, p[i].count);
	kfree(p);
	return 0;
}

static int render_thread_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, render_thread_info_show, NULL);
}

static ssize_t render_thread_info_write(struct file *file, const char __user *buf,
	size_t count, loff_t *ppos)
{
	char page[256], *iter = page, *word;
	pid_t tids[MAX_RENDER_THREADS], tgid = 0, pid;
	struct task_struct *task;
	unsigned long flags;
	int num = 0, i;

	if (count >= sizeof(page))
		return -EINVAL;
	if (copy_from_user(page, buf, count))
		return -EFAULT;
	page[count] = '\0';

	rcu_read_lock();
	while ((word = strsep(&iter, " \n")) && num < MAX_RENDER_THREADS) {
		if (kstrtoint(word, 10, &pid) || pid <= 0)
			continue;
		task = find_task_by_vpid(pid);
		/* All of them belong to one game */
		if (!task || (tgid && task->tgid != tgid))
			continue;
		for (i = 0; i < num; i++)
			if (tids[i] == pid)
				break;
		if (i < num)
			continue;
		tgid = task->tgid;
		tids[num++] = pid;
	}
	rcu_read_unlock();

	raw_spin_lock_irqsave(&wake_lock, flags);
	memcpy(render_tids, tids, num * sizeof(*tids));
	WRITE_ONCE(render_tgid, tgid);
	WRITE_ONCE(render_num, num);
	pair_num = 0;
	raw_spin_unlock_irqrestore(&wake_lock, flags);

	return count;
}

static const struct proc_ops render_thread_info_ops = {
	.proc_open	= render_thread_info_open,
	.proc_read	= seq_read,
	.proc_write	= render_thread_info_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

void render_wake_init(void)
{
	proc_create("render_thread_info", 0664, game_opt_dir, &render_thread_info_ops);
}
