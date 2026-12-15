/* SPDX-License-Identifier: GPL-2.0 */
#ifndef BPU_HW_IO_X5_H
#define BPU_HW_IO_X5_H

#include <linux/spinlock.h>
#include "bpu_framework_abi.h"

#define X5_MAX_CORES	8
#define X5_BOOK_DEPTH	1024u
#define X5_EV_DEPTH	2048u

/*
 * Low-overhead trace record.  Written in the write/read/hw1 paths with a few
 * stores (no printk), read out through debugfs after a failure.
 */
struct x5_event {
	u64 ts;
	u32 type;
	u32 id;
	u32 status;
	u32 v[8];
};

/* Per-core software state used by the state-tracking commands. */
struct x5_core_state {
	bpu_core_hw_inst_t *inst;
	void __iomem *base;
	u64 last_update_ns;
	u32 last_cons0;
	u32 last_cons1;
	u32 last_heartbeat;
	u32 last_prod[2];
	u32 last_hw_id[2];
	bool powered;
	/* The rings are being torn down: submissions must not touch them. */
	bool ring_off;
	/* Pending completion ids per priority: the oldest is the error head. */
	spinlock_t book_lock;
	u32 book_head[2];
	u32 book_tail[2];
	u32 book_ids[2][X5_BOOK_DEPTH];
	/* Vendor hardware-priority cross-priority records. */
	u32 rec[2];
	u32 nb[2];
	/* Low-overhead event ring (x5_trace).  The ring itself is allocated out
	 * of a pool only while x5_trace is on: it is by far the largest object
	 * in this module.  NULL means tracing is off.
	 */
	spinlock_t ev_lock;
	u32 ev_head;
	u32 ev_count;
	struct x5_event *events;
};

struct x5_core_state *x5_state_for(bpu_core_hw_inst_t *inst);

#endif /* BPU_HW_IO_X5_H */
