/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PSI_TYPES_H
#define _LINUX_PSI_TYPES_H

#include <linux/kthread.h>
#include <linux/seqlock.h>
#include <linux/types.h>
#include <linux/kref.h>
#include <linux/hrtimer.h>
#include <linux/wait.h>

#ifdef CONFIG_PSI

/* Tracked task states */
enum psi_task_count {
	NR_IOWAIT,
	NR_MEMSTALL,
	NR_RUNNING,
	NR_ONCPU,
	NR_MEMSTALL_RUNNING,
	NR_PSI_TASK_COUNTS,
};

/* Task state bitmasks */
#define TSK_IOWAIT		(1 << NR_IOWAIT)
#define TSK_MEMSTALL		(1 << NR_MEMSTALL)
#define TSK_RUNNING		(1 << NR_RUNNING)
#define TSK_ONCPU		(1 << NR_ONCPU)
#define TSK_MEMSTALL_RUNNING	(1 << NR_MEMSTALL_RUNNING)

/* Resources that workloads could be stalled on */
enum psi_res {
	PSI_IO,
	PSI_MEM,
	PSI_CPU,
	NR_PSI_RES,
};

/*
 * Pressure states for each resource:
 *
 * SOME: Stalled tasks & working tasks
 * FULL: Stalled tasks & no working tasks
 */
enum psi_states {
	PSI_IO_SOME,
	PSI_IO_FULL,
	PSI_MEM_SOME,
	PSI_MEM_FULL,
	PSI_CPU_SOME,
	/* Only per-CPU, to weigh the CPU in the global average: */
	PSI_NONIDLE,
	NR_PSI_STATES,
};

enum psi_aggregators {
	PSI_AVGS = 0,
	PSI_POLL,
	NR_PSI_AGGREGATORS,
};

struct psi_group_cpu {
	/* Sequential state updates for lockless sampling */
	seqcount_t seq;

	/* Aggregator expects reset if zero */
	unsigned int tasks[NR_PSI_TASK_COUNTS];

	/* State bitmap */
	u32 state_mask;

	/* State start timestamp (ns) */
	u64 state_start;

	/* Time spent in each state (ns) */
	u64 times[NR_PSI_STATES];

	/* Snapshot of times[] at previous aggregator sample */
	u64 times_prev[NR_PSI_AGGREGATORS][NR_PSI_STATES];
} ____cacheline_aligned_in_smp;

/* Polling window tracking */
struct psi_window {
	/* Window size in ns */
	u64 size;

	/* Window start timestamp in ns */
	u64 start_time;

	/* Value at the start of the window */
	u64 start_value;

	/* Value growth in the previous window */
	u64 prev_growth;
};

struct psi_trigger {
	/* PSI state being monitored by the trigger */
	enum psi_states state;

	/* User-specified stall threshold in ns */
	u64 threshold;

	/* List node inside psi_group->triggers */
	struct list_head node;

	/* Backpointer needed during destroy */
	struct psi_group *group;

	/* Wait queue for poll() */
	wait_queue_head_t event_wait;

	/* Pending event flag */
	int event;

	/* Tracking window */
	struct psi_window win;

	/* Timestamp of the last event to rate-limit wakeups */
	u64 last_event_time;

	/* Refcount to protect against async trigger destruction */
	struct kref refcount;
};

struct psi_group {
	/* Per-CPU state arrays */
	struct psi_group_cpu __percpu *pcpu;

	/* Periodic average updates */
	u64 avg_total[NR_PSI_STATES - 1];
	u64 avg_last_update;
	u64 avg_next_update;
	struct delayed_work avgs_work;
	struct mutex avgs_lock;

	/* Total stall times and sampled pressure averages */
	u64 total[NR_PSI_AGGREGATORS][NR_PSI_STATES - 1];
	unsigned long avg[NR_PSI_STATES - 1][3];

	/* Configured polling triggers */
	struct mutex trigger_lock;
	struct list_head triggers;
	u32 nr_triggers[NR_PSI_STATES - 1];
	u32 poll_states;
	u64 poll_min_period;

	/* Polling work control */
	u64 polling_total[NR_PSI_STATES - 1];
	u64 polling_until;
	struct hrtimer poll_timer;
	struct task_struct __rcu *poll_task;
	wait_queue_head_t poll_wait;
	atomic_t poll_wakeup;
	atomic_t poll_scheduled;
};

#else /* CONFIG_PSI */

struct psi_group { };

#endif /* CONFIG_PSI */

#endif /* _LINUX_PSI_TYPES_H */
