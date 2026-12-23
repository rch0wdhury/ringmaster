/* SPDX-License-Identifier: MIT */
/*
 * rm_thresh: the workload of rm_bench under a controller that holds no
 * trials. It is the baseline a reviewer would ask for: is a queue-depth
 * threshold with a check for a shared CPU as good as measuring?
 *
 * The mechanism is Ringmaster's own, through its public interface, so that
 * only the decision differs: the lanes are Ringmaster's rings, a change of
 * lane is rm_pin_lane(), lazy submission is the library's (lazy_mode 2),
 * and the batch rule G is applied here, from the same prepare times, with
 * rm_flush(). The library and rm_bench are not changed by this program.
 *
 * Every 10 ms the controller looks at two things it can read for nothing:
 * the mean number of requests outstanding, and the share of the epoch its
 * thread spent runnable but waiting for the CPU (the kernel's run-queue
 * wait, /proc/thread-self/schedstat). From a table of thresholds it then
 * picks a lane and a submit policy:
 *
 *                      depth below the threshold   at or above it
 *   CPU to itself      irq                         poll lane   (poll=, lane=)
 *                      rule G                      lazy        (lazy=)
 *   CPU shared         irq                         poll lane   (spoll=, slane=)
 *                      rule G                      lazy        (slazy=)
 *
 * A threshold of 0 means "never"; 1 means "always". The CPU counts as
 * shared when the waiting share, over the last win= epochs, reaches busy=
 * percent: a single epoch is too short to tell, since the scheduler runs
 * the thread in slices of a few milliseconds. A choice takes effect once it
 * has held for hold= epochs. The thresholds are found on
 * one machine, with hindsight, and then frozen.
 *
 *   rm_thresh -f /dev/nvme0n1 -I -c 2 -x poll=64,lazy=64,busy=10,slazy=1 \
 *             -S 0:10:q8,0:10:q128 -j
 */
#include "rm_common.h"

#include <liburing.h>

struct done {
	unsigned b;
	int32_t res;
};

enum { ALONE, SHARED };
#define THR_WIN_MAX 64u

static struct {
	int interleave, fd;
	int fixed;		/* registered file and fixed buffers */
	struct rm *rm;
	unsigned wpct;
	uint64_t nblk, seed;
	void **bufs;
	uint64_t *t_prep;

	/* the table */
	unsigned poll_depth[2], lazy_depth[2];
	enum rm_lane poll_lane[2];
	unsigned busy_pct, hold, win;
	uint64_t submit_cost_ns, epoch_ns;

	/* what is in force, and what the last epochs asked for */
	enum rm_lane lane, want_lane;
	int lazy, want_lazy, busy;
	unsigned want_n;

	/* rule G: the requests prepared and not yet submitted */
	unsigned pend_n;
	uint64_t pend_base, pend_sum_rel;

	/* the epoch */
	uint64_t ep_start, ep_wait, ep_cpu, ep_done;
	uint64_t depth_sum, depth_n;
	int stat_fd;
	uint64_t nivcsw;
	double win_wait[THR_WIN_MAX], win_dt[THR_WIN_MAX];
	unsigned win_pos, win_n;

	/* for the trace and the summary */
	double ep_rate, ep_cores, ep_depth, ep_share, ep_share1;
	uint64_t epochs, busy_epochs, lazy_epochs, lane_changes, policy_changes;
} g;

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s -f path [options]\n"
		"  -f path     file or block device (opened O_DIRECT)\n"
		"  -x table    thresholds, comma separated key=value:\n"
		"              poll=D   CPU to itself: polled lane at depth >= D (64)\n"
		"              lane=L   that lane: iopoll or hybrid (iopoll)\n"
		"              lazy=D   CPU to itself: lazy submission at depth >= D (64)\n"
		"              busy=P   run-queue wait, percent of an epoch, that\n"
		"                       marks the CPU as shared; 0: never (10)\n"
		"              spoll=D slane=L slazy=D   the same, CPU shared (0, hybrid, 1)\n"
		"              win=N    epochs the waiting share is taken over (8)\n"
		"              hold=N   epochs a new choice must persist (2)\n"
		"              0 means never, 1 always\n"
		"  -t sec      run time (5)\n"
		"  -d depth    queue depth (32)\n"
		"  -w pct      percent writes (0). Writes destroy data.\n"
		"  -s MiB      create/extend a regular file to this size (256)\n"
		"  -T nsec     CPU work per completion (0)\n"
		"  -I          issue the next request right after each completion's\n"
		"              CPU work, as rm_bench -I does\n"
		"  -S sched    phases, as for rm_bench\n"
		"  -i msec     time-series interval (100 with -S, else off)\n"
		"  -c cpu      pin the benchmark thread to this CPU\n"
		"  -B n        max batch (32)\n"
		"  -D usec     longest a prepared request may wait (50)\n"
		"  -C nsec     price of a submit syscall for the batch rule (2000)\n"
		"  -N label    copied into every JSON line\n"
		"  -E file     one line per epoch: time, phase, lane, 0, lazy, rate,\n"
		"              cores, 0, 0, requests outstanding, shared, waiting share\n"
		"              over the window and in that epoch alone\n"
		"  -U          ordinary reads and writes (default: registered file,\n"
		"              fixed buffers)\n"
		"  -j          JSON: one line per time-series point, one summary\n",
		argv0);
}

static int parse_lane(const char *v, enum rm_lane *out)
{
	if (!strcmp(v, "iopoll"))
		*out = RM_LANE_IOPOLL;
	else if (!strcmp(v, "hybrid"))
		*out = RM_LANE_HYBRID;
	else
		return -1;
	return 0;
}

static int parse_table(const char *arg)
{
	char tmp[256], *tok, *save = NULL;

	if (strlen(arg) >= sizeof(tmp))
		return -1;
	snprintf(tmp, sizeof(tmp), "%s", arg);
	for (tok = strtok_r(tmp, ",", &save); tok;
	     tok = strtok_r(NULL, ",", &save)) {
		char *eq = strchr(tok, '='), *end;
		unsigned long n;

		if (!eq || !eq[1])
			return -1;
		*eq++ = '\0';
		if (!strcmp(tok, "lane")) {
			if (parse_lane(eq, &g.poll_lane[ALONE]))
				return -1;
			continue;
		}
		if (!strcmp(tok, "slane")) {
			if (parse_lane(eq, &g.poll_lane[SHARED]))
				return -1;
			continue;
		}
		n = strtoul(eq, &end, 10);
		if (*end || n > 100000)
			return -1;
		if (!strcmp(tok, "poll"))
			g.poll_depth[ALONE] = (unsigned)n;
		else if (!strcmp(tok, "lazy"))
			g.lazy_depth[ALONE] = (unsigned)n;
		else if (!strcmp(tok, "spoll"))
			g.poll_depth[SHARED] = (unsigned)n;
		else if (!strcmp(tok, "slazy"))
			g.lazy_depth[SHARED] = (unsigned)n;
		else if (!strcmp(tok, "busy"))
			g.busy_pct = (unsigned)n;
		else if (!strcmp(tok, "hold"))
			g.hold = n ? (unsigned)n : 1;
		else if (!strcmp(tok, "win"))
			g.win = !n ? 1 : n > THR_WIN_MAX ? THR_WIN_MAX : (unsigned)n;
		else
			return -1;
	}
	return 0;
}

/* Nanoseconds this thread has spent runnable and waiting for a CPU: the
 * second number of /proc/thread-self/schedstat. */
static int thread_wait_ns(uint64_t *out)
{
	char buf[96];
	ssize_t n;
	char *p;

	if (g.stat_fd < 0)
		return -1;
	n = pread(g.stat_fd, buf, sizeof(buf) - 1, 0);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	p = strchr(buf, ' ');
	if (!p)
		return -1;
	*out = strtoull(p + 1, NULL, 10);
	return 0;
}

static uint64_t thread_cpu_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t thread_nivcsw(void)
{
	struct rusage ru;

	if (getrusage(RUSAGE_THREAD, &ru))
		return 0;
	return (uint64_t)ru.ru_nivcsw;
}

static void epoch_begin(uint64_t now)
{
	g.ep_start = now;
	g.ep_cpu = thread_cpu_ns();
	if (thread_wait_ns(&g.ep_wait))
		g.nivcsw = thread_nivcsw();
	g.depth_sum = 0;
	g.depth_n = 0;
}

/* The whole controller. */
static int epoch_end(uint64_t now, uint64_t done)
{
	double dt = (double)(now - g.ep_start);
	uint64_t wait = 0, cpu = thread_cpu_ns();
	enum rm_lane lane = RM_LANE_IRQ;
	double w, wsum = 0, dsum = 0;
	int busy, lazy, row;

	g.ep_depth = g.depth_n ? (double)g.depth_sum / (double)g.depth_n : 0;
	g.ep_rate = (double)(done - g.ep_done) * 1e9 / dt;
	g.ep_cores = (double)(cpu - g.ep_cpu) / dt;
	if (!thread_wait_ns(&wait)) {
		w = (double)(wait - g.ep_wait);
	} else {
		/* no schedstat here: an epoch with an involuntary switch
		 * counts as an epoch spent waiting */
		w = thread_nivcsw() > g.nivcsw ? dt : 0;
	}
	g.ep_share1 = w / dt;
	g.win_wait[g.win_pos] = w;
	g.win_dt[g.win_pos] = dt;
	g.win_pos = (g.win_pos + 1) % g.win;
	if (g.win_n < g.win)
		g.win_n++;
	for (unsigned i = 0; i < g.win_n; i++) {
		wsum += g.win_wait[i];
		dsum += g.win_dt[i];
	}
	g.ep_share = dsum > 0 ? wsum / dsum : 0;
	busy = g.busy_pct && g.ep_share * 100.0 >= (double)g.busy_pct;
	g.busy = busy;
	row = busy ? SHARED : ALONE;
	if (g.poll_depth[row] && g.ep_depth + 0.5 >= (double)g.poll_depth[row])
		lane = g.poll_lane[row];
	lazy = g.lazy_depth[row] && g.ep_depth + 0.5 >= (double)g.lazy_depth[row];

	if (lane == g.want_lane && lazy == g.want_lazy) {
		g.want_n++;
	} else {
		g.want_lane = lane;
		g.want_lazy = lazy;
		g.want_n = 1;
	}
	if (g.want_n >= g.hold) {
		if (lane != g.lane) {
			int ret = rm_pin_lane(g.rm, lane);

			if (ret == -ENOTSUP) {
				/* the lane does not exist here: stop asking for
				 * it, in the row that did */
				g.poll_depth[row] = 0;
			} else if (ret < 0) {
				return ret;
			} else {
				g.lane = lane;
				g.lane_changes++;
				g.pend_n = 0;	/* the change submitted them */
			}
		}
		if (lazy != g.lazy) {
			g.lazy = lazy;
			g.policy_changes++;
		}
	}
	g.epochs++;
	g.busy_epochs += (uint64_t)busy;
	g.lazy_epochs += (uint64_t)g.lazy;
	g.ep_done = done;
	epoch_begin(now);
	return 0;
}

static int issue(unsigned b, uint64_t now)
{
	uint64_t off = (rng_next(&g.seed) % g.nblk) * RMX_BS;
	int wr = g.wpct && rng_next(&g.seed) % 100 < g.wpct;
	struct io_uring_sqe *sqe = rm_get_sqe(g.rm, b);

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
	g.t_prep[b] = now;
	if (!g.pend_n) {
		g.pend_base = now;
		g.pend_sum_rel = 0;
	}
	g.pend_n++;
	g.pend_sum_rel += now - g.pend_base;
	return 1;
}

/* One request was prepared in the middle of other work, at time now. Lazy:
 * the library holds it until a cap or the next wait. Otherwise rule G:
 * submit once the requests pending have together waited for the price of
 * a system call. */
static int submit_one(uint64_t now)
{
	uint64_t waited;

	if (g.lazy)
		return rm_submit(g.rm) < 0 ? -1 : 0;
	waited = (uint64_t)g.pend_n * (now - g.pend_base) - g.pend_sum_rel;
	if (waited < g.submit_cost_ns)
		return 0;
	g.pend_n = 0;
	return rm_flush(g.rm) < 0 ? -1 : 0;
}

/* The library applies its rule once more as a reap begins, and gives up a
 * pending batch only if the reap has to block; so does this. Afterwards the
 * batch is still pending unless the library submitted it. */
static int reap(struct done *out, unsigned max, uint64_t now)
{
	struct rm_cqe cq[64];
	int n;

	if (!g.lazy && g.pend_n &&
	    (uint64_t)g.pend_n * (now - g.pend_base) - g.pend_sum_rel >=
	    g.submit_cost_ns) {
		g.pend_n = 0;
		n = rm_flush(g.rm);
		if (n < 0)
			return n;
	}
	n = rm_reap(g.rm, cq, max > 64 ? 64 : max, rm_inflight(g.rm) ? 1 : 0);
	if (g.pend_n && rm_flush_deadline_ns(g.rm) == UINT64_MAX)
		g.pend_n = 0;
	for (int i = 0; i < n; i++) {
		out[i].b = (unsigned)cq[i].user_data;
		out[i].res = cq[i].res;
	}
	return n;
}

int main(int argc, char **argv)
{
	const char *path = NULL, *sched = NULL;
	const char *label = "";
	const char *trace_path = NULL;
	const char *mode = "thresh";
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
	uint64_t enters = 0;
	bool running = true;

	memset(&g, 0, sizeof(g));
	g.fixed = 1;
	g.poll_depth[ALONE] = 64;
	g.lazy_depth[ALONE] = 64;
	g.poll_lane[ALONE] = RM_LANE_IOPOLL;
	g.poll_depth[SHARED] = 0;
	g.lazy_depth[SHARED] = 1;
	g.poll_lane[SHARED] = RM_LANE_HYBRID;
	g.busy_pct = 10;
	g.hold = 2;
	g.win = 8;
	g.lane = g.want_lane = RM_LANE_IRQ;
	memset(hist, 0, sizeof(hist));
	g.seed = 0x9E3779B97F4A7C15ull;
	rm_config_default(&cfg);
	while ((opt = getopt(argc, argv, "f:x:t:d:w:s:B:D:C:T:S:i:c:N:E:UIjh")) != -1) {
		switch (opt) {
		case 'f': path = optarg; break;
		case 'x':
			if (parse_table(optarg)) {
				fprintf(stderr, "bad table: %s\n", optarg);
				return 2;
			}
			break;
		case 't': secs = (unsigned)atoi(optarg); break;
		case 'd': qd = (unsigned)atoi(optarg); break;
		case 'w': g.wpct = (unsigned)atoi(optarg); break;
		case 's': size_mib = (unsigned)atoi(optarg); break;
		case 'B': cfg.max_batch = (unsigned)atoi(optarg); break;
		case 'D': cfg.max_defer_ns = strtoull(optarg, NULL, 0) * 1000; break;
		case 'C': cfg.submit_cost_ns = strtoull(optarg, NULL, 0); break;
		case 'N': label = optarg; break;
		case 'E': trace_path = optarg; break;
		case 'U': g.fixed = 0; break;
		case 'T': think_ns = strtoull(optarg, NULL, 0); break;
		case 'S': sched = optarg; break;
		case 'i': interval = atoi(optarg); break;
		case 'c': cpu = atoi(optarg); break;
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

	g.fd = rmx_open(path, size_mib, &bytes);
	if (g.fd < 0)
		return 1;
	g.nblk = bytes / RMX_BS;
	if (!g.nblk) {
		fprintf(stderr, "%s is empty\n", path);
		return 1;
	}

	/* Ringmaster with its own controller off: one lane at a time, chosen
	 * here, and lazy submission unless rule G is applied from here. */
	if (rmx_mode("irq", &cfg))
		return 2;
	cfg.lazy_mode = 2;
	g.submit_cost_ns = cfg.submit_cost_ns;
	g.epoch_ns = cfg.epoch_ns;
	if (cfg.max_inflight < qd)
		cfg.max_inflight = qd;
	ret = rm_init(&g.rm, &cfg);
	if (ret) {
		fprintf(stderr, "rm_init: %s\n", strerror(-ret));
		return 1;
	}
	can_poll = rmx_check_poll(g.rm, &cfg, g.fd, path, "irq");
	if (can_poll < 0)
		return 1;
	if (!can_poll && (g.poll_depth[ALONE] || g.poll_depth[SHARED])) {
		fprintf(stderr, "%s has no poll queues: the polled lanes of the "
			"table are left out\n", path);
		g.poll_depth[ALONE] = g.poll_depth[SHARED] = 0;
	}
	st = rm_get_stats(g.rm);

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
		ret = rm_register_buffers(g.rm, iov, qd);
		if (!ret)
			ret = rm_register_files(g.rm, &g.fd, 1);
		free(iov);
		if (ret < 0) {
			fprintf(stderr, "registering file and buffers: %s\n",
				strerror(-ret));
			return 1;
		}
	}

	if (trace_path) {
		trace = fopen(trace_path, "w");
		if (!trace) {
			perror(trace_path);
			return 1;
		}
	}
	g.stat_fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
	cpu0 = cpu_secs();
	t0 = now_ns();
	ph_start = t0;
	ph_end = t0 + (uint64_t)(ph[0].secs * 1e9);
	rmx_series_init(&ser, (unsigned)interval, t0);
	rmx_burn(ph[0].burn, cpu);
	cur_qd = ph[0].qd ? ph[0].qd : base_qd;
	epoch_begin(t0);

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
		if (!running && !rm_inflight(g.rm))
			break;
		if (running && now - g.ep_start >= g.epoch_ns) {
			ret = epoch_end(now, done);
			if (ret < 0) {
				fprintf(stderr, "lane change: %s\n", strerror(-ret));
				return 1;
			}
		}
		while (running && nfree && rm_inflight(g.rm) < cur_qd) {
			if (!issue(free_bufs[nfree - 1], now))
				break;
			nfree--;
		}
		g.depth_sum += rm_inflight(g.rm);
		g.depth_n++;
		n = reap(dn, 64, now);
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
			if (g.interleave && running && now_ns() < ph_end &&
			    rm_inflight(g.rm) < cur_qd && issue(b, now_ns())) {
				if (submit_one(g.t_prep[b]) < 0) {
					fprintf(stderr, "submit failed\n");
					return 1;
				}
			} else {
				free_bufs[nfree++] = b;
			}
		}

		now = now_ns();
		if (trace && g.epochs != trace_epochs) {
			trace_epochs = g.epochs;
			fprintf(trace, "%.4f %u %s 0 %d %.0f %.3f 0 0 %.1f %d %.3f %.3f\n",
				(double)(now - t0) / 1e9, running ? pi : nph - 1,
				rm_lane_name(g.lane), g.lazy, g.ep_rate,
				g.ep_cores, g.ep_depth, g.busy, g.ep_share,
				g.ep_share1);
		}
		dt = rmx_series_due(&ser, now, &cores, &p99);
		if (dt > 0 && json) {
			uint64_t e = 0;

			for (unsigned l = 0; l < RM_LANE_COUNT; l++)
				e += st->lane[l].enters;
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
			       rm_lane_name(g.lane));
			done_last = done;
			enters_last = e;
		}
	}
	secs_run = (double)(now_ns() - t0) / 1e9;
	cpu_total = cpu_secs() - cpu0;
	iops = (double)done / secs_run;
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		enters += st->lane[l].enters;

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
		printf("\"table\":{\"poll\":%u,\"lane\":\"%s\",\"lazy\":%u,"
		       "\"spoll\":%u,\"slane\":\"%s\",\"slazy\":%u,\"busy\":%u,"
		       "\"win\":%u,\"hold\":%u},\"busy_signal\":\"%s\","
		       "\"lane_changes\":%llu,\"policy_changes\":%llu,"
		       "\"busy_epochs\":%llu,\"lazy_epochs\":%llu,\"epochs\":%llu,"
		       "\"route_changes\":%llu,\"rerouted\":%llu,\"failed\":%llu,"
		       "\"poll_queues\":%d,\"lanes\":{",
		       g.poll_depth[ALONE], rm_lane_name(g.poll_lane[ALONE]),
		       g.lazy_depth[ALONE], g.poll_depth[SHARED],
		       rm_lane_name(g.poll_lane[SHARED]), g.lazy_depth[SHARED],
		       g.busy_pct, g.win, g.hold,
		       g.stat_fd >= 0 ? "schedstat" : "nivcsw",
		       (unsigned long long)g.lane_changes,
		       (unsigned long long)g.policy_changes,
		       (unsigned long long)g.busy_epochs,
		       (unsigned long long)g.lazy_epochs,
		       (unsigned long long)g.epochs,
		       (unsigned long long)st->route_changes,
		       (unsigned long long)st->rerouted,
		       (unsigned long long)failed, can_poll);
		for (unsigned l = 0; l < RM_LANE_COUNT; l++)
			printf("%s\"%s\":%llu", l ? "," : "",
			       rm_lane_name((enum rm_lane)l),
			       (unsigned long long)st->lane[l].completed);
		printf("}}\n");
	} else {
		printf("thresholds: poll %u (%s), lazy %u; shared (wait >= %u%% "
		       "over %u epochs): poll %u (%s), lazy %u; hold %u\n",
		       g.poll_depth[ALONE], rm_lane_name(g.poll_lane[ALONE]),
		       g.lazy_depth[ALONE], g.busy_pct, g.win,
		       g.poll_depth[SHARED], rm_lane_name(g.poll_lane[SHARED]),
		       g.lazy_depth[SHARED], g.hold);
		printf("  %.0f IOPS, p50 <= %.1f us, p99 <= %.1f us\n", iops,
		       (double)lat_percentile(hist, 0.50) / 1e3,
		       (double)lat_percentile(hist, 0.99) / 1e3);
		printf("  %.3f syscalls and %.2f us of CPU per I/O, %.2f cores\n",
		       done ? (double)enters / (double)done : 0.0,
		       done ? cpu_total * 1e6 / (double)done : 0.0,
		       cpu_total / secs_run);
		printf("  %llu epochs: %llu shared, %llu lazy; %llu lane changes, "
		       "%llu policy changes\n",
		       (unsigned long long)g.epochs,
		       (unsigned long long)g.busy_epochs,
		       (unsigned long long)g.lazy_epochs,
		       (unsigned long long)g.lane_changes,
		       (unsigned long long)g.policy_changes);
		for (unsigned l = 0; l < RM_LANE_COUNT; l++)
			if (st->lane[l].completed)
				printf("  %-8s %llu completed\n",
				       rm_lane_name((enum rm_lane)l),
				       (unsigned long long)st->lane[l].completed);
		if (failed)
			printf("  %llu requests FAILED\n",
			       (unsigned long long)failed);
	}
	rm_destroy(g.rm);
	free(free_bufs);
	if (trace)
		fclose(trace);
	if (g.stat_fd >= 0)
		close(g.stat_fd);
	return failed ? 1 : 0;
}
