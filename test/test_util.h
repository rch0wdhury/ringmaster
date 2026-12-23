/* SPDX-License-Identifier: MIT */
#ifndef RM_TEST_UTIL_H
#define RM_TEST_UTIL_H

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/fs.h>

#include "ringmaster.h"

#define BS 4096u
#define EXIT_SKIP 77

#define CHECK(cond, ...)                                                    \
	do {                                                                \
		if (!(cond)) {                                              \
			fprintf(stderr, "FAIL %s:%d: (%s) ", __FILE__,      \
				__LINE__, #cond);                           \
			fprintf(stderr, __VA_ARGS__);                       \
			fputc('\n', stderr);                                \
			exit(1);                                            \
		}                                                           \
	} while (0)

static inline uint64_t mix64(uint64_t x)
{
	x += 0x9E3779B97F4A7C15ull;
	x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
	x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
	return x ^ (x >> 31);
}

/* A block's content depends only on its index, so any read can be checked
 * and concurrent rewrites of a block are harmless. */
static inline void fill_block(void *buf, uint64_t block)
{
	uint64_t *w = buf;

	for (unsigned i = 0; i < BS / 8; i++)
		w[i] = mix64(block * 1000003ull + i);
}

static inline int check_block(const void *buf, uint64_t block)
{
	const uint64_t *w = buf;

	for (unsigned i = 0; i < BS / 8; i++)
		if (w[i] != mix64(block * 1000003ull + i))
			return -1;
	return 0;
}

static inline void *xalign(size_t n)
{
	void *p = NULL;

	if (posix_memalign(&p, 4096, n)) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}
	memset(p, 0, n);
	return p;
}

static inline uint64_t wall_ns(void)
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

/* Open a regular file (created and preallocated to `bytes`) or a block
 * device (which must be at least `bytes` long). Returns fd or -errno. */
static inline int open_target(const char *path, uint64_t bytes, int direct)
{
	struct stat st;
	int flags = O_RDWR | (direct ? O_DIRECT : 0);
	int fd;

	if (!stat(path, &st) && S_ISBLK(st.st_mode)) {
		uint64_t dev = 0;

		fd = open(path, flags);
		if (fd < 0)
			return -errno;
		if (ioctl(fd, BLKGETSIZE64, &dev) < 0 || dev < bytes) {
			close(fd);
			return -ENOSPC;
		}
		return fd;
	}
	fd = open(path, flags | O_CREAT, 0600);
	if (fd < 0)
		return -errno;
	if (ftruncate(fd, (off_t)bytes) < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	/* allocate now, so direct writes do not need metadata updates */
	(void)posix_fallocate(fd, 0, (off_t)bytes);
	return fd;
}

/* 1 if the target can complete polled I/O, 0 if not, <0 if still unknown.
 * Falls back from sysfs to a real polled read of block 0, which it writes
 * first so that the read has to reach the device. */
static inline int target_can_poll(int fd_direct)
{
	int can = rm_fd_can_poll(fd_direct);
	void *buf;

	if (can >= 0)
		return can;
	buf = xalign(BS);
	fill_block(buf, 0);
	if (pwrite(fd_direct, buf, BS, 0) != (ssize_t)BS || fsync(fd_direct)) {
		free(buf);
		return -EIO;
	}
	can = rm_fd_probe_poll(fd_direct, buf, BS, 0);
	free(buf);
	return can;
}

#endif /* RM_TEST_UTIL_H */
