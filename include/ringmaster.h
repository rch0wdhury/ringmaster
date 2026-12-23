/* SPDX-License-Identifier: MIT */
/*
 * Ringmaster: online control of io_uring submission and completion modes.
 *
 * A thin layer on liburing. It owns one ring per mode ("lane"), created at
 * init, and decides for each request which lane takes it, how long prepared
 * requests may wait before a submit syscall, and whether to spin or sleep
 * while waiting for completions.
 *
 * The application keeps liburing's io_uring_prep_* helpers:
 *
 *	struct io_uring_sqe *sqe = rm_get_sqe(rm, my_user_data);
 *	io_uring_prep_read(sqe, fd, buf, len, off);
 *	rm_submit(rm);                     // may defer the syscall
 *	...
 *	n = rm_reap(rm, cqes, 64, 1);      // flushes, then waits for one
 *
 * Do not call io_uring_sqe_set_data() on an SQE from rm_get_sqe(): the
 * user_data field carries Ringmaster's request token. Pass your value to
 * rm_get_sqe() and read it back from struct rm_cqe.
 *
 * One struct rm serves one thread. It is not thread-safe.
 */
#ifndef RINGMASTER_H
#define RINGMASTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

#include <liburing.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RM_VERSION_MAJOR 0
#define RM_VERSION_MINOR 7
#define RM_VERSION_PATCH 0

/* A lane is one ring with a fixed mode. Modes cannot change after setup. */
enum rm_lane {
	RM_LANE_IRQ = 0,	/* interrupt completions, syscall submit */
	RM_LANE_IOPOLL,		/* IORING_SETUP_IOPOLL: kernel busy-polls */
	RM_LANE_HYBRID,		/* IOPOLL + HYBRID_IOPOLL (Linux 6.13+) */
	RM_LANE_SQPOLL,		/* kernel submission thread, irq completions */
	RM_LANE_SQIOPOLL,	/* SQPOLL + IOPOLL: that thread also polls */
	RM_LANE_COUNT
};

#define RM_LANE_BIT(l)	(1u << (unsigned)(l))
#define RM_LANES_ALL	((1u << RM_LANE_COUNT) - 1u)
/* The two SQPOLL lanes own a kernel thread each, so they are opt-in. */
#define RM_LANES_DEFAULT \
	(RM_LANE_BIT(RM_LANE_IRQ) | RM_LANE_BIT(RM_LANE_IOPOLL) | \
	 RM_LANE_BIT(RM_LANE_HYBRID))

enum rm_mode {
	RM_MODE_AUTO = 0,	/* controller picks lane, batch and wait */
	RM_MODE_PINNED		/* static configuration, for sweeps */
};

typedef uint64_t (*rm_clock_fn)(void *arg);

struct rm_config {
	unsigned entries;		/* SQ entries per lane (power of 2) */
	unsigned max_inflight;		/* cap on requests not yet reaped */
	unsigned lanes;			/* mask of lanes to create */
	enum rm_mode mode;
	enum rm_lane pinned_lane;	/* start lane; fixed if PINNED */

	/* batch-or-submit */
	unsigned max_batch;		/* prepared SQEs before a forced submit */
	uint64_t max_defer_ns;		/* longest a prepared SQE may wait */
	uint64_t submit_cost_ns;	/* price of one submit syscall */

	/* poll-or-sleep */
	uint64_t wake_cost_ns;		/* price of sleeping and being woken;
					 * 0 (default) = never spin */

	/* lane choice (AUTO) */
	uint64_t epoch_ns;		/* controller period */
	double rate_hi;			/* completions/s: move to a polled lane */
	double rate_lo;			/* completions/s: move back to IRQ */
	double rate_sqpoll;		/* completions/s for SQPOLL; 0 = never */
	unsigned min_dwell_epochs;	/* epochs to stay after a change */
	uint64_t slo_p99_ns;		/* 0 = no latency target */

	/* Lane choice by measurement (AUTO, the default): every
	 * probe_period_epochs the controller routes to another lane for
	 * probe_len_epochs and keeps whichever completed more, with a margin
	 * in favour of the lane that uses less CPU. 0 selects the rate
	 * thresholds above instead. */
	unsigned probe_period_epochs;
	unsigned probe_len_epochs;
	double probe_gain;		/* a spinning lane must be this much faster */
	double probe_gain_core;		/* a lane that holds a core: this much */

	unsigned sq_thread_idle_ms;	/* SQPOLL lane idle timeout */

	/* Lane choice by price (default 0.20): a lane takes over when it
	 * delivers core_price more throughput for each extra core it burns,
	 * measured, plus probe_noise (default 0.03) so that equal lanes do
	 * not trade places. A lane that burns less may deliver that much
	 * less. core_price 0 selects the two fixed margins above instead. */
	double core_price;
	double probe_noise;

	/* How submits are held back. 1 (default): by trial. The batch rule
	 * and lazy submission (only at the batch cap, the delay cap, or
	 * before a wait) are compared like lanes, and the one that earns its
	 * price is kept. 0: always the batch rule. 2: always lazy. */
	unsigned lazy_mode;
	/* 1: trials of fixed length and no allowance for noise, as before
	 * 0.5. For comparison; the default 0 lets the spread of the last
	 * epochs set how long a trial lasts and how much it must win by. */
	unsigned fixed_trials;
	/* 1: tell a workload change by the rate alone, as before 0.6. By
	 * default the number of requests outstanding is watched too: with
	 * CPU work per request the rate hardly notices a deeper queue, and
	 * the better submit policy reverses all the same. For comparison. */
	unsigned rate_only;
	/* 0, or a smaller band (0.10 = 10%) for a sustained change of a
	 * quiet rate to count as a workload change. The default band is
	 * 25%. Smaller notices more reversals and spends more on trials
	 * while a workload drifts. */
	double quiet_band;

	/* 1 (default): stop spinning before a sleep while other threads are
	 * competing for this CPU, and try again later. 0: always spin for
	 * wake_cost_ns, as 0.2 did. */
	unsigned spin_guard;

	rm_clock_fn now_ns;		/* NULL = CLOCK_MONOTONIC */
	void *now_arg;
};

/* Fill cfg with defaults: AUTO with lane choice by measurement. The rate
 * thresholds are used only when probe_period_epochs is 0, and are then
 * placeholders to calibrate on the target device. */
void rm_config_default(struct rm_config *cfg);

struct rm_cqe {
	uint64_t user_data;	/* the value given to rm_get_sqe() */
	int32_t res;
	uint32_t flags;		/* IORING_CQE_F_* */
	uint64_t latency_ns;	/* rm_get_sqe() to reap */
	uint8_t lane;		/* enum rm_lane that carried it */
};

#define RM_LAT_BUCKETS 48	/* log2 buckets of nanoseconds */

struct rm_lane_stats {
	uint64_t submitted;	/* SQEs handed to the kernel */
	uint64_t completed;	/* final CQEs reaped */
	uint64_t enters;	/* io_uring_enter syscalls issued here */
	uint64_t spins;		/* waits satisfied while spinning */
	uint64_t sleeps;	/* waits that spun the whole budget, then blocked */
	uint64_t spin_ns;	/* time spent spinning, both kinds */
	uint64_t errors;	/* completions with res < 0 */
};

struct rm_stats {
	struct rm_lane_stats lane[RM_LANE_COUNT];
	uint64_t route_changes;		/* lane switches */
	uint64_t epochs;		/* controller evaluations */
	uint64_t deferred_submits;	/* rm_submit() calls that deferred */
	uint64_t rule_submits;		/* submits fired by the batch rule */
	uint64_t late_ns_sum;		/* how far past the rule's deadline */
	uint64_t late_ns_max;		/* they were, in total and at worst */
	uint64_t probes;		/* lanes tried by the controller */
	uint64_t probe_wins;		/* trials that changed the home lane */
	uint64_t rerouted;		/* refused by a polled lane, resubmitted */
	uint64_t spin_guard_trips;	/* times the spin was turned off: CPU shared */
	uint64_t spin_off_epochs;	/* epochs spent with the spin off */
	uint64_t lazy_epochs;		/* epochs spent submitting lazily */
	uint64_t lazy_trials;		/* trials of the other submit policy */
	uint64_t lazy_wins;		/* of those, changed the policy */
	uint64_t trial_epochs;		/* epochs spent on trials of either kind */
	double cores;			/* caller CPU in the last epoch, 0..1 */
	uint64_t bogus_cqes;		/* stale or unknown tokens: must be 0 */
	uint64_t lat_hist[RM_LAT_BUCKETS];
	/* last epoch's view */
	double epoch_rate;		/* completions per second in that epoch */
	double noise;			/* relative spread of single epochs of
					 * the state in force, and ... */
	double noise16;			/* ... what a trial takes it to be from
					 * means of blocks of epochs. Equal when
					 * epochs are independent; smaller when
					 * their noise cancels (a shared CPU) */
	unsigned trial;			/* 0 steady, 1 a lane on trial, 2 the
					 * other submit policy on trial */
	unsigned lazy;			/* that epoch submitted lazily */
	double depth;			/* requests outstanding, as the caller's
					 * reaps found them in that epoch */
	double io_rate;
	double wait_frac;
	uint64_t p99_ns;
	unsigned batch_cap;
	uint64_t defer_cap_ns;
};

struct rm;

/* Create the lanes. Lanes the kernel refuses are skipped; the IRQ lane is
 * mandatory. Returns 0 or -errno. */
int rm_init(struct rm **out, const struct rm_config *cfg);
void rm_destroy(struct rm *rm);

const char *rm_lane_name(enum rm_lane lane);
unsigned rm_lanes_available(const struct rm *rm);	/* mask, minus faulted */
enum rm_lane rm_current_lane(const struct rm *rm);
enum rm_mode rm_mode(const struct rm *rm);

/* Route new requests to one lane and stop the controller (PINNED).
 * Prepared requests on the old lane are submitted first. -ENOTSUP if the
 * lane does not exist. */
int rm_pin_lane(struct rm *rm, enum rm_lane lane);
/* Hand lane choice back to the controller. */
void rm_set_auto(struct rm *rm);
/* Tell the controller never to choose this lane (the IRQ lane cannot be
 * disabled). */
void rm_disable_lane(struct rm *rm, enum rm_lane lane);

/*
 * Can the device behind fd complete polled I/O? 1 = yes, 0 = no (the queue
 * has no poll queues, e.g. NVMe without nvme.poll_queues=N), <0 = unknown.
 *
 * Recent kernels (seen on 6.18 and 7.3) fail polled I/O on such a device
 * with -EOPNOTSUPP. In AUTO mode Ringmaster resubmits a refused request on the
 * IRQ lane, so the application never sees that error. In PINNED mode the
 * error is returned as it is, so that a sweep cannot silently measure the
 * wrong lane: check this first.
 */
int rm_fd_can_poll(int fd);
/*
 * The same question, asked of the device: read len bytes at offset through
 * a temporary polled ring. Use it when rm_fd_can_poll() cannot tell. fd must
 * be O_DIRECT and buf, len, offset aligned for it. The range must hold
 * written data: a read of a hole never reaches the device and proves
 * nothing. Returns 1, 0 or -errno.
 */
int rm_fd_probe_poll(int fd, void *buf, unsigned len, uint64_t offset);

/* Get an SQE on the current lane. Returns NULL with errno set: EBUSY when
 * max_inflight is reached (reap first), EAGAIN when the SQ stays full. */
struct io_uring_sqe *rm_get_sqe(struct rm *rm, uint64_t user_data);
/* Same, on a named lane, for requests that must avoid polled rings
 * (fsync, non-O_DIRECT files). */
struct io_uring_sqe *rm_get_sqe_on(struct rm *rm, enum rm_lane lane,
				   uint64_t user_data);

/* Batch-or-submit. Submits prepared requests if waiting longer would cost
 * more than a syscall; otherwise defers. Returns SQEs submitted now (0 when
 * deferred) or -errno. */
int rm_submit(struct rm *rm);
/* Submit everything now. Returns SQEs submitted or -errno. */
int rm_flush(struct rm *rm);
/* Absolute time by which rm_submit() or rm_reap() must run again so that
 * deferred requests are not held too long. UINT64_MAX if nothing is
 * deferred. An event loop can arm a timer with it. */
uint64_t rm_flush_deadline_ns(const struct rm *rm);

/* Collect up to max completions from every lane. With wait_nr > 0 it first
 * submits everything, then waits (spin, then sleep) until wait_nr arrive.
 * Returns the number written to out, or -errno. */
int rm_reap(struct rm *rm, struct rm_cqe *out, unsigned max, unsigned wait_nr);

unsigned rm_inflight(const struct rm *rm);	/* prepared + submitted */

/* Register on every lane, so a request can use fixed buffers or files
 * whichever lane it is routed to. */
int rm_register_buffers(struct rm *rm, const struct iovec *iov, unsigned n);
int rm_register_files(struct rm *rm, const int *fds, unsigned n);
void rm_unregister_buffers(struct rm *rm);
void rm_unregister_files(struct rm *rm);

const struct rm_stats *rm_get_stats(const struct rm *rm);
/* Upper bound of the bucket holding percentile p (0..1). */
uint64_t rm_latency_percentile(const uint64_t *hist, double p);

/* Escape hatch: the underlying ring, or NULL if the lane does not exist. */
struct io_uring *rm_lane_ring(struct rm *rm, enum rm_lane lane);

#ifdef __cplusplus
}
#endif

#endif /* RINGMASTER_H */
