# xv6-RISC-V Kernel Threading Architecture

## Scope and design summary

This document describes a design for kernel-managed user threads in this
repository. It does not implement the design.

The recommended model is:

- Keep each `struct proc` slot as one independently schedulable execution
  context (one thread).
- Add a process/thread-group object that owns process-wide resources and one
  shared address-space object.
- Give each thread its own TID, kernel context, kernel stack, trapframe page,
  user stack range, state, and scheduling metadata.
- Keep the existing scheduler's runnable selection over `proc[]`, so RR,
  FCFS, and Priority continue to select execution contexts rather than
  requiring a second scheduler.
- Share one user page table among the group's threads, but map each thread's
  trapframe at a different supervisor-only virtual address. Select the active
  trapframe through `sscratch` in the trampoline.

This design supports concurrent execution of threads in one address space on
different harts only after adding remote TLB shootdown and synchronizing
address-space mutation. Local `sfence.vma` alone is not sufficient.

## 1. Existing architecture findings

### Process and scheduler model

`kernel/proc.h` defines `struct proc` as both a process record and a
schedulable execution context. It contains the process PID, state, channel,
kill and exit state, parent pointer, scheduling priority/statistics, kernel
stack virtual address, user size, page table, trapframe, kernel `context`,
open files, current directory, and name.

`kernel/proc.c`:

- `procinit()` initializes a fixed `proc[NPROC]` table and assigns one
  statically mapped kernel stack to each slot.
- `allocproc()` reserves an `UNUSED` slot as `USED`, allocates its trapframe
  page and page table, and initializes its kernel context to enter
  `forkret()`.
- `scheduler()` scans all `proc[]` entries and selects a `RUNNABLE` process.
  RR and Priority can yield on the configured timer quantum; FCFS does not
  timer-yield. `scheduler_lock` serializes selection and transitions to
  runnable state.
- `yield()`, `sleep()`, and `wakeup()` transition one proc slot at a time.
  `swtch()` saves/restores the callee-saved kernel registers and stack pointer
  in that slot's `struct context`.
- `NPROC` is 64 and `NCPU` is 8. `proc_mapstacks()` allocates the per-slot
  kernel stack backing pages during boot; stacks are mapped at `KSTACK(slot)`.

These are already suitable low-level primitives for threads: a thread can
occupy a proc slot and use the scheduler as-is. The process-wide state now in
`struct proc` must be separated before slots can safely share an address
space.

### VM, faults, and replacement

`kernel/vm.c` implements Sv39 page tables and lazy user memory. `uvmalloc()`,
`vmfault()`, `copyin()`, `copyout()`, `copyinstr()`, and the repository's
replacement/fault helpers can allocate frames or restore swapped pages.
`uvmcopy()` copies a process address space for fork.

`kernel/page.c` and `kernel/swap.c` track replacement-eligible pages and swap
slots. Tracking records are keyed by PID and virtual address. FIFO/LRU eviction
currently searches `proc[]` for a matching PID to find the page table, then
updates that PTE. A thread-group PID cannot safely be resolved by that existing
single-proc lookup once several proc slots share one PID; the page subsystem
must resolve a PID to the group's shared address space instead. Page ownership,
fault handling, fork copying, process cleanup, pinning, and swap-slot cleanup
must consistently use the group PID, not a TID.

### Trap path and context switching

`kernel/proc.c`'s `prepare_return()` caller sets `stvec` to `uservec` and
returns the current page-table SATP. `kernel/trampoline.S` currently assumes
that every user page table maps that process's trapframe at the single fixed
`TRAPFRAME` address. `uservec` saves registers there, loads the kernel stack,
kernel SATP and `usertrap` address from that frame, and switches to the kernel
page table. `userret` switches back to the user SATP and restores from the
same fixed address.

`kernel/trap.c`'s `usertrap()` obtains the currently scheduled proc using
`myproc()`, saves the PC in its trapframe, dispatches system calls, faults and
interrupts, and may yield. `prepare_return()` refreshes the kernel stack,
kernel SATP, trap-handler address, hart ID, status and exception PC.

`kernel/swtch.S` saves and restores `ra`, `sp`, and `s0`-`s11`; it does not
switch user registers. User registers are saved by the trampoline into the
thread's trapframe. Thus each thread needs both its own proc `context` and its
own trapframe.

### Process lifecycle, syscalls, and user ABI

`kfork()` creates a proc slot and calls `uvmcopy()`; `kexit()` closes files and
the current directory, reparents children, becomes `ZOMBIE`, and enters the
scheduler; `kwait_internal()` reaps zombie proc entries. `kexec()` creates a
new page table and replaces the current proc's old page table and image.
Those routines currently assume a one-to-one relationship among PID, proc
slot, page table, trapframe, files, and process lifetime.

`kernel/syscall.h`, `kernel/syscall.c`, `kernel/sysproc.c`, `user/user.h`, and
`user/usys.pl` provide the syscall number, dispatch, handler, user declaration,
and generated assembly-stub layers. `syscall.c` extracts at most six register
arguments. New thread syscalls must be added consistently to all of those
layers and to the syscall statistics bound (`NSYSCALL` in `kernel/sysinfo.h`).
`Makefile` links user programs with `user/usys.o` and includes explicitly
listed programs in `fs.img`.

## 2. Proposed data structures and identity

Introduce two distinct kernel objects:

```c
struct address_space {
  struct sleeplock vm_lock;
  pagetable_t pagetable;
  uint64 sz;
  uint refcount;
  /* active-hart mask/generation for TLB shootdown */
};

struct thread_group {
  struct spinlock lock;
  int pid;
  struct thread_group *parent;
  struct address_space *mm;
  struct file *ofile[NOFILE];
  struct inode *cwd;
  char name[16];
  uint live_threads;
  uint thread_refs;
  int exiting;
  int exit_status;
  /* join records, user-stack reservations, and group lifecycle state */
};
```

The exact representation may be refined during implementation, but ownership
must remain explicit: one group owns one address space, one set of files and
one current directory; every proc slot owns one thread's execution state.

Extend `struct proc` with at least:

- `uint64 tid` (or an equivalent generation-safe thread identity).
- `struct thread_group *group`.
- `uint64 trapframe_va`.
- Thread return value and joinability/join-claim state.
- Per-thread kernel `context`, state, channel, priority and scheduling metrics
  (the existing fields already provide most of these).

Do not treat the PID as a TID. `getpid()` remains the group's PID; add
`gettid()` for the calling proc slot. TIDs should be allocated monotonically
under a dedicated lock and not reused while a live or joinable zombie can still
be referenced. Detect integer exhaustion or use a slot-plus-generation scheme
rather than allowing stale TIDs to refer to a recycled proc slot.

Each thread consumes a proc slot, so the existing `NPROC` limit remains a
global limit on all runnable, sleeping, and joinable thread records. A separate
group table can have at most `NPROC` active groups.

Thread states retain the existing proc-state vocabulary:

```text
UNUSED -> USED -> RUNNABLE -> RUNNING
                         ^       | \
                         |       |  -> ZOMBIE -> UNUSED (after join/reap)
                         +-------+ 
                           yield, wakeup,
                           or preemption
                 RUNNING -> SLEEPING -> RUNNABLE
```

`USED` is reservation/initialization only and is never schedulable. A thread
becomes `ZOMBIE` after `thread_exit()` and remains allocated while joinable.
Group states are separate: `ACTIVE -> EXITING -> ZOMBIE -> REAPED`; normal
last-thread exit moves the group to `ZOMBIE`, while process-wide `exit()` first
moves it to `EXITING` and prevents new threads.

## 3. Shared address-space strategy

All threads in one group use the same `address_space.pagetable` and `sz`.
Move authoritative `pagetable` and `sz` out of individual proc records.
Every user-memory path must obtain the current thread's group's MM:
syscall argument fetch, `sys_sbrk`, `copyin/out/instr`, page faults, exec,
fork, and return-to-user SATP selection.

Use a sleepable VM/address-space lock for operations that can block, such as
mapping changes, page restoration, or eviction coordination. Do not hold a
spinlock across an operation that can page fault, allocate with replacement,
perform swap I/O, or sleep. The VM lock must not be recursively acquired by
copy helpers invoked from code already holding it; use narrow mapping-state
coordination and page pins for faultable copy paths.

`growproc()`/`sys_sbrk()` become group-wide operations. Guard size and mapping
changes so concurrent thread faults, `sbrk`, stack registration, and teardown
cannot observe a partially updated address space. Deallocation must not free a
frame while another thread has pinned or is copying through it.

The current replacement tracker is PID/VA based. Use the group PID as the
address-space owner in every page tracking, swap, and fault operation.
Refactor the replacement subsystem's PID-to-page-table lookup to find the
group/MM directly. Never select an arbitrary thread slot with that PID:
threads share the same page table, but slots can independently become zombie,
joinable, or reusable. Keep page-table pages, trapframes, trampoline mappings,
kernel stacks, and guard/special mappings ineligible for user-page replacement.

### User stacks

Each thread receives a separately reserved user stack range in the shared
address space. The caller allocates/provides the stack (e.g. from `sbrk` or a
user allocator) and passes its base and size. The kernel validates overflow,
alignment, user-range bounds, writable mappings, and overlap with other live
thread stacks before making the thread runnable. The initial user SP is the
aligned stack top. The stack is ordinary shared user memory and is reclaimed
or reused by user code only after `thread_join()` succeeds; the kernel must not
unmap memory still owned by another thread.

## 4. Per-thread trapframe and trampoline design

Retain a single shared page-table root and the shared `TRAMPOLINE` mapping.
Reserve a fixed supervisor-only trapframe slot for each proc slot immediately
below the trampoline region:

- Slot `i` maps that thread's independently allocated trapframe page at
  `TRAPFRAME - i * PGSIZE` (with the existing `TRAPFRAME` as slot zero).
- Map only live slots; keep `PTE_U` clear on every trapframe mapping.
- Reserve the entire slot range from ordinary user memory. Reduce the legal
  process-size ceiling from `TRAPFRAME` to the lowest reserved trapframe VA.
- Store the chosen VA in `p->trapframe_va`; do not derive it from PID.
- Unmap a thread's slot before freeing its trapframe. Unmap the whole reserved
  region only when destroying the group's page table.

The current trampoline's hard-coded `li a0, TRAPFRAME` must be replaced with
a per-thread pointer protocol:

1. Immediately before returning to user mode, kernel `prepare_return()` writes
   the active thread's `trapframe_va` to supervisor CSR `sscratch`.
2. At `uservec` entry, atomically exchange `a0` with `sscratch` (for example
   `csrrw a0, sscratch, a0`). `a0` then holds this thread's trapframe VA and
   `sscratch` preserves the interrupted user `a0`; save all user registers
   through the dynamic pointer.
3. Load `kernel_sp`, `kernel_hartid`, `kernel_trap`, and `kernel_satp` from this
   selected thread's frame, then perform the existing kernel page-table
   switch.
4. On return, `userret` switches to the shared user SATP, loads the active
   trapframe VA from `sscratch`, restores that frame's registers, and restores
   user `a0` last. No user thread can modify `sscratch` in U-mode.

`prepare_return()` refreshes the per-thread kernel stack top and current hart
ID on every user return. The proc's trapframe physical page is distinct from
all other threads' pages even though all are mapped in the same page table at
different supervisor-only VAs. This prevents one thread's trap from
overwriting another thread's saved registers.

The trampoline code must remain position-independent across the SATP switch;
its mapping remains identical in kernel and user page tables, as it is today.
Test first entry, syscall return, timer preemption, page fault, migration to a
different hart, and concurrent traps on different threads.

## 5. Context switching and scheduler integration

Continue using `proc[]` as the scheduler's set of execution contexts:

- `cpu.proc` points to the currently running thread's proc slot.
- `myproc()` continues to return that slot; add helpers for its group/MM,
  process PID, and TID.
- Each proc slot keeps its own kernel stack and `struct context`.
- `swtch()` remains unchanged: it switches kernel contexts, not user frames.
- `sleep`, `wakeup`, `yield`, killed checks, and timer preemption operate on
  individual threads, so a sleeping thread does not block other runnable
  threads in its group.
- `scheduler()` continues to scan proc slots and claim one `RUNNABLE` slot
  under the existing scheduler/proc lock discipline.

Thread creation, wakeup, and yield must call the existing runnable transition
helper while following its `scheduler_lock` then proc-lock order. Never expose
a partially initialized thread as `RUNNABLE`. Initialize the page table,
trapframe, kernel context, stack, group membership, priority, and scheduling
metadata first.

RR's quantum applies to each dispatched thread. FCFS compares thread ready
sequence and remains non-preemptive except for blocking/exit. Priority compares
each thread's priority and retains the ready-sequence tie-breaker. New threads
inherit the creator's current priority unless a separate explicit thread
priority API is later approved.

Scheduling statistics are currently stored per proc and process comparisons
count process completions. Preserve those interfaces by accumulating each
thread's CPU/context-switch contribution into its group's scheduler record and
publishing one process completion when the group exits. Define group response
time as the first dispatch of any member, turnaround as group arrival to final
thread exit, and waiting as the documented aggregate of member ready waits.
Do not silently count a thread creation as a new process in `sysstat` or
`schedcompare`; add separate thread counters if user-visible thread metrics
are wanted. Existing context-switch counts naturally count thread dispatches.

## 6. Thread lifecycle

### `thread_create`

1. Validate entry point and user stack range without trusting raw user
   pointers. Snapshot/copy arguments before acquiring internal spinlocks.
2. Reserve a proc slot and TID; allocate its trapframe page and reserve its
   trapframe VA slot. Keep it non-runnable.
3. Pin/increment the group's and MM's references while creation is in flight.
4. Under the address-space/stack registry protocol, verify that the entry is a
   valid user executable mapping and the supplied stack is a valid, writable,
   non-overlapping user range.
5. Map the thread's trapframe VA to its trapframe page (supervisor-only).
6. Initialize the user frame: `epc` to a user entry trampoline, `sp` to the
   aligned stack top, arguments in the ABI registers, `ra` to a user return
   trampoline, and kernel fields for the thread's kernel stack/current hart.
7. Initialize the kernel context to a `thread_forkret`-style first-run path.
   Commit group membership and set `RUNNABLE` last.
8. On any failure, undo mappings, reservations, references, allocated
   trapframe, and proc-slot state exactly once.

The user return trampoline calls `thread_exit(return_value)` if the user
function returns. A C wrapper linked into user programs can pass its trampoline
address to the kernel; do not set `ra` to an invalid address or assume that a
thread start routine never returns.

### `thread_exit`

1. Save the return value in the thread record and mark the thread non-runnable.
2. Release or mark owner-dead any kernel mutexes held by this TID (see mutex
   semantics below).
3. Wake joiners. Do not close shared descriptors, release the current
   directory, free the shared page table, or remove all group replacement
   records while other threads remain.
4. If this is the last live thread, complete process-group exit: close shared
   files/cwd once, reparent child groups, record process status/metrics, remove
   the group's page/swap metadata at the appropriate final cleanup boundary,
   and make the group waitable by its parent.
5. Enter the scheduler and never return.

`thread_join(tid, &retval)` may join only a joinable thread in the same group,
not itself. Under group synchronization, claim the target so two joiners
cannot reap it. Sleep on a target-specific channel while it is live. Once it
is a zombie, snapshot its return value, release spinlocks, copy the value to
user memory, then revalidate and reap its proc slot/trapframe mapping. On
copyout failure, release the join claim and leave the target joinable. Only
after a successful join may user code reuse/free the target's stack.

Process `wait()` remains distinct: it waits for a child process group to have
no live threads and then reaps the group. Thread TIDs are not PIDs and are
never accepted by `wait()` or `kill(pid)`.

## 7. System-call and user API design

Append syscall numbers without renumbering existing calls (`SYS_pagectl` is
currently 27). Update `kernel/syscall.h`, syscall declarations/table,
`NSYSCALL` and syscall-name reporting, `kernel/sysproc.c` or a dedicated
thread syscall file, `kernel/defs.h`, `user/user.h`, and `user/usys.pl`.

Suggested public user API:

```c
int thread_create(void (*start)(void *), void *arg,
                  void *stack, uint64 stack_size);
int thread_join(int tid, void **retval);
void thread_exit(void *retval) __attribute__((noreturn));
int gettid(void);

struct thread_mutex { int handle; };
int thread_mutex_init(struct thread_mutex *);
int thread_mutex_lock(struct thread_mutex *);
int thread_mutex_unlock(struct thread_mutex *);
int thread_mutex_consistent(struct thread_mutex *);
int thread_mutex_destroy(struct thread_mutex *);
```

Suggested kernel syscall ABI (the user `thread_create` wrapper supplies the
private return-trampoline address):

```c
thread_create_sys(uint64 entry, uint64 arg, uint64 stack_base,
                  uint64 stack_size, uint64 return_pc);
thread_join(int tid, uint64 retval_user_address);
thread_exit(uint64 retval);
gettid(void);
thread_mutex_init(uint64 user_mutex_address);
thread_mutex_lock(uint64 user_mutex_address);
thread_mutex_unlock(uint64 user_mutex_address);
thread_mutex_consistent(uint64 user_mutex_address);
thread_mutex_destroy(uint64 user_mutex_address);
```

Each takes no more than five syscall arguments, within the current
`argraw()` six-register limit. The user-level `thread_create` wrapper passes a
private user return trampoline (or arranges an equivalent startup frame). The
syscall validates all supplied user addresses and returns a positive TID or
`-1`. `thread_join` returns the joined TID or `-1`; a bad return-value pointer
must not reap the target. `thread_exit` never returns.

Keep kernel mutex objects in a bounded kernel table, scoped to the owning
thread group and referenced from the user `thread_mutex.handle`. This prevents
kernel code from retaining unvalidated user pointers as wait-channel objects.
Mutex APIs return `-1` for invalid handles, invalid ownership, or invalid
state; document the owner-death result separately.

## 8. Mutex design

Each kernel mutex record contains a short-held spinlock, group identity,
generation-safe handle, owner TID, state (`UNLOCKED`, `LOCKED`, or
`OWNER_DEAD`), and waiter count/channel. The lock protects only metadata; no
user copy, disk operation, allocation, or sleep occurs while it is held.

- `init`: allocate a free handle under the mutex-table lock; copy the handle
  to user memory after dropping kernel spinlocks. Roll back allocation if
  copyout fails.
- `lock`: validate the handle/group, then loop under the object lock. If
  unlocked, assign owner TID. If recursively locked by the same TID, return
  an error. If owned by another TID, register with `sleep_prepare(channel)`,
  release the mutex spinlock, sleep, and retry. This follows the repository's
  split sleep preparation pattern and avoids sleeping while holding a
  spinlock.
- `unlock`: require the current owner TID. Clear or transfer ownership under
  the object lock, release it, then wake waiters. An unrelated thread cannot
  unlock the mutex.
- `destroy`: succeed only when unlocked and with no waiters; invalidate the
  handle generation so stale copies cannot refer to a reused object.
- If an owner exits while holding a mutex, mark it owner-dead and wake
  waiters. The next locker acquires it and receives a distinct
  `OWNER_DIED` result; it repairs protected state and calls
  `thread_mutex_consistent()` before normal unlock. If it unlocks without
  making the mutex consistent, preserve owner-dead status for the next owner.
  This avoids silently leaving a permanently locked mutex or silently
  claiming protected data is consistent.

Use a documented lock order for group, scheduler, proc, VM, page-tracker, and
mutex locks. In particular, do not introduce a reverse path from a proc lock
to a group lock if creation/exit takes group then proc locks. Avoid holding a
spinlock across any operation that can fault or sleep. Wakeup and lock
acquisition ordering must be tested under concurrent lock/unlock and owner
exit.

## 9. Memory and resource cleanup

- Each proc slot owns its kernel context, fixed kernel stack slot, trapframe
  allocation, trapframe VA reservation, TID, and thread lifecycle state.
- The group/MM owns one page table, one size, all ordinary user mappings,
  replacement records and swap slots, process files, cwd, name, PID, and
  parent relationship.
- A thread exit drops only its thread resources after it is joined/reaped;
  shared resources remain until group-wide exit and wait cleanup.
- A group reference count covers live threads, joinable zombies, in-flight
  syscalls/creation, and the parent-visible zombie record. The MM cannot be
  freed until no thread can execute, no join operation depends on it, no
  page-fault/replacement operation holds a reference, and remote TLB shootdown
  acknowledgments have completed.
- Unmap a thread trapframe slot before freeing its backing page. Do not call
  current `proc_freepagetable()` once per thread: it unmaps a single fixed
  trapframe and frees the whole page table. Split thread-frame cleanup from
  final group-MM destruction.
- Final group cleanup removes all page records and releases every swap slot
  once, unmaps user pages and all trapframe slots, then frees page-table pages.
  Coordinate this with page pins, in-progress eviction/restoration, and
  concurrent exits.
- `fork` creates a new group/MM and uses the existing copy semantics once;
  it does not duplicate the parent's group pointer. A child process gets one
  initial thread and independent mappings/swap ownership.

## 10. `fork` and `exec`

For the first implementation, safely reject `fork()` and `exec()` when more
than one thread in the caller's group is live. Do not check the thread count
and then proceed without preventing a concurrent `thread_create`; mark the
group as in a fork/exec transition under group synchronization and block new
thread creation until commit or rollback.

- Single-threaded `fork()` keeps current behavior: allocate a new group and
  page table, copy resident and swapped user contents with the child's new
  group PID, duplicate file references and cwd, establish group parentage,
  then make the child's first thread runnable. No parent/child spinlock is
  held across potentially blocking `uvmcopy()`.
- `exec()` is allowed only with one live thread. Build the new image off to
  the side, including the shared trampoline and the caller's private
  trapframe mapping, then atomically replace the group's MM and reset the
  caller's trapframe. Remove old page/swap records only after commit; on
  failure, preserve the old image. Do not leave other threads returning into
  an unmapped old image.
- Group-wide `exit(status)` marks the group exiting, prevents new threads,
  kills/wakes all member threads, and waits for their execution contexts to
  reach safe cleanup before final group teardown. `thread_exit()` only exits
  the caller unless it is the last live thread.

## 11. Error handling and invariants

Reject invalid entry PCs, non-user or non-executable entry mappings, invalid,
unaligned, wrapping, undersized, non-writable or overlapping stacks, stale
TIDs, self-join, double join, cross-group join, invalid mutex handles, and
non-owner unlocks. Return errors without publishing a runnable proc slot or
leaking a TID reservation, trapframe, mapping, group reference, file reference,
stack reservation, or mutex handle.

Maintain these invariants:

1. Every `RUNNABLE`/`RUNNING` proc slot has a valid group/MM, unique TID,
   unique trapframe VA within its group, mapped trapframe page, initialized
   kernel context, and valid kernel stack.
2. A group has exactly one authoritative size and page table.
3. Only the group teardown path frees the shared page table or shared files.
4. A thread proc slot is not reused while any joiner, waiter, mutex owner
   record, page operation, or TID reference can still identify it.
5. No spinlock is held over user copy, page restoration, swap I/O, allocation
   that can evict, or sleeping.
6. A page-table mapping is not removed and its frame is not reused until
   every hart that may cache it has completed the required TLB invalidation.

## 12. Compatibility constraints and risks

### Scheduler accounting

The existing scheduler's selection policies naturally apply per thread, but
existing `schedcompare` results and process totals must retain process-group
semantics. Add clear group-level aggregation rather than counting every thread
as a process. Include tests with mixed priorities, equal-priority threads,
blocked threads, and multiple CPUs.

### TLB consistency

`kernel/vm.c` and the page-replacement implementation use local
`sfence.vma`; there is no existing remote shootdown protocol. With one shared
page table active on several harts, eviction, restoration, `sbrk`, exec, and
unmap can leave stale translations on another hart. Add address-space active
hart tracking plus an IPI/request-and-acknowledgment shootdown protocol before
allowing concurrent same-MM execution. Do not free/reuse a frame before all
relevant harts acknowledge. A temporary single-hart-per-MM restriction is a
possible staged fallback, but does not provide parallel execution within one
process.

### Page replacement owner lookup and page faults

`page.c` currently scans `proc[]` for one proc whose `pid` matches a tracking
record. Shared PIDs make this ambiguous. Replace this with a stable group/MM
lookup protected by references. Test concurrent faults to one swapped page,
eviction while another thread copies/uses a page, per-thread stack pages,
group exit during disk I/O, and swap-slot release exactly once.

### Trapframe slot reservation

The reserved top-of-user-space area changes the maximum legal `sbrk` size and
all checks currently bounded by `TRAPFRAME` (notably `sys_sbrk`, `growproc`,
exec stack construction, and user copy range validation). Update them
consistently and test the highest valid user address and overflow cases.

### Process-wide state and locks

Files, cwd, name, PID, kill state, parentage, exit status, memory size, and
wait/reparent semantics must be group-owned. Audit all `p->` process-wide
field accesses rather than adding duplicated aliases with unsynchronized
values. Preserve the existing `wait_lock`-before-process-lock rule and
`scheduler_lock`-before-proc-lock rule. Define and document how group locks
interact with each; do not hold group spinlocks across allocation, copy,
fault, disk I/O, or sleep.

### I/O and blocking syscalls

Threads may share file descriptors and current directory. Rely on or strengthen
the existing file/inode serialization for shared offsets, and ensure a
blocking read/write sleeps only the calling thread. Console, pipe, and
filesystem copies must never hold spinlocks while page faults or swap I/O can
block.

## 13. Implementation sequence

1. **Define identity and ownership:** introduce `thread_group`/`address_space`,
   TID allocation, group references, and a field-ownership/lock-order table.
   Keep existing one-thread processes behaviorally unchanged.
2. **Refactor process-wide state:** move PID parentage, memory, files, cwd,
   name, kill/exit state, and group counts to group/MM ownership. Adapt
   `getpid`, `kill`, `wait`, reparenting, statistics, and cleanup.
3. **Separate trapframe mapping:** reserve per-proc trapframe VAs, map/unmap
   them in a shared root, update size bounds, `prepare_return`, and trampoline
   dynamic `sscratch` access. Validate ordinary single-thread boot/syscalls
   before adding creation.
4. **Create and schedule threads:** implement per-thread initialization and
   first-return trampoline; add `thread_create`, `thread_exit`, `thread_join`,
   and `gettid`; use the existing scheduler and define join ownership.
5. **Make VM and page replacement group-aware:** refactor `sbrk`, faults,
   copy helpers, page tracking, swap restore/eviction owner lookup, pinning,
   fork copy, and teardown to use the group's MM. Add fault/eviction
   serialization and TLB shootdown before SMP shared-MM execution.
6. **Implement mutexes:** add kernel-managed group-scoped mutex handles,
   wait/wakeup loops, ownership validation, owner-death recovery, and user
   wrappers.
7. **Constrain fork/exec:** reject unsupported multithreaded operations with
   race-free transition barriers; preserve single-threaded behavior.
8. **Verify compatibility:** run targeted boot/single-process tests, then
   thread create/join/return and invalid arguments, mutex contention/owner
   death, blocking I/O, fork/exec constraints, page replacement and dirty
   restore, group exit/wait, multicore faults/TLB shootdown, and finally the
   existing `usertests`, `sysstat`, `schedcompare`, `pagetest`, and
   `pagecompare` commands.

## 14. Consistency check against this repository

The proposal preserves the existing scheduler's unit of dispatch (one proc
slot), the `swtch()` calling convention, fixed per-slot kernel stacks, and
existing scheduling policy selection. It explicitly replaces assumptions that
currently bind one proc slot to one PID, page table, user size, trapframe,
files, cwd, and process lifetime.

The per-thread trapframe scheme is compatible with the current trampoline
because `sscratch` is available at user trap entry, the trampoline is mapped
at a stable address in both address spaces, and supervisor-only mappings can
be read after switching to the shared user SATP. It requires coordinated
changes to both trampoline assembly and `prepare_return()`; changing only the
trapframe allocation or C structure would not work.

The shared-page-table proposal is compatible with the existing Sv39 VM and
page tracker only after the tracker resolves group PID to a stable shared MM,
all process-size limits reserve the trapframe slots, page updates synchronize
with concurrent faults, and remote TLB shootdown is implemented. Until those
conditions are met, multithreaded shared-MM execution on multiple harts is
unsafe and must not be enabled.
