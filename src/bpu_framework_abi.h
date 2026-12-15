/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ABI subset of the public RDK X5 BPU framework headers.
 *
 * These definitions mirror drivers/soc/hobot/bpu/bpu.h and
 * include/uapi/hobot/bpu.h from D-Robotics/x5-kernel (6.1.83, GPL-2.0).
 * They are reproduced here because the out-of-tree module is built against
 * the stock header-only package, which does not ship the driver's private
 * headers.  Layouts must stay byte-identical to the upstream ones; the
 * offsets are exercised by src/bpu_hw_io_x5.c.
 */
#ifndef BPU_FRAMEWORK_ABI_H
#define BPU_FRAMEWORK_ABI_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/device.h>
#include <linux/ktime.h>
#include <linux/atomic.h>
#include <linux/miscdevice.h>
#include <linux/timer.h>

#define BPU_HW_IO_VERSION	0xFFFF0001u
#define MAX_HW_FIFO_NUM		8
#define MAX_HW_FIFO_CAP		1024

/* Command ids passed to bpu_hw_ops_t.cmd (bpu_core.h). */
enum bpu_core_cmd {
	BUSY_STATE = 0,
	WORK_STATE,
	UPDATE_STATE,
	TYPE_STATE,
	TERMINATE_RUN,
	STATUS_CMD_MAX,
};

typedef enum bpu_arch_t {
	ARCH_UNKNOWN = 0,
	ARCH_BERNOULLI,
	ARCH_BAYES,
	ARCH_B30,
	ARCH_MAX,
} bpu_arch_t;

struct user_bpu_fc {
	uint32_t id;
	uint32_t slice_num;
	uint32_t length;
	uint64_t core_mask;
	uint64_t run_c_mask;
	uint32_t g_id;
	uint32_t priority;
	int32_t status;
	uint64_t process_time;
};

/*
 * Kernel-side task.  Offsets used by the hw-io layer (verified against the
 * upstream build): info @0x00, hw_id @0x38, fc_data @0x40, g_id @0x48,
 * user_id @0x50, user @0x58, index @0x60, bind @0x64.
 */
struct bpu_fc {
	struct user_bpu_fc info;
	uint32_t hw_id;
	void *fc_data;
	uint32_t g_id;
	uint64_t user_id;
	void **user;
	uint32_t index;
	bool bind;
	ktime_t start_point;
	ktime_t end_point;
};

typedef struct bpu_core_hw_inst_t {
	uint32_t hw_io_ver;
	int32_t index;
	void *host;
	/*
	 * The framework ioremaps the core's register window into `base`, so it is
	 * annotated __iomem here: sparse can then refuse any access that is not a
	 * readl/writel-style accessor. Upstream leaves both fields plain; the
	 * annotation is a compile-time address space only, the layout is unchanged
	 * (the offsets below are still asserted against the vendor header).
	 * `task_base` is dma_alloc_coherent memory, not device memory, so it stays
	 * a plain pointer on purpose.
	 */
	void __iomem *base;
	void *task_base[MAX_HW_FIFO_NUM];
	uint64_t task_phy_base[MAX_HW_FIFO_NUM];
	uint64_t task_map_base[MAX_HW_FIFO_NUM];
	uint32_t task_range_size;
	int32_t task_buf_limit;
	int32_t hw_prio_en;
	uint32_t burst_len;
	uint64_t reserved[8];
} bpu_core_hw_inst_t;

typedef struct bpu_hw_ops_t {
	int32_t (*enable)(bpu_core_hw_inst_t *);
	int32_t (*disable)(bpu_core_hw_inst_t *);
	int32_t (*reset)(bpu_core_hw_inst_t *);
	int32_t (*set_clk)(const bpu_core_hw_inst_t *, uint64_t);
	int32_t (*set_volt)(const bpu_core_hw_inst_t *, int32_t);
	int32_t (*write_fc)(const bpu_core_hw_inst_t *, struct bpu_fc *, uint32_t);
	int32_t (*read_fc)(const bpu_core_hw_inst_t *, uint32_t *, uint32_t *);
	int32_t (*cmd)(const bpu_core_hw_inst_t *, uint32_t);
	int32_t (*debug)(const bpu_core_hw_inst_t *, int32_t);
} bpu_hw_ops_t;

typedef struct bpu_hw_io_t {
	uint32_t version;
	uint16_t prio_num;
	uint16_t prio_offset;
	uint32_t task_version;
	uint32_t task_size;
	uint32_t task_capacity;
	uint32_t task_id_max;
	bpu_arch_t arch;
	/*
	 * The upstream bpu_hw_feat_t union is empty for every architecture
	 * this driver supports (bernoulli/bayes/b30), so it occupies zero
	 * bytes and is omitted here; ops starts at 0x20 exactly as upstream.
	 */
	bpu_hw_ops_t ops;
} bpu_hw_io_t;

struct bpu_core;

/*
 * Extended callbacks registered by another module through
 * bpu_extra_ops_register() (upstream bpu.h).  The vendor hw-io object invokes
 * them through core->host->extra_ops; note that the vendor calls init/post_init
 * from its reset path with hw_io_spin_lock held, so callbacks must be
 * atomic-safe.
 */
struct bpu_extra_ops {
	int32_t (*init)(const struct bpu_core *core);
	int32_t (*post_init)(const struct bpu_core *core);
	int32_t (*report)(const struct bpu_core *core, uint32_t info,
			  uint64_t data, uint32_t error);
	void (*deinit)(const struct bpu_core *core);
};

/* Prefix of struct bpu that the hw-io layer touches (extra_ops @0x80). */
struct bpu {
	struct miscdevice miscdev;
	atomic_t open_counter;
	struct timer_list sched_timer;
	struct bpu_extra_ops *extra_ops;
};

/* Prefix of struct bpu_core that the hw-io layer touches. */
struct bpu_core {
	struct list_head node;		/* 0x00 */
	struct device *dev;		/* 0x10 */
	struct bpu *host;		/* 0x18 */
	bpu_core_hw_inst_t inst;	/* 0x20 */
};

/* Symbols exported by the GPL framework modules. */
int32_t bpu_hw_io_register(bpu_hw_io_t *hw_io);
int32_t bpu_hw_io_unregister(bpu_hw_io_t *hw_io);
int32_t bpu_extra_ops_register(struct bpu_extra_ops *ops);
void bpu_extra_ops_unregister(const struct bpu_extra_ops *ops);
int32_t bpu_core_power_on(const struct bpu_core *core);
int32_t bpu_core_clk_on(const struct bpu_core *core);
int32_t bpu_core_clk_off(const struct bpu_core *core);
int32_t bpu_core_power_off_quirk(const struct bpu_core *core);
int32_t bpu_core_hw_io_resource_alloc(struct bpu_core *core);
void bpu_core_hw_io_resource_free(struct bpu_core *core);
void bpu_core_push_done_id(struct bpu_core *core, uint64_t id);
uint64_t bpu_core_pending_task_est_time(struct bpu_core *core);
uint64_t bpu_core_last_done_time(struct bpu_core *core);
uint64_t bpu_get_time_point(void);

/* ION IOMMU services used to map the task rings (signatures match the
 * framework's call sites; the implementations live in the vendor ION
 * module and are exported for GPL users). */
int32_t ion_iommu_map_ion_phys(struct device *dev, uint64_t phy_addr,
			       uint64_t size, uint64_t *map_addr,
			       uint32_t flags);
int32_t ion_iommu_unmap_ion_phys(struct device *dev, uint64_t map_addr,
				 uint64_t size);
int32_t ion_iommu_save_mapping(struct device *dev);
int32_t ion_iommu_restore_mapping(struct device *dev);

#endif /* BPU_FRAMEWORK_ABI_H */
