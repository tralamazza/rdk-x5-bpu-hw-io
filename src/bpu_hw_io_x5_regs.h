/* SPDX-License-Identifier: GPL-2.0 */
/*
 * RDK X5 (BAYES) BPU hardware register window, 64 KiB at 0x3a000000.
 *
 * Names follow the behaviour observed in the vendor bpu_hw_io_x5 object
 * (see docs/bpu-hw-io-spec.md); the silicon documentation is not public.
 */
#ifndef BPU_HW_IO_X5_REGS_H
#define BPU_HW_IO_X5_REGS_H

/* Global control. */
#define X5_REG_TASK_CTRL	0x28	/* written 0 during init */
#define X5_REG_KICK		0x2c	/* write 1 to terminate/abort a run */
#define X5_REG_RUN_CTRL		0x30	/* 0: normal; 1: latch done id; 5: stop */
#define X5_REG_DONE_STATUS	0x38	/* W1C: bit0 done, bit1 dma clear, bit2 error */
#define X5_REG_DONE_ID		0x40	/* completed hardware task id */
#define X5_REG_FIFO_STATUS	0x48	/* per-priority pending counters */
#define X5_REG_CTRL_50		0x50	/* written 1 during init */
#define X5_REG_CTRL_54		0x54	/* written 0 during init */
#define X5_REG_CTRL_58		0x58	/* written 0 during init */

/* Task ring 0: fed from inst->task_base[1] / task_map_base[1]. */
#define X5_REG_RING0_BASE	0x80	/* low 32 bits of the ring IOVA */
#define X5_REG_RING0_CONS	0x84	/* HW consumer index: bit10 wrap, bits9:0 idx */
#define X5_REG_RING0_PROD	0x88	/* SW producer index: bit10 wrap, bits9:0 idx */
#define X5_REG_RING0_CTRL	0x8c	/* ring capacity - 1 (0x3ff for 1024) */

/* Task ring 1: fed from inst->task_base[0] / task_map_base[0]. */
#define X5_REG_RING1_BASE	0x90
#define X5_REG_RING1_CONS	0x94
#define X5_REG_RING1_PROD	0x98
#define X5_REG_RING1_CTRL	0x9c

#define X5_REG_ERR_ADDR		0xa0	/* error address latched for a failed task */
#define X5_REG_ACTIVITY		0xa8	/* non-zero while the core is executing */
#define X5_REG_HEARTBEAT	0xb4	/* advances while the core makes progress */

#define X5_RING_IDX_MASK	0x3ffu
#define X5_RING_WRAP		(1u << 10)

#define X5_TASK_SIZE		64u
#define X5_TASK_CAPACITY	1024u
#define X5_PRIO_NUM		2u
#define X5_PRIO_OFFSET		15u
#define X5_TASK_ID_MAX		0x7fffu

#endif /* BPU_HW_IO_X5_REGS_H */
