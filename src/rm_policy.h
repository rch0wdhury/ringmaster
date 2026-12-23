/* SPDX-License-Identifier: MIT */
/*
 * The controller's decisions as pure functions: no rings, no clock, no
 * allocation. Everything here can be unit-tested with made-up numbers.
 */
#ifndef RM_POLICY_H
#define RM_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#include "ringmaster.h"

#define RM_MIN_DEFER_NS 1000ull
/* A lane that keeps losing is retried this many periods apart at most. The
 * retries are what notices a reversal the change tests below cannot see,
 * so this bounds how long the controller can be wrong; at 16 a retry costs
 * about four epochs in 1600. (64 until 0.5.0: up to a minute blind.) */
#define RM_PROBE_BACKOFF_MAX 16u
#define RM_PROBE_MIN_SAMPLES 32u	/* completions per epoch needed to compare lanes */
#define RM_PROBE_IDLE_EPOCHS 10u	/* quiet epochs before a polling lane is given up */
#define RM_PROBE_HIST 64u
/*
 * Trials. A lane on trial (or the other submit policy) is compared with the
 * home lane's latest epochs after 2, 4, 8, ... epochs, and the trial ends
 * as soon as the answer is clear. It wins when its advantage, after the price of
 * its CPU, is at least the margin between equals and at least RM_TRIAL_Z
 * standard errors of the comparison. It loses when even RM_TRIAL_Z standard
 * errors more would not reach the margin, or when RM_TRIAL_MAX epochs have
 * not settled it. While throughput is steady the standard error is next to
 * nothing and a trial is two epochs against the margin, as it always was.
 * When it is not, a lane that is far off still costs a few epochs to rule
 * out, and one that is close gets the time it takes to tell, which costs
 * little because it is close.
 *
 * The standard error is measured, not assumed. On a shared CPU the thread
 * runs in slices of a few milliseconds: one 10 ms epoch can hold twice the
 * completions of the next, and yet on NVMe the mean of ten epochs moved by
 * 2 to 3% only. The spread of single epochs divided by sqrt(n) overstates
 * the error of a mean of n epochs there, and a controller that believes it
 * refuses every gain under about 10% (0.5.0, measured on NVMe). Elsewhere
 * noise drifts, and the same formula understates the error. So the spread
 * is taken over the means of blocks of epochs, at the largest block size up
 * to 8 for which the history holds RM_TRACK_BLOCKS blocks, and scaled from
 * there. Noise that cancels within a few epochs and noise that persists
 * both count for what they are.
 *
 * One more error is not noise at all. Completions are counted when a reap
 * call collects them, a batch at a time, and where an epoch ends decides
 * which epoch a batch lands in. With 200 completions to an epoch and 32 to
 * a batch that is 16% of an epoch: on NVMe, with 50 us of work per request,
 * the interrupt lane's epochs alternated between 17.9k and 20.9k requests
 * per second. In pairs that cancels, so the measured spread stays small.
 * But a trial of two epochs that happens to hold one batch more reads 4%
 * high, and in round 6 that changed lanes for no reason, most runs. So a
 * count of N completions is taken to be uncertain by the largest batch seen,
 * B/N of its mean, on both sides of the comparison. At 6000 completions to
 * an epoch this is nothing; at 200 it keeps a trial going for 16 epochs.
 */
#define RM_TRIAL_MAX		64u	/* epochs: the longest a trial runs */
#define RM_TRIAL_Z		2.0	/* standard errors a verdict needs */
#define RM_TRIAL_REF		RM_PROBE_HIST	/* home epochs that are reference enough */
#define RM_TRIAL_REST		8u	/* a trial that lost is not repeated
					 * before this many times its length */
#define RM_TRACK_BLOCKS		6u	/* blocks needed to use a block size */
#define RM_PROBE_NOISE_WIN	16u	/* epochs, or blocks, a spread is taken over */
#define RM_PROBE_WARMUP		8u	/* epochs before the first trial */
#define RM_PROBE_STARTUP	4u	/* first epochs, kept out of the history:
					 * a machine warming up is not noise */
#define RM_PROBE_DUE		(UINT32_MAX / 2)	/* "tried long ago" */

/*
 * What a steady state has delivered lately: the rate and the caller's CPU
 * of its last epochs, the rate it settled at, and how far the rate has
 * wandered. The lane controller keeps one for its home lane and the
 * submit-policy chooser one for the policy in force.
 *
 * It also says when the workload moved, by two tests against the settled
 * rate. A plain move: two epochs running outside a band of RM_TRACK_BAND
 * either way, or of three times the spread if that is more; the spread is
 * taken from the epochs before those two, so that a move cannot widen the
 * band it is judged by. A move hidden in the noise: the mean of the last
 * RM_PROBE_NOISE_WIN epochs outside the band that three standard errors of
 * such a mean allow, and RM_TRACK_BAND at least.
 *
 * The rate is not the only thing that tells. With CPU work per request the
 * thread is the bottleneck and the rate hardly notices the queue getting
 * deeper (measured: depth 32 to 128 with 2 us of work, +0.5%), yet the
 * better submit policy reverses. So the number of requests outstanding is
 * watched the same way: the mean of the last RM_TRACK_DEPTH_WIN epochs
 * against the depth this state settled at.
 *
 * Optionally (quiet_band) a smaller sustained change of the rate counts as
 * a move when both the settled rate and the latest RM_PROBE_NOISE_WIN
 * epochs are quiet and do not overlap.
 */
#define RM_TRACK_SETTLE		4u	/* epochs before there is a settled rate */
#define RM_TRACK_BAND		0.25
#define RM_TRACK_DEPTH_WIN	4u
#define RM_TRACK_QUIET		0.05	/* relative spread that counts as quiet */

struct rm_track {
	double rate[RM_PROBE_HIST];
	double cores[RM_PROBE_HIST];
	double depth[RM_PROBE_HIST];	/* requests outstanding; 0 = not known */
	uint32_t done[RM_PROBE_HIST];	/* completions in the epoch */
	uint16_t batch[RM_PROBE_HIST];	/* largest batch one reap call returned */
	unsigned n, pos;
	double ref;		/* the settled rate: the mean of the first
				 * RM_PROBE_NOISE_WIN epochs inside the band;
				 * 0 until RM_TRACK_SETTLE of them are in */
	double ref_sum;
	unsigned ref_n;
	bool ref_quiet;		/* the settled rate rests on quiet epochs */
	double dref;		/* the settled depth, taken the same way */
	double dref_sum;
	unsigned dref_n;
	double floor;		/* spread carried over from the state before */
	unsigned out;		/* epochs in a row outside the band */
};

struct rm_policy_cfg {
	double rate_hi;
	double rate_lo;
	double rate_sqpoll;		/* 0 = never pick SQPOLL */
	unsigned min_dwell_epochs;
	unsigned max_batch;
	uint64_t max_defer_ns;
	uint64_t slo_p99_ns;		/* 0 = none */
	/* Lane choice by measurement. 0 = use the rate thresholds above. */
	unsigned probe_period_epochs;
	unsigned probe_len_epochs;
	double probe_gain;		/* what a spinning lane must add */
	double probe_gain_core;		/* what a lane holding a core must add */
	/* Lane choice by price. > 0: a lane takes over when its gain in
	 * throughput is at least core_price for each extra core it burns,
	 * plus probe_noise. 0: the two fixed margins above (0.3 and before). */
	double core_price;
	double probe_noise;
	/* Trials of fixed length, no standard error in the comparison, and a
	 * fixed band for a workload move: no allowance for noise, as before
	 * 0.5. For comparison only. */
	bool fixed_trials;
	/* Watch the rate only for a workload change, not the queue depth.
	 * For comparison. */
	bool rate_only;
	/* 0, or the smaller band for a sustained change of a quiet rate. */
	double quiet_band;
};

struct rm_policy_state {
	enum rm_lane lane;
	unsigned dwell;			/* epochs since the last lane change */
	unsigned batch_cap;
	uint64_t defer_cap_ns;

	/* measurement-driven lane choice */
	enum rm_lane home;		/* the lane that measured best */
	bool probing;			/* lane != home: a trial is running */
	unsigned settle;		/* epochs to skip after a lane change */
	struct rm_track trk;		/* what the home lane has delivered */
	struct rm_track tri;		/* what the lane on trial has delivered */
	unsigned age;			/* epochs at home since init, saturating */
	bool hold;			/* set by the caller: start no trial now */
	unsigned idle_n;
	unsigned since[RM_LANE_COUNT];	/* epochs since each lane was tried */
	unsigned backoff[RM_LANE_COUNT];
	unsigned last_len[RM_LANE_COUNT];	/* epochs its last trial took */
	unsigned next;
	uint64_t probes;
	uint64_t probe_wins;
	uint64_t trial_epochs;		/* epochs spent on lanes on trial */
};

struct rm_epoch_sample {
	double io_rate;			/* completions per second, smoothed */
	double raw_rate;		/* completions per second, this epoch */
	double wait_frac;		/* share of the epoch spent blocked */
	double cores;			/* CPU the caller's thread used, 0..1 */
	uint64_t p99_ns;
	uint64_t completed;
	/* With a latency target: how many of the completed took longer than
	 * the target, and how many at least 80% of it. Counted exactly; a
	 * percentile read off a histogram of powers of two can be twice the
	 * truth. counted = 0: only p99_ns is known. */
	bool counted;
	uint64_t over, near;
	double depth;			/* requests outstanding, as the caller's
					 * reaps found them; 0 = not known */
	unsigned batch;			/* most completions one reap call returned
					 * in the epoch; 0 = not known */
	unsigned avail_mask;		/* lanes that exist */
	unsigned faulted_mask;		/* lanes that returned -EOPNOTSUPP */
};

void rm_policy_init(struct rm_policy_state *st, const struct rm_policy_cfg *cfg,
		    enum rm_lane start);

/* One controller step: may change st->lane and the batch caps. */
void rm_policy_step(struct rm_policy_state *st, const struct rm_policy_cfg *cfg,
		    const struct rm_epoch_sample *s);

/*
 * Batch-or-submit, the dynamic TCP acknowledgment rule: submit once the
 * delay accumulated by the prepared requests equals the price of the
 * syscall. n requests are pending; base_ns is when the oldest was prepared;
 * sum_rel_ns is the sum of (prepare time - base_ns) over all of them.
 */
uint64_t rm_batch_delay(unsigned n, uint64_t base_ns, uint64_t sum_rel_ns,
			uint64_t now_ns);
bool rm_batch_should_flush(unsigned n, uint64_t base_ns, uint64_t sum_rel_ns,
			   uint64_t now_ns, unsigned batch_cap,
			   uint64_t submit_cost_ns, uint64_t defer_cap_ns);
/* Earliest time at which rm_batch_should_flush() turns true by delay.
 * UINT64_MAX when n == 0. */
uint64_t rm_batch_deadline(unsigned n, uint64_t base_ns, uint64_t sum_rel_ns,
			   uint64_t submit_cost_ns, uint64_t defer_cap_ns);

/*
 * Poll-or-sleep, the ski-rental rule: spin for as long as a sleep would
 * cost, then sleep. Polled lanes return 0: the kernel does their polling.
 */
uint64_t rm_spin_budget_ns(enum rm_lane lane, uint64_t wake_cost_ns);

/*
 * The spin rule prices a spin in the spinner's own time. That is right while
 * the thread has its CPU to itself. When other runnable threads share the
 * CPU, a thread that spins is always runnable, so the scheduler gives it an
 * equal share and no more, where a thread that sleeps at once is run as soon
 * as its completion arrives. Measured on NVMe (2026-12-21): with two busy
 * processes on the same CPU, 115k IOPS with the spin and 143k without.
 *
 * The guard watches involuntary context switches, which only happen to a
 * thread that was preempted while it wanted to run. Preempted in three of
 * the last four epochs: the spin is turned off for a hold, one second at
 * first. After the hold the spin is tried again; if the guard trips again
 * within RM_GUARD_RETRY epochs the next hold is twice as long, up to
 * RM_GUARD_HOLD_MAX. A thread that sleeps at once is rarely preempted, so the
 * retry is the only way to learn that the CPU is free again.
 */
#define RM_GUARD_HOLD_MIN	100u	/* epochs: 1 s at the default epoch */
#define RM_GUARD_HOLD_MAX	6400u	/* 64 s */
#define RM_GUARD_RETRY		16u

struct rm_spin_guard {
	unsigned hist;		/* one bit per epoch, newest lowest: preempted */
	unsigned hold;		/* epochs left with the spin off */
	unsigned backoff;	/* length of the last hold */
	unsigned since;		/* epochs with the spin on since the last hold */
	uint64_t trips;		/* times the guard turned the spin off */
	uint64_t off_epochs;	/* epochs spent with the spin off */
};

/*
 * When is a submit worth holding back? The batch rule weighs the delay of
 * the waiting requests against the price of a system call. That is the
 * right trade while the device waits for the thread. When the thread is the
 * bottleneck, a held-back request can cost nothing, since the device has
 * work anyway, and every system call saved is throughput gained: then it
 * pays to be lazy and submit only at the batch cap, before a wait, or at
 * the delay cap. Measured on NVMe (2026-12-21) at depth 128 with 2 us of
 * work per request: 322k IOPS lazy against 287k with the rule. At depth 32
 * the same laziness starves the device: 193k against 259k.
 *
 * Which of the two it is depends on the device, the depth and the cost of
 * a system call on the machine at hand, so it is found the way the lane is:
 * by trying the other policy for a short while and keeping it if it earns
 * its price. (0.4.0 used a rule of thumb instead, "lazy while the thread
 * never waits". On NVMe it engaged seconds late; on a virtual disk, where a
 * submit is dear, laziness wins by 76% even though the thread then waits.)
 */
struct rm_flip {
	bool lazy;		/* the policy in force when none is on trial */
	bool trying;		/* the other policy is on trial */
	unsigned settle;	/* epochs to skip around a change */
	struct rm_track trk;	/* what the policy in force has delivered */
	struct rm_track tri;	/* what the policy on trial has delivered */
	unsigned age;		/* steady epochs since init, saturating */
	unsigned since;		/* steady epochs since the last trial */
	unsigned backoff;	/* the next trial waits this many periods */
	unsigned last_len;	/* epochs the last trial took */
	uint64_t trials, wins;
	uint64_t trial_epochs;	/* epochs spent on the other policy on trial */
};

/* A new home lane, or a workload that moved: what was measured says nothing
 * now, and the other policy is worth a look soon. */
void rm_flip_reset(struct rm_flip *f);

/* The home lane's conditions changed (the submit policy did): what it
 * delivered before says nothing about it now. */
void rm_policy_rebase(struct rm_policy_state *st);

/* For statistics: the relative spread of a state's last single epochs, and
 * the relative standard error of a mean of k of its epochs as a trial
 * would take it. With independent noise the second is the first over
 * sqrt(k). */
double rm_track_noise(const struct rm_track *t);
double rm_track_se(const struct rm_track *t, unsigned k);

/* One epoch in which no lane is on trial. Returns true if the coming epoch
 * should submit lazily. */
bool rm_flip_step(struct rm_flip *f, const struct rm_policy_cfg *cfg,
		  const struct rm_epoch_sample *s);

/* One epoch. preempted: the thread was switched out involuntarily at least
 * once during it. Returns true if the next epoch may spin. */
bool rm_spin_guard_step(struct rm_spin_guard *g, bool preempted);

#endif /* RM_POLICY_H */
