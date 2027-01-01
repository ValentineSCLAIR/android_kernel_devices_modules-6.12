// SPDX-License-Identifier: GPL-2.0-only
/*
 * Helps a game over a late frame. The GPU driver tells when a frame is finished; if
 * the next one of the running game does not come in time, the CPUs speed up until the
 * game is back on time. No service has to report the frames, as early_detect needs.
 *
 * /proc/game_opt/frame_info shows what it does, writing 0 or 1 turns it off or on.
 */

#include <linux/hrtimer.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#include "game_ctrl.h"

/* In ged: a frame of buffer queue "bq" is finished, t_gpu in ns or -1 */
extern void (*ged_kpi_output_gfx_info2_fp)(long long t_gpu, unsigned int cur_freq,
					   unsigned int cur_max_freq, u64 bq);

#define PAUSE_NS	(250 * NSEC_PER_MSEC)	/* No frame for so long: not a late frame */
#define BOOST_MAX_NS	(100 * NSEC_PER_MSEC)	/* Longest boost without a new frame */
#define BOOST_SEC_NS	(300 * NSEC_PER_MSEC)	/* Most of it per second: more only makes heat */
#define WARMUP_FRAMES	10
#define OTHER_FRAMES	8

static DEFINE_SPINLOCK(frame_lock);
static struct {
	pid_t pid;
	u64 bq;			/* The surface that is followed */
	int other;		/* Frames of other surfaces since its last one */
	u64 last;
	u64 avg;		/* Usual time between two frames */
	unsigned int run;	/* Frames since the last pause */
	unsigned int on_time;
	bool stalled;		/* The timer ran out for the current frame */
	u64 deadline;
	long long t_gpu;
	unsigned int gpu_khz;
	u64 sec_start;
	unsigned int sec_frames;
	unsigned int fps10;
	u64 boost_start;
	u64 boost_used;		/* In this second, without the running one */
	u64 frames, late, boosts;
} st;

static bool enabled = true;
static bool boost;
static struct hrtimer late_timer;
static struct kthread_worker *worker;

static void boost_fn(struct kthread_work *work)
{
	game_opt_frame_boost(READ_ONCE(boost));
}
static DEFINE_KTHREAD_WORK(boost_work, boost_fn);

/* These three with frame_lock */
static bool boost_used_up(u64 now)
{
	return st.boost_used + (boost ? now - st.boost_start : 0) >= BOOST_SEC_NS;
}

static void set_boost(bool on, u64 now)
{
	if (boost == on)
		return;
	WRITE_ONCE(boost, on);
	if (on) {
		st.boosts++;
		st.boost_start = now;
	} else {
		st.boost_used += now - st.boost_start;
	}
	kthread_queue_work(worker, &boost_work);
}

static void arm(u64 deadline)
{
	st.deadline = deadline;
	hrtimer_start(&late_timer, ns_to_ktime(deadline), HRTIMER_MODE_ABS);
}

static enum hrtimer_restart late_fn(struct hrtimer *timer)
{
	u64 now = ktime_get_ns();
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	/* A frame that came at the same moment has set a new deadline */
	if (!st.deadline || now < st.deadline)
		goto unlock;
	if (!enabled || st.stalled) {
		/* The game stands still, loads or is gone */
		set_boost(false, now);
		goto unlock;
	}
	st.stalled = true;
	st.on_time = 0;
	/* Faster CPUs do not help a game that waits for the GPU */
	if ((st.t_gpu <= 0 || (u64)st.t_gpu < st.avg * 9 / 10) && !boost_used_up(now))
		set_boost(true, now);
	arm(now + BOOST_MAX_NS);
unlock:
	spin_unlock_irqrestore(&frame_lock, flags);
	return HRTIMER_NORESTART;
}

static void frame_done(long long t_gpu, unsigned int cur_freq, unsigned int cur_max_freq, u64 bq)
{
	/* A buffer queue's id starts with the process that made it */
	pid_t pid = bq >> 32;
	unsigned long flags;
	u64 now, dt;

	if (!READ_ONCE(enabled) || !atomic_read(&have_valid_game_pid) || pid != READ_ONCE(game_pid))
		return;

	now = ktime_get_ns();
	spin_lock_irqsave(&frame_lock, flags);

	if (pid != st.pid) {
		set_boost(false, now);
		memset(&st, 0, sizeof(st));
		st.pid = pid;
		st.bq = bq;
	}
	if (bq != st.bq) {
		if (++st.other < OTHER_FRAMES)
			goto unlock;
		/* The game draws on another surface now */
		st.bq = bq;
		st.run = 0;
		st.last = 0;
		st.deadline = 0;
	}
	st.other = 0;
	st.t_gpu = t_gpu;
	st.gpu_khz = cur_freq;
	st.frames++;

	st.sec_frames++;
	if (now - st.sec_start >= NSEC_PER_SEC) {
		dt = now - st.sec_start;
		st.fps10 = dt < 2 * NSEC_PER_SEC ?
			div64_u64(st.sec_frames * 10ULL * NSEC_PER_SEC, dt) : 0;
		st.sec_start = now;
		st.boost_start = now;
		st.boost_used = 0;
		st.sec_frames = 0;
	}

	dt = now - st.last;
	st.last = now;
	if (dt > PAUSE_NS) {
		st.run = 0;
		st.avg = 0;
	} else {
		st.avg = st.avg ? (st.avg * 7 + dt) / 8 : dt;
		st.run++;
	}

	if (st.stalled)
		st.late++;
	else
		st.on_time++;
	st.stalled = false;
	if (!st.run || st.on_time >= 2 || boost_used_up(now))
		set_boost(false, now);

	if (st.run >= WARMUP_FRAMES)
		arm(now + st.avg + max_t(u64, st.avg / 4, 2 * NSEC_PER_MSEC));
	else if (boost)
		arm(now + BOOST_MAX_NS);
unlock:
	spin_unlock_irqrestore(&frame_lock, flags);
}

static int frame_info_show(struct seq_file *m, void *v)
{
	unsigned long flags;
	typeof(st) s;
	bool b;

	spin_lock_irqsave(&frame_lock, flags);
	s = st;
	b = boost;
	spin_unlock_irqrestore(&frame_lock, flags);

	if (ktime_get_ns() - s.last > 2 * NSEC_PER_SEC)
		s.fps10 = 0;
	seq_printf(m, "enabled=%d pid=%d fps=%u.%u frames=%llu late=%llu boosts=%llu boost=%d gpu_us=%lld gpu_khz=%u\n",
		   enabled, s.pid, s.fps10 / 10, s.fps10 % 10, s.frames, s.late, s.boosts, b,
		   s.t_gpu > 0 ? div_s64(s.t_gpu, 1000) : -1, s.gpu_khz);
	return 0;
}

static int frame_info_open(struct inode *inode, struct file *file)
{
	return single_open(file, frame_info_show, NULL);
}

static ssize_t frame_info_write(struct file *file, const char __user *buf,
	size_t count, loff_t *ppos)
{
	unsigned long flags;
	bool on;
	int ret;

	ret = kstrtobool_from_user(buf, count, &on);
	if (ret)
		return ret;

	spin_lock_irqsave(&frame_lock, flags);
	WRITE_ONCE(enabled, on);
	if (!on)
		set_boost(false, ktime_get_ns());
	spin_unlock_irqrestore(&frame_lock, flags);
	return count;
}

static const struct proc_ops frame_info_ops = {
	.proc_open	= frame_info_open,
	.proc_read	= seq_read,
	.proc_write	= frame_info_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init game_frame_init(void)
{
	if (!game_opt_dir)
		return -ENODEV;

	worker = kthread_create_worker(0, "game_frame");
	if (IS_ERR(worker))
		return PTR_ERR(worker);
	sched_set_fifo(worker->task);

	hrtimer_init(&late_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	late_timer.function = late_fn;

	proc_create("frame_info", 0664, game_opt_dir, &frame_info_ops);
	WRITE_ONCE(ged_kpi_output_gfx_info2_fp, frame_done);
	return 0;
}
/* No exit: the GPU driver may be in frame_done() at any time */
module_init(game_frame_init);
MODULE_DESCRIPTION("CPU boost for late frames of the running game");
MODULE_LICENSE("GPL");
