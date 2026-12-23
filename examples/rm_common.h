/* SPDX-License-Identifier: MIT */
/*
 * What the two example programs share: clocks, CPU accounting, the target
 * file, workload schedules, competing CPU load and the time series.
 */
#ifndef RM_COMMON_H
#define RM_COMMON_H

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>

#include "ringmaster.h"

#define RMX_BS 4096u
#define RMX_MAX_PHASES 32
#define RMX_MAX_BURN 64

static inline uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline uint64_t rng_next(uint64_t *s)
{
	uint64_t x = *s;

	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	*s = x;
	return x * 0x2545F4914F6CDD1Dull;
}

/* CPU time of the whole process, user and system. io_uring's submission
 * thread is a thread of the process, so a polling lane pays for it here. */
static inline double cpu_secs(void)
{
	struct rusage ru;

	getrusage(RUSAGE_SELF, &ru);
	return (double)ru.ru_utime.tv_sec + (double)ru.ru_stime.tv_sec +
	       ((double)ru.ru_utime.tv_usec + (double)ru.ru_stime.tv_usec) / 1e6;
}

/* Latencies for reporting: sixteen buckets to each power of two, so that a
 * percentile is good to about 6%. With one bucket to a power of two, as in
 * the library's own histogram, every p99 came out as 262, 524 or 1049 us. */
#define RMX_LAT_SUB	16u
#define RMX_LAT_BUCKETS	(RM_LAT_BUCKETS * RMX_LAT_SUB)

static inline unsigned lat_bucket(uint64_t ns)
{
	unsigned b, idx;

	if (ns < RMX_LAT_SUB)
		return (unsigned)ns;
	b = 63u - (unsigned)__builtin_clzll(ns);	/* 4 or more */
	idx = (b - 3) * RMX_LAT_SUB +
	      (unsigned)((ns >> (b - 4)) & (RMX_LAT_SUB - 1));
	return idx >= RMX_LAT_BUCKETS ? RMX_LAT_BUCKETS - 1 : idx;
}

/* The upper end of a bucket, in nanoseconds. */
static inline uint64_t lat_bucket_end(unsigned idx)
{
	unsigned b = idx / RMX_LAT_SUB + 3;

	if (idx < RMX_LAT_SUB)
		return idx;
	return (uint64_t)(RMX_LAT_SUB + idx % RMX_LAT_SUB + 1) << (b - 4);
}

static inline uint64_t lat_percentile(const uint64_t *hist, double p)
{
	uint64_t total = 0, need, seen = 0;

	for (unsigned i = 0; i < RMX_LAT_BUCKETS; i++)
		total += hist[i];
	if (!total)
		return 0;
	need = (uint64_t)(p * (double)total);
	if ((double)need < p * (double)total)
		need++;
	if (!need)
		need = 1;
	for (unsigned i = 0; i < RMX_LAT_BUCKETS; i++) {
		seen += hist[i];
		if (seen >= need)
			return lat_bucket_end(i);
	}
	return lat_bucket_end(RMX_LAT_BUCKETS - 1);
}

static inline void burn_ns(uint64_t ns)
{
	uint64_t until = now_ns() + ns;

	while (now_ns() < until)
		;
}

/* Open a block device, or create/extend a regular file. Returns the fd and
 * the usable size, or -1 after printing why. */
static inline int rmx_open(const char *path, unsigned size_mib, uint64_t *bytes)
{
	struct stat sb;
	int fd;

	if (!stat(path, &sb) && S_ISBLK(sb.st_mode)) {
		fd = open(path, O_RDWR | O_DIRECT);
		if (fd < 0 || ioctl(fd, BLKGETSIZE64, bytes) < 0) {
			perror(path);
			return -1;
		}
		return fd;
	}
	fd = open(path, O_RDWR | O_DIRECT | O_CREAT, 0600);
	if (fd < 0 || fstat(fd, &sb) < 0) {
		perror(path);
		return -1;
	}
	*bytes = (uint64_t)sb.st_size;
	if (*bytes < (uint64_t)size_mib << 20) {
		*bytes = (uint64_t)size_mib << 20;
		if (ftruncate(fd, (off_t)*bytes) < 0 ||
		    posix_fallocate(fd, 0, (off_t)*bytes)) {
			perror("allocate");
			return -1;
		}
	}
	return fd;
}

/* "auto" or a lane name. A pinned lane is added to the lanes to create. */
static inline int rmx_mode(const char *mode, struct rm_config *cfg)
{
	if (!strcmp(mode, "auto")) {
		cfg->mode = RM_MODE_AUTO;
		return 0;
	}
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		if (strcmp(mode, rm_lane_name((enum rm_lane)l)))
			continue;
		cfg->mode = RM_MODE_PINNED;
		cfg->pinned_lane = (enum rm_lane)l;
		cfg->lanes |= RM_LANE_BIT(l);
		return 0;
	}
	return -1;
}

/* "sqpoll,sqiopoll": more lanes for the controller to choose from. */
static inline int rmx_lanes(const char *list, unsigned *mask)
{
	char tmp[128], *tok, *save = NULL;

	snprintf(tmp, sizeof(tmp), "%s", list);
	for (tok = strtok_r(tmp, ",", &save); tok;
	     tok = strtok_r(NULL, ",", &save)) {
		unsigned l;

		for (l = 0; l < RM_LANE_COUNT; l++)
			if (!strcmp(tok, rm_lane_name((enum rm_lane)l)))
				break;
		if (l == RM_LANE_COUNT)
			return -1;
		*mask |= RM_LANE_BIT(l);
	}
	return 0;
}

static inline bool rmx_polled(enum rm_lane l)
{
	return l == RM_LANE_IOPOLL || l == RM_LANE_HYBRID ||
	       l == RM_LANE_SQIOPOLL;
}

/* Can the target poll? Tell the controller if not; refuse a pinned polled
 * lane, which would only return errors. Returns 1, 0, or -1 for "stop". */
static inline int rmx_check_poll(struct rm *rm, const struct rm_config *cfg,
				 int fd, const char *path, const char *mode)
{
	int can_poll = rm_fd_can_poll(fd);

	if (can_poll < 0) {
		void *probe;

		/* no sysfs answer (a container, an unusual filesystem):
		 * ask the device with one polled read */
		if (!posix_memalign(&probe, 4096, RMX_BS)) {
			can_poll = rm_fd_probe_poll(fd, probe, RMX_BS, 0);
			free(probe);
		}
	}
	if (can_poll == 0) {
		if (cfg->mode == RM_MODE_PINNED && rmx_polled(cfg->pinned_lane)) {
			fprintf(stderr,
				"%s has no poll queues, so lane %s cannot work "
				"here.\nFor NVMe, boot with nvme.poll_queues=N.\n",
				path, mode);
			return -1;
		}
		/* tell the controller up front, to save it finding out */
		rm_disable_lane(rm, RM_LANE_IOPOLL);
		rm_disable_lane(rm, RM_LANE_HYBRID);
		rm_disable_lane(rm, RM_LANE_SQIOPOLL);
	}
	if (cfg->mode == RM_MODE_PINNED &&
	    rm_current_lane(rm) != cfg->pinned_lane) {
		fprintf(stderr, "lane %s is not available on this kernel\n",
			mode);
		return -1;
	}
	return can_poll > 0 ? 1 : 0;
}

/*
 * A workload schedule: phases "value[-value2][s]:seconds[:bN][:qN]",
 * separated by commas. The value ramps linearly from value to value2 over
 * the phase. "s" marks a shift (the buffer manager moves to a new set of
 * pages). bN runs N competing CPU hogs on the benchmark's CPU for the phase.
 * qN sets the queue depth for the phase (rm_bench only).
 */
struct rmx_phase {
	double v0, v1;
	double secs;
	unsigned burn;
	unsigned qd;		/* 0: the benchmark's own queue depth */
	bool shift;
};

static inline int rmx_schedule(const char *spec, struct rmx_phase *ph)
{
	char tmp[512], *tok, *save = NULL;
	int n = 0;

	snprintf(tmp, sizeof(tmp), "%s", spec);
	for (tok = strtok_r(tmp, ",", &save); tok;
	     tok = strtok_r(NULL, ",", &save)) {
		struct rmx_phase *p;
		char *end, *c;

		if (n == RMX_MAX_PHASES)
			return -1;
		p = &ph[n];
		memset(p, 0, sizeof(*p));
		p->v0 = strtod(tok, &end);
		p->v1 = p->v0;
		if (*end == '-')
			p->v1 = strtod(end + 1, &end);
		if (*end == 's') {
			p->shift = true;
			end++;
		}
		if (*end != ':')
			return -1;
		p->secs = strtod(end + 1, &end);
		if (p->secs <= 0)
			return -1;
		c = strstr(end, ":b");
		if (c)
			p->burn = (unsigned)strtoul(c + 2, NULL, 10);
		if (p->burn > RMX_MAX_BURN)
			return -1;
		c = strstr(end, ":q");
		if (c)
			p->qd = (unsigned)strtoul(c + 2, NULL, 10);
		n++;
	}
	return n;
}

static inline double rmx_value(const struct rmx_phase *p, uint64_t start_ns,
			       uint64_t now)
{
	double f = (double)(now - start_ns) / (p->secs * 1e9);

	if (f > 1)
		f = 1;
	return p->v0 + (p->v1 - p->v0) * f;
}

/* Competing load: n processes spinning on one CPU. They are separate
 * processes so that their CPU time is not charged to the benchmark. */
static pid_t rmx_burners[RMX_MAX_BURN];
static unsigned rmx_nburn;

static inline void rmx_burn(unsigned n, int cpu)
{
	while (rmx_nburn > n) {
		pid_t p = rmx_burners[--rmx_nburn];

		kill(p, SIGKILL);
		waitpid(p, NULL, 0);
	}
	while (rmx_nburn < n) {
		pid_t p = fork();

		if (p < 0)
			return;
		if (!p) {
			prctl(PR_SET_PDEATHSIG, SIGKILL);
			if (cpu >= 0) {
				cpu_set_t set;

				CPU_ZERO(&set);
				CPU_SET(cpu, &set);
				sched_setaffinity(0, sizeof(set), &set);
			}
			for (;;)
				;
		}
		rmx_burners[rmx_nburn++] = p;
	}
}

static inline int rmx_pin(int cpu)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	return sched_setaffinity(0, sizeof(set), &set);
}

/* One point of the time series: rates since the previous point. */
struct rmx_series {
	uint64_t interval_ns, next_ns, last_ns, t0;
	double cpu_last;
	uint64_t hist[RMX_LAT_BUCKETS];
};

static inline void rmx_series_init(struct rmx_series *s, unsigned ms,
				   uint64_t t0)
{
	memset(s, 0, sizeof(*s));
	s->interval_ns = (uint64_t)ms * 1000000ull;
	s->t0 = s->last_ns = t0;
	s->next_ns = t0 + s->interval_ns;
	s->cpu_last = cpu_secs();
}

/* Returns the length of the interval in seconds if a point is due, else 0;
 * fills cores and p99_us, and restarts the interval. */
static inline double rmx_series_due(struct rmx_series *s, uint64_t now,
				    double *cores, double *p99_us)
{
	double cpu, dt;

	if (!s->interval_ns || now < s->next_ns)
		return 0;
	dt = (double)(now - s->last_ns) / 1e9;
	cpu = cpu_secs();
	*cores = (cpu - s->cpu_last) / dt;
	*p99_us = (double)lat_percentile(s->hist, 0.99) / 1e3;
	s->cpu_last = cpu;
	s->last_ns = now;
	s->next_ns = now + s->interval_ns;
	memset(s->hist, 0, sizeof(s->hist));
	return dt;
}

#endif /* RM_COMMON_H */
