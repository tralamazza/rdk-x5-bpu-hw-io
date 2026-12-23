/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Empty-read microbenchmark for /dev/bpu_ring.
 *
 * Holds /dev/bpu_core0 open (so the core is enabled), attaches the lean ring,
 * and performs N empty O_NONBLOCK reads, all expected to return EAGAIN.
 *
 *   gcc -O2 -Wall -Isrc tests/lean_read_bench.c -o lean_read_bench
 *   ./lean_read_bench [iterations] [runs]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "bpu_lean_abi.h"

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int attach_ring(int fd)
{
	uint32_t idx;

	for (idx = 0; idx < 4; idx++) {
		if (ioctl(fd, BPU_LEAN_ATTACH, &idx) == 0)
			return (int)idx;
		if (errno != EINVAL)
			return -1;
	}
	errno = ENODEV;
	return -1;
}

int main(int argc, char **argv)
{
	int iters = argc > 1 ? atoi(argv[1]) : 1000000;
	int runs = argc > 2 ? atoi(argv[2]) : 1;
	int core_fd, ring_fd, run, i, bad = 0;
	int idx;
	struct bpu_lean_completion c;

	if (iters < 1 || runs < 1) {
		fprintf(stderr, "usage: %s [iterations] [runs]\n", argv[0]);
		return 2;
	}
	core_fd = open("/dev/bpu_core0", O_RDWR | O_CLOEXEC);
	if (core_fd < 0) {
		fprintf(stderr, "open /dev/bpu_core0: %s\n", strerror(errno));
		return 2;
	}
	ring_fd = open("/dev/bpu_ring", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (ring_fd < 0) {
		fprintf(stderr, "open /dev/bpu_ring: %s\n", strerror(errno));
		close(core_fd);
		return 2;
	}
	idx = attach_ring(ring_fd);
	if (idx < 0) {
		fprintf(stderr, "BPU_LEAN_ATTACH: %s\n", strerror(errno));
		close(ring_fd);
		close(core_fd);
		return 2;
	}

	for (run = 0; run < runs; run++) {
		uint64_t t0, dt;

		/* Warm up the syscall path and any instruction cache. */
		for (i = 0; i < 1000; i++) {
			errno = 0;
			if (read(ring_fd, &c, sizeof(c)) >= 0 || errno != EAGAIN)
				bad++;
		}
		t0 = now_ns();
		for (i = 0; i < iters; i++) {
			errno = 0;
			if (read(ring_fd, &c, sizeof(c)) >= 0 || errno != EAGAIN)
				bad++;
		}
		dt = now_ns() - t0;
		printf("run %d: %.3f ns/read (%d iterations, bad=%d)\n",
		       run + 1, (double)dt / (double)iters, iters, bad);
	}
	ioctl(ring_fd, BPU_LEAN_DETACH);
	close(ring_fd);
	close(core_fd);
	return bad ? 1 : 0;
}
