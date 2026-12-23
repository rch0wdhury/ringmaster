/* SPDX-License-Identifier: MIT */
/*
 * Each lane on its own, plus the API's edge cases, against a real file or
 * block device. Usage: test_lanes [path]
 * Exit 0 = pass, 1 = fail, 77 = io_uring not usable here.
 */
#include "test_util.h"

#include "ringmaster.h"

#define NBLK 64u
#define QD 16u

static int fd_direct;
static int can_poll;	/* rm_fd_can_poll(fd_direct): 1, 0 or <0 = unknown */

static bool lane_polled(unsigned l)
{
	return l == RM_LANE_IOPOLL || l == RM_LANE_HYBRID ||
	       l == RM_LANE_SQIOPOLL;
}

static int reap_all(struct rm *rm, unsigned expect, int32_t want_res)
{
	struct rm_cqe cq[32];
	unsigned got = 0;
	uint64_t t0 = wall_ns();

	while (got < expect) {
		int n = rm_reap(rm, cq, 32, 1);

		CHECK(n >= 0, "rm_reap: %s", strerror(-n));
		for (int i = 0; i < n; i++)
			CHECK(cq[i].res == want_res, "res %d want %d on %s",
			      cq[i].res, want_res, rm_lane_name(cq[i].lane));
		got += (unsigned)n;
		CHECK(wall_ns() - t0 < 30000000000ull, "stalled at %u/%u", got,
		      expect);
	}
	return (int)got;
}

static void rw_blocks(struct rm *rm, enum rm_lane lane, int write)
{
	void *bufs[QD];
	unsigned next = 0;

	for (unsigned i = 0; i < QD; i++)
		bufs[i] = xalign(BS);

	while (next < NBLK) {
		unsigned batch = 0;

		for (; batch < QD && next < NBLK; batch++, next++) {
			struct io_uring_sqe *sqe = rm_get_sqe(rm, next);

			CHECK(sqe, "rm_get_sqe: %s", strerror(errno));
			if (write) {
				fill_block(bufs[batch], next);
				io_uring_prep_write(sqe, fd_direct, bufs[batch],
						    BS, (uint64_t)next * BS);
			} else {
				memset(bufs[batch], 0, BS);
				io_uring_prep_read(sqe, fd_direct, bufs[batch],
						   BS, (uint64_t)next * BS);
			}
		}
		CHECK(rm_current_lane(rm) == lane, "routed off the pinned lane");
		reap_all(rm, batch, (int32_t)BS);
		if (!write)
			for (unsigned i = 0; i < batch; i++)
				CHECK(!check_block(bufs[i], next - batch + i),
				      "bad data in block %u on %s",
				      next - batch + i, rm_lane_name(lane));
	}
	for (unsigned i = 0; i < QD; i++)
		free(bufs[i]);
}

static void test_each_lane(struct rm *rm)
{
	unsigned avail = rm_lanes_available(rm);

	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		const struct rm_stats *st = rm_get_stats(rm);
		uint64_t before = st->lane[l].completed;

		if (!(avail & RM_LANE_BIT(l))) {
			CHECK(rm_pin_lane(rm, (enum rm_lane)l) == -ENOTSUP,
			      "pinned a missing lane");
			printf("  lane %-6s absent on this kernel\n",
			       rm_lane_name((enum rm_lane)l));
			continue;
		}
		if (lane_polled(l) && can_poll == 0) {
			printf("  lane %-6s exists, but the target has no poll "
			       "queues: not exercised\n",
			       rm_lane_name((enum rm_lane)l));
			continue;
		}
		CHECK(!rm_pin_lane(rm, (enum rm_lane)l), "pin failed");
		CHECK(rm_mode(rm) == RM_MODE_PINNED, "not pinned");
		rw_blocks(rm, (enum rm_lane)l, 1);
		rw_blocks(rm, (enum rm_lane)l, 0);
		CHECK(st->lane[l].completed - before == 2 * NBLK,
		      "lane %s completed %llu", rm_lane_name((enum rm_lane)l),
		      (unsigned long long)(st->lane[l].completed - before));
		CHECK(st->lane[l].submitted == st->lane[l].completed,
		      "submitted != completed");
		CHECK(st->lane[l].errors == 0, "errors on a healthy lane");
		printf("  lane %-6s ok: %u writes + %u verified reads, "
		       "%llu enters\n", rm_lane_name((enum rm_lane)l), NBLK,
		       NBLK, (unsigned long long)st->lane[l].enters);
	}
	CHECK(rm_inflight(rm) == 0, "requests left in flight");
	CHECK(rm_get_stats(rm)->bogus_cqes == 0, "bogus completions");
}

static void test_fixed_buffers(struct rm *rm)
{
	struct iovec iov[2];
	unsigned avail = rm_lanes_available(rm);

	for (unsigned i = 0; i < 2; i++) {
		iov[i].iov_base = xalign(BS);
		iov[i].iov_len = BS;
	}
	CHECK(!rm_register_buffers(rm, iov, 2), "register buffers");
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		struct io_uring_sqe *sqe;

		if (!(avail & RM_LANE_BIT(l)))
			continue;
		if (lane_polled(l) && can_poll == 0)
			continue;
		CHECK(!rm_pin_lane(rm, (enum rm_lane)l), "pin");
		memset(iov[1].iov_base, 0, BS);
		sqe = rm_get_sqe(rm, 7);
		CHECK(sqe, "get_sqe");
		io_uring_prep_read_fixed(sqe, fd_direct, iov[1].iov_base, BS,
					 5ull * BS, 1);
		reap_all(rm, 1, (int32_t)BS);
		CHECK(!check_block(iov[1].iov_base, 5),
		      "fixed-buffer read wrong on %s",
		      rm_lane_name((enum rm_lane)l));
	}
	rm_unregister_buffers(rm);
	for (unsigned i = 0; i < 2; i++)
		free(iov[i].iov_base);
	printf("  registered buffers usable on every exercised lane\n");
}

static void test_user_data_and_nop(struct rm *rm)
{
	static const uint64_t vals[] = { 0, 1, 0xFFFFFFFFull, 0x100000000ull,
					 UINT64_MAX };
	struct rm_cqe cq[8];
	unsigned seen = 0;

	CHECK(!rm_pin_lane(rm, RM_LANE_IRQ), "pin irq");
	for (unsigned i = 0; i < 5; i++) {
		struct io_uring_sqe *sqe = rm_get_sqe_on(rm, RM_LANE_IRQ,
							 vals[i]);

		CHECK(sqe, "get_sqe_on");
		io_uring_prep_nop(sqe);
	}
	while (seen < 5) {
		int n = rm_reap(rm, cq, 8, 5 - seen);

		CHECK(n > 0, "reap %d", n);
		for (int i = 0; i < n; i++) {
			unsigned k;

			for (k = 0; k < 5; k++)
				if (cq[i].user_data == vals[k])
					break;
			CHECK(k < 5, "user_data %llx not one we sent",
			      (unsigned long long)cq[i].user_data);
			CHECK(cq[i].res == 0, "nop res %d", cq[i].res);
		}
		seen += (unsigned)n;
	}
	printf("  64-bit user_data round-trips\n");
}

static void test_inflight_cap(void)
{
	struct rm_config cfg;
	struct rm *rm;
	struct rm_cqe cq[16];
	int n;

	rm_config_default(&cfg);
	cfg.entries = 8;
	cfg.max_inflight = 8;
	cfg.lanes = RM_LANE_BIT(RM_LANE_IRQ);
	cfg.mode = RM_MODE_PINNED;
	CHECK(!rm_init(&rm, &cfg), "init");
	for (unsigned i = 0; i < 8; i++) {
		struct io_uring_sqe *sqe = rm_get_sqe(rm, i);

		CHECK(sqe, "sqe %u", i);
		io_uring_prep_nop(sqe);
	}
	errno = 0;
	CHECK(!rm_get_sqe(rm, 99) && errno == EBUSY, "cap not enforced: %d",
	      errno);
	CHECK(rm_inflight(rm) == 8, "inflight %u", rm_inflight(rm));
	n = rm_reap(rm, cq, 16, 8);
	CHECK(n == 8, "reaped %d", n);
	CHECK(rm_inflight(rm) == 0, "inflight after reap");
	{
		struct io_uring_sqe *sqe = rm_get_sqe(rm, 100);

		CHECK(sqe != NULL, "slot not recycled");
		io_uring_prep_nop(sqe);
		CHECK(rm_reap(rm, cq, 16, 1) == 1 && cq[0].user_data == 100,
		      "recycled slot did not complete");
	}
	rm_destroy(rm);
	printf("  max_inflight enforced with EBUSY, slots recycled\n");
}

static void nop(struct rm *rm, uint64_t user_data)
{
	struct io_uring_sqe *sqe = rm_get_sqe(rm, user_data);

	CHECK(sqe, "rm_get_sqe: %s", strerror(errno));
	io_uring_prep_nop(sqe);
}

static void test_deferral(void)
{
	struct rm_config cfg;
	struct rm *rm;
	struct rm_cqe cq[16];
	const struct rm_stats *st;
	int ret;

	rm_config_default(&cfg);
	cfg.lanes = RM_LANE_BIT(RM_LANE_IRQ);
	cfg.mode = RM_MODE_PINNED;
	cfg.max_batch = 8;
	cfg.submit_cost_ns = 5000000000ull;	/* never due by delay... */
	cfg.max_defer_ns = 5000000000ull;	/* ...or by age, in this test */
	CHECK(!rm_init(&rm, &cfg), "init");
	st = rm_get_stats(rm);

	CHECK(rm_flush_deadline_ns(rm) == UINT64_MAX, "deadline when empty");
	for (unsigned i = 0; i < 3; i++)
		nop(rm, i);
	ret = rm_submit(rm);
	CHECK(ret == 0, "submitted %d, expected to defer", ret);
	CHECK(st->deferred_submits == 1, "deferral not counted");
	CHECK(st->lane[RM_LANE_IRQ].enters == 0, "a syscall was issued");
	CHECK(rm_flush_deadline_ns(rm) != UINT64_MAX, "no deadline given");
	CHECK(rm_reap(rm, cq, 16, 0) == 0, "completions before any submit");

	for (unsigned i = 3; i < 8; i++)
		nop(rm, i);
	ret = rm_submit(rm);
	CHECK(ret == 8, "batch cap should submit all 8, got %d", ret);
	CHECK(st->lane[RM_LANE_IRQ].enters == 1, "8 requests, %llu syscalls",
	      (unsigned long long)st->lane[RM_LANE_IRQ].enters);
	CHECK(rm_reap(rm, cq, 16, 8) == 8, "reap");

	/* a waiting reap submits what was held back */
	nop(rm, 50);
	CHECK(rm_submit(rm) == 0, "should defer");
	CHECK(rm_reap(rm, cq, 16, 1) == 1 && cq[0].user_data == 50,
	      "waiting reap did not flush");
	rm_destroy(rm);

	/* max_batch 1 is the static no-batching configuration */
	cfg.max_batch = 1;
	CHECK(!rm_init(&rm, &cfg), "init");
	nop(rm, 1);
	CHECK(rm_submit(rm) == 1, "max_batch 1 must submit at once");
	CHECK(rm_reap(rm, cq, 16, 1) == 1, "reap");
	rm_destroy(rm);
	printf("  batch-or-submit defers, then submits 8 SQEs in 1 syscall\n");
}

/*
 * A polled ring refuses files it cannot poll: here, a file opened without
 * O_DIRECT. In AUTO the application must never see that refusal: the
 * request is resubmitted on the interrupt lane and the polled lanes are
 * retired. In PINNED the refusal is returned as it is.
 */
static void test_fault_reroute(const char *path)
{
	struct rm_config cfg;
	struct rm *rm;
	struct rm_cqe cq[16];
	const struct rm_stats *st;
	struct io_uring_sqe *sqe;
	void *bufs[8];
	int fd_buffered = open_target(path, (uint64_t)NBLK * BS, 0);
	unsigned got = 0;

	CHECK(fd_buffered >= 0, "open buffered");
	for (unsigned i = 0; i < 8; i++)
		bufs[i] = xalign(BS);

	rm_config_default(&cfg);
	cfg.lanes = RM_LANE_BIT(RM_LANE_IRQ) | RM_LANE_BIT(RM_LANE_IOPOLL);
	cfg.mode = RM_MODE_AUTO;
	cfg.pinned_lane = RM_LANE_IOPOLL;	/* start on the polled lane */
	cfg.rate_hi = 0;			/* and always prefer it */
	cfg.rate_lo = 0;
	cfg.probe_period_epochs = 0;		/* thresholds, not trials */
	CHECK(!rm_init(&rm, &cfg), "init");
	st = rm_get_stats(rm);
	if (!(rm_lanes_available(rm) & RM_LANE_BIT(RM_LANE_IOPOLL))) {
		printf("  fault reroute skipped: no iopoll lane\n");
		rm_destroy(rm);
		goto out;
	}
	CHECK(rm_current_lane(rm) == RM_LANE_IOPOLL, "start lane");

	/* eight requests in flight on the lane that will refuse them all */
	for (unsigned i = 0; i < 8; i++) {
		sqe = rm_get_sqe(rm, 100 + i);
		CHECK(sqe, "get_sqe");
		io_uring_prep_read(sqe, fd_buffered, bufs[i], BS,
				   (uint64_t)(10 + i) * BS);
	}
	while (got < 8) {
		int n = rm_reap(rm, cq, 16, 8 - got);

		CHECK(n >= 0, "reap %d", n);
		for (int i = 0; i < n; i++) {
			unsigned k = (unsigned)(cq[i].user_data - 100);

			CHECK(k < 8, "user_data lost in the reroute");
			CHECK(cq[i].res == (int32_t)BS,
			      "the refusal leaked to the application: res %d",
			      cq[i].res);
			CHECK(cq[i].lane == RM_LANE_IRQ, "carried by %s",
			      rm_lane_name(cq[i].lane));
			CHECK(!check_block(bufs[k], 10 + k), "rerouted data");
		}
		got += (unsigned)n;
	}
	CHECK(st->rerouted == 8, "rerouted %llu",
	      (unsigned long long)st->rerouted);
	CHECK(st->lane[RM_LANE_IOPOLL].errors == 0 &&
	      st->lane[RM_LANE_IRQ].errors == 0, "errors were counted");
	CHECK(st->bogus_cqes == 0, "bogus completions");
	CHECK(!(rm_lanes_available(rm) & RM_LANE_BIT(RM_LANE_IOPOLL)),
	      "lane not retired");
	CHECK(rm_current_lane(rm) == RM_LANE_IRQ, "controller stayed on %s",
	      rm_lane_name(rm_current_lane(rm)));
	CHECK(rm_inflight(rm) == 0, "in flight after reroute");

	/* later requests go straight to the interrupt lane */
	sqe = rm_get_sqe(rm, 2);
	io_uring_prep_read(sqe, fd_buffered, bufs[0], BS, 3ull * BS);
	CHECK(rm_reap(rm, cq, 4, 1) == 1, "reap");
	CHECK(cq[0].res == (int32_t)BS && cq[0].lane == RM_LANE_IRQ, "retry");
	CHECK(st->rerouted == 8, "rerouted again");
	rm_destroy(rm);
	printf("  AUTO: 8 requests refused by a polled lane, all completed on "
	       "irq, none failed\n");

	/* PINNED is a static configuration: the refusal must be visible */
	cfg.mode = RM_MODE_PINNED;
	CHECK(!rm_init(&rm, &cfg), "init");
	st = rm_get_stats(rm);
	sqe = rm_get_sqe(rm, 1);
	io_uring_prep_read(sqe, fd_buffered, bufs[0], BS, 0);
	CHECK(rm_reap(rm, cq, 4, 1) == 1, "reap");
	CHECK(cq[0].res == -EOPNOTSUPP && cq[0].lane == RM_LANE_IOPOLL,
	      "pinned: res %d on %s", cq[0].res, rm_lane_name(cq[0].lane));
	CHECK(st->rerouted == 0, "pinned run rerouted");
	CHECK(rm_current_lane(rm) == RM_LANE_IOPOLL, "pinned run moved");
	rm_destroy(rm);
	printf("  PINNED: the same refusal is returned as -EOPNOTSUPP\n");
out:
	close(fd_buffered);
	for (unsigned i = 0; i < 8; i++)
		free(bufs[i]);
}

static void test_percentile(void)
{
	uint64_t h[RM_LAT_BUCKETS] = { 0 };

	CHECK(rm_latency_percentile(h, 0.99) == 0, "empty histogram");
	h[10] = 99;	/* [1024, 2048) ns */
	h[20] = 1;	/* about 1 ms */
	CHECK(rm_latency_percentile(h, 0.50) == 2048, "p50");
	CHECK(rm_latency_percentile(h, 0.99) == 2048, "p99");
	CHECK(rm_latency_percentile(h, 1.00) == (1ull << 21), "max");
}

/*
 * The irq lane defers task work: a finished request is not in the CQ until
 * its thread enters the kernel. A spin that only looked at the CQ would see
 * nothing, burn its whole budget and then sleep. Give the spin a budget far
 * longer than any read takes; if a wait still ends in a sleep, the spin is
 * blind.
 */
static void test_spin_sees_deferred(void)
{
	struct rm_config cfg;
	const struct rm_stats *st;
	struct io_uring *ring;
	struct rm_cqe cq[4];
	struct rm *rm;
	void *buf = xalign(BS);
	bool deferred;

	rm_config_default(&cfg);
	cfg.lanes = RM_LANE_BIT(RM_LANE_IRQ);
	cfg.mode = RM_MODE_PINNED;
	cfg.wake_cost_ns = 50000000;	/* 50 ms of spinning before a sleep */
	CHECK(!rm_init(&rm, &cfg), "init");
	st = rm_get_stats(rm);
	ring = rm_lane_ring(rm, RM_LANE_IRQ);
	deferred = (ring->flags & IORING_SETUP_DEFER_TASKRUN) != 0;

	for (unsigned i = 0; i < 32; i++) {
		struct io_uring_sqe *sqe = rm_get_sqe(rm, i);
		int n;

		CHECK(sqe, "sqe");
		fill_block(buf, i);
		if (i < 16)
			io_uring_prep_write(sqe, fd_direct, buf, BS,
					    (uint64_t)i * BS);
		else
			io_uring_prep_read(sqe, fd_direct, buf, BS,
					   (uint64_t)(i - 16) * BS);
		/* in flight first: a wait with unsent requests and nothing
		 * in flight goes straight to the kernel (checked below) */
		CHECK(rm_flush(rm) == 1, "flush");
		n = rm_reap(rm, cq, 4, 1);
		CHECK(n == 1 && cq[0].res == (int32_t)BS, "n %d res %d", n,
		      n > 0 ? cq[0].res : 0);
	}
	CHECK(st->lane[RM_LANE_IRQ].sleeps == 0,
	      "%llu waits slept although the spin budget was 50 ms: the spin "
	      "does not see completions (deferred task work: %s)",
	      (unsigned long long)st->lane[RM_LANE_IRQ].sleeps,
	      deferred ? "yes" : "no");
	printf("  spin: %llu of 32 waits ended while spinning, none slept "
	       "(deferred task work: %s)\n",
	       (unsigned long long)st->lane[RM_LANE_IRQ].spins,
	       deferred ? "yes" : "no");

	/* Nothing in flight and one request unsent: submitting and waiting
	 * must cost one system call, as it does with bare liburing. */
	{
		uint64_t before = st->lane[RM_LANE_IRQ].enters;

		for (unsigned i = 0; i < 8; i++) {
			struct io_uring_sqe *sqe = rm_get_sqe(rm, 100 + i);
			int n;

			CHECK(sqe, "sqe");
			io_uring_prep_read(sqe, fd_direct, buf, BS,
					   (uint64_t)i * BS);
			n = rm_reap(rm, cq, 4, 1);
			CHECK(n == 1 && cq[0].res == (int32_t)BS, "n %d", n);
		}
		/* The kernel may return from a wait early to run other task
		 * work, which costs that round a second call. Two calls in
		 * every round would mean the submit and the wait are
		 * separate again. */
		CHECK(st->lane[RM_LANE_IRQ].enters - before <= 12,
		      "%llu system calls for 8 submit-and-wait rounds",
		      (unsigned long long)(st->lane[RM_LANE_IRQ].enters - before));
		printf("  submit and wait: %llu system calls for 8 rounds with "
		       "nothing in flight\n",
		       (unsigned long long)(st->lane[RM_LANE_IRQ].enters - before));
	}
	rm_destroy(rm);
	free(buf);
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/var/tmp/rm_test_lanes.dat";
	struct rm_config cfg;
	struct rm *rm;
	int ret;

	rm_config_default(&cfg);
	cfg.lanes = RM_LANES_ALL;
	cfg.mode = RM_MODE_PINNED;
	ret = rm_init(&rm, &cfg);
	if (ret == -ENOSYS || ret == -EPERM || ret == -EACCES) {
		printf("SKIP test_lanes: io_uring_setup: %s\n", strerror(-ret));
		return EXIT_SKIP;
	}
	CHECK(!ret, "rm_init: %s", strerror(-ret));

	fd_direct = open_target(path, (uint64_t)NBLK * BS, 1);
	if (fd_direct == -EINVAL) {
		printf("SKIP test_lanes: no O_DIRECT on %s\n", path);
		return EXIT_SKIP;
	}
	CHECK(fd_direct >= 0, "open %s: %s", path, strerror(-fd_direct));
	can_poll = target_can_poll(fd_direct);

	printf("test_lanes on %s (poll queues: %s)\n", path,
	       can_poll == 1 ? "yes" : can_poll == 0 ? "no" : "unknown");
	test_percentile();
	test_each_lane(rm);
	test_fixed_buffers(rm);
	test_user_data_and_nop(rm);
	rm_destroy(rm);
	test_inflight_cap();
	test_deferral();
	test_spin_sees_deferred();
	test_fault_reroute(path);
	close(fd_direct);
	printf("PASS test_lanes\n");
	return 0;
}
