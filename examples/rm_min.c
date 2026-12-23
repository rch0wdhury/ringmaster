/* SPDX-License-Identifier: MIT */
/*
 * The smallest useful Ringmaster program: read the start of a file in
 * 4 KiB blocks, sixteen requests at a time, and say which lane carried them.
 *
 *	rm_min <file or block device> [blocks]
 *
 * Everything Ringmaster-specific is marked "rm:". The rest is what any
 * io_uring loop has.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ringmaster.h>

#define QD 16		/* requests kept in flight */
#define BS 4096

int main(int argc, char **argv)
{
	struct rm_cqe cq[QD];
	struct rm *rm;
	void *buf[QD];
	int spare[QD], nspare = 0;	/* buffers not in use */
	uint64_t blocks, next = 0, done = 0, bytes = 0;
	const struct rm_stats *st;
	off_t size;
	int fd, ret, i, n;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <file or block device> [blocks]\n", argv[0]);
		return 2;
	}
	/* The polled lanes need O_DIRECT. Without it Ringmaster still works,
	 * on the interrupt lane only. */
	fd = open(argv[1], O_RDONLY | O_DIRECT);
	if (fd < 0)
		fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}
	size = lseek(fd, 0, SEEK_END);
	blocks = size > 0 ? (uint64_t)size / BS : 0;
	if (argc > 2 && strtoull(argv[2], NULL, 0) < blocks)
		blocks = strtoull(argv[2], NULL, 0);
	if (!blocks) {
		fprintf(stderr, "%s: shorter than one block\n", argv[1]);
		return 1;
	}
	for (i = 0; i < QD; i++) {
		if (posix_memalign(&buf[i], BS, BS))
			return 1;
		spare[nspare++] = i;
	}

	/* rm: one instance per thread. NULL means the defaults: the
	 * controller chooses the lane and the submit policy. */
	ret = rm_init(&rm, NULL);
	if (ret) {
		fprintf(stderr, "rm_init: %s\n", strerror(-ret));
		return 1;
	}

	while (done < blocks) {
		while (nspare && next < blocks) {
			int b = spare[nspare - 1];
			/* rm: your user_data goes here, not into the SQE */
			struct io_uring_sqe *sqe = rm_get_sqe(rm, (uint64_t)b);

			if (!sqe)
				break;	/* EBUSY or EAGAIN: reap first */
			nspare--;
			io_uring_prep_read(sqe, fd, buf[b], BS, next++ * BS);
			/* rm: may hold the system call back to batch it */
			rm_submit(rm);
		}
		/* rm: submit what is pending and wait for one completion */
		n = rm_reap(rm, cq, QD, 1);
		if (n < 0) {
			fprintf(stderr, "rm_reap: %s\n", strerror(-n));
			return 1;
		}
		for (i = 0; i < n; i++) {
			if (cq[i].res < 0) {
				fprintf(stderr, "read: %s\n", strerror(-cq[i].res));
				return 1;
			}
			bytes += (uint64_t)cq[i].res;
			spare[nspare++] = (int)cq[i].user_data;
			done++;
		}
	}

	st = rm_get_stats(rm);
	printf("%llu blocks, %llu bytes\n", (unsigned long long)done,
	       (unsigned long long)bytes);
	for (i = 0; i < RM_LANE_COUNT; i++)
		if (st->lane[i].completed)
			printf("  %-8s %8llu completions, %llu system calls\n",
			       rm_lane_name((enum rm_lane)i),
			       (unsigned long long)st->lane[i].completed,
			       (unsigned long long)st->lane[i].enters);
	rm_destroy(rm);
	for (i = 0; i < QD; i++)
		free(buf[i]);
	close(fd);
	return 0;
}
