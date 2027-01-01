// SPDX-License-Identifier: GPL-2.0-only
/*
 * The files of TECNO's 5.10 kernel from which the ROM's performance and urcc
 * services read the load:
 * /proc/cpu_loading/curr_cpu_loading and /proc/mtk_mali/utilization
 *
 * Phone Manager shows both and asks every 5 seconds. Between two questions the
 * load is measured here, so that the answer does not depend on the moment.
 */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/workqueue.h>
#include <mtk_gpu_utility.h>

#define STEP_MS		100
#define GPU_STEPS	50		/* 5 seconds */
#define CPU_STEPS	5		/* half a second */
#define CPU_VALUES	4
#define STOP_AFTER	(12 * HZ)

extern int ohm_get_cur_cpuload(bool ctrl);

static DEFINE_MUTEX(load_lock);
static unsigned int gpu[GPU_STEPS], cpu[CPU_VALUES], step;
static unsigned long last_read;
static bool running;
static struct proc_dir_entry *cpu_dir, *gpu_file;

static unsigned int gpu_now(void)
{
	unsigned int load = 0;

	return mtk_get_gpu_loading(&load) ? min(load, 100U) : 0;
}

static void load_work_fn(struct work_struct *work)
{
	mutex_lock(&load_lock);
	if (time_after(jiffies, last_read + STOP_AFTER)) {
		running = false;
	} else {
		step++;
		gpu[step % GPU_STEPS] = gpu_now();
		if (step % CPU_STEPS == 0)
			cpu[step / CPU_STEPS % CPU_VALUES] = ohm_get_cur_cpuload(true);
		queue_delayed_work(system_unbound_wq, to_delayed_work(work),
				   msecs_to_jiffies(STEP_MS));
	}
	mutex_unlock(&load_lock);
}
static DECLARE_DELAYED_WORK(load_work, load_work_fn);

static void start(void)
{
	unsigned int i, load;

	/* Forget what was measured before, then take a short first value */
	ohm_get_cur_cpuload(true);
	for (i = 0; i < GPU_STEPS; i++) {
		if (i < 10)
			msleep(25);
		gpu[i] = i < 10 ? gpu_now() : gpu[i % 10];
	}
	load = ohm_get_cur_cpuload(true);
	for (i = 0; i < CPU_VALUES; i++)
		cpu[i] = load;
	running = true;
	queue_delayed_work(system_unbound_wq, &load_work, msecs_to_jiffies(STEP_MS));
}

static int cpu_show(struct seq_file *m, void *v)
{
	unsigned int i, sum = 0;

	mutex_lock(&load_lock);
	last_read = jiffies;
	if (!running)
		start();
	for (i = 0; i < CPU_VALUES; i++)
		sum += cpu[i];
	mutex_unlock(&load_lock);
	seq_printf(m, "cur_cpuloading: %u\n", DIV_ROUND_CLOSEST(sum, CPU_VALUES));
	return 0;
}

/*
 * urcc reads this all the time, also when nobody looks at the value. That alone
 * does not start the measuring.
 */
static int gpu_show(struct seq_file *m, void *v)
{
	unsigned int i, sum = 0;

	mutex_lock(&load_lock);
	if (running) {
		for (i = 0; i < GPU_STEPS; i++)
			sum += gpu[i];
		sum = DIV_ROUND_CLOSEST(sum, GPU_STEPS);
	} else {
		sum = gpu_now();
	}
	mutex_unlock(&load_lock);
	seq_printf(m, "ACTIVE=%u\n", sum);
	return 0;
}

static int __init oplus_load_info_init(void)
{
	struct path path;

	cpu_dir = proc_mkdir("cpu_loading", NULL);
	if (!cpu_dir)
		return -ENOMEM;
	proc_create_single("curr_cpu_loading", 0444, cpu_dir, cpu_show);

	/* The folder belongs to the GPU driver */
	if (!kern_path("/proc/mtk_mali", LOOKUP_DIRECTORY, &path)) {
		path_put(&path);
		gpu_file = proc_create_single("mtk_mali/utilization", 0444, NULL, gpu_show);
	}
	if (!gpu_file)
		pr_warn("oplus_load_info: no /proc/mtk_mali/utilization\n");
	return 0;
}
module_init(oplus_load_info_init);

static void __exit oplus_load_info_exit(void)
{
	proc_remove(gpu_file);
	proc_remove(cpu_dir);
	cancel_delayed_work_sync(&load_work);
}
module_exit(oplus_load_info_exit);

MODULE_DESCRIPTION("CPU and GPU load for the services of an OPlus ROM");
MODULE_SOFTDEP("pre: mali_kbase");
MODULE_LICENSE("GPL");
