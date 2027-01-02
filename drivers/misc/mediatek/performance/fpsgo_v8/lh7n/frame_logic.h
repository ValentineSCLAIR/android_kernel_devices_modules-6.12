/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The two calculations of FPSGO that MediaTek ships as a closed module: how
 * much CPU time a frame took, and which frame rate a game aims for.
 *
 * No kernel calls in here, so that it can be tested as a normal program.
 */
#ifndef LH7N_FRAME_LOGIC_H
#define LH7N_FRAME_LOGIC_H

struct frame_times {
	unsigned long long start, end;		/* queueBuffer to queueBuffer */
	unsigned long long deq_start, deq_end;
	unsigned long long enq_start, enq_end;
};

struct frame_cpu {
	unsigned long long run, deq, enq;	/* ns */
	int ndep, events;
};

/* Is this thread a part of the game? */
typedef int (*fl_own_fn)(int tid, int game);

static inline unsigned long long fl_overlap(unsigned long long a, unsigned long long b,
					    unsigned long long x, unsigned long long y)
{
	unsigned long long s = a > x ? a : x, e = b < y ? b : y;

	return e > s ? e - s : 0;
}

static inline void fl_add(struct frame_cpu *out, const struct frame_times *t, int tid,
			  unsigned long long from, unsigned long long to, int *dep, int max_dep)
{
	int i;

	if (from < t->start)
		from = t->start;
	if (to <= from)
		return;
	out->run += to - from;
	out->deq += fl_overlap(from, to, t->deq_start, t->deq_end);
	out->enq += fl_overlap(from, to, t->enq_start, t->enq_end);

	for (i = 0; i < out->ndep; i++)
		if (dep[i] == tid)
			return;
	if (out->ndep < max_dep)
		dep[out->ndep++] = tid;
}

#define FL_CHAIN	16

static inline int fl_find(const int *list, int n, int tid)
{
	while (--n >= 0 && list[n] != tid)
		;
	return n;
}

/*
 * Go back in time from the end of the frame. While the thread runs, its time
 * counts. Where it was woken by another thread, that one is what the frame
 * waited for, so continue there. Waiting for an interrupt (a timer, the
 * display) is not CPU time. Before such a wait, the frame was in the hands of
 * whichever thread of the chain went to sleep last, so go on with that one: a
 * thread that only passes the interrupt on may not have run since the frame
 * before. Another app, mostly the display, is waited for in the same way: its
 * work is not the game's.
 *
 * Returns 0, or -1 if the events don't reach back to the start of the frame.
 */
static inline int frame_cpu_time(const struct fpsgo_trace_event *ring, int size, int newest,
				 int tid, const struct frame_times *t, fl_own_fn own, int game,
				 struct frame_cpu *out, int *dep, int max_dep)
{
	unsigned long long run_end = t->end, last = t->end;
	unsigned int in_irq = 0;
	int chain[FL_CHAIN], waiting = 0;	/* who waits for tid */
	int running = 1, hw = 0, old = 0, n, i, w;

	out->run = out->deq = out->enq = 0;
	out->ndep = out->events = 0;

	for (n = 0, i = newest; n < size; n++, i = i ? i - 1 : size - 1) {
		struct fpsgo_trace_event e = ring[i];

		if (!e.ts)
			return -1;
		if (e.ts > t->end) {
			/* Newer than what was already seen: overwritten meanwhile */
			if (last != t->end && e.ts > last + 1000000)
				return -1;
			continue;
		}
		if (e.ts <= t->start) {
			/*
			 * A CPU takes its slot before it writes it, so a few
			 * of them can still hold events from a round before.
			 */
			if (++old <= 32)
				continue;
			if (running)
				fl_add(out, t, tid, t->start, run_end, dep, max_dep);
			out->events = n;
			return 0;
		}
		last = e.ts;
		old = 0;

		switch (e.event) {
		case IRQ_EXIT:
			in_irq |= 1u << (e.cpu & 31);
			break;
		case IRQ_ENTRY:
			in_irq &= ~(1u << (e.cpu & 31));
			break;
		case SCHED_SWITCH:	/* pid: next, note: previous */
			if (running && e.pid == tid) {
				fl_add(out, t, tid, e.ts, run_end, dep, max_dep);
				running = 0;
			} else if (e.note == tid) {
				run_end = e.ts;
				running = 1;
				hw = 0;
			} else if (hw) {
				w = fl_find(chain, waiting, e.note);
				if (w < 0)
					break;
				waiting = w;
				tid = e.note;
				run_end = e.ts;
				running = 1;
				hw = 0;
			}
			break;
		case SCHED_WAKING:	/* pid: woken, note: who did it */
			if (running || hw || e.pid != tid)
				break;
			if (e.note <= 0 || e.note == tid || (in_irq & (1u << (e.cpu & 31))) ||
			    !own(e.note, game)) {
				hw = 1;
				break;
			}
			if (waiting < FL_CHAIN)
				chain[waiting++] = tid;
			w = fl_find(chain, waiting, e.note);
			if (w >= 0)
				waiting = w;
			tid = e.note;
			run_end = e.ts;
			running = 1;
			break;
		}
	}
	return -1;
}

#define FL_PARTNER	16

/*
 * When a game keeps up, its threads work side by side and the one that draws
 * only waits for the display. What it hands to another thread in each frame
 * must still be done within a frame, so look for the busiest thread among those
 * of frame_cpu_time() and the ones they woke. A thread that just keeps running,
 * as for loading, is not woken and doesn't count.
 *
 * Returns its time and adds it to the list. Call it after frame_cpu_time().
 */
static inline unsigned long long frame_busiest(const struct fpsgo_trace_event *ring, int size,
					       int newest, const struct frame_times *t,
					       fl_own_fn own, int game,
					       struct frame_cpu *out, int *dep, int max_dep)
{
	unsigned long long end[FL_PARTNER], run[FL_PARTNER];
	int tid[FL_PARTNER], on[FL_PARTNER];	/* -1: not seen yet */
	unsigned int in_irq = 0;
	int num = 0, top = 0, n, i, w;

	for (i = 0; i < out->ndep && num < FL_PARTNER; i++)
		tid[num++] = dep[i];

	for (n = 0, i = newest; n < out->events; n++, i = i ? i - 1 : size - 1) {
		struct fpsgo_trace_event e = ring[i];

		if (e.ts > t->end || e.ts <= t->start)
			continue;
		if (e.event == IRQ_EXIT)
			in_irq |= 1u << (e.cpu & 31);
		else if (e.event == IRQ_ENTRY)
			in_irq &= ~(1u << (e.cpu & 31));
		else if (e.event == SCHED_WAKING && num < FL_PARTNER && e.pid > 0 &&
			 !(in_irq & (1u << (e.cpu & 31))) &&
			 fl_find(dep, out->ndep, e.note) >= 0 &&
			 fl_find(tid, num, e.pid) < 0 && own(e.pid, game))
			tid[num++] = e.pid;
	}
	if (!num)
		return 0;
	for (i = 0; i < num; i++) {
		run[i] = 0;
		on[i] = -1;
		end[i] = t->end;
	}

	for (n = 0, i = newest; n < out->events; n++, i = i ? i - 1 : size - 1) {
		struct fpsgo_trace_event e = ring[i];

		if (e.event != SCHED_SWITCH || e.ts > t->end || e.ts <= t->start)
			continue;
		w = fl_find(tid, num, e.pid);
		if (w >= 0 && on[w] && end[w] > e.ts) {
			run[w] += end[w] - e.ts;
			on[w] = 0;
		}
		w = fl_find(tid, num, e.note);
		if (w >= 0) {
			end[w] = e.ts;
			on[w] = 1;
		}
	}
	for (i = 0; i < num; i++) {
		if (on[i] > 0)
			run[i] += end[i] - t->start;
		if (run[i] > run[top])
			top = i;
	}
	if (run[top] && fl_find(dep, out->ndep, tid[top]) < 0 && out->ndep < max_dep)
		dep[out->ndep++] = tid[top];
	return run[top];
}

#define FL_WINDOW	500000000ULL	/* ns */
#define FL_PAUSE	200000000ULL
#define FL_STABLE	4		/* windows before aiming lower */
#define FL_PROBE	30		/* windows between two tries of a higher rate */

struct fps_track {
	unsigned long long win, last, avg;	/* avg: a frame of the last window */
	int frames, even, cand, cand_n, target, age, probe, known;
};

static const int fl_rates[] = { 24, 30, 40, 45, 48, 60, 72, 90, 120, 144 };
#define FL_RATES ((int)(sizeof(fl_rates) / sizeof(fl_rates[0])))

/* The next rate above @fps, or 0 */
static inline int fl_above(int fps)
{
	int i;

	for (i = 0; i < FL_RATES; i++)
		if (fl_rates[i] > fps)
			return fl_rates[i];
	return 0;
}

/*
 * A game that limits itself to 60 on a 120 Hz screen must not be boosted
 * towards 120. Follow a higher rate at once, and a lower one only after it
 * was steady: uneven frames mean that the game can't keep up, which is when
 * it needs the boost. Only at the start one steady window is enough, or a
 * 30 fps game gets the full boost for two seconds. As too low a target would
 * hold a game back, try the next rate for a moment from time to time.
 */
static inline int fps_target(struct fps_track *s, unsigned long long ts, int ceiling)
{
	unsigned long long len;
	int fps10, snap = 0, even = 1, i;

	if (ceiling <= 0)
		ceiling = 60;
	if (!s->target || ts < s->last || ts - s->last > FL_PAUSE) {
		if (!s->target)
			s->target = ceiling;
		s->win = s->last = ts;
		s->avg = 0;
		s->frames = s->even = s->cand_n = s->probe = 0;
		goto out;
	}
	len = ts - s->last;
	if (!s->avg)
		s->avg = len;
	if (len * 5 >= s->avg * 4 && len * 5 <= s->avg * 6)
		s->even++;
	s->last = ts;
	s->frames++;
	len = ts - s->win;
	if (len < FL_WINDOW)
		goto out;

	fps10 = (int)((s->frames * 10000ULL + (len / 2000000)) / (len / 1000000));
	s->win = ts;
	s->age++;

	for (i = 0; i < FL_RATES; i++)
		if (fps10 * 100 >= fl_rates[i] * 970 && fps10 * 100 <= fl_rates[i] * 1030)
			snap = fl_rates[i];
	/* 16 and 33 ms in turn are 40 fps too, but not on purpose */
	if (s->even * 10 < s->frames * 8)
		even = 0;
	s->avg = len / s->frames;
	s->frames = s->even = 0;

	if (snap && even && snap == s->cand) {
		s->cand_n++;
	} else {
		s->cand = snap;
		s->cand_n = snap && even;
	}

	if (snap && even && snap >= s->target)
		s->known = 1;
	if (fps10 * 100 > s->target * 1030) {
		i = snap ? snap : fl_above(fps10 / 10);
		s->target = i ? i : ceiling;
		s->age = s->probe = 0;
	} else if (s->probe) {
		s->age = s->probe = 0;
	} else if (snap && snap < s->target && s->cand_n >= (s->known ? FL_STABLE : 1)) {
		s->target = snap;
		s->known = 1;
		s->age = 0;
	} else if (s->target < ceiling && s->age >= FL_PROBE) {
		s->probe = 1;
	}
out:
	if (s->target > ceiling)
		s->target = ceiling;
	i = s->probe ? fl_above(s->target) : s->target;
	return i && i < ceiling ? i : ceiling;
}

#endif
