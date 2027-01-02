// SPDX-License-Identifier: GPL-2.0
/*
 * Test only: makes SELinux permissive and keeps it that way. Writes to
 * /sys/fs/selinux/enforce report success and change nothing.
 */
#include <linux/kprobes.h>
#include <linux/module.h>

#include "security.h"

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

/* Android already enforces when the modules of vendor_dlkm are loaded */
static __nocfi int stop_enforcing(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	unsigned long (*lookup)(const char *name);
	void (*tell_programs)(bool enforcing);
	struct selinux_state *state;
	int ret = register_kprobe(&kp);

	if (ret)
		return ret;
	lookup = (void *)kp.addr;
	unregister_kprobe(&kp);
	state = (void *)lookup("selinux_state");
	tell_programs = (void *)lookup("selinux_status_update_setenforce");
	if (!state || !tell_programs)
		return -ENOENT;
	WRITE_ONCE(state->enforcing, false);
	tell_programs(false);
	return 0;
}

static int __init permissive_init(void)
{
	int ret = register_kprobe(&probe);

	if (ret)
		return ret;
	ret = stop_enforcing();
	if (ret)
		unregister_kprobe(&probe);
	return ret;
}
module_init(permissive_init);

MODULE_DESCRIPTION("LH7n bring-up: ignore SELinux enforcing requests");
MODULE_LICENSE("GPL");
