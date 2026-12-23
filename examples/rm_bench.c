/* SPDX-License-Identifier: MIT */
/*
 * rm_bench: random 4 KiB O_DIRECT I/O from one thread, through Ringmaster
 * or through bare liburing, for static sweeps and for watching the
 * controller follow a workload that changes.
 *
 *   rm_bench -f /dev/nvme0n1 -m irq -I -t 10        one static configuration
 *   rm_bench -f /dev/nvme0n1 -m liburing -t 10      the same loop, no library
 *   rm_bench -f /dev/nvme0n1 -m auto -I -T 20000    controller, 20 us of CPU
 *                                                   work per completion
 *   rm_bench -f /dev/nvme0n1 -m auto -I -c 2 \
 *            -S 0:10,0-50000:10,50000:10,0:10,0:10:b2,0:10
 *                                                   a workload in phases,
 *                                                   with a time series
 *
 * -T is the transaction work between I/Os. Raising it moves the engine from
 * I/O-bound to CPU-bound, which is the axis of the sweep and of -S.
 */
#include "rm_common.h"

#include <liburing.h>

struct done {
	unsigned b;
	int32_t res;
};

static struct {
	int bare, interleave, fd;
	int fixed;		/* registered file and fixed buffers */
	struct rm *rm;
	struct io_uring ring;		/* bare liburing only */
	unsigned bare_pend, bare_fly;
	uint64_t bare_enters;
	unsigned max_batch, wpct;
	uint64_t nblk, seed;
	void **bufs;
	uint64_t *t_prep;
} g;

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s -f path [options]\n"
		"  -f path     file or block device (opened O_DIRECT)\n"
		"  -m mode     auto | irq | iopoll | hybrid | sqpoll | sqiopoll |\n"
		"              liburing (no Ringmaster: the baseline) (auto)\n"
		"  -t sec      run time (5)\n"
		"  -d depth    queue depth (32)\n"
		"  -w pct      percent writes (0). Writes destroy data.\n"
		"  -s MiB      create/extend a regular file to this size (256)\n"
		"  -T nsec     CPU work per completion (0)\n"
		"  -I          issue the next request right after each completion's\n"
		"              CPU work, as a fiber would, instead of refilling in\n"
		"              bursts. Needed to exercise the batch rule.\n"
		"  -S sched    phases T[-T2]:sec[:bN],... T in ns, ramping to T2;\n"
		"              bN runs N CPU hogs on the benchmark's CPU\n"
		"  -i msec     time-series interval (100 with -S, else off)\n"
		"  -c cpu      pin the benchmark thread to this CPU\n"
		"  -B n        max batch; 1 disables batching (32)\n"
		"  -D usec     longest a prepared request may wait (50)\n"
		"  -C nsec     price of a submit syscall for the batch rule (2000)\n"
		"  -W nsec     price of a sleep for the spin rule (0: never spin)\n"
		"  -p pct      throughput a lane must add per extra core (20);\n"
		"              0: the fixed margins of -g instead\n"
		"  -n pct      margin that keeps equal lanes from trading places (3)\n"
		"  -N label    copied into every JSON line, to tell runs apart\n"
		"  -E file     one line per controller epoch: time, phase, lane,\n"
		"              trial (0 none, 1 lane, 2 submit policy), lazy, rate,\n"
		"              cores, spread of single epochs, spread a trial uses,\n"
		"              requests outstanding\n"
		"  -F          trials of fixed length, no allowance for noise (as 0.4)\n"
		"  -X          tell a workload change by the rate alone, not the depth\n"
		"  -q pct      a sustained change of a quiet rate by this much is a\n"
		"              workload change too (default: 25%% only)\n"
		"  -U          ordinary reads and writes. By default the file is\n"
		"              registered and the buffers are fixed, for bare\n"
		"              liburing and Ringmaster alike (-K, the default)\n"
		"  -Z 0|1|2    submit policy: 0 the batch rule, 2 lazy, 1 whichever\n"
		"              wins a trial (default)\n"
		"  -G 0|1      1: stop spinning while the CPU is shared (default)\n"
		"  -A lanes    extra lanes the controller may use, e.g.\n"
		"              sqpoll,sqiopoll (each holds a kernel thread)\n"
		"  -g pct      gain a polling lane must show to be chosen (10)\n"
		"  -R          choose lanes by rate thresholds, not by trial\n"
		"  -H iops     with -R: move to a polled lane (50000)\n"
		"  -L iops     with -R: move back to interrupts (20000)\n"
		"  -Q iops     with -R: enable the SQPOLL lane above this rate\n"
		"  -P usec     p99 latency target for the batch caps (none)\n"
		"  -j          JSON: one line per time-series point, one summary\n",
		argv0);
}

static int bare_init(unsigned entries)
{
	struct io_uring_params p;
	static const unsigned tries[] = {
		IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
			IORING_SETUP_TASKRUN_FLAG,
		IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG,
		0,
	};
	int ret = -EINVAL;

	for (unsigned i = 0; i < 3 && ret == -EINVAL; i++) {
		memset(&p, 0, sizeof(p));
		p.flags = tries[i] | IORING_SETUP_CQSIZE;
		p.cq_entries = 2 * entries;
		ret = io_uring_queue_init_params(entries, &g.ring, &p);
	}
	return ret;
}

static unsigned inflight(void)
{
	return g.bare ? g.bare_pend + g.bare_fly : rm_inflight(g.rm);
}

static int issue(unsigned b, uint64_t now)
{
	uint64_t off = (rng_next(&g.seed) % g.nblk) * RMX_BS;
	int wr = g.wpct && rng_next(&g.seed) % 100 < g.wpct;
	struct io_uring_sqe *sqe = g.bare ? io_uring_get_sqe(&g.ring)
					  : rm_get_sqe(g.rm, b);

	if (!sqe)
		return 0;
	if (g.fixed) {
		/* file 0 of the registered table, buffer b of the fixed ones */
		if (wr)
			io_uring_prep_write_fixed(sqe, 0, g.bufs[b], RMX_BS,
						  off, (int)b);
		else
			io_uring_prep_read_fixed(sqe, 0, g.bufs[b], RMX_BS,
						 off, (int)b);
		sqe->flags |= IOSQE_FIXED_FILE;
	} else if (wr) {
		io_uring_prep_write(sqe, g.fd, g.bufs[b], RMX_BS, off);
	} else {
		io_uring_prep_read(sqe, g.fd, g.bufs[b], RMX_BS, off);
	}
	if (g.bare) {
		io_uring_sqe_set_data64(sqe, b);
		g.bare_pend++;
	}
	g.t_prep[b] = now;
	return 1;
}

/* One request was prepared in the middle of other work. Ringmaster's batch
 * rule decides whether it goes now. Bare liburing has two honest choices:
 * every request at once (-B 1), or all of them at the next wait. */
static int submit_one(void)
{
	if (!g.bare)
		return rm_submit(g.rm) < 0 ? -1 : 0;
	if (g.max_batch == 1) {
		if (io_uring_submit(&g.ring) < 0)
			return -1;
		g.bare_enters++;
		g.bare_fly += g.bare_pend;
		g.bare_pend = 0;
	}
	return 0;
}

static int bare_reap(struct done *out, unsigned max, int wait)
{
	struct io_uring_cqe *cqes[64];
	unsigned n;

	if (wait) {
		int r = io_uring_submit_and_wait(&g.ring, 1);

		if (r < 0 && r != -EINTR)
			return r;
		g.bare_enters++;
		g.bare_fly += g.bare_pend;
		g.bare_pend = 0;
	} else if (!io_uring_cq_ready(&g.ring) &&
		   (IO_URING_READ_ONCE(*g.ring.sq.kflags) &
		    (IORING_SQ_TASKRUN | IORING_SQ_CQ_OVERFLOW))) {
		io_uring_get_events(&g.ring);
		g.bare_enters++;
	}
	n = io_uring_peek_batch_cqe(&g.ring, cqes, max > 64 ? 64 : max);
	for (unsigned i = 0; i < n; i++) {
		out[i].b = (unsigned)cqes[i]->user_data;
		out[i].res = cqes[i]->res;
	}
	io_uring_cq_advance(&g.ring, n);
	g.bare_fly -= n;
	return (int)n;
}

static int reap(struct done *out, unsigned max)
{
	struct rm_cqe cq[64];
	int n;

	if (g.bare) {
		n = bare_reap(out, max, 0);
		if (!n && inflight())
			n = bare_reap(out, max, 1);
		return n;
	}
	n = rm_reap(g.rm, cq, max > 64 ? 64 : max, rm_inflight(g.rm) ? 1 : 0);
	for (int i = 0; i < n; i++) {
		out[i].b = (unsigned)cq[i].user_data;
		out[i].res = cq[i].res;
	}
	return n;
}

int main(int argc, char **argv)
{
	const char *path = NULL, *mode = "auto", *sched = NULL;
	const char *label = "";
	const char *trace_path = NULL;
	FILE *trace = NULL;
	uint64_t trace_epochs = 0;
	unsigned secs = 5, qd = 32, size_mib = 256, nfree = 0, nph, pi = 0;
	unsigned base_qd, cur_qd;
	int json = 0, opt, ret, can_poll = -1, cpu = -1, interval = -1;
	uint64_t think_ns = 0, bytes = 0;
	uint64_t t0, ph_start, ph_end, done = 0, failed = 0, done_last = 0;
	uint64_t enters_last = 0;
	uint64_t hist[RMX_LAT_BUCKETS];
	struct rmx_phase ph[RMX_MAX_PHASES];
	struct rmx_series ser;
	struct rm_config cfg;
	const struct rm_stats *st = NULL;
	struct done dn[64];
	unsigned *free_bufs;
	double cpu0, cpu_total, secs_run, iops;
	uint64_t enters = 0, spins = 0, sleeps = 0, spin_ns = 0;
	bool running = true;

	memset(&g, 0, sizeof(g));
	g.fixed = 1;	/* registered file, fixed buffers: -U for ordinary I/O */
	memset(hist, 0, sizeof(hist));
	g.seed = 0x9E3779B97F4A7C15ull;
	rm_config_default(&cfg);
	while ((opt = getopt(argc, argv,
			     "f:m:t:d:w:s:B:D:C:W:T:H:L:Q:P:A:S:i:c:g:G:p:n:q:Z:N:E:FKUXRIjh")) != -1) {
		switch (opt) {
		case 'f': path = optarg; break;
		case 'm': mode = optarg; break;
		case 't': secs = (unsigned)atoi(optarg); break;
		case 'd': qd = (unsigned)atoi(optarg); break;
		case 'w': g.wpct = (unsigned)atoi(optarg); break;
		case 's': size_mib = (unsigned)atoi(optarg); break;
		case 'B': cfg.max_batch = (unsigned)atoi(optarg); break;
		case 'D': cfg.max_defer_ns = strtoull(optarg, NULL, 0) * 1000; break;
		case 'C': cfg.submit_cost_ns = strtoull(optarg, NULL, 0); break;
		case 'W': cfg.wake_cost_ns = strtoull(optarg, NULL, 0); break;
		case 'G': cfg.spin_guard = (unsigned)atoi(optarg); break;
		case 'p': cfg.core_price = atof(optarg) / 100.0; break;
		case 'n': cfg.probe_noise = atof(optarg) / 100.0; break;
		case 'Z': cfg.lazy_mode = (unsigned)atoi(optarg); break;
		case 'N': label = optarg; break;
		case 'E': trace_path = optarg; break;
		case 'F': cfg.fixed_trials = 1; break;
		case 'X': cfg.rate_only = 1; break;
		case 'q': cfg.quiet_band = atof(optarg) / 100.0; break;
		case 'K': g.fixed = 1; break;
		case 'U': g.fixed = 0; break;
		case 'T': think_ns = strtoull(optarg, NULL, 0); break;
		case 'H': cfg.rate_hi = atof(optarg); break;
		case 'L': cfg.rate_lo = atof(optarg); break;
		case 'Q':
			cfg.rate_sqpoll = atof(optarg);
			cfg.lanes |= RM_LANE_BIT(RM_LANE_SQPOLL);
			break;
		case 'P': cfg.slo_p99_ns = strtoull(optarg, NULL, 0) * 1000; break;
		case 'A':
			if (rmx_lanes(optarg, &cfg.lanes)) {
				usage(argv[0]);
				return 2;
			}
			break;
		case 'S': sched = optarg; break;
		case 'i': interval = atoi(optarg); break;
		case 'c': cpu = atoi(optarg); break;
		case 'g':
			cfg.probe_gain = atof(optarg) / 100.0;
			cfg.probe_gain_core = 2 * cfg.probe_gain;
			break;
		case 'R': cfg.probe_period_epochs = 0; break;
		case 'I': g.interleave = 1; break;
		case 'j': json = 1; break;
		default: usage(argv[0]); return opt == 'h' ? 0 : 2;
		}
	}
	if (!path || !qd || qd > 1024 || g.wpct > 100) {
		usage(argv[0]);
		return 2;
	}
	base_qd = qd;
	if (sched) {
		ret = rmx_schedule(sched, ph);
		if (ret <= 0) {
			fprintf(stderr, "bad schedule: %s\n", sched);
			return 2;
		}
		nph = (unsigned)ret;
		if (interval < 0)
			interval = 100;
		/* buffers and rings are sized for the deepest phase */
		for (unsigned i = 0; i < nph; i++) {
			if (ph[i].qd > 1024) {
				fprintf(stderr, "bad schedule: %s\n", sched);
				return 2;
			}
			if (ph[i].qd > qd)
				qd = ph[i].qd;
		}
	} else {
		memset(&ph[0], 0, sizeof(ph[0]));
		ph[0].v0 = ph[0].v1 = (double)think_ns;
		ph[0].secs = secs;
		nph = 1;
	}
	if (interval < 0)
		interval = 0;
	g.max_batch = cfg.max_batch;
	g.bare = !strcmp(mode, "liburing");

	g.fd = rmx_open(path, size_mib, &bytes);
	if (g.fd < 0)
		return 1;
	g.nblk = bytes / RMX_BS;
	if (!g.nblk) {
		fprintf(stderr, "%s is empty\n", path);
		return 1;
	}

	if (g.bare) {
		unsigned entries = 256;

		while (entries < qd)
			entries <<= 1;
		ret = bare_init(entries);
		if (ret) {
			fprintf(stderr, "io_uring: %s\n", strerror(-ret));
			return 1;
		}
	} else {
		if (rmx_mode(mode, &cfg)) {
			usage(argv[0]);
			return 2;
		}
		if (cfg.rate_lo > cfg.rate_hi)
			cfg.rate_lo = cfg.rate_hi;
		if (cfg.max_inflight < qd)
			cfg.max_inflight = qd;
		ret = rm_init(&g.rm, &cfg);
		if (ret) {
			fprintf(stderr, "rm_init: %s\n", strerror(-ret));
			return 1;
		}
		can_poll = rmx_check_poll(g.rm, &cfg, g.fd, path, mode);
		if (can_poll < 0)
			return 1;
		st = rm_get_stats(g.rm);
	}

	/* Pin after the rings exist, so that a submission thread keeps the
	 * wider mask and does not share the benchmark's CPU. */
	for (unsigned i = 0; i < nph; i++)
		if (ph[i].burn && cpu < 0)
			cpu = sched_getcpu();
	if (cpu >= 0 && rmx_pin(cpu)) {
		perror("sched_setaffinity");
		return 1;
	}

	g.bufs = calloc(qd, sizeof(*g.bufs));
	g.t_prep = calloc(qd, sizeof(*g.t_prep));
	free_bufs = calloc(qd, sizeof(*free_bufs));
	if (!g.bufs || !g.t_prep || !free_bufs)
		return 1;
	for (unsigned i = 0; i < qd; i++) {
		if (posix_memalign(&g.bufs[i], 4096, RMX_BS))
			return 1;
		memset(g.bufs[i], 0x5A, RMX_BS);
		free_bufs[nfree++] = i;
	}
	if (g.fixed) {
		struct iovec *iov = calloc(qd, sizeof(*iov));

		if (!iov)
			return 1;
		for (unsigned i = 0; i < qd; i++) {
			iov[i].iov_base = g.bufs[i];
			iov[i].iov_len = RMX_BS;
		}
		ret = g.bare ? io_uring_register_buffers(&g.ring, iov, qd)
			     : rm_register_buffers(g.rm, iov, qd);
		if (!ret)
			ret = g.bare ? io_uring_register_files(&g.ring, &g.fd, 1)
				     : rm_register_files(g.rm, &g.fd, 1);
		free(iov);
		if (ret < 0) {
			fprintf(stderr, "registering file and buffers: %s\n",
				strerror(-ret));
			return 1;
		}
	}

	if (trace_path && !g.bare) {
		trace = fopen(trace_path, "w");
		if (!trace) {
			perror(trace_path);
			return 1;
		}
	}
	cpu0 = cpu_secs();
	t0 = now_ns();
	ph_start = t0;
	ph_end = t0 + (uint64_t)(ph[0].secs * 1e9);
	rmx_series_init(&ser, (unsigned)interval, t0);
	rmx_burn(ph[0].burn, cpu);
	cur_qd = ph[0].qd ? ph[0].qd : base_qd;

	for (;;) {
		uint64_t now = now_ns();
		double cores, p99, dt;
		int n;

		while (running && now >= ph_end) {
			if (++pi == nph) {
				running = false;
				rmx_burn(0, cpu);
				break;
			}
			ph_start = ph_end;
			ph_end += (uint64_t)(ph[pi].secs * 1e9);
			rmx_burn(ph[pi].burn, cpu);
			cur_qd = ph[pi].qd ? ph[pi].qd : base_qd;
		}
		if (!running && !inflight())
			break;
		while (running && nfree && inflight() < cur_qd) {
			if (!issue(free_bufs[nfree - 1], now))
				break;
			nfree--;
		}
		/* rm_reap() lets the batch rule decide about what was just
		 * prepared before it looks for completions */
		n = reap(dn, 64);
		if (n < 0) {
			fprintf(stderr, "reap: %s\n", strerror(-n));
			return 1;
		}
		for (int i = 0; i < n; i++) {
			unsigned b = dn[i].b, bk;
			uint64_t t = now_ns();
			double think = running ? rmx_value(&ph[pi], ph_start, t)
					       : 0;

			if (dn[i].res != (int32_t)RMX_BS)
				failed++;
			done++;
			bk = lat_bucket(t - g.t_prep[b]);
			hist[bk]++;
			ser.hist[bk]++;
			if (think >= 1)
				burn_ns((uint64_t)think);
			/* A fiber's next page fault follows its own work, one
			 * request at a time: this is where holding a submit
			 * back can pay. */
			if (g.interleave && running && now_ns() < ph_end &&
			    inflight() < cur_qd && issue(b, now_ns())) {
				if (submit_one() < 0) {
					fprintf(stderr, "submit failed\n");
					return 1;
				}
			} else {
				free_bufs[nfree++] = b;
			}
		}

		now = now_ns();
		if (trace && st->epochs != trace_epochs) {
			trace_epochs = st->epochs;
			fprintf(trace, "%.4f %u %s %u %u %.0f %.3f %.4f %.4f %.1f\n",
				(double)(now - t0) / 1e9, running ? pi : nph - 1,
				rm_lane_name(rm_current_lane(g.rm)), st->trial,
				st->lazy, st->epoch_rate, st->cores, st->noise,
				st->noise16, st->depth);
		}
		dt = rmx_series_due(&ser, now, &cores, &p99);
		if (dt > 0 && json) {
			uint64_t e = g.bare_enters;

			if (!g.bare) {
				e = 0;
				for (unsigned l = 0; l < RM_LANE_COUNT; l++)
					e += st->lane[l].enters;
			}
			printf("{\"ts\":1,\"label\":\"%s\",\"mode\":\"%s\",\"t\":%.3f,\"phase\":%u,"
			       "\"value\":%.0f,\"burn\":%u,\"qd\":%u,\"iops\":%.0f,"
			       "\"cores\":%.3f,\"p99_us\":%.1f,"
			       "\"enters_per_io\":%.3f,\"lane\":\"%s\"}\n",
			       label, mode, (double)(now - t0) / 1e9,
			       running ? pi : nph - 1,
			       running ? rmx_value(&ph[pi], ph_start, now) : 0.0,
			       running ? ph[pi].burn : 0, cur_qd,
			       (double)(done - done_last) / dt, cores, p99,
			       done > done_last ? (double)(e - enters_last) /
						  (double)(done - done_last) : 0.0,
			       g.bare ? "liburing"
				      : rm_lane_name(rm_current_lane(g.rm)));
			done_last = done;
			enters_last = e;
		}
	}
	secs_run = (double)(now_ns() - t0) / 1e9;
	cpu_total = cpu_secs() - cpu0;
	iops = (double)done / secs_run;
	if (g.bare) {
		enters = g.bare_enters;
	} else {
		for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
			enters += st->lane[l].enters;
			spins += st->lane[l].spins;
			sleeps += st->lane[l].sleeps;
			spin_ns += st->lane[l].spin_ns;
		}
	}

	if (json) {
		printf("{\"label\":\"%s\",\"mode\":\"%s\",\"qd\":%u,\"think_ns\":%.0f,"
		       "\"max_batch\":%u,\"interleave\":%d,\"fixed\":%d,\"iops\":%.0f,"
		       "\"p50_us\":%.1f,\"p99_us\":%.1f,\"enters_per_io\":%.3f,"
		       "\"cpu_us_per_io\":%.3f,\"cores\":%.3f,",
		       label, mode, qd, ph[0].v0, cfg.max_batch, g.interleave, g.fixed, iops,
		       (double)lat_percentile(hist, 0.50) / 1e3,
		       (double)lat_percentile(hist, 0.99) / 1e3,
		       done ? (double)enters / (double)done : 0.0,
		       done ? cpu_total * 1e6 / (double)done : 0.0,
		       cpu_total / secs_run);
		printf("\"spins\":%llu,\"sleeps\":%llu,\"spin_us_per_io\":%.3f,"
		       "\"rule_submits\":%llu,\"late_avg_ns\":%.0f,"
		       "\"late_max_ns\":%llu,\"route_changes\":%llu,"
		       "\"probes\":%llu,\"probe_wins\":%llu,\"rerouted\":%llu,"
		       "\"failed\":%llu,\"poll_queues\":%d,"
		       "\"guard_trips\":%llu,\"spin_off_epochs\":%llu,"
		       "\"lazy_epochs\":%llu,\"lazy_trials\":%llu,\"lazy_wins\":%llu,\"trial_epochs\":%llu,\"epochs\":%llu,"
		       "\"lanes\":{",
		       (unsigned long long)spins, (unsigned long long)sleeps,
		       done ? (double)spin_ns / 1e3 / (double)done : 0.0,
		       (unsigned long long)(st ? st->rule_submits : 0),
		       st && st->rule_submits ? (double)st->late_ns_sum /
						(double)st->rule_submits : 0.0,
		       (unsigned long long)(st ? st->late_ns_max : 0),
		       (unsigned long long)(st ? st->route_changes : 0),
		       (unsigned long long)(st ? st->probes : 0),
		       (unsigned long long)(st ? st->probe_wins : 0),
		       (unsigned long long)(st ? st->rerouted : 0),
		       (unsigned long long)failed, can_poll,
		       (unsigned long long)(st ? st->spin_guard_trips : 0),
		       (unsigned long long)(st ? st->spin_off_epochs : 0),
		       (unsigned long long)(st ? st->lazy_epochs : 0),
		       (unsigned long long)(st ? st->lazy_trials : 0),
		       (unsigned long long)(st ? st->lazy_wins : 0),
		       (unsigned long long)(st ? st->trial_epochs : 0),
		       (unsigned long long)(st ? st->epochs : 0));
		for (unsigned l = 0; l < RM_LANE_COUNT; l++)
			printf("%s\"%s\":%llu", l ? "," : "",
			       rm_lane_name((enum rm_lane)l),
			       (unsigned long long)(st ? st->lane[l].completed : 0));
		printf("}}\n");
	} else {
		printf("mode %s, qd %u, max batch %u, %.1f s, poll queues: %s\n",
		       mode, qd, cfg.max_batch, secs_run,
		       can_poll == 1 ? "yes" : can_poll == 0 ? "no" : "unknown");
		printf("  %.0f IOPS, p50 <= %.1f us, p99 <= %.1f us\n", iops,
		       (double)lat_percentile(hist, 0.50) / 1e3,
		       (double)lat_percentile(hist, 0.99) / 1e3);
		printf("  %.3f syscalls and %.2f us of CPU per I/O, %.2f cores\n",
		       done ? (double)enters / (double)done : 0.0,
		       done ? cpu_total * 1e6 / (double)done : 0.0,
		       cpu_total / secs_run);
		if (st) {
			printf("  waits: %llu ended while spinning, %llu slept\n",
			       (unsigned long long)spins,
			       (unsigned long long)sleeps);
			printf("  batch rule: %llu submits, on average %.0f ns "
			       "after their deadline (worst %llu ns)\n",
			       (unsigned long long)st->rule_submits,
			       st->rule_submits ? (double)st->late_ns_sum /
						  (double)st->rule_submits : 0.0,
			       (unsigned long long)st->late_ns_max);
			printf("  lanes: %llu changes, %llu trials (%llu won), "
			       "%llu rerouted\n",
			       (unsigned long long)st->route_changes,
			       (unsigned long long)st->probes,
			       (unsigned long long)st->probe_wins,
			       (unsigned long long)st->rerouted);
			for (unsigned l = 0; l < RM_LANE_COUNT; l++)
				if (st->lane[l].completed)
					printf("  %-8s %llu completed\n",
					       rm_lane_name((enum rm_lane)l),
					       (unsigned long long)
					       st->lane[l].completed);
		}
		if (failed)
			printf("  %llu requests FAILED\n",
			       (unsigned long long)failed);
	}
	if (g.rm)
		rm_destroy(g.rm);
	free(free_bufs);
	if (trace)
		fclose(trace);
	return failed ? 1 : 0;
}
