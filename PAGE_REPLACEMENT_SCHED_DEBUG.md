# PAGE_REPLACEMENT_SCHED_DEBUG

## Finding

The exact root cause of `panic: sched locks` is **not established** by the
available source and test evidence alone.

The available runtime evidence proves only that PID 4 reached `sched()` in
`SLEEPING` state with `mycpu()->noff == 3`. A diagnostic run also reported
`wait_lock`, `p->lock`, and an additional nested lock state. The
page-tracker, swap, and physical-memory locks were reported not held.

This does not prove that `wait_lock` is the root cause. The current source
shows `kwait_internal()` releasing `wait_lock` before calling `sleep()`.
The invariant violation could instead come from an unmatched
acquire/release pair elsewhere, a stale trap frame, or a lock held by a caller
of `sleep()`/`sched()`.

The available evidence is therefore insufficient to name the exact
responsible function or line as fact.

## Relevant scheduler invariant

`sched()` in `kernel/proc.c` requires:

- the calling process holds only its own `p->lock`;
- `mycpu()->noff == 1`;
- interrupts are disabled;
- `p->state != RUNNING`;
- `intr_get()` is false.

Relevant code:

- `sched()` assertions: `kernel/proc.c:898-911`
- `swtch()` handoff: `kernel/proc.c:944-946`
- scheduler selection and context switch: `kernel/proc.c:781-886`
- spinlock acquire: `kernel/spinlock.c:15-31`
- release and `pop_off()`: `kernel/spinlock.c:33-58`,
  `kernel/spinlock.c:70-82`

An `acquire()` calls `push_off()` once. Its matching `release()` calls
`pop_off()` once. Therefore a process should enter `sched()` with `noff == 1`
only when the process lock is the sole remaining nested lock.

## Current functions

### scheduler()

`scheduler()` first enables interrupts and disables them again, then holds
`scheduler_lock` while selecting and claiming a runnable process. It acquires
`p->lock`, releases `scheduler_lock`, switches to the process, and holds
`p->lock` across the scheduler/process handoff.

Locations:

- selection loop: `kernel/proc.c:781-886`
- process claim and switch: `kernel/proc.c:837-886`

### sched()

`sched()` is the assertion boundary. It requires `p->lock`, `noff == 1`,
non-running state, and interrupts disabled.

Locations:

- `kernel/proc.c:898-911`

### yield()

`yield()` marks the process runnable and calls `sched()` after releasing
`scheduler_lock`.

Location:

- `kernel/proc.c:951-960`

The current implementation releases `scheduler_lock` before `sched()`, so it
does not itself explain `noff == 3`.

### sleep()

`sleep_prepare()` acquires and releases `p->lock`.

`sleep()` then acquires `p->lock`, sets `p->state = SLEEPING`, calls
`sched()`, and releases `p->lock` after it resumes.

Locations:

- `sleep_prepare()`: `kernel/proc.c:1001-1008`
- `sleep()`: `kernel/proc.c:1014-1024`

This produces the normal scheduler state for sleep:

1. `sleep_prepare()` balances `p->lock`;
2. `sleep()` acquires `p->lock`;
3. `sched()` sees `noff == 1`;
4. wakeup changes the process to runnable.

### kexit()

`kexit()` acquires `wait_lock`, reparents children, wakes the parent, acquires
`p->lock`, records exit state, releases `procstats_lock`, releases
`wait_lock`, and calls `sched()`.

Locations:

- `kexit()`: `kernel/proc.c:586-630`

The current sequence leaves `p->lock` as the sole process-lock scheduling
state after `wait_lock` is released. This is consistent with `sched()` if no
unmatched nested lock remains.

### kwait()

`kwait_internal()` acquires `wait_lock`, scans children, reaps zombies, and
sleeps if children remain.

Before calling `sleep()`, it explicitly releases `wait_lock`:

- `sleep_prepare(p)`: `kernel/proc.c:701`
- `release(&wait_lock)`: `kernel/proc.c:702`
- `sleep()`: `kernel/proc.c:703`

Therefore the current source does not support blaming `wait_lock` alone.
The earlier diagnostic evidence could show wait_lock still held, but that run
did not prove which acquire/release pair left it held or whether the diagnostic
state was stale.

## `usertests mem` path

The test:

1. forks a child;
2. repeatedly calls `malloc(10001)`;
3. stores one linked-list pointer in each allocation;
4. frees the allocations;
5. allocates 20 KiB;
6. frees it;
7. exits.

Location:

- `user/usertests.c:2068-2098`

The child can reach `sched()` through:

- timer `yield()`;
- `sleep()` for wait/disk/pipe operations;
- `kexit()`;
- or another process call that changes state.

The observed panic at PID 4, rather than proof of a specific page replacement
path, means the exact transition was not captured.

## Page Replacement custom-lock investigation

The custom Page Replacement locks are:

- `pagetracker.lock`
- `swap.lock`
- `kmem.lock`

Lock balance review:

- `pagetracker.lock` functions acquire/release under matching branches;
- `swap_alloc()` and `swap_free()` balance their lock acquisitions;
- `kalloc()` and `kfree()` balance `kmem.lock`;
- swap I/O happens after the slot lock is released;
- FIFO/LRU victim paths release `pagetracker.lock` before disk I/O;
- eviction PTE validation acquires `p->lock` and `pagetracker.lock`, and
  returns through matched release branches.

No static lock balance proves that every branch is correct. In particular,
early returns in nested eviction/restoration and process-cleanup code require
an exact branch-by-branch trace.

## Available runtime evidence

Available evidence establishes:

- `sched()` rejects `noff == 3`;
- the process is PID 4;
- the process is in `SLEEPING` state;
- `p->lock` and `wait_lock` were observed held in one diagnostic run;
- `pagetracker.lock`, `swap.lock`, and `kmem.lock` were observed not held;
- the same diagnostic state is not enough to identify the function that
  acquired the extra lock.

It does **not** establish:

- the exact acquire that left `wait_lock` held;
- whether `wait_lock` was acquired before or after the observed sleep;
- the exact stack or caller of `sched()`;
- whether a scheduling assertion was pre-existing or introduced by page
  replacement;
- whether disk I/O or swapping occurred at panic time;
- whether the p-lock count was already wrong before `sleep()`.

## Exact root cause status

No exact root cause can be established from the current source and output.

The evidence supports the following conclusion:

> PID 4 entered `sched()` while at least two nested locks and/or
> interrupt-disable nesting levels remained active, violating
> `noff == 1`.

It does not identify the exact unmatched lock pair.

## Recommended minimal fix

Do not guess or change lock order yet.

Before changing source, obtain one focused trace that records:

1. call function: `sleep`, `yield`, or `kexit`;
2. process PID and state;
3. `noff` before and after `sched()`;
4. held status of `p->lock`, `wait_lock`, `scheduler_lock`,
   `pagetracker.lock`, `swap.lock`, and `kmem.lock`;
5. one call stack or call-site identifier for `sched()`;
6. whether the process entered `sched()` from `kexit`, `sleep`, or `yield`;
7. page-fault/scause, if relevant.

The minimal fix should then address only the unmatched acquire/release or
wrong lock handoff at the recorded call site.

## Possible side effects

- Removing `wait_lock` too early could lose wait/wakeup synchronization.
- Removing `p->lock` too early could allow concurrent state changes.
- Changing `noff` handling could restore scheduler execution but hide an
  underlying unmatched lock.
- Holding the wrong lock across swap I/O could deadlock.
- Removing or weakening scheduler assertions could permit invalid process
  state and corrupt memory.

## Tests after diagnosis

After a single-site fix, run:

1. `usertests mem`
2. `usertests sbrkbasic`
3. `usertests sbrkmuch`
4. `usertests exitwait`
5. `usertests reparent`
6. `usertests forktest`
7. `pagetest fifo`
8. `pagetest lru`
9. `pagecompare`
10. `usertests -q`
