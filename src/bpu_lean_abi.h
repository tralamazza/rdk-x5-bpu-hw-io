/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Lean ring submission ABI for the RDK X5 BPU open hw-io module.
 *
 * The lean path writes 64-byte hardware task entries directly into the BPU
 * task ring (the same ring the GPL framework uses) and consumes completions
 * from a kernel queue via read()/poll(), without the framework's per-task FC
 * allocation, queueing and matching.  Submission is one ioctl; the task ring
 * stays kernel-owned.
 *
 * One session, one owner.  The completion queue carries no session tag, so the
 * module keys the queue on the struct file that called BPU_LEAN_ATTACH: only
 * that file may DETACH, read completions or submit.  Opening /dev/bpu_ring is
 * not claiming it - the node is mode 0664, so open permission alone is not
 * sufficient: ATTACH, SUBMIT and DETACH require a writable descriptor.  The
 * module used to clear the session on *any* close of it: an ls(1), a shell
 * glob, or a second client gave up on a timeout and closed, and the running
 * session silently stopped receiving its completions and waited forever for
 * one.  Errors, for a file that is not the owner:
 *
 *   ATTACH   EBUSY     a session is already open (EINVAL: bad core index,
 *                      ENODEV: no core is currently enabled)
 *   DETACH   ENOTCONN  not this file's session
 *   SUBMIT   ENOTCONN  not this file's ring (ENODEV: no session at all)
 *   read     ENOTCONN  not this file's completions (ENODEV: no session)
 *   poll     POLLERR   no session, or not this file's session
 *
 * ATTACH, SUBMIT and DETACH on a read-only descriptor return EACCES.
 * Closing the owner's descriptor ends the session; disabling the core also
 * ends it.  tests/ring_owner.c asserts all of the above on a board while a
 * BPU session is held open; scripts/install-module.sh runs it as a gate.
 *
 * BPU_LEAN_SUBMIT is a sleeping call: it stages the batch in a kernel buffer
 * (so the caller's buffer may be pageable and demand-in) before it takes the
 * ring lock, and answers EAGAIN when the ring has no room for the whole batch
 * or when the completion queue does not have room for all its completions
 * (call read() to drain completed records before submitting more).
 */
#ifndef BPU_LEAN_ABI_H
#define BPU_LEAN_ABI_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define BPU_LEAN_IOC_MAGIC	'L'

struct bpu_lean_submit {
	__u64 data;		/* user pointer to ntask*64 task bytes */
	__u32 ntask;		/* 1..1024 */
	__u32 hw_id;		/* hardware task id, patched into last word 2 */
};

struct bpu_lean_completion {
	__u32 id;		/* hardware task id */
	__u32 status;		/* done status register (bit2 = error) */
};

#define BPU_LEAN_ATTACH	_IOW(BPU_LEAN_IOC_MAGIC, 1, __u32)	/* core index */
#define BPU_LEAN_DETACH	_IO(BPU_LEAN_IOC_MAGIC, 2)
#define BPU_LEAN_SUBMIT	_IOW(BPU_LEAN_IOC_MAGIC, 3, struct bpu_lean_submit)

#endif /* BPU_LEAN_ABI_H */
