// SPDX-License-Identifier: GPL-2.0-only
/*
 * SELinux labels and rules for the OPlus files of this kernel.
 *
 * An OPlus ROM has rules for most of these files, but the vendor image of a
 * port lacks the rest. This adds them to the policy in memory each time the
 * ROM loads it. Nothing on the phone's storage changes and no root is needed.
 *
 * Only types that the ROM's policy has are used. What a policy lacks is
 * skipped. Every rule here comes from a denial of a ROM service.
 */
#define pr_fmt(fmt) "oplus_sepolicy: " fmt

#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/security.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "avc.h"
#include "security.h"
#include "ss/policydb.h"
#include "ss/services.h"

struct label {
	const char *fs;
	const char *path;
	const char *type;
};

static const struct label labels[] = {
	/* Frame boost and sched assist, for apps, surfaceflinger and system_server */
	{ "proc", "/oplus_frame_boost/sys_ctrl", "proc_frame_boost_ctrl" },
	{ "proc", "/oplus_scheduler/sched_assist", "proc_frame_boost_ctrl" },
	/* What kind of phone this is: readable like the CPU's description */
	{ "proc", "/oplusVersion", "proc_cpuinfo" },
	{ "proc", "/devinfo", "proc_cpuinfo" },
	{ "proc", "/opbootfrom", "proc_cpuinfo" },
	{ "sysfs", "/devices/virtual/oplus_chg", "sysfs_batteryinfo" },
};

struct rule {
	const char *source;
	const char *target;
	const char *class;
	const char *perms[6];
	/* ioctl commands, first to last */
	u16 first, last;
};

#define FRAME_BOOST(s) { s, "proc_frame_boost_ctrl", "file", { "ioctl" }, 0xde01, 0xde0b }
#define THREAD_UX(s) { s, "proc_frame_boost_ctrl", "file", { "ioctl" }, 0x2700, 0x2701 }

static const struct rule rules[] = {
	FRAME_BOOST("surfaceflinger"),
	FRAME_BOOST("system_server"),
	FRAME_BOOST("system_app"),
	THREAD_UX("surfaceflinger"),
	THREAD_UX("system_server"),
	THREAD_UX("system_app"),
	THREAD_UX("platform_app"),
	THREAD_UX("priv_app"),
	THREAD_UX("untrusted_app_all"),
	/* GPU load, for the thermal and performance services */
	{ "midasd", "sysfs_ged", "dir", { "search" } },
	{ "midasd", "sysfs_ged", "file", { "open", "read", "getattr" } },
	{ "hal_allocator_default", "sysfs_ged", "dir", { "search" } },
	{ "hal_allocator_default", "sysfs_ged", "file", { "open", "read", "getattr" } },
};

static struct selinux_state *state;
static int (*reset_avc)(u32 seqno);
static void *(*find_symbol)(struct symtab *s, const char *name);
static struct avtab_node *(*find_node)(struct avtab *h, const struct avtab_key *key);
static struct avtab_node *(*add_node)(struct avtab *h, const struct avtab_key *key,
				      const struct avtab_datum *datum);
static const struct selinux_policy *done;
static u32 done_load;

static int added_labels, added_rules;
module_param(added_labels, int, 0444);
module_param(added_rules, int, 0444);

static __nocfi u32 type_value(struct policydb *p, const char *name)
{
	struct type_datum *t = find_symbol(&p->p_types, name);

	return t ? t->value : 0;
}

static bool add_label(struct policydb *p, const struct label *l)
{
	struct ocontext *new, **at;
	struct genfs *g;
	u32 type = type_value(p, l->type);

	for (g = p->genfs; g && strcmp(g->fstype, l->fs); g = g->next)
		;
	if (!type || !g || !g->head)
		return false;
	/* User, role and level are the same for all files of these systems */
	if (g->head->context[0].range.level[0].cat.node ||
	    g->head->context[0].range.level[1].cat.node)
		return false;

	/* The first match counts, so that longer paths come first */
	for (at = &g->head; *at; at = &(*at)->next) {
		if (!strcmp((*at)->u.name, l->path))
			return false;
		if (strlen((*at)->u.name) < strlen(l->path))
			break;
	}
	new = kzalloc(sizeof(*new), GFP_KERNEL);
	if (!new)
		return false;
	new->u.name = kstrdup(l->path, GFP_KERNEL);
	if (!new->u.name) {
		kfree(new);
		return false;
	}
	new->context[0].user = g->head->context[0].user;
	new->context[0].role = g->head->context[0].role;
	new->context[0].range = g->head->context[0].range;
	new->context[0].type = type;
	new->next = *at;
	smp_store_release(at, new);
	return true;
}

static __nocfi bool add_rule(struct policydb *p, const struct rule *r)
{
	struct avtab_key key = {
		.source_type = type_value(p, r->source),
		.target_type = type_value(p, r->target),
		.specified = AVTAB_ALLOWED,
	};
	struct class_datum *c = find_symbol(&p->p_classes, r->class);
	struct avtab_datum datum = {};
	struct avtab_node *node;
	int i;

	if (!key.source_type || !key.target_type || !c)
		return false;
	key.target_class = c->value;

	for (i = 0; i < ARRAY_SIZE(r->perms) && r->perms[i]; i++) {
		struct perm_datum *perm = find_symbol(&c->permissions, r->perms[i]);

		if (!perm && c->comdatum)
			perm = find_symbol(&c->comdatum->permissions, r->perms[i]);
		if (!perm)
			return false;
		datum.u.data |= 1U << (perm->value - 1);
	}
	node = find_node(&p->te_avtab, &key);
	if (node)
		WRITE_ONCE(node->datum.u.data, node->datum.u.data | datum.u.data);
	else if (!add_node(&p->te_avtab, &key, &datum))
		return false;

	if (r->last) {
		struct avtab_extended_perms x = {
			.specified = AVTAB_XPERMS_IOCTLFUNCTION,
			.driver = r->first >> 8,
		};

		for (i = r->first & 0xff; i <= (r->last & 0xff); i++)
			security_xperm_set(x.perms.p, i);
		key.specified = AVTAB_XPERMS_ALLOWED;
		datum.u.xperms = &x;
		if (!add_node(&p->te_avtab, &key, &datum))
			return false;
	}
	return true;
}

/* Decisions made between the load and our rules may be remembered */
static __nocfi void forget(struct work_struct *work)
{
	reset_avc(0);
}
static DECLARE_WORK(forget_work, forget);

/* The caller holds policy_mutex, or is the one that loads the policy */
static void extend_policy(void)
{
	struct selinux_policy *policy = rcu_dereference_protected(state->policy, 1);
	struct policydb *p;
	int i;

	/* A later policy may get the address of an earlier one */
	if (!policy || (policy == done && policy->latest_granting == done_load))
		return;
	done = policy;
	done_load = policy->latest_granting;
	p = &policy->policydb;
	added_labels = added_rules = 0;
	for (i = 0; i < ARRAY_SIZE(labels); i++) {
		if (add_label(p, &labels[i]))
			added_labels++;
		else
			pr_info("no label for %s\n", labels[i].path);
	}
	for (i = 0; i < ARRAY_SIZE(rules); i++) {
		if (add_rule(p, &rules[i]))
			added_rules++;
		else
			pr_info("no rule for %s on %s\n", rules[i].source, rules[i].target);
	}
	/* Room for them when someone reads /sys/fs/selinux/policy */
	p->len += SZ_16K;
	pr_info("%d labels, %d rules\n", added_labels, added_rules);
	schedule_work(&forget_work);
}

static int policy_event(struct notifier_block *nb, unsigned long event, void *data)
{
	/* Also sent when only the enforcing mode changes: same policy then */
	if (event == LSM_POLICY_CHANGE)
		extend_policy();
	return NOTIFY_DONE;
}
static struct notifier_block policy_nb = { .notifier_call = policy_event };

static __nocfi int find_symbols(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	unsigned long (*lookup)(const char *name);
	int ret = register_kprobe(&kp);

	if (ret)
		return ret;
	lookup = (void *)kp.addr;
	unregister_kprobe(&kp);

	state = (void *)lookup("selinux_state");
	reset_avc = (void *)lookup("avc_ss_reset");
	find_symbol = (void *)lookup("symtab_search");
	find_node = (void *)lookup("avtab_search_node");
	add_node = (void *)lookup("avtab_insert_nonunique");
	return state && reset_avc && find_symbol && find_node && add_node ? 0 : -ENOENT;
}

static int __init oplus_sepolicy_init(void)
{
	int ret = find_symbols();

	if (ret) {
		pr_err("this kernel lacks something: %d\n", ret);
		return ret;
	}
	ret = register_blocking_lsm_notifier(&policy_nb);
	if (ret)
		return ret;
	mutex_lock(&state->policy_mutex);
	extend_policy();
	mutex_unlock(&state->policy_mutex);
	return 0;
}
module_init(oplus_sepolicy_init);

/* There is no exit: the policy keeps what was added */
MODULE_DESCRIPTION("SELinux labels and rules for the OPlus files");
MODULE_LICENSE("GPL");
