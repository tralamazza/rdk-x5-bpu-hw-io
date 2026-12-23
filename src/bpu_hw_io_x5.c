// SPDX-License-Identifier: GPL-2.0
/*
 * Open hardware-I/O layer for the RDK X5 (BAYES) BPU.
 *
 * This module replaces the proprietary bpu_hw_io_x5.o_shipped.  It is
 * written against the public GPL framework (bpu_framework/bpu_cores) and
 * the register/task behaviour documented in docs/bpu-hw-io-spec.md.  No
 * code from the proprietary object is used.
 *
 * The BPU exposes two 1024-entry task rings of 64-byte entries.  Ring 0 is
 * backed by inst->task_base[1]/task_map_base[1], ring 1 by index 0; the
 * firmware/reference object inverts those arrays and the hardware register
 * blocks follow that inversion.  Each ring has a consumer index updated by
 * the core (0x84/0x94) and a producer index written by software
 * (0x88/0x98); bit 10 of both is the wrap bit.
 */
#include <linux/module.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/semaphore.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/mm.h>

#include "bpu_framework_abi.h"
#include "bpu_hw_io_x5_regs.h"
#include "bpu_hw_io_x5.h"
#include "bpu_lean_abi.h"

#define X5_ABORT_TIMEOUT_NS	100000000ULL	/* 100 ms, as the reference object */

static int x5_dbg;
static int x5_dbg_left;

static int x5_dbg_set(const char *val, const struct kernel_param *kp)
{
	int v, ret = kstrtoint(val, 10, &v);

	if (ret)
		return ret;
	WRITE_ONCE(x5_dbg, v);
	return 0;
}

static int x5_dbg_get(char *buffer, const struct kernel_param *kp)
{
	return sprintf(buffer, "%d\n", data_race(READ_ONCE(x5_dbg)));
}

module_param_call(x5_dbg, x5_dbg_set, x5_dbg_get, &x5_dbg, 0644);
MODULE_PARM_DESC(x5_dbg, "verbose hw-io tracing: the print budget (5000 lines) is taken "
			 "from this value when the module loads; writing it later gates "
			 "printing, it does not refill the budget");

/*
 * The log budget is deliberately unsynchronized: `x5_dbg` is written by the 0644
 * parameter and read here from the IRQ path, and `x5_dbg_left` - filled once at
 * init from the insmod value - is decremented from both contexts with no lock. A
 * lost decrement or one stale read costs a line of tracing, which is the whole
 * cost, so READ_ONCE/WRITE_ONCE and data_race() mark the pair as intentional
 * rather than leaving a race detector to guess.
 */
static void x5_dbg_log(const char *fmt, ...)
{
	va_list ap;
	int left;

	left = READ_ONCE(x5_dbg_left);
	if (!data_race(READ_ONCE(x5_dbg)) || left <= 0)
		return;
	WRITE_ONCE(x5_dbg_left, left - 1);
	va_start(ap, fmt);
	vprintk(fmt, ap);
	va_end(ap);
}

static int x5_trace;
/* The rings this param controls are allocated on demand; the setter and the
 * helpers live below, next to x5_cores.
 */

#define X5_EV_WRITE	1u
#define X5_EV_READ	2u
#define X5_EV_HW1	3u
#define X5_EV_LOST	4u
#define X5_EV_ERROR	5u

/* A few stores per event under a dedicated lock; no printk in the hot path. */
static void x5_ev(struct x5_core_state *st, u32 type, u32 id, u32 status,
		  u32 v0, u32 v1, u32 v2, u32 v3,
		  u32 v4, u32 v5, u32 v6, u32 v7)
{
	struct x5_event *ev;
	unsigned long fl;

	/* Read lockless on purpose: it is the cheap gate in front of a few stores,
	 * and the access that actually matters is the `!st->events` re-check under
	 * ev_lock below. Writes are WRITE_ONCE so a reader can never be shown a
	 * value the compiler kept in a register. */
	if (!data_race(READ_ONCE(x5_trace)) || !st)
		return;
	spin_lock_irqsave(&st->ev_lock, fl);
	if (!st->events) {	/* rings went away: tracing turned off */
		spin_unlock_irqrestore(&st->ev_lock, fl);
		return;
	}
	ev = &st->events[st->ev_head];
	ev->ts = bpu_get_time_point();
	ev->type = type;
	ev->id = id;
	ev->status = status;
	ev->v[0] = v0;
	ev->v[1] = v1;
	ev->v[2] = v2;
	ev->v[3] = v3;
	ev->v[4] = v4;
	ev->v[5] = v5;
	ev->v[6] = v6;
	ev->v[7] = v7;
	st->ev_head = (st->ev_head + 1u) % X5_EV_DEPTH;
	if (st->ev_count < X5_EV_DEPTH)
		st->ev_count++;
	spin_unlock_irqrestore(&st->ev_lock, fl);
}

/* ABI guards against the public framework headers (see docs/bpu-hw-io-spec.md). */
_Static_assert(offsetof(bpu_hw_io_t, ops) == 0x20, "bpu_hw_io_t.ops offset");
_Static_assert(offsetof(bpu_core_hw_inst_t, task_base) == 0x18,
	       "task_base offset");
_Static_assert(offsetof(bpu_core_hw_inst_t, task_phy_base) == 0x58,
	       "task_phy_base offset");
_Static_assert(offsetof(bpu_core_hw_inst_t, task_map_base) == 0x98,
	       "task_map_base offset");
_Static_assert(offsetof(bpu_core_hw_inst_t, task_range_size) == 0xd8,
	       "task_range_size offset");
_Static_assert(offsetof(bpu_core_hw_inst_t, reserved) == 0xe8,
	       "reserved offset");
_Static_assert(sizeof(struct user_bpu_fc) == 56, "user_bpu_fc size");
_Static_assert(offsetof(struct bpu_fc, hw_id) == 0x38, "bpu_fc.hw_id offset");
_Static_assert(offsetof(struct bpu_fc, fc_data) == 0x40, "bpu_fc.fc_data offset");
_Static_assert(offsetof(struct bpu_fc, index) == 0x60, "bpu_fc.index offset");
_Static_assert(offsetof(struct bpu_fc, bind) == 0x64, "bpu_fc.bind offset");
_Static_assert(offsetof(struct bpu_core, dev) == 0x10, "bpu_core.dev offset");
_Static_assert(offsetof(struct bpu_core, host) == 0x18, "bpu_core.host offset");
_Static_assert(offsetof(struct bpu, extra_ops) == 0x80, "bpu.extra_ops offset");

static struct x5_core_state x5_cores[X5_MAX_CORES];
static struct dentry *x5_debugfs;
/* Serializes the task-ring producers: framework write_fc, lean submit, and
 * ring teardown. Order: framework hw_io_spin_lock -> x5_ring_lock. */
static DEFINE_SPINLOCK(x5_ring_lock);

/*
 * The event pool is X5_MAX_CORES * X5_EV_DEPTH * sizeof(struct x5_event), which
 * is most of this module's memory, and it only means anything while x5_trace is
 * on - so it exists only while it is on. x5_ev() takes the per-core ev_lock to
 * reach its ring, so clearing every core's pointer under that same lock quiesces
 * every writer before the pool is freed.
 */
static struct x5_event *x5_ev_pool;
static DEFINE_MUTEX(x5_ev_pool_lock);
static bool x5_events_ready;

static int x5_events_on(void)
{
	size_t n = (size_t)X5_MAX_CORES * X5_EV_DEPTH;
	unsigned long fl;
	struct x5_event *pool;
	int i;

	pool = kvzalloc(n * sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return -ENOMEM;
	for (i = 0; i < X5_MAX_CORES; i++) {
		spin_lock_irqsave(&x5_cores[i].ev_lock, fl);
		x5_cores[i].events = pool + (size_t)i * X5_EV_DEPTH;
		x5_cores[i].ev_head = 0;
		x5_cores[i].ev_count = 0;
		spin_unlock_irqrestore(&x5_cores[i].ev_lock, fl);
	}
	WRITE_ONCE(x5_ev_pool, pool);
	WRITE_ONCE(x5_trace, 1);
	pr_info("event rings on: %zu B for %u cores x %u events\n",
		n * sizeof(*pool), (unsigned)X5_MAX_CORES, X5_EV_DEPTH);
	return 0;
}

static void x5_events_off(void)
{
	unsigned long fl;
	struct x5_event *pool;
	int i;

	WRITE_ONCE(x5_trace, 0);
	pool = READ_ONCE(x5_ev_pool);
	for (i = 0; i < X5_MAX_CORES; i++) {
		spin_lock_irqsave(&x5_cores[i].ev_lock, fl);
		x5_cores[i].events = NULL;
		spin_unlock_irqrestore(&x5_cores[i].ev_lock, fl);
	}
	WRITE_ONCE(x5_ev_pool, NULL);
	kvfree(pool);	/* after the last ev_lock: no writer is inside */
	if (pool)
		pr_info("event rings off: %zu B released\n",
			(size_t)X5_MAX_CORES * X5_EV_DEPTH * sizeof(*pool));
}

static int x5_trace_set(const char *val, const struct kernel_param *kp)
{
	int v, ret = kstrtoint(val, 10, &v);

	if (ret)
		return ret;
	mutex_lock(&x5_ev_pool_lock);
	if (!READ_ONCE(x5_events_ready))
		WRITE_ONCE(x5_trace, v); /* insmod param: init allocates the rings */
	else if (v && !data_race(READ_ONCE(x5_trace)))
		ret = x5_events_on();
	else if (!v && data_race(READ_ONCE(x5_trace)))
		x5_events_off();
	mutex_unlock(&x5_ev_pool_lock);
	return ret;
}

static int x5_trace_get(char *buffer, const struct kernel_param *kp)
{
	return sprintf(buffer, "%d\n", data_race(READ_ONCE(x5_trace)));
}

module_param_call(x5_trace, x5_trace_set, x5_trace_get, &x5_trace, 0644);
MODULE_PARM_DESC(x5_trace, "low-overhead event ring (no printk); the rings are allocated only while this is on");

struct x5_core_state *x5_state_for(bpu_core_hw_inst_t *inst)
{
	struct x5_core_state *st;

	if (!inst || inst->index < 0 || inst->index >= X5_MAX_CORES)
		return NULL;
	st = &x5_cores[inst->index];
	WRITE_ONCE(st->inst, inst);
	WRITE_ONCE(st->base, inst->base);
	return st;
}

/*
 * Lean ring fast path.
 *
 * A lean session writes 64-byte task entries directly into the framework's
 * ring 0 (task_base[1]) through one ioctl per batch and consumes completions
 * from this kernel queue via read()/poll().  When attached, read_fc delivers
 * completions here and returns "no completion" to the framework: directly
 * submitted entries have no framework FC, and the framework must not try to
 * match their ids against its run queue.  Power, reset and IRQ remain the
 * framework's; this only bypasses the per-task FC path.
 */
#define X5_LEAN_COMP_DEPTH	4096

/*
 * One ring, one session, and the completion queue cannot tell two clients apart,
 * so exactly one struct file owns the attach state: only that file may detach,
 * read the completions or submit into the ring. Without an owner any open()
 * plus close() of the node (the node is group-writable and world-readable:
 * mode 0664) cleared `attached`, and the session that was really running
 * stopped receiving completions and waited for one forever - the node gave its
 * own holder no error to notice by. `owner` is set and cleared under
 * x5_lean.lock. Mutating ioctls also require a writable file descriptor.
 */
static struct x5_lean {
	struct miscdevice misc;
	spinlock_t lock;
	wait_queue_head_t wq;
	bool read_in_progress;		/* slot; written under lock, READ_ONCE in waits/poll */
	bool attached;
	struct file *owner;
	u32 dropped;		/* completions lost to a full queue */
	u32 outstanding;	/* submitted tasks whose completion is not read yet */
	u32 generation;		/* bumped on attach/detach to reject stale I/O */
	bpu_core_hw_inst_t *inst;
	struct bpu_lean_completion comp[X5_LEAN_COMP_DEPTH];
	u32 head;
	u32 tail;
} x5_lean = {
	.misc = {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "bpu_ring",
		.mode = 0664,
	},
	.lock = __SPIN_LOCK_UNLOCKED(x5_lean.lock),
};

/* The ring capacity bounds the tasks in flight, not the completions a session
 * may leave unread: the core consumes entries and frees ring space as tasks
 * finish, independently of read().  Submission therefore reserves a queue slot
 * per task (`outstanding`), and the drop path below stays a failsafe rather
 * than a policy.  The queue must still hold a full ring so a legal batch is
 * always possible. */
static_assert(X5_TASK_CAPACITY <= X5_LEAN_COMP_DEPTH,
	      "the lean completion queue must hold a full ring of tasks");

static bool x5_lean_owner(const struct file *f)
{
	return data_race(READ_ONCE(x5_lean.owner)) == f;
}

/* Caller holds x5_lean.lock. Generation 0 is reserved for "no session". */
static void x5_lean_next_generation(void) __must_hold(&x5_lean.lock)
{
	x5_lean.generation++;
	if (!x5_lean.generation)
		x5_lean.generation = 1;
}

/*
 * Snapshot the active session generation for `inst`, or 0 when there is no
 * lean session on that core. Taking x5_lean.lock makes the active/inst test and
 * the generation one coherent snapshot, so a completion cannot cross a detach
 * and re-attach.
 */
static u32 x5_lean_session_gen(bpu_core_hw_inst_t *inst)
{
	unsigned long fl;
	u32 gen = 0;

	spin_lock_irqsave(&x5_lean.lock, fl);
	if (READ_ONCE(x5_lean.attached) && READ_ONCE(x5_lean.inst) == inst)
		gen = x5_lean.generation;
	spin_unlock_irqrestore(&x5_lean.lock, fl);
	return gen;
}

/* Return the current session for this file, or an errno if it has gone away or
 * another file owns it. Called before the sleeping user copy in submit().
 */
static int x5_lean_session_get(struct file *f, bpu_core_hw_inst_t **inst,
			       u32 *gen)
{
	unsigned long fl;
	int ret = 0;

	spin_lock_irqsave(&x5_lean.lock, fl);
	if (!READ_ONCE(x5_lean.attached) || !READ_ONCE(x5_lean.inst)) {
		ret = -ENODEV;
	} else if (READ_ONCE(x5_lean.owner) != f) {
		ret = -ENOTCONN;
	} else {
		*inst = READ_ONCE(x5_lean.inst);
		*gen = x5_lean.generation;
	}
	spin_unlock_irqrestore(&x5_lean.lock, fl);
	return ret;
}

static void x5_lean_complete(bpu_core_hw_inst_t *inst, u32 gen, u32 id,
			     u32 status)
{
	struct bpu_lean_completion *slot;
	unsigned long fl;
	bool wake = false, full = false;

	spin_lock_irqsave(&x5_lean.lock, fl);
	/* Re-check under the lock, including the generation: detach/re-attach
	 * may have happened between read_fc's snapshot and this queue update. */
	if (!READ_ONCE(x5_lean.attached) || READ_ONCE(x5_lean.inst) != inst ||
	    x5_lean.generation != gen) {
		spin_unlock_irqrestore(&x5_lean.lock, fl);
		return;
	}
	if ((x5_lean.head - x5_lean.tail) < X5_LEAN_COMP_DEPTH) {
		slot = &x5_lean.comp[x5_lean.head % X5_LEAN_COMP_DEPTH];
		slot->id = id;
		slot->status = status;
		x5_lean.head++;
		wake = true;
	} else {
		x5_lean.dropped++;
		if (x5_lean.outstanding)
			x5_lean.outstanding--;
		full = true;
	}
	spin_unlock_irqrestore(&x5_lean.lock, fl);
	if (full)
		pr_err_ratelimited("bpu_hw_io_x5: completion queue full, id %u lost: a waiter will time out\n",
				   id);
	if (wake)
		wake_up_interruptible(&x5_lean.wq);
}

/* End the session: whoever holds the node stops getting completions, and anyone
 * blocked in read() is woken to see that there is no session any more. The
 * caller holds x5_lean.lock, which is what makes the two stores below atomic
 * with respect to ATTACH and to a completion arriving from the IRQ.
 */
static void x5_lean_detach(void) __must_hold(&x5_lean.lock)
{
	WRITE_ONCE(x5_lean.attached, false);
	WRITE_ONCE(x5_lean.owner, NULL);
	x5_lean_next_generation();
	wake_up_interruptible(&x5_lean.wq);
}

/* Core teardown: end the session and take the instance offline for ATTACH.
 * Called with x5_ring_lock held; no path takes the locks in reverse order. */
static void x5_lean_lock_detach(bpu_core_hw_inst_t *inst)
{
	unsigned long fl;

	spin_lock_irqsave(&x5_lean.lock, fl);
	if (x5_lean.attached)
		x5_lean_detach();
	if (READ_ONCE(x5_lean.inst) == inst)
		WRITE_ONCE(x5_lean.inst, NULL);
	spin_unlock_irqrestore(&x5_lean.lock, fl);
}

static inline struct device *x5_dev(const bpu_core_hw_inst_t *inst)
{
	struct bpu_core *core = inst->host;

	return core->dev;
}

/*
 * Write a register and verify it stuck.  The BPU register window is in a
 * separately power-gated domain; a read-back can return stale data right
 * after a write, so two consecutive identical reads are required (a third
 * read is accepted if it matches either of the first two).
 */
static int32_t x5_safe_reg_write(bpu_core_hw_inst_t *inst, u32 off, u32 val)
{
	void __iomem *reg = inst->base + off;
	u32 r1, r2, r3;

	writel(val, reg);
	dma_wmb();
	r1 = readl(reg);
	dma_rmb();
	r2 = readl(reg);
	dma_rmb();
	if (r1 == r2)
		return 0;
	r3 = readl(reg);
	dma_rmb();
	if (r3 == r1 || r3 == r2)
		return 0;
	dev_err(x5_dev(inst), "BPU Core safe reg[0x%x] read failed!!\n", off);
	return -EIO;
}

/* Optional extra_ops registered by another module (vendor hw-io calls them
 * through core->host->extra_ops).  X5 reserved[4] bit 1 is zero; the vendor
 * skips these callbacks on the shared-semaphore path, so do the same. */
static const struct bpu_extra_ops *
x5_extra_ops(const bpu_core_hw_inst_t *inst)
{
	const struct bpu_core *core = inst->host;
	const struct bpu *bpu;

	if (!core)
		return NULL;
	bpu = READ_ONCE(core->host);
	if (!bpu)
		return NULL;
	return READ_ONCE(bpu->extra_ops);
}

static bool x5_extra_ops_enabled(const bpu_core_hw_inst_t *inst)
{
	return !(inst->reserved[4] & 2);
}

static void x5_extra_report_error(bpu_core_hw_inst_t *inst, u32 info0, u32 info1)
{
	const struct bpu_extra_ops *ops;
	int ret;

	if (!x5_extra_ops_enabled(inst))
		return;
	ops = x5_extra_ops(inst);
	if (!ops || !ops->report)
		return;
	ret = ops->report(inst->host, 0,
			  ((u64)info0 << 32) | (u64)info1, 2);
	if (ret < 0)
		dev_err(x5_dev(inst), "bpu core report fusa info failed\n");
}

static int32_t x5_read_fc(const bpu_core_hw_inst_t *cinst, uint32_t *hw_id,
			  uint32_t *err);

/*
 * Program the ring control registers.  Safe in atomic context (no sleeps, no
 * allocations): used by enable after mapping the rings and lazily after the
 * framework's reset fallback, whose reset_control_assert/deassert runs after
 * enable and therefore clears the registers programmed there.
 */
static int32_t x5_hw_program_regs(bpu_core_hw_inst_t *inst)
{
	struct device *dev = x5_dev(inst);
	void __iomem *base = inst->base;
	struct x5_core_state *st;
	u32 val;
	int32_t ret;

	if (inst->burst_len == 0)
		inst->burst_len = 4;

	st = x5_state_for(inst);

	ret = x5_safe_reg_write(inst, X5_REG_TASK_CTRL, 0);
	if (ret)
		return ret;
	ret = x5_safe_reg_write(inst, X5_REG_RUN_CTRL, 0);
	if (ret)
		return ret;
	ret = x5_safe_reg_write(inst, X5_REG_CTRL_50, 1);
	if (ret)
		return ret;
	ret = x5_safe_reg_write(inst, X5_REG_CTRL_54, 0);
	if (ret)
		return ret;
	ret = x5_safe_reg_write(inst, X5_REG_CTRL_58, 0);
	if (ret)
		return ret;

	writel(0, base + X5_REG_RUN_CTRL);

	val = readl(base + X5_REG_RING0_CTRL);
	writel(val | X5_RING_IDX_MASK, base + X5_REG_RING0_CTRL);

	if (inst->reserved[4] & 1) {
		/* PAC mode is not present on RDK X5; do not guess registers. */
		dev_warn_once(dev, "PAC mode flagged but unsupported; using plain rings\n");
	}

	if (inst->task_map_base[1])
		writel(lower_32_bits(inst->task_map_base[1]),
		       base + X5_REG_RING0_BASE);
	val = readl(base + X5_REG_RING1_CTRL);
	writel(val | X5_RING_IDX_MASK, base + X5_REG_RING1_CTRL);
	if (inst->task_map_base[0])
		writel(lower_32_bits(inst->task_map_base[0]),
		       base + X5_REG_RING1_BASE);

	/*
	 * The framework resets its per-priority hw_id counters on every
	 * enable/open; the vendor init clears task_id_record for the same
	 * reason.  Stale rec/nb/FIFO state across rounds compares fresh low
	 * ids against the previous round's high ids.
	 */
	if (st) {
		unsigned long fl;

		spin_lock_irqsave(&st->book_lock, fl);
		st->book_head[0] = st->book_tail[0] = 0;
		st->book_head[1] = st->book_tail[1] = 0;
		st->rec[0] = st->rec[1] = 0;
		st->nb[0] = st->nb[1] = 0;
		spin_unlock_irqrestore(&st->book_lock, fl);
	}
	return 0;
}

/*
 * Map and program the rings.  Called in process context with the block powered
 * and clocked, so the IOMMU mapping calls may sleep.
 */
static int32_t x5_hw_init(bpu_core_hw_inst_t *inst)
{
	struct device *dev = x5_dev(inst);
	const struct bpu_extra_ops *ops;
	int ret;

	if (!inst->task_base[0]) {
		dev_err(dev, "bpu core task ring not allocated\n");
		return -ENOMEM;
	}

	ops = x5_extra_ops_enabled(inst) ? x5_extra_ops(inst) : NULL;
	if (ops && ops->init) {
		ret = ops->init(inst->host);
		if (ret < 0)
			dev_err(dev, "bpu core init fusa failed: %d\n", ret);
	}

	if (!inst->task_map_base[1]) {
		ret = ion_iommu_map_ion_phys(dev, inst->task_phy_base[1],
					     inst->task_range_size + PAGE_SIZE,
					     &inst->task_map_base[1], 0);
		if (ret < 0) {
			dev_err(dev, "map task ring 1 failed: %d\n", ret);
			return ret;
		}
	}
	if (!inst->task_map_base[0]) {
		ret = ion_iommu_map_ion_phys(dev, inst->task_phy_base[0],
					     inst->task_range_size + PAGE_SIZE,
					     &inst->task_map_base[0], 0);
		if (ret < 0) {
			dev_err(dev, "map task ring 0 failed: %d\n", ret);
			return ret;
		}
	}

	ret = x5_hw_program_regs(inst);
	if (ret < 0) {
		dev_err(dev, "bpu core program regs failed: %d\n", ret);
		return ret;
	}

	if (ops && ops->post_init) {
		u32 dummy_id = 0, dummy_err = 0;

		writel(1, inst->base + X5_REG_RUN_CTRL);
		ret = ops->post_init(inst->host);
		if (ret < 0)
			dev_err(dev, "bpu core post init fusa failed: %d\n",
				ret);
		/* Vendor drains one completion/status after post_init. */
		(void)x5_read_fc(inst, &dummy_id, &dummy_err);
		writel(0, inst->base + X5_REG_RUN_CTRL);
	}
	return 0;
}

static int32_t x5_hw_enable(bpu_core_hw_inst_t *inst)
{
	struct bpu_core *core;
	int32_t ret;

	if (!inst)
		return -EINVAL;
	core = inst->host;

	ret = bpu_core_power_on(core);
	if (ret < 0) {
		dev_err(core->dev, "bpu core power on failed: %d\n", ret);
		return ret;
	}

	if (!inst->task_base[0]) {
		ret = bpu_core_hw_io_resource_alloc(core);
		if (ret < 0) {
			dev_err(core->dev, "bpu core alloc task mem failed: %d\n", ret);
			return -ENOMEM;
		}
	}

	ret = bpu_core_clk_off(core);
	if (ret < 0)
		dev_err(core->dev, "bpu core clk disable failed: %d\n", ret);
	ret = bpu_core_clk_on(core);
	if (ret < 0) {
		dev_err(core->dev, "bpu core clk enable failed: %d\n", ret);
		return ret;
	}

	ret = x5_hw_init(inst);
	if (ret < 0) {
		dev_err(core->dev, "bpu core hw init failed: %d\n", ret);
	} else {
		struct x5_core_state *st = x5_state_for(inst);
		unsigned long fl, lfl;

		/* Rings are mapped and programmed: publish the core and allow
		 * lean submissions again.  The lock pairs with disable and with
		 * x5_lean_submit, which checks ring_off under the same lock. */
		spin_lock_irqsave(&x5_ring_lock, fl);
		if (st) {
			WRITE_ONCE(st->powered, true);
			WRITE_ONCE(st->ring_off, false);
		}
		spin_lock_irqsave(&x5_lean.lock, lfl);
		WRITE_ONCE(x5_lean.inst, inst);
		spin_unlock_irqrestore(&x5_lean.lock, lfl);
		spin_unlock_irqrestore(&x5_ring_lock, fl);
	}
	return ret;
}

static void x5_ring_unmap(bpu_core_hw_inst_t *inst, int idx)
{
	struct bpu_core *core = inst->host;

	if (!inst->task_map_base[idx])
		return;
	ion_iommu_unmap_ion_phys(core->dev, inst->task_map_base[idx],
				 inst->task_range_size + PAGE_SIZE);
	inst->task_map_base[idx] = 0;
}

static int32_t x5_hw_disable(bpu_core_hw_inst_t *inst)
{
	struct bpu_core *core;
	struct semaphore *sem;
	u64 deadline;
	u32 status;
	int32_t ret;

	if (!inst)
		return -EINVAL;
	core = inst->host;

	if (!inst->task_base[0]) {
		dev_err(core->dev, "bpu core not enable\n");
		return 0;
	}

	{
		struct x5_core_state *st = x5_state_for(inst);
		unsigned long fl;

		/* No submission may touch the rings after this point. */
		spin_lock_irqsave(&x5_ring_lock, fl);
		if (st) {
			WRITE_ONCE(st->powered, false);
			WRITE_ONCE(st->ring_off, true);
		}
		/* The rings are about to be unmapped and freed: end any lean
		 * session using them and stop advertising the core to ATTACH. */
		x5_lean_lock_detach(inst);
		x5_ring_unmap(inst, 0);
		x5_ring_unmap(inst, 1);
		spin_unlock_irqrestore(&x5_ring_lock, fl);
	}

	if (x5_extra_ops_enabled(inst)) {
		const struct bpu_extra_ops *ops = x5_extra_ops(inst);

		if (ops && ops->deinit)
			ops->deinit(inst->host);
	}

	writel(5, inst->base + X5_REG_RUN_CTRL);
	x5_safe_reg_write(inst, X5_REG_KICK, 1);

	deadline = bpu_get_time_point() + X5_ABORT_TIMEOUT_NS;
	sem = (struct semaphore *)inst->reserved[3];
	if (sem) {
		while (down_trylock(sem) > 0) {
			status = readl(inst->base + X5_REG_DONE_STATUS);
			if (status & 0x2) {
				writel(status, inst->base + X5_REG_DONE_STATUS);
				break;
			}
			if (bpu_get_time_point() > deadline) {
				dev_err(core->dev, "To wait dma clear done timeout\n");
				break;
			}
		}
	}

	ret = bpu_core_clk_off(core);
	if (ret < 0)
		dev_err(core->dev, "bpu core clk disable failed\n");
	bpu_core_hw_io_resource_free(core);
	ret = bpu_core_power_off_quirk(core);
	if (ret < 0)
		dev_err(core->dev, "bpu core power disable failed\n");
	return ret;
}

static void x5_ring_copy(void *dst_ring, const u8 *src, u32 start, u32 count)
{
	u32 cap = X5_TASK_CAPACITY;
	u32 first = min(count, cap - start);

	memcpy(dst_ring + start * X5_TASK_SIZE, src, first * X5_TASK_SIZE);
	if (count > first)
		memcpy(dst_ring, src + first * X5_TASK_SIZE,
		       (count - first) * X5_TASK_SIZE);
}

static int32_t x5_write_fc(const bpu_core_hw_inst_t *cinst, struct bpu_fc *fc,
			   uint32_t offpos)
{
	bpu_core_hw_inst_t *inst = (bpu_core_hw_inst_t *)cinst;
	struct x5_core_state *st;
	const u8 *data;
	u32 cons_reg, prod_reg, ctrl_reg;
	u32 prod_val, cons_val, prio, cap, start, free, n, nwrite;
	u32 new_start, new_wrap, ring_sel;
	unsigned long fl;
	void *ring;
	int32_t ret;

	if (!inst || !fc || !fc->fc_data)
		return -EINVAL;
	if (fc->info.slice_num <= offpos)
		return -EINVAL;

	n = fc->info.slice_num - offpos;
	prio = fc->info.priority ? 1 : 0;
	/*
	 * Vendor ring selection (bpu_core_hw_write_task):
	 * - hw_prio_en == 0: software priorities, every task goes to ring 0
	 *   (task array 1, registers 0x8c/0x88/0x84);
	 * - hw_prio_en != 0: hardware priorities are inverted relative to the
	 *   ring registers: priority 0 -> ring 1 (task array 0), priority 1
	 *   -> ring 0 (task array 1).
	 *
	 * Serialize the whole read/copy/publish sequence with the lean submit
	 * and ring teardown. The framework's hw_io_spin_lock is held by the
	 * caller; order: framework -> ring.
	 */
	spin_lock_irqsave(&x5_ring_lock, fl);
	st = x5_state_for(inst);
	if (inst->hw_prio_en)
		ring_sel = prio ? 0u : 1u;
	else
		ring_sel = 0u;

	if (ring_sel == 0) {
		cons_reg = X5_REG_RING0_CONS;
		prod_reg = X5_REG_RING0_PROD;
		ctrl_reg = X5_REG_RING0_CTRL;
		ring = inst->task_base[1];
	} else {
		cons_reg = X5_REG_RING1_CONS;
		prod_reg = X5_REG_RING1_PROD;
		ctrl_reg = X5_REG_RING1_CTRL;
		ring = inst->task_base[0];
	}
	if (!ring || !inst->base ||
	    (st && READ_ONCE(st->ring_off))) {
		ret = -ENODEV;
		goto out;
	}

	{
		u32 ctrl_val = readl(inst->base + ctrl_reg);

		/* The framework reset fallback (ops.reset == NULL) toggles
		 * reset_control after enable, clearing every register enable
		 * programmed.  Restore the registers before the next
		 * submission; this path is atomic-safe and rings stay mapped. */
		if ((ctrl_val & X5_RING_IDX_MASK) != X5_RING_IDX_MASK) {
			ret = x5_hw_program_regs(inst);
			if (ret)
				goto out;
			ctrl_val = readl(inst->base + ctrl_reg);
		}
		cap = (ctrl_val & X5_RING_IDX_MASK) + 1;
	}
	if (cap == 0 || cap > X5_TASK_CAPACITY)
		cap = X5_TASK_CAPACITY;

	prod_val = readl(inst->base + prod_reg);
	cons_val = readl(inst->base + cons_reg);
	start = prod_val & X5_RING_IDX_MASK;
	free = (cons_val & X5_RING_IDX_MASK) - start;
	if (!((cons_val ^ prod_val) & X5_RING_WRAP))
		free += cap;
	if ((s32)free < 0)
		free = 0;

	if (inst->task_buf_limit > 0) {
		u32 pending = cap - free;

		if (inst->task_buf_limit <= (s32)pending)
			free = 0;
		else
			free = min(free, (u32)inst->task_buf_limit - pending);
	}

	nwrite = min(n, free);
	if (!nwrite) {
		ret = 0;
		goto out;
	}

	/* The device ABI is directly reachable: never trust slice_num
	 * beyond the framework's length-sized buffer (the tail patch below
	 * would otherwise be an out-of-bounds kernel write). */
	if (!fc->info.slice_num ||
	    (u64)fc->info.slice_num * X5_TASK_SIZE > fc->info.length) {
		ret = -EINVAL;
		goto out;
	}

	data = (const u8 *)fc->fc_data;

	/* The last slice carries the hardware task id in word 2. */
	if (fc->hw_id) {
		u32 *tail = (u32 *)((u8 *)fc->fc_data +
				    (fc->info.slice_num - 1) * X5_TASK_SIZE);

		tail[2] = fc->hw_id;
	}

	x5_ring_copy(ring, data + offpos * X5_TASK_SIZE, start, nwrite);

	new_start = start + nwrite;
	new_wrap = prod_val & X5_RING_WRAP;
	if (new_start >= cap) {
		new_start -= cap;
		new_wrap ^= X5_RING_WRAP;
	}
	prod_val = (prod_val & ~(X5_RING_IDX_MASK | X5_RING_WRAP)) |
		   new_start | new_wrap;

	/*
	 * Record the pending hardware id before the task becomes visible to the
	 * core.  The oldest entry per priority is what an error completion with
	 * id 0 is attributed to; normal completions pop their id below.
	 */
	if (fc->hw_id && (offpos + nwrite >= fc->info.slice_num) && st) {
		u32 bp = inst->hw_prio_en ?
			 ((fc->hw_id >> X5_PRIO_OFFSET) & 1u) : 0u;
		unsigned long bfl;

		spin_lock_irqsave(&st->book_lock, bfl);
		/*
		 * Vendor task_id_record/task_id_nb_record update: record this
		 * priority's submitted id and the other priority's id at this
		 * point.  Used by the hw_prio_en=1 read path.
		 */
		st->rec[bp] = fc->hw_id;
		st->nb[bp] = st->rec[bp ^ 1u];
		x5_dbg_log("x5dbg write id=%x prio=%u ring_sel=%u start=%u n=%u rec=%x/%x nb=%x/%x\n",
			   fc->hw_id, bp,
			   (inst->hw_prio_en ? (bp ? 0u : 1u) : 0u),
			   start, nwrite, st->rec[0], st->rec[1],
			   st->nb[0], st->nb[1]);
		if (!inst->hw_prio_en) {
			u32 next = (st->book_tail[bp] + 1u) %
				   X5_BOOK_DEPTH;

			if (next == st->book_head[bp])
				st->book_head[bp] =
					(st->book_head[bp] + 1u) %
					X5_BOOK_DEPTH;
			st->book_ids[bp][st->book_tail[bp]] = fc->hw_id;
			st->book_tail[bp] = next;
		}
		spin_unlock_irqrestore(&st->book_lock, bfl);
	}
	x5_ev(st, X5_EV_WRITE, fc->hw_id, (u32)nwrite,
	      (prio & 1u) | (ring_sel << 8), start, new_start,
	      st ? data_race(READ_ONCE(st->rec[0])) : 0,
	      st ? data_race(READ_ONCE(st->rec[1])) : 0,
	      st ? data_race(READ_ONCE(st->nb[0])) : 0,
	      st ? data_race(READ_ONCE(st->nb[1])) : 0,
	      inst->hw_prio_en);
	writel(prod_val, inst->base + prod_reg);
	fc->index = new_start;
	ret = (int32_t)nwrite;
out:
	spin_unlock_irqrestore(&x5_ring_lock, fl);
	return ret;
}

/*
 * Vendor hardware-priority completion bookkeeping.  A completion id for one
 * priority is compared against the other priority's recorded ids; if the
 * other priority's task is a lost predecessor, push it as a normal (err=0)
 * completion before the framework consumes the current id.  The current id is
 * returned to the framework as usual.  Mirrors bpu_core_hw_read_task's
 * hw_prio_en path (task_id_record/task_id_nb_record).
 */
static void x5_hw1_book(bpu_core_hw_inst_t *inst, struct x5_core_state *st,
			u32 id)
{
	u32 p, x26, lost = 0;
	unsigned long fl;

	if (!st || id == 0x7fffu)
		return;

	p = (id >> X5_PRIO_OFFSET) & 1u;
	x26 = ((id & 0x7fff8000u) == 0u) ? 1u : 0u;

	spin_lock_irqsave(&st->book_lock, fl);
	x5_ev(st, X5_EV_HW1, id, 0, p, x26, st->rec[0], st->rec[1],
	      st->nb[0], st->nb[1], 0, 0);
	x5_dbg_log("x5dbg hw1 id=%x p=%u x26=%u rec=%x/%x nb=%x/%x\n",
		   id, p, x26, st->rec[0], st->rec[1], st->nb[0], st->nb[1]);
	if (id >= st->nb[x26]) {
		if (id != st->nb[x26] && (id - st->nb[x26]) > 0x7ff5u)
			goto eb0;
		goto d20;
	}
	if ((st->nb[x26] - id) > 0x3fffu)
		goto d20;
	/* fall through to eb0 */
eb0:
	if (st->rec[p] == id)
		goto eec;
	goto out;
d20:
	if (st->rec[x26])
		goto f00;
	if (st->rec[p] != id)
		goto out;
	st->rec[p] = 0;
	goto out;
eec:
	if (st->rec[x26])
		goto f00;
	st->rec[p] = 0;
	goto out;
f00:
	{
		u32 active = readl(inst->base + X5_REG_ACTIVITY);

		/*
		 * The vendor's active==0 branch races the core: a task can
		 * be queued with 0xa8 still zero and complete microseconds
		 * later.  Only push when the epoch condition proves the
		 * other record predates the current task; the framework's
		 * tasklet handles genuine id gaps.
		 */
		if (x26 != 0u && st->nb[p] == st->rec[x26])
			goto f54;
		x5_dbg_log("x5dbg hw1 idle id=%x active=%x no-push\n",
			   id, active);
	}
	goto d34;
f54:
	lost = st->rec[x26];
	x5_ev(st, X5_EV_LOST, lost, 0, p, st->rec[0], st->rec[1],
	      st->nb[0], st->nb[1], 0, 0, 0);
	st->nb[p] = 0;
	st->rec[x26] = 0;
	x5_dbg_log("x5dbg hw1 lost=%x p=%u\n", lost, p);
d34:
	if (st->rec[p] == id)
		st->rec[p] = 0;
out:
	spin_unlock_irqrestore(&st->book_lock, fl);
	if (lost)
		bpu_core_push_done_id((struct bpu_core *)inst->host, lost);
}

static int32_t x5_read_fc(const bpu_core_hw_inst_t *cinst, uint32_t *hw_id,
			  uint32_t *err)
{
	bpu_core_hw_inst_t *inst = (bpu_core_hw_inst_t *)cinst;
	struct x5_core_state *st;
	struct semaphore *sem;
	u32 status, id, lean_gen;

	if (!inst)
		return -EINVAL;
	st = x5_state_for(inst);
	/* Snapshot the session before touching the completion registers: if a
	 * detach/re-attach happens while they are read, complete() sees the
	 * generation changed and drops what belongs to the old session. */
	lean_gen = x5_lean_session_gen(inst);

	status = readl(inst->base + X5_REG_DONE_STATUS);
	writel(status, inst->base + X5_REG_DONE_STATUS);
	writel(1, inst->base + X5_REG_RUN_CTRL);
	id = readl(inst->base + X5_REG_DONE_ID);
	writel(0, inst->base + X5_REG_RUN_CTRL);

	sem = (struct semaphore *)inst->reserved[3];
	if (sem && (status & 0x2))
		up(sem);

	if (lean_gen) {
		if (status & 0x4) {
			u32 info0 = readl(inst->base + 0x5c);
			u32 info1 = readl(inst->base + 0x60);

			dev_err(x5_dev(inst),
				"BPU lean error status 0x%x id 0x%x info 0x%x/0x%x\n",
				status, id, info0, info1);
			/* Kick the core out of the error latch. */
			x5_safe_reg_write(inst, X5_REG_KICK, 1);
			x5_extra_report_error(inst, info0, info1);
		}
		/* Like the framework path, an event with no completed id is
		 * not a completion: DMA-clear/spurious events must not wake a
		 * reader with a zero-id record. */
		if (id)
			x5_lean_complete(inst, lean_gen, id, status);
		return 0;
	}

	x5_ev(st, X5_EV_READ, id, status, inst->hw_prio_en,
	      0, 0, 0, 0, 0, 0, 0);
	x5_dbg_log("x5dbg read status=%x id=%x hw_prio=%u\n",
		   status, id, inst->hw_prio_en);
	if (inst->hw_prio_en)
		x5_hw1_book(inst, st, id);

	if (status & 0x4) {
		u32 info0 = readl(inst->base + 0x5c);
		u32 info1 = readl(inst->base + 0x60);
		struct x5_core_state *st = x5_state_for(inst);
		u32 bp, synth = 0;

		x5_ev(st, X5_EV_ERROR, id, status, info0, info1,
		      0, 0, 0, 0, 0, 0);
		dev_err(x5_dev(inst),
			"BPU error status 0x%x id 0x%x info 0x%x/0x%x\n",
			status, id, info0, info1);
		/* Kick the core out of the error latch, as the reference does. */
		x5_safe_reg_write(inst, X5_REG_KICK, 1);
		x5_extra_report_error(inst, info0, info1);

		/*
		 * The hardware may report an error without a usable task id.
		 * Attribute it to the oldest pending id for the priority, which is
		 * the head of the framework's run queue; if the id is unusable and
		 * the other priority has pending work, use that.  With no pending
		 * id, drop the event instead of letting the framework look up an
		 * empty queue ("no fc buffered"/TO recovery).
		 */
		if (st) {
			unsigned long fl;

			bp = (inst->hw_prio_en && id) ?
				 ((id >> X5_PRIO_OFFSET) & 1u) : 0u;
			spin_lock_irqsave(&st->book_lock, fl);
			if (st->book_head[bp] == st->book_tail[bp]) {
				bp ^= 1u;
				if (st->book_head[bp] == st->book_tail[bp])
					bp = 0xffffffffu;
			}
			if (bp != 0xffffffffu) {
				synth = st->book_ids[bp][st->book_head[bp]];
				st->book_head[bp] = (st->book_head[bp] + 1u) %
						    X5_BOOK_DEPTH;
			}
			spin_unlock_irqrestore(&st->book_lock, fl);
		}
		if (inst->hw_prio_en) {
			*hw_id = id;
			if (!id)
				return 0;
			*err = readl(inst->base + X5_REG_ERR_ADDR);
			return 1;
		}
		if (!synth)
			return 0;
		*hw_id = synth;
		*err = readl(inst->base + X5_REG_ERR_ADDR);
		return 1;
	}

	if (!id)
		return 0;

	*hw_id = id;
	*err = 0;
	if (st && !inst->hw_prio_en) {
		u32 bp = inst->hw_prio_en ?
			 ((id >> X5_PRIO_OFFSET) & 1u) : 0u;
		unsigned long fl;
		u32 cnt, j;

		spin_lock_irqsave(&st->book_lock, fl);
		cnt = (st->book_tail[bp] - st->book_head[bp] +
		       X5_BOOK_DEPTH) % X5_BOOK_DEPTH;
		for (j = 0; j < cnt; j++) {
			u32 pos = (st->book_head[bp] + j) % X5_BOOK_DEPTH;

			if (st->book_ids[bp][pos] == id) {
				st->book_head[bp] = (pos + 1u) % X5_BOOK_DEPTH;
				break;
			}
		}
		spin_unlock_irqrestore(&st->book_lock, fl);
	}
	return 1;
}

/*
 * Lean ring device: /dev/bpu_ring.
 *
 * BPU_LEAN_ATTACH starts a session on one core.  BPU_LEAN_SUBMIT copies a
 * batch of 64-byte task entries into the framework's ring 0 at the current
 * producer, patches the hardware id into the last entry (word 2), and
 * advances the producer.  Completions are read as struct bpu_lean_completion
 * records; poll() reports availability.  The session is exclusive: while
 * attached, the framework receives no completions (it has no FC for these
 * entries).
 */
static int x5_lean_submit(struct file *f, unsigned long arg)
{
	struct bpu_lean_submit s;
	bpu_core_hw_inst_t *inst;
	struct x5_core_state *st;
	size_t bytes;
	u8 *tmp;
	u32 cap, prod, cons, start, free, ns, nw, gen, i, nsig = 0;
	unsigned long fl, lfl;
	int ret;

	/* Tasks go into the ring with the session's own hardware ids, so a file
	 * that does not own the session must not be able to put them there: its
	 * entries would be completed against someone else's queue. */
	ret = x5_lean_session_get(f, &inst, &gen);
	if (ret)
		return ret;
	if (copy_from_user(&s, (void __user *)arg, sizeof(s)))
		return -EFAULT;
	if (!s.ntask || s.ntask > X5_TASK_CAPACITY)
		return -EINVAL;

	/* Stage the batch before taking the lock: a user copy can fault a page
	 * in and a GFP_KERNEL allocation can wait for reclaim, and neither may
	 * happen with x5_ring_lock held and local IRQs off. With
	 * CONFIG_DEBUG_ATOMIC_SLEEP that is a "sleeping function called from
	 * invalid context" report; without it the thread sleeps holding a lock,
	 * which is a deadlock the next time anything takes it. The batch is
	 * bounded by X5_TASK_CAPACITY entries, and kvmalloc keeps the largest
	 * one (64 KiB) from depending on an order-4 contiguous page run. Two
	 * submits from the owner may stage in parallel and then land on the ring
	 * in lock order: each is appended whole, carrying the id its own caller
	 * patched, so no batch is split or mislabelled. */
	bytes = (size_t)s.ntask * X5_TASK_SIZE;
	tmp = kvmalloc(bytes, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	if (copy_from_user(tmp, (void __user *)(uintptr_t)s.data, bytes)) {
		kvfree(tmp);
		return -EFAULT;
	}
	((u32 *)(tmp + (s.ntask - 1) * X5_TASK_SIZE))[2] = s.hw_id;

	/* Reserve one completion slot per task the hardware will signal: the
	 * device completes a task only when its word 2 (the hardware id) is
	 * non-zero, and the patch above gives the last slice the session's id,
	 * so a batch of ntask slices typically signals one completion, not
	 * ntask.  The hardware frees ring entries as tasks finish even if the
	 * owner never reads completions, so ring free space alone does not
	 * bound the queue; outstanding counts every signaled task until its
	 * completion is read (or dropped by the failsafe). */
	for (i = 0; i < s.ntask; i++)
		if (((const u32 *)tmp)[i * (X5_TASK_SIZE / sizeof(u32)) + 2])
			nsig++;

	/* Serialize with framework submissions and ring teardown: a batch
	 * must not overwrite another producer's or land in freed DMA. Hold
	 * x5_lean.lock from revalidation through publication too, so a
	 * detach/re-attach cannot change the session under the staged batch. */
	spin_lock_irqsave(&x5_ring_lock, fl);
	spin_lock_irqsave(&x5_lean.lock, lfl);
	if (!READ_ONCE(x5_lean.attached) || !READ_ONCE(x5_lean.inst)) {
		ret = -ENODEV;
		goto out;
	}
	if (READ_ONCE(x5_lean.owner) != f ||
	    READ_ONCE(x5_lean.inst) != inst || x5_lean.generation != gen) {
		ret = -ENOTCONN;
		goto out;
	}
	st = x5_state_for(inst);
	if ((st && READ_ONCE(st->ring_off)) || !inst->task_base[1] || !inst->base) {
		ret = -ENODEV;
		goto out;
	}

	{
		u32 ctrl_val = readl(inst->base + X5_REG_RING0_CTRL);

		if ((ctrl_val & X5_RING_IDX_MASK) != X5_RING_IDX_MASK) {
			ret = x5_hw_program_regs(inst);
			if (ret)
				goto out;
			ctrl_val = readl(inst->base + X5_REG_RING0_CTRL);
		}
		cap = (ctrl_val & X5_RING_IDX_MASK) + 1;
	}
	if (!cap || cap > X5_TASK_CAPACITY)
		cap = X5_TASK_CAPACITY;
	prod = readl(inst->base + X5_REG_RING0_PROD);
	cons = readl(inst->base + X5_REG_RING0_CONS);
	start = prod & X5_RING_IDX_MASK;
	free = (cons & X5_RING_IDX_MASK) - start;
	if (!((cons ^ prod) & X5_RING_WRAP))
		free += cap;
	if ((s32)free < 0)
		free = 0;
	if (s.ntask > free) {
		ret = -EAGAIN;
		goto out;
	}
	if (x5_lean.outstanding + nsig > X5_LEAN_COMP_DEPTH) {
		ret = -EAGAIN;
		goto out;
	}
	x5_lean.outstanding += nsig;

	x5_ring_copy(inst->task_base[1], tmp, start, s.ntask);

	ns = start + s.ntask;
	nw = prod & X5_RING_WRAP;
	if (ns >= cap) {
		ns -= cap;
		nw ^= X5_RING_WRAP;
	}
	prod = (prod & ~(X5_RING_IDX_MASK | X5_RING_WRAP)) | ns | nw;
	wmb();
	writel(prod, inst->base + X5_REG_RING0_PROD);
	ret = 0;
out:
	spin_unlock_irqrestore(&x5_lean.lock, lfl);
	spin_unlock_irqrestore(&x5_ring_lock, fl);
	kvfree(tmp);
	return ret;
}

static ssize_t x5_lean_fops_read(struct file *f, char __user *buf,
				 size_t count, loff_t *ppos)
{
	struct bpu_lean_completion tmp[16];
	u32 n = 0, i, avail, gen = 0, tail = 0;
	unsigned long fl;
	ssize_t ret;
	bool have_slot = false;

	if (count < sizeof(tmp[0]))
		return -EINVAL;

	/*
	 * Serialize only the snapshot/copy/commit transaction. A reader waiting
	 * for data releases the slot, so it cannot block itself or other readers.
	 * The spinlock is never held across copy_to_user(), which may sleep.
	 */
	for (;;) {
		spin_lock_irqsave(&x5_lean.lock, fl);
		if (!x5_lean.attached) {
			spin_unlock_irqrestore(&x5_lean.lock, fl);
			ret = -ENODEV;
			goto out;
		}
		if (x5_lean.owner != f) {
			spin_unlock_irqrestore(&x5_lean.lock, fl);
			ret = -ENOTCONN;
			goto out;
		}
		gen = x5_lean.generation;
		if (x5_lean.read_in_progress) {
			spin_unlock_irqrestore(&x5_lean.lock, fl);
			if (f->f_flags & O_NONBLOCK) {
				ret = -EAGAIN;
				goto out;
			}
			if (wait_event_interruptible(x5_lean.wq,
					!data_race(READ_ONCE(x5_lean.read_in_progress)) ||
					!data_race(READ_ONCE(x5_lean.attached)) ||
					data_race(READ_ONCE(x5_lean.owner)) != f ||
					data_race(READ_ONCE(x5_lean.generation)) != gen)) {
				ret = -ERESTARTSYS;
				goto out;
			}
			continue;
		}

		avail = x5_lean.head - x5_lean.tail;
		if (avail) {
			/* Claim the slot only for a transaction that has data to
			 * snapshot. An empty read never advertises itself as a
			 * reader, so it cannot make another reader wait. */
			WRITE_ONCE(x5_lean.read_in_progress, true);
			have_slot = true;
			n = min_t(u32, avail,
				  (u32)min_t(size_t, count / sizeof(tmp[0]),
					     ARRAY_SIZE(tmp)));
			tail = x5_lean.tail;
			for (i = 0; i < n; i++)
				tmp[i] = x5_lean.comp[(tail + i) %
						      X5_LEAN_COMP_DEPTH];
			spin_unlock_irqrestore(&x5_lean.lock, fl);
			break;
		}

		spin_unlock_irqrestore(&x5_lean.lock, fl);
		if (f->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}
		if (wait_event_interruptible(x5_lean.wq,
					     data_race(READ_ONCE(x5_lean.head)) !=
					       data_race(READ_ONCE(x5_lean.tail)) ||
					     !data_race(READ_ONCE(x5_lean.attached)) ||
					     data_race(READ_ONCE(x5_lean.owner)) != f ||
					     data_race(READ_ONCE(x5_lean.generation)) != gen)) {
			ret = -ERESTARTSYS;
			goto out;
		}
	}

	if (copy_to_user(buf, tmp, (size_t)n * sizeof(tmp[0]))) {
		ret = -EFAULT;
		goto out;
	}

	spin_lock_irqsave(&x5_lean.lock, fl);
	if (!x5_lean.attached || x5_lean.owner != f ||
	    x5_lean.generation != gen) {
		/* The copy succeeded, but the session changed while it slept.
		 * Do not commit into a new session; ATTACH resets the old queue. */
		ret = (ssize_t)n * sizeof(tmp[0]);
	} else if (x5_lean.tail != tail) {
		ret = -EIO;
	} else {
		/* Commit consumption only after the user copy succeeded. */
		x5_lean.tail += n;
		if (x5_lean.outstanding >= n)
			x5_lean.outstanding -= n;
		else
			x5_lean.outstanding = 0;
		ret = (ssize_t)n * sizeof(tmp[0]);
	}
	/* Release the slot with the commit, then wake waiters after unlocking. */
	WRITE_ONCE(x5_lean.read_in_progress, false);
	have_slot = false;
	spin_unlock_irqrestore(&x5_lean.lock, fl);
	wake_up_interruptible(&x5_lean.wq);
	goto out;
out:
	if (have_slot) {
		spin_lock_irqsave(&x5_lean.lock, fl);
		WRITE_ONCE(x5_lean.read_in_progress, false);
		spin_unlock_irqrestore(&x5_lean.lock, fl);
		wake_up_interruptible(&x5_lean.wq);
	}
	return ret;
}

static __poll_t x5_lean_fops_poll(struct file *f, poll_table *pt)
{
	__poll_t r = 0;

	/* head and tail move in hard-irq context; poll() is the other place they
	 * are read without the lock, and a poll result is advisory: the reader
	 * still takes the lock to drain. READ_ONCE keeps the two loads from being
	 * merged or hoisted out of the check, data_race marks them as intended. */
	poll_wait(f, &x5_lean.wq, pt);
	if (!data_race(READ_ONCE(x5_lean.attached)) || !x5_lean_owner(f))
		return EPOLLERR;
	/* Do not advertise completions another reader is copying: an
	 * O_NONBLOCK read on this fd must wait for that reader's slot (or get
	 * EAGAIN), and the slot release wakes this poll waiter. */
	if (data_race(READ_ONCE(x5_lean.head)) !=
	    data_race(READ_ONCE(x5_lean.tail)) &&
	    !data_race(READ_ONCE(x5_lean.read_in_progress)))
		r |= EPOLLIN | EPOLLRDNORM;
	return r;
}

static long x5_lean_fops_ioctl(struct file *f, unsigned int cmd,
			       unsigned long arg)
{
	if ((cmd == BPU_LEAN_ATTACH || cmd == BPU_LEAN_SUBMIT ||
	     cmd == BPU_LEAN_DETACH) && !(f->f_mode & FMODE_WRITE))
		return -EACCES;

	switch (cmd) {
	case BPU_LEAN_ATTACH: {
		bpu_core_hw_inst_t *inst;
		struct x5_core_state *st;
		unsigned long rfl, lfl;
		long ret = 0;
		u32 idx;

		if (copy_from_user(&idx, (void __user *)arg, sizeof(idx)))
			return -EFAULT;
		/* Revalidate and attach under the ring lock as well as the
		 * session lock: core teardown holds ring -> lean while clearing
		 * x5_lean.inst, so attach cannot resurrect a torn-down core. */
		spin_lock_irqsave(&x5_ring_lock, rfl);
		spin_lock_irqsave(&x5_lean.lock, lfl);
		inst = READ_ONCE(x5_lean.inst);
		if (!inst) {
			ret = -ENODEV;
			goto out_attach;
		}
		if ((int)idx != inst->index) {
			ret = -EINVAL;
			goto out_attach;
		}
		st = x5_state_for(inst);
		if ((st && READ_ONCE(st->ring_off)) || !inst->task_base[1] ||
		    !inst->base) {
			ret = -ENODEV;
			goto out_attach;
		}
		if (x5_lean.attached) {
			ret = -EBUSY;
			goto out_attach;
		}
		x5_lean.head = 0;
		x5_lean.tail = 0;
		x5_lean.dropped = 0;
		x5_lean.outstanding = 0;
		x5_lean_next_generation();
		x5_lean.owner = f;
		WRITE_ONCE(x5_lean.attached, true);
out_attach:
		spin_unlock_irqrestore(&x5_lean.lock, lfl);
		spin_unlock_irqrestore(&x5_ring_lock, rfl);
		return ret;
	}
	case BPU_LEAN_DETACH: {
		unsigned long fl;

		spin_lock_irqsave(&x5_lean.lock, fl);
		if (x5_lean.owner != f) {
			spin_unlock_irqrestore(&x5_lean.lock, fl);
			return -ENOTCONN;	/* not this file's session */
		}
		x5_lean_detach();
		spin_unlock_irqrestore(&x5_lean.lock, fl);
		return 0;
	}
	case BPU_LEAN_SUBMIT:
		return x5_lean_submit(f, arg);
	}
	return -ENOTTY;
}

static int x5_lean_fops_open(struct inode *inode, struct file *f)
{
	return 0;
}

static int x5_lean_fops_release(struct inode *inode, struct file *f)
{
	unsigned long fl;

	/* Closing a node that someone else is using must not end their session:
	 * merely opening and closing /dev/bpu_ring used to stop a live session
	 * receiving completions, and its waiter never got an error. */
	spin_lock_irqsave(&x5_lean.lock, fl);
	if (x5_lean.owner == f)
		x5_lean_detach();
	spin_unlock_irqrestore(&x5_lean.lock, fl);
	return 0;
}

static const struct file_operations x5_lean_fops = {
	.owner		= THIS_MODULE,
	.open		= x5_lean_fops_open,
	.release	= x5_lean_fops_release,
	.read		= x5_lean_fops_read,
	.poll		= x5_lean_fops_poll,
	.unlocked_ioctl	= x5_lean_fops_ioctl,
	.llseek		= no_llseek,
};

/* Update the per-core progress snapshot; returns true when it changed. */
static bool x5_progress(struct x5_core_state *st, u32 a, u32 c, u32 e)
{
	u32 old_cons0 = data_race(READ_ONCE(st->last_cons0));
	u32 old_cons1 = data_race(READ_ONCE(st->last_cons1));
	u32 old_hb = data_race(READ_ONCE(st->last_heartbeat));
	bool changed = a != old_cons0 || c != old_cons1 || e != old_hb;

	WRITE_ONCE(st->last_cons0, a);
	WRITE_ONCE(st->last_cons1, c);
	WRITE_ONCE(st->last_heartbeat, e);
	return changed;
}

static int32_t x5_cmd(const bpu_core_hw_inst_t *cinst, uint32_t cmd)
{
	bpu_core_hw_inst_t *inst = (bpu_core_hw_inst_t *)cinst;
	struct x5_core_state *st;
	u32 a, c, e, active;
	bool changed;

	if (!inst)
		return -EINVAL;
	st = x5_state_for(inst);
	if (!st)
		return -EINVAL;

	a = readl(inst->base + X5_REG_RING0_CONS);
	c = readl(inst->base + X5_REG_RING1_CONS);
	e = readl(inst->base + X5_REG_HEARTBEAT);
	active = readl(inst->base + X5_REG_ACTIVITY);
	changed = x5_progress(st, a, c, e);

	switch (cmd) {
	case BUSY_STATE:
		if (changed || active)
			return 1;
		return 0;
	case WORK_STATE:
		/*
		 * Framework health check: 0 means dead/hung, not idle.
		 * The vendor returns consumer0 + 1 while progress is observed
		 * and a pending-time estimate when stale; an idle core is
		 * healthy.  Returning 0 here makes the scheduler reset the
		 * core ~1.5 s after the first idle moment.
		 */
		return 1;
	case UPDATE_STATE:
		/* Report progress/busy so the framework's enable wait sees
		 * in-flight work instead of always proceeding. */
		return (changed || active) ? 1 : 0;
	case TYPE_STATE:
		return 4;	/* observed verbatim: CORE_TYPE_ANY */
	case TERMINATE_RUN:
		writel(1, inst->base + X5_REG_KICK);
		return 0;
	default:
		dev_err(x5_dev(inst), "Invalid bpu state cmd[%d]\n", cmd);
		return -EINVAL;
	}
}

static int x5_debugfs_show(struct seq_file *s, void *unused)
{
	unsigned int i, off;

	for (i = 0; i < X5_MAX_CORES; i++) {
		struct x5_core_state *st = &x5_cores[i];
		void __iomem *base = data_race(READ_ONCE(st->base));

		if (!base)
			continue;
		if (!data_race(READ_ONCE(st->powered))) {
			seq_printf(s, "core %u: powered off (registers not read)\n",
				   i);
			continue;
		}
		seq_printf(s, "core %u\n", i);
		for (off = 0; off <= 0xbc; off += 4)
			seq_printf(s, "  0x%03x: 0x%08x\n", off,
				   readl(base + off));
	}
	seq_printf(s, "lean: attached=%d dropped=%u outstanding=%u head=%u tail=%u\n",
		   data_race(READ_ONCE(x5_lean.attached)),
		   data_race(READ_ONCE(x5_lean.dropped)),
		   data_race(READ_ONCE(x5_lean.outstanding)),
		   data_race(READ_ONCE(x5_lean.head)),
		   data_race(READ_ONCE(x5_lean.tail)));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(x5_debugfs);

static int x5_events_show(struct seq_file *s, void *unused)
{
	struct x5_event *snap;
	int i;

	/* Snapshot the ring under ev_lock and print outside it: holding the
	 * lock across seq_printf stalls IRQ context for a long time, and the
	 * ring can be freed (x5_trace off) before the lock is taken. */
	snap = kvzalloc((size_t)X5_EV_DEPTH * sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	for (i = 0; i < X5_MAX_CORES; i++) {
		struct x5_core_state *st = &x5_cores[i];
		unsigned long fl;
		u32 n, j, count;

		if (!data_race(READ_ONCE(st->base)))
			continue;
		spin_lock_irqsave(&st->ev_lock, fl);
		if (!st->events) {
			spin_unlock_irqrestore(&st->ev_lock, fl);
			seq_printf(s, "core %d tracing off\n", i);
			continue;
		}
		n = min(st->ev_count, (u32)X5_EV_DEPTH);
		count = st->ev_count;
		for (j = 0; j < n; j++) {
			u32 idx = (st->ev_head + X5_EV_DEPTH - n + j) %
				  X5_EV_DEPTH;

			snap[j] = st->events[idx];
		}
		spin_unlock_irqrestore(&st->ev_lock, fl);
		seq_printf(s, "core %d events %u\n", i, count);
		for (j = 0; j < n; j++) {
			const struct x5_event *ev = &snap[j];

			seq_printf(s, "%llu %u id=%x st=%x v=%x,%x,%x,%x,%x,%x,%x,%x\n",
				   ev->ts, ev->type, ev->id, ev->status,
				   ev->v[0], ev->v[1], ev->v[2], ev->v[3],
				   ev->v[4], ev->v[5], ev->v[6], ev->v[7]);
		}
	}
	kvfree(snap);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(x5_events);

static bpu_hw_io_t x5_hw_io = {
	.version	= BPU_HW_IO_VERSION,
	.prio_num	= X5_PRIO_NUM,
	.prio_offset	= X5_PRIO_OFFSET,
	.task_version	= 0,
	.task_size	= X5_TASK_SIZE,
	.task_capacity	= X5_TASK_CAPACITY,
	.task_id_max	= X5_TASK_ID_MAX,
	.arch		= ARCH_BAYES,
	.ops = {
		.enable		= x5_hw_enable,
		.disable	= x5_hw_disable,
		/*
		 * Leave reset NULL: bpu_core_reset() only wraps ops.reset in
		 * hw_io_spin_lock (with IRQs off), where the vendor reset's
		 * clock/PM calls sleep and wedge the SoC.  With reset NULL the
		 * framework's own fallback runs disable + enable + reset_control
		 * in process context under core->mutex_lock.
		 */
		.reset		= NULL,
		.set_clk	= NULL,
		.set_volt	= NULL,
		.write_fc	= x5_write_fc,
		.read_fc	= x5_read_fc,
		.cmd		= x5_cmd,
		.debug		= NULL,
	},
};

static int __init bpu_hw_io_x5_init(void)
{
	int ret;

	/* The framework matches this version against the core's probe value. */
	x5_hw_io.version = BPU_HW_IO_VERSION;
	for (int i = 0; i < X5_MAX_CORES; i++) {
		spin_lock_init(&x5_cores[i].book_lock);
		spin_lock_init(&x5_cores[i].ev_lock);
	}
	if (x5_trace) {
		ret = x5_events_on();
		if (ret) {
			pr_err("event ring allocation failed: %d\n", ret);
			return ret;
		}
	}
	WRITE_ONCE(x5_events_ready, true);
	x5_dbg_left = x5_dbg ? 5000 : 0;

	x5_debugfs = debugfs_create_dir("bpu_hw_io", NULL);
	if (IS_ERR_OR_NULL(x5_debugfs))
		x5_debugfs = NULL;
	else {
		debugfs_create_file("regs", 0444, x5_debugfs, NULL,
				    &x5_debugfs_fops);
		debugfs_create_file("events", 0444, x5_debugfs, NULL,
				    &x5_events_fops);
	}

	WRITE_ONCE(x5_lean.read_in_progress, false);
	init_waitqueue_head(&x5_lean.wq);
	x5_lean.misc.fops = &x5_lean_fops;
	pr_info("RDK X5 BPU hw-io (open) registering, version 0x%08x\n",
		x5_hw_io.version);
	ret = bpu_hw_io_register(&x5_hw_io);
	if (ret) {
		pr_err("BPU Core driver register HW IO failed\n");
		debugfs_remove_recursive(x5_debugfs);
		x5_debugfs = NULL;
		x5_events_off();
		WRITE_ONCE(x5_events_ready, false);
		return ret;
	}
	ret = misc_register(&x5_lean.misc);
	if (ret) {
		pr_err("BPU lean ring device register failed: %d\n", ret);
		bpu_hw_io_unregister(&x5_hw_io);
		debugfs_remove_recursive(x5_debugfs);
		x5_debugfs = NULL;
		x5_events_off();
		WRITE_ONCE(x5_events_ready, false);
		return ret;
	}
	return 0;
}

static void __exit bpu_hw_io_x5_exit(void)
{
	misc_deregister(&x5_lean.misc);
	x5_events_off();
	WRITE_ONCE(x5_events_ready, false);
	x5_hw_io.version = 0;
	bpu_hw_io_unregister(&x5_hw_io);
	debugfs_remove_recursive(x5_debugfs);
	x5_debugfs = NULL;
}

module_init(bpu_hw_io_x5_init);
module_exit(bpu_hw_io_x5_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RDK X5 BPU hardware I/O (open, replaces bpu_hw_io_x5.o_shipped)");
MODULE_AUTHOR("RDK X5 open BPU project");
MODULE_VERSION("0.1.10");
