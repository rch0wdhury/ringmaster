/* SPDX-License-Identifier: MIT */
/*
 * Controller logic with made-up numbers: no rings, no kernel. Includes
 * property tests for the two competitive bounds the design relies on.
 */
#include "test_util.h"

#include "rm_policy.h"

#include <string.h>

#define M_IRQ	RM_LANE_BIT(RM_LANE_IRQ)
#define M_IOP	RM_LANE_BIT(RM_LANE_IOPOLL)
#define M_HYB	RM_LANE_BIT(RM_LANE_HYBRID)
#define M_SQP	RM_LANE_BIT(RM_LANE_SQPOLL)

static struct rm_policy_cfg base_cfg(void)
{
	struct rm_policy_cfg c = {
		.rate_hi = 50000, .rate_lo = 20000, .rate_sqpoll = 0,
		.min_dwell_epochs = 2, .max_batch = 32,
		.max_defer_ns = 50000, .slo_p99_ns = 0,
	};
	return c;
}

static void feed(struct rm_policy_state *st, const struct rm_policy_cfg *c,
		 double rate, unsigned avail, unsigned faulted, unsigned times)
{
	struct rm_epoch_sample s = {
		.io_rate = rate, .completed = 1000, .p99_ns = 0,
		.avail_mask = avail, .faulted_mask = faulted,
	};

	for (unsigned i = 0; i < times; i++)
		rm_policy_step(st, c, &s);
}

static void test_lane_thresholds(void)
{
	struct rm_policy_cfg c = base_cfg();
	struct rm_policy_state st;
	unsigned all = M_IRQ | M_IOP | M_HYB;

	rm_policy_init(&st, &c, RM_LANE_IRQ);
	/* a high rate must outlast the dwell before the lane changes */
	feed(&st, &c, 80000, all, 0, 2);
	CHECK(st.lane == RM_LANE_IRQ, "changed before dwell ran out");
	feed(&st, &c, 80000, all, 0, 1);
	CHECK(st.lane == RM_LANE_HYBRID, "lane %d", st.lane);

	/* between the thresholds nothing moves, however long */
	feed(&st, &c, 30000, all, 0, 50);
	CHECK(st.lane == RM_LANE_HYBRID, "moved inside the hysteresis band");

	/* a low rate returns to the interrupt lane, again after the dwell */
	feed(&st, &c, 10000, all, 0, 1);
	CHECK(st.lane == RM_LANE_IRQ, "lane %d", st.lane);

	/* an idle engine never polls */
	feed(&st, &c, 0, all, 0, 20);
	CHECK(st.lane == RM_LANE_IRQ, "idle moved off irq");
}

static void test_lane_availability(void)
{
	struct rm_policy_cfg c = base_cfg();
	struct rm_policy_state st;

	/* without hybrid, plain IOPOLL is the polled lane */
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	feed(&st, &c, 90000, M_IRQ | M_IOP, 0, 5);
	CHECK(st.lane == RM_LANE_IOPOLL, "lane %d", st.lane);

	/* with no polled lane at all, stay on interrupts */
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	feed(&st, &c, 90000, M_IRQ, 0, 10);
	CHECK(st.lane == RM_LANE_IRQ, "lane %d", st.lane);

	/* a faulted current lane is left at once, dwell or not */
	rm_policy_init(&st, &c, RM_LANE_HYBRID);
	feed(&st, &c, 90000, M_IRQ | M_IOP | M_HYB, M_HYB, 1);
	CHECK(st.lane != RM_LANE_HYBRID, "stayed on a faulted lane");
	/* and a faulted lane is never chosen again */
	feed(&st, &c, 90000, M_IRQ | M_IOP | M_HYB, M_HYB | M_IOP, 20);
	CHECK(st.lane == RM_LANE_IRQ, "lane %d", st.lane);
}

static void test_sqpoll_band(void)
{
	struct rm_policy_cfg c = base_cfg();
	struct rm_policy_state st;
	unsigned all = M_IRQ | M_IOP | M_HYB | M_SQP;

	c.rate_sqpoll = 150000;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	feed(&st, &c, 200000, all, 0, 3);
	CHECK(st.lane == RM_LANE_SQPOLL, "lane %d", st.lane);
	/* stays while the rate is within 30% of the threshold */
	feed(&st, &c, 120000, all, 0, 10);
	CHECK(st.lane == RM_LANE_SQPOLL, "left sqpoll too early");
	/* clearly lower but still busy: fall to the polled lane */
	feed(&st, &c, 80000, all, 0, 3);
	CHECK(st.lane == RM_LANE_HYBRID, "lane %d", st.lane);

	/* rate_sqpoll == 0 means the controller never picks SQPOLL */
	c.rate_sqpoll = 0;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	feed(&st, &c, 1e9, all, 0, 10);
	CHECK(st.lane != RM_LANE_SQPOLL, "picked sqpoll while disabled");
}

static void test_slo_caps(void)
{
	struct rm_policy_cfg c = base_cfg();
	struct rm_policy_state st;
	struct rm_epoch_sample s = {
		.io_rate = 30000, .completed = 1000,
		.avail_mask = M_IRQ, .faulted_mask = 0,
	};

	/* no target: caps stay at their configured maximum */
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	s.p99_ns = 10000000;
	rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 32 && st.defer_cap_ns == 50000, "caps moved");

	/* over the target: halve, down to the floor, never below */
	c.slo_p99_ns = 200000;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	s.p99_ns = 400000;
	rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 16 && st.defer_cap_ns == 25000, "no decrease");
	for (int i = 0; i < 40; i++)
		rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 1, "batch cap %u", st.batch_cap);
	CHECK(st.defer_cap_ns == RM_MIN_DEFER_NS, "defer cap floor");

	/* comfortably inside: climb back, never above the maximum */
	s.p99_ns = 100000;
	for (int i = 0; i < 200; i++)
		rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 32, "batch cap %u", st.batch_cap);
	CHECK(st.defer_cap_ns == 50000, "defer cap %llu",
	      (unsigned long long)st.defer_cap_ns);

	/* just inside the target: hold */
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	st.batch_cap = 7;
	st.defer_cap_ns = 9000;
	s.p99_ns = 190000;
	rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 7 && st.defer_cap_ns == 9000, "moved in band");

	/* too few samples to judge a tail: hold */
	s.p99_ns = 900000;
	s.completed = 3;
	rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 7, "judged on 3 samples");
}

static void test_batch_rule(void)
{
	uint64_t seed = 42;

	CHECK(!rm_batch_should_flush(0, 0, 0, 100, 8, 10, 10), "empty flush");
	CHECK(rm_batch_deadline(0, 0, 0, 10, 10) == UINT64_MAX, "empty");
	/* the batch cap and the defer cap both force a submit */
	CHECK(rm_batch_should_flush(8, 100, 0, 100, 8, 1000000, 1000000),
	      "batch cap ignored");
	CHECK(rm_batch_should_flush(1, 100, 0, 600, 8, 1000000, 500),
	      "defer cap ignored");
	/* one request: its own delay reaching the cost triggers it */
	CHECK(!rm_batch_should_flush(1, 100, 0, 1099, 8, 1000, 1000000), "early");
	CHECK(rm_batch_should_flush(1, 100, 0, 1100, 8, 1000, 1000000), "late");

	/* the deadline is exactly the first instant the rule turns true */
	for (int it = 0; it < 20000; it++) {
		unsigned n = 1 + (unsigned)(rng_next(&seed) % 40);
		uint64_t base = rng_next(&seed) % 1000000;
		uint64_t cost = 1 + rng_next(&seed) % 5000;
		uint64_t cap = 1 + rng_next(&seed) % 20000;
		uint64_t sum = 0, last = 0, d;

		for (unsigned i = 1; i < n; i++) {
			last += rng_next(&seed) % 300;
			sum += last;
		}
		d = rm_batch_deadline(n, base, sum, cost, cap);
		if (d < base + last)
			continue;	/* due before the last one arrived */
		CHECK(rm_batch_should_flush(n, base, sum, d, 1000, cost, cap),
		      "not due at its own deadline");
		if (d > base + last)
			CHECK(!rm_batch_should_flush(n, base, sum, d - 1, 1000,
						     cost, cap),
			      "due before its deadline");
	}
}

/*
 * Batch-or-submit is the dynamic TCP acknowledgment problem. Cost = one
 * unit `c` per submit + the total time requests spent waiting. The rule
 * "submit when the accumulated wait equals c" is 2-competitive. Check it
 * against the offline optimum, found by dynamic programming.
 */
static uint64_t offline_opt(const uint64_t *a, unsigned n, uint64_t c)
{
	uint64_t *dp = calloc(n + 1, sizeof(*dp));
	uint64_t *pre = calloc(n + 1, sizeof(*pre));
	uint64_t best;

	for (unsigned i = 0; i < n; i++)
		pre[i + 1] = pre[i] + a[i];
	for (unsigned i = 1; i <= n; i++) {
		dp[i] = UINT64_MAX;
		/* the last group is a[j..i-1], submitted when a[i-1] arrives */
		for (unsigned j = 0; j < i; j++) {
			uint64_t wait = (uint64_t)(i - j) * a[i - 1] -
					(pre[i] - pre[j]);
			uint64_t v = dp[j] + c + wait;

			if (v < dp[i])
				dp[i] = v;
		}
	}
	best = dp[n];
	free(dp);
	free(pre);
	return best;
}

static uint64_t online_cost(const uint64_t *a, unsigned n, uint64_t c)
{
	uint64_t cost = 0, base = 0, sum = 0;
	unsigned pend = 0;

	for (unsigned i = 0; i <= n; i++) {
		uint64_t t = i < n ? a[i] : UINT64_MAX;

		if (pend) {
			uint64_t d = rm_batch_deadline(pend, base, sum, c,
						       UINT64_MAX);
			if (d <= t) {
				cost += c + rm_batch_delay(pend, base, sum, d);
				pend = 0;
			}
		}
		if (i == n)
			break;
		if (!pend) {
			base = t;
			sum = 0;
		} else {
			sum += t - base;
		}
		pend++;
	}
	return cost;
}

static void test_batch_competitive(void)
{
	uint64_t seed = 7;
	double worst = 0;

	for (int it = 0; it < 3000; it++) {
		unsigned n = 1 + (unsigned)(rng_next(&seed) % 300);
		uint64_t c = 200 + rng_next(&seed) % 5000;
		uint64_t *a = calloc(n, sizeof(*a));
		uint64_t t = 1000, on, opt;
		unsigned style = (unsigned)(rng_next(&seed) % 4);

		for (unsigned i = 0; i < n; i++) {
			uint64_t gap;

			switch (style) {
			case 0:	/* dense */
				gap = rng_next(&seed) % (c / 20 + 1);
				break;
			case 1:	/* sparse */
				gap = c + rng_next(&seed) % (4 * c);
				break;
			case 2:	/* bursts with long pauses */
				gap = rng_next(&seed) % 10 ? rng_next(&seed) % 8
							   : 3 * c;
				break;
			default: /* around the break-even gap */
				gap = rng_next(&seed) % (2 * c);
				break;
			}
			t += gap;
			a[i] = t;
		}
		on = online_cost(a, n, c);
		opt = offline_opt(a, n, c);
		/* integer deadlines round up by under 1 ns per request */
		CHECK(on <= 2 * opt + n,
		      "online %llu > 2 x optimum %llu (n=%u c=%llu style=%u)",
		      (unsigned long long)on, (unsigned long long)opt, n,
		      (unsigned long long)c, style);
		if ((double)on / (double)opt > worst)
			worst = (double)on / (double)opt;
		free(a);
	}
	printf("  batch rule: worst online/optimum ratio %.3f (bound 2)\n",
	       worst);
	CHECK(worst > 1.0, "the adversarial styles should cost something");
}

/*
 * Poll-or-sleep is ski rental. A completion arrives x ns after the wait
 * begins. Spinning costs 1 per ns; sleeping costs wake_cost once. The
 * optimum is min(x, wake_cost); spin-then-sleep pays at most twice that.
 */
static void test_spin_competitive(void)
{
	uint64_t wake = 5000;
	uint64_t budget = rm_spin_budget_ns(RM_LANE_IRQ, wake);

	CHECK(budget == wake, "spin budget %llu", (unsigned long long)budget);
	CHECK(rm_spin_budget_ns(RM_LANE_SQPOLL, wake) == wake, "sqpoll");
	/* the kernel polls for these: no user-space spinning */
	CHECK(rm_spin_budget_ns(RM_LANE_IOPOLL, wake) == 0, "iopoll spins");
	CHECK(rm_spin_budget_ns(RM_LANE_HYBRID, wake) == 0, "hybrid spins");

	for (uint64_t x = 0; x < 4 * wake; x += 37) {
		uint64_t online = x <= budget ? x : budget + wake;
		uint64_t opt = x < wake ? x : wake;

		CHECK(online <= 2 * opt, "x=%llu online=%llu opt=%llu",
		      (unsigned long long)x, (unsigned long long)online,
		      (unsigned long long)opt);
	}
}


/*
 * The library has no thread: it applies the batch rule when the caller is
 * in it. If a rule-fired submit comes at most eps after its deadline, the
 * cost is at most 2 x optimum + n x eps. Replay traces in which the rule is
 * evaluated only at arrivals and at random other moments.
 */
static void test_batch_late(void)
{
	uint64_t seed = 99;
	double worst = 0;
	uint64_t worst_late = 0;

	for (int it = 0; it < 2000; it++) {
		unsigned n = 1 + (unsigned)(rng_next(&seed) % 200);
		uint64_t c = 200 + rng_next(&seed) % 5000;
		uint64_t maxgap = 1 + rng_next(&seed) % (8 * c);
		uint64_t *a = calloc(n, sizeof(*a));
		uint64_t t = 1000, now, cost = 0, base = 0, sum = 0, late = 0;
		uint64_t opt;
		unsigned pend = 0, i = 0;

		for (unsigned k = 0; k < n; k++) {
			t += rng_next(&seed) % (2 * c);
			a[k] = t;
		}
		now = a[0];
		while (i < n || pend) {
			/* the caller shows up: at the next arrival, or at
			 * some moment of its own before that */
			uint64_t visit = now + 1 + rng_next(&seed) % maxgap;

			if (i < n && a[i] <= visit) {
				now = a[i++];
				if (!pend) {
					base = now;
					sum = 0;
				} else {
					sum += now - base;
				}
				pend++;
			} else {
				now = visit;
			}
			if (pend && rm_batch_should_flush(pend, base, sum, now,
							  UINT32_MAX, c,
							  UINT64_MAX)) {
				uint64_t due = rm_batch_deadline(pend, base, sum,
								 c, UINT64_MAX);

				CHECK(now >= due, "fired before its deadline");
				if (now - due > late)
					late = now - due;
				cost += c + rm_batch_delay(pend, base, sum, now);
				pend = 0;
			}
		}
		opt = offline_opt(a, n, c);
		CHECK(cost <= 2 * opt + (uint64_t)n * late + n,
		      "late rule %llu > 2 x %llu + %u x %llu",
		      (unsigned long long)cost, (unsigned long long)opt, n,
		      (unsigned long long)late);
		if ((double)cost / (double)opt > worst)
			worst = (double)cost / (double)opt;
		if (late > worst_late)
			worst_late = late;
		free(a);
	}
	printf("  late evaluation: cost <= 2 x optimum + n x lateness on "
	       "2000 traces (worst plain ratio %.1f)\n", worst);
	CHECK(worst > 2.0, "these traces should break the plain bound");
}

/* ---- lane choice by measurement ---- */

#define M_SQI	RM_LANE_BIT(RM_LANE_SQIOPOLL)

static struct rm_policy_cfg probe_cfg(void)
{
	struct rm_policy_cfg c = base_cfg();

	c.probe_period_epochs = 100;
	c.probe_len_epochs = 2;
	c.probe_gain = 0.10;
	c.probe_gain_core = 0.20;
	c.core_price = 0;	/* the fixed margins; test_price covers the price */
	return c;
}

struct env {
	double rate[RM_LANE_COUNT];	/* what each lane would deliver */
	double cores[RM_LANE_COUNT];	/* what its caller would burn */
	double noise;			/* +- this fraction, uniform */
	double beat;			/* +- this fraction, every other epoch:
					 * time slices on a shared CPU */
	unsigned batch;			/* completions one reap returns; 0 = unknown */
	uint64_t tick;
	unsigned avail, faulted;
	uint64_t completed;		/* per epoch; 0 = derive from rate */
	uint64_t seed;
	uint64_t on[RM_LANE_COUNT];	/* epochs spent on each lane */
};

static void run_env(struct rm_policy_state *st, const struct rm_policy_cfg *c,
		    struct env *e, unsigned epochs)
{
	for (unsigned i = 0; i < epochs; i++) {
		double r = e->rate[st->lane];
		struct rm_epoch_sample s;

		if (e->noise > 0) {
			double u = (double)(rng_next(&e->seed) % 20001) / 10000.0 - 1.0;

			r *= 1.0 + e->noise * u;
		}
		if (e->beat > 0)
			r *= e->tick++ & 1 ? 1.0 + e->beat : 1.0 - e->beat;
		memset(&s, 0, sizeof(s));
		s.batch = e->batch;
		s.raw_rate = r;
		s.io_rate = r;
		s.cores = e->cores[st->lane];
		s.completed = e->completed ? e->completed : (uint64_t)(r / 100.0);
		s.avail_mask = e->avail;
		s.faulted_mask = e->faulted;
		e->on[st->lane]++;
		rm_policy_step(st, c, &s);
	}
}

static void test_probe(void)
{
	struct rm_policy_cfg c = probe_cfg();
	struct rm_policy_state st;
	struct env e;
	unsigned all = M_IRQ | M_IOP | M_HYB, n;

	/* The case a threshold cannot solve: interrupts deliver 45k, the
	 * threshold would be 50k, and polling would deliver 80k. */
	memset(&e, 0, sizeof(e));
	e.avail = all;
	e.seed = 5;
	e.rate[RM_LANE_IRQ] = 45000;
	e.rate[RM_LANE_HYBRID] = 80000;
	e.rate[RM_LANE_IOPOLL] = 78000;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 20);	/* 8 epochs of warm-up come first (0.5) */
	CHECK(st.home == RM_LANE_HYBRID, "did not find the faster lane: home %d "
	      "after 20 epochs", st.home);
	memset(e.on, 0, sizeof(e.on));
	run_env(&st, &c, &e, 20000);
	CHECK(st.home == RM_LANE_HYBRID, "left the faster lane");
	CHECK(e.on[RM_LANE_HYBRID] >= 19800, "only %llu of 20000 epochs on the "
	      "best lane", (unsigned long long)e.on[RM_LANE_HYBRID]);

	/* The workload turns CPU-bound: every lane now delivers the same.
	 * The cheaper lane must win the tie, and soon. */
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		e.rate[l] = 30000;
	for (n = 0; n < 100 && st.home != RM_LANE_IRQ; n++)
		run_env(&st, &c, &e, 1);
	CHECK(st.home == RM_LANE_IRQ, "kept polling for nothing");
	/* 0.5: a shift restarts the home lane's history, and four
	 * epochs of it are wanted before the next trial */
	CHECK(n <= 30, "took %u epochs to give up polling", n);

	/* Equal lanes: stay on interrupts, and try the others less and
	 * less often. */
	memset(e.on, 0, sizeof(e.on));
	run_env(&st, &c, &e, 50000);
	CHECK(st.home == RM_LANE_IRQ, "moved off interrupts on a tie");
	CHECK(e.on[RM_LANE_IRQ] >= 49500, "trials took %llu of 50000 epochs",
	      (unsigned long long)(50000 - e.on[RM_LANE_IRQ]));

	/* A gain below the margin does not pay for the spinning. */
	e.rate[RM_LANE_HYBRID] = 31500;		/* +5% */
	e.rate[RM_LANE_IOPOLL] = 32000;
	run_env(&st, &c, &e, 5000);
	CHECK(st.home == RM_LANE_IRQ, "moved for a 5%% gain");

	/* Noise of +-3% on equal lanes must not look like a gain. */
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		e.rate[l] = 30000;
	e.noise = 0.03;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 50000);
	CHECK(st.probe_wins == 0, "%llu trials won on noise",
	      (unsigned long long)st.probe_wins);
	e.noise = 0;

	/* A refused lane is never tried; one refused mid-trial is left. */
	e.faulted = M_IOP | M_HYB;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 3000);
	CHECK(st.probes == 0 && st.lane == RM_LANE_IRQ, "tried a refused lane");
	e.faulted = 0;
	e.rate[RM_LANE_HYBRID] = 80000;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	for (n = 0; n < 50 && st.lane == RM_LANE_IRQ; n++)
		run_env(&st, &c, &e, 1);
	CHECK(st.probing && st.lane != RM_LANE_IRQ, "no trial started");
	e.faulted = M_IOP | M_HYB;
	run_env(&st, &c, &e, 1);
	CHECK(st.lane == RM_LANE_IRQ && !st.probing, "stayed on a refused lane");
	e.faulted = 0;

	/* Too quiet to compare: no trials, and a polling home is given up. */
	rm_policy_init(&st, &c, RM_LANE_HYBRID);
	e.completed = 5;
	run_env(&st, &c, &e, 40);
	CHECK(st.home == RM_LANE_IRQ && st.probes == 0, "polled an idle device");
	e.completed = 0;

	/* A lane that holds a core needs the larger margin. */
	memset(e.rate, 0, sizeof(e.rate));
	e.avail = M_IRQ | M_SQP | M_SQI;
	e.rate[RM_LANE_IRQ] = 45000;
	e.rate[RM_LANE_SQPOLL] = 52000;		/* +15.5% */
	e.rate[RM_LANE_SQIOPOLL] = 60000;	/* +33% */
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 30);
	CHECK(st.home == RM_LANE_SQIOPOLL, "home %d", st.home);
	e.rate[RM_LANE_SQIOPOLL] = 52000;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 3000);
	CHECK(st.home == RM_LANE_IRQ, "gave a core away for 15%%");
}

/* The guard that stops the spin while the CPU is shared. */
static void test_spin_guard(void)
{
	struct rm_spin_guard g;
	unsigned i, on;

	/* a free CPU with stray preemptions never trips it */
	memset(&g, 0, sizeof(g));
	for (i = 0; i < 10000; i++)
		CHECK(rm_spin_guard_step(&g, i % 7 == 0), "tripped on noise");
	CHECK(g.trips == 0, "trips on a free CPU");

	/* a shared CPU trips it within four epochs, for one second */
	memset(&g, 0, sizeof(g));
	for (i = 0; i < 4 && rm_spin_guard_step(&g, true); i++)
		;
	CHECK(i < 4 && g.trips == 1, "not tripped after %u epochs", i);
	CHECK(g.hold == RM_GUARD_HOLD_MIN, "first hold %u", g.hold);

	/* while the CPU stays shared the holds double and the spin is on
	 * for a vanishing share of the time. A thread that does not spin is
	 * not preempted, so the hold sees no preemption at all. */
	memset(&g, 0, sizeof(g));
	on = 0;
	for (i = 0; i < 100000; i++) {
		bool spinning = !g.hold;

		on += spinning;
		rm_spin_guard_step(&g, spinning);
	}
	CHECK(g.backoff == RM_GUARD_HOLD_MAX, "backoff %u", g.backoff);
	CHECK(on * 100 < i, "spin on for %u of %u epochs", on, i);

	/* the CPU becomes free: after the hold the spin stays on, and a
	 * later episode starts from the short hold again */
	for (i = 0; i < RM_GUARD_HOLD_MAX + 1; i++)
		rm_spin_guard_step(&g, false);
	CHECK(!g.hold, "still held on a free CPU");
	for (i = 0; i < 1000; i++)
		CHECK(rm_spin_guard_step(&g, false), "spin off on a free CPU");
	for (i = 0; i < 4 && rm_spin_guard_step(&g, true); i++)
		;
	CHECK(g.hold == RM_GUARD_HOLD_MIN, "later episode holds %u", g.hold);
	printf("ok spin guard\n");
}

/* ---- lane choice by price: gain per extra core ---- */

#define ON(e, l) ((unsigned long long)(e).on[l])

static void price_env(struct env *e, unsigned avail)
{
	memset(e, 0, sizeof(*e));
	e->avail = avail;
	e->seed = 11;
	e->noise = 0.01;
}

static void test_price(void)
{
	struct rm_policy_cfg c = probe_cfg();
	struct rm_policy_state st;
	struct env e;
	unsigned one = M_IRQ | M_IOP, all = one | M_SQP;

	c.core_price = 0.20;
	c.probe_noise = 0.03;

	/* Shallow queue, as measured at depth 8: polling is 3.4% faster and
	 * burns 0.7 of a core more. Not worth it; and from polling, the
	 * cheaper lane takes over. */
	price_env(&e, one);
	e.rate[RM_LANE_IRQ] = 100900; e.cores[RM_LANE_IRQ] = 0.30;
	e.rate[RM_LANE_IOPOLL] = 104300; e.cores[RM_LANE_IOPOLL] = 1.00;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 20000);
	CHECK(st.home == RM_LANE_IRQ, "bought 3%% with 0.7 of a core");
	CHECK(e.on[RM_LANE_IRQ] >= 19700, "%llu of 20000 epochs at home",
	      ON(e, RM_LANE_IRQ));
	rm_policy_init(&st, &c, RM_LANE_IOPOLL);
	run_env(&st, &c, &e, 400);
	CHECK(st.home == RM_LANE_IRQ, "kept a core busy for 3%%");

	/* Deep queue, as measured at depth 64: both lanes use the whole
	 * core and polling is 6% faster. A free gain: take it and keep it. */
	price_env(&e, one);
	e.rate[RM_LANE_IRQ] = 470000; e.cores[RM_LANE_IRQ] = 1.00;
	e.rate[RM_LANE_IOPOLL] = 498000; e.cores[RM_LANE_IOPOLL] = 1.00;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 400);
	CHECK(st.home == RM_LANE_IOPOLL, "left a free 6%% on the table");
	memset(e.on, 0, sizeof(e.on));
	run_env(&st, &c, &e, 20000);
	CHECK(st.home == RM_LANE_IOPOLL && e.on[RM_LANE_IOPOLL] >= 19700,
	      "did not stay: %llu of 20000", ON(e, RM_LANE_IOPOLL));

	/* A kernel submission thread costs a core. With 2 us of work per
	 * request at depth 128 it adds 39%: take it. With 0.5 us it adds 8%:
	 * leave it. When the work goes away it loses to plain polling. */
	price_env(&e, all);
	e.rate[RM_LANE_IRQ] = 280000; e.cores[RM_LANE_IRQ] = 1.00;
	e.rate[RM_LANE_IOPOLL] = 321000; e.cores[RM_LANE_IOPOLL] = 1.00;
	e.rate[RM_LANE_SQPOLL] = 446000; e.cores[RM_LANE_SQPOLL] = 1.00;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 600);
	CHECK(st.home == RM_LANE_SQPOLL, "home %d: a core for 39%% refused",
	      st.home);
	e.rate[RM_LANE_IRQ] = 441000;
	e.rate[RM_LANE_IOPOLL] = 541000;
	e.rate[RM_LANE_SQPOLL] = 587000;
	run_env(&st, &c, &e, 600);
	CHECK(st.home == RM_LANE_IOPOLL, "home %d: a core held for 8%%",
	      st.home);
	memset(e.on, 0, sizeof(e.on));
	run_env(&st, &c, &e, 20000);
	CHECK(st.home == RM_LANE_IOPOLL && e.on[RM_LANE_SQPOLL] < 300,
	      "kept trying the thread: %llu epochs", ON(e, RM_LANE_SQPOLL));

	/* Two lanes of equal worth do not trade places. */
	price_env(&e, one);
	e.noise = 0.02;
	e.rate[RM_LANE_IRQ] = 300000; e.cores[RM_LANE_IRQ] = 0.90;
	e.rate[RM_LANE_IOPOLL] = 306000; e.cores[RM_LANE_IOPOLL] = 1.00;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	{
		unsigned moves = 0;
		enum rm_lane last = st.home;

		for (unsigned i = 0; i < 50000; i++) {
			run_env(&st, &c, &e, 1);
			if (st.home != last) {
				moves++;
				last = st.home;
			}
		}
		CHECK(moves <= 2, "equal lanes traded places %u times", moves);
	}

	/* A shared CPU: every lane gets the same third of a core, so only
	 * throughput counts. */
	price_env(&e, one);
	e.rate[RM_LANE_IRQ] = 176000; e.cores[RM_LANE_IRQ] = 0.33;
	e.rate[RM_LANE_IOPOLL] = 201000; e.cores[RM_LANE_IOPOLL] = 0.33;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 400);
	CHECK(st.home == RM_LANE_IOPOLL, "shared CPU: slower lane kept");
	/* A shared CPU is noisy: one epoch can hold twice the completions of
	 * the next. Lanes within a tenth of each other must not trade places,
	 * a lane 30% faster must still be found, and a home lane 27% slower
	 * than a cheaper one must still be left. */
	price_env(&e, one);
	e.noise = 0.5;
	e.rate[RM_LANE_IRQ] = 143000; e.cores[RM_LANE_IRQ] = 0.30;
	e.rate[RM_LANE_IOPOLL] = 150000; e.cores[RM_LANE_IOPOLL] = 0.33;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	{
		unsigned moves = 0;
		enum rm_lane last = st.home;

		for (unsigned i = 0; i < 20000; i++) {
			run_env(&st, &c, &e, 1);
			if (st.home != last) {
				moves++;
				last = st.home;
			}
		}
		CHECK(moves <= 6, "noisy near-equal lanes traded places %u "
		      "times in 200 s", moves);
	}
	price_env(&e, one);
	e.noise = 0.5;
	e.rate[RM_LANE_IRQ] = 143000; e.cores[RM_LANE_IRQ] = 0.30;
	e.rate[RM_LANE_IOPOLL] = 111000; e.cores[RM_LANE_IOPOLL] = 0.33;
	rm_policy_init(&st, &c, RM_LANE_IOPOLL);
	run_env(&st, &c, &e, 1500);
	CHECK(st.home == RM_LANE_IRQ, "noisy: stayed on a lane 27%% slower");
	memset(e.on, 0, sizeof(e.on));
	run_env(&st, &c, &e, 20000);
	CHECK(e.on[RM_LANE_IRQ] >= 18500, "noisy: %llu of 20000 epochs on "
	      "the better lane", ON(e, RM_LANE_IRQ));
	price_env(&e, all);
	e.noise = 0.5;
	e.rate[RM_LANE_IRQ] = 176000; e.cores[RM_LANE_IRQ] = 0.33;
	e.rate[RM_LANE_IOPOLL] = 201000; e.cores[RM_LANE_IOPOLL] = 0.33;
	e.rate[RM_LANE_SQPOLL] = 362000; e.cores[RM_LANE_SQPOLL] = 0.33;
	rm_policy_init(&st, &c, RM_LANE_IOPOLL);
	run_env(&st, &c, &e, 3000);
	CHECK(st.home == RM_LANE_SQPOLL, "noisy: home %d, missed a lane 80%% "
	      "faster", st.home);
	printf("ok lane choice by price per core, quiet and noisy\n");
}

/* ---- a trial is a test that ends when the answer is clear ---- */

static void test_sequential(void)
{
	struct rm_policy_cfg c = probe_cfg();
	unsigned one = RM_LANE_BIT(RM_LANE_IRQ) | RM_LANE_BIT(RM_LANE_IOPOLL);
	struct rm_policy_state st;
	struct env e;

	c.core_price = 0.20;
	c.probe_noise = 0.03;

	/* Steady throughput: a lane that is far off is ruled out in the two
	 * epochs a trial has always taken. */
	price_env(&e, one);
	e.noise = 0.005;
	e.rate[RM_LANE_IRQ] = 317000; e.cores[RM_LANE_IRQ] = 0.75;
	e.rate[RM_LANE_IOPOLL] = 250000; e.cores[RM_LANE_IOPOLL] = 1.00;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 3000);
	CHECK(st.home == RM_LANE_IRQ && st.probes >= 3, "no trials");
	CHECK(st.trial_epochs == st.probes * c.probe_len_epochs,
	      "steady: %llu trials took %llu epochs",
	      (unsigned long long)st.probes,
	      (unsigned long long)st.trial_epochs);

	/* A shared CPU, as measured: single epochs differ by 40% and more,
	 * means of a few epochs hardly at all. Taken for independent noise
	 * that hides an 8% gain for good; measured in blocks it does not.
	 * And a lane 22% worse still goes quickly. */
	price_env(&e, one);
	e.noise = 0.02;
	e.beat = 0.40;
	e.rate[RM_LANE_IRQ] = 191500; e.cores[RM_LANE_IRQ] = 0.33;
	e.rate[RM_LANE_IOPOLL] = 207000; e.cores[RM_LANE_IOPOLL] = 0.33;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 300);
	CHECK(st.home == RM_LANE_IOPOLL,
	      "shared CPU: an 8%% gain not found in 3 s (%llu trials, %llu epochs)",
	      (unsigned long long)st.probes, (unsigned long long)st.trial_epochs);
	{
		unsigned moves = 0;
		enum rm_lane last = st.home;

		memset(e.on, 0, sizeof(e.on));
		for (unsigned i = 0; i < 20000; i++) {
			run_env(&st, &c, &e, 1);
			if (st.home != last) {
				moves++;
				last = st.home;
			}
		}
		CHECK(moves <= 2 && e.on[RM_LANE_IOPOLL] >= 19000,
		      "shared CPU: %u moves, %llu of 20000 on the better lane",
		      moves, ON(e, RM_LANE_IOPOLL));
	}
	price_env(&e, one);
	e.noise = 0.02;
	e.beat = 0.40;
	e.rate[RM_LANE_IRQ] = 143200; e.cores[RM_LANE_IRQ] = 0.30;
	e.rate[RM_LANE_IOPOLL] = 111100; e.cores[RM_LANE_IOPOLL] = 0.33;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 3000);
	CHECK(st.home == RM_LANE_IRQ && st.probe_wins == 0,
	      "shared CPU: took a lane 22%% worse");
	CHECK(st.probes && st.trial_epochs <= st.probes * 12,
	      "shared CPU: %llu trials of a lane 22%% worse took %llu epochs",
	      (unsigned long long)st.probes,
	      (unsigned long long)st.trial_epochs);

	/* Lanes too close to tell apart: the trial gives up after
	 * RM_TRIAL_MAX epochs, and the next one waits longer. With retries
	 * at most 16 periods apart that leaves 64 epochs in 1664 on a lane
	 * that is, after all, close. */
	price_env(&e, one);
	e.noise = 0.30;
	e.rate[RM_LANE_IRQ] = 143000; e.cores[RM_LANE_IRQ] = 0.30;
	e.rate[RM_LANE_IOPOLL] = 147000; e.cores[RM_LANE_IOPOLL] = 0.30;
	rm_policy_init(&st, &c, RM_LANE_IRQ);
	run_env(&st, &c, &e, 20000);
	CHECK(st.trial_epochs <= st.probes * RM_TRIAL_MAX &&
	      st.trial_epochs * 12 <= 20000,
	      "close lanes: %llu epochs on trial of 20000",
	      (unsigned long long)st.trial_epochs);
	printf("ok a trial ends when the answer is clear\n");
}

/* ---- completions are counted a batch at a time ---- */

static void test_grain(void)
{
	struct rm_policy_cfg c = probe_cfg();
	unsigned mask = RM_LANE_BIT(RM_LANE_IRQ) | RM_LANE_BIT(RM_LANE_HYBRID);

	c.core_price = 0.20;
	c.probe_noise = 0.03;

	/* As traced on NVMe in round 6: depth 32, 50 us of work per request,
	 * so about 194 completions to a 10 ms epoch. On the interrupt lane a
	 * reap returns 32 at a time and the epochs alternate between 17.9k
	 * and 20.9k. The hybrid lane is steady at 19.15k, 1.3% slower. But
	 * a change of lane moved one batch from the first epoch on the new
	 * lane into the second: 16.45k, then 21.55k. The first is skipped,
	 * the second measured, and a trial of two epochs read 4.9% high and
	 * took the slower lane. Told the batch size, it must not. */
	for (unsigned known = 0; known < 2; known++) {
		struct rm_policy_state st;
		enum rm_lane last = RM_LANE_IRQ;
		unsigned since = 0;
		uint64_t tick = 0;

		rm_policy_init(&st, &c, RM_LANE_IRQ);
		for (unsigned i = 0; i < 6000; i++) {
			struct rm_epoch_sample s;
			double r;

			if (st.lane != last) {
				last = st.lane;
				since = 0;
			}
			if (st.lane == RM_LANE_IRQ)
				r = tick++ & 1 ? 20900 : 17900;
			else
				r = since == 0 ? 16450 : since == 1 ? 21550 : 19150;
			since++;
			memset(&s, 0, sizeof(s));
			s.raw_rate = s.io_rate = r;
			s.cores = 1.0;
			s.depth = 32;
			s.completed = (uint64_t)(r / 100);
			s.batch = !known ? 0 : st.lane == RM_LANE_IRQ ? 32 : 4;
			s.avail_mask = mask;
			rm_policy_step(&st, &c, &s);
		}
		if (!known) {
			/* this is the artifact; if it stops showing here the
			 * check below checks nothing */
			CHECK(st.probe_wins > 0,
			      "without batch sizes the misplaced batch fooled nobody");
		} else {
			CHECK(st.probes > 0, "no trials");
			CHECK(st.probe_wins == 0 && st.home == RM_LANE_IRQ,
			      "a misplaced batch changed the lane (%llu times)",
			      (unsigned long long)st.probe_wins);
			/* such a trial runs until a batch is small against
			 * what it has counted: 16 epochs here */
			CHECK(st.trial_epochs >= st.probes * 8 &&
			      st.trial_epochs <= st.probes * 32,
			      "%llu trials took %llu epochs",
			      (unsigned long long)st.probes,
			      (unsigned long long)st.trial_epochs);
		}
	}

	/* Where a batch is small against an epoch nothing changes: 6000
	 * completions to an epoch, batches of 64, a lane 9% faster on the
	 * same CPU is taken in a trial of two epochs. */
	{
		struct rm_policy_state st;
		struct env e;

		price_env(&e, RM_LANE_BIT(RM_LANE_IRQ) | RM_LANE_BIT(RM_LANE_IOPOLL));
		e.noise = 0.005;
		e.rate[RM_LANE_IRQ] = 538000; e.cores[RM_LANE_IRQ] = 1.0;
		e.rate[RM_LANE_IOPOLL] = 587000; e.cores[RM_LANE_IOPOLL] = 1.0;
		e.batch = 64;
		rm_policy_init(&st, &c, RM_LANE_IRQ);
		run_env(&st, &c, &e, 40);
		CHECK(st.home == RM_LANE_IOPOLL && st.probe_wins == 1 &&
		      st.trial_epochs == c.probe_len_epochs,
		      "large counts: home %d after %llu trial epochs",
		      (int)st.home, (unsigned long long)st.trial_epochs);
	}
	printf("ok completions counted a batch at a time\n");
}

/* ---- a workload change the rate does not show ---- */

static bool flip_once(struct rm_flip *f, const struct rm_policy_cfg *c,
		      double rate, double cores, double depth, bool lazy_io)
{
	struct rm_epoch_sample s;

	(void)lazy_io;
	memset(&s, 0, sizeof(s));
	s.raw_rate = rate;
	s.io_rate = rate;
	s.cores = cores;
	s.depth = depth;
	s.completed = (uint64_t)(rate / 100);
	return rm_flip_step(f, c, &s);
}

static void test_depth_signal(void)
{
	struct rm_policy_cfg c = probe_cfg();
	struct rm_flip f;
	bool lz;
	unsigned i;

	c.core_price = 0.20;
	c.probe_noise = 0.03;

	/* As measured (round 5, interrupt lane, 2 us of work per request):
	 * at depth 32 the rule gives 255.8k and lazy 224.0k; at depth 128
	 * the rule gives 257.2k and lazy 298.4k. The rule's own rate moves
	 * by half a percent, the better policy reverses. After a minute at
	 * depth 32 the retries are 16 periods apart. */
	for (unsigned pass = 0; pass < 3; pass++) {
		memset(&f, 0, sizeof(f));
		rm_flip_reset(&f);
		lz = false;
		c.rate_only = pass == 1;
		c.quiet_band = pass == 2 ? 0.10 : 0;
		if (pass == 2)
			c.rate_only = true;
		for (i = 0; i < 6500; i++)
			lz = flip_once(&f, &c, lz ? 224000 : 255800,
				       lz ? 0.83 : 1.0, 32, lz);
		CHECK(!f.lazy && f.backoff == RM_PROBE_BACKOFF_MAX,
		      "pass %u: lazy %d backoff %u after a minute at depth 32",
		      pass, (int)f.lazy, f.backoff);
		for (i = 0; i < 50 && !f.lazy; i++)
			lz = flip_once(&f, &c, lz ? 298400 : 257200, 1.0, 128, lz);
		if (pass == 0)
			CHECK(f.lazy && i <= 12,
			      "a queue four times deeper went unnoticed (%u epochs)", i);
		else
			/* the rate alone does not show it, at 25% or at 10% */
			CHECK(!f.lazy, "pass %u: noticed without the depth?", pass);
	}
	c.rate_only = false;
	c.quiet_band = 0;

	/* A depth that wobbles is not a move ... */
	memset(&f, 0, sizeof(f));
	rm_flip_reset(&f);
	lz = false;
	for (i = 0; i < 6500; i++)
		lz = flip_once(&f, &c, lz ? 224000 : 255800, lz ? 0.83 : 1.0,
			       i % 3 ? 30 : 34, lz);
	{
		uint64_t before = f.trials;

		for (i = 0; i < 200; i++)
			lz = flip_once(&f, &c, lz ? 224000 : 255800,
				       lz ? 0.83 : 1.0, i % 2 ? 28 : 36, lz);
		CHECK(f.trials == before, "a wobbling depth restarted the trials");
	}
	/* ... and an unknown depth changes nothing. */
	memset(&f, 0, sizeof(f));
	rm_flip_reset(&f);
	lz = false;
	for (i = 0; i < 6500; i++)
		lz = flip_once(&f, &c, lz ? 224000 : 255800, lz ? 0.83 : 1.0, 0, lz);
	CHECK(!f.lazy && f.backoff == RM_PROBE_BACKOFF_MAX, "depth unknown");

	/* The smaller band for a quiet rate, when asked for: a sustained 11%
	 * shift restarts the trials, a burst of eight epochs does not. */
	c.rate_only = true;
	c.quiet_band = 0.10;
	memset(&f, 0, sizeof(f));
	rm_flip_reset(&f);
	lz = false;
	for (i = 0; i < 6500; i++)
		lz = flip_once(&f, &c, lz ? 193000 : 259000, lz ? 0.72 : 1.0, 0, lz);
	{
		struct rm_flip burst = f;
		bool lz2 = lz;

		for (i = 0; i < 8; i++)
			lz2 = flip_once(&burst, &c, lz2 ? 322000 : 287000, 1.0, 0, lz2);
		for (i = 0; i < 64; i++)
			lz2 = flip_once(&burst, &c, lz2 ? 193000 : 259000,
					lz2 ? 0.72 : 1.0, 0, lz2);
		CHECK(burst.trials == f.trials && !burst.trying,
		      "a short burst restarted the trials");
	}
	for (i = 0; i < 40; i++)
		lz = flip_once(&f, &c, lz ? 322000 : 287000, 1.0, 0, lz);
	CHECK(f.lazy, "quiet band: a sustained 11%% shift went unnoticed");
	printf("ok a change of queue depth is a change of workload\n");
}

/* ---- a latency target is judged by counting, not by the histogram ---- */

static void test_slo_counts(void)
{
	struct rm_policy_cfg c;
	struct rm_policy_state st;
	struct rm_epoch_sample s;

	memset(&c, 0, sizeof(c));
	c.rate_hi = 50000; c.rate_lo = 20000;
	c.min_dwell_epochs = 2;
	c.max_batch = 32;
	c.max_defer_ns = 50000;
	c.slo_p99_ns = 100000;		/* 100 us */
	rm_policy_init(&st, &c, RM_LANE_IRQ);

	/* Every request took 80 us. Its bucket ends at 131 us, and that is
	 * what a histogram of powers of two reports for the p99: by it the
	 * target is missed and the batch cap collapses. Counted, nothing is
	 * over the target. */
	memset(&s, 0, sizeof(s));
	s.io_rate = s.raw_rate = 100000;
	s.completed = 1000;
	s.avail_mask = RM_LANE_BIT(RM_LANE_IRQ);
	s.p99_ns = 131072;
	s.counted = true;
	s.over = 0;
	s.near = 1000;			/* all at 80% of the target */
	for (unsigned i = 0; i < 20; i++)
		rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 32, "80 us against a 100 us target: cap %u",
	      st.batch_cap);
	/* two in a hundred over: back off */
	s.over = 20;
	for (unsigned i = 0; i < 5; i++)
		rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 1, "2%% over the target: cap %u", st.batch_cap);
	/* comfortably inside: grow again */
	s.over = 0;
	s.near = 5;
	for (unsigned i = 0; i < 40; i++)
		rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 32, "inside the target: cap %u", st.batch_cap);
	/* without counts the percentile still decides, as before */
	s.counted = false;
	for (unsigned i = 0; i < 5; i++)
		rm_policy_step(&st, &c, &s);
	CHECK(st.batch_cap == 1, "p99 only: cap %u", st.batch_cap);
	printf("ok latency target by exact counts\n");
}

/* ---- the submit policy by trial ---- */

/* rate and caller CPU under each policy; returns epochs spent lazy */
static unsigned run_flip(struct rm_flip *f, const struct rm_policy_cfg *c,
			 double r_rule, double c_rule, double r_lazy,
			 double c_lazy, double noise, unsigned epochs,
			 uint64_t *seed, bool *lazy_io)
{
	unsigned on = 0;

	for (unsigned i = 0; i < epochs; i++) {
		struct rm_epoch_sample s;
		double u, r;

		memset(&s, 0, sizeof(s));
		*seed = *seed * 6364136223846793005ull + 1442695040888963407ull;
		u = (double)(*seed >> 11) / 9007199254740992.0 * 2.0 - 1.0;
		r = (*lazy_io ? r_lazy : r_rule) * (1.0 + noise * u);
		s.raw_rate = r;
		s.io_rate = r;
		s.cores = *lazy_io ? c_lazy : c_rule;
		s.completed = (uint64_t)(r / 100);
		on += *lazy_io;
		*lazy_io = rm_flip_step(f, c, &s);
	}
	return on;
}

static void test_flip(void)
{
	struct rm_policy_cfg c = probe_cfg();
	struct rm_flip f;
	uint64_t seed = 3;
	bool lz;
	unsigned on;

	c.core_price = 0.20;
	c.probe_noise = 0.03;

	/* depth 128 with CPU work, as measured: lazy 322k, rule 287k, the
	 * same core. Adopted within two seconds, and kept. */
	memset(&f, 0, sizeof(f)); lz = false;
	run_flip(&f, &c, 287000, 1.0, 322000, 1.0, 0.01, 200, &seed, &lz);
	CHECK(f.lazy, "a free 12%% not taken in 2 s");
	on = run_flip(&f, &c, 287000, 1.0, 322000, 1.0, 0.01, 20000, &seed, &lz);
	CHECK(f.lazy && on >= 19700, "lazy for %u of 20000 epochs", on);

	/* depth 32 with CPU work, as measured: lazy 193k at 0.72 of a core,
	 * rule 259k at a full core. Never adopted, and tried for a vanishing
	 * share of the time. */
	memset(&f, 0, sizeof(f)); lz = false;
	on = run_flip(&f, &c, 259000, 1.0, 193000, 0.72, 0.01, 50000, &seed, &lz);
	CHECK(!f.lazy && f.wins == 0, "adopted a policy 25%% slower");
	CHECK(on * 100 < 50000, "lazy on trial for %u of 50000 epochs", on);

	/* depth 32, I/O-bound, as measured: lazy 317k at 0.70, rule 325k at
	 * 0.78. 2.5%% less for 0.08 of a core is not a trade at this price. */
	memset(&f, 0, sizeof(f)); lz = false;
	run_flip(&f, &c, 325000, 0.78, 317000, 0.70, 0.01, 20000, &seed, &lz);
	CHECK(!f.lazy, "gave up 2.5%% for 0.08 of a core");

	/* the workload changes under a lazy policy: back to the rule soon */
	memset(&f, 0, sizeof(f)); lz = false;
	run_flip(&f, &c, 287000, 1.0, 322000, 1.0, 0.01, 400, &seed, &lz);
	CHECK(f.lazy, "not lazy");
	run_flip(&f, &c, 259000, 1.0, 193000, 0.72, 0.01, 12, &seed, &lz);
	CHECK(!f.lazy, "kept a policy that turned 25%% slower for 12 epochs");

	/* noise alone is not a move: on a steady, noisy workload the trials
	 * thin out instead of starting over */
	memset(&f, 0, sizeof(f)); lz = false;
	run_flip(&f, &c, 150000, 0.33, 120000, 0.33, 0.5, 30000, &seed, &lz);
	printf("  noisy and steady: %llu trials, %llu wins in 30000 epochs\n",
	       (unsigned long long)f.trials, (unsigned long long)f.wins);
	CHECK(f.trials <= 60 && f.trial_epochs * 33 <= 30000,
	      "noise kept the trials going: %llu of them, %llu epochs",
	      (unsigned long long)f.trials,
	      (unsigned long long)f.trial_epochs);
	/* ... and a move the noise hides from single epochs shows in their
	 * mean before long */
	memset(&f, 0, sizeof(f)); lz = false;
	run_flip(&f, &c, 287000, 1.0, 322000, 1.0, 0.3, 3000, &seed, &lz);
	if (f.lazy) {
		uint64_t before = f.trials;

		/* the move shows within a couple of dozen epochs; under
		 * noise a trial then waits for a full history to hold the
		 * other policy against */
		run_flip(&f, &c, 259000, 1.0, 150000, 0.72, 0.3, 110, &seed, &lz);
		CHECK(f.trials > before || f.trying,
		      "a hidden move brought no trial in 110 epochs");
	}

	/* noise: equal policies do not trade places, a clear win is found */
	memset(&f, 0, sizeof(f)); lz = false;
	run_flip(&f, &c, 150000, 0.33, 153000, 0.33, 0.5, 30000, &seed, &lz);
	CHECK(f.wins <= 10, "noisy equal policies changed %llu times",
	      (unsigned long long)f.wins);
	memset(&f, 0, sizeof(f)); lz = false;
	run_flip(&f, &c, 100000, 0.9, 176000, 0.7, 0.5, 3000, &seed, &lz);
	CHECK(f.lazy, "noisy: missed a policy 76%% faster");
	printf("ok submit policy by trial\n");
}

int main(void)
{
	test_lane_thresholds();
	printf("ok lane thresholds, hysteresis and dwell\n");
	test_lane_availability();
	printf("ok lane availability and faults\n");
	test_sqpoll_band();
	printf("ok sqpoll band\n");
	test_slo_caps();
	printf("ok latency-target caps\n");
	test_batch_rule();
	printf("ok batch rule and deadline\n");
	test_batch_competitive();
	printf("ok batch rule is 2-competitive on 3000 random traces\n");
	test_spin_competitive();
	printf("ok spin rule is 2-competitive\n");
	test_spin_guard();
	test_batch_late();
	printf("ok batch rule evaluated late: additive bound holds\n");
	test_probe();
	printf("ok lane choice by measurement\n");
	test_price();
	test_sequential();
	test_grain();
	test_depth_signal();
	test_slo_counts();
	test_flip();
	printf("PASS test_policy\n");
	return 0;
}
