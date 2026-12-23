/* SPDX-License-Identifier: MIT */
/*
 * rm_bufmgr: a small buffer manager under a YCSB-style read workload, to
 * put Ringmaster where the paper says it belongs.
 *
 * X transactions run concurrently on one thread. Each reads K pages chosen
 * with a skewed key distribution over a working set of W pages. A page in
 * the pool costs CPU work only. A miss evicts a page by the clock
 * algorithm, reads the new one through Ringmaster and parks the transaction
 * until the read completes; other transactions run meanwhile.
 *
 * The ratio of working set to pool sets the page faults per transaction,
 * which is what moves an engine between CPU-bound and I/O-bound:
 *
 *   rm_bufmgr -f /dev/nvme0n1 -m auto -r 0.5 -t 10     fits in memory
 *   rm_bufmgr -f /dev/nvme0n1 -m auto -r 8 -t 10       mostly faults
 *   rm_bufmgr -f /dev/nvme0n1 -m auto -c 2 \
 *             -S 8:10,8-0.5:10,0.5:10,8s:10,8:10:b2,8:10
 *                 cold, warming, warm, a shift to new pages, CPU
 *                 contention, recovery
 *
 * Reads only, unless -P is given to prepare a file for -V (verify).
 */
#include "rm_common.h"

#include <math.h>
#include <liburing.h>

enum { F_FREE, F_LOADING, F_VALID };

struct frame {
	uint32_t idx;		/* page of the key space held here */
	uint32_t waiters;	/* transaction index + 1, chained by txn.next */
	uint8_t state;
	uint8_t ref;
};

struct txn {
	uint64_t t_start;
	uint32_t left;		/* page accesses still to do */
	uint32_t next;
	uint8_t resume;		/* its page arrived: finish that access */
};

struct queue {
	uint32_t *v;
	uint32_t head, n, cap;
};

static struct {
	struct rm *rm;
	int fd, verify;
	struct frame *fr;
	uint8_t *mem;
	uint32_t *pt;		/* key-space page -> frame + 1, 0 = not cached */
	uint32_t pool, hand, used;
	struct txn *tx;
	uint32_t ntx, per_txn;
	struct queue ready, stalled;
	uint64_t stride, w, base, wspace;
	double exponent;
	uint64_t seed, work_ns;
	uint64_t accesses, misses, txs, failed, verr;
	uint64_t hist[RMX_LAT_BUCKETS];
	struct rmx_series ser;
} b;

static void usage(const char *argv0)
{
	fprintf(stderr,
		"usage: %s -f path [options]\n"
		"  -f path     file or block device (opened O_DIRECT)\n"
		"  -m mode     auto | irq | iopoll | hybrid | sqpoll | sqiopoll (auto)\n"
		"  -p pages    buffer pool size in 4 KiB pages (16384)\n"
		"  -r ratio    working set / pool (4). Below 1 everything fits.\n"
		"  -x n        concurrent transactions (64)\n"
		"  -k n        page reads per transaction (8)\n"
		"  -w nsec     CPU work per page access (500)\n"
		"  -z theta    skew, 0 = uniform, up to 0.99 (0.7)\n"
		"  -t sec      run time (5)\n"
		"  -S sched    phases ratio[-ratio2][s]:sec[:bN],... s = shift to\n"
		"              a new set of pages; bN = N competing CPU hogs\n"
		"  -i msec     time-series interval (100 with -S, else off)\n"
		"  -c cpu      pin the thread to this CPU\n"
		"  -s MiB      create/extend a regular file to this size (256)\n"
		"  -B n -C nsec -W nsec -A lanes -g pct -R   as in rm_bench\n"
		"  -P          first write each page's number into it (destroys data)\n"
		"  -V          verify every page read against that number\n"
		"  -j          JSON\n",
		argv0);
}

static void q_push(struct queue *q, uint32_t v)
{
	q->v[(q->head + q->n++) % q->cap] = v;
}

static uint32_t q_pop(struct queue *q)
{
	uint32_t v = q->v[q->head];

	q->head = (q->head + 1) % q->cap;
	q->n--;
	return v;
}

/* Skewed choice of a page: the continuous form of a Zipf law. */
static uint64_t pick(void)
{
	double u = (double)((rng_next(&b.seed) >> 11) + 1) / 9007199254740992.0;
	uint64_t r = (uint64_t)((double)b.w * pow(u, b.exponent));

	if (r >= b.w)
		r = b.w - 1;
	return b.base + r;
}

static void touch(uint32_t f)
{
	if (b.verify) {
		uint64_t got;

		memcpy(&got, b.mem + (size_t)f * RMX_BS, sizeof(got));
		if (got != b.fr[f].idx)
			b.verr++;
	}
	if (b.work_ns)
		burn_ns(b.work_ns);
}

/* Clock: a free frame, else the first unreferenced page that is not being
 * loaded. -1 when every frame is being loaded. */
static int victim(bool *fresh)
{
	*fresh = false;
	if (b.used < b.pool) {
		*fresh = true;
		return (int)b.used++;
	}
	for (uint32_t i = 0; i < 2 * b.pool; i++) {
		uint32_t f = b.hand;

		b.hand = (b.hand + 1) % b.pool;
		if (b.fr[f].state == F_LOADING)
			continue;
		if (b.fr[f].ref) {
			b.fr[f].ref = 0;
			continue;
		}
		return (int)f;
	}
	return -1;
}

/* Run a transaction until it has to wait for a page or finishes.
 * Returns -1 on an I/O error. */
static int run_txn(uint32_t ti, bool restart)
{
	struct txn *t = &b.tx[ti];

	if (t->resume) {
		t->resume = 0;
		t->left--;
	}
	while (t->left) {
		uint64_t idx = pick();
		uint32_t f = b.pt[idx];
		struct io_uring_sqe *sqe;
		bool fresh;
		int v;

		if (f && b.fr[f - 1].state == F_VALID) {
			b.accesses++;
			b.fr[f - 1].ref = 1;
			touch(f - 1);
			t->left--;
			continue;
		}
		if (f) {
			/* someone else is already reading it */
			b.accesses++;
			t->next = b.fr[f - 1].waiters;
			b.fr[f - 1].waiters = ti + 1;
			return 0;
		}
		v = victim(&fresh);
		sqe = v < 0 ? NULL : rm_get_sqe(b.rm, (uint64_t)v);
		if (!sqe) {
			if (v >= 0 && fresh)
				b.used--;
			q_push(&b.stalled, ti);
			return 0;
		}
		if (b.fr[v].state == F_VALID)
			b.pt[b.fr[v].idx] = 0;
		b.fr[v].idx = (uint32_t)idx;
		b.fr[v].state = F_LOADING;
		b.fr[v].ref = 1;
		b.fr[v].waiters = ti + 1;
		t->next = 0;
		b.pt[idx] = (uint32_t)v + 1;
		io_uring_prep_read(sqe, b.fd, b.mem + (size_t)v * RMX_BS,
				   RMX_BS, idx * b.stride * RMX_BS);
		b.accesses++;
		b.misses++;
		/* the batch rule decides whether this goes now */
		return rm_submit(b.rm) < 0 ? -1 : 0;
	}

	/* finished: account for it and start the next one */
	{
		uint64_t now = now_ns();
		unsigned bk = lat_bucket(now - t->t_start);

		b.hist[bk]++;
		b.ser.hist[bk]++;
		b.txs++;
		if (restart) {
			t->left = b.per_txn;
			t->t_start = now;
			q_push(&b.ready, ti);
		}
	}
	return 0;
}

static void page_arrived(uint32_t f, int32_t res)
{
	uint32_t w = b.fr[f].waiters;

	if (res != (int32_t)RMX_BS)
		b.failed++;
	b.fr[f].state = F_VALID;
	b.fr[f].waiters = 0;
	while (w) {
		struct txn *t = &b.tx[w - 1];
		uint32_t next = t->next;

		touch(f);
		t->resume = 1;
		q_push(&b.ready, w - 1);
		w = next;
	}
}

int main(int argc, char **argv)
{
	const char *path = NULL, *mode = "auto", *sched = NULL;
	unsigned secs = 5, size_mib = 256, nph, pi = 0, nshift = 0;
	int json = 0, prepare = 0, opt, ret, can_poll, cpu = -1, interval = -1;
	double ratio = 4.0, theta = 0.7, wmax = 0, cpu0, cpu_total, secs_run;
	uint64_t bytes = 0, npages, t0, ph_start, ph_end, wmax_pages;
	uint64_t txs_last = 0, miss_last = 0, enters = 0;
	struct rmx_phase ph[RMX_MAX_PHASES];
	struct rm_config cfg;
	const struct rm_stats *st;
	struct rm_cqe cq[64];
	bool running = true;

	memset(&b, 0, sizeof(b));
	b.seed = 0x9E3779B97F4A7C15ull;
	b.pool = 16384;
	b.ntx = 64;
	b.per_txn = 8;
	b.work_ns = 500;
	rm_config_default(&cfg);
	while ((opt = getopt(argc, argv,
			     "f:m:p:r:x:k:w:z:t:S:i:c:s:B:C:W:A:g:RPVjh")) != -1) {
		switch (opt) {
		case 'f': path = optarg; break;
		case 'm': mode = optarg; break;
		case 'p': b.pool = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'r': ratio = atof(optarg); break;
		case 'x': b.ntx = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'k': b.per_txn = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'w': b.work_ns = strtoull(optarg, NULL, 0); break;
		case 'z': theta = atof(optarg); break;
		case 't': secs = (unsigned)atoi(optarg); break;
		case 'S': sched = optarg; break;
		case 'i': interval = atoi(optarg); break;
		case 'c': cpu = atoi(optarg); break;
		case 's': size_mib = (unsigned)atoi(optarg); break;
		case 'B': cfg.max_batch = (unsigned)atoi(optarg); break;
		case 'C': cfg.submit_cost_ns = strtoull(optarg, NULL, 0); break;
		case 'W': cfg.wake_cost_ns = strtoull(optarg, NULL, 0); break;
		case 'A':
			if (rmx_lanes(optarg, &cfg.lanes)) {
				usage(argv[0]);
				return 2;
			}
			break;
		case 'g':
			cfg.probe_gain = atof(optarg) / 100.0;
			cfg.probe_gain_core = 2 * cfg.probe_gain;
			break;
		case 'R': cfg.probe_period_epochs = 0; break;
		case 'P': prepare = 1; break;
		case 'V': b.verify = 1; break;
		case 'j': json = 1; break;
		default: usage(argv[0]); return opt == 'h' ? 0 : 2;
		}
	}
	if (!path || !b.pool || !b.ntx || b.ntx > 1024 || !b.per_txn ||
	    theta < 0 || theta > 0.99 || ratio <= 0 || rmx_mode(mode, &cfg)) {
		usage(argv[0]);
		return 2;
	}
	if (sched) {
		ret = rmx_schedule(sched, ph);
		if (ret <= 0) {
			fprintf(stderr, "bad schedule: %s\n", sched);
			return 2;
		}
		nph = (unsigned)ret;
		if (interval < 0)
			interval = 100;
	} else {
		memset(&ph[0], 0, sizeof(ph[0]));
		ph[0].v0 = ph[0].v1 = ratio;
		ph[0].secs = secs;
		nph = 1;
	}
	if (interval < 0)
		interval = 0;
	for (unsigned i = 0; i < nph; i++) {
		if (ph[i].v0 <= 0 || ph[i].v1 <= 0) {
			fprintf(stderr, "a ratio must be above 0\n");
			return 2;
		}
		if (ph[i].v0 > wmax)
			wmax = ph[i].v0;
		if (ph[i].v1 > wmax)
			wmax = ph[i].v1;
		if (ph[i].shift && i)
			nshift++;
		if (ph[i].burn && cpu < 0)
			cpu = sched_getcpu();
	}
	b.exponent = 1.0 / (1.0 - theta);

	b.fd = rmx_open(path, size_mib, &bytes);
	if (b.fd < 0)
		return 1;
	npages = bytes / RMX_BS;
	wmax_pages = (uint64_t)(wmax * b.pool) + 1;
	b.wspace = wmax_pages * (nshift + 1);
	if (b.wspace > npages || b.wspace > UINT32_MAX) {
		fprintf(stderr, "%s holds %llu pages; this run needs %llu. "
			"Use a smaller pool or ratio.\n", path,
			(unsigned long long)npages,
			(unsigned long long)b.wspace);
		return 1;
	}
	b.stride = npages / b.wspace;	/* spread the pages over the device */

	b.fr = calloc(b.pool, sizeof(*b.fr));
	b.pt = calloc(b.wspace, sizeof(*b.pt));
	b.tx = calloc(b.ntx, sizeof(*b.tx));
	b.ready.cap = b.stalled.cap = b.ntx + 1;
	b.ready.v = calloc(b.ready.cap, sizeof(uint32_t));
	b.stalled.v = calloc(b.stalled.cap, sizeof(uint32_t));
	if (!b.fr || !b.pt || !b.tx || !b.ready.v || !b.stalled.v ||
	    posix_memalign((void **)&b.mem, 4096, (size_t)b.pool * RMX_BS)) {
		fprintf(stderr, "out of memory\n");
		return 1;
	}

	if (prepare) {
		void *buf;

		if (posix_memalign(&buf, 4096, RMX_BS))
			return 1;
		memset(buf, 0, RMX_BS);
		for (uint64_t i = 0; i < b.wspace; i++) {
			memcpy(buf, &i, sizeof(i));
			if (pwrite(b.fd, buf, RMX_BS,
				   (off_t)(i * b.stride * RMX_BS)) != RMX_BS) {
				perror("prepare");
				return 1;
			}
		}
		free(buf);
		fsync(b.fd);
	}

	if (cfg.max_inflight < b.ntx)
		cfg.max_inflight = b.ntx;
	ret = rm_init(&b.rm, &cfg);
	if (ret) {
		fprintf(stderr, "rm_init: %s\n", strerror(-ret));
		return 1;
	}
	can_poll = rmx_check_poll(b.rm, &cfg, b.fd, path, mode);
	if (can_poll < 0)
		return 1;
	st = rm_get_stats(b.rm);
	if (cpu >= 0 && rmx_pin(cpu)) {
		perror("sched_setaffinity");
		return 1;
	}

	cpu0 = cpu_secs();
	t0 = now_ns();
	ph_start = t0;
	ph_end = t0 + (uint64_t)(ph[0].secs * 1e9);
	rmx_series_init(&b.ser, (unsigned)interval, t0);
	rmx_burn(ph[0].burn, cpu);
	for (uint32_t i = 0; i < b.ntx; i++) {
		b.tx[i].left = b.per_txn;
		b.tx[i].t_start = t0;
		q_push(&b.ready, i);
	}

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
			if (ph[pi].shift)
				b.base += wmax_pages;
			rmx_burn(ph[pi].burn, cpu);
		}
		if (!running && !rm_inflight(b.rm))
			break;
		if (running) {
			b.w = (uint64_t)(rmx_value(&ph[pi], ph_start, now) *
					 b.pool);
			if (b.w < 1)
				b.w = 1;
			if (b.w > wmax_pages)
				b.w = wmax_pages;
			/* one transaction, then look for completions */
			if (b.ready.n && run_txn(q_pop(&b.ready), true) < 0) {
				fprintf(stderr, "rm_submit failed\n");
				return 1;
			}
		}
		n = rm_reap(b.rm, cq, 64,
			    (!running || !b.ready.n) && rm_inflight(b.rm) ? 1 : 0);
		if (n < 0) {
			fprintf(stderr, "rm_reap: %s\n", strerror(-n));
			return 1;
		}
		for (int i = 0; i < n; i++)
			page_arrived((uint32_t)cq[i].user_data, cq[i].res);
		while (b.stalled.n)
			q_push(&b.ready, q_pop(&b.stalled));

		now = now_ns();
		dt = rmx_series_due(&b.ser, now, &cores, &p99);
		if (dt > 0 && json) {
			printf("{\"ts\":1,\"mode\":\"%s\",\"t\":%.3f,\"phase\":%u,"
			       "\"value\":%.3f,\"burn\":%u,\"tx_per_s\":%.0f,"
			       "\"iops\":%.0f,\"faults_per_tx\":%.3f,"
			       "\"cores\":%.3f,\"p99_us\":%.1f,\"lane\":\"%s\"}\n",
			       mode, (double)(now - t0) / 1e9,
			       running ? pi : nph - 1,
			       running ? rmx_value(&ph[pi], ph_start, now) : 0.0,
			       running ? ph[pi].burn : 0,
			       (double)(b.txs - txs_last) / dt,
			       (double)(b.misses - miss_last) / dt,
			       b.txs > txs_last ? (double)(b.misses - miss_last) /
						  (double)(b.txs - txs_last) : 0.0,
			       cores, p99, rm_lane_name(rm_current_lane(b.rm)));
			txs_last = b.txs;
			miss_last = b.misses;
		}
	}
	secs_run = (double)(now_ns() - t0) / 1e9;
	cpu_total = cpu_secs() - cpu0;
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		enters += st->lane[l].enters;

	if (json) {
		printf("{\"app\":\"bufmgr\",\"mode\":\"%s\",\"pool\":%u,"
		       "\"ratio\":%.3f,\"tx_per_s\":%.0f,\"faults_per_tx\":%.3f,"
		       "\"iops\":%.0f,\"p50_tx_us\":%.1f,\"p99_tx_us\":%.1f,"
		       "\"cpu_us_per_tx\":%.3f,\"cores\":%.3f,"
		       "\"enters_per_io\":%.3f,\"route_changes\":%llu,"
		       "\"probes\":%llu,\"probe_wins\":%llu,\"rerouted\":%llu,"
		       "\"failed\":%llu,\"verify_errors\":%llu,"
		       "\"poll_queues\":%d,\"lanes\":{",
		       mode, b.pool, ph[0].v0, (double)b.txs / secs_run,
		       b.txs ? (double)b.misses / (double)b.txs : 0.0,
		       (double)b.misses / secs_run,
		       (double)lat_percentile(b.hist, 0.50) / 1e3,
		       (double)lat_percentile(b.hist, 0.99) / 1e3,
		       b.txs ? cpu_total * 1e6 / (double)b.txs : 0.0,
		       cpu_total / secs_run,
		       b.misses ? (double)enters / (double)b.misses : 0.0,
		       (unsigned long long)st->route_changes,
		       (unsigned long long)st->probes,
		       (unsigned long long)st->probe_wins,
		       (unsigned long long)st->rerouted,
		       (unsigned long long)b.failed,
		       (unsigned long long)b.verr, can_poll);
		for (unsigned l = 0; l < RM_LANE_COUNT; l++)
			printf("%s\"%s\":%llu", l ? "," : "",
			       rm_lane_name((enum rm_lane)l),
			       (unsigned long long)st->lane[l].completed);
		printf("}}\n");
	} else {
		printf("mode %s, pool %u pages, %u transactions x %u pages, "
		       "%.1f s\n", mode, b.pool, b.ntx, b.per_txn, secs_run);
		printf("  %.0f tx/s, %.2f page faults per tx, %.0f IOPS\n",
		       (double)b.txs / secs_run,
		       b.txs ? (double)b.misses / (double)b.txs : 0.0,
		       (double)b.misses / secs_run);
		printf("  tx latency p50 <= %.1f us, p99 <= %.1f us; %.2f us of "
		       "CPU per tx, %.2f cores\n",
		       (double)lat_percentile(b.hist, 0.50) / 1e3,
		       (double)lat_percentile(b.hist, 0.99) / 1e3,
		       b.txs ? cpu_total * 1e6 / (double)b.txs : 0.0,
		       cpu_total / secs_run);
		printf("  lanes: %llu changes, %llu trials (%llu won), %llu "
		       "rerouted\n", (unsigned long long)st->route_changes,
		       (unsigned long long)st->probes,
		       (unsigned long long)st->probe_wins,
		       (unsigned long long)st->rerouted);
		if (b.verify)
			printf("  verify: %llu wrong pages\n",
			       (unsigned long long)b.verr);
		if (b.failed)
			printf("  %llu reads FAILED\n",
			       (unsigned long long)b.failed);
	}
	rm_destroy(b.rm);
	return b.failed || b.verr ? 1 : 0;
}
