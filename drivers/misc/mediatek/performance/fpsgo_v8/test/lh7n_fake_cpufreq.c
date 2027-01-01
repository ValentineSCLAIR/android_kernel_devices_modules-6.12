// SPDX-License-Identifier: GPL-2.0
/* Test only: speed steps for the emulator's CPUs, which have none */
#include <linux/cpufreq.h>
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
	policy->freq_table = steps[policy->cpu & 1];
	policy->cpuinfo.transition_latency = 1000;
	return 0;
}

static int fake_target(struct cpufreq_policy *policy, unsigned int index)
{
	now[policy->cpu & 1] = policy->freq_table[index].frequency;
	return 0;
}

static unsigned int fake_get(unsigned int cpu)
{
	return now[cpu & 1];
}

static struct cpufreq_driver fake = {
	.name = "lh7n-fake",
	.init = fake_init,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = fake_target,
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
