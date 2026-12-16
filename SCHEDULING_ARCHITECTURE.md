# Module 2 Scheduling Architecture

## Status and scope

This document specifies the design for comparing Round Robin (RR), First Come
First Served (FCFS), and Priority Scheduling in this xv6 repository. The
ready-sequence scheduler, RR, FCFS, Priority selection, metrics interfaces,
and user-space comparison workflow are implemented. `schedcompare` is the
user-facing command and delegates to the shared `schedbench` comparison
engine; `schedwait` returns completed-child metrics before reaping.

The scheduler in `kernel/proc.c` scans the fixed `proc[]` table and selects by
ready sequence rather than raw array order. Timer interrupts cause a running
process to yield in RR mode; FCFS handles timer interrupts without yielding.
Priority mode also yields at its configured quantum. All three policies retain
xv6's process states, locks, scheduler-to-process lock handoff, and
`swtch()`-based context switching.

The intended comparison is a single selected policy per workload run. Policy
changes during a measured run are unsupported by the benchmark procedure.
Priority assignment exists only to define comparison workload classes; this
does not add a separate process monitor or general-purpose `nice` utility.

## Chosen policy semantics

| Policy | Selection order | Timer behavior |
| --- | --- | --- |
| RR | Oldest ready-sequence first. A process whose slice expires returns to the tail. | Preempt after one local timer interval: `1,000,000` `time` counter units, described in `trap.c` as about a tenth of a second. |
| FCFS | Oldest ready-sequence first; PID is a deterministic fallback. | Non-preemptive: timer interrupts are handled, but do not yield a running process. Blocking, exit, and other required state transitions still relinquish the CPU. |
| Priority | Higher priority first; oldest ready-sequence first among equal priorities; PID is the final fallback. | Preempt after the same one-interval quantum. Equal-priority processes therefore receive RR-style service. |

Priority is a small integer in the inclusive range 0–3, with 3 highest.
Ordinary processes default to priority 1. The benchmark assigns workers fixed
priority classes; the parent configures each child's class before `fork()`,
and the kernel applies that override before the child becomes `RUNNABLE`.
Priority does not affect RR or FCFS selection.
There is no aging in the baseline comparison: lower-priority processes can
starve while higher-priority work remains runnable. This is an intentional
baseline characteristic, not an accidental fairness guarantee.

The RR quantum is deliberately fixed to the existing timer interval rather
than introducing a second timer or configurable quantum. On each hart, count
timer events for the process currently running there; yield when the count
reaches one. Reset the per-CPU count on dispatch. This uses timer interrupts
on every hart and avoids treating CPU-0-only `ticks` as per-process CPU
service. It also avoids changing the meaning of Module 1's global counters.

For FCFS, a process receives its initial ready order when it first becomes
`RUNNABLE`. Timer events do not change that order because FCFS does not
preempt. If a running process voluntarily yields, it becomes ready again at
the tail. A process that sleeps leaves the ready set; when it wakes, it gets a
new ready order. Exit removes it permanently. Thus FCFS is non-preemptive
between blocking/yield/exit events; it is not allowed to monopolize a CPU
because xv6's timer handler still runs, but a CPU-bound process is not
descheduled by that timer.

## Kernel data model

Add a shared `kernel/sched.h` for policy IDs, control operation IDs, and the
user-visible metrics structure. User programs may include this header using
the repository's existing `kernel/...` include convention.

Add the following per-process fields to `struct proc` in `kernel/proc.h`:

- `priority`: 0–3; initialized to 1. A child inherits its parent's value unless
  the parent configures a next-child override, which `kfork()` applies before
  the child becomes `RUNNABLE`.
- `next_child_priority`: one-shot optional override consumed by `kfork()` and
  copied into the child before it becomes `RUNNABLE`; otherwise priority is
  inherited from the parent.
- `ready_sequence`: unique, monotonically increasing sequence assigned whenever
  the process enters `RUNNABLE`. It provides FIFO order for RR and FCFS and an
  equal-priority tie-break for Priority.
- `arrival_time`: timestamp of the process's first transition to `RUNNABLE`.
- `ready_since`: timestamp of the current ready interval.
- `first_execution_time`: set on the first dispatch.
- `run_started`: timestamp of the current CPU interval.
- `cpu_execution_time`, `waiting_time`, and `context_switch_count`: accumulated
  metrics.
- A flag indicating whether the process has ever been dispatched.

Use the RISC-V `r_time()` counter for timestamps. Store values in its raw
counter units and label/report them as such; do not imply that they are xv6
logical ticks or milliseconds. `exec()` keeps the process's identity and does
not reset its scheduling history. `freeproc()` resets all Module 2 fields.
Fork initializes a fresh metrics record for the child, while inheriting the
priority value.

Add per-CPU RR quantum usage to `struct cpu` in `kernel/proc.h`. The current
process is already CPU-local as `cpus[].proc`; do not add a second ownership
mechanism.

The process table is fixed at `NPROC = 64`. To avoid introducing queue-link
membership and stale-node failure modes, select candidates by scanning this
table and comparing their policy keys. A per-process ready sequence supplies
queue order without a linked run queue.

## Scheduler synchronization and selection

Add one scheduler-state lock protecting the selected policy, ready-sequence
counter, and the selection operation. The sequence counter is incremented
under this lock, making ready order unique and deterministic. The scheduler
holds this lock while scanning and claiming a candidate, but releases it before
`swtch()`.

The scheduler lock must be acquired before a process lock wherever both are
needed. Candidate selection acquires the scheduler lock, scans processes while
acquiring one `p->lock` at a time, chooses the best eligible process, marks it
`RUNNING` under its process lock, sets `c->proc`, then releases the scheduler
lock while retaining `p->lock` for the existing context-switch handoff.
After the process switches back, the scheduler releases `p->lock` before
starting another selection.

All transitions into `RUNNABLE` must assign `ready_sequence` and `ready_since`
under this same ordering: scheduler lock, then process lock. This includes
`userinit()`, `kfork()`, `yield()`, `wakeup()`, and the sleeping-process path in
`kkill()`. Transitions out of `RUNNABLE` must be serialized with selection.
Centralize these operations in small helpers so an enqueue cannot omit
metadata initialization.

Sleeping and zombie processes are never candidates. A currently running
process is not in the ready set. Existing `p->lock` protection of process
state remains in force. Do not hold the scheduler lock over `swtch()`, sleep,
or a blocking operation. `sched()` must continue to be called with only the
process lock held, interrupts disabled, and the existing `noff == 1`
invariant satisfied.

The lock order must be checked against existing `wait_lock`, `tickslock`, and
`procstats_lock` call sites. In particular, `wait_lock` may already be held
when `wakeup()` is called; the scheduler lock must never be acquired and then
used to acquire `wait_lock`. Selection must not acquire statistics locks.
Audit every state-transition path before implementation rather than adding
the scheduler lock only to the selection loop.

The selected algorithm is protected by the scheduler lock. A policy change
updates it atomically; an already-running process is not forcibly moved. Each
CPU uses the new value at its next scheduling or timer-policy check, while an
in-flight decision may finish under the value it already read. This is safe
for kernel scheduling, but can mix semantics within a measured workload. The
benchmark must change policy only between runs and keep it fixed until all
workers have completed and been reaped.

## Algorithm integration points

### RR

Replace implicit table-scan order with explicit ready order: select the
runnable process with the smallest `ready_sequence`; break any impossible duplicate
sequence with PID. On timer expiry, the process transitions back to
`RUNNABLE`, receives a new sequence, and is placed logically at the tail.
Newly forked and woken processes enter at the tail as well.

In `trap.c`, retain timer handling and yield for RR when the per-CPU quantum
expires. Timer interrupts before expiry update the per-CPU counter but do not
yield. Reset the counter when the scheduler dispatches a process. RR shares
CPU time approximately equally among continuously runnable processes on a
CPU; sleep, blocking, different numbers of runnable workers, kernel work, and
multicore execution affect observed shares.

### FCFS

Use the smallest `ready_sequence` among runnable processes. Assign a new sequence
on initial readiness, wakeup, or voluntary re-entry into the ready set. Use
PID only as a deterministic fallback, not as the primary arrival order.

In both `usertrap()` and `kerneltrap()`, continue acknowledging and scheduling
the next timer interrupt, but skip the timer-triggered `yield()` while FCFS is
selected. A process then runs until it blocks, exits, or voluntarily yields.
Interrupts still service devices and timer state; the timer is not a
descheduling event in FCFS mode.

This is non-preemptive FCFS per running CPU. On multiple CPUs, selection and
dispatch starts are serialized by the scheduler lock, but already-dispatched
processes run concurrently. Therefore, global ready order determines dispatch
order, not completion order or exclusive CPU ownership. A CPU-bound job can
occupy one core until it blocks or exits.

### Priority

Choose the runnable process with greatest priority. Among equal-priority
processes, choose the smallest `ready_sequence`; on quantum expiry, assign a new
sequence so a peer at the same priority can run first. A newly runnable
equal-priority process joins behind existing peers.

Timer preemption uses the same fixed quantum as RR. A higher-priority process
that becomes runnable waits until the current slice expires (or the running
process blocks/yields); this is **quantum-preemptive**, not immediate
priority-preemptive scheduling. That choice reuses xv6's existing timer
preemption model and gives a clear comparison with RR. If immediate
preemption is later required, it needs an explicit remote/local reschedule
mechanism and is outside this design.

No aging is applied in the comparison baseline. Equal-priority fairness is
provided by ready-sequence rotation; fairness across different priorities is
not guaranteed.

## Metrics

All process timing values use `r_time()` units:

| Metric | Definition |
| --- | --- |
| Arrival time | Timestamp of the first transition to `RUNNABLE`. |
| First execution time | Timestamp of the first scheduler dispatch. |
| Completion time | Timestamp when `kexit()` commits the process to `ZOMBIE`, after resource cleanup. |
| CPU execution time | Sum of elapsed `r_time()` intervals from each dispatch until the process switches back to the scheduler. Includes its user and kernel execution and trap handling; excludes sleeping and time while another process runs. |
| Waiting time | Sum of intervals spent `RUNNABLE`: add `now - ready_since` on each dispatch. Sleeping/blocking time is excluded. |
| Response time | `first_execution_time - arrival_time`. |
| Turnaround time | `completion_time - arrival_time`; includes ready, running, and sleeping/blocking time. |
| Context-switch count | Number of times the process switches out to the scheduler after running, incremented in `sched()` immediately before the process-to-scheduler `swtch()`. Includes the final switch on exit; does not count the first dispatch as a switch-out. |

The first dispatch sets `first_execution_time` and starts the first CPU
interval. Each call to `sched()` accounts for the end of that interval and
increments the process's switch-out count. The transition to `ZOMBIE` records
completion. All these per-process updates occur while holding `p->lock`.
`ready_since` is refreshed on every transition to `RUNNABLE` and reset at the
scheduler handoff when yielding, so runnable wait excludes switch-out
bookkeeping; `arrival_time` is set only once.

Do not repurpose Module 1's `context_switches`: it increments at scheduler
dispatch, including first dispatch, and is a global counter. Module 2's
per-process switch-out count has a distinct definition. Per-algorithm
aggregates are separate Module 2 counters and are built from completed
process records.

## System-call design and implementation status

`schedctl(operation, value)` is implemented with these operations:

- `SCHEDCTL_GET_ALGORITHM`: return the current RR, FCFS, or Priority policy.
- `SCHEDCTL_SET_ALGORITHM`: accept RR, FCFS, or Priority; reject other values
  with `-1`.
- `SCHEDCTL_SET_SELF_PRIORITY`: accept priorities 0–3 and set only the calling
  process's comparison priority. This is a workload-control operation, not a
  separate process-management utility.
- `SCHEDCTL_SET_NEXT_CHILD_PRIORITY`: accept priorities 0–3 and apply the
  value to the next child created by the calling process. `kfork()` consumes
  this override while copying the parent's scheduling metadata, before the
  child is made runnable. The parent's own scheduling priority is unchanged.

`schedwait(status_ptr, metrics_ptr)` is implemented as an additive wait/reap
call. `status_ptr` may be null; the metrics pointer is required and validated.
Completed metrics are copied while the child is still a locked zombie and
before its slot is freed. A copyout failure returns an error without reaping
the child.

`schedstats(operation, algorithm, stats_ptr)` provides per-algorithm aggregate
statistics:

- `SCHEDSTATS_GET` copies a stable `struct sched_aggregate` snapshot to user
  memory. It contains total and completed process counts, sums for completed
  processes' waiting, turnaround, response, CPU, and switch-out metrics, and
  integer averages for waiting, turnaround, and response time.
- `SCHEDSTATS_RESET` clears only the specified policy's totals and begins a
  new accounting epoch. It takes no output pointer.

The total-process count includes processes first dispatched under that
algorithm during the current epoch. Completed counts and metric totals include
only those processes that also complete within that epoch. Each process is
tagged with the selected policy and epoch at its first dispatch; a completion
after a reset is excluded from the new epoch. Reset is serialized with first
dispatch, so a workload should reset its policy immediately before launching
workers and retrieve the aggregate after reaping them. Keep one policy active
for the full workload: if policy switching occurs mid-process, its metrics
remain attributed to the policy selected at first dispatch.

Aggregate totals use saturating unsigned 64-bit addition. Average values are
integer counter units, truncated toward zero; an empty aggregate reports zero
averages. The underlying clock is the RISC-V time counter described above.

Existing `wait()` and Module 1 system-call behavior remain unchanged.
`SYS_schedctl = 24`, `SYS_schedwait = 25`, and `SYS_schedstats = 26` are
registered in `syscall.c`, declared in `user/user.h`, and generated through
`user/usys.pl`. The Module 1 syscall-statistics bound and labels include all
three appended calls.

The user command `schedctl [get|rr|fcfs|priority]` displays or changes the
active policy, verifies a successful change, and reports errors. A change
takes effect at subsequent scheduling decisions; use it between benchmark
workloads to avoid mixing policy measurements.

**Module 1 integration impact:** `kernel/sysinfo.h` now defines `NSYSCALL` as
27, and Module 1's syscall-statistics arrays and user display tables include
the `schedctl`, `schedwait`, and `schedstats` indices. These are additive
compatibility changes; existing statistics meanings and fields remain
unchanged.

## User-space interface and workload comparison

The `schedctl` selector/status command is implemented. It reports the active
policy or accepts `rr`, `fcfs`, or `priority` to switch policies. The
`schedbench` comparison engine and `schedcompare` user command are implemented
and registered in `UPROGS`. `schedcompare` lists the available algorithms and
compares all three using the same workload; it accepts the same scenario and
trial arguments as `schedbench`. With no arguments the engine runs every
scenario once; `[trials]` repeats all scenarios, and `[scenario|all] [trials]`
selects one scenario or all scenarios. Trial counts are validated in the
range 1–5. Results are printed in a metric-by-policy table, timing values are
identified as raw RISC-V time-counter units, and best timing results are
identified independently; context-switch counts are reported without a
combined winner.

At session start and before each policy run, `schedbench` uses the existing
read-only `sysinfo()` snapshot to require the normal idle console baseline:
three active processes (init, shell, and schedbench), with the two ancestors
sleeping and schedbench the sole running-or-runnable process. This allows for a
concurrent state snapshot around a scheduler handoff. It refuses to start or
continue if another active process is present.

The shared fixed workload definitions in `user/schedwork.h` provide:

- `small`: three short CPU-bound workers.
- `durations`: three workers with different fixed iteration counts.
- `arrivals`: four equal-work workers; the first two are launched together
  and the remaining workers are launched after one-tick delays.
- `cpu`: four simultaneous, longer CPU-bound workers.
- `priority`: four equal-work workers assigned priorities 3, 2, 1, and 0.

Each scenario is executed sequentially under RR, FCFS, and Priority, using
the same job definitions for each policy and trial:

1. Select the policy with `schedctl`; check the return value.
2. Reset that policy's aggregate with `schedstats(SCHEDSTATS_RESET, policy,
   0)` immediately before launching the workload.
3. Fork each worker according to its fixed iteration count and arrival delay.
   The parent configures the child's priority before `fork()`, so the worker
   has its intended priority before its first dispatch. The scheduler uses it
   only under Priority.
4. Reap every created worker with `schedwait()`, checking its exit status and
   recording its metrics by job ID.
5. After all workers for the policy have exited and been reaped, retrieve its
   aggregate using `schedstats(SCHEDSTATS_GET, policy, &stats)` and preserve
   the per-job and aggregate results separately for that policy.
6. Once all three policies complete, print the three result sets together and
   identify the best waiting, turnaround, response, and average CPU execution
   times independently. Report context-switch totals separately; do not
   combine metrics into a single score.

CPU work is a finite deterministic iteration loop, not a wall-clock deadline.
The arrival scenario uses `pause()` only between process creation events. A
worker's measured metrics cover its whole process lifetime, beginning when
it first becomes runnable. On any partial creation or worker failure,
`schedbench` drains and reaps created children and restores the policy active
before it started.

Run `usertests schedworkloads` to verify worker completion, controlled
arrival ordering, and equivalent repeated workload parameters. Results are
printed with scenario, policy, trial, and job labels; aggregates are retrieved
before the next policy/workload reset.

The command itself, init, and shell are also processes in the existing xv6
system. Their work can affect scheduling even if their metrics are not
included in the worker results. For repeatable comparisons, use the same
controlled boot and launch procedure for each policy; record `CPUS` and
whether the run is single-CPU or multicore. Single-CPU runs provide the
clearest policy comparison. Multicore runs are valid but measure concurrent
dispatch behavior as well.

## Expected implementation surfaces

- `kernel/proc.h`: per-process policy/metrics fields and per-CPU quantum
  state.
- `kernel/proc.c`: initialize/reset metadata; assign ready sequence on every
  runnable transition; policy selection; timing updates; per-policy aggregate
  epochs; scheduler lock and `schedwait()` reap behavior.
- `kernel/trap.c`: conditional timer yields for RR/Priority; no timer-driven
  yield under FCFS; per-CPU RR quantum accounting.
- `kernel/defs.h` and a new `kernel/sched.h`: declarations, policy IDs, and
  metrics structure.
- `kernel/sysproc.c`, `kernel/syscall.h`, `kernel/syscall.c`: syscall
  handlers, IDs, and dispatch registration for policy selection, metrics
  retrieval, and aggregate statistics.
- `user/user.h`, `user/usys.pl`: user declarations and generated stubs.
- `user/schedctl.c` and `Makefile`: user-facing policy selection and status.
- `user/schedbench.c`, `user/schedwork.h`, and `Makefile`: fixed workload
  definitions, process creation/reaping, and per-policy results.
- `kernel/sysinfo.h`, `user/sysstat.c`, `user/sysinfo.c`: extend Module 1's
  syscall-statistics bound and labels for appended calls without changing
  existing values or semantics.
- `user/schedbench.c` and `Makefile`: comparison workload and filesystem
  registration.

## Limitations and unresolved extensions

- `r_time()` reads the RISC-V `time` CSR, with one counter unit as its
  resolution. The counter's frequency is platform-specific and the kernel
  does not convert it to seconds; RR's timer interval is 1,000,000 counter
  units. Report raw units unless the platform timebase is independently
  calibrated.
- RR's one-interval quantum is a deliberate fixed design choice. Making it
  configurable would require a validated configuration API and a new policy
  for whether a changed quantum affects already-running slices.
- FCFS's non-preemptive behavior can reduce responsiveness and let a CPU-bound
  job occupy a core for a long time. This is inherent in the selected FCFS
  semantics.
- Priority has no aging, and lower-priority starvation is possible by design.
- Multicore dispatch order is serialized, but execution overlaps. Results
  from SMP runs should not be presented as single-CPU FCFS or equal-share
  guarantees.
- `r_time()` includes kernel execution while a process owns the CPU. The
  metrics are process-associated CPU intervals, not user-mode-only time.
- Module 1's global CPU and context-switch statistics remain separate from
  Module 2's per-process measurements; they are not substitutes for them.
