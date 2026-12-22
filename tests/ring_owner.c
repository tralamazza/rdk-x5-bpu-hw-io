/* SPDX-License-Identifier: GPL-2.0 */
/*
 * /dev/bpu_ring session-ownership gate.
 *
 * The lean ring carries one session and its completion queue cannot tell two
 * clients apart, so the kernel has to know which struct file owns it. Before
 * the module tracked an owner, any file that could open the node (mode 0664,
 * group-writable/world-readable) could
 *
 *   - end someone else's session by closing its own descriptor,
 *   - end it outright with BPU_LEAN_DETACH,
 *   - drain that session's completion queue with read(),
 *   - submit tasks carrying that session's hardware ids,
 *
 * and the victim got no error to notice by: its next completion simply never
 * arrived and its reader waited forever. This asserts the contract the other
 * way round, one check per hole.
 *
 * BPU_LEAN_ATTACH needs an enabled core, so keep a BPU session open (a process
 * holding /dev/bpu_core0 or /dev/bpu, or a running inference) while this test
 * runs; it exits 2 (skip) when there is nothing to attach to.
 *
 *   gcc -O2 -Isrc tests/ring_owner.c -o ring_owner && ./ring_owner
 *
 * exit 0 every check passed, 1 a check failed, 2 skipped.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "bpu_lean_abi.h"

#define NODE "/dev/bpu_ring"

static int fails;

static void check(const char *what, int ok, const char *note)
{
	printf("%-46s %-4s %s\n", what, ok ? "PASS" : "FAIL", note);
	if (!ok)
		fails++;
}

/* Open and attach, trying the core indices: ATTACH answers EINVAL for the wrong
 * index and ENODEV when no core has been brought up yet. */
static int attach_session(int *err)
{
	int fd = open(NODE, O_RDWR | O_NONBLOCK);
	__u32 idx;

	*err = fd < 0 ? errno : 0;
	if (fd < 0)
		return -1;
	for (idx = 0; idx < 4; idx++) {
		if (ioctl(fd, BPU_LEAN_ATTACH, &idx) == 0) {
			*err = 0;
			return fd;
		}
		*err = errno;
		if (errno != EINVAL)
			break;
	}
	return fd;
}

int main(void)
{
	/* ntask 0 and a null payload: only the ownership check is under test. */
	struct bpu_lean_submit s = { .data = 0, .ntask = 0, .hw_id = 0 };
	char buf[64];
	struct pollfd pf;
	int a, b, c, d, rc, err;

	a = attach_session(&err);
	if (a < 0) {
		printf("SKIP cannot open %s: %s\n", NODE, strerror(err));
		return 2;
	}
	if (err == ENODEV) {
		printf("SKIP no core is enabled: hold a BPU session open while running this test\n");
		close(a);
		return 2;
	}
	if (err == EBUSY) {
		printf("SKIP a lean session is already running\n");
		close(a);
		return 2;
	}
	if (err) {
		check("attach session", 0, strerror(err));
		printf("RING-OWNER FAIL: %d check(s) failed\n", fails);
		close(a);
		return 1;
	}

	b = open(NODE, O_RDWR | O_NONBLOCK);
	if (b < 0) {
		printf("SKIP cannot open a second %s: %s\n", NODE, strerror(errno));
		close(a);
		return 2;
	}

	errno = 0;
	{
		__u32 idx = 0;

		rc = ioctl(b, BPU_LEAN_ATTACH, &idx);
	}
	check("second attach is refused", rc < 0 && errno == EBUSY,
	      rc < 0 ? strerror(errno) : "accepted a second session");

	d = open(NODE, O_RDONLY | O_NONBLOCK);
	if (d < 0) {
		check("read-only attach is refused", 0, strerror(errno));
	} else {
		errno = 0;
		{
			__u32 idx = 0;

			rc = ioctl(d, BPU_LEAN_ATTACH, &idx);
		}
		check("read-only attach is refused", rc < 0 && errno == EACCES,
		      rc < 0 ? strerror(errno) : "read-only descriptor was accepted");
		if (rc == 0)
			ioctl(d, BPU_LEAN_DETACH);
		close(d);
	}

	errno = 0;
	rc = (int)read(b, buf, sizeof(buf));
	check("a foreign read is refused", rc < 0 && errno == ENOTCONN,
	      rc < 0 ? strerror(errno) : "read handed over another session's data");

	errno = 0;
	rc = ioctl(b, BPU_LEAN_SUBMIT, &s);
	check("a foreign submit is refused", rc < 0 && errno == ENOTCONN,
	      rc < 0 ? strerror(errno) : "submit took another session's tasks");

	errno = 0;
	rc = ioctl(b, BPU_LEAN_DETACH);
	check("a foreign detach is refused", rc < 0 && errno == ENOTCONN,
	      rc < 0 ? strerror(errno) : "detach ended a session it does not own");

	/* The one an ls(1) of the node used to trigger: open it, close it, and the
	 * running session silently stops receiving completions. */
	c = open(NODE, O_RDWR);
	if (c >= 0)
		close(c);
	pf.fd = a;
	pf.events = POLLIN;
	pf.revents = 0;
	rc = poll(&pf, 1, 0);
	check("open()+close() leaves the session up",
	      rc == 0 && !pf.revents,
	      rc < 0 ? strerror(errno) :
	      (pf.revents ? "poll says the session is gone" : "ok"));
	errno = 0;
	rc = ioctl(a, BPU_LEAN_DETACH);
	check("the owner can still detach", rc == 0, strerror(errno));

	pf.revents = 0;
	rc = poll(&pf, 1, 0);
	check("after detach the owner polls an error",
	      rc > 0 && (pf.revents & POLLERR), "no error reported");
	errno = 0;
	rc = (int)read(a, buf, sizeof(buf));
	check("after detach read answers ENODEV", rc < 0 && errno == ENODEV,
	      rc < 0 ? strerror(errno) : "read returned data");

	close(a);
	a = attach_session(&err);
	check("the owner closing releases the ring", err == 0, strerror(err));
	if (err == 0) {
		rc = ioctl(a, BPU_LEAN_DETACH);
		check("the next owner can detach again", rc == 0, strerror(errno));
		close(a);
	}

	printf("%s: %d check(s) failed\n", fails ? "RING-OWNER FAIL" : "RING-OWNER PASS",
	       fails);
	close(b);
	return fails ? 1 : 0;
}
