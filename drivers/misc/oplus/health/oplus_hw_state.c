// SPDX-License-Identifier: GPL-2.0-only
/*
 * /proc/oplus_hw_state: what the CPU cores and the GPU are doing right now.
 *
 * cpu <n> <online> <kHz> <lowest allowed> <highest allowed> <highest possible>
 * gpu <powered> <kHz> <lowest allowed> <highest allowed> <load %> <temperature>
 *
 * A GPU that is switched off reports 0 kHz and 0 % instead of its last values.
 */

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#include <gpufreq_v2.h>
#include <mtk_gpu_utility.h>

static void show_cpus(struct seq_file *m)
{
	struct cpufreq_policy *policy;
	int cpu;

	cpus_read_lock();
	for_each_present_cpu(cpu) {
		policy = cpu_online(cpu) ? cpufreq_cpu_get(cpu) : NULL;
		if (!policy) {
			seq_printf(m, "cpu %d %d 0 0 0 0\n", cpu, cpu_online(cpu));
			continue;
		}
		seq_printf(m, "cpu %d 1 %u %u %u %u\n", cpu, READ_ONCE(policy->cur),
			   READ_ONCE(policy->min), READ_ONCE(policy->max),
			   policy->cpuinfo.max_freq);
		cpufreq_cpu_put(policy);
	}
	cpus_read_unlock();
}

static unsigned int gpu_limit(enum gpuppm_limit_type limit)
{
	int idx = gpufreq_get_cur_limit_idx(TARGET_DEFAULT, limit);

	return idx < 0 ? 0 : gpufreq_get_freq_by_idx(TARGET_DEFAULT, idx);
}

static void show_gpu(struct seq_file *m)
{
	bool on = gpufreq_get_power_state() == GPU_PWR_ON;
	unsigned int load = 0;

	if (on && !mtk_get_gpu_loading(&load))
		load = 0;

	seq_printf(m, "gpu %d %u %u %u %u %d\n", on,
		   on ? gpufreq_get_cur_freq(TARGET_DEFAULT) : 0,
		   gpu_limit(GPUPPM_FLOOR), gpu_limit(GPUPPM_CEILING), load,
		   gpufreq_get_cur_temperature());
}

static int hw_state_show(struct seq_file *m, void *v)
{
	show_cpus(m);
	show_gpu(m);
	return 0;
}

static int __init hw_state_init(void)
{
	return proc_create_single("oplus_hw_state", 0444, NULL, hw_state_show) ?
		0 : -ENOMEM;
}

static void __exit hw_state_exit(void)
{
	remove_proc_entry("oplus_hw_state", NULL);
}

module_init(hw_state_init);
module_exit(hw_state_exit);
MODULE_DESCRIPTION("Current CPU and GPU state in one file");
MODULE_LICENSE("GPL");
