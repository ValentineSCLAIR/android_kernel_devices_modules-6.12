// SPDX-License-Identifier: GPL-2.0
/* Test only: speed steps for the emulator's CPUs, which have none */
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/module.h>

static struct cpufreq_frequency_table steps[][5] = {
	{ { .frequency = 2000000 }, { .frequency = 1500000 }, { .frequency = 1000000 },
	  { .frequency = 500000 }, { .frequency = CPUFREQ_TABLE_END } },
	{ { .frequency = 2000000 }, { .frequency = 1600000 }, { .frequency = 1200000 },
	  { .frequency = 725000 }, { .frequency = CPUFREQ_TABLE_END } },
};
static unsigned int now[2] = { 1000000, 1200000 };

static int fake_init(struct cpufreq_policy *policy)
{
	int cpu;

	for_each_possible_cpu(cpu)
		if ((cpu & 1) == (policy->cpu & 1))
			cpumask_set_cpu(cpu, policy->cpus);
	policy->fast_switch_possible = true;
	policy->freq_table = steps[policy->cpu & 1];
	policy->cpuinfo.transition_latency = 1000;
	return 0;
}

static int fake_target(struct cpufreq_policy *policy, unsigned int index)
{
	now[policy->cpu & 1] = policy->freq_table[index].frequency;
	return 0;
}

/* Same choice of the step as in mediatek-cpufreq-hw */
static unsigned int fake_fast_switch(struct cpufreq_policy *policy, unsigned int freq)
{
	unsigned int index;

	if (policy->cached_target_freq == freq)
		index = policy->cached_resolved_idx;
	else
		index = cpufreq_table_find_index_dl(policy, freq, false);
	now[policy->cpu & 1] = policy->freq_table[index].frequency;
	return now[policy->cpu & 1];
}

static int fake_power(struct device *dev, unsigned long *power, unsigned long *khz)
{
	int i;

	for (i = 3; i >= 0; i--) {
		unsigned long f = steps[dev->id & 1][i].frequency;

		if (f < *khz)
			continue;
		*khz = f;
		*power = f / 1000 * (f / 1000) / 10;
		return 0;
	}
	return -EINVAL;
}

static void fake_register_em(struct cpufreq_policy *policy)
{
	struct em_data_callback cb = EM_DATA_CB(fake_power);

	em_dev_register_perf_domain(get_cpu_device(policy->cpu), 4, &cb, policy->cpus, true);
}

static unsigned int fake_get(unsigned int cpu)
{
	return now[cpu & 1];
}

static struct cpufreq_driver fake = {
	.name = "lh7n-fake",
	.flags = CPUFREQ_HAVE_GOVERNOR_PER_POLICY,
	.init = fake_init,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = fake_target,
	.fast_switch = fake_fast_switch,
	.register_em = fake_register_em,
	.get = fake_get,
};

static int __init fake_start(void)
{
	return cpufreq_register_driver(&fake);
}
module_init(fake_start);

static void __exit fake_stop(void)
{
	cpufreq_unregister_driver(&fake);
}
module_exit(fake_stop);

MODULE_DESCRIPTION("Fake CPU speeds for the emulator test");
MODULE_LICENSE("GPL");
