# Page Replacement Audit

## 1. Existing Memory Architecture

This repository is a modified xv6-RISC-V system based on the Sv39 virtual
memory model. A 128 MiB physical RAM region is used, from `KERNBASE`
(0x80000000) to `PHYSTOP` (0x88000000). The kernel and the per-process user
memory share this region through separate page tables.

The file system is a 2000-block image. Each file-system block is 1024 bytes,
while the virtual-memory page size is 4096 bytes. A 1024-byte disk block is
therefore four 512-byte virtio sectors.

The repository also contains Module 1 System Statistics and the Module 2
Scheduling Algorithm Comparison implementation. This audit does not alter
either module.

## 2. Physical Memory Management

### Relevant files

- `kernel/kalloc.c`
- `kernel/memlayout.h`
- `kernel/defs.h`
- `kernel/proc.c`
- `kernel/vm.c`

### Initialization and free-page tracking

`kinit()` in `kernel/kalloc.c` initializes `kmem.lock`, rounds `end` up to a
page boundary, and adds every aligned page from that address to `PHYSTOP` to
the free list. `end` is supplied by `kernel/kernel.ld` and marks the first address
after the loaded kernel.

Physical pages are tracked with a singly linked `struct run` list. The
allocator stores the next pointer in the returned page itself. `kmem` also
maintains a lock, free-page count, total-page count, and cumulative page
allocation count.

### Allocation and deallocation

`kalloc()`:

- Acquires `kmem.lock`.
- Removes the first page from `kmem.freelist`.
- Decrements `kmem.free_pages`.
- Increments `kmem.page_allocations`.
- Releases the lock.
- Writes the byte value `5` across the returned page.
- Returns zero if no page is available.

`kfree()`:

- Rejects unaligned addresses and addresses below `end` or at/above `PHYSTOP`.
- Writes the byte value `1` across the page.
- Acquires `kmem.lock`.
- Rejects an over-full free list with `panic()`.
- Inserts the page at the head of the free list.

The allocator is multicore-safe because the free list is protected by
`kmem.lock`. Allocation failure is represented by a null return. Callers are
responsible for cleanup and must not ignore that result.

### Protected physical ranges

The following ranges must never be considered replaceable user pages:

- `0x80000000` through `end`: kernel image, kernel data, and kernel text.
- Device mappings: UART at `0x10000000`, virtio MMIO at `0x10001000`, and PLIC
  MMIO at `0x0c000000`.
- Kernel page-table pages.
- Kernel stacks in `kstack`.
- Trapframes.
- The trampoline page.
- Any physical page used as buffer-cache storage or virtio DMA metadata.
- Physical pages currently referenced by the process table or other kernel
  objects.

Only process-owned, ordinary user-data mappings should participate in page
replacement.

## 3. Virtual Memory Management

### Relevant files

- `kernel/vm.c`
- `kernel/riscv.h`
- `kernel/memlayout.h`
- `kernel/exec.c`
- `kernel/sysproc.c`
- `kernel/proc.c`

### Sv39 page tables

User and kernel page tables use Sv39, which has three levels of 9-bit indexes.
`walk()` walks down to the leaf PTE and optionally allocates intermediate
page-table pages. `mappages()` requires page-aligned virtual addresses and
sizes, and rejects remapping an already valid PTE.

`PTE_V`, `PTE_R`, `PTE_W`, `PTE_X`, and `PTE_U` represent validity,
read/write/execute permission, and user access. `PTE_FLAGS()` exposes the
low 10 PTE bits. The implementation does not define A/D metadata or process
resident-page tracking.

### Kernel mappings

`kvmmake()` creates the shared kernel page table and maps:

- UART MMIO.
- Virtio MMIO.
- PLIC MMIO.
- Kernel text from `KERNBASE` to `etext` with read/execute permissions.
- Physical RAM with read/write permissions.
- The trampoline page.
- Every process kernel stack.

`kvminithart()` writes the kernel page table into `satp` and executes
`sfence.vma` before and after the switch.

### User mappings

`uvmcreate()` allocates a top-level user page table.

`proc_pagetable()` additionally maps:

- The trampoline, read/execute, at `TRAMPOLINE`.
- The process trapframe, read/write, at `TRAPFRAME`.

The trapframe and trampoline mappings have no `PTE_U` access.

`uvmalloc()` allocates and maps physical pages for process growth. A failure
allocates some pages, unmaps the allocated portion, and returns zero.

`uvmdealloc()` unmaps and frees process pages when shrinking memory.
`uvmunmap()` is given a range and a `do_free` flag. It walks each leaf PTE,
optionally frees the PTE's physical page, and clears the PTE.

`proc_freepagetable()` unmaps the trampoline and trapframe mappings and then
frees user memory and page-table pages. `uvmfree()` first frees user leaves,
then recursively frees page-table pages.

### Address translation

`walkaddr()` translates a valid, user-accessible page-table entry to a physical
address. It is used by `copyin()`, `copyout()`, and `copyinstr()`.

These copy routines also call `vmfault()` if the target page is not mapped.
This behavior is important because a replacement implementation must integrate
with these routines as well as direct user page faults.

### Existing process memory growth

`growproc()` can eagerly grow or shrink memory.

`sys_sbrk()` supports an eager mode and a lazy mode:

- Eager mode calls `growproc(n)`.
- Lazy mode only checks the requested range and increases `p->sz`.
- The first access to lazily extended memory reaches `vmfault()`.

Lazy allocation is currently heap allocation, not executable-page demand
paging and not disk-backed replacement. `vmfault()` returns zero for addresses
at or above `p->sz`, for already-mapped pages, or for allocation/mapping
failures.

## 4. Page Fault Handling

### Relevant files

- `kernel/trap.c`
- `kernel/riscv.h`
- `kernel/vm.c`

### Trap dispatch

`usertrap()` handles:

- `scause == 8`: environment call.
- `scause == 13`: load page fault.
- `scause == 15`: store/AMO page fault.
- Interrupts through `devintr()`.

Load and store faults call:

```c
vmfault(p->pagetable, p->sz, r_stval(),
        r_scause() == 13 ? 1 : 0);
```

The function currently:

- Checks that `stval` is below `p->sz`.
- Rounds the address down.
- Verifies that the page is not already mapped.
- Allocates a zeroed physical page.
- Maps it read/write/user.
- Returns the physical address.

No distinction is made in the implementation between load and store access
for lazy allocation; both receive read and write permissions.

### Invalid accesses

An address outside `p->sz`, an already-mapped condition, a zero allocation,
or a mapping failure makes `vmfault()` return failure. `usertrap()` then marks
the process killed.

Direct load/store faults currently do not track whether an absent PTE belongs
to a legitimate swapped-out page or merely an invalid address. The new
implementation needs that distinction.

### Instruction page faults

`scause == 12` (instruction page fault) is not handled in `usertrap()`.
The current executor eagerly loads text pages and does not swap executable
pages. Page replacement of executable pages would require adding instruction-
fault handling and preserving the ELF backing for pages outside the physical
residence set.

### Existing demand paging

Only lazy heap allocation exists. There is no resident-set limit, victim
selection, swap slot, PTE-to-disk mapping, read/write-back path, or eviction
fault handler.

Therefore, actual FIFO/LRU page replacement is not present today.

## 5. Process Memory Management

### Relevant files

- `kernel/proc.c`
- `kernel/proc.h`
- `kernel/exec.c`

### Process allocation

`allocproc()` allocates a trapframe page and a process page table for each
process. It holds `p->lock`, and allocation failures call `freeproc()`.

### Fork

`kfork()`:

- Allocates and copies a new process structure.
- Copies the parent's user memory page-for-page using `uvmcopy()`.
- Copies the saved registers and open file descriptors.
- Makes the child runnable.

`uvmcopy()` does not preserve sharing or copy-on-write metadata. It allocates
one fresh physical page per valid parent page and copies content. It currently
does not copy swapped-out page metadata or page replacement metadata.

Any page-replacement implementation must define fork behavior for resident
and swapped-out pages. Copying only resident PTEs would lose swapped pages.

### Exit and wait

`kexit()` closes files, releases the cwd, reparents children, changes the
process to `ZOMBIE`, increments existing process statistics, and calls `sched()`.

`kwait()`/`kschedwait()` finds the zombie child, copies status and optional
scheduling metrics, clears parent ownership, and calls `freeproc()`.

`freeproc()` frees the trapframe and page table and resets process state.
`proc_freepagetable()` eventually frees all resident process user pages.

Replacement metadata must be reclaimed under `p->lock` or a dedicated
lock before freeproc and wait reuse a process slot. It must also prevent
swap slots from leaking.

### Exec

`kexec()` allocates a new user page table, eagerly maps and loads ELF
program segments and the user stack, commits the new page table, and frees
the old page table.

This repository has no executable text swap backing metadata. Page
replacement could initially limit itself to heap/stack data pages, or it would
need a clean definition of executable backing and reloading from the ELF file.

## 6. Disk and File System

### Disk driver

`kernel/virtio_disk.c` implements the MMIO virtio block driver.

The disk uses:

- A descriptor ring and virtio three-descriptor operations.
- `bread()`, `bwrite()`, and `brelse()` style block-cache interactions.
- `sleeplock`-based access to buffers.
- A single disk command at a time per buffer, serialized by the virtio lock.
- Interrupt completion through `virtio_disk_intr()`.

The block cache uses `NBUF = 30` buffers from `param.h`. It maintains a most-
recently-used linked-list position and reclaims an unused, least-recently-used
buffer in `bget()`. This is a disk-block cache policy, not a process page-
replacement policy.

`virtio_disk_rw()` converts a 1024-byte file-system block to a sector number:
`blockno * 2`, because each block is two 512-byte sectors.

### File-system layout

`kernel/fs.h` defines:

- `BSIZE = 1024`.
- `FSSIZE = 2000` blocks.
- Superblock, log, inode, bitmap, and data regions.

`mkfs/mkfs.c` calculates:

- Boot block 0.
- Superblock block 1.
- Log block 2 through `2 + nlog - 1`.
- Inode blocks.
- Bitmap blocks.
- Remaining data blocks.

The image currently includes existing binaries and README as regular files.
The filesystem allocator returns 0 for out-of-disk and may allocate from
`sb.size`, not a reserved-tail range.

### Swap storage

No dedicated swap region or swap superblock metadata exists.

There are four safe design classes:

1. Reserve disk blocks outside `FSSIZE`, requiring fs.img to contain additional
   disk blocks and no filesystem allocator sees them.
2. Reserve a fixed region below `FSSIZE` and mark it outside the bitmap.
3. Create a dedicated swap partition or second disk device.
4. Store pages as a regular swap file managed through existing filesystem
   blocks.

The fixed-region approach requires changes to `mkfs`, `fs.h`, and the
filesystem allocator/bitmap. Reserving blocks outside `FSSIZE` is less likely
to corrupt current filesystem allocations but requires an expanded raw disk
image and a clear disk layout invariant.

A separate swap area must not share the boot/superblock/log/inode/bitmap/data
regions. It also must not be recycled by `balloc()` or `itrunc()`.

Using existing filesystem data blocks would be unsafe unless a reserved inode
or dedicated metadata prevents `balloc()` and normal user files from touching
it.

## 7. Existing Project Features

### Module 1

The existing System Statistics implementation is spread across
`kernel/kalloc.c`, `kernel/proc.c`, `kernel/sysproc.c`, `kernel/syscall.c`,
`kernel/sysinfo.h`, `user/sysstat.c`, and `user/sysinfo.c`.

Memory statistics currently report physical allocator totals, free memory,
current allocated pages, and page allocation count. They do not distinguish
resident process pages from kernel pages. Page replacement must preserve these
fields and should not repurpose or mix existing counters.

### Module 2

The Scheduling Algorithm Comparison implementation is in
`kernel/proc.c`, `kernel/proc.h`, `kernel/sched.h`, `kernel/trap.c`,
`kernel/sysproc.c`, `user/schedbench.c`, `user/schedcompare.c`,
`user/schedctl.c`, and `SCHEDULING_ARCHITECTURE.md`.

The scheduler and timer trap paths are already modified. Page faults may occur
while scheduling state is active, and disk I/O sleeps processes. Replacement
must not hold the scheduler lock, process lock, or `kmem.lock` across disk I/O
unless all lock ordering is explicitly designed and verified.

The new page-replacement work must not alter the scheduler quantum, policy
selection, process metrics, or priority pre-fork behavior.

## 8. Proposed Integration Points

A future implementation may add:

1. Per-process resident-page metadata:
   - Virtual address.
   - Physical address.
   - Swap slot, if swapped.
   - Access timestamp or FIFO sequence.
   - PTE permissions.
   - Resident/swap/dirty state.

2. A process page lock or replacement lock:
   - Protects resident metadata and swap slots.
   - Coordinates fork, exit, exec, and fault handling.
   - Prevents two CPUs from replacing the same mapping.

3. PTE swap encoding:
   - Leave a leaf PTE invalid or use a reserved encoding.
   - Store the swap slot or page metadata in kernel structures rather than
     encoding disk block numbers in low PTE permission bits.
   - `PTE_V = 0` alone cannot distinguish lazy, swapped, invalid, and truncated
     pages. Separate in-process metadata is required.

4. Victim selection:
   - FIFO: select the oldest resident page in a process or global pool.
   - LRU: update recency after page faults and explicit access observation.
   - RISC-V in this repository does not expose hardware A/D bits through
     existing abstractions, so access tracking would need software-defined
     policy updates or periodic PTE checks.

5. Replacement fault handling:
   - Confirm the faulted virtual page is inside `p->sz`.
   - Identify a lazy zero page, a resident page, or a swapped page.
   - For a swapped page, allocate or reclaim a physical page.
   - Write the victim to swap if dirty.
   - Clear and flush the victim PTE.
   - Read the requested swap slot.
   - Map and flush the requested PTE.

6. TLB handling:
   - Call `sfence_vma()` after invalidating or remapping a PTE.
   - Account for multiple CPUs using the same process page table.
   - IPI/TLB shootdown may be required for global correctness if a process
     migrates or multiple CPUs share it.

7. Swap I/O:
   - Reuse `virtio_disk_rw()` only through a clearly separated swap interface.
   - Never pass filesystem buffer-cache blocks through `bget()` if they can
     collide with the normal disk-block allocator.
   - Sleep while I/O completes and avoid holding process replacement locks
     across the sleep when possible.

8. Fork and exec integration:
   - Fork must copy resident and swapped page backing.
   - Exec must reset and release all replacement metadata and swap slots.

9. Exit integration:
   - Exit and wait cleanup must discard resident pages and reclaim swap slots.

## 9. Potential Technical Problems

### Physical-memory pressure

The allocator has no global reserve and may return zero during fault handling.
If a replacement fault needs a page but no frame is free, it must choose and
evict a victim. A victim write failure must leave the old PTE and disk state
consistent.

### Dirty-page tracking

The existing PTE flags do not include software A/D tracking. The
implementation must determine what "dirty" means for FIFO/LRU policy pages.
Without write protection, a clean page cannot be distinguished from a modified
page. Store faults can distinguish an access only if PTE write protection is
used deliberately.

### Kernel-memory protection

The replacement scan must exclude all pages not owned by a process and all
PTEs outside the user data region, including:

- `TRAMPOLINE`.
- `TRAPFRAME`.
- Stack guard pages.
- Kernel mappings.
- Page-table pages.

### Multicore races

Multiple CPUs may fault on the same process or access the same victim page.
Every resident/swap transition needs one lock owner and a consistent PTE
transition. An evicted mapping may be accessed concurrently on another CPU
before TLB invalidation is complete.

### Lock ordering

The lock order must avoid deadlocks among:

- `p->lock`.
- `kmem.lock`.
- Scheduler locks.
- Disk/virtio locks.
- Buffer-cache locks.
- Sleep locks.

Disk I/O from a page fault can sleep. Do not hold a spinlock while waiting
for the device. More importantly, do not hold `scheduler_lock` while scanning
or performing disk I/O.

### Swapped-page persistence

After an eviction, the process PTE must point to no resident physical page
and must retain enough metadata to find the swap slot. A crash or page fault
must not lose the on-disk copy.

### Fork semantics

The current `uvmcopy()` copies resident pages eagerly. It cannot correctly
copy swapped pages without explicit metadata support. Copying while another
process evicts a page adds further races.

### Exec cleanup

The old page table is freed after the new executable page table is committed.
Replacement metadata associated with the old address space must be released
before or concurrently with that commit, without freeing swap slots still
referenced by the forked child.

### Copy routines

`copyin()`, `copyout()`, and `copyinstr()` call `vmfault()`. A replacement
implementation must distinguish lazy allocation from swapped restoration.
Otherwise copy operations could allocate new zero pages over valid swapped
pages.

## 10. Risks to Existing Functionality

- Module 1 memory and process statistics may become inconsistent if physical
  frames move between resident and swapped states.
- Module 1 syscall statistics may be affected if page-replacement faults invoke
  extra system work or sleep paths.
- Scheduling must remain able to run after a page fault. Disk sleeps must be
  represented by existing process states without changing scheduling policies.
- The file-system block cache is not a swap cache; mixing swap and filesystem
  storage without explicit reservation could corrupt the image.
- An implementation that overwrites PTE permission bits could break ELF
  text/read-only/execute semantics.
- Global victim selection could evict pages while their process is unscheduled
  or on another CPU.
- Calling TLB flushing on a process page table only on the current CPU may leave
  stale mappings on other CPUs.
- `freeproc()` and `uvmfree()` must preserve no dangling PTE or swap metadata.
- Process slot reuse may accidentally reuse stale FIFO/LRU or swap fields.
- A page replacement fault in kernel copy routines could recursively perform
  I/O or allocate memory while the kernel is not prepared for it.

## 11. Recommended Implementation Strategy

1. Add a small, separate kernel module for swap metadata and process resident-
   page metadata. Do not reuse Module 1 structures.
2. Reserve a dedicated swap region that `balloc()` cannot reach.
3. Implement swap-slot allocation and block-level read/write primitives after
   the reserved region is fixed.
4. Extend `struct proc` with a process-memory lock, resident-page table, FIFO
   sequence, and optional LRU timestamp/list.
5. Keep lazy heap allocation in `vmfault()` but make it explicitly distinguish
   unallocated, resident, and swapped states.
6. Implement load/store fault restoration before adding instruction faults.
7. For FIFO, maintain insertion order and evict the oldest resident data page.
8. For LRU, maintain software recency when pages are restored or accessed.
   Hardware A/D information is not currently exposed by the repository.
9. Use PTE invalidation plus `sfence_vma()` for every victim and restoration
   transition.
10. Integrate fork, exec, exit, wait, and shrink cleanup so metadata and swap
    slots are released exactly once.
11. Limit the first implementation to data pages (`sz`-bounded, PTE_U mappings)
    unless executable backing is implemented explicitly.
12. Preserve kernel-only mappings and all Module 1 and Module 2 behavior.
13. Add focused tests only after the implementation card for page faults,
    victim selection, swap read/write, fork/exec/exit cleanup, and multicore
    behavior.

## 12. Final Assessment

The repository can support actual kernel-level FIFO and LRU page replacement,
but it does not support it today.

Necessary foundations are present:

- Physical-page allocation and return.
- Sv39 page tables and PTE walking.
- Existing lazy allocation.
- Load/store page-fault dispatch.
- Virtio disk I/O and block-cache infrastructure.
- Process memory-table cleanup and fork/exec/exit integration points.

Missing foundations are substantial:

- A swap region and slot allocator.
- Resident and swapped process-page metadata.
- Victim selection for FIFO or LRU.
- Dirty/access tracking.
- Instruction-fault handling for executable pages.
- Swap write/read and restoration.
- TLB shootdown or equivalent multicore invalidation.
- Fork/exec/exit handling for swapped pages.
- Metrics that distinguish resident, swapped, and dirty pages.

The implementation should therefore proceed incrementally. A safe initial
scope is demand allocation/restoration for resident and swapped user data
pages, with explicit FIFO and LRU victim selection and reserved swap storage.
