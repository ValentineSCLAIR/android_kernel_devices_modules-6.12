// SPDX-License-Identifier: GPL-2.0-only
/*
 * SELinux labels and rules for the OPlus files of this kernel.
 *
 * An OPlus ROM has rules for most of these files, but the vendor image of a
 * port lacks the rest. This adds them to the policy in memory each time the
 * ROM loads it. Nothing on the phone's storage changes and no root is needed.
 *
 * Files that the ROM has a type and rules for get that type. The others get a
 * type of their own. It starts with the rules of the label that the files had
 * before, so that nobody loses access. What a policy lacks is skipped.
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
#include "ss/sidtab.h"

struct new_type {
	const char *name;
	const char *like;	/* gives its attributes and rules */
	const char *attribute;	/* one more */
};

static const struct new_type types[] = {
	/* CPU time, latencies and call stacks of tasks */
	{ "proc_oplus_stats", "proc", "mlstrustedobject" },
	/* Frame and load data of the running game */
	{ "proc_oplus_game", "proc", "mlstrustedobject" },
	{ "proc_oplus_sched", "proc", "mlstrustedobject" },
	/* Power key, black screen and shutdown reports */
	{ "proc_oplus_theia", "proc", "mlstrustedobject" },
	/* Gestures, report rate and game mode of the touchscreen */
	{ "proc_oplus_touch", "proc" },
	/* CPU and GPU speeds */
	{ "proc_oplus_hw", "proc" },
	{ "proc_oplus_afs", "proc" },
	/* Phone model, readable like the CPU's description */
	{ "proc_oplus_device", "proc_cpuinfo" },
	{ "sysfs_oplus_cpu_health", "sysfs" },
};

/*
 * The levels keep services and apps apart, apart from rules. The game service has to
 * reach the threads of a game all the same.
 */
#define TRUSTED_SERVICE "hal_allocator_default"

struct label {
	const char *fs;
	const char *path;
	const char *type;
};

static const struct label labels[] = {
	/* Frame boost and sched assist, for apps, surfaceflinger and system_server */
	{ "proc", "/oplus_frame_boost/sys_ctrl", "proc_frame_boost_ctrl" },
	{ "proc", "/oplus_scheduler/sched_assist", "proc_frame_boost_ctrl" },
	{ "proc", "/oplus_scheduler", "proc_oplus_sched" },
	{ "proc", "/oplus_cpu", "proc_oplus_sched" },
	{ "proc", "/sys/fbg", "proc_oplus_sched" },
	{ "proc", "/jank_info", "proc_oplus_stats" },
	{ "proc", "/task_cpustats", "proc_oplus_stats" },
	{ "proc", "/task_info", "proc_oplus_stats" },
	{ "proc", "/theiaPwkReport", "proc_oplus_theia" },
	{ "proc", "/pwkMonitorParam", "proc_oplus_theia" },
	{ "proc", "/sau_pwknum", "proc_oplus_theia" },
	{ "proc", "/phoenix", "proc_oplus_theia" },
	{ "proc", "/shutdown_detect", "proc_oplus_theia" },
	{ "proc", "/blackSwitch", "proc_oplus_theia" },
	{ "proc", "/brightSwitch", "proc_oplus_theia" },
	{ "proc", "/game_opt", "proc_oplus_game" },
	{ "proc", "/game_mode", "proc_oplus_touch" },
	{ "proc", "/game_state", "proc_oplus_touch" },
	{ "proc", "/touchpanel", "proc_oplus_touch" },
	{ "proc", "/gesture_state", "proc_oplus_touch" },
	{ "proc", "/border_suppression", "proc_oplus_touch" },
	{ "proc", "/tp_report_rate_switch", "proc_oplus_touch" },
	{ "proc", "/tp_transient_report_rate_switch", "proc_oplus_touch" },
	{ "proc", "/oplus_hw_state", "proc_oplus_hw" },
	{ "proc", "/cpu_loading/curr_cpu_loading", "proc_oplus_hw" },
	{ "proc", "/mtk_mali/utilization", "proc_oplus_hw" },
	{ "proc", "/oplus_afs_config", "proc_oplus_afs" },
	{ "proc", "/oplusVersion", "proc_oplus_device" },
	{ "proc", "/devinfo", "proc_oplus_device" },
	{ "proc", "/opbootfrom", "proc_oplus_device" },
	{ "sysfs", "/devices/system/cpu/cpu0/cpufreq_health", "sysfs_oplus_cpu_health" },
	{ "sysfs", "/devices/system/cpu/cpu6/cpufreq_health", "sysfs_oplus_cpu_health" },
	{ "sysfs", "/devices/virtual/oplus_chg", "sysfs_batteryinfo" },
	{ "sysfs", "/devices/platform/charger/ADC_Charging_Current", "sysfs_vbus" },
	{ "sysfs", "/devices/platform/charger/Charging_mode", "sysfs_vbus" },
	{ "sysfs", "/devices/platform/charger/sc_tuisoc", "sysfs_batteryinfo" },
	{ "sysfs", "/devices/platform/charger/Rust_detect", "sysfs_batteryinfo" },
	{ "sysfs", "/devices/platform/1a000000.camisp_legacy/wakeup", "sysfs_wakeup" },
	{ "sysfs", "/devices/platform/soc/11017000.i2c/i2c-5/5-0053/wakeup", "sysfs_wakeup" },
	{ "sysfs", "/devices/platform/soc/10026000.pwrap/10026000.pwrap:mt6366/mt6358-rtc/wakeup", "sysfs_wakeup" },
	{ "sysfs", "/devices/platform/soc/11270000.ufshci/device_descriptor/specification_version", "sysfs_devices_block" },
	{ "sysfs", "/power/pm_freeze_timeout", "sysfs_power" },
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
/* Commands of /proc/perfmgr/perf_ioctl that are newer than the ROM's rules for it */
#define FPSGO(s, first, last) { s, "proc_perfmgr", "file", { "ioctl" }, first, last }
#define SEARCH(s, t) { s, t, "dir", { "search" } }
#define READ_FILE(s, t) { s, t, "file", { "open", "read", "getattr", "map" } }
#define USE_FILE(s, t) { s, t, "file", { "open", "read", "write", "getattr" } }
/* What the ROM lets its other apps do */
#define BOOST_APP(s) \
	SEARCH(s, "proc_frame_boost_ctrl"), USE_FILE(s, "proc_frame_boost_ctrl"), \
	SEARCH(s, "oplus_binder_proc"), USE_FILE(s, "oplus_binder_proc"), \
	FRAME_BOOST(s), THREAD_UX(s)
/* bringup/init.c gives Android its own fstab, in a tmpfs */
#define READ_FSTAB(s) \
	READ_FILE(s, "tmpfs"), \
	SEARCH(s, "sysfs_dt_firmware_android"), READ_FILE(s, "sysfs_dt_firmware_android")
/* and loop devices in place of misc, nvram and the like */
#define USE_LOOP(s) { s, "loop_device", "blk_file", { "open", "read", "write", "getattr", "ioctl" } }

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
	/* Everyone who draws asks FPSGO (0x671f) which of the frame's events it wants */
	FPSGO("appdomain", 0x671f, 0x671f),
	FPSGO("surfaceflinger", 0x671f, 0x671f),
	FPSGO("system_server", 0x671f, 0x671f),
	FPSGO("bootanim", 0x671f, 0x671f),
	FPSGO("cameraserver", 0x671f, 0x671f),
	FPSGO("hal_face_default", 0x671f, 0x671f),
	/* A game's buffers: taken from the queue, and who fills them */
	FPSGO("appdomain", 0x6717, 0x6717),
	FPSGO("appdomain", 0x6720, 0x6720),
	FPSGO("surfaceflinger", 0x6720, 0x6720),
	/* The time between two pictures of the display */
	FPSGO("surfaceflinger", 0x671d, 0x671d),
	SEARCH("oiface", "sysfs_fpsgo"),
	READ_FILE("oiface", "sysfs_fpsgo"),
	/* GPU load, for the thermal and performance services */
	{ "midasd", "sysfs_ged", "dir", { "search" } },
	{ "midasd", "sysfs_ged", "file", { "open", "read", "getattr" } },
	{ "hal_allocator_default", "sysfs_ged", "dir", { "search" } },
	{ "hal_allocator_default", "sysfs_ged", "file", { "open", "read", "getattr" } },

	BOOST_APP("permissioncontroller_app"),
	BOOST_APP("platform_app_36"),
	BOOST_APP("priv_app_36"),
	BOOST_APP("radio"),
	BOOST_APP("audioserver"),
	BOOST_APP("bootanim"),
	BOOST_APP("mediaserver"),
	SEARCH("hal_allocator_default", "proc_frame_boost_ctrl"),
	USE_FILE("hal_allocator_default", "proc_frame_boost_ctrl"),
	SEARCH("hal_allocator_default", "proc_oplus_sched"),
	READ_FILE("hal_allocator_default", "proc_oplus_sched"),

	/* Its files are for everyone, like the CPU's description */
	SEARCH("domain", "proc_oplus_device"),
	SEARCH("bspFwUpdate", "proc_devinfo_file"),
	READ_FILE("bspFwUpdate", "proc_devinfo_file"),
	SEARCH("criticallog", "proc_devinfo_file"),
	READ_FILE("criticallog", "proc_devinfo_file"),
	SEARCH("oplus_last_boot_reasons", "proc_devinfo_file"),
	READ_FILE("oplus_last_boot_reasons", "proc_devinfo_file"),
	SEARCH("oplus_system_debug", "proc_devinfo_file"),
	READ_FILE("oplus_system_debug", "proc_devinfo_file"),
	SEARCH("platform_app", "proc_devinfo_file"),
	READ_FILE("platform_app", "proc_devinfo_file"),
	SEARCH("surfaceflinger", "proc_devinfo_file"),
	READ_FILE("surfaceflinger", "proc_devinfo_file"),
	SEARCH("system_server", "proc_devinfo_file"),
	READ_FILE("system_server", "proc_devinfo_file"),
	SEARCH("vold", "proc_devinfo_file"),
	READ_FILE("vold", "proc_devinfo_file"),

	/* The OPlus services of a port all run in this domain */
	SEARCH("hal_allocator_default", "oplus_healthinfo_proc"),
	USE_FILE("hal_allocator_default", "oplus_healthinfo_proc"),
	SEARCH("hal_allocator_default", "proc_oplus_stats"),
	USE_FILE("hal_allocator_default", "proc_oplus_stats"),
	USE_FILE("hal_allocator_default", "proc_oplus_theia"),
	SEARCH("hal_allocator_default", "proc_oplus_game"),
	USE_FILE("hal_allocator_default", "proc_oplus_game"),
	SEARCH("hal_allocator_default", "proc_oplus_touch"),
	USE_FILE("hal_allocator_default", "proc_oplus_touch"),
	SEARCH("hal_allocator_default", "proc_devinfo_file"),
	READ_FILE("hal_allocator_default", "proc_devinfo_file"),
	READ_FILE("hal_allocator_default", "proc_uid_cputime_showstat"),
	SEARCH("hal_allocator_default", "sysfs_batteryinfo"),
	USE_FILE("hal_allocator_default", "sysfs_batteryinfo"),
	SEARCH("hal_allocator_default", "sysfs_therm"),
	READ_FILE("hal_allocator_default", "sysfs_therm"),
	READ_FILE("hal_allocator_default", "sysfs_fs_chg_file"),
	READ_FILE("hal_allocator_default", "sysfs_pump_express"),
	READ_FILE("hal_allocator_default", "sysfs_vbus"),
	USE_FILE("hal_allocator_default", "sysfs_aichg_file"),
	READ_FILE("hal_allocator_default", "proc_oplus_hw"),
	USE_FILE("hal_allocator_default", "proc_oplus_device"),
	READ_FILE("hal_allocator_default", "proc_version"),
	SEARCH("hal_allocator_default", "sysfs_leds"),
	READ_FILE("hal_allocator_default", "sysfs_backlight_file"),
	USE_FILE("hal_allocator_default", "sysfs_devices_system_cpu"),
	{ "hal_allocator_default", "nfc_device", "chr_file", { "open", "read", "write", "ioctl" } },

	/* Heat and battery */
	SEARCH("horae", "sysfs_therm"),
	READ_FILE("horae", "sysfs_therm"),
	{ "midasd", "sysfs_therm", "dir", { "open", "read", "search" } },
	READ_FILE("midasd", "sysfs_therm"),
	SEARCH("midasd", "sysfs_batteryinfo"),
	READ_FILE("midasd", "sysfs_batteryinfo"),
	SEARCH("stats", "sysfs_batteryinfo"),
	READ_FILE("stats", "sysfs_batteryinfo"),
	{ "stats", "sysfs_wakeup", "dir", { "open", "read", "search" } },
	READ_FILE("stats", "sysfs_wakeup"),
	SEARCH("system_app", "sysfs_batteryinfo"),
	READ_FILE("system_app", "sysfs_batteryinfo"),
	READ_FILE("system_server", "sysfs_batteryinfo"),
	READ_FILE("system_suspend", "sysfs_batteryinfo"),
	READ_FILE("system_suspend", "sysfs_wakeup"),
	SEARCH("system_app", "oplus_healthinfo_proc"),
	READ_FILE("system_app", "oplus_healthinfo_proc"),
	SEARCH("system_app", "proc_oplus_stats"),
	READ_FILE("system_app", "proc_oplus_stats"),
	SEARCH("system_server", "proc_oplus_stats"),
	USE_FILE("system_server", "proc_oplus_stats"),
	USE_FILE("system_server", "proc_oplus_theia"),
	SEARCH("system_server", "proc_oplus_sched"),
	USE_FILE("system_server", "proc_oplus_sched"),
	SEARCH("system_server", "proc_oplus_afs"),
	USE_FILE("system_server", "proc_oplus_afs"),
	{ "system_server", "proc_oplus_afs", "file", { "ioctl" }, 0x7101, 0x7102 },
	SEARCH("oiface", "proc_oplus_game"),
	USE_FILE("oiface", "proc_oplus_game"),
	SEARCH("oiface", "sysfs_batteryinfo"),
	READ_FILE("oiface", "sysfs_batteryinfo"),
	READ_FILE("oiface", "sysfs_chipid"),
	/* The game service puts the important threads of a game first */
	{ "hal_allocator_default", "untrusted_app_all", "process", { "setsched" } },
	SEARCH("surfaceflinger", "proc_oplus_game"),
	USE_FILE("surfaceflinger", "proc_oplus_game"),
	SEARCH("midasd", "proc_oplus_stats"),
	READ_FILE("midasd", "proc_oplus_stats"),
	SEARCH("midasd", "sysfs_oplus_cpu_health"),
	READ_FILE("midasd", "sysfs_oplus_cpu_health"),
	SEARCH("midasd", "proc_devinfo_file"),
	READ_FILE("midasd", "proc_devinfo_file"),
	READ_FILE("midasd", "sysfs_chipid"),

	/* Other files of this kernel */
	SEARCH("mtk_hal_audio", "sysfs_therm"),
	READ_FILE("mtk_hal_audio", "sysfs_therm"),
	USE_FILE("mtk_hal_power", "proc_watermark_scale_factor"),
	READ_FILE("system_server", "sysfs_vibrator"),
	READ_FILE("system_server", "sysfs_devices_block"),
	{ "mnld", "sysfs_backlight_file", "file", { "open", "read", "getattr", "watch" } },
	SEARCH("system_app", "sysfs_net"),
	READ_FILE("system_app", "sysfs_net"),
	SEARCH("platform_app", "sysfs_net"),
	READ_FILE("platform_app", "sysfs_net"),
	SEARCH("fsck", "sysfs_devices_block"),
	READ_FILE("fsck", "sysfs_devices_block"),
	{ "init", "sysfs_devices_block", "file", { "open", "write" } },
	{ "init", "sysfs_power", "file", { "open", "write" } },
	{ "init", "sysfs_backlight_file", "file", { "setattr" } },
	{ "init", "sysfs_fs_f2fs", "file", { "setattr" } },
	{ "init", "proc_oplus_theia", "file", { "setattr" } },
	{ "vendor_init", "proc_dirty", "file", { "open", "write" } },

	READ_FSTAB("aee_aedv"),
	READ_FSTAB("ccci_mdinit"),
	READ_FSTAB("chg_sence"),
	READ_FSTAB("fuelgauged_nvram"),
	READ_FSTAB("hal_bootctl_default"),
	READ_FSTAB("kcmdlinectrl"),
	READ_FSTAB("misctrl"),
	READ_FSTAB("mtk_hal_bluetooth"),
	READ_FSTAB("mtk_hal_nvramagent"),
	READ_FSTAB("mtk_hal_sensors"),
	READ_FSTAB("nvram_daemon"),
	USE_LOOP("fsck"),
	USE_LOOP("hal_bootctl_default"),
	USE_LOOP("init"),
	{ "init", "loop_device", "blk_file", { "ioctl" }, 0x4c00, 0x4c0a },
	USE_LOOP("kcmdlinectrl"),
	USE_LOOP("misctrl"),
	USE_LOOP("nvram_daemon"),
	/* Its helper runs as "kernel" and looks after USB */
	{ "kernel", "configfs", "dir", { "open", "read", "search" } },
	{ "kernel", "configfs", "file", { "open", "read" } },
	{ "kernel", "thermal_core_exec", "file", { "getattr" } },
};

static struct selinux_state *state;
static int (*reset_avc)(u32 seqno);
static void *(*find_symbol)(struct symtab *s, const char *name);
static struct avtab_node *(*find_node)(struct avtab *h, const struct avtab_key *key);
static struct avtab_node *(*add_node)(struct avtab *h, const struct avtab_key *key,
				      const struct avtab_datum *datum);
static int (*copy_bits)(struct ebitmap *dst, const struct ebitmap *src);
static int (*set_bit_in)(struct ebitmap *e, u32 bit, int value);
static struct sidtab_entry *(*find_entry)(struct sidtab *s, u32 sid);
static void (*destroy_bits)(struct ebitmap *e);
static int (*get_bit_in)(const struct ebitmap *e, u32 bit);
static int (*insert_symbol)(struct symtab *s, char *name, void *datum);
static const struct selinux_policy *done;
static u32 done_load;

static int added_types, added_labels, added_rules, added_trusted;
module_param(added_types, int, 0444);
module_param(added_labels, int, 0444);
module_param(added_rules, int, 0444);
module_param(added_trusted, int, 0444);

static __nocfi u32 type_value(struct policydb *p, const char *name)
{
	struct type_datum *t = find_symbol(&p->p_types, name);

	return t ? t->value : 0;
}

/* Every rule about the one type also for the other */
static __nocfi bool copy_rules(struct policydb *p, u32 from, u32 to)
{
	struct avtab_node *node;
	u32 i;

	for (i = 0; i < p->te_avtab.nslot; i++) {
		/* New ones go to other places or behind an equal key */
		for (node = p->te_avtab.htable[i]; node; node = node->next) {
			struct avtab_key key = node->key;

			if (key.target_type != from || key.specified & AVTAB_TYPE)
				continue;
			key.target_type = to;
			key.specified &= ~AVTAB_ENABLED;
			if (!add_node(&p->te_avtab, &key, &node->datum))
				return false;
			p->len += 64;
		}
	}
	return true;
}

/*
 * The tables are indexed by type number: make longer copies, publish them, and
 * raise the number of types last.
 */
static __nocfi void add_types(struct policydb *p)
{
	u32 n = p->p_types.nprim, max = n + ARRAY_SIZE(types), first = n;
	struct type_datum **structs = kvcalloc(max, sizeof(*structs), GFP_KERNEL);
	char **names = kvcalloc(max, sizeof(*names), GFP_KERNEL);
	struct ebitmap *attrs = kvcalloc(max, sizeof(*attrs), GFP_KERNEL);
	void *old[] = { p->type_val_to_struct, p->sym_val_to_name[SYM_TYPES],
			p->type_attr_map_array };
	int i;

	if (!structs || !names || !attrs) {
		kvfree(structs);
		kvfree(names);
		kvfree(attrs);
		return;
	}
	memcpy(structs, old[0], n * sizeof(*structs));
	memcpy(names, old[1], n * sizeof(*names));
	memcpy(attrs, old[2], n * sizeof(*attrs));

	for (i = 0; i < ARRAY_SIZE(types); i++) {
		u32 like = type_value(p, types[i].like);
		u32 extra = types[i].attribute ? type_value(p, types[i].attribute) : 0;
		struct type_datum *t;
		char *name;

		if (!like || type_value(p, types[i].name)) {
			pr_info("no type %s\n", types[i].name);
			continue;
		}
		t = kzalloc(sizeof(*t), GFP_KERNEL);
		name = kstrdup(types[i].name, GFP_KERNEL);
		if (!t || !name || copy_bits(&attrs[n], &attrs[like - 1]) ||
		    set_bit_in(&attrs[n], like - 1, 0) || set_bit_in(&attrs[n], n, 1) ||
		    (extra && set_bit_in(&attrs[n], extra - 1, 1))) {
			kfree(t);
			kfree(name);
			break;
		}
		t->value = n + 1;
		t->primary = 1;
		structs[n] = t;
		names[n] = name;
		if (insert_symbol(&p->p_types, name, t)) {
			kfree(t);
			kfree(name);
			break;
		}
		p->len += 512;
		n++;
	}
	smp_store_release(&p->type_val_to_struct, structs);
	smp_store_release(&p->sym_val_to_name[SYM_TYPES], names);
	smp_store_release(&p->type_attr_map_array, attrs);
	smp_store_release(&p->p_types.nprim, n);
	synchronize_rcu();
	for (i = 0; i < ARRAY_SIZE(old); i++)
		kvfree(old[i]);

	for (i = 0; i < ARRAY_SIZE(types); i++) {
		u32 new = type_value(p, types[i].name);

		if (new <= first)
			continue;
		if (copy_rules(p, type_value(p, types[i].like), new))
			added_types++;
		else
			pr_err("not all rules for %s\n", types[i].name);
	}
}

/*
 * The checks of the levels do not look up who has an attribute. Each has its own list
 * of types, so that a type has to be put in where the attribute is named.
 */
static __nocfi void trust(struct policydb *p)
{
	struct { u32 type, attribute; } who[ARRAY_SIZE(types) + 1];
	struct ebitmap *old;
	struct constraint_node *c;
	struct constraint_expr *e;
	int i, k, num = 0, used = 0, max = 4096;

	for (i = 0; i <= ARRAY_SIZE(types); i++) {
		bool service = i == ARRAY_SIZE(types);
		const char *attribute = service ? "mlstrustedsubject" : types[i].attribute;

		if (!attribute)
			continue;
		who[num].type = type_value(p, service ? TRUSTED_SERVICE : types[i].name);
		who[num].attribute = type_value(p, attribute);
		if (who[num].type && who[num].attribute)
			num++;
	}
	old = kvcalloc(max, sizeof(*old), GFP_KERNEL);
	if (!old)
		return;

	for (i = 0; i < p->p_classes.nprim; i++) {
		if (!p->class_val_to_struct[i])
			continue;
		for (c = p->class_val_to_struct[i]->constraints; c; c = c->next) {
			for (e = c->expr; e; e = e->next) {
				struct ebitmap new = {};
				bool changed = false;

				if (e->expr_type != CEXPR_NAMES || !(e->attr & CEXPR_TYPE) ||
				    !e->type_names || used == max)
					continue;
				for (k = 0; k < num; k++) {
					if (!get_bit_in(&e->type_names->types, who[k].attribute - 1) ||
					    get_bit_in(&e->names, who[k].type - 1))
						continue;
					if ((!changed && copy_bits(&new, &e->names)) ||
					    set_bit_in(&new, who[k].type - 1, 1)) {
						destroy_bits(&new);
						changed = false;
						break;
					}
					changed = true;
				}
				if (!changed)
					continue;
				/* A reader may see the new list with the old end: harmless */
				old[used++] = e->names;
				smp_store_release(&e->names.node, new.node);
				smp_store_release(&e->names.highbit, new.highbit);
				p->len += 64;
				added_trusted++;
			}
		}
	}
	if (used == max)
		pr_err("more level checks than expected\n");
	synchronize_rcu();
	for (i = 0; i < used; i++)
		destroy_bits(&old[i]);
	kvfree(old);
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

/*
 * When the policy is loaded again, files keep their old label as text, because
 * the new policy does not know our types yet. Turn that into a label again.
 */
static __nocfi void restore_labels(struct selinux_policy *policy)
{
	struct policydb *p = &policy->policydb;
	u32 sid, last = SECINITSID_NUM + READ_ONCE(policy->sidtab->count);
	struct genfs *g;
	int i;

	for (g = p->genfs; g && strcmp(g->fstype, "proc"); g = g->next)
		;
	if (!g || !g->head || g->head->context[0].range.level[0].cat.node ||
	    g->head->context[0].range.level[1].cat.node)
		return;

	for (sid = SECINITSID_NUM + 1; sid <= last; sid++) {
		struct context *c = &find_entry(policy->sidtab, sid)->context;
		char text[64];

		if (!c->len || !c->str)
			continue;
		for (i = 0; i < ARRAY_SIZE(types); i++) {
			snprintf(text, sizeof(text), ":object_r:%s:", types[i].name);
			if (!strstr(c->str, text))
				continue;
			c->type = type_value(p, types[i].name);
			if (!c->type)
				break;
			c->user = g->head->context[0].user;
			c->role = g->head->context[0].role;
			c->range = g->head->context[0].range;
			/* From here on it counts as a label and not as text */
			smp_store_release(&c->len, 0);
			break;
		}
	}

	/* Nobody reads the text any more. Left there, the next load would use it */
	synchronize_rcu();
	for (sid = SECINITSID_NUM + 1; sid <= last; sid++) {
		struct context *c = &find_entry(policy->sidtab, sid)->context;

		if (!c->len && c->str) {
			kfree(c->str);
			c->str = NULL;
		}
	}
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
	added_types = added_labels = added_rules = added_trusted = 0;
	add_types(p);
	trust(p);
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
	restore_labels(policy);
	/* Room for them when someone reads /sys/fs/selinux/policy */
	p->len += SZ_32K;
	pr_info("%d types, %d labels, %d rules, %d level checks\n", added_types, added_labels,
		added_rules, added_trusted);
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
	copy_bits = (void *)lookup("ebitmap_cpy");
	set_bit_in = (void *)lookup("ebitmap_set_bit");
	destroy_bits = (void *)lookup("ebitmap_destroy");
	get_bit_in = (void *)lookup("ebitmap_get_bit");
	insert_symbol = (void *)lookup("symtab_insert");
	find_entry = (void *)lookup("sidtab_search_entry_force");
	return state && reset_avc && find_symbol && find_node && add_node &&
	       copy_bits && set_bit_in && destroy_bits && get_bit_in &&
	       insert_symbol && find_entry ? 0 : -ENOENT;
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
