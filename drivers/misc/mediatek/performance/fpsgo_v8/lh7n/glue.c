// SPDX-License-Identifier: GPL-2.0
/*
 * FPSGO v8 without MediaTek's scheduler and without their closed fpsgo.ko.
 *
 * - The speed tables come from cpufreq and the kernel's CPU capacities.
 * - Priority goes to the OPlus sched assist, which runs the scheduler here.
 * - frame_logic.h replaces what the closed module calculates.
 * - The game to work on comes from game_opt, as the ROM has no service that
 *   tells v8 about it.
 */
#include <linux/arch_topology.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/module.h>
#include <linux/sched/task.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include "sched_assist/sa_common.h"
#include "fpsgo_frame_info.h"
#include "fpsgo_base.h"
#include "fpsgo_cpu_policy.h"
#include "fpsgo_usedext.h"
#include "fstb.h"
#include "xgf.h"
#include "lh7n/glue.h"
#include "lh7n/frame_logic.h"

/* ---- Speed and capacity ---- */

enum { X_OPP, X_CAP, X_FREQ };	/* as enum sugov_type */

static int nr_pol;
static int *nr_opp;
static unsigned int **opp_freq;	/* highest first */
static int cpu_pol[NR_CPUS];

static unsigned long freq_to_cap(int cpu, int pol, unsigned int freq)
{
	return DIV_ROUND_UP(arch_scale_cpu_capacity(cpu) * freq, opp_freq[pol][0]);
}

unsigned long pd_X2Y(int cpu, unsigned long in, int in_type, int out_type, bool quant, int caller)
{
	int pol, opp, n;

	if (cpu < 0 || cpu >= nr_cpu_ids || !nr_pol)
		return 0;
	pol = cpu_pol[cpu];
	n = nr_opp[pol];

	if (in_type == X_OPP) {
		opp = min_t(unsigned long, in, n - 1);
	} else {
		/* The slowest one that is enough */
		for (opp = n - 1; opp > 0; opp--)
			if ((in_type == X_FREQ ? opp_freq[pol][opp] :
			     freq_to_cap(cpu, pol, opp_freq[pol][opp])) >= in)
				break;
	}
	if (out_type == X_OPP)
		return opp;
	return out_type == X_FREQ ? opp_freq[pol][opp] : freq_to_cap(cpu, pol, opp_freq[pol][opp]);
}

unsigned int get_curr_cap(unsigned int cpu)
{
	return arch_scale_cpu_capacity(cpu) * arch_scale_freq_capacity(cpu) >> SCHED_CAPACITY_SHIFT;
}

int __init glue_init_speed(void)
{
	struct cpufreq_policy *p;
	int cpu, i, pol = -1;

	if (fpsgo_get_cpu_policy_num() <= 0 || fpsgo_get_cpu_opp_info(&nr_opp, &opp_freq))
		return -EPROBE_DEFER;
	for_each_possible_cpu(cpu) {
		p = cpufreq_cpu_get(cpu);
		if (!p)
			return -EPROBE_DEFER;
		if (cpumask_first(p->related_cpus) == cpu)
			pol++;
		cpufreq_cpu_put(p);
		if (pol < 0 || pol >= fpsgo_get_cpu_policy_num())
			return -EINVAL;
		cpu_pol[cpu] = pol;
	}
	for (i = 0; i <= pol; i++)
		if (nr_opp[i] <= 0 || !opp_freq[i][0])
			return -EINVAL;
	nr_pol = pol + 1;
	return 0;
}

/* ---- Priority ---- */

/* Not used by anyone else, so it also marks the threads that are ours */
#define GLUE_UX		(0x03000000 | SA_TYPE_LIGHT)

static void set_ux(int pid, bool on)
{
	struct task_struct *p;
	int ux;

	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	if (!p)
		return;

	/* A thread that already has priority from the ROM keeps it as it is */
	ux = oplus_get_ux_state(p);
	if (on && !(ux & SCHED_ASSIST_UX_MASK))
		oplus_set_ux_state_lock(p, GLUE_UX, -1, true);
	else if (!on && ux == GLUE_UX)
		oplus_set_ux_state_lock(p, 0, -1, true);
	put_task_struct(p);
}

void set_task_priority_based_vip_and_throttle(int pid, int prio, unsigned int throttle_time) { set_ux(pid, true); }
void unset_task_priority_based_vip(int pid) { set_ux(pid, false); }
void set_task_vvip(int pid) { set_ux(pid, true); }
void unset_task_vvip(int pid) { set_ux(pid, false); }

/* Sched assist picks the cores itself, and this chip can't split its L3 cache */
struct cpumask __cpu_pause_mask;
void turn_on_vip_in_gh(void) { }
void turn_off_vip_in_gh(void) { }
int set_gear_indices(int pid, int gear_start, int num_gear, int reverse) { return 0; }
int unset_gear_indices(int pid) { return 0; }
void set_task_ls(int pid) { }
void unset_task_ls(int pid) { }
void set_task_ls_prefer_cpus(int pid, unsigned int cpumask_val) { }
void unset_task_ls_prefer_cpus(int pid) { }
bool is_task_latency_sensitive(struct task_struct *p) { return false; }
int set_ct_task(int pid, bool set) { return 0; }

/* Filled by FPSGO for modules that don't exist here */
struct _SESSION;
int adpf_register_callback(int (*callback)(struct _SESSION *)) { return 0; }
void (*fpsgo_notify_fbt_is_boost_fp)(int fpsgo_is_boost);
int (*powerhal2fpsgo_get_fpsgo_frame_info_fp)(int max_num, unsigned long mask,
	int filter_bypass, int tgid, struct render_frame_info *frame_info_arr);

/* ---- CPU time and target of a frame ---- */

#define RING_EVENTS	8192
#define MAX_RENDER	16

struct render_state {
	int pid;
	unsigned long long buf, used, ema;
	struct fps_track fps;
};

static struct render_state render[MAX_RENDER];
static DEFINE_MUTEX(render_lock);

static struct render_state *get_render(int pid, unsigned long long buf)
{
	struct render_state *r = render;
	int i;

	for (i = 0; i < MAX_RENDER; i++) {
		if (render[i].pid == pid && render[i].buf == buf) {
			r = &render[i];
			goto out;
		}
		if (render[i].used < r->used)
			r = &render[i];
	}
	memset(r, 0, sizeof(*r));
	r->pid = pid;
	r->buf = buf;
out:
	r->used = fpsgo_get_time();
	return r;
}

static int app_of(int tid)
{
	struct task_struct *p;
	int uid = -1;

	rcu_read_lock();
	p = find_task_by_vpid(tid);
	if (p && !(p->flags & PF_KTHREAD))
		uid = from_kuid(&init_user_ns, task_uid(p));
	rcu_read_unlock();
	return uid;
}

static int is_own(int tid, int game)
{
	return game >= 0 && app_of(tid) == game;
}

static int est_runtime(int pid, unsigned long long bufID, int tgid, int spid,
	int max_dep_path_num, int max_dep_task_num,
	int ema2_enable, int latest_dep_frames, int ema1_dividend, int do_ex_sub,
	int *raw_dep_list, int *raw_dep_list_num, int max_raw_dep_list_num,
	int *dep_list, int *dep_list_num, int max_dep_list_num,
	int *spid_list, int spid_list_num,
	unsigned long long *raw_t_cpu, unsigned long long *ema_t_cpu,
	unsigned long long *deq_t_cpu, unsigned long long *enq_t_cpu,
	unsigned long long t_dequeue_start, unsigned long long t_dequeue_end,
	unsigned long long t_enqueue_start, unsigned long long t_enqueue_end,
	unsigned long long prev_queue_end_ts, unsigned long long cur_queue_end_ts)
{
	struct frame_times t = {
		.start = prev_queue_end_ts, .end = cur_queue_end_ts,
		.deq_start = t_dequeue_start, .deq_end = t_dequeue_end,
		.enq_start = t_enqueue_start, .enq_end = t_enqueue_end,
	};
	struct render_state *r;
	struct frame_cpu c;
	unsigned long long most;
	int game = app_of(pid);
	int newest = xgf_atomic_read(1) - 1;
	int w = clamp(ema1_dividend, 1, 10);

	/* Longer than a pause: not one frame */
	if (t.end <= t.start || t.end - t.start > FL_PAUSE)
		return -ERANGE;
	if (newest < 0 || newest >= RING_EVENTS)
		newest = RING_EVENTS - 1;
	if (frame_cpu_time(xgf_event_buffer, RING_EVENTS, newest, pid, &t, is_own, game,
			   &c, dep_list, max_dep_list_num))
		return -ENODATA;
	if (do_ex_sub)
		c.run -= c.deq;
	most = frame_busiest(xgf_event_buffer, RING_EVENTS, newest, &t, is_own, game,
			     &c, dep_list, max_dep_list_num);
	c.run = max(c.run, most);
	*dep_list_num = c.ndep;

	mutex_lock(&render_lock);
	r = get_render(pid, bufID);
	r->ema = r->ema ? div_u64(c.run * w + r->ema * (10 - w), 10) : c.run;
	*ema_t_cpu = r->ema;
	mutex_unlock(&render_lock);

	*raw_t_cpu = c.run;
	*deq_t_cpu = c.deq;
	*enq_t_cpu = c.enq;
	return 1;
}

static void forget_render(int pid, unsigned long long bufID)
{
	int i;

	mutex_lock(&render_lock);
	for (i = 0; i < MAX_RENDER; i++)
		if (render[i].pid == pid && render[i].buf == bufID)
			memset(&render[i], 0, sizeof(render[i]));
	mutex_unlock(&render_lock);
}

static int target_fps(int pid, unsigned long long bufID, int tgid,
	int dfps_ceiling, int max_dep_path_num, int max_dep_task_num,
	int *target_fps_margin, int *ctrl_fps_tid, int *ctrl_fps_flag,
	unsigned long long cur_queue_end_ts, int eara_is_active, int detect_mode)
{
	int fps;

	mutex_lock(&render_lock);
	fps = fps_target(&get_render(pid, bufID)->fps, cur_queue_end_ts, dfps_ceiling);
	mutex_unlock(&render_lock);
	*target_fps_margin = 0;
	return fps;
}

/* ---- The game ---- */

extern pid_t game_pid;			/* game_opt */
extern atomic_t have_valid_game_pid;

static bool follow_game = true;
module_param(follow_game, bool, 0644);
MODULE_PARM_DESC(follow_game, "Work on the game that game_opt knows");

static int cur_game;

static void switch_game(int tgid, bool on)
{
	struct fpsgo_boost_attr attr;

	fpsgo_reset_attr(&attr);
	attr.aa_enable_by_pid = 1;
	attr.rescue_enable_by_pid = 1;

	fpsgo_com_set_game(tgid, on);
	fstb_set_game(tgid, on);
	xgf_set_game(tgid, on);
	set_fpsgo_attr(0, tgid, on, &attr);
	switch_fpsgo_control(0, tgid, on, 0);
}

static void game_work_fn(struct work_struct *w);
static DECLARE_DEFERRABLE_WORK(game_work, game_work_fn);

static void game_work_fn(struct work_struct *w)
{
	int now = 0;

	if (READ_ONCE(follow_game) && atomic_read(&have_valid_game_pid))
		now = max(READ_ONCE(game_pid), 0);
	if (now != cur_game) {
		if (cur_game)
			switch_game(cur_game, false);
		if (now)
			switch_game(now, true);
		cur_game = now;
	}
	schedule_delayed_work(&game_work, HZ);
}

int __init glue_init(void)
{
	xgf_event_buffer = vzalloc(array_size(RING_EVENTS, sizeof(*xgf_event_buffer)));
	fstb_event_buffer = vzalloc(array_size(16, sizeof(*fstb_event_buffer)));
	if (!xgf_event_buffer || !fstb_event_buffer) {
		vfree(xgf_event_buffer);
		vfree(fstb_event_buffer);
		xgf_event_buffer = fstb_event_buffer = NULL;
		return -ENOMEM;
	}
	xgf_event_buffer_size = RING_EVENTS;
	fstb_event_buffer_size = 16;
	xgf_est_runtime_fp = est_runtime;
	xgf_delete_render_info_fp = forget_render;
	fstb_get_target_fps_fp = target_fps;
	notify_xgf_ko_ready();
	schedule_delayed_work(&game_work, HZ);
	return 0;
}

/* First: the rest of the module stops afterwards */
void glue_exit(void)
{
	cancel_delayed_work_sync(&game_work);
	if (cur_game)
		switch_game(cur_game, false);
}

/* Last: nothing records or calculates any more */
void glue_free(void)
{
	tracepoint_synchronize_unregister();
	vfree(xgf_event_buffer);
	vfree(fstb_event_buffer);
}
