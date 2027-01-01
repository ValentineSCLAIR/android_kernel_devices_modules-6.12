// SPDX-License-Identifier: GPL-2.0
#include <linux/cpumask.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kernel_stat.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/stat.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/time.h>
#include <linux/delay.h>
#include <linux/irqnr.h>
#include <linux/sched/cputime.h>
#include <linux/tick.h>
#include "osi_healthinfo.h"


#ifndef arch_irq_stat_cpu
#define arch_irq_stat_cpu(cpu) 0
#endif
#ifndef arch_irq_stat
#define arch_irq_stat() 0
#endif

#ifdef arch_idle_time

static u64 oplus_get_idle_time(struct kernel_cpustat *kcs, int cpu)
{
	u64 idle;

	idle = kcs->cpustat[CPUTIME_IDLE];
	if (cpu_online(cpu) && !nr_iowait_cpu(cpu))
		idle += arch_idle_time(cpu);
	return idle;
}

static u64 get_iowait_time(struct kernel_cpustat *kcs, int cpu)
{
	u64 iowait;

	iowait = kcs->cpustat[CPUTIME_IOWAIT];
	if (cpu_online(cpu) && nr_iowait_cpu(cpu))
		iowait += arch_idle_time(cpu);
	return iowait;
}

#else

static u64 oplus_get_idle_time(struct kernel_cpustat *kcs, int cpu)
{
	u64 idle, idle_usecs = -1ULL;

	if (cpu_online(cpu))
		idle_usecs = get_cpu_idle_time_us(cpu, NULL);

	if (idle_usecs == -1ULL)
		/* !NO_HZ or cpu offline so we can rely on cpustat.idle */
		idle = kcs->cpustat[CPUTIME_IDLE];
	else
		idle = idle_usecs * NSEC_PER_USEC;

	return idle;
}

static u64 get_iowait_time(struct kernel_cpustat *kcs, int cpu)
{
	u64 iowait, iowait_usecs = -1ULL;

	if (cpu_online(cpu))
		iowait_usecs = get_cpu_iowait_time_us(cpu, NULL);

	if (iowait_usecs == -1ULL)
		/* !NO_HZ or cpu offline so we can rely on cpustat.iowait */
		iowait = kcs->cpustat[CPUTIME_IOWAIT];
	else
		iowait = iowait_usecs * NSEC_PER_USEC;

	return iowait;
}

#endif

struct cpu_load_stat {
	u64 t_user;
	u64 t_system;
	u64 t_idle;
	u64 t_iowait;
	u64 t_irq;
	u64 t_softirq;
};


/* Shorter than this, the few ticks that fall into it decide the result */
#define LOAD_MIN_NS	(200 * NSEC_PER_MSEC)
/* After a longer break, the average says nothing about the present */
#define LOAD_MAX_NS	(5 * NSEC_PER_SEC)

static DEFINE_MUTEX(load_lock);
static struct cpu_load_stat load_last;
static u64 load_last_time;
static int load_last_value;

static void read_cpu_load(struct cpu_load_stat *stat)
{
	int i;

	memset(stat, 0, sizeof(*stat));
	/* All CPUs, so that one going offline does not turn the sums back */
	for_each_possible_cpu(i) {
		struct kernel_cpustat *kcs = &kcpustat_cpu(i);

		stat->t_user += kcs->cpustat[CPUTIME_USER] + kcs->cpustat[CPUTIME_NICE];
		stat->t_system += kcs->cpustat[CPUTIME_SYSTEM];
		stat->t_idle += oplus_get_idle_time(kcs, i);
		stat->t_iowait += get_iowait_time(kcs, i);
		stat->t_irq += kcs->cpustat[CPUTIME_IRQ];
		stat->t_softirq += kcs->cpustat[CPUTIME_SOFTIRQ];
	}
}

static u64 load_diff(u64 now, u64 last)
{
	return now > last ? now - last : 0;
}

/* Load since the last call, in percent */
int ohm_get_cur_cpuload(bool ctrl)
{
	struct cpu_load_stat now;
	u64 age, idle, load, sum;
	int ret;

	if (!ctrl)
		return 0;

	mutex_lock(&load_lock);
	age = ktime_get_ns() - load_last_time;
	if (load_last_time && age < LOAD_MIN_NS)
		goto out;
	if (!load_last_time || age > LOAD_MAX_NS) {
		read_cpu_load(&load_last);
		msleep(LOAD_MIN_NS / NSEC_PER_MSEC);
	}

	read_cpu_load(&now);
	load_last_time = ktime_get_ns();
	/* The CPU is free while it waits for storage */
	idle = load_diff(now.t_idle, load_last.t_idle) +
	       load_diff(now.t_iowait, load_last.t_iowait);
	load = load_diff(now.t_user, load_last.t_user) +
	       load_diff(now.t_system, load_last.t_system) +
	       load_diff(now.t_irq, load_last.t_irq) +
	       load_diff(now.t_softirq, load_last.t_softirq);
	sum = load + idle;
	load_last = now;
	load_last_value = sum ? div64_u64(100 * load + sum / 2, sum) : 0;
out:
	ret = load_last_value;
	mutex_unlock(&load_lock);
	return ret;
}
EXPORT_SYMBOL(ohm_get_cur_cpuload);
