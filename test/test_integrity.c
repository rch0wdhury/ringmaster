/* SPDX-License-Identifier: MIT */
/*
 * Completion integrity under routing changes. Every request must complete
 * exactly once, with the right result and the right data, whichever lane
 * carried it and however often the route changed while it was in flight.
 *
 * Usage: test_integrity <path> [mode] [ops] [qd] [seed]
 *   mode  cycle   pin a different lane every 97 requests (default)
 *         auto    let the controller route, under an alternating load
 *         irq | iopoll | hybrid | sqpoll   one lane only
 * Exit 0 = pass, 1 = fail, 77 = io_uring or O_DIRECT not usable here.
 */
#include "test_util.h"

#include <stdbool.h>

#include "ringmaster.h"

#define NBLK 2048u

struct op {
	uint32_t block;
	uint16_t buf;
	uint8_t write;
	uint8_t seen;
};

struct ctx {
	int fd;
	unsigned qd;
	void **bufs;
	uint16_t *free_bufs;
	unsigned nfree;
	struct op *ops;
	uint64_t total;
	uint64_t next;
	uint64_t done;
	uint64_t seed;
};

static void submit_one(struct ctx *c, struct io_uring_sqe *sqe)
{
	struct op *o = &c->ops[c->next];

	o->buf = c->free_bufs[--c->nfree];
	if (c->next < NBLK) {
		o->block = (uint32_t)c->next;	/* phase 1: fill the file */
		o->write = 1;
	} else {
		o->block = (uint32_t)(rng_next(&c->seed) % NBLK);
		o->write = rng_next(&c->seed) % 5 == 0;
	}
	if (o->write) {
		fill_block(c->bufs[o->buf], o->block);
		io_uring_prep_write(sqe, c->fd, c->bufs[o->buf], BS,
				    (uint64_t)o->block * BS);
	} else {
		memset(c->bufs[o->buf], 0xA5, 64);
		io_uring_prep_read(sqe, c->fd, c->bufs[o->buf], BS,
				   (uint64_t)o->block * BS);
	}
	c->next++;
}

static void complete_one(struct ctx *c, const struct rm_cqe *cq)
{
	struct op *o;

	CHECK(cq->user_data < c->total, "unknown id %llu",
	      (unsigned long long)cq->user_data);
	CHECK(cq->user_data < c->next, "id %llu completed before submit",
	      (unsigned long long)cq->user_data);
	o = &c->ops[cq->user_data];
	CHECK(!o->seen, "id %llu completed twice (lane %s)",
	      (unsigned long long)cq->user_data, rm_lane_name(cq->lane));
	o->seen = 1;
	CHECK(cq->res == (int32_t)BS, "id %llu res %d on %s",
	      (unsigned long long)cq->user_data, cq->res,
	      rm_lane_name(cq->lane));
	if (!o->write)
		CHECK(!check_block(c->bufs[o->buf], o->block),
		      "id %llu: wrong data for block %u on %s",
		      (unsigned long long)cq->user_data, o->block,
		      rm_lane_name(cq->lane));
	c->free_bufs[c->nfree++] = o->buf;
	c->done++;
}

/* Reads per second this device gives one thread at this queue depth. */
static double calibrate(int fd, unsigned qd)
{
	struct rm_config cfg;
	struct rm *rm;
	struct rm_cqe cq[64];
	void **bufs = calloc(qd, sizeof(*bufs));
	unsigned sent = 0, got = 0, target = 3000;
	uint64_t seed = 99, t0;
	double rate;

	rm_config_default(&cfg);
	cfg.lanes = RM_LANE_BIT(RM_LANE_IRQ);
	cfg.mode = RM_MODE_PINNED;
	cfg.max_batch = 1;
	CHECK(!rm_init(&rm, &cfg), "calibration init");
	for (unsigned i = 0; i < qd; i++)
		bufs[i] = xalign(BS);
	t0 = wall_ns();
	while (got < target) {
		int n;

		while (sent < target && rm_inflight(rm) < qd) {
			struct io_uring_sqe *sqe = rm_get_sqe(rm, sent % qd);

			if (!sqe)
				break;
			io_uring_prep_read(sqe, fd, bufs[sent % qd], BS,
					   (rng_next(&seed) % NBLK) * BS);
			sent++;
		}
		n = rm_reap(rm, cq, 64, 1);
		CHECK(n >= 0, "calibration reap");
		got += (unsigned)n;
	}
	rate = (double)target * 1e9 / (double)(wall_ns() - t0);
	rm_destroy(rm);
	for (unsigned i = 0; i < qd; i++)
		free(bufs[i]);
	free(bufs);
	return rate;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/var/tmp/rm_test_integrity.dat";
	const char *mode = argc > 2 ? argv[2] : "cycle";
	uint64_t nops = argc > 3 ? strtoull(argv[3], NULL, 0) : 20000;
	unsigned qd = argc > 4 ? (unsigned)strtoul(argv[4], NULL, 0) : 32;
	uint64_t seed = argc > 5 ? strtoull(argv[5], NULL, 0) : 12345;
	enum rm_lane lanes[RM_LANE_COUNT];
	unsigned nlanes = 0, lane_i = 0, avail;
	int cycle = !strcmp(mode, "cycle"), autom = !strcmp(mode, "auto");
	int probe = !strcmp(mode, "probe");
	int slow = 0;
	struct timespec gap = { 0, 0 };
	struct rm_config cfg;
	const struct rm_stats *st;
	struct rm *rm;
	struct rm_cqe cq[64];
	struct ctx c;
	uint64_t last_progress, sub = 0, comp = 0, err = 0;
	double rate = 0;
	int ret, can_poll;

	CHECK(qd >= 1 && qd <= 1024, "qd out of range");
	memset(&c, 0, sizeof(c));
	c.qd = qd;
	c.seed = seed ? seed : 1;
	c.total = NBLK + nops;

	rm_config_default(&cfg);
	cfg.lanes = RM_LANES_ALL;
	cfg.mode = RM_MODE_PINNED;
	ret = rm_init(&rm, &cfg);
	if (ret == -ENOSYS || ret == -EPERM || ret == -EACCES) {
		printf("SKIP test_integrity: io_uring_setup: %s\n",
		       strerror(-ret));
		return EXIT_SKIP;
	}
	CHECK(!ret, "rm_init: %s", strerror(-ret));
	rm_destroy(rm);

	c.fd = open_target(path, (uint64_t)NBLK * BS, 1);
	if (c.fd == -EINVAL) {
		printf("SKIP test_integrity: no O_DIRECT on %s\n", path);
		return EXIT_SKIP;
	}
	CHECK(c.fd >= 0, "open %s: %s", path, strerror(-c.fd));
	can_poll = target_can_poll(c.fd);

	if (probe) {
		/* Lane choice by trial, with trials far more often than in
		 * real use: the point is to change lanes under load. */
		rate = calibrate(c.fd, qd);
		cfg.mode = RM_MODE_AUTO;
		cfg.epoch_ns = (uint64_t)(64.0 * 1e9 / rate);
		if (cfg.epoch_ns < 500000)
			cfg.epoch_ns = 500000;
		cfg.probe_period_epochs = 4;
		cfg.probe_len_epochs = 1;
		/* Epochs of 64 completions are noisy, and a controller that
		 * allows for noise would rightly wait for more of them than
		 * this run has. Trials of fixed length keep the lanes
		 * changing, which is what is under test. */
		cfg.fixed_trials = 1;
	}
	if (autom) {
		cfg.probe_period_epochs = 0;	/* thresholds, not trials */
		/* Thresholds relative to what this device can do, so the
		 * fast phase is above rate_hi and the slow phase below
		 * rate_lo on any machine. */
		rate = calibrate(c.fd, qd);
		cfg.mode = RM_MODE_AUTO;
		cfg.rate_hi = 0.5 * rate;
		cfg.rate_lo = 0.2 * rate;
		cfg.min_dwell_epochs = 1;
		cfg.epoch_ns = (uint64_t)(20.0 * 1e9 / rate);
		if (cfg.epoch_ns < 500000)
			cfg.epoch_ns = 500000;
		gap.tv_nsec = (long)(1e9 / (0.1 * rate));
		if (gap.tv_nsec > 20000000)
			gap.tv_nsec = 20000000;
	}
	CHECK(!rm_init(&rm, &cfg), "rm_init");
	st = rm_get_stats(rm);
	avail = rm_lanes_available(rm);
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		bool polled = l == RM_LANE_IOPOLL || l == RM_LANE_HYBRID ||
			      l == RM_LANE_SQIOPOLL;

		/* pinning is strict, so only cycle through lanes that work */
		if ((avail & RM_LANE_BIT(l)) && !(polled && can_poll == 0))
			lanes[nlanes++] = (enum rm_lane)l;
	}

	if (!cycle && !autom && !probe) {
		unsigned l;

		for (l = 0; l < RM_LANE_COUNT; l++)
			if (!strcmp(mode, rm_lane_name((enum rm_lane)l)))
				break;
		CHECK(l < RM_LANE_COUNT, "unknown mode %s", mode);
		if (!(avail & RM_LANE_BIT(l))) {
			printf("SKIP test_integrity %s: lane absent\n", mode);
			rm_destroy(rm);
			close(c.fd);
			return EXIT_SKIP;
		}
		if ((l == RM_LANE_IOPOLL || l == RM_LANE_HYBRID ||
		     l == RM_LANE_SQIOPOLL) && can_poll == 0) {
			printf("SKIP test_integrity %s: %s has no poll queues\n",
			       mode, path);
			rm_destroy(rm);
			close(c.fd);
			return EXIT_SKIP;
		}
		CHECK(!rm_pin_lane(rm, (enum rm_lane)l), "pin");
	}

	c.bufs = calloc(qd, sizeof(*c.bufs));
	c.free_bufs = calloc(qd, sizeof(*c.free_bufs));
	c.ops = calloc(c.total, sizeof(*c.ops));
	CHECK(c.bufs && c.free_bufs && c.ops, "out of memory");
	for (unsigned i = 0; i < qd; i++) {
		c.bufs[i] = xalign(BS);
		c.free_bufs[c.nfree++] = (uint16_t)i;
	}

	last_progress = wall_ns();
	while (c.done < c.total) {
		unsigned qd_eff = slow ? 1 : qd;
		unsigned wait;
		int n;

		while (c.next < c.total && c.nfree &&
		       rm_inflight(rm) < qd_eff) {
			struct io_uring_sqe *sqe;

			/* Do not read a block while its first write is still
			 * in flight: no ring orders unlinked requests, so
			 * such a read may legitimately see the old content.
			 * Finish the fill before the mixed phase starts. */
			if (c.next >= NBLK && c.done < NBLK)
				break;
			if (slow)
				nanosleep(&gap, NULL);
			sqe = rm_get_sqe(rm, c.next);
			if (!sqe) {
				CHECK(errno == EBUSY || errno == EAGAIN,
				      "rm_get_sqe: %s", strerror(errno));
				break;
			}
			submit_one(&c, sqe);
			if (cycle && c.next % 97 == 0) {
				lane_i = (lane_i + 1) % nlanes;
				CHECK(!rm_pin_lane(rm, lanes[lane_i]), "pin");
			}
			/* alternate load after the fill, to make AUTO move */
			if (autom && c.next > NBLK &&
			    (c.next - NBLK) % 1500 == 0)
				slow = !slow;
		}

		switch (rng_next(&c.seed) % 4) {
		case 0:
			CHECK(rm_submit(rm) >= 0, "rm_submit");
			wait = 0;
			break;
		case 1:
			wait = 1;
			break;
		case 2:
			wait = rm_inflight(rm) < 4 ? rm_inflight(rm) : 4;
			break;
		default:
			CHECK(rm_flush(rm) >= 0, "rm_flush");
			wait = 0;
			break;
		}
		n = rm_reap(rm, cq, 64, wait);
		CHECK(n >= 0, "rm_reap: %s", strerror(-n));
		for (int i = 0; i < n; i++)
			complete_one(&c, &cq[i]);
		if (n)
			last_progress = wall_ns();
		CHECK(wall_ns() - last_progress < 60000000000ull,
		      "stalled: %llu of %llu done, %u in flight on %s",
		      (unsigned long long)c.done, (unsigned long long)c.total,
		      rm_inflight(rm), rm_lane_name(rm_current_lane(rm)));
	}

	for (uint64_t i = 0; i < c.total; i++)
		CHECK(c.ops[i].seen, "id %llu never completed",
		      (unsigned long long)i);
	CHECK(rm_inflight(rm) == 0, "%u left in flight", rm_inflight(rm));
	CHECK(rm_reap(rm, cq, 64, 0) == 0, "completions after the last one");
	CHECK(st->bogus_cqes == 0, "%llu bogus completions",
	      (unsigned long long)st->bogus_cqes);

	printf("test_integrity %-6s on %s: %llu requests, qd %u",
	       mode, path, (unsigned long long)c.total, qd);
	if (autom || probe)
		printf(", calibrated %.0f IOPS", rate);
	printf("\n");
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		sub += st->lane[l].submitted;
		comp += st->lane[l].completed;
		err += st->lane[l].errors;
		if (st->lane[l].completed)
			printf("  %-6s %7llu completed, %7llu enters, "
			       "%6llu spins, %6llu sleeps\n",
			       rm_lane_name((enum rm_lane)l),
			       (unsigned long long)st->lane[l].completed,
			       (unsigned long long)st->lane[l].enters,
			       (unsigned long long)st->lane[l].spins,
			       (unsigned long long)st->lane[l].sleeps);
	}
	printf("  route changes %llu, rerouted %llu, deferred submits %llu, "
	       "p99 <= %llu us\n",
	       (unsigned long long)st->route_changes,
	       (unsigned long long)st->rerouted,
	       (unsigned long long)st->deferred_submits,
	       (unsigned long long)(rm_latency_percentile(st->lat_hist, 0.99) /
				    1000));
	/* a rerouted request is submitted twice and completes once */
	CHECK(sub == c.total + st->rerouted && comp == c.total,
	      "submitted %llu completed %llu of %llu (+%llu rerouted)",
	      (unsigned long long)sub, (unsigned long long)comp,
	      (unsigned long long)c.total, (unsigned long long)st->rerouted);
	if (!autom && !probe)
		CHECK(st->rerouted == 0, "a pinned run rerouted");
	CHECK(err == 0, "%llu failed completions", (unsigned long long)err);

	if (cycle) {
		for (unsigned i = 0; i < nlanes; i++)
			CHECK(st->lane[lanes[i]].completed > 0,
			      "lane %s carried nothing",
			      rm_lane_name(lanes[i]));
		if (nlanes > 1)
			CHECK(st->route_changes >= c.total / 97 - 1,
			      "too few route changes");
	} else if (probe) {
		unsigned others = avail & ~RM_LANE_BIT(RM_LANE_IRQ);

		printf("  %llu trials, %llu changed the home lane\n",
		       (unsigned long long)st->probes,
		       (unsigned long long)st->probe_wins);
		/* at queue depth 1 an epoch can hold too few completions
		 * to compare lanes, and then the controller rightly waits */
		if (others && nops >= 6000 && qd >= 4)
			CHECK(st->probes > 0 || st->rerouted > 0,
			      "the controller never tried another lane");
		if (can_poll == 1)
			CHECK(st->rerouted == 0, "rerouted on a pollable disk");
	} else if (autom) {
		unsigned polled = avail & (RM_LANE_BIT(RM_LANE_IOPOLL) |
					   RM_LANE_BIT(RM_LANE_HYBRID));

		if (polled && nops >= 6000)
			CHECK(st->route_changes >= 2,
			      "the controller never moved (%llu changes)",
			      (unsigned long long)st->route_changes);
		/* without poll queues the polled lane refuses everything:
		 * the run must have survived that by rerouting */
		if (polled && can_poll == 0 && nops >= 6000)
			CHECK(st->rerouted > 0, "nothing was rerouted");
		if (can_poll == 1)
			CHECK(st->rerouted == 0, "rerouted on a pollable disk");
	} else {
		for (unsigned l = 0; l < RM_LANE_COUNT; l++)
			if (strcmp(mode, rm_lane_name((enum rm_lane)l)))
				CHECK(st->lane[l].completed == 0,
				      "pinned run leaked onto %s",
				      rm_lane_name((enum rm_lane)l));
		CHECK(st->route_changes <= 1, "pinned run changed route");
	}

	rm_destroy(rm);
	close(c.fd);
	for (unsigned i = 0; i < qd; i++)
		free(c.bufs[i]);
	free(c.bufs);
	free(c.free_bufs);
	free(c.ops);
	printf("PASS test_integrity %s\n", mode);
	return 0;
}
