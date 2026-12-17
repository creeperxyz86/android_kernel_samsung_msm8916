// SPDX-License-Identifier: GPL-2.0
/*
 * Pressure stall information for CPU, memory and IO
 *
 * Copyright (c) 2018 Facebook, Inc.
 * Author: Johannes Weiner <hannes@cmpxchg.org>
 * Backported to Linux 3.10 for Android LMKD compatibility.
 */

#include <linux/sched.h>
#include <linux/psi.h>
#include <linux/seq_file.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/init.h>

#include "sched.h"

/*
 * Sampling frequency in nanoseconds (2s intervals, matching LOAD_FREQ style).
 */
#define PSI_FREQ		(2 * HZ + 1)	/* 2 sec intervals */
#define PSI_PERIOD_NS		(2ULL * NSEC_PER_SEC)

/*
 * Exponential decay constants for 10s, 60s, and 300s over 2s sampling:
 *   EXP_n = 2048 * exp(-2 / n)
 */
#define EXP_10S			1677		/* 1/exp(2s/10s) */
#define EXP_60S			1981		/* 1/exp(2s/60s) */
#define EXP_300S		2037		/* 1/exp(2s/300s) */

/*
 * Trigger window bounds and polling granularity.
 */
#define WINDOW_MIN_US		500000		/* Min window size is 500ms */
#define WINDOW_MAX_US		10000000	/* Max window size is 10s */
#define UPDATES_PER_WINDOW	10		/* 10 updates per window */

#define LOAD_INT(x)		((x) >> FSHIFT)
#define LOAD_FRAC(x)		LOAD_INT(((x) & (FIXED_1 - 1)) * 100)

bool psi_disabled __read_mostly = IS_ENABLED(CONFIG_PSI_DEFAULT_DISABLED);

static int __init setup_psi(char *str)
{
	bool val;

	if (!strtobool(str, &val))
		psi_disabled = !val;
	return 1;
}
__setup("psi=", setup_psi);

static DEFINE_PER_CPU(struct psi_group_cpu, system_group_pcpu);
struct psi_group psi_system;

static void psi_avgs_work(struct work_struct *work);
static enum hrtimer_restart psi_poll_timer_fn(struct hrtimer *timer);

static bool test_state(unsigned int *tasks, enum psi_states state)
{
	switch (state) {
	case PSI_IO_SOME:
		return tasks[NR_IOWAIT] != 0;
	case PSI_IO_FULL:
		return tasks[NR_IOWAIT] && !tasks[NR_RUNNING];
	case PSI_MEM_SOME:
		return tasks[NR_MEMSTALL] != 0;
	case PSI_MEM_FULL:
		return tasks[NR_MEMSTALL] &&
			(!tasks[NR_RUNNING] ||
			 (tasks[NR_MEMSTALL_RUNNING] &&
			  tasks[NR_RUNNING] == 1));
	case PSI_CPU_SOME:
		return tasks[NR_RUNNING] > tasks[NR_ONCPU];
	case PSI_NONIDLE:
		return tasks[NR_IOWAIT] || tasks[NR_MEMSTALL] ||
			tasks[NR_RUNNING];
	default:
		return false;
	}
}

static void get_recent_times_u64(struct psi_group *group, int cpu,
				 enum psi_aggregators aggregator,
				 u64 *times, u32 *pchanged_states, u64 now)
{
	struct psi_group_cpu *groupc = per_cpu_ptr(group->pcpu, cpu);
	u64 state_start;
	enum psi_states s;
	unsigned int seq;
	u32 state_mask;

	*pchanged_states = 0;

	do {
		seq = read_seqcount_begin(&groupc->seq);
		memcpy(times, groupc->times, sizeof(groupc->times));
		state_mask = groupc->state_mask;
		state_start = groupc->state_start;
	} while (read_seqcount_retry(&groupc->seq, seq));

	for (s = 0; s < NR_PSI_STATES; s++) {
		u64 delta;

		if ((state_mask & (1 << s)) && now > state_start)
			times[s] += now - state_start;

		delta = times[s] - groupc->times_prev[aggregator][s];
		groupc->times_prev[aggregator][s] = times[s];
		times[s] = delta;
		if (delta)
			*pchanged_states |= (1 << s);
	}
}

static void calc_avgs(unsigned long avg[3], int missed_periods,
		      u64 time, u64 period)
{
	unsigned long pct;

	/* Fill in zeroes for missed idle periods */
	if (missed_periods) {
		avg[0] = calc_load_n(avg[0], EXP_10S, 0, missed_periods);
		avg[1] = calc_load_n(avg[1], EXP_60S, 0, missed_periods);
		avg[2] = calc_load_n(avg[2], EXP_300S, 0, missed_periods);
	}

	/* Sample the most recent finished period */
	pct = div64_u64(time * 100, period);
	pct *= FIXED_1;
	avg[0] = calc_load(avg[0], EXP_10S, pct);
	avg[1] = calc_load(avg[1], EXP_60S, pct);
	avg[2] = calc_load(avg[2], EXP_300S, pct);
}

static void collect_percpu_times(struct psi_group *group,
				 enum psi_aggregators aggregator,
				 u32 *pchanged_states)
{
	u64 cpu_deltas[NR_CPUS][NR_PSI_STATES];
	u64 nonidle_total = 0;
	u64 now = sched_clock();
	u32 changed_states = 0;
	u64 total_denom;
	int shift = 0;
	int cpu;
	int s;

	for_each_possible_cpu(cpu) {
		u32 cpu_changed = 0;

		get_recent_times_u64(group, cpu, aggregator, cpu_deltas[cpu],
				     &cpu_changed, now);
		changed_states |= cpu_changed;
		nonidle_total += cpu_deltas[cpu][PSI_NONIDLE];
	}

	if (!nonidle_total)
		goto out;

	total_denom = nonidle_total;
	while (total_denom >= (1ULL << 46)) {
		total_denom >>= 1;
		shift++;
	}

	for_each_possible_cpu(cpu) {
		u64 nonidle = cpu_deltas[cpu][PSI_NONIDLE] >> shift;
		u64 weight;

		if (!nonidle)
			continue;

		/* Fixed-point weight in [0, 65536] avoiding u64 overflow */
		weight = div64_u64(nonidle << 16, total_denom);

		for (s = 0; s < PSI_NONIDLE; s++) {
			u64 d = cpu_deltas[cpu][s];
			u64 weighted;

			if (!d)
				continue;

			weighted = ((d >> 16) * weight) +
				   (((d & 0xffff) * weight) >> 16);
			group->total[aggregator][s] += weighted;
		}
	}

out:
	if (pchanged_states)
		*pchanged_states = changed_states;
}

static u64 update_averages(struct psi_group *group, u64 now)
{
	unsigned long missed_periods = 0;
	u64 expires, period;
	u64 avg_next_update = group->avg_next_update;
	int s;

	/* Compute new avg_next_update and missed periods */
	expires = avg_next_update;
	if (now - avg_next_update >= PSI_PERIOD_NS)
		missed_periods = div64_u64(now - avg_next_update, PSI_PERIOD_NS);

	/*
	 * The periodic clock tick can get delayed by timer coalescing or
	 * system load; adjust next_update based on the aligned grid.
	 */
	avg_next_update = expires + ((1 + missed_periods) * PSI_PERIOD_NS);
	period = now - (group->avg_last_update + missed_periods * PSI_PERIOD_NS);
	if (!period)
		period = 1;
	group->avg_last_update = now;
	group->avg_next_update = avg_next_update;

	for (s = 0; s < PSI_NONIDLE; s++) {
		u64 sample;

		sample = group->total[PSI_AVGS][s] - group->avg_total[s];
		/*
		 * Due to the averaging window alignment, cap single-period
		 * sample at period to avoid pct > 100%.
		 */
		if (sample > period)
			sample = period;
		group->avg_total[s] = group->total[PSI_AVGS][s];
		calc_avgs(group->avg[s], missed_periods, sample, period);
	}

	return avg_next_update;
}

static void psi_avgs_work(struct work_struct *work)
{
	struct psi_group *group = container_of(work, struct psi_group,
					       avgs_work.work);
	struct delayed_work *dwork = &group->avgs_work;
	u32 changed_states;
	bool nonidle;
	u64 now;

	mutex_lock(&group->avgs_lock);

	now = sched_clock();

	collect_percpu_times(group, PSI_AVGS, &changed_states);
	nonidle = changed_states != 0;

	if (now >= group->avg_next_update)
		update_averages(group, now);

	if (nonidle) {
		unsigned long next_jiffies = nsecs_to_jiffies(
			group->avg_next_update > now ?
			group->avg_next_update - now : 0);
		if (!next_jiffies)
			next_jiffies = 1;
		schedule_delayed_work(dwork, next_jiffies);
	}

	mutex_unlock(&group->avgs_lock);
}

static void init_triggers(struct psi_group *group, u64 now)
{
	struct psi_trigger *t;

	list_for_each_entry(t, &group->triggers, node)
		t->win.start_time = now;
}

static u64 update_triggers(struct psi_group *group, u64 now)
{
	struct psi_trigger *t;
	bool update_total = false;
	u64 *total = group->total[PSI_POLL];

	/*
	 * On subsequent updates, calculate growth deltas and let
	 * watchers know when their specified thresholds are exceeded.
	 */
	list_for_each_entry(t, &group->triggers, node) {
		u64 growth;
		bool new_stall;

		new_stall = group->polling_total[t->state] != total[t->state];

		/* Check for stall activity or a previous threshold breach */
		if (!new_stall && !t->win.prev_growth)
			continue;

		/*
		 * Check for new stall activity to start a new window or
		 * update the active one.
		 */
		if (!t->win.start_time) {
			t->win.start_time = now;
			t->win.start_value = total[t->state];
			t->win.prev_growth = 0;
			continue;
		}

		/* Calculate growth since last update */
		if (now > t->win.start_time + t->win.size) {
			u64 elapsed = now - t->win.start_time;

			if (elapsed < 2 * t->win.size) {
				u64 prev = total[t->state] - t->win.start_value;

				t->win.prev_growth = div64_u64(
					prev * t->win.size, elapsed);
			} else {
				t->win.prev_growth = 0;
			}
			t->win.start_time = now;
			t->win.start_value = total[t->state];
			growth = t->win.prev_growth;
		} else {
			u64 elapsed = now - t->win.start_time;
			u64 remaining = t->win.size - elapsed;

			growth = total[t->state] - t->win.start_value;
			growth += div64_u64(t->win.prev_growth * remaining,
					    t->win.size);
		}

		if (growth < t->threshold)
			continue;

		/* Limit event signaling to once per window */
		if (now < t->last_event_time + t->win.size)
			continue;

		t->event = 1;
		wake_up_interruptible(&t->event_wait);
		t->last_event_time = now;
		update_total = true;
	}

	if (update_total)
		memcpy(group->polling_total, total,
		       sizeof(group->polling_total));

	return now + group->poll_min_period;
}

static void psi_schedule_poll_work(struct psi_group *group, u64 delay_ns)
{
	/*
	 * Do not reschedule if already scheduled or no poll worker exists.
	 * Safe to call under rq->lock as hrtimer_start does not acquire rq->lock.
	 */
	if (atomic_xchg(&group->poll_scheduled, 1))
		return;

	if (!delay_ns)
		delay_ns = 1000000ULL; /* 1ms minimum to avoid inline expiry */

	hrtimer_start(&group->poll_timer, ns_to_ktime(delay_ns),
		      HRTIMER_MODE_REL);
}

static enum hrtimer_restart psi_poll_timer_fn(struct hrtimer *timer)
{
	struct psi_group *group = container_of(timer, struct psi_group,
					       poll_timer);

	atomic_set(&group->poll_wakeup, 1);
	wake_up_interruptible(&group->poll_wait);

	return HRTIMER_NORESTART;
}

static void psi_poll_work(struct psi_group *group)
{
	u32 changed_states;
	u64 now;

	mutex_lock(&group->trigger_lock);

	now = sched_clock();

	collect_percpu_times(group, PSI_POLL, &changed_states);

	if (changed_states & group->poll_states) {
		if (now >= group->polling_until)
			init_triggers(group, now);
		group->polling_until = now +
			group->poll_min_period * UPDATES_PER_WINDOW;
	}

	if (now >= group->polling_until) {
		group->polling_until = 0;
		atomic_set(&group->poll_scheduled, 0);
		smp_mb();
		goto out;
	}

	if (group->poll_states) {
		u64 next_update = update_triggers(group, now);
		u64 delay = next_update > now ? next_update - now :
			    group->poll_min_period;

		hrtimer_start(&group->poll_timer, ns_to_ktime(delay),
			      HRTIMER_MODE_REL);
	} else {
		atomic_set(&group->poll_scheduled, 0);
	}

out:
	mutex_unlock(&group->trigger_lock);
}

static int psi_poll_worker(void *data)
{
	struct psi_group *group = data;

	for (;;) {
		wait_event_interruptible(group->poll_wait,
				atomic_cmpxchg(&group->poll_wakeup, 1, 0) ||
				kthread_should_stop());
		if (kthread_should_stop())
			break;

		psi_poll_work(group);
	}

	return 0;
}

static void record_times(struct psi_group_cpu *groupc, u64 now)
{
	u32 delta;
	enum psi_states s;

	if (now <= groupc->state_start)
		return;

	delta = now - groupc->state_start;
	groupc->state_start = now;

	for (s = 0; s < NR_PSI_STATES; s++) {
		if (groupc->state_mask & (1 << s))
			groupc->times[s] += delta;
	}
}

static void psi_group_change(struct psi_group *group, int cpu,
			     unsigned int clear, unsigned int set,
			     u64 now)
{
	struct psi_group_cpu *groupc = per_cpu_ptr(group->pcpu, cpu);
	unsigned int t, m;
	u32 state_mask = 0;

	write_seqcount_begin(&groupc->seq);

	record_times(groupc, now);

	for (t = 0, m = clear; m; m &= ~(1 << t), t++) {
		if (!(m & (1 << t)))
			continue;
		if (groupc->tasks[t])
			groupc->tasks[t]--;
	}

	for (t = 0; set; set &= ~(1 << t), t++) {
		if (set & (1 << t))
			groupc->tasks[t]++;
	}

	for (t = 0; t < NR_PSI_STATES; t++) {
		if (test_state(groupc->tasks, t))
			state_mask |= (1 << t);
	}
	groupc->state_mask = state_mask;

	write_seqcount_end(&groupc->seq);

	if (state_mask & group->poll_states)
		psi_schedule_poll_work(group, group->poll_min_period);
}

void psi_task_change(struct task_struct *task, int clear, int set)
{
	int cpu = task_cpu(task);
	struct psi_group *group = &psi_system;
	u64 now;

	if (psi_disabled)
		return;

	if (is_idle_task(task))
		return;

	/* Normalize masks to actual task->psi_flags delta */
	clear &= task->psi_flags;
	set &= ~task->psi_flags;
	if (!clear && !set)
		return;

	task->psi_flags = (task->psi_flags & ~clear) | set;

	now = sched_clock();
	psi_group_change(group, cpu, clear, set, now);

	if (keventd_up() && !delayed_work_pending(&group->avgs_work))
		schedule_delayed_work(&group->avgs_work, PSI_FREQ);
}

void psi_task_switch(struct task_struct *prev, struct task_struct *next)
{
	struct psi_group *group = &psi_system;
	int cpu = task_cpu(prev);
	u64 now;

	if (psi_disabled)
		return;

	now = sched_clock();

	if (!is_idle_task(prev)) {
		unsigned int clear = TSK_ONCPU |
			(prev->psi_flags & TSK_MEMSTALL_RUNNING);
		clear &= prev->psi_flags;
		if (clear) {
			prev->psi_flags &= ~clear;
			psi_group_change(group, cpu, clear, 0, now);
		}
	}

	if (!is_idle_task(next)) {
		unsigned int set = TSK_ONCPU;

		if (next->in_memstall)
			set |= TSK_MEMSTALL_RUNNING;
		set &= ~next->psi_flags;
		if (set) {
			next->psi_flags |= set;
			psi_group_change(group, cpu, 0, set, now);
		}
	}
}

void psi_memstall_enter(unsigned long *flags)
{
	struct rq *rq;

	if (psi_disabled)
		return;

	*flags = current->in_memstall;
	if (*flags)
		return;

	/*
	 * Pair with psi_memstall_leave() via rq->lock + pi_lock so concurrent
	 * migrations/wakeups never skew per-CPU memstall counters.
	 */
	rq = task_rq_lock(current, flags);
	current->in_memstall = 1;
	psi_task_change(current, 0, TSK_MEMSTALL | TSK_MEMSTALL_RUNNING);
	task_rq_unlock(rq, current, flags);
	*flags = 0;
}
EXPORT_SYMBOL_GPL(psi_memstall_enter);

void psi_memstall_leave(unsigned long *flags)
{
	struct rq *rq;
	unsigned long irq_flags;

	if (psi_disabled)
		return;

	if (*flags)
		return;

	rq = task_rq_lock(current, &irq_flags);
	current->in_memstall = 0;
	psi_task_change(current, TSK_MEMSTALL | TSK_MEMSTALL_RUNNING, 0);
	task_rq_unlock(rq, current, &irq_flags);
}
EXPORT_SYMBOL_GPL(psi_memstall_leave);

static void group_init(struct psi_group *group)
{
	int cpu;

	group->pcpu = &system_group_pcpu;
	for_each_possible_cpu(cpu) {
		struct psi_group_cpu *groupc = per_cpu_ptr(group->pcpu, cpu);

		seqcount_init(&groupc->seq);
		groupc->state_start = sched_clock();
	}

	group->avg_last_update = sched_clock();
	group->avg_next_update = group->avg_last_update + PSI_PERIOD_NS;
	INIT_DELAYED_WORK(&group->avgs_work, psi_avgs_work);
	mutex_init(&group->avgs_lock);
	mutex_init(&group->trigger_lock);
	INIT_LIST_HEAD(&group->triggers);
	init_waitqueue_head(&group->poll_wait);
	hrtimer_init(&group->poll_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	group->poll_timer.function = psi_poll_timer_fn;
}

void __init psi_init(void)
{
	if (psi_disabled)
		return;

	group_init(&psi_system);
}

int psi_show(struct seq_file *m, struct psi_group *group, enum psi_res res)
{
	bool only_some = (res == PSI_CPU);
	int full;
	u64 now;

	if (psi_disabled)
		return -EOPNOTSUPP;

	mutex_lock(&group->avgs_lock);
	now = sched_clock();
	collect_percpu_times(group, PSI_AVGS, NULL);
	if (now >= group->avg_next_update)
		update_averages(group, now);
	mutex_unlock(&group->avgs_lock);

	for (full = 0; full < 2 - only_some; full++) {
		unsigned long avg[3];
		u64 total;
		int w;
		int s = res * 2 + full;

		for (w = 0; w < 3; w++)
			avg[w] = group->avg[s][w] + FIXED_1 / 200;

		total = div_u64(group->total[PSI_AVGS][s], NSEC_PER_USEC);

		seq_printf(m, "%s avg10=%lu.%02lu avg60=%lu.%02lu avg300=%lu.%02lu total=%llu\n",
			   full ? "full" : "some",
			   LOAD_INT(avg[0]), LOAD_FRAC(avg[0]),
			   LOAD_INT(avg[1]), LOAD_FRAC(avg[1]),
			   LOAD_INT(avg[2]), LOAD_FRAC(avg[2]),
			   total);
	}

	return 0;
}

static int psi_parse_trigger(char *buf, enum psi_res res, enum psi_states *state,
			     u32 *threshold_us, u32 *window_us)
{
	char state_str[8];

	if (sscanf(buf, "%7s %u %u", state_str, threshold_us, window_us) != 3)
		return -EINVAL;

	if (!strcmp(state_str, "some"))
		*state = res * 2;
	else if (!strcmp(state_str, "full") && res != PSI_CPU)
		*state = res * 2 + 1;
	else
		return -EINVAL;

	if (*window_us < WINDOW_MIN_US || *window_us > WINDOW_MAX_US)
		return -EINVAL;

	if (*threshold_us == 0 || *threshold_us > *window_us)
		return -EINVAL;

	return 0;
}

struct psi_trigger *psi_trigger_create(struct psi_group *group,
			char *buf, size_t nbytes, enum psi_res res)
{
	struct psi_trigger *t;
	enum psi_states state;
	u32 threshold_us;
	u32 window_us;
	int ret;

	if (psi_disabled)
		return ERR_PTR(-EOPNOTSUPP);

	ret = psi_parse_trigger(buf, res, &state, &threshold_us, &window_us);
	if (ret)
		return ERR_PTR(ret);

	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return ERR_PTR(-ENOMEM);

	t->group = group;
	t->state = state;
	t->threshold = (u64)threshold_us * NSEC_PER_USEC;
	t->win.size = (u64)window_us * NSEC_PER_USEC;
	init_waitqueue_head(&t->event_wait);
	kref_init(&t->refcount);

	mutex_lock(&group->trigger_lock);

	if (!rcu_dereference_protected(group->poll_task,
			lockdep_is_held(&group->trigger_lock))) {
		struct task_struct *task;

		task = kthread_run(psi_poll_worker, group, "psimon");
		if (IS_ERR(task)) {
			mutex_unlock(&group->trigger_lock);
			kfree(t);
			return ERR_CAST(task);
		}
		rcu_assign_pointer(group->poll_task, task);
	}

	list_add(&t->node, &group->triggers);
	group->poll_min_period = min_t(u64,
		group->poll_min_period ? group->poll_min_period : U64_MAX,
		div_u64(t->win.size, UPDATES_PER_WINDOW));
	group->nr_triggers[t->state]++;
	group->poll_states |= (1 << t->state);

	mutex_unlock(&group->trigger_lock);

	return t;
}

static void psi_trigger_destroy(struct kref *ref)
{
	struct psi_trigger *t = container_of(ref, struct psi_trigger, refcount);
	struct psi_group *group = t->group;
	struct psi_trigger *tmp;
	u64 period = U64_MAX;
	struct task_struct *task_to_destroy = NULL;

	if (!group)
		return;

	/* Wake any remaining pollers before removing */
	wake_up_interruptible(&t->event_wait);

	mutex_lock(&group->trigger_lock);

	if (!list_empty(&t->node)) {
		list_del_init(&t->node);
		group->nr_triggers[t->state]--;
		if (!group->nr_triggers[t->state])
			group->poll_states &= ~(1 << t->state);
	}

	list_for_each_entry(tmp, &group->triggers, node)
		period = min(period, div_u64(tmp->win.size,
					     UPDATES_PER_WINDOW));
	group->poll_min_period = period == U64_MAX ? 0 : period;

	if (group->poll_states == 0) {
		group->polling_until = 0;
		task_to_destroy = rcu_dereference_protected(group->poll_task,
				lockdep_is_held(&group->trigger_lock));
		rcu_assign_pointer(group->poll_task, NULL);
	}

	mutex_unlock(&group->trigger_lock);

	if (task_to_destroy) {
		hrtimer_cancel(&group->poll_timer);
		atomic_set(&group->poll_scheduled, 0);
		kthread_stop(task_to_destroy);
	}

	kfree(t);
}

void psi_trigger_replace(void **trigger_ptr, struct psi_trigger *new)
{
	struct psi_trigger *old = xchg((struct psi_trigger **)trigger_ptr, new);

	if (old)
		kref_put(&old->refcount, psi_trigger_destroy);
}

unsigned int psi_trigger_poll(void **trigger_ptr, struct file *file,
			      poll_table *wait)
{
	unsigned int ret = DEFAULT_POLLMASK;
	struct psi_trigger *t;

	t = ACCESS_ONCE(*trigger_ptr);
	if (!t)
		return DEFAULT_POLLMASK | POLLERR;

	kref_get(&t->refcount);

	poll_wait(file, &t->event_wait, wait);

	if (cmpxchg(&t->event, 1, 0) == 1)
		ret |= POLLPRI;

	kref_put(&t->refcount, psi_trigger_destroy);

	return ret;
}
