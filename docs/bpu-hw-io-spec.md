# RDK X5 BPU hardware-I/O specification

Recovered from the public GPL framework sources and from a read-only
disassembly of the proprietary `bpu_hw_io_x5.o_shipped`
(SHA-256 `b990bdd8…ace25`). Register names are descriptive; the silicon
documentation is not public. The open module (`src/bpu_hw_io_x5.c`)
implements this specification; deviations are listed at the end.

## 1. Framework structures (offsets verified against the vendor build)

`bpu_core_hw_inst_t`:

| off | field |
|---|---|
| 0x00 | `hw_io_ver` (u32) |
| 0x04 | `index` (s32) |
| 0x08 | `host` (`struct bpu_core *`) |
| 0x10 | `base` (register window) |
| 0x18 | `task_base[0]` … `task_base[7]` at 0x18+8i |
| 0x58 | `task_phy_base[0]` … at 0x58+8i |
| 0x98 | `task_map_base[0]` … at 0x98+8i |
| 0xd8 | `task_range_size` |
| 0xdc | `task_buf_limit` |
| 0xe0 | `hw_prio_en` |
| 0xe4 | `burst_len` |
| 0xe8 | `reserved[0]` … `reserved[7]` at 0xe8+8i |

`reserved[3]` is a `struct semaphore *` created by
`bpu_core_hw_io_resource_alloc` (bayes only) and posted by the hw-io DMA-clear
path. `reserved[4]` bit 0 = PAC mode, bit 1 = shared-semaphore path; both are
zero on RDK X5.

`struct bpu_fc` (kernel side):

| off | field |
|---|---|
| 0x00 | `struct user_bpu_fc info` (56 bytes) |
| 0x38 | `hw_id` |
| 0x40 | `fc_data` (raw task bytes) |
| 0x48 | `g_id` |
| 0x50 | `user_id` |
| 0x58 | `user` |
| 0x60 | `index` |
| 0x64 | `bind` |

`struct user_bpu_fc`: id 0, slice_num 4, length 8, core_mask 16,
run_c_mask 24, g_id 32, priority 36, status 40, process_time 48; size 56.

`bpu_hw_io_t` (`.data` of the vendor object, 104 bytes):

| off | value |
|---|---|
| 0x00 | version, written at init as `0xffff0001` |
| 0x04 | prio_num = 2 (u16) |
| 0x06 | prio_offset = 15 (u16) |
| 0x08 | task_version = 0 |
| 0x0c | task_size = 64 |
| 0x10 | task_capacity = 1024 |
| 0x14 | task_id_max = 0x7fff |
| 0x18 | arch = 2 (`ARCH_BAYES`) |
| 0x20 | ops: enable, disable, reset, set_clk=NULL, set_volt=NULL, write_fc, read_fc, cmd, debug=NULL |

The feature union is empty for all supported architectures and consumes zero
bytes, hence `ops` at 0x20.

## 2. Register window (64 KiB at 0x3a000000)

| off | access | meaning |
|---|---|---|
| 0x28 | W | task control, written 0 during init |
| 0x2c | W | kick/abort: write 1 to terminate a run |
| 0x30 | W | run control: 0 normal, 1 latch done id, 5 stop |
| 0x38 | RC/W1C | done status: bit0 done, bit1 DMA clear, bit2 error |
| 0x40 | R | completed hardware task id |
| 0x48 | R | per-priority pending counters (latched while 0x30=1) |
| 0x50 | W | written 1 during init |
| 0x54, 0x58 | W | written 0 during init |
| 0x80 | W | ring 0 base (low 32 bits of IOVA) |
| 0x84 | R | ring 0 consumer index: bit10 wrap, bits9:0 index |
| 0x88 | R/W | ring 0 producer index; writing it queues tasks |
| 0x8c | R/W | ring 0 capacity-1 (read-modify-write, OR in `0x3ff`) |
| 0x90 | W | ring 1 base |
| 0x94 | R | ring 1 consumer index |
| 0x98 | R/W | ring 1 producer index |
| 0x9c | R/W | ring 1 capacity-1 |
| 0xa0 | R | error address for the failed task |
| 0xa8 | R | activity: non-zero while executing |
| 0xb4 | R | heartbeat, advances with progress |

Writes to 0x8c/0x9c are read-modify-write: `val | 0x3ff`. With capacity 1024
the low 10 bits become 1023, i.e. `capacity - 1`.

### Ring ownership inversion

The two rings do not use the task array index one would expect:

| hardware ring | producer/consumer | base reg | task_base / map_base |
|---|---|---|---|
| 0 | 0x88 / 0x84, ctrl 0x8c | 0x80 | index 1 |
| 1 | 0x98 / 0x94, ctrl 0x9c | 0x90 | index 0 |

Ring selection follows the vendor object and depends on `hw_prio_en`:
with `hw_prio_en=0` **all** priorities use ring 0 (task array index 1);
with `hw_prio_en=1` priority 0 uses ring 1 (array index 0) and priority 1
uses ring 0 (array index 1). This inversion is reproduced in `x5_write_fc`.

### Free-space arithmetic

With `prod` = producer register, `cons` = consumer register,
`start = prod & 0x3ff`, `cap = (ctrl & 0x3ff) + 1`:

```
free = (cons & 0x3ff) - start
if ((cons ^ prod) & 0x400) == 0:
        free += cap
```

This is the standard ring distance: when the wrap bits agree the consumer is
numerically at or behind the producer modulo `cap`.

## 3. Operations

### init (`bpu_core_hw_init`)

1. `burst_len = 4` if zero.
2. `safe_reg_write(0x28, 0)`, `(0x30, 0)`, `(0x50, 1)`, `(0x54, 0)`,
   `(0x58, 0)`.
3. `writel(0, 0x30)`; `0x8c |= 0x3ff`; `0x9c |= 0x3ff`.
4. Map `task_phy_base[1]` → `task_map_base[1]` and
   `task_phy_base[0]` → `task_map_base[0]` through
   `ion_iommu_map_ion_phys(dev, phy, task_range_size + PAGE_SIZE, &map, 0)`
   when the map base is still zero.
5. `writel(low32(task_map_base[1]), 0x80)`;
   `writel(low32(task_map_base[0]), 0x90)`.
6. PAC branch (reserved[4] bit 0) substitutes `bpu_pac_fifo_phyaddr()` and
   maps the PAC heap; not present on X5.

### enable

`bpu_core_power_on(core)`; if `task_base[0]` is NULL call
`bpu_core_hw_io_resource_alloc(core)`; `bpu_core_clk_off`;
`bpu_core_clk_on`; init. Power/clock errors are logged but init still runs;
the return value of init is the operation result.

### disable

1. If `task_base[0]` is NULL: log "bpu core not enable" and return 0.
2. Unmap `task_map_base[0]` and `[1]` (size `task_range_size + PAGE_SIZE`).
3. `writel(5, 0x30)`; `safe_reg_write(0x2c, 1)`.
4. Wait up to 100 ms for the DMA-clear semaphore: loop
   `down_trylock(reserved[3])`; if `0x38` bit1 is set, W1C it and stop;
   otherwise check the deadline. (The vendor uses `0x5f5e100` ns = 100 ms,
   not 10 ms.)
5. `bpu_core_clk_off`, `bpu_core_hw_io_resource_free`,
   `bpu_core_power_off_quirk`.

### reset

The vendor object stops as in disable, then calls `ion_iommu_save_mapping`,
clock off, power off quirk, power on, clock on,
`ion_iommu_restore_mapping`, then init.

That sequence is **unsafe on this kernel**: `bpu_core_reset()` invokes
`ops.reset` while holding `core->hw_io_spin_lock` with IRQs disabled, and
`bpu_core_power_on/off_quirk` call `pm_runtime_get_sync` /
`pm_runtime_put_sync_suspend`, which sleep.  Running the vendor sequence
(measured on hardware) hard-wedges the SoC: console dead, SysRq/BREAK and
DTR/RTS cannot recover it, physical power cycle required.

The open module therefore leaves `.ops.reset = NULL`.  `bpu_core_reset()`
then takes its own fallback path after dropping `hw_io_spin_lock`: it calls
`bpu_core_disable()` and `bpu_core_enable()` under `core->mutex_lock` (a full
process-context power/clock/ring cycle) and finally toggles the core reset
line (`reset_control_assert`/`deassert`).  On RDK X5 that reset toggle runs
*after* enable and clears every register enable programmed.  `x5_write_fc`
and the lean submit path detect the unprogrammed ring-control register
(`RING0_CTRL`/`RING1_CTRL` low bits are not `0x3ff`) and re-run the
atomic-safe register programming (`x5_hw_program_regs`, no sleeps; rings are
still mapped) before their next submission.  Later submissions therefore
work on the same open fd; resetting while other processes have in-flight
tasks still drops those tasks (the framework clears its queues and resets
the core).

### write_fc(inst, fc, offpos)

1. `n = slice_num - offpos`; reject `slice_num <= offpos`.
2. Select the ring from `fc->info.priority` and `hw_prio_en`, exactly as the
   inversion table above says: with `hw_prio_en=0` every priority goes to ring 0
   (task array index 1); with `hw_prio_en=1` priority 0 goes to ring 1 (array 0)
   and priority 1 to ring 0 (array 1).
3. If `fc->hw_id != 0`, store it in the last slice's word 2
   (`fc_data + (slice_num-1)*64 + 8`). The vendor does this before copying.
4. Compute free space (above) and `nwrite = min(n, free)`; copy that many
   64-byte slices with wrap; advance the producer register preserving the
   wrap bit and upper bits.
5. Return the number of slices written. The framework expects
   `nwrite == slice_num - offpos` for the task to be recorded, otherwise it
   propagates the partial count.

`task_buf_limit` (software priority throttle) is non-zero only after
`BPU_SET_LIMIT`; the vendor clamps the ring distance to it. The open module
implements the simple form (see deviations).

### read_fc(inst, &hw_id, &err)

```
status = readl(0x38); writel(status, 0x38)     # W1C
writel(1, 0x30)
id = readl(0x40)
writel(0, 0x30)
if (status & 0x2 && reserved[3]) up(reserved[3])
if (status & 0x4) log error
if (id == 0) return 0
*hw_id = id; *err = readl(0xa0); return 1
```

Called from hard IRQ context; must not sleep. Returning `<= 0` means "no
completion"; the framework then only kicks its priority scheduler.

### cmd(inst, kind)

The vendor object reads ring consumer 0x84/0x94, heartbeat 0xb4 and activity
0xa8 (plus unused reads of 0x88/0x98), and keeps per-core progress snapshots
with a 1 s staleness window (`last_update_point`):

| kind | vendor result |
|---|---|
| BUSY_STATE (0) | activity value (0xa8) |
| WORK_STATE (1) | `consumer0 + 1` while progress is observed; when stale and idle, compares `(now - last_done_time) / 1000` with `estimated_pending_task * 6` and returns 1 if elapsed is below that bound (else 0) |
| UPDATE_STATE (2) | 0 |
| TYPE_STATE (3) | 4 verbatim (`CORE_TYPE_ANY`) |
| TERMINATE_RUN (4) | write 1 to 0x2c, 0 |

The open module reads only 0x84, 0x94, 0xb4 and 0xa8 and compares them with
the previous call; it has no 1 s staleness window:

| kind | open module result |
|---|---|
| BUSY_STATE (0) | `(changed || active) ? 1 : 0` |
| WORK_STATE (1) | 1 (idle core is healthy; returning 0 made the framework health timer reset an idle core ~1.5 s after the first idle moment) |
| UPDATE_STATE (2) | `(changed || active) ? 1 : 0` (deliberately 1 while work is in flight so the framework's enable wait sees it) |
| TYPE_STATE (3) | 4 verbatim (`CORE_TYPE_ANY`) |
| TERMINATE_RUN (4) | write 1 to 0x2c, 0 |

## 4. Deviations of the open implementation

1. PAC mode and the shared-semaphore path are not implemented; the module
   logs once if `reserved[4]` bit 0 is set. Both are zero on RDK X5.
2. `reset` is delegated to the framework's own fallback (disable + enable +
   reset line toggle) by leaving `ops.reset` NULL, rather than reproducing
   the vendor's `ops.reset` sequence under `hw_io_spin_lock` where it sleeps
   and wedges the SoC. Since the framework's reset-line toggle clears the
   enable registers, the driver lazily reprograms them on the next submission
   (see §3 reset). In-flight tasks of other users are dropped by the reset;
   later submissions work without close/reopen.
3. `task_buf_limit` on the normal path (`fc->bind == 0`) clamps free space to
   `limit - pending`. The vendor's `fc->bind != 0` and hardware-priority paths
   branch differently: with `bind` set the limit clamp is bypassed and
   `0x7fff` is written into word 2 of the last used slice when that word is
   zero (disassembly: `bpu_core_hw_write_task` around 0x7f8-0x810 and
   0x8dc-0x8f0). The open module ignores `fc->bind` and always applies the
   simple clamp; the `0x7fff` sentinel writes are not reproduced.
4. Hardware-id/completion bookkeeping is not omitted. For `hw_prio_en=1` the
   module mirrors the vendor `task_id_record[2][2]` / `task_id_nb_record[2][2]`
   update and read logic in `x5_hw1_book()` (including the lost-id push via
   `bpu_core_push_done_id()`). For `hw_prio_en=0` it adds its own per-priority
   pending-id FIFO (`book_ids`, 1024 entries per priority) to attribute
   id-less error completions and retire normal completions; the vendor read
   path only uses its record/nb logic in the `hw_prio_en` branch, so this is
   an extra mechanism in the open module, not an omitted vendor feature.
5. `extra_ops` callbacks are invoked like the vendor object: `init` and
   `post_init` during `x5_hw_init` (enable and the reset fallback's enable),
   `deinit` early in disable (including the reset fallback's disable), and
   `report` on the error path with `info = 0`, `data = (info0 << 32) | info1`
   from registers 0x5c/0x60, and `error = 2`. Callbacks are skipped when
   `reserved[4]` bit 1 is set (zero on X5), matching the vendor. `post_init`
   is followed by the vendor's one-completion drain and RUN_CTRL clear.
   Caveat: the framework reset fallback runs the reset-line toggle after
   enable, so register writes made by `init`/`post_init` during enable are
   cleared by that toggle; the lazy register restore after reset only
   reprograms the hw-io registers and does not call the callbacks a second
   time. No module in the stock RDK X5 `/lib/modules` tree other than
   `bpu_framework` references `bpu_extra_ops_register`.
6. `cmd` return values differ (see §3): the vendor returns activity for
   BUSY_STATE, `consumer0 + 1` or the pending-estimate health result for
   WORK_STATE, and 0 for UPDATE_STATE; the open module returns
   `changed || active` for BUSY_STATE and UPDATE_STATE and always 1 for
   WORK_STATE.
7. Priority handling: ring selection matches the vendor (`hw_prio_en=0` maps
   every priority to ring 0; `hw_prio_en=1` maps priority 0 to ring 1 and
   priority 1 to ring 0). The vendor updates `task_id_record` /
   `task_id_nb_record` on write and uses them in the `hw_prio_en=1` read path,
   which `x5_hw1_book()` mirrors. The early lost-id push uses the epoch
   condition instead of the vendor `active==0` branch because that branch
   races a queued task completing microseconds later. Book state is cleared on
   enable and again when the framework reset fallback's lazy register restore
   runs.
8. `enable` returns early on a `bpu_core_power_on` or `bpu_core_clk_on` error
   (logged); the vendor logs those errors and still continues into init,
   returning init's result. A `bpu_core_clk_off` error is logged and continued
   in both; a task-ring allocation failure returns `-ENOMEM` after power-on in
   both (without power-off cleanup in either). The normal enable path matches
   the vendor sequence.

## 5. Safety notes

- Every register write that must stick uses the double-read safe write.
  Reading the window while the BPU power domain is off returns stale/zero
  data; the safe write is what caught that in the vendor object.
- The abort path has a 100 ms bound. Never extend it without measuring:
  `ops.reset`, if implemented, runs under `hw_io_spin_lock` with IRQs disabled
  (so it must not sleep); the open module leaves it NULL and relies on the
  framework's process-context fallback. `ops.disable` runs in process context
  under `core->mutex_lock` with the core IRQ already disabled. On RDK X5
  `CONFIG_DROBOT_LITE_MMU=y` makes `ion_iommu_unmap_ion_phys()` a no-op;
  `ion_iommu_map_ion_phys()` (called by enable) can sleep.
- `read_fc` runs in hard IRQ context. No sleeps, no allocations.
- `debugfs: /sys/kernel/debug/bpu_hw_io/regs` dumps the last-seen register
  window per core after the module has touched it.
