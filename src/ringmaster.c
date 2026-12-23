/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "ringmaster.h"
#include "rm_policy.h"

/* Older liburing headers lack some setup flags; the values are kernel ABI. */
#ifndef IORING_SETUP_COOP_TASKRUN
#define IORING_SETUP_COOP_TASKRUN	(1U << 8)
#endif
#ifndef IORING_SETUP_TASKRUN_FLAG
#define IORING_SETUP_TASKRUN_FLAG	(1U << 9)
#endif
#ifndef IORING_SETUP_SINGLE_ISSUER
#define IORING_SETUP_SINGLE_ISSUER	(1U << 12)
#endif
#ifndef IORING_SETUP_DEFER_TASKRUN
#define IORING_SETUP_DEFER_TASKRUN	(1U << 13)
#endif
#ifndef IORING_SETUP_HYBRID_IOPOLL
#define IORING_SETUP_HYBRID_IOPOLL	(1U << 17)
#endif
#ifndef IORING_SQ_TASKRUN
#define IORING_SQ_TASKRUN		(1U << 2)
#endif

#define RM_HARVEST_BATCH	64u
#define RM_NO_REQ		UINT32_MAX
#define RM_SPIN_ITER_CAP	(1u << 22)
#define RM_MAX_ENTRIES		32768u

struct rm_req {
	uint64_t user_data;
	uint64_t t_prep;
	uint32_t gen;
	uint32_t next_free;
	uint8_t lane;
	uint8_t active;
	uint8_t have_sqe;
	struct io_uring_sqe sqe;	/* copy, for rerouting off a polled lane */
};

struct rm_lane_ctx {
	struct io_uring ring;
	bool avail;
	bool faulted;
	unsigned pend;			/* prepared, not yet submitted */
	unsigned inflight;		/* submitted, not yet reaped */
	uint64_t pend_base_ns;		/* when the oldest pending was prepared */
	uint64_t pend_sum_rel_ns;	/* sum of (prepare time - base) */
};

struct rm {
	struct rm_config cfg;
	struct rm_lane_ctx lanes[RM_LANE_COUNT];
	unsigned cq_entries;

	struct rm_req *reqs;
	uint32_t nreq;
	uint32_t free_head;
	unsigned active;		/* prepared + submitted */

	enum rm_mode mode;
	enum rm_lane cur;
	struct rm_policy_cfg pcfg;
	struct rm_policy_state pol;

	uint64_t ep_start_ns;
	uint64_t ep_completed;
	uint64_t ep_wait_ns;
	uint64_t ep_depth_sum;		/* requests outstanding at each reap */
	uint64_t ep_depth_n;
	uint64_t ep_over, ep_near;	/* against the latency target */
	unsigned ep_batch_max;		/* most completions one reap returned */
	uint64_t t_sqe;			/* clock as rm_get_sqe() last read it */
	bool t_sqe_fresh;		/* ... and nothing has happened since */
	uint64_t ep_hist[RM_LAT_BUCKETS];
	double rate_ewma;
	bool ep_force;

	struct rm_spin_guard guard;
	struct rm_flip flip;		/* batch rule or lazy, by trial */
	bool lazy_now;			/* this epoch submits lazily */
	uint64_t ep_cpu_ns;		/* thread CPU time at the epoch's start */
	uint64_t nivcsw;		/* involuntary switches at the last epoch */
	bool spin_off;			/* the guard's verdict for this epoch */

	struct rm_stats st;
};

static inline void cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__)
	__asm__ __volatile__("yield");
#endif
}

static uint64_t rm_now(const struct rm *rm)
{
	struct timespec ts;

	if (rm->cfg.now_ns)
		return rm->cfg.now_ns(rm->cfg.now_arg);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static unsigned lat_bucket(uint64_t ns)
{
	unsigned b;

	if (ns < 2)
		return 0;
	b = 63u - (unsigned)__builtin_clzll(ns);
	return b >= RM_LAT_BUCKETS ? RM_LAT_BUCKETS - 1 : b;
}

uint64_t rm_latency_percentile(const uint64_t *hist, double p)
{
	uint64_t total = 0, need, seen = 0;

	for (unsigned i = 0; i < RM_LAT_BUCKETS; i++)
		total += hist[i];
	if (!total)
		return 0;
	if (p < 0)
		p = 0;
	if (p > 1)
		p = 1;
	need = (uint64_t)(p * (double)total);
	if ((double)need < p * (double)total)
		need++;
	if (!need)
		need = 1;
	for (unsigned i = 0; i < RM_LAT_BUCKETS; i++) {
		seen += hist[i];
		if (seen >= need)
			return 1ull << (i + 1);
	}
	return 1ull << RM_LAT_BUCKETS;
}

static uint64_t rm_thread_cpu_ns(void);

void rm_config_default(struct rm_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->entries = 256;
	cfg->max_inflight = 1024;
	cfg->lanes = RM_LANES_DEFAULT;
	cfg->mode = RM_MODE_AUTO;
	cfg->pinned_lane = RM_LANE_IRQ;
	cfg->max_batch = 32;
	cfg->max_defer_ns = 50000;
	cfg->submit_cost_ns = 2000;
	cfg->wake_cost_ns = 0;	/* no spin: it did not pay on NAND (0.4) */
	cfg->epoch_ns = 10000000;
	cfg->rate_hi = 50000.0;
	cfg->rate_lo = 20000.0;
	cfg->rate_sqpoll = 0.0;
	cfg->min_dwell_epochs = 3;
	cfg->slo_p99_ns = 0;
	cfg->probe_period_epochs = 100;
	cfg->probe_len_epochs = 2;
	cfg->probe_gain = 0.10;
	cfg->probe_gain_core = 0.20;
	cfg->core_price = 0.20;
	cfg->probe_noise = 0.03;
	cfg->lazy_mode = 1;
	cfg->sq_thread_idle_ms = 2;
	cfg->spin_guard = 1;
}

const char *rm_lane_name(enum rm_lane lane)
{
	switch (lane) {
	case RM_LANE_IRQ:	return "irq";
	case RM_LANE_IOPOLL:	return "iopoll";
	case RM_LANE_HYBRID:	return "hybrid";
	case RM_LANE_SQPOLL:	return "sqpoll";
	case RM_LANE_SQIOPOLL:	return "sqiopoll";
	default:		return "?";
	}
}

/* Completions are polled from the device: needs O_DIRECT and poll queues,
 * and can be refused. */
static bool lane_is_polled(enum rm_lane l)
{
	return l == RM_LANE_IOPOLL || l == RM_LANE_HYBRID ||
	       l == RM_LANE_SQIOPOLL;
}

/* The caller has to enter the kernel for the polling to happen. */
static bool lane_caller_polls(enum rm_lane l)
{
	return l == RM_LANE_IOPOLL || l == RM_LANE_HYBRID;
}

/* A kernel thread picks up submissions. */
static bool lane_has_sqthread(enum rm_lane l)
{
	return l == RM_LANE_SQPOLL || l == RM_LANE_SQIOPOLL;
}

static unsigned roundup_pow2(unsigned v)
{
	unsigned r = 1;

	while (r < v)
		r <<= 1;
	return r;
}

static int lane_try(struct rm *rm, struct rm_lane_ctx *L, unsigned flags)
{
	struct io_uring_params p;

	memset(&p, 0, sizeof(p));
	p.flags = flags | IORING_SETUP_CQSIZE;
	p.cq_entries = rm->cq_entries;
	if (flags & IORING_SETUP_SQPOLL)
		p.sq_thread_idle = rm->cfg.sq_thread_idle_ms;
	return io_uring_queue_init_params(rm->cfg.entries, &L->ring, &p);
}

static int lane_setup(struct rm *rm, enum rm_lane l)
{
	struct rm_lane_ctx *L = &rm->lanes[l];
	int ret = -EINVAL;

	switch (l) {
	case RM_LANE_IRQ:
		/* Deferred task work keeps completions off the hot path and
		 * the TASKRUN flag lets us see them without a syscall. */
		ret = lane_try(rm, L, IORING_SETUP_SINGLE_ISSUER |
				      IORING_SETUP_DEFER_TASKRUN |
				      IORING_SETUP_TASKRUN_FLAG);
		if (ret == -EINVAL)
			ret = lane_try(rm, L, IORING_SETUP_COOP_TASKRUN |
					      IORING_SETUP_TASKRUN_FLAG);
		if (ret == -EINVAL)
			ret = lane_try(rm, L, 0);
		break;
	case RM_LANE_IOPOLL:
		ret = lane_try(rm, L, IORING_SETUP_IOPOLL);
		break;
	case RM_LANE_HYBRID:
		ret = lane_try(rm, L, IORING_SETUP_IOPOLL |
				      IORING_SETUP_HYBRID_IOPOLL);
		break;
	case RM_LANE_SQPOLL:
		ret = lane_try(rm, L, IORING_SETUP_SQPOLL);
		break;
	case RM_LANE_SQIOPOLL:
		ret = lane_try(rm, L, IORING_SETUP_SQPOLL | IORING_SETUP_IOPOLL);
		break;
	default:
		break;
	}
	if (!ret)
		L->avail = true;
	return ret;
}

static unsigned avail_mask(const struct rm *rm)
{
	unsigned m = 0;

	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		if (rm->lanes[l].avail)
			m |= RM_LANE_BIT(l);
	return m;
}

static unsigned faulted_mask(const struct rm *rm)
{
	unsigned m = 0;

	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		if (rm->lanes[l].faulted)
			m |= RM_LANE_BIT(l);
	return m;
}

static unsigned batch_cap(const struct rm *rm)
{
	return rm->mode == RM_MODE_AUTO ? rm->pol.batch_cap : rm->cfg.max_batch;
}

static uint64_t defer_cap(const struct rm *rm)
{
	return rm->mode == RM_MODE_AUTO ? rm->pol.defer_cap_ns
					: rm->cfg.max_defer_ns;
}

int rm_init(struct rm **out, const struct rm_config *cfg_in)
{
	struct rm_config cfg;
	struct rm *rm;
	int ret;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (cfg_in)
		cfg = *cfg_in;
	else
		rm_config_default(&cfg);

	if (!cfg.entries || cfg.entries > RM_MAX_ENTRIES)
		return -EINVAL;
	if (!cfg.max_inflight || cfg.max_inflight > RM_MAX_ENTRIES)
		return -EINVAL;
	if (!cfg.epoch_ns || cfg.rate_lo > cfg.rate_hi)
		return -EINVAL;
	if (cfg.probe_gain < 0 || cfg.probe_gain_core < 0)
		return -EINVAL;
	if (cfg.core_price < 0 || cfg.probe_noise < 0)
		return -EINVAL;
	if ((unsigned)cfg.pinned_lane >= RM_LANE_COUNT)
		return -EINVAL;
	cfg.entries = roundup_pow2(cfg.entries);
	if (!cfg.max_batch)
		cfg.max_batch = 1;
	if (cfg.max_batch > cfg.entries)
		cfg.max_batch = cfg.entries;
	cfg.lanes &= RM_LANES_ALL;
	cfg.lanes |= RM_LANE_BIT(RM_LANE_IRQ);	/* the fallback lane */

	rm = calloc(1, sizeof(*rm));
	if (!rm)
		return -ENOMEM;
	rm->cfg = cfg;
	/* A CQ at least as large as max_inflight cannot overflow. */
	rm->cq_entries = roundup_pow2(cfg.max_inflight > 2 * cfg.entries
					      ? cfg.max_inflight
					      : 2 * cfg.entries);

	rm->nreq = cfg.max_inflight;
	rm->reqs = calloc(rm->nreq, sizeof(*rm->reqs));
	if (!rm->reqs) {
		free(rm);
		return -ENOMEM;
	}
	for (uint32_t i = 0; i < rm->nreq; i++)
		rm->reqs[i].next_free = i + 1 < rm->nreq ? i + 1 : RM_NO_REQ;
	rm->free_head = 0;

	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		if (!(cfg.lanes & RM_LANE_BIT(l)))
			continue;
		ret = lane_setup(rm, (enum rm_lane)l);
		if (ret && l == RM_LANE_IRQ) {
			rm_destroy(rm);
			return ret;
		}
		/* any other lane the kernel refuses is simply absent */
	}

	rm->mode = cfg.mode;
	rm->cur = rm->lanes[cfg.pinned_lane].avail ? cfg.pinned_lane
						    : RM_LANE_IRQ;
	rm->pcfg.rate_hi = cfg.rate_hi;
	rm->pcfg.rate_lo = cfg.rate_lo;
	rm->pcfg.rate_sqpoll = cfg.rate_sqpoll;
	rm->pcfg.min_dwell_epochs = cfg.min_dwell_epochs;
	rm->pcfg.max_batch = cfg.max_batch;
	rm->pcfg.max_defer_ns = cfg.max_defer_ns;
	rm->pcfg.slo_p99_ns = cfg.slo_p99_ns;
	rm->pcfg.probe_period_epochs = cfg.probe_period_epochs;
	rm->pcfg.probe_len_epochs = cfg.probe_len_epochs;
	rm->pcfg.probe_gain = cfg.probe_gain;
	rm->pcfg.probe_gain_core = cfg.probe_gain_core;
	rm->pcfg.core_price = cfg.core_price;
	rm->pcfg.probe_noise = cfg.probe_noise;
	rm->pcfg.fixed_trials = cfg.fixed_trials != 0;
	rm->pcfg.rate_only = cfg.rate_only != 0;
	rm->pcfg.quiet_band = cfg.quiet_band > 0 ? cfg.quiet_band : 0;
	rm_policy_init(&rm->pol, &rm->pcfg, rm->cur);
	rm->st.batch_cap = batch_cap(rm);
	rm->st.defer_cap_ns = defer_cap(rm);
	rm->ep_start_ns = rm_now(rm);
	rm->ep_cpu_ns = rm_thread_cpu_ns();
	rm_flip_reset(&rm->flip);

	*out = rm;
	return 0;
}

void rm_destroy(struct rm *rm)
{
	if (!rm)
		return;
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		if (rm->lanes[l].avail)
			io_uring_queue_exit(&rm->lanes[l].ring);
	free(rm->reqs);
	free(rm);
}

unsigned rm_lanes_available(const struct rm *rm)
{
	return avail_mask(rm) & ~faulted_mask(rm);
}

enum rm_lane rm_current_lane(const struct rm *rm)
{
	return rm->cur;
}

enum rm_mode rm_mode(const struct rm *rm)
{
	return rm->mode;
}

unsigned rm_inflight(const struct rm *rm)
{
	return rm->active;
}

const struct rm_stats *rm_get_stats(const struct rm *rm)
{
	return &rm->st;
}

struct io_uring *rm_lane_ring(struct rm *rm, enum rm_lane lane)
{
	if ((unsigned)lane >= RM_LANE_COUNT || !rm->lanes[lane].avail)
		return NULL;
	return &rm->lanes[lane].ring;
}

/*
 * A polled ring can refuse a request the interrupt ring would accept: the
 * file is not O_DIRECT, or the device has no poll queues (recent kernels
 * fail such I/O with -EOPNOTSUPP rather than falling back to interrupts).
 * Keep a copy of each SQE headed for a polled lane, so that a refusal can
 * be resubmitted elsewhere and never reaches the application.
 */
static void lane_snapshot(struct rm *rm, struct rm_lane_ctx *L)
{
	struct io_uring_sq *sq = &L->ring.sq;

	for (unsigned i = sq->sqe_head; i != sq->sqe_tail; i++) {
		struct io_uring_sqe *sqe = &sq->sqes[i & sq->ring_mask];
		uint32_t idx = (uint32_t)sqe->user_data;
		struct rm_req *r;

		if (idx >= rm->nreq)
			continue;
		r = &rm->reqs[idx];
		if (!r->active || r->gen != (uint32_t)(sqe->user_data >> 32))
			continue;
		r->sqe = *sqe;
		r->have_sqe = 1;
	}
}

/* Hand the lane's prepared SQEs to the kernel and, with wait_nr > 0, wait
 * for that many completions in the same system call. */
static int lane_flush_wait(struct rm *rm, enum rm_lane l, unsigned wait_nr,
			   uint64_t *now)
{
	struct rm_lane_ctx *L = &rm->lanes[l];
	int ret;

	if (!L->pend)
		return 0;
	if (rm->mode == RM_MODE_AUTO && lane_is_polled(l))
		lane_snapshot(rm, L);
	/* with a submission thread there is a syscall only to wake it */
	if (wait_nr || !lane_has_sqthread(l) ||
	    (IO_URING_READ_ONCE(*L->ring.sq.kflags) & IORING_SQ_NEED_WAKEUP))
		rm->st.lane[l].enters++;
	if (wait_nr) {
		/* The caller read the clock on its way in and has done
		 * nothing slow since: that reading stands for the start of
		 * the wait. One reading after it serves the wait time, the
		 * latency of what completed and the epoch. */
		uint64_t t0 = *now;

		ret = io_uring_submit_and_wait(&L->ring, wait_nr);
		*now = rm_now(rm);
		if (*now > t0)
			rm->ep_wait_ns += *now - t0;
	} else {
		ret = io_uring_submit(&L->ring);
	}
	if (ret < 0)
		return ret;
	/* With a submission thread the return value is the number of entries
	 * the thread has not consumed yet, which says nothing about how many
	 * of ours it took: it can be zero when the thread was quick, or count
	 * entries from an earlier call. Every prepared entry is in the shared
	 * ring and belongs to the kernel from here on. Counting by the return
	 * value left phantom pending entries behind and could end in a wait
	 * for a completion that was never coming (fixed in 0.2.1). */
	if (lane_has_sqthread(l) || (unsigned)ret > L->pend)
		ret = (int)L->pend;
	L->pend -= (unsigned)ret;
	L->inflight += (unsigned)ret;
	rm->st.lane[l].submitted += (unsigned)ret;
	if (L->pend) {
		/* partial submit: restart the delay clock for the rest */
		L->pend_base_ns = now ? *now : rm_now(rm);
		L->pend_sum_rel_ns = 0;
	}
	return ret;
}

static int lane_flush(struct rm *rm, enum rm_lane l)
{
	return lane_flush_wait(rm, l, 0, NULL);
}

/* Drain-and-route: what was prepared on the old lane is submitted there and
 * finishes there; only new requests go to the new lane. */
static int rm_route(struct rm *rm, enum rm_lane to)
{
	int ret;

	if (to == rm->cur)
		return 0;
	ret = lane_flush(rm, rm->cur);
	if (ret < 0)
		return ret;
	rm->cur = to;
	rm->st.route_changes++;
	return 0;
}

/* CPU time the calling thread has used so far. */
static uint64_t rm_thread_cpu_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) < 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Involuntary context switches of the calling thread so far. */
static uint64_t rm_nivcsw(void)
{
	struct rusage ru;

	if (getrusage(RUSAGE_THREAD, &ru) < 0)
		return 0;
	return (uint64_t)ru.ru_nivcsw;
}

static void rm_epoch_maybe(struct rm *rm, uint64_t now)
{
	struct rm_epoch_sample s;
	uint64_t dur = now > rm->ep_start_ns ? now - rm->ep_start_ns : 0;
	double rate;

	if (!rm->ep_force && dur < rm->cfg.epoch_ns)
		return;
	if (!dur)
		dur = 1;

	rate = (double)rm->ep_completed * 1e9 / (double)dur;
	/* a forced epoch can be very short: do not let it skew the average */
	if (dur >= rm->cfg.epoch_ns)
		rm->rate_ewma = rm->st.epochs ? 0.5 * rm->rate_ewma + 0.5 * rate
					      : rate;

	memset(&s, 0, sizeof(s));
	s.io_rate = rm->rate_ewma;
	s.raw_rate = rate;
	s.wait_frac = (double)rm->ep_wait_ns / (double)dur;
	if (s.wait_frac > 1.0)
		s.wait_frac = 1.0;
	{
		uint64_t cpu = rm_thread_cpu_ns();

		s.cores = cpu > rm->ep_cpu_ns
			  ? (double)(cpu - rm->ep_cpu_ns) / (double)dur : 0.0;
		if (s.cores > 1.0)
			s.cores = 1.0;
		rm->ep_cpu_ns = cpu;
	}
	s.p99_ns = rm_latency_percentile(rm->ep_hist, 0.99);
	s.completed = rm->ep_completed;
	s.counted = rm->cfg.slo_p99_ns != 0;
	s.over = rm->ep_over;
	s.near = rm->ep_near;
	s.depth = rm->ep_depth_n ? (double)rm->ep_depth_sum /
				   (double)rm->ep_depth_n : 0.0;
	s.batch = rm->ep_batch_max;
	s.avail_mask = avail_mask(rm);
	s.faulted_mask = faulted_mask(rm);

	/* Is this CPU shared? Only whole epochs count: a forced one can be
	 * too short to have been preempted in. */
	if (rm->cfg.spin_guard && dur >= rm->cfg.epoch_ns) {
		uint64_t nv = rm_nivcsw();

		rm->spin_off = !rm_spin_guard_step(&rm->guard, nv != rm->nivcsw);
		rm->nivcsw = nv;
		rm->st.spin_guard_trips = rm->guard.trips;
		rm->st.spin_off_epochs = rm->guard.off_epochs;
	}

	rm->st.cores = s.cores;

	{
		bool lane_busy = false;

		if (rm->mode == RM_MODE_AUTO) {
			enum rm_lane home = rm->pol.home;

			/* one trial at a time: while the submit policy is on
			 * trial the lane controller starts nothing */
			rm->pol.hold = rm->flip.trying || rm->flip.settle;
			rm_policy_step(&rm->pol, &rm->pcfg, &s);
			if (rm->pol.lane != rm->cur &&
			    rm_route(rm, rm->pol.lane) < 0)
				rm->pol.lane = rm->cur;	/* could not drain: stay */
			if (rm->pol.home != home)
				rm_flip_reset(&rm->flip);
			lane_busy = rm->pol.probing || rm->pol.settle ||
				    rm->pol.home != home ||
				    rm->pol.lane != rm->pol.home;
		}
		/* The submit policy: fixed, or found by trial in the epochs
		 * the lane controller leaves alone. Whole epochs only. */
		if (rm->cfg.lazy_mode == 2)
			rm->lazy_now = true;
		else if (rm->cfg.lazy_mode == 0)
			rm->lazy_now = false;
		else if (lane_busy)
			rm->lazy_now = rm->flip.lazy;
		else if (dur >= rm->cfg.epoch_ns) {
			uint64_t wins = rm->flip.wins;

			rm->lazy_now = rm_flip_step(&rm->flip, &rm->pcfg, &s);
			/* a new submit policy: the home lane's old numbers
			 * are no measure of it any more */
			if (rm->flip.wins != wins && rm->mode == RM_MODE_AUTO)
				rm_policy_rebase(&rm->pol);
		}
		if (rm->lazy_now)
			rm->st.lazy_epochs++;
		rm->st.lazy_trials = rm->flip.trials;
		rm->st.lazy_wins = rm->flip.wins;
		rm->st.lazy = rm->lazy_now;
		rm->st.trial = rm->mode == RM_MODE_AUTO && rm->pol.probing
				? 1 : rm->flip.trying ? 2 : 0;
		rm->st.trial_epochs = rm->pol.trial_epochs +
				      rm->flip.trial_epochs;
		{
			const struct rm_track *t = rm->mode == RM_MODE_AUTO
					? &rm->pol.trk : &rm->flip.trk;

			rm->st.noise = rm_track_noise(t);
			rm->st.noise16 = rm_track_se(t, 16) * 4.0;
		}
	}
	rm->st.epoch_rate = rate;
	rm->st.depth = s.depth;

	rm->st.epochs++;
	rm->st.probes = rm->pol.probes;
	rm->st.probe_wins = rm->pol.probe_wins;
	rm->st.io_rate = s.io_rate;
	rm->st.wait_frac = s.wait_frac;
	rm->st.p99_ns = s.p99_ns;
	rm->st.batch_cap = batch_cap(rm);
	rm->st.defer_cap_ns = defer_cap(rm);

	rm->ep_start_ns = now;
	rm->ep_completed = 0;
	rm->ep_wait_ns = 0;
	rm->ep_depth_sum = 0;
	rm->ep_depth_n = 0;
	rm->ep_over = 0;
	rm->ep_near = 0;
	rm->ep_batch_max = 0;
	memset(rm->ep_hist, 0, sizeof(rm->ep_hist));
	rm->ep_force = false;
}

int rm_pin_lane(struct rm *rm, enum rm_lane lane)
{
	if ((unsigned)lane >= RM_LANE_COUNT || !rm->lanes[lane].avail)
		return -ENOTSUP;
	rm->mode = RM_MODE_PINNED;
	rm->st.batch_cap = batch_cap(rm);
	rm->st.defer_cap_ns = defer_cap(rm);
	return rm_route(rm, lane);
}

void rm_set_auto(struct rm *rm)
{
	rm->mode = RM_MODE_AUTO;
	rm_policy_init(&rm->pol, &rm->pcfg, rm->cur);
	rm->st.batch_cap = batch_cap(rm);
	rm->st.defer_cap_ns = defer_cap(rm);
	rm->ep_start_ns = rm_now(rm);
	rm->ep_cpu_ns = rm_thread_cpu_ns();
	rm_flip_reset(&rm->flip);
	rm->ep_completed = 0;
	rm->ep_wait_ns = 0;
	rm->ep_depth_sum = 0;
	rm->ep_depth_n = 0;
	rm->ep_over = 0;
	rm->ep_near = 0;
	rm->ep_batch_max = 0;
	memset(rm->ep_hist, 0, sizeof(rm->ep_hist));
}

struct io_uring_sqe *rm_get_sqe_on(struct rm *rm, enum rm_lane lane,
				   uint64_t user_data)
{
	struct rm_lane_ctx *L;
	struct io_uring_sqe *sqe;
	struct rm_req *r;
	uint32_t idx;
	uint64_t now;

	if ((unsigned)lane >= RM_LANE_COUNT || !rm->lanes[lane].avail) {
		errno = ENOTSUP;
		return NULL;
	}
	L = &rm->lanes[lane];
	if (rm->free_head == RM_NO_REQ) {
		errno = EBUSY;
		return NULL;
	}
	sqe = io_uring_get_sqe(&L->ring);
	if (!sqe) {
		int ret = lane_flush(rm, lane);

		if (ret < 0) {
			errno = -ret;
			return NULL;
		}
		sqe = io_uring_get_sqe(&L->ring);
		if (!sqe) {
			errno = EAGAIN;
			return NULL;
		}
	}

	idx = rm->free_head;
	r = &rm->reqs[idx];
	rm->free_head = r->next_free;
	now = rm_now(rm);
	rm->t_sqe = now;
	rm->t_sqe_fresh = true;
	r->user_data = user_data;
	r->t_prep = now;
	r->lane = (uint8_t)lane;
	r->active = 1;
	r->have_sqe = 0;
	io_uring_sqe_set_data64(sqe, ((uint64_t)r->gen << 32) | idx);

	if (!L->pend) {
		L->pend_base_ns = now;
		L->pend_sum_rel_ns = 0;
	} else if (now > L->pend_base_ns) {
		L->pend_sum_rel_ns += now - L->pend_base_ns;
	}
	L->pend++;
	rm->active++;
	return sqe;
}

struct io_uring_sqe *rm_get_sqe(struct rm *rm, uint64_t user_data)
{
	return rm_get_sqe_on(rm, rm->cur, user_data);
}

/* The price of a submit in the batch rule. While the thread never waits
 * for the device a submit is never worth its price: only the batch cap, the
 * delay cap and a wait submit. */
static uint64_t submit_cost(const struct rm *rm)
{
	return rm->lazy_now ? UINT64_MAX : rm->cfg.submit_cost_ns;
}

static bool lane_should_flush(const struct rm *rm, enum rm_lane l, uint64_t now)
{
	const struct rm_lane_ctx *L = &rm->lanes[l];

	/* Off the current lane there is nothing to batch with. A submission
	 * thread makes the submit nearly free, so never hold it back. */
	if (l != rm->cur || lane_has_sqthread(l))
		return true;
	return rm_batch_should_flush(L->pend, L->pend_base_ns,
				     L->pend_sum_rel_ns, now, batch_cap(rm),
				     submit_cost(rm), defer_cap(rm));
}

static int rm_submit_at(struct rm *rm, uint64_t now)
{
	int total = 0;

	rm_epoch_maybe(rm, now);
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		struct rm_lane_ctx *L = &rm->lanes[l];
		int ret;

		if (!L->avail || !L->pend)
			continue;
		if (!lane_should_flush(rm, (enum rm_lane)l, now)) {
			rm->st.deferred_submits++;
			continue;
		}
		/* If it was the rule that fired, and not a cap or a lane
		 * change, record how late this call came: the rule is only
		 * evaluated when the caller is here. */
		if (l == rm->cur && !lane_has_sqthread((enum rm_lane)l) &&
		    L->pend < batch_cap(rm) &&
		    now - L->pend_base_ns < defer_cap(rm)) {
			uint64_t due = rm_batch_deadline(L->pend,
					L->pend_base_ns, L->pend_sum_rel_ns,
					submit_cost(rm), UINT64_MAX);
			uint64_t late = now > due ? now - due : 0;

			rm->st.rule_submits++;
			rm->st.late_ns_sum += late;
			if (late > rm->st.late_ns_max)
				rm->st.late_ns_max = late;
		}
		ret = lane_flush(rm, (enum rm_lane)l);
		if (ret < 0)
			return ret;
		total += ret;
	}
	return total;
}

int rm_submit(struct rm *rm)
{
	/* Called right after rm_get_sqe(), as it usually is, the clock was
	 * read a few instructions ago, and that reading will do: the rule is
	 * judged as of the arrival of the request just prepared. A caller
	 * who computes between the two calls has the rule judged late by
	 * that much, as if this call had come earlier; the next call reads
	 * the clock afresh. */
	uint64_t now = rm->t_sqe_fresh ? rm->t_sqe : rm_now(rm);

	rm->t_sqe_fresh = false;
	return rm_submit_at(rm, now);
}

int rm_flush(struct rm *rm)
{
	int total = 0;

	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		int ret;

		if (!rm->lanes[l].avail || !rm->lanes[l].pend)
			continue;
		ret = lane_flush(rm, (enum rm_lane)l);
		if (ret < 0)
			return ret;
		total += ret;
	}
	return total;
}

uint64_t rm_flush_deadline_ns(const struct rm *rm)
{
	uint64_t best = UINT64_MAX;

	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		const struct rm_lane_ctx *L = &rm->lanes[l];
		uint64_t d;

		if (!L->avail || !L->pend)
			continue;
		d = rm_batch_deadline(L->pend, L->pend_base_ns,
				      L->pend_sum_rel_ns,
				      submit_cost(rm), defer_cap(rm));
		if (d < best)
			best = d;
	}
	return best;
}

/* True if completions are waiting in the kernel for us to enter. */
static bool lane_needs_enter(struct rm_lane_ctx *L)
{
	return (IO_URING_READ_ONCE(*L->ring.sq.kflags) &
		(IORING_SQ_CQ_OVERFLOW | IORING_SQ_TASKRUN)) != 0;
}

/* Move a refused request to the interrupt lane. It keeps its token and its
 * original prepare time, so its latency includes the failed attempt. */
static bool rm_reroute(struct rm *rm, struct rm_req *r, uint64_t now)
{
	struct rm_lane_ctx *T = &rm->lanes[RM_LANE_IRQ];
	struct io_uring_sqe *sqe;

	if (!r->have_sqe || !T->avail)
		return false;
	sqe = io_uring_get_sqe(&T->ring);
	if (!sqe) {
		if (lane_flush(rm, RM_LANE_IRQ) < 0)
			return false;
		sqe = io_uring_get_sqe(&T->ring);
		if (!sqe)
			return false;
	}
	*sqe = r->sqe;
	r->lane = RM_LANE_IRQ;
	r->have_sqe = 0;
	if (!T->pend) {
		T->pend_base_ns = now;
		T->pend_sum_rel_ns = 0;
	} else if (now > T->pend_base_ns) {
		T->pend_sum_rel_ns += now - T->pend_base_ns;
	}
	T->pend++;
	rm->st.rerouted++;
	return true;
}

static unsigned rm_complete(struct rm *rm, enum rm_lane l,
			    const struct io_uring_cqe *cqe, uint64_t now,
			    struct rm_cqe *out)
{
	struct rm_lane_ctx *L = &rm->lanes[l];
	uint64_t tok = cqe->user_data;
	uint32_t idx = (uint32_t)tok;
	uint32_t gen = (uint32_t)(tok >> 32);
	struct rm_req *r;
	uint64_t lat;

	if (idx >= rm->nreq)
		goto bogus;
	r = &rm->reqs[idx];
	if (!r->active || r->gen != gen || r->lane != (uint8_t)l)
		goto bogus;

	if (cqe->res == -EOPNOTSUPP && lane_is_polled(l)) {
		/* What one polled ring refuses, the other refuses too: stop
		 * routing to both and let the controller move on at once. */
		if (!L->faulted)
			rm->ep_force = true;
		rm->lanes[RM_LANE_IOPOLL].faulted = true;
		rm->lanes[RM_LANE_HYBRID].faulted = true;
		rm->lanes[RM_LANE_SQIOPOLL].faulted = true;
		if (rm->mode == RM_MODE_AUTO && rm_reroute(rm, r, now)) {
			if (L->inflight)
				L->inflight--;
			return 0;	/* still in flight, on the irq lane */
		}
	}

	lat = now > r->t_prep ? now - r->t_prep : 0;
	out->user_data = r->user_data;
	out->res = cqe->res;
	out->flags = cqe->flags;
	out->latency_ns = lat;
	out->lane = (uint8_t)l;

	if (cqe->res < 0)
		rm->st.lane[l].errors++;
	if (cqe->flags & IORING_CQE_F_MORE)
		return 1;	/* multishot: the request stays live */

	rm->st.lat_hist[lat_bucket(lat)]++;
	rm->ep_hist[lat_bucket(lat)]++;
	rm->ep_completed++;
	if (rm->cfg.slo_p99_ns) {
		/* against the target itself: the histogram's buckets are
		 * powers of two, and a p99 read off them can be twice the
		 * truth */
		if (lat > rm->cfg.slo_p99_ns)
			rm->ep_over++;
		if (lat * 10 >= rm->cfg.slo_p99_ns * 8)
			rm->ep_near++;
	}
	rm->st.lane[l].completed++;

	r->active = 0;
	r->gen++;
	r->next_free = rm->free_head;
	rm->free_head = idx;
	if (L->inflight)
		L->inflight--;
	rm->active--;
	return 1;
bogus:
	rm->st.bogus_cqes++;
	return 0;
}

/* Collect what is ready on one lane without blocking. *now is the caller's
 * latest clock reading; it is read again only after a trip into the kernel,
 * the one thing here that takes time. */
static unsigned lane_harvest(struct rm *rm, enum rm_lane l, struct rm_cqe *out,
			     unsigned max, uint64_t *now)
{
	struct rm_lane_ctx *L = &rm->lanes[l];
	struct io_uring_cqe *cqes[RM_HARVEST_BATCH];
	unsigned n = 0;

	if (!max)
		return 0;
	if (!io_uring_cq_ready(&L->ring)) {
		/* A polled ring finds completions only inside the kernel;
		 * an interrupt ring tells us when there is work to run. */
		bool enter = lane_caller_polls(l) ? L->inflight > 0
						  : lane_needs_enter(L);

		if (enter) {
			io_uring_get_events(&L->ring);
			rm->st.lane[l].enters++;
			*now = rm_now(rm);
		}
	}

	while (n < max) {
		unsigned want = max - n < RM_HARVEST_BATCH ? max - n
							   : RM_HARVEST_BATCH;
		unsigned got = io_uring_peek_batch_cqe(&L->ring, cqes, want);

		if (!got)
			break;
		for (unsigned i = 0; i < got; i++)
			n += rm_complete(rm, l, cqes[i], *now, &out[n]);
		io_uring_cq_advance(&L->ring, got);
		if (got < want)
			break;
	}
	return n;
}

/* Wait for at least one completion on a lane: spin for as long as a sleep
 * would cost, then sleep. Polled lanes go straight to the kernel, which
 * polls (or, for hybrid, sleeps first and then polls). */
static int lane_wait(struct rm *rm, enum rm_lane l, uint64_t *now)
{
	struct rm_lane_ctx *L = &rm->lanes[l];
	uint64_t budget = rm->spin_off ? 0 : rm_spin_budget_ns(l, rm->cfg.wake_cost_ns);
	struct io_uring_cqe *cqe;
	uint64_t t0, t1;
	bool stale = false;	/* is the caller's clock reading out of date? */
	int ret;

	if (L->pend) {
		/* The caller is about to block, so nothing is held back any
		 * longer. Where a spin cannot pay, submit and wait in one
		 * system call: on a lane the kernel polls for, and on a
		 * lane with nothing in flight, where the first completion
		 * is a full device latency away. */
		if (!lane_has_sqthread(l) && (!budget || !L->inflight)) {
			ret = lane_flush_wait(rm, l, 1, now);
			if (budget)
				rm->st.lane[l].sleeps++;
			if (ret == -EINTR || ret == -EAGAIN)
				return 0;
			return ret < 0 ? ret : 0;
		}
		ret = lane_flush(rm, l);
		if (ret < 0)
			return ret;
		stale = true;	/* a system call went by */
	}

	if (budget) {
		t0 = rm_now(rm);
		for (unsigned i = 0; i < RM_SPIN_ITER_CAP; i++) {
			/* With deferred task work a finished request is not
			 * in the CQ yet: the kernel raises a flag in the
			 * shared SQ ring and waits for us to enter. Watching
			 * that flag is what makes this spin see anything. */
			if (io_uring_cq_ready(&L->ring) || lane_needs_enter(L)) {
				t1 = rm_now(rm);
				rm->st.lane[l].spins++;
				rm->st.lane[l].spin_ns += t1 - t0;
				*now = t1;
				return 0;
			}
			if (rm_now(rm) - t0 >= budget)
				break;
			cpu_relax();
		}
		t1 = rm_now(rm);
		rm->st.lane[l].sleeps++;
		rm->st.lane[l].spin_ns += t1 - t0;
		*now = t1;
		stale = false;
	}

	t0 = stale ? rm_now(rm) : *now;
	ret = io_uring_wait_cqe(&L->ring, &cqe);
	t1 = rm_now(rm);
	if (t1 > t0)
		rm->ep_wait_ns += t1 - t0;
	*now = t1;
	rm->st.lane[l].enters++;
	if (ret == -EINTR || ret == -EAGAIN)
		return 0;
	return ret < 0 ? ret : 0;
}

int rm_reap(struct rm *rm, struct rm_cqe *out, unsigned max, unsigned wait_nr)
{
	unsigned n = 0;
	uint64_t now;
	int ret;

	if (!out || !max)
		return -EINVAL;
	if (wait_nr > max)
		wait_nr = max;

	/* How deep the queue is, as this caller finds it: the second thing
	 * the controller watches for a change of workload. */
	rm->ep_depth_sum += rm->active;
	rm->ep_depth_n++;
	rm->t_sqe_fresh = false;

	/* One clock reading serves the whole call unless it enters the
	 * kernel: each reading costs about what a tenth of a request does. */
	now = rm_now(rm);
	/* The batch rule decides for now. Only a caller that really has to
	 * block gives up a pending batch, and that happens below. */
	ret = rm_submit_at(rm, now);
	if (ret < 0)
		return ret;

	for (;;) {
		unsigned busy = 0;
		enum rm_lane last = RM_LANE_IRQ;

		for (unsigned l = 0; l < RM_LANE_COUNT && n < max; l++) {
			struct rm_lane_ctx *L = &rm->lanes[l];

			if (!L->avail || !L->inflight)
				continue;
			n += lane_harvest(rm, (enum rm_lane)l, out + n, max - n,
					  &now);
		}
		if (n >= wait_nr || n == max)
			break;
		for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
			if (rm->lanes[l].avail &&
			    (rm->lanes[l].inflight || rm->lanes[l].pend)) {
				busy++;
				last = (enum rm_lane)l;
			}
		}
		if (!busy)
			break;	/* nothing in flight: waiting would hang */
		if (busy == 1) {
			/* submits what is pending there, then waits */
			ret = lane_wait(rm, last, &now);
			if (ret < 0)
				return n ? (int)n : ret;
		} else {
			/* Two lanes are live only while a route change
			 * drains, or after a harvest rerouted requests:
			 * submit everything and poll both. */
			ret = rm_flush(rm);
			if (ret < 0)
				return n ? (int)n : ret;
			cpu_relax();
			now = rm_now(rm);
		}
	}

	/* Completions are counted a batch at a time; the controller allows
	 * for the largest. Before the epoch may close, so that this batch is
	 * known in the epoch that counted it. */
	if (n > rm->ep_batch_max)
		rm->ep_batch_max = n;
	rm_epoch_maybe(rm, now);
	return (int)n;
}

int rm_register_buffers(struct rm *rm, const struct iovec *iov, unsigned n)
{
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		int ret;

		if (!rm->lanes[l].avail)
			continue;
		ret = io_uring_register_buffers(&rm->lanes[l].ring, iov, n);
		if (ret < 0) {
			while (l--)
				if (rm->lanes[l].avail)
					io_uring_unregister_buffers(
						&rm->lanes[l].ring);
			return ret;
		}
	}
	return 0;
}

int rm_register_files(struct rm *rm, const int *fds, unsigned n)
{
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		int ret;

		if (!rm->lanes[l].avail)
			continue;
		ret = io_uring_register_files(&rm->lanes[l].ring, fds, n);
		if (ret < 0) {
			while (l--)
				if (rm->lanes[l].avail)
					io_uring_unregister_files(
						&rm->lanes[l].ring);
			return ret;
		}
	}
	return 0;
}

void rm_unregister_buffers(struct rm *rm)
{
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		if (rm->lanes[l].avail)
			io_uring_unregister_buffers(&rm->lanes[l].ring);
}

void rm_unregister_files(struct rm *rm)
{
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		if (rm->lanes[l].avail)
			io_uring_unregister_files(&rm->lanes[l].ring);
}

void rm_disable_lane(struct rm *rm, enum rm_lane lane)
{
	if ((unsigned)lane >= RM_LANE_COUNT || lane == RM_LANE_IRQ)
		return;
	rm->lanes[lane].faulted = true;
	if (lane == rm->cur)
		rm->ep_force = true;
}

static int read_io_poll(const char *path)
{
	char buf[8];
	ssize_t n;
	int f = open(path, O_RDONLY | O_CLOEXEC);

	if (f < 0)
		return -ENOENT;
	n = read(f, buf, sizeof(buf) - 1);
	close(f);
	if (n <= 0)
		return -EIO;
	return buf[0] == '1';
}

static bool dev_file_matches(const char *path, dev_t dev)
{
	char buf[32];
	unsigned ma, mi;
	ssize_t n;
	int f = open(path, O_RDONLY | O_CLOEXEC);

	if (f < 0)
		return false;
	n = read(f, buf, sizeof(buf) - 1);
	close(f);
	if (n <= 0)
		return false;
	buf[n] = 0;
	return sscanf(buf, "%u:%u", &ma, &mi) == 2 && ma == major(dev) &&
	       mi == minor(dev);
}

/* Find the disk (or the disk holding the partition) by walking /sys/block.
 * Needed where /sys/dev/block is hidden, as podman does in containers. */
static int scan_sys_block(dev_t dev)
{
	char path[PATH_MAX];
	struct dirent *d, *pd;
	DIR *top = opendir("/sys/block"), *sub;
	int ret = -ENOENT;

	if (!top)
		return -ENOENT;
	while (ret == -ENOENT && (d = readdir(top))) {
		bool hit;

		if (d->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/sys/block/%s/dev", d->d_name);
		hit = dev_file_matches(path, dev);
		if (!hit) {
			snprintf(path, sizeof(path), "/sys/block/%s", d->d_name);
			sub = opendir(path);
			while (sub && !hit && (pd = readdir(sub))) {
				if (strncmp(pd->d_name, d->d_name,
					    strlen(d->d_name)))
					continue;	/* not a partition */
				snprintf(path, sizeof(path),
					 "/sys/block/%s/%s/dev", d->d_name,
					 pd->d_name);
				hit = dev_file_matches(path, dev);
			}
			if (sub)
				closedir(sub);
		}
		if (hit) {
			snprintf(path, sizeof(path),
				 "/sys/block/%s/queue/io_poll", d->d_name);
			ret = read_io_poll(path);
		}
	}
	closedir(top);
	return ret;
}

int rm_fd_can_poll(int fd)
{
	struct stat st;
	char path[96];
	dev_t dev;
	int ret;

	if (fstat(fd, &st) < 0)
		return -errno;
	dev = S_ISBLK(st.st_mode) ? st.st_rdev : st.st_dev;
	/* a whole disk has queue/ below itself, a partition below its parent */
	snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/queue/io_poll",
		 major(dev), minor(dev));
	ret = read_io_poll(path);
	if (ret == -ENOENT) {
		snprintf(path, sizeof(path),
			 "/sys/dev/block/%u:%u/../queue/io_poll", major(dev),
			 minor(dev));
		ret = read_io_poll(path);
	}
	if (ret == -ENOENT)
		ret = scan_sys_block(dev);
	return ret;	/* -ENOENT: not a plain block device, or no sysfs */
}

int rm_fd_probe_poll(int fd, void *buf, unsigned len, uint64_t offset)
{
	struct io_uring ring;
	struct io_uring_sqe *sqe;
	struct io_uring_cqe *cqe;
	int ret;

	ret = io_uring_queue_init(4, &ring, IORING_SETUP_IOPOLL);
	if (ret < 0)
		return ret;
	sqe = io_uring_get_sqe(&ring);
	io_uring_prep_read(sqe, fd, buf, len, offset);
	ret = io_uring_submit_and_wait(&ring, 1);
	if (ret >= 0)
		ret = io_uring_wait_cqe(&ring, &cqe);
	if (ret >= 0) {
		if (cqe->res == -EOPNOTSUPP)
			ret = 0;
		else if (cqe->res < 0)
			ret = cqe->res;
		else
			ret = (unsigned)cqe->res == len ? 1 : -EIO;
	}
	io_uring_queue_exit(&ring);
	return ret;
}
