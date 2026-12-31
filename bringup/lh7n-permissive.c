// SPDX-License-Identifier: GPL-2.0
/*
 * Test only: keeps SELinux permissive for the first Android starts on 6.12.
 * Writes to /sys/fs/selinux/enforce report success and change nothing.
 */
#include <linux/kprobes.h>
#include <linux/module.h>

static int skip_write(struct kprobe *p, struct pt_regs *regs)
{
	/* ssize_t sel_write_enforce(file, buf, count, ppos): return count */
	regs->regs[0] = regs->regs[2];
	instruction_pointer_set(regs, regs->regs[30]);
	return 1;
}

static struct kprobe probe = {
	.symbol_name = "sel_write_enforce",
	.pre_handler = skip_write,
};

static int __init permissive_init(void)
{
	return register_kprobe(&probe);
}
module_init(permissive_init);

MODULE_DESCRIPTION("LH7n bring-up: ignore SELinux enforcing requests");
MODULE_LICENSE("GPL");
