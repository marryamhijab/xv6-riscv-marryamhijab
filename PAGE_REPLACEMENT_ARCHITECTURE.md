# Page Replacement Architecture

## 1. Architecture Overview

This design adds actual kernel-level FIFO and LRU page replacement to the
audited xv6-RISC-V repository. It does not use a user-space simulator.

The design is deliberately restricted to ordinary user data pages:

- lazy heap pages,
- writable and readable data pages allocated below `p->sz`,
- eligible stack pages,
- copied fork data pages.

The initial implementation must not evict:

- kernel text or data,
- kernel page tables,
- trapframes,
- the trampoline,
- kernel stacks,
- UART, PLIC, or virtio MMIO mappings,
- page-table intermediate nodes,
- executable ELF text segments,
- filesystem buffer-cache pages.

Executable text is not eligible until ELF backing and text restoration are
implemented. Stack guard and `TRAMPOLINE`/`TRAPFRAME` mappings are also
excluded.

The implementation has four main parts:

1. A dedicated raw swap region outside the file-system block range.
2. A fixed-size global physical-frame and process-page metadata system.
3. FIFO/LRU victim selection and PTE state transitions.
4. Page-fault restoration and process lifecycle cleanup.

The existing System Statistics and Scheduling modules remain separate. Page
replacement counters, swap counters, FIFO/LRU metadata, and scheduling metrics
must not reuse or overwrite Module 1 or Module 2 counters.

## 2. Swap Storage Design

### 2.1 Selected architecture

Use a reserved tail region of the raw disk image, outside the xv6 file-system
size. This is safer than placing swap slots in the normal bitmap or reserving
a range below `FSSIZE`.

The constants will be:

- `FSSIZE = 2000`: unchanged file-system block count.
- `SWAP_PAGES = 2048`: 2048 4 KiB pages.
- `SWAP_BLOCKS_PER_PAGE = PGSIZE / BSIZE = 4`.
- `SWAP_BLOCKS = 8192`.
- `SWAP_START = FSSIZE`.
- `DISK_SIZE = FSSIZE + SWAP_BLOCKS = 10192`.

The raw layout is:

```text
disk block 0                 boot area
disk blocks 1..1999          existing xv6 filesystem
disk blocks 2000..10191      reserved swap area
```

The `superblock.size` remains `FSSIZE`. Existing `balloc()` and `bfree()` only
iterate blocks in `sb.size`, so they cannot allocate the tail swap region.
`BBLOCK()` and `log_write()` continue to operate only in the existing file-
system region.

This requires the following disk-layout changes:

- `mkfs/mkfs.c` must write/truncate the image to `DISK_SIZE * BSIZE`
  instead of relying on `FSSIZE` as the complete disk length.
- `kernel/param.h` or a shared `kernel/page.h` must define the swap constants.
- `Makefile` does not need a second disk image or a second virtio device.
- The QEMU drive remains one raw disk image.

The tail must be zeroed during `mkfs` construction or initialization. The swap
allocator may rebuild all-slot-free state at boot because swap contents belong
to processes that do not survive reboot.

No swap page may overlap block 0, block 1, the log, inode blocks, bitmap
blocks, or any existing filesystem data block.

### 2.2 Swap slot allocation

A swap slot represents four consecutive 1024-byte disk blocks:

```text
slot s:
  SWAP_START + s * 4 + 0
  SWAP_START + s * 4 + 1
  SWAP_START + s * 4 + 2
  SWAP_START + s * 4 + 3
```

Use a fixed slot bitmap and a free-slot count:

```c
struct swap_allocator {
  struct spinlock lock;
  uint used[SWAP_PAGES / 64];
  int free_slots;
  int initialized;
};
```

The spinlock protects bitmap updates and free-slot count only. It must not be
held while waiting for virtio completion.

`swap_alloc()` returns the lowest available slot and marks it used. It returns
-1 when the bitmap has no free slot.

`swap_free(slot)` verifies that the slot is allocated, clears the bitmap bit,
and increments `free_slots`. It must never accept a slot outside the range
`0 <= slot < SWAP_PAGES`.

### 2.3 Page read and write operations

Add one direct swap I/O layer separate from the filesystem buffer cache:

```c
int swap_write_page(int slot, void *pa);
int swap_read_page(int slot, void *pa);
```

Both functions:

- validate the slot range,
- copy four 1024-byte chunks of the 4096-byte physical page,
- issue four raw disk-block operations,
- wait for each operation using the existing virtio sleep mechanism,
- return 0 on success or -1 on any disk error.

The implementation must not call `bwrite()`, `bread()`, or `bget()` for swap
pages. Swap operations must not enter the filesystem log or bitmap.

A swap write must occur before the victim PTE is invalidated and before its
frame is returned to `kalloc()`. A swap read must finish before the faulted
PTE is marked resident.

### 2.4 I/O error handling

The existing `virtio_disk_rw()` panics on a nonzero VirtIO status. Swap code
must not silently share that behavior.

The implementation card must add an error return or completion status to the
raw disk interface. The acceptable design is:

- a block operation sets a buffer-local completion status,
- `virtio_disk_rw()` returns -1 instead of panicking for swap operations,
- filesystem callers keep their existing crash-on-corruption behavior if
  appropriate,
- swap calls propagate -1 to the replacement state machine.

No status field may be reused after a completed operation.

On write failure:

1. release no process frame,
2. keep the victim PTE valid,
3. release the newly reserved swap slot,
4. restore victim access permissions,
5. return the victim to `RESIDENT`.

On read failure:

1. keep the process page in `SWAPPED`,
2. return the allocated frame to `kalloc()` if one was acquired,
3. mark the fault retryable or kill the process with a clear kernel error.
4. never map the PTE to an uninitialized frame.

The implementation card may kill the faulting process for a swap I/O fault
after all metadata and frames are consistent. Silently continuing with zero
data is prohibited.

### 2.5 Swap exhaustion

If `swap_alloc()` returns -1 during eviction:

- keep the victim resident,
- do not invalidate or free the PTE,
- do not start a disk write,
- report the page-replacement operation as unavailable.

For a process fault, clean pages may continue to evict without swap storage
and be restored as zero. Dirtied pages require a swap slot. If no resident
victim can be evicted safely and no clean frame exists, kill the faulting
process rather than deadlocking or corrupting PTE state.

Swap exhaustion must be separate from physical-memory exhaustion.

### 2.6 Initialization

On hart 0, after `virtio_disk_init()` and before `userinit()`:

1. initialize the swap allocator lock,
2. mark every slot free,
3. initialize global page metadata and policy sequence counters,
4. initialize FIFO/LRU lists,
5. verify that `SWAP_START + SWAP_BLOCKS <=` raw disk size.

No filesystem block-cache initialization is required for swap.

The implemented infrastructure also registers swap initialization after
`virtio_disk_init()` and before `userinit()` in `kernel/main.c`. The raw image
is expanded by `mkfs/mkfs.c` while `kernel/fs.c` continues to use
`superblock.size == FSSIZE`; normal filesystem allocation therefore stops at
the existing data region and cannot enter the reserved tail.

## 3. Page Metadata

### 3.1 Data structures

Add a new kernel header, `kernel/page.h`, and implementation,
`kernel/page.c`. `vm.c`, `proc.c`, `trap.c`, `exec.c`, and `defs.h` call it.

Suggested structures:

```c
enum page_state {
  PAGE_FREE,
  PAGE_RESIDENT,
  PAGE_EVICTING,
  PAGE_SWAPPED,
  PAGE_LOADING,
};

struct replacement_page {
  int pid;
  uint64 va;
  uint64 pa;
  uint64 arrival_sequence;
  uint64 last_use_sequence;
  enum page_state state;
  int dirty;
  int swap_slot;
  int eligible;
  int original_permissions;
  struct replacement_page *fifo_prev;
  struct replacement_page *fifo_next;
  struct replacement_page *lru_prev;
  struct replacement_page *lru_next;
};

struct replacement_metadata {
  struct spinlock lock;
  struct replacement_page *fifo_head;
  struct replacement_page *fifo_tail;
  struct replacement_page *lru_head;
  struct replacement_page *lru_tail;
  uint64 arrival_sequence;
  uint64 access_sequence;
  int resident_count;
};
```

This is a global owner list rather than a copy of frame data. One record
represents one process virtual page. A resident record owns a frame address;
a swapped record owns a swap slot. It must never own both at once as active
storage.

The implementation should use a fixed metadata pool sized to fit both resident
and swapped pages, for example:

```c
#define REPLACEMENT_MAX_PAGES (NPROC * 512)
#define REPLACEMENT_MAX_RESIDENT 4096
```

The exact resident capacity must be smaller than or equal to available
physical pages and must reserve frames for kernel operation. The implementation
card must establish the exact pool based on build-time RAM and process limits;
it must not assume all physical frames are eligible for eviction.

Metadata allocation is kernel memory. A fixed pool avoids metadata allocation
inside `kalloc()` and prevents recursive page replacement.

Each record must be allocated only while `replacement_lock` is held. Release
sets all fields to zero or canonical `PAGE_FREE` values.

### 3.2 Fields to retain

Retained fields and meanings:

- `pid`: process owner.
- `va`: process virtual address, rounded to 4096 bytes.
- `pa`: resident physical frame; zero while swapped.
- `arrival_sequence`: monotonically increasing FIFO insertion value.
- `last_use_sequence`: LRU software access sequence.
- `state`: one of `PAGE_FREE`, `PAGE_RESIDENT`, `PAGE_EVICTING`,
  `PAGE_SWAPPED`, or `PAGE_LOADING`.
- `dirty`: store/access writeback requirement.
- `swap_slot`: valid only in `PAGE_SWAPPED`, or reserved during eviction.
- `eligible`: false for text, guard, kernel, trapframe, and trampoline pages.
- `original_permissions`: R/W/X subset used when restoring PTEs.

The following are not stored:

- process page size or full address range, available from `p->sz`,
- PTE validity, which is read from the PTE at fault time,
- disk block number, which is derived from swap slot,
- physical page free count, already in `kmem`,
- CPU ownership, derived from process scheduling state.

### 3.3 Frame tracking

Resident replacement records plus `kalloc()` define ownership of eligible
frames. A frame is replaceable only if:

1. its `PTE_V` is set,
2. its PTE belongs to a user page table,
3. `PTE_U` is set in the normal resident state,
4. the corresponding virtual address is below `p->sz`,
5. the page is not guard/trapframe/trampoline,
6. the metadata record is `PAGE_RESIDENT`,
7. `eligible == 1`.

No physical address may appear in two records.

## 4. Page States and Transitions

### 4.1 State definitions

`FREE`

- no PTE mapping,
- no active physical frame,
- no allocated swap slot,
- no FIFO/LRU list membership.

`RESIDENT`

- PTE maps to a valid physical frame,
- metadata owns the frame,
- frame must not appear in a victim list as evicting,
- page may be clean or dirty.

`EVICTING`

- victim reservation has started,
- PTE remains valid until disk write completes,
- no other policy may select it as a victim,
- frame remains owned by metadata,
- FIFO/LRU removal starts only after successful eviction.

`SWAPPED`

- PTE is invalid,
- physical frame has been returned to `kalloc()`,
- clean pages have `swap_slot == -1`,
- dirty pages own exactly one valid swap slot,
- page waits for the next fault.

`LOADING`

- fault has found a swapped record,
- a frame has been reserved or is waiting for eviction,
- PTE is invalid until read completion,
- a repeated fault for the same page cannot start a second read.

### 4.2 Transition rules

```text
FREE -> RESIDENT
  lazy allocation or eager allocation;
  requires replacement_lock and kalloc success.

RESIDENT -> EVICTING
  selected victim;
  requires replacement_lock.

EVICTING -> SWAPPED
  dirty write succeeds or clean page needs no write;
  requires replacement_lock, PTE invalidation, sfence, kfree.

EVICTING -> RESIDENT
  swap-write failure or abort;
  requires replacement_lock and PTE unchanged/restored.

SWAPPED -> LOADING
  a valid fault selects the page;
  requires replacement_lock and a frame reservation.

LOADING -> RESIDENT
  disk read succeeds;
  requires replacement_lock, PTE map, sfence.

LOADING -> SWAPPED
  disk read fails;
  frame returned if one was acquired.

RESIDENT -> FREE
  sbrk shrink, exec, or exit;
  requires PTE invalidation, sfence, kfree.

SWAPPED -> FREE
  sbrk shrink, exec, or exit;
  requires swap slot release.

LOADING -> FREE
  process exit/exec abort while no PTE remains;
  requires delayed frame cleanup after disk completion.
```

The implementation must atomically choose the page state and PTE transition
under `replacement_lock`. Disk I/O is always outside `replacement_lock`.

## 5. FIFO Architecture

### 5.1 Arrival tracking

Each eligible page receives `arrival_sequence` when it enters `RESIDENT`:

1. lazy allocation,
2. eager `uvmalloc()` mapping,
3. fork resident-page copy,
4. successful swapped-page restoration.

For restored pages, the arrival sequence is reset only after the reload
succeeds. While swapped, FIFO considers it not resident and therefore not
eligible for FIFO selection.

The sequence counter is monotonic under `replacement_lock`. Impossible wrap
will panic or halt policy expansion before accepting another resident page.

### 5.2 FIFO selection

FIFO uses the global resident FIFO list:

- `fifo_head` is the oldest eligible resident page.
- `fifo_tail` is the newest.
- each page is removed and reinserted only on first resident insertion.
- access does not change FIFO order.

Victim selection returns the head unless it is `EVICTING`, ineligible, or in
the middle of process cleanup.

The victim search skips ineligible records. No PTE table scan is required.

### 5.3 Eviction

FIFO eviction:

1. acquire `replacement_lock`,
2. select a `RESIDENT` head,
3. verify its PTE and owner process,
4. set `PAGE_EVICTING`,
5. remove it from policy victim consideration,
6. release `replacement_lock`,
7. if dirty, allocate and write a swap slot,
8. reacquire `replacement_lock`,
9. invalidate the PTE,
10. flush the PTE locally and through multicore invalidation,
11. set `PAGE_SWAPPED` or `PAGE_FREE` behavior,
12. free the frame,
13. remove the record from FIFO.

If dirty write fails, return to `RESIDENT` without removing the FIFO entry and
do not free the frame.

### 5.4 Metadata update

On restoration, a FIFO page becomes new and is appended at the tail. Its
arrival sequence is reset. This follows page arrival, not original virtual-
address lifetime.

## 6. LRU Architecture

### 6.1 Access tracking

The existing PTE definitions do not implement hardware Access or Dirty bits.
The repository also has no PTE A/D macros or PTE scan facility.

LRU will use software reference tracking based on PTE faults:

1. At resident registration, set `PTE_U` and the original `PTE_W` permission.
2. At the beginning of an LRU access epoch, clear `PTE_U` on eligible resident
   pages while preserving `PTE_V`.
3. Set a new software access epoch counter.
4. The next load/store/instruction attempt by user code faults.
5. The fault handler finds the resident page record and sets `PTE_U` again.
6. Update `last_use_sequence = ++access_sequence`.
7. Flush the PTE for the relevant CPU context.

This makes a page that is accessed in an epoch appear more recent than a page
that is not accessed.

Store dirty tracking uses `PTE_W`:

1. For a writable eligible resident page, clear `PTE_W` after its initial
   resident mapping or at LRU/FIFO dirty-aging time.
2. Preserve the original writable permission in `original_permissions`.
3. On store fault, look up the page, set `dirty = 1`, restore `PTE_W`, and
   update LRU access if active.
4. Read-only pages never receive this write-fault transformation.

FIFO and LRU may share this store-fault dirty mechanism. FIFO never changes
resident list order on access.

Instruction access tracking is not required for the initial data-page scope.
If executable pages are later included, `scause == 12` must call the same
software-access restoration flow and ELF backing must be defined.

### 6.2 LRU selection

LRU uses the global resident list:

- `lru_head` is least recently used.
- `lru_tail` is most recently used.
- access faults move a page to the tail.
- victim selection chooses the head, skipping ineligible or transient states.

Access epoch clearing must not alter FIFO arrival order.

### 6.3 Eviction

LRU eviction follows the same resident-to-evicting-to-swapped sequence as
FIFO. Dirty writeback and PTE invalidation are identical.

The LRU list is updated:

- on resident insertion: append as recent,
- on access fault: move to tail,
- on victim success: remove,
- on victim failure: leave in place,
- on restoration: append as recent.

This is a software approximate LRU, not exact hardware-A/D LRU. It distinguishes
pages used since the most recent epoch, and it is suitable for repeatable xv6
workloads.

## 7. Page-Fault Architecture

### 7.1 Fault identification

`usertrap()` identifies load, store, and AMO faults:

- `scause == 13`: load/page-read fault,
- `scause == 15`: store/AMO fault,
- `scause == 12`: instruction fault for future executable support.

The fault address is `r_stval()`.

The existing call to `vmfault()` must be replaced or extended with a
replacement-aware fault function. It must receive both `sz`, fault address,
and access type.

### 7.2 Virtual-address validation

The fault handler:

1. verifies `va < p->sz`,
2. rounds down to a page,
3. verifies `va >= PGROUNDDOWN(TRAMPOLINE)`? specifically excludes
   `TRAMPOLINE` and `TRAPFRAME`,
4. verifies the address is not below valid process text/heap allocation,
5. verifies the PTE region is a normal user data mapping,
6. rejects addresses outside the process address range or in the stack guard
   page.

An invalid address is not a replacement candidate and leads to existing killed-
process behavior.

### 7.3 Page classification

Classification is done from metadata plus PTE:

- no metadata and no PTE: lazy data allocation,
- metadata `RESIDENT`: software access fault or store dirty fault,
- metadata `SWAPPED`: disk restoration,
- metadata `LOADING`: wait for completion and retry,
- metadata `EVICTING`: wait for eviction and retry,
- metadata invalid or duplicate: panic or kill process.

No PTE encoding is overloaded for swap slots. A valid PTE means resident.
A missing PTE plus metadata means swapped or loading. A missing PTE without
metadata means either a lazy page or invalid address.

### 7.4 Frame acquisition

For a lazy page:

1. call `kalloc()`,
2. if null, choose one FIFO/LRU victim,
3. evict it completely,
4. retry `kalloc()`,
5. zero the frame,
6. establish `FREE -> RESIDENT`.

For a swapped page:

1. reserve or acquire a physical frame,
2. evict a victim if `kalloc()` is exhausted,
3. read the swap slot into the frame,
4. only then map the faulted PTE.

No frame acquisition may use a frame listed as `EVICTING`, `LOADING`, or owned
by another metadata record.

### 7.5 Restoration

For a dirty swapped page:

1. read `swap_slot` with `swap_read_page()`,
2. mark it `LOADING`,
3. upon success, allocate a record in `RESIDENT`,
4. map PTE with original permissions,
5. release the swap slot,
6. set dirty as needed.

For a clean swapped page:

- if `swap_slot == -1`, zero and map the frame,
- if clean content came from a known backing source, use that backing source;
  initial implementation does not support executable text.

After restoration, record a new FIFO arrival or recent LRU use.

### 7.6 PTE update

Every PTE update must:

1. occur under `replacement_lock`,
2. clear or set only leaf PTE flags,
3. preserve `PTE_U`, `PTE_R`, `PTE_W`, and `PTE_X` according to metadata,
4. never map the trampoline/trapframe as user memory,
5. call local TLB invalidation,
6. arrange invalidation on every CPU that may hold the page-table mapping.

TLB synchronization requires implementation-card work for process migration
and multicore execution. A local `sfence.vma` alone is insufficient because
the process may run on another hart.

The implementation card must add a per-CPU/ASID-independent mechanism:

- a software-interrupt request on affected CPUs,
- remote harts flush `satp`/TLB before serving user code,
- or a global barrier whose current hart waits for every other hart.

For the first version, flushing every hart's TLB after every victim PTE
invalid or remapping is conservative and avoids stale mappings.

### 7.7 Process continuation

After fault success:

1. restore `p->trapframe->epc` unchanged,
2. return the physical address or zero success,
3. return through `prepare_return()`,
4. retry the faulting instruction naturally.

After fault failure:

1. kill the process or mark it killed,
2. ensure no frame or swap slot leak,
3. let existing `kexit()` cleanup reclaim metadata,
4. never return a physical address for an invalid mapping.

## 8. Locking Strategy

### 8.1 Lock classes

Use only these dedicated locks initially:

- `replacement_lock`: metadata, states, FIFO/LRU lists, policy selection,
- `swap_lock`: slot bitmap and free-slot count,
- `kmem.lock`: physical frame free list,
- `p->lock`: process state and existing process fields,
- existing `wait_lock`, scheduler locks, and disk locks.

Metadata lock is a spinlock. It must not be held across virtio sleeps,
`sleep()`, filesystem transactions, or `copyout()`/`copyin()`.

### 8.2 Lock order

The implementation must establish and verify this order:

```text
replacement_lock
  -> p->lock, only when process state must be inspected atomically

swap_lock
  -> replacement_lock? no; avoid nested lock acquisition
```

The design avoids nested `swap_lock` and `replacement_lock`:

- allocate/release swap slots only after state reservation,
- do not hold `replacement_lock` while calling `swap_alloc()` or `swap_free()`,
- allocate a swap slot while victim state is `EVICTING`,
- reacquire `replacement_lock` only after disk I/O or slot allocation.

Disk I/O is outside both lock classes.

Never acquire `replacement_lock` and then:

- `sleep()`,
- `acquiresleep()`,
- `begin_op()` or filesystem logging,
- `kalloc()`? `kalloc()` owns `kmem.lock`; this is a nested lock order
  that must be made explicit.

For physical frame acquisition:

```text
replacement_lock -> kalloc() -> kmem.lock
```

This means victim PTE/metadata must not be selected while `kmem.lock` is held.
Call `kalloc()` only after releasing or before acquiring metadata depending
on the implementation card. The safest implementation is:

1. use metadata lock to test frame availability and reserve an eviction,
2. release metadata lock,
3. perform disk I/O,
4. call `kfree()` or `kalloc()` only outside replacement lock.

Thus metadata and frame transitions are reconciled after disk operations,
not via nested lock acquisition.

### 8.3 Concurrent eviction

Only `replacement_lock` may move a page into `EVICTING`. Once evicting:

- FIFO/LRU selection skips it,
- faults to the page wait or retry,
- `kfree()` is delayed until disk write success,
- exit or fork waits for the state transition or marks the record as cleanup-
  blocked.

Only one disk I/O may occur for a page. If a second CPU faults:

1. it finds `PAGE_EVICTING` or `PAGE_LOADING`,
2. releases metadata lock,
3. sleeps on a dedicated page wait channel,
4. wakes after state changes.

The implementation must use a unique wait channel for each page record or a
global replacement wait channel that is woken after every state transition.
No busy polling is allowed.

## 9. Fork and Exit Design

### 9.1 Fork

`kfork()` must copy resident and swapped pages. Copy-on-write is not required
for the initial architecture.

For each eligible parent page:

- if `RESIDENT`:
  - allocate a child frame,
  - copy the physical content,
  - create a child `RESIDENT` metadata record,
  - assign a new arrival/LRU sequence,
  - copy the original permissions,
  - mark child dirty if parent is dirty or `PTE_W` was present.
- if `SWAPPED`:
  - allocate a new child swap slot,
  - copy the parent slot to the new slot,
  - create a child `SWAPPED` record,
  - preserve `dirty`,
  - preserve original permissions.
- if `EVICTING` or `LOADING`:
  - wait for the state transition,
  - retry fork classification,
  - do not copy both live PTE and stale disk content.

Fork failure must:

- free all child resident frames,
- release all child swap slots,
- remove all child metadata,
- leave the parent unchanged,
- return -1.

The parent next-child priority override in the Scheduling module must remain
unchanged and must not interact with page metadata.

### 9.2 Exec

Before committing a new executable image:

1. acquire `replacement_lock`,
2. mark all existing user page metadata for removal,
3. invalidate eligible PTEs,
4. release swap slots,
5. release resident frames,
6. flush TLB,
7. remove metadata,
8. commit the new page table.

Text backing is outside scope unless implemented later. Existing eager text
loading remains unchanged.

### 9.3 Exit

`kexit()` changes process state to zombie and invokes `sched()` before wait
reaps. Resident metadata must remain valid until `freeproc()` or wait cleanup.

`freeproc()` must:

1. acquire `replacement_lock`,
2. mark all resident records `FREE`,
3. invalidating PTEs,
4. release resident frames,
5. release all swap slots,
6. clear metadata,
7. flush TLB,
8. only then let `uvmfree()` free remaining page-table state.

`PAGE_LOADING`/`PAGE_EVICTING` records cannot be released until their disk
operation completes or until the state machine converts them to a terminal
state.

### 9.4 Wait

`kwait()` and `kschedwait()` keep a zombie record until metrics and status are
copied. Wait cleanup calls `freeproc()`.

Replacement cleanup must not duplicate a swap slot already released by exit.
It must verify metadata state and use one terminal-state transition.

### 9.5 Process Memory Expansion

Lazy `sys_sbrk()`:

- only increments `p->sz`,
- creates no resident or swapped metadata,
- creates no PTE,
- depends on `vmfault()` on later access.

Eager `uvmalloc()`:

- allocates or evicts frames,
- creates resident metadata,
- assigns FIFO arrival/LRU recent sequence,
- returns 0 on total allocation failure.

Partial `uvmalloc()` failure must roll back resident frames and metadata.

### 9.6 Process Memory Shrink

`sbrk(n < 0)` must:

- locate resident and swapped records below the old size and at/above the new
  size,
- invalidate resident PTEs,
- kfree resident frames,
- release swap slots,
- remove FIFO/LRU metadata,
- flush TLB,
- call existing `uvmdealloc()` for all remaining standard mappings.

Partial cleanup is prohibited. Every record is released exactly once.

## 10. Failure-Handling Strategy

Page replacement operations must use explicit returns:

```c
int page_alloc_record(struct proc *p, uint64 va);
int page_select_victim(...);
int swap_write_page(...);
int swap_read_page(...);
int page_restore(...);
```

Failure categories:

- metadata exhaustion: reject allocation or kill process with cleanup,
- physical frame exhaustion: evict or fail,
- swap exhaustion: reject dirty eviction,
- disk write failure: keep victim resident,
- disk read failure: keep page swapped and kill process on clear fault,
- duplicate PTE/frame record: panic because kernel state is corrupt,
- double swap slot release: panic or return -1 and retain invariant,
- invalid PTE state: kill process or panic only for internal owner mismatch.

No broad catch returns success-shaped values. `kalloc()` and swap functions
must return actual success or failure.

## 11. Implementation Sequence

The implementation card should proceed in this order:

1. Add `kernel/page.h` constants and structures.
2. Add raw swap constants and reserve/expand `fs.img`.
3. Implement swap-slot allocation/release and raw four-block I/O.
4. Implement fixed metadata pool and FIFO/LRU lists.
5. Integrate resident metadata into eager `uvmalloc()` and lazy `vmfault()`.
6. Integrate store-fault dirty tracking.
7. Add LRU epoch PTE reference aging.
8. Integrate load/store swapped-page restoration.
9. Integrate process deallocation and `freeproc()`.
10. Integrate fork resident/swap copying.
11. Integrate exec and shrink cleanup.
12. Add multicore TLB invalidation.
13. Add focused tests.
14. Run only the dedicated page-replacement test card suite.

## 12. Test Strategy

Tests should be added only after implementation:

1. Verify swap initialization and slot exhaustion boundaries.
2. Verify resident allocation creates correct metadata.
3. Verify FIFO victim is oldest eligible resident page.
4. Verify LRU victim is least recently faulted in an access epoch.
5. Verify clean pages are evicted without corrupt disk content.
6. Verify dirty pages survive write/read restore.
7. Verify load and store faults restore PTE permissions.
8. Verify invalid addresses do not trigger replacement.
9. Verify kernel/trampoline/trapframe/guard pages remain ineligible.
10. Verify concurrent faulting cannot create duplicate swaps or frames.
11. Verify fork copies resident and swapped pages independently.
12. Verify exit/wait returns frames and swap slots exactly once.
13. Verify shrink and exec release metadata.
14. Verify no deadlock or lock held across disk I/O.
15. Verify Module 1 and Module 2 behavior remain unchanged.

The architecture is internally consistent only if implementation preserves
the process PTE, metadata state, physical frame ownership, swap slot ownership,
and disk block ownership as one of the states above. There must be no
untracked resident page or untracked swap slot.

## 13. FIFO implementation status

The current implementation registers resident eligible user pages and provides
actual FIFO victim selection. Allocation pressure calls `page_alloc_frame()`,
which retries physical allocation after evicting the oldest eligible resident
record.

Dirty victims reserve a swap slot and write the 4 KiB frame through
`swap_write_page()` before PTE invalidation and frame release. Clean victims
are invalidated without swap data because they have no dirty backing at the
time of eviction. Swap allocation failure and disk write failure leave the
victim resident and preserve its PTE/frame.

## 14. LRU implementation status

The kernel now maintains a monotonic `last_use_sequence` and supports LRU
victim selection. Switching to LRU clears `PTE_U` for eligible resident pages
and traps on the next page access; load/store faults restore the PTE and
advance the access sequence. Store faults mark the page dirty.

`page_evict_lru()` selects the resident eligible page with the smallest
`last_use_sequence`. It skips evicting/loading pages, writes dirty victims to
swap, invalidates and unmaps the PTE, updates metadata, and frees the frame.
The implementation does not use hardware A/D bits because this xv6 revision
does not define or maintain them.

## 15. Swapped-page fault restoration status

`vmfault()` now distinguishes resident PTE aging faults, swapped-page records,
and missing/invalid metadata. A swapped record enters `PAGE_LOADING`, acquires
a frame (evicting another page if necessary), reads its assigned swap slot,
reconstructs the leaf PTE with stored permissions, updates FIFO/LRU metadata,
flushes the TLB, releases the swap slot, and wakes any concurrent waiter.

On read failure or invalid metadata, the frame is returned and the page remains
swapped or is left in a recoverable failed state; the fault does not allocate
and zero a page over corrupt swap metadata. Instruction faults are not sent to
lazy allocation. Read-only store protection is retained by checking stored PTE
write permissions before a resident or swapped mapping is restored.

## 16. Dirty-page and memory-safety status

New eligible resident pages start clean. Store operations and store faults set
dirty status explicitly. Dirty victims allocate and successfully write a swap
slot before PTE invalidation and frame release. Clean victims are not written
to swap.

Kernel/user separation is enforced in the metadata registration path. Frames
participating in `copyin()`, `copyout()`, or `copyinstr()` are pinned and are
excluded from FIFO/LRU victim selection until the operation is complete.
Evicting/loading records are transient and process exit can request cleanup.
Page and frame removal return metadata to `PAGE_FREE` exactly once, and the
swap/free/physical-frame paths reject invalid reuse.

## 17. Fork and lifecycle status

`uvmcopy()` now handles resident and swapped parent pages separately. Resident
pages are copied into independent child frames. Swapped pages are read into a
temporary 4 KiB buffer, written to a newly allocated child swap slot, and
registered as independent `PAGE_SWAPPED` child records.

`growproc()` shrink removes metadata and swap slots for every removed virtual
address range. `exec()` removes old process metadata before freeing the old
address space. `freeproc()`/wait cleanup remove process records, resident
frames, and swap slots, while transient eviction/loading records receive a
cleanup request for terminal state handling.

## 18. Algorithm selection interface status

The kernel exposes `sys_pagectl()` with validated `get` and `set` operations.
FIFO is the default policy. Switching to LRU applies software `PTE_U` aging
to resident eligible pages; switching to FIFO stops LRU fault aging and future
victims use arrival sequence. Resident PTEs and already-swapped pages remain
valid across a policy change.

`pageselect fifo|lru|get` provides the user-facing policy interface.
`pagetest [fifo|lru]` allocates and repeatedly touches 32 resident user pages
and verifies their contents under the selected actual kernel replacement
policy.

## 19. Comprehensive test and comparison status

`pagetest [fifo|lru]` now resets and retrieves kernel replacement counters and
reports page faults, replacements, swap reads, and swap writes for the actual
workload. `pagecompare` executes the same 32-page access workload under FIFO
and LRU and prints an ASCII comparison table with measured execution time and
average page-access timing. Current execution reports zero replacements and
zero disk I/O for this 32-page workload because it does not force physical
memory exhaustion. It must not be described as exercising eviction pressure.
