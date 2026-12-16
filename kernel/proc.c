#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "sysinfo.h"
#include "page.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

extern void forkret(void);
static void freeproc(struct proc *p);

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;
struct spinlock procstats_lock;
struct spinlock scheduler_lock;
struct scheduler_config scheduler_config;
static struct spinlock scheduler_stats_lock;
static struct sched_aggregate scheduler_aggregates[SCHED_ALGORITHM_COUNT];
static uint64 scheduler_stats_epochs[SCHED_ALGORITHM_COUNT];
static uint64 total_processes;
static uint64 completed_processes;
static uint64 cpu_busy_ticks;
static uint64 cpu_idle_ticks;
static uint64 context_switches;
static uint64 next_ready_sequence;

static uint64
sched_sat_add(uint64 a, uint64 b)
{
  if (b > ~0ULL - a)
    return ~0ULL;
  return a + b;
}

static uint64
sched_average(uint64 total, uint64 count)
{
  return count == 0 ? 0 : total / count;
}

// Reset policy metadata while p->lock is held. In particular, keep completed
// metrics intact while a process is a zombie; freeproc() calls this on reap.
static void
resetschedproc(struct proc *p)
{
  p->priority = SCHED_DEFAULT_PRIORITY;
  p->next_child_priority = -1;
  memset(&p->sched_stats, 0, sizeof(p->sched_stats));
}

// scheduler_lock and p->lock must be held, in that order.
static void
markrunnable(struct proc *p)
{
  uint64 now = r_time();

  if (!holding(&scheduler_lock) || !holding(&p->lock))
    panic("markrunnable locks");
  if (next_ready_sequence == ~0ULL)
    panic("ready sequence overflow");

  p->sched_stats.ready_sequence = ++next_ready_sequence;
  p->sched_stats.ready_since = now;
  if (!p->sched_stats.arrival_set) {
    p->sched_stats.arrival_time = now;
    p->sched_stats.arrival_set = 1;
  }
  p->state = RUNNABLE;
}

// Called from a timer trap with interrupts disabled.
int
sched_quantum_expired(void)
{
  struct cpu *c = mycpu();
  uint64 quantum_ticks;
  int expired = 0;

  acquire(&scheduler_lock);
  // FCFS skips timer yields; RR and Priority use the configured quantum.
  if (scheduler_config.algorithm == SCHED_ALG_RR ||
      scheduler_config.algorithm == SCHED_ALG_PRIORITY) {
    quantum_ticks =
        scheduler_config.time_quantum / SCHED_TIMER_INTERVAL;
    if (scheduler_config.time_quantum % SCHED_TIMER_INTERVAL)
      quantum_ticks++;
    if (quantum_ticks == 0)
      quantum_ticks = 1;
    expired = c->timer_interrupts - c->sched_quantum_start >= quantum_ticks;
  }
  release(&scheduler_lock);
  return expired;
}

int
sched_get_algorithm(void)
{
  int algorithm;

  acquire(&scheduler_lock);
  algorithm = scheduler_config.algorithm;
  release(&scheduler_lock);
  return algorithm;
}

int
sched_set_algorithm(int algorithm)
{
  if (algorithm != SCHED_ALG_RR && algorithm != SCHED_ALG_FCFS &&
      algorithm != SCHED_ALG_PRIORITY)
    return -1;

  acquire(&scheduler_lock);
  scheduler_config.algorithm = algorithm;
  release(&scheduler_lock);
  return 0;
}

int
sched_set_self_priority(int priority)
{
  struct proc *p = myproc();

  if (p == 0 || priority < SCHED_MIN_PRIORITY ||
      priority > SCHED_MAX_PRIORITY)
    return -1;

  acquire(&scheduler_lock);
  acquire(&p->lock);
  p->priority = priority;
  release(&p->lock);
  release(&scheduler_lock);
  return 0;
}

int
sched_set_next_child_priority(int priority)
{
  struct proc *p = myproc();

  if (p == 0 || priority < SCHED_MIN_PRIORITY ||
      priority > SCHED_MAX_PRIORITY)
    return -1;

  acquire(&p->lock);
  p->next_child_priority = priority;
  release(&p->lock);
  return 0;
}

void
cpu_tick_busy(void)
{
  __atomic_fetch_add(&cpu_busy_ticks, 1, __ATOMIC_RELAXED);
}

void
cpu_tick_idle(void)
{
  __atomic_fetch_add(&cpu_idle_ticks, 1, __ATOMIC_RELAXED);
}

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void
proc_mapstacks(pagetable_t kpgtbl)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    char *pa = kalloc();
    if (pa == 0)
      panic("kalloc");
    uint64 va = KSTACK((int)(p - proc));
    kvmmap(kpgtbl, va, (uint64)pa, PGSIZE, PTE_R | PTE_W);
  }
}

// initialize the proc table.
void
procinit(void)
{
  struct proc *p;

  initlock(&pid_lock, "nextpid");
  initlock(&wait_lock, "wait_lock");
  initlock(&procstats_lock, "procstats");
  initlock(&scheduler_lock, "scheduler");
  initlock(&scheduler_stats_lock, "scheduler_stats");

  // All supported policies use the ready-sequence process-table scan.
  scheduler_config.algorithm = SCHED_ALG_RR;
  scheduler_config.time_quantum = SCHED_DEFAULT_TIME_QUANTUM;
  next_ready_sequence = 0;
  memset(scheduler_aggregates, 0, sizeof(scheduler_aggregates));
  memset(scheduler_stats_epochs, 0, sizeof(scheduler_stats_epochs));

  for (p = proc; p < &proc[NPROC]; p++) {
    initlock(&p->lock, "proc");
    acquire(&p->lock);
    p->state = UNUSED;
    p->kstack = KSTACK((int)(p - proc));
    resetschedproc(p);
    release(&p->lock);
  }
  for (int i = 0; i < NCPU; i++) {
    cpus[i].timer_interrupts = 0;
    cpus[i].sched_quantum_start = 0;
  }
}

// Collect the centralized statistics snapshot.
// This snapshot is not globally atomic across subsystems: each subsystem is
// sampled under its own lock, while scheduling and allocation may continue.
// Fields are zeroed first so unavailable or zero-valued counters are never
// copied from uninitialized kernel memory.
void
getprocstats(struct sysinfo *info)
{
  struct proc *p;
  uint64 active = 0;
  uint64 running = 0;
  uint64 runnable = 0;
  uint64 sleeping = 0;
  uint64 zombies = 0;
  uint xticks;

  memset(info, 0, sizeof(*info));

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNING) {
      running++;
      active++;
    } else if (p->state == RUNNABLE) {
      runnable++;
      active++;
    } else if (p->state == SLEEPING) {
      sleeping++;
      active++;
    } else if (p->state == ZOMBIE) {
      zombies++;
    }
    release(&p->lock);
  }

  acquire(&procstats_lock);
  info->uptime = xticks;
  info->total_processes = total_processes;
  info->active_processes = active;
  info->completed_processes = completed_processes;
  info->running_processes = running;
  info->runnable_processes = runnable;
  info->sleeping_processes = sleeping;
  info->zombie_processes = zombies;
  release(&procstats_lock);

  uint64 busy = __atomic_load_n(&cpu_busy_ticks, __ATOMIC_RELAXED);
  uint64 idle = __atomic_load_n(&cpu_idle_ticks, __ATOMIC_RELAXED);
  uint64 switches =
      __atomic_load_n(&context_switches, __ATOMIC_RELAXED);
  info->total_cpu_time = busy + idle;
  info->cpu_idle_time = idle;
  info->context_switches = switches;
  info->cpu_utilization =
      info->total_cpu_time ? (busy * 100) / info->total_cpu_time : 0;
  getmemstats(info);
  getsyscallstats(info);
}

// Must be called with interrupts disabled,
// to prevent race with process being moved
// to a different CPU.
int
cpuid()
{
  int id = r_tp();
  return id;
}

// Return this CPU's cpu struct.
// Interrupts must be disabled.
struct cpu *
mycpu(void)
{
  int id = cpuid();
  struct cpu *c = &cpus[id];
  return c;
}

// Return the current struct proc *, or zero if none.
struct proc *
myproc(void)
{
  push_off();
  struct cpu *c = mycpu();
  struct proc *p = c->proc;
  pop_off();
  return p;
}

int
allocpid()
{
  int pid;

  acquire(&pid_lock);
  pid = nextpid;
  nextpid = nextpid + 1;
  release(&pid_lock);

  return pid;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
static struct proc *
allocproc(void)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED) {
      goto found;
    } else {
      release(&p->lock);
    }
  }
  return 0;

found:
  page_remove_process(p->pid);
  resetschedproc(p);
  p->pid = allocpid();
  p->state = USED;

  // Allocate a trapframe page.
  if ((p->trapframe = (struct trapframe *)kalloc()) == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // Set up new context to start executing at forkret,
  // which returns to user space.
  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  page_remove_process(p->pid);
  if (p->trapframe)
    kfree((void *)p->trapframe);
  p->trapframe = 0;
  if (p->pagetable)
    proc_freepagetable(p->pagetable, p->sz);
  p->pagetable = 0;
  p->sz = 0;
  p->pid = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  resetschedproc(p);
  p->state = UNUSED;
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t
proc_pagetable(struct proc *p)
{
  pagetable_t pagetable;

  // An empty page table.
  pagetable = uvmcreate();
  if (pagetable == 0)
    return 0;

  // map the trampoline code (for system call return)
  // at the highest user virtual address.
  // only the supervisor uses it, on the way
  // to/from user space, so not PTE_U.
  if (mappages(pagetable, TRAMPOLINE, PGSIZE, (uint64)trampoline,
               PTE_R | PTE_X) < 0) {
    uvmfree(pagetable, 0);
    return 0;
  }

  // map the trapframe page just below the trampoline page, for
  // trampoline.S.
  if (mappages(pagetable, TRAPFRAME, PGSIZE, (uint64)(p->trapframe),
               PTE_R | PTE_W) < 0) {
    uvmunmap(pagetable, TRAMPOLINE, 1, 0);
    uvmfree(pagetable, 0);
    return 0;
  }

  return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void
proc_freepagetable(pagetable_t pagetable, uint64 sz)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  uvmunmap(pagetable, TRAPFRAME, 1, 0);
  uvmfree(pagetable, sz);
}

// Set up first user process.
void
userinit(void)
{
  struct proc *p;

  p = allocproc();
  if (p == 0)
    panic("userinit: no process");
  initproc = p;

  p->cwd = namei("/");

  release(&p->lock);
  acquire(&scheduler_lock);
  acquire(&p->lock);
  markrunnable(p);
  acquire(&procstats_lock);
  total_processes++;
  release(&procstats_lock);
  release(&p->lock);
  release(&scheduler_lock);
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int
growproc(int n)
{
  uint64 sz;
  struct proc *p = myproc();

  sz = p->sz;
  if (n > 0) {
    if (sz + n > TRAPFRAME) {
      return -1;
    }
    if ((sz = uvmalloc(p->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    uint64 shrink_start = PGROUNDUP(sz + n);
    page_remove_range(p->pid, shrink_start, sz);
    sz = uvmdealloc(p->pagetable, sz, sz + n);
  }
  p->sz = sz;
  return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid, priority;
  struct proc *np;
  struct proc *p = myproc();

  acquire(&p->lock);
  priority = p->priority;
  if (p->next_child_priority >= SCHED_MIN_PRIORITY) {
    priority = p->next_child_priority;
    p->next_child_priority = -1;
  }
  release(&p->lock);

  // Allocate process.
  if ((np = allocproc()) == 0) {
    return -1;
  }

  // Keep the process reserved in USED state, but don't hold its lock
  // while copying memory, which may fault in swapped pages or block.
  release(&np->lock);

  // Copy user memory from parent to child.
  if (uvmcopy(p->pagetable, np->pagetable, p->sz,
              p->pid, np->pid) < 0) {
    acquire(&np->lock);
    freeproc(np);
    release(&np->lock);
    return -1;
  }

  acquire(&np->lock);
  np->sz = p->sz;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);
  np->priority = priority;

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  // increment reference counts on open file descriptors.
  for (i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      np->ofile[i] = filedup(p->ofile[i]);
  np->cwd = idup(p->cwd);

  safestrcpy(np->name, p->name, sizeof(p->name));

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  acquire(&scheduler_lock);
  acquire(&np->lock);
  markrunnable(np);
  acquire(&procstats_lock);
  total_processes++;
  release(&procstats_lock);
  release(&np->lock);
  release(&scheduler_lock);

  return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct proc *p)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent == p) {
      pp->parent = initproc;
      wakeup(initproc);
    }
  }
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void
kexit(int status)
{
  struct proc *p = myproc();

  if (p == initproc)
    panic("init exiting");

  // Close all open files.
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      fileclose(f);
      p->ofile[fd] = 0;
    }
  }

  begin_op();
  iput(p->cwd);
  end_op();
  p->cwd = 0;

  acquire(&wait_lock);

  // Give any children to init.
  reparent(p);

  // Parent might be sleeping in wait().
  wakeup(p->parent);

  acquire(&p->lock);

  p->xstate = status;
  p->sched_stats.completion_time = r_time();
  if (p->sched_stats.arrival_set)
    p->sched_stats.turnaround_time =
        p->sched_stats.completion_time - p->sched_stats.arrival_time;
  p->state = ZOMBIE;
  acquire(&procstats_lock);
  completed_processes++;
  release(&procstats_lock);
  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wait for a child to exit, optionally copying its scheduling metrics before
// the zombie slot is released.
static int
kwait_internal(uint64 addr, uint64 metrics_addr)
{
  struct proc *pp;
  int havekids, pid, xstate;
  struct sched_metrics metrics;
  struct proc *p = myproc();

  acquire(&wait_lock);

  for (;;) {
rescan:
    // Scan through table looking for exited children.
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent == p) {
        // make sure the child isn't still in exit() or swtch().
        acquire(&pp->lock);

        havekids = 1;
        if (pp->state == ZOMBIE) {
          // Snapshot everything needed before dropping the locks. The
          // destination may be swapped out, so copyout may block.
          pid = pp->pid;
          xstate = pp->xstate;
          if (metrics_addr != 0) {
            metrics.arrival_time = pp->sched_stats.arrival_time;
            metrics.first_execution_time =
                pp->sched_stats.first_execution_time;
            metrics.completion_time = pp->sched_stats.completion_time;
            metrics.cpu_execution_time =
                pp->sched_stats.cpu_execution_time;
            metrics.waiting_time = pp->sched_stats.waiting_time;
            metrics.response_time = pp->sched_stats.response_time;
            metrics.turnaround_time = pp->sched_stats.turnaround_time;
            metrics.context_switch_count =
                pp->sched_stats.context_switch_count;
          }

          release(&pp->lock);
          release(&wait_lock);

          if (addr != 0 &&
              copyout(p->pagetable, p->sz, addr, (char *)&xstate,
                      sizeof(xstate)) < 0)
            return -1;
          if (metrics_addr != 0 &&
              copyout(p->pagetable, p->sz, metrics_addr,
                      (char *)&metrics, sizeof(metrics)) < 0)
            return -1;

          // Reacquire and validate before reaping. The process-table slot
          // remains allocated while unlocked, and validation protects
          // against a changed parent or a concurrently reaped child.
          acquire(&wait_lock);
          acquire(&pp->lock);
          if (pp->pid != pid || pp->parent != p ||
              pp->state != ZOMBIE) {
            release(&pp->lock);
            goto rescan;
          }
          pp->parent = 0;
          freeproc(pp);
          release(&pp->lock);
          release(&wait_lock);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(p); //DOC: wait-sleep
    release(&wait_lock);
    sleep();
    acquire(&wait_lock);
  }
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int
kwait(uint64 addr)
{
  return kwait_internal(addr, 0);
}

int
kschedwait(uint64 status_addr, uint64 metrics_addr)
{
  if (metrics_addr == 0)
    return -1;
  return kwait_internal(status_addr, metrics_addr);
}

// Retrieve a stable aggregate snapshot or start a new accounting epoch for
// one policy. Reset is serialized with first dispatches.
int
kschedstats(int operation, int algorithm, uint64 stats_addr)
{
  struct sched_aggregate stats;
  struct proc *p;

  if (algorithm < SCHED_ALG_RR || algorithm >= SCHED_ALGORITHM_COUNT)
    return -1;

  if (operation == SCHEDSTATS_RESET) {
    acquire(&scheduler_lock);
    acquire(&scheduler_stats_lock);
    if (scheduler_stats_epochs[algorithm] == ~0ULL) {
      release(&scheduler_stats_lock);
      release(&scheduler_lock);
      return -1;
    }
    memset(&scheduler_aggregates[algorithm], 0,
           sizeof(scheduler_aggregates[algorithm]));
    scheduler_stats_epochs[algorithm]++;
    release(&scheduler_stats_lock);
    release(&scheduler_lock);
    return 0;
  }

  if (operation != SCHEDSTATS_GET || stats_addr == 0)
    return -1;

  acquire(&scheduler_stats_lock);
  stats = scheduler_aggregates[algorithm];
  release(&scheduler_stats_lock);

  stats.average_waiting_time =
      sched_average(stats.total_waiting_time, stats.completed_processes);
  stats.average_turnaround_time =
      sched_average(stats.total_turnaround_time, stats.completed_processes);
  stats.average_response_time =
      sched_average(stats.total_response_time, stats.completed_processes);

  p = myproc();
  if (p == 0 ||
      copyout(p->pagetable, p->sz, stats_addr, (char *)&stats,
              sizeof(stats)) < 0)
    return -1;
  return 0;
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
void
scheduler(void)
{
  struct proc *p, *selected;
  struct cpu *c = mycpu();
  uint64 oldest_sequence, now, waiting;
  int algorithm, selected_pid, selected_priority;

  c->proc = 0;
  for (;;) {
    // The most recent process to run may have had interrupts
    // turned off; enable them to avoid a deadlock if all
    // processes are waiting. Then turn them back off
    // to avoid a possible race between an interrupt
    // and wfi.
    intr_on();
    intr_off();

    acquire(&scheduler_lock);
    algorithm = scheduler_config.algorithm;
    selected = 0;
    oldest_sequence = ~0ULL;
    selected_pid = 0;
    selected_priority = SCHED_MIN_PRIORITY;
    for (p = proc; p < &proc[NPROC]; p++) {
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        int better = selected == 0;

        if (!better && algorithm == SCHED_ALG_PRIORITY &&
            p->priority != selected_priority)
          better = p->priority > selected_priority;
        else if (!better &&
                 p->sched_stats.ready_sequence != oldest_sequence)
          better = p->sched_stats.ready_sequence < oldest_sequence;
        else if (!better)
          better = p->pid < selected_pid;

        if (better) {
          selected = p;
          oldest_sequence = p->sched_stats.ready_sequence;
          selected_pid = p->pid;
          selected_priority = p->priority;
        }
      }
      release(&p->lock);
    }

    if (selected == 0) {
      release(&scheduler_lock);
      // nothing to run; stop running on this core until an interrupt.
      asm volatile("wfi");
      continue;
    }

    // scheduler_lock serializes selection; all transitions into RUNNABLE use
    // it too, so the selected process remains eligible until it is claimed.
    p = selected;
    acquire(&p->lock);
    if (p->state != RUNNABLE ||
        p->sched_stats.ready_sequence != oldest_sequence ||
        (algorithm == SCHED_ALG_PRIORITY &&
         p->priority != selected_priority)) {
      release(&p->lock);
      release(&scheduler_lock);
      continue;
    }

    now = r_time();
    if (!p->sched_stats.arrival_set)
      panic("scheduler: missing arrival");
    if (!p->sched_stats.aggregate_tracked) {
      acquire(&scheduler_stats_lock);
      p->sched_stats.aggregate_algorithm = algorithm;
      p->sched_stats.aggregate_epoch = scheduler_stats_epochs[algorithm];
      p->sched_stats.aggregate_tracked = 1;
      scheduler_aggregates[algorithm].total_processes =
          sched_sat_add(scheduler_aggregates[algorithm].total_processes, 1);
      release(&scheduler_stats_lock);
    }
    waiting = now - p->sched_stats.ready_since;
    p->sched_stats.waiting_time += waiting;
    if (!p->sched_stats.started) {
      p->sched_stats.first_execution_time = now;
      p->sched_stats.response_time =
          now - p->sched_stats.arrival_time;
      p->sched_stats.started = 1;
    }
    p->sched_stats.run_started = now;

    // One timer interval is the RR quantum. Runtime is measured separately.
    c->sched_quantum_start = c->timer_interrupts;
    p->state = RUNNING;
    c->proc = p;
    __atomic_fetch_add(&context_switches, 1, __ATOMIC_RELAXED);
    release(&scheduler_lock);

    // Switch to chosen process while holding p->lock. The process releases
    // and reacquires the lock as it leaves and returns to the scheduler.
    swtch(&c->context, &p->context);

    // Don't re-enable interrupts on release.
    mycpu()->intena = 0;

    // Process is done running for now and still holds p->lock.
    c->proc = 0;
    release(&p->lock);
  }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.
void
sched(void)
{
  int intena;
  struct proc *p = myproc();

  if (!holding(&p->lock))
    panic("sched p->lock");
  if (mycpu()->noff != 1)
    panic("sched locks");
  if (p->state == RUNNING)
    panic("sched RUNNING");
  if (intr_get())
    panic("sched interruptible");

  uint64 now = r_time();
  uint64 cpu_time = now - p->sched_stats.run_started;
  p->sched_stats.cpu_execution_time += cpu_time;
  // Start runnable waiting at the scheduler handoff, not inside yield().
  if (p->state == RUNNABLE)
    p->sched_stats.ready_since = now;
  p->sched_stats.context_switch_count++;

  acquire(&scheduler_stats_lock);
  if (p->state == ZOMBIE && p->sched_stats.aggregate_tracked &&
      p->sched_stats.aggregate_algorithm >= SCHED_ALG_RR &&
      p->sched_stats.aggregate_algorithm < SCHED_ALGORITHM_COUNT &&
      p->sched_stats.aggregate_epoch ==
          scheduler_stats_epochs[p->sched_stats.aggregate_algorithm]) {
    struct sched_aggregate *stats =
        &scheduler_aggregates[p->sched_stats.aggregate_algorithm];

    stats->completed_processes =
        sched_sat_add(stats->completed_processes, 1);
    stats->total_waiting_time =
        sched_sat_add(stats->total_waiting_time, p->sched_stats.waiting_time);
    stats->total_turnaround_time = sched_sat_add(
        stats->total_turnaround_time, p->sched_stats.turnaround_time);
    stats->total_response_time =
        sched_sat_add(stats->total_response_time, p->sched_stats.response_time);
    stats->total_cpu_execution_time = sched_sat_add(
        stats->total_cpu_execution_time, p->sched_stats.cpu_execution_time);
    stats->total_context_switches = sched_sat_add(
        stats->total_context_switches, p->sched_stats.context_switch_count);
  }
  release(&scheduler_stats_lock);

  intena = mycpu()->intena;
  swtch(&p->context, &mycpu()->context);
  mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void
yield(void)
{
  struct proc *p = myproc();

  acquire(&scheduler_lock);
  acquire(&p->lock);
  markrunnable(p);
  release(&scheduler_lock);
  sched();
  release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void
forkret(void)
{
  extern char userret[];
  static int first = 1;
  struct proc *p = myproc();

  // Still holding p->lock from scheduler.
  release(&p->lock);

  if (first) {
    first = 0;

    // File system initialization must be run in the context of a
    // regular process (e.g., because it calls sleep), and thus cannot
    // be run from main().
    fsinit(ROOTDEV);

    // We can invoke kexec() now that file system is initialized.
    // Put the return value (argc) of kexec into a0.
    p->trapframe->a0 = kexec("/init", (char *[]){"/init", 0});
    if (p->trapframe->a0 == -1) {
      panic("exec");
    }
  }

  // return to user space, mimicing usertrap()'s return.
  prepare_return();
  uint64 satp = MAKE_SATP(p->pagetable);
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// Register current process as waiting for wakeups on chan.
void
sleep_prepare(void *chan)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (chan == 0)
    panic("sleep_prepare: zero chan");
  p->chan = chan;
  release(&p->lock);
}

// Put the thread to sleep.  Assumes sleep_prepare() was called before.
// If the channel registered by sleep_prepare() has been woken up in
// the meantime, do not go to sleep, and instead return immediately.
void
sleep(void)
{
  struct proc *p = myproc();

  acquire(&p->lock);
  if (p->chan != 0) {
    p->state = SLEEPING;
    sched();
  }
  release(&p->lock);
}

// Wake up all processes sleeping on channel chan.
void
wakeup(void *chan)
{
  struct proc *p;

  acquire(&scheduler_lock);
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->chan == chan) {
      // If the process is waiting for wakeups on this channel,
      // signal that the wakeup happened by clearing p->chan.
      p->chan = 0;

      // If this waiting process has gotten so far as to actually
      // go to sleep, also set it back to RUNNING.
      if (p->state == SLEEPING) {
        markrunnable(p);
      }
    }
    release(&p->lock);
  }
  release(&scheduler_lock);
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int
kkill(int pid)
{
  struct proc *p;

  if (pid == 0)
    return -1;

  acquire(&scheduler_lock);
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        markrunnable(p);
      }
      release(&p->lock);
      release(&scheduler_lock);
      return 0;
    }
    release(&p->lock);
  }
  release(&scheduler_lock);
  return -1;
}

void
setkilled(struct proc *p)
{
  acquire(&p->lock);
  p->killed = 1;
  release(&p->lock);
}

int
killed(struct proc *p)
{
  int k;

  acquire(&p->lock);
  k = p->killed;
  release(&p->lock);
  return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int
either_copyout(int user_dst, uint64 dst, void *src, uint64 len)
{
  struct proc *p = myproc();
  if (user_dst) {
    return copyout(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove((char *)dst, src, len);
    return 0;
  }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int
either_copyin(void *dst, int user_src, uint64 src, uint64 len)
{
  struct proc *p = myproc();
  if (user_src) {
    return copyin(p->pagetable, p->sz, dst, src, len);
  } else {
    memmove(dst, (char *)src, len);
    return 0;
  }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void
procdump(void)
{
  static char *states[] = {
    // clang-format off
    [UNUSED]    = "unused",
    [USED]      = "used",
    [SLEEPING]  = "sleep ",
    [RUNNABLE]  = "runble",
    [RUNNING]   = "run   ",
    [ZOMBIE]    = "zombie"
    // clang-format on
  };
  struct proc *p;
  char *state;

  printk("\n");
  for (p = proc; p < &proc[NPROC]; p++) {
    if (p->state == UNUSED)
      continue;
    if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
      state = states[p->state];
    else
      state = "???";
    printk("%d %s %s", p->pid, state, p->name);
    printk("\n");
  }
}
