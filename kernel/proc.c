#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "sysinfo.h"
#include "page.h"
#include "sleeplock.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;
static uint64 nexttid = 1ULL << 30;
static struct spinlock tid_lock;

#define NTHREAD_MUTEX 64
struct thread_mutex_entry {
  int in_use;
  int handle;
  struct thread_group *group;
  uint64 owner_tid;
  int locked;
};

static struct thread_mutex_entry thread_mutexes[NTHREAD_MUTEX];
static struct spinlock thread_mutex_lock;
static uint64 next_mutex_handle = 1;

extern void forkret(void);
static void freeproc(struct proc *p);
static void proc_exit(int, uint64) __attribute__((noreturn));

extern char trampoline[]; // trampoline.S

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent_group.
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
  initlock(&tid_lock, "nexttid");
  initlock(&wait_lock, "wait_lock");
  initlock(&procstats_lock, "procstats");
  initlock(&scheduler_lock, "scheduler");
  initlock(&scheduler_stats_lock, "scheduler_stats");
  initlock(&thread_mutex_lock, "thread_mutex");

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

static uint64
alloctid(int pid)
{
  uint64 tid;

  acquire(&tid_lock);
  if (nexttid > 0x7fffffffULL) {
    release(&tid_lock);
    return 0;
  }
  if (nexttid == (uint64)pid)
    nexttid++;
  if (nexttid > 0x7fffffffULL) {
    release(&tid_lock);
    return 0;
  }
  tid = nexttid++;
  release(&tid_lock);

  return tid;
}

// Reserve an UNUSED process slot and allocate its thread-private resources.
static struct proc *
allocproc_slot(void)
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
  resetschedproc(p);
  p->pid = 0;
  p->tid = 0;
  p->state = USED;
  p->sz = 0;
  p->pagetable = 0;
  p->group = 0;
  p->address_space = 0;
  p->parent_group = 0;
  p->trapframe_va =
      TRAMPOLINE - ((uint64)(p - proc) + 1) * PGSIZE;
  p->trapframe_mapped = 0;
  p->thread_next = 0;
  p->thread_active = 0;
  p->join_claimed = 0;
  p->exit_value = 0;
  p->user_stack_start = 0;
  p->user_stack_end = 0;
  p->chan = 0;
  p->killed = 0;
  p->name[0] = 0;
  p->trapframe = (struct trapframe *)kalloc();
  if (p->trapframe == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  memset(&p->context, 0, sizeof(p->context));
  p->context.ra = (uint64)forkret;
  p->context.sp = p->kstack + PGSIZE;
  return p;
}

// Allocate a process slot with an independent process group and address space.
// Returns with p->lock held.
static struct proc *
allocproc(void)
{
  struct proc *p = allocproc_slot();

  if (p == 0)
    return 0;
  p->pid = allocpid();
  p->tid = alloctid(p->pid);
  if (p->tid == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  p->thread_active = 1;

  p->group = (struct thread_group *)kalloc();
  if (p->group == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  memset(p->group, 0, PGSIZE);
  initlock(&p->group->lock, "thread_group");
  initlock(&p->group->address_space.lock, "address_space");
  p->group->pid = p->pid;
  p->group->leader = p;
  p->group->threads = p;
  p->group->active_threads = 1;
  p->group->references = 1;
  p->group->address_space.references = 1;
  p->address_space = &p->group->address_space;
  p->group->address_space.vm_lock =
      (struct sleeplock *)kalloc();
  if (p->group->address_space.vm_lock == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  initsleeplock(p->group->address_space.vm_lock, "address_space_vm");

  // An empty user page table.
  p->pagetable = proc_pagetable(p);
  if (p->pagetable == 0) {
    freeproc(p);
    release(&p->lock);
    return 0;
  }
  p->trapframe_mapped = 1;
  p->address_space->pagetable = p->pagetable;
  p->address_space->sz = 0;

  return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
static void
freeproc(struct proc *p)
{
  struct thread_group *group = p->group;
  struct trapframe *trapframe = p->trapframe;
  struct sleeplock *vm_lock = 0;
  uint64 trapframe_va = p->trapframe_va;
  int trapframe_mapped = p->trapframe_mapped;
  pagetable_t pagetable = 0;
  uint64 sz = 0;

  p->trapframe = 0;
  p->pagetable = 0;
  p->sz = 0;
  p->user_stack_start = 0;
  p->user_stack_end = 0;
  p->pid = 0;
  p->tid = 0;
  p->name[0] = 0;
  p->trapframe_va = 0;
  p->trapframe_mapped = 0;
  p->thread_next = 0;
  p->thread_active = 0;
  p->join_claimed = 0;
  p->exit_value = 0;
  p->address_space = 0;
  p->group = 0;
  p->parent_group = 0;
  if (group) {
    uint address_refs, group_refs;

    acquire(&group->lock);
    if (trapframe_mapped) {
      pagetable = group->address_space.pagetable;
      if (pagetable == 0)
        panic("missing trapframe page table");
      uvmunmap(pagetable, trapframe_va, 1, 0);
    }
    if (group->address_space.references == 0 || group->references == 0)
      panic("resource reference underflow");
    address_refs = group->address_space.references--;
    group_refs = group->references--;
    if ((address_refs == 1) != (group_refs == 1))
      panic("resource reference mismatch");
    if (address_refs == 1) {
      acquire(&group->address_space.lock);
      pagetable = group->address_space.pagetable;
      sz = group->address_space.sz;
      group->address_space.pagetable = 0;
      group->address_space.sz = 0;
      vm_lock = group->address_space.vm_lock;
      group->address_space.vm_lock = 0;
      release(&group->address_space.lock);
    }
    release(&group->lock);
    if (address_refs == 1) {
      if (pagetable)
        proc_freepagetable(pagetable, sz, trapframe_va, 0);
      if (vm_lock)
        kfree((char *)vm_lock);
    }
    if (trapframe)
      kfree((void *)trapframe);
    if (group_refs == 1) {
      kfree((char *)group);
    }
  } else if (trapframe) {
    kfree((void *)trapframe);
  }
  p->chan = 0;
  p->killed = 0;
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

  // Map this proc slot's supervisor-only trapframe page.
  if (mappages(pagetable, p->trapframe_va, PGSIZE, (uint64)(p->trapframe),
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
proc_freepagetable(pagetable_t pagetable, uint64 sz, uint64 trapframe_va,
                   int trapframe_mapped)
{
  uvmunmap(pagetable, TRAMPOLINE, 1, 0);
  if (trapframe_mapped)
    uvmunmap(pagetable, trapframe_va, 1, 0);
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

  p->group->cwd = namei("/");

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
static int
growproc_locked(struct proc *p, int n)
{
  uint64 sz = p->address_space->sz;
  if (n > 0) {
    if (sz + n < sz || sz + n > TRAPFRAME_BOTTOM) {
      return -1;
    }
    if ((sz = uvmalloc(p->address_space->pagetable, sz, sz + n, PTE_W)) == 0) {
      return -1;
    }
  } else if (n < 0) {
    acquire(&p->group->lock);
    int multiple_threads = p->group->active_threads > 1;
    release(&p->group->lock);
    if (multiple_threads)
      return -1;
    uint64 shrink_start = PGROUNDUP(sz + n);
    page_remove_range(p->pid, shrink_start, sz);
    sz = uvmdealloc(p->address_space->pagetable, sz, sz + n);
  }
  proc_sync_address_space(p, sz, p->address_space->pagetable);
  return 0;
}

int
growproc(int n)
{
  struct proc *p = myproc();
  acquiresleep(p->address_space->vm_lock);
  int result = growproc_locked(p, n);
  releasesleep(p->address_space->vm_lock);
  return result;
}

void
proc_sync_address_space(struct proc *p, uint64 sz, pagetable_t pagetable)
{
  struct proc *member;

  acquire(&p->group->lock);
  acquire(&p->address_space->lock);
  p->address_space->sz = sz;
  p->address_space->pagetable = pagetable;
  release(&p->address_space->lock);

  for (member = p->group->threads; member; member = member->thread_next) {
    member->sz = sz;
    member->pagetable = pagetable;
  }
  release(&p->group->lock);
}

int
proc_sbrk(int n, int lazy, uint64 *oldsz)
{
  struct proc *p = myproc();
  struct address_space *as = p->address_space;
  uint64 sz;
  int result = 0;

  acquiresleep(as->vm_lock);
  sz = as->sz;
  *oldsz = sz;
  if (lazy && n >= 0) {
    if (sz + n < sz || sz + n > TRAPFRAME_BOTTOM) {
      result = -1;
    } else {
      proc_sync_address_space(p, sz + n, as->pagetable);
    }
  } else if (n != 0) {
    result = growproc_locked(p, n);
  }
  releasesleep(as->vm_lock);
  return result;
}

static int
user_executable_address(pagetable_t pagetable, uint64 address)
{
  pte_t *pte = walk(pagetable, PGROUNDDOWN(address), 0);

  return (address & 1) == 0 && pte != 0 && (*pte & PTE_V) &&
         (*pte & PTE_U) && (*pte & PTE_X);
}

int
kthread_create(uint64 start, uint64 arg, uint64 stack, uint64 stack_size,
               uint64 return_to)
{
  struct proc *parent = myproc();
  struct proc *np;
  struct thread_group *group = parent->group;
  struct address_space *as = parent->address_space;
  uint64 stack_end, tid;
  int priority;

  if (stack_size < PGSIZE || stack + stack_size < stack ||
      stack < PGSIZE)
    return -1;
  stack_end = stack + stack_size;
  if ((stack_end & 15) != 0)
    return -1;

  acquire(&parent->lock);
  priority = parent->priority;
  release(&parent->lock);

  tid = alloctid(group->pid);
  if (tid == 0)
    return -1;

  np = allocproc_slot();
  if (np == 0)
    return -1;
  release(&np->lock);

  acquiresleep(as->vm_lock);
  if (stack_end > as->sz || stack >= stack_end ||
      !user_executable_address(as->pagetable, start) ||
      !user_executable_address(as->pagetable, return_to))
    goto error;

  for (uint64 va = PGROUNDDOWN(stack); va < stack_end; va += PGSIZE) {
    pte_t *pte = walk(as->pagetable, va, 0);
    if (pte != 0 && (*pte & PTE_V) &&
        (!(*pte & PTE_U) || !(*pte & PTE_W)))
      goto error;
  }

  acquire(&group->lock);
  if (group->resources_released ||
      group->active_threads == ~0U ||
      group->references == ~0U ||
      group->address_space.references == ~0U) {
    release(&group->lock);
    goto error;
  }
  for (struct proc *member = group->threads; member;
       member = member->thread_next) {
    if (member->thread_active &&
        stack < member->user_stack_end &&
        member->user_stack_start < stack_end) {
      release(&group->lock);
      goto error;
    }
  }
  release(&group->lock);

  if (mappages(as->pagetable, np->trapframe_va, PGSIZE,
               (uint64)np->trapframe, PTE_R | PTE_W) < 0)
    goto error;
  sfence_vma();
  np->trapframe_mapped = 1;

  np->pid = group->pid;
  np->tid = tid;
  np->group = group;
  np->address_space = as;
  np->pagetable = as->pagetable;
  np->sz = as->sz;
  np->thread_active = 1;
  np->user_stack_start = stack;
  np->user_stack_end = stack_end;
  np->priority = priority;
  safestrcpy(np->name, group->name, sizeof(np->name));
  *(np->trapframe) = *(parent->trapframe);
  np->trapframe->epc = start;
  np->trapframe->sp = stack_end;
  np->trapframe->a0 = arg;
  np->trapframe->ra = return_to;
  memset(&np->context, 0, sizeof(np->context));
  np->context.ra = (uint64)forkret;
  np->context.sp = np->kstack + PGSIZE;

  acquire(&group->lock);
  group->references++;
  group->address_space.references++;
  group->active_threads++;
  struct proc **tail = &group->threads;
  while (*tail)
    tail = &(*tail)->thread_next;
  *tail = np;
  release(&group->lock);

  acquire(&wait_lock);
  np->parent_group = group->parent_group;
  release(&wait_lock);
  releasesleep(as->vm_lock);

  acquire(&scheduler_lock);
  acquire(&np->lock);
  markrunnable(np);
  release(&np->lock);
  release(&scheduler_lock);
  return (int)tid;

error:
  releasesleep(as->vm_lock);
  acquire(&np->lock);
  freeproc(np);
  release(&np->lock);
  return -1;
}

int
kthread_join(int tid, uint64 retval_addr)
{
  struct proc *caller = myproc();
  struct thread_group *group = caller->group;
  struct proc *target = 0;
  uint64 retval;

  if (tid <= 0)
    return -1;

  acquire(&group->lock);
  for (struct proc *member = group->threads; member;
       member = member->thread_next) {
    if (member->tid == (uint64)tid) {
      target = member;
      break;
    }
  }
  if (target == 0 || target == caller || target->join_claimed) {
    release(&group->lock);
    return -1;
  }
  target->join_claimed = 1;
  release(&group->lock);

  for (;;) {
    acquire(&group->lock);
    acquire(&target->lock);
    if (target->group != group || !target->join_claimed)
      panic("thread join target lost");
    if (target->state == ZOMBIE) {
      retval = target->exit_value;
      release(&target->lock);
      release(&group->lock);
      break;
    }
    release(&target->lock);
    if (killed(caller)) {
      target->join_claimed = 0;
      release(&group->lock);
      return -1;
    }
    sleep_prepare(target);
    release(&group->lock);
    sleep();
  }

  if (retval_addr != 0 &&
      copyout(caller->address_space->pagetable, caller->address_space->sz,
              retval_addr, (char *)&retval, sizeof(retval)) < 0) {
    acquire(&group->lock);
    target->join_claimed = 0;
    release(&group->lock);
    return -1;
  }

  acquiresleep(group->address_space.vm_lock);
  acquire(&wait_lock);
  acquire(&group->lock);
  acquire(&target->lock);
  if (target->group != group || target->state != ZOMBIE ||
      !target->join_claimed)
    panic("thread join state changed");

  struct sched_proc_stats *joined = &group->joined_stats;
  struct sched_proc_stats *exited = &target->sched_stats;
  if (exited->arrival_set &&
      (!joined->arrival_set || exited->arrival_time < joined->arrival_time)) {
    joined->arrival_time = exited->arrival_time;
    joined->arrival_set = 1;
  }
  if (exited->started &&
      (!joined->started ||
       exited->first_execution_time < joined->first_execution_time)) {
    joined->first_execution_time = exited->first_execution_time;
    joined->started = 1;
  }
  if (exited->completion_time > joined->completion_time)
    joined->completion_time = exited->completion_time;
  joined->cpu_execution_time = sched_sat_add(
      joined->cpu_execution_time, exited->cpu_execution_time);
  joined->waiting_time =
      sched_sat_add(joined->waiting_time, exited->waiting_time);
  joined->context_switch_count = sched_sat_add(
      joined->context_switch_count, exited->context_switch_count);

  if (target == group->leader)
    group->leader = caller;
  struct proc **link = &group->threads;
  while (*link && *link != target)
    link = &(*link)->thread_next;
  if (*link != target)
    panic("thread join member missing");
  *link = target->thread_next;
  target->thread_next = 0;
  release(&target->lock);
  release(&group->lock);

  acquire(&target->lock);
  freeproc(target);
  release(&target->lock);
  release(&wait_lock);
  releasesleep(group->address_space.vm_lock);
  return 0;
}

static struct thread_mutex_entry *
find_thread_mutex_locked(int handle, struct thread_group *group)
{
  for (int i = 0; i < NTHREAD_MUTEX; i++) {
    struct thread_mutex_entry *entry = &thread_mutexes[i];
    if (entry->in_use && entry->handle == handle &&
        entry->group == group)
      return entry;
  }
  return 0;
}

int
kthread_mutex_init(uint64 mutex_addr)
{
  struct proc *p = myproc();
  struct thread_mutex_entry *entry = 0;
  int handle;

  acquire(&thread_mutex_lock);
  for (int i = 0; i < NTHREAD_MUTEX; i++) {
    if (!thread_mutexes[i].in_use) {
      entry = &thread_mutexes[i];
      break;
    }
  }
  if (entry == 0 || next_mutex_handle > 0x7fffffffULL) {
    release(&thread_mutex_lock);
    return -1;
  }

  handle = (int)next_mutex_handle++;
  entry->handle = handle;
  entry->group = p->group;
  entry->owner_tid = 0;
  entry->locked = 0;
  entry->in_use = 1;
  release(&thread_mutex_lock);

  if (copyout(p->address_space->pagetable, p->address_space->sz,
              mutex_addr, (char *)&handle, sizeof(handle)) < 0) {
    acquire(&thread_mutex_lock);
    if (entry->in_use && entry->handle == handle &&
        entry->group == p->group) {
      entry->in_use = 0;
      entry->handle = 0;
      entry->group = 0;
      entry->owner_tid = 0;
      entry->locked = 0;
    }
    release(&thread_mutex_lock);
    return -1;
  }
  return 0;
}

int
kthread_mutex_lock(uint64 mutex_addr)
{
  struct proc *p = myproc();
  struct thread_mutex_entry *entry;
  int handle;

  if (copyin(p->address_space->pagetable, p->address_space->sz,
             (char *)&handle, mutex_addr, sizeof(handle)) < 0)
    return -1;

  for (;;) {
    acquire(&thread_mutex_lock);
    entry = find_thread_mutex_locked(handle, p->group);
    if (entry == 0) {
      release(&thread_mutex_lock);
      return -1;
    }
    if (!entry->locked) {
      entry->locked = 1;
      entry->owner_tid = p->tid;
      release(&thread_mutex_lock);
      return 0;
    }
    if (entry->owner_tid == p->tid || killed(p)) {
      release(&thread_mutex_lock);
      return -1;
    }

    sleep_prepare(entry);
    release(&thread_mutex_lock);
    sleep();
  }
}

int
kthread_mutex_unlock(uint64 mutex_addr)
{
  struct proc *p = myproc();
  struct thread_mutex_entry *entry;
  int handle;

  if (copyin(p->address_space->pagetable, p->address_space->sz,
             (char *)&handle, mutex_addr, sizeof(handle)) < 0)
    return -1;

  acquire(&thread_mutex_lock);
  entry = find_thread_mutex_locked(handle, p->group);
  if (entry == 0 || !entry->locked || entry->owner_tid != p->tid) {
    release(&thread_mutex_lock);
    return -1;
  }
  entry->locked = 0;
  entry->owner_tid = 0;
  release(&thread_mutex_lock);

  wakeup(entry);
  return 0;
}

void
kthread_mutex_group_cleanup(struct thread_group *group)
{
  acquire(&thread_mutex_lock);
  for (int i = 0; i < NTHREAD_MUTEX; i++) {
    struct thread_mutex_entry *entry = &thread_mutexes[i];
    if (entry->in_use && entry->group == group) {
      entry->in_use = 0;
      entry->handle = 0;
      entry->group = 0;
      entry->owner_tid = 0;
      entry->locked = 0;
    }
  }
  release(&thread_mutex_lock);
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int
kfork(void)
{
  int i, pid, priority;
  struct proc *np;
  struct proc *p = myproc();

  acquire(&p->group->lock);
  int multiple_threads = p->group->active_threads > 1;
  release(&p->group->lock);
  if (multiple_threads)
    return -1;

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
  acquiresleep(p->address_space->vm_lock);
  int copy_failed =
      uvmcopy(p->address_space->pagetable, np->pagetable,
              p->address_space->sz, p->pid, np->pid) < 0;
  releasesleep(p->address_space->vm_lock);
  if (copy_failed) {
    page_remove_process(np->pid);
    acquire(&np->lock);
    freeproc(np);
    release(&np->lock);
    return -1;
  }

  // Copy process-wide resources into the child's independent group.
  acquire(&p->group->lock);
  for (i = 0; i < NOFILE; i++)
    if (p->group->ofile[i])
      np->group->ofile[i] = filedup(p->group->ofile[i]);
  np->group->cwd = idup(p->group->cwd);
  safestrcpy(np->group->name, p->group->name, sizeof(np->group->name));
  safestrcpy(np->name, p->name, sizeof(np->name));
  release(&p->group->lock);

  acquire(&np->lock);
  np->sz = p->address_space->sz;
  np->address_space->sz = np->sz;
  np->user_stack_start = p->user_stack_start;
  np->user_stack_end = p->user_stack_end;

  // copy saved user registers.
  *(np->trapframe) = *(p->trapframe);
  np->priority = priority;

  // Cause fork to return 0 in the child.
  np->trapframe->a0 = 0;

  pid = np->pid;

  release(&np->lock);

  acquire(&wait_lock);
  np->group->parent_group = p->group;
  np->parent_group = p->group;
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

// Pass group's abandoned children to init.
// Caller must hold wait_lock.
void
reparent(struct thread_group *group)
{
  struct proc *pp;

  for (pp = proc; pp < &proc[NPROC]; pp++) {
    if (pp->parent_group == group) {
      pp->parent_group = initproc->group;
      if (pp->group)
        pp->group->parent_group = initproc->group;
      wakeup(initproc->group);
    }
  }
}

static void
proc_exit(int status, uint64 retval)
{
  struct proc *p = myproc();
  struct thread_group *group = p->group;
  struct file *ofile[NOFILE];
  struct inode *cwd = 0;
  int release_resources = 0;

  if (p == initproc)
    panic("init exiting");

  acquire(&group->lock);
  acquire(&p->lock);
  p->exit_value = retval;
  if (p->thread_active) {
    if (group->active_threads == 0)
      panic("thread count underflow");
    group->active_threads--;
    p->thread_active = 0;
    if (group->active_threads == 0) {
      if (!group->exit_requested)
        group->exit_status = status;
      if (!group->resources_released) {
        group->resources_released = 1;
        for (int fd = 0; fd < NOFILE; fd++) {
          ofile[fd] = group->ofile[fd];
          group->ofile[fd] = 0;
        }
        cwd = group->cwd;
        group->cwd = 0;
        release_resources = 1;
      }
    }
  }
  release(&p->lock);
  release(&group->lock);

  if (release_resources) {
    kthread_mutex_group_cleanup(group);
    page_remove_process(group->pid);
    for (int fd = 0; fd < NOFILE; fd++)
      if (ofile[fd])
        fileclose(ofile[fd]);

    if (cwd) {
      begin_op();
      iput(cwd);
      end_op();
    }
  }

  acquire(&wait_lock);

  if (release_resources)
    reparent(group);

  acquire(&group->lock);
  acquire(&p->lock);

  p->sched_stats.completion_time = r_time();
  if (p->sched_stats.arrival_set)
    p->sched_stats.turnaround_time =
        p->sched_stats.completion_time - p->sched_stats.arrival_time;
  p->state = ZOMBIE;
  release(&p->lock);
  release(&group->lock);
  if (release_resources) {
    acquire(&procstats_lock);
    completed_processes++;
    release(&procstats_lock);
    wakeup(group->parent_group);
  }
  wakeup(p);
  acquire(&p->lock);
  release(&wait_lock);

  // Jump into the scheduler, never to return.
  sched();
  panic("zombie exit");
}

// Wake and terminate other contexts before the group releases shared resources.
static void
terminate_siblings(struct proc *caller, struct thread_group *group)
{
  acquire(&scheduler_lock);
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p != caller && p->group == group && p->state != UNUSED &&
        p->state != ZOMBIE) {
      p->killed = 1;
      if (p->state == SLEEPING) {
        p->chan = 0;
        markrunnable(p);
      }
    }
    release(&p->lock);
  }
  release(&scheduler_lock);
}

// Exit the current process.  Does not return.
void
kexit(int status)
{
  struct proc *p = myproc();
  struct thread_group *group = p->group;

  acquire(&group->lock);
  if (!group->exit_requested) {
    group->exit_requested = 1;
    group->exit_status = status;
  }
  release(&group->lock);

  terminate_siblings(p, group);
  proc_exit(status, (uint64)status);
}

void
kthread_exit(uint64 retval)
{
  proc_exit(0, retval);
}

static int
kwait_pin_range(int pid, uint64 addr, uint64 len, uint64 *pinned_pages,
                int pinned_count)
{
  uint64 end;

  if (addr == 0 || len == 0 || addr + len - 1 < addr)
    return pinned_count;
  end = PGROUNDDOWN(addr + len - 1);
  for (uint64 va = PGROUNDDOWN(addr);; va += PGSIZE) {
    if (page_pin(pid, va) == 0)
      pinned_pages[pinned_count++] = va;
    if (va == end)
      break;
  }
  return pinned_count;
}

static void
kwait_unpin_pages(int pid, uint64 *pinned_pages, int pinned_count)
{
  for (int i = 0; i < pinned_count; i++)
    page_unpin(pid, pinned_pages[i]);
}

// Wait for a child to exit, optionally copying its scheduling metrics before
// the zombie slot is released.
static int
kwait_internal(uint64 addr, uint64 metrics_addr)
{
  struct proc *pp, *leader;
  struct proc *members[NPROC];
  struct thread_group *group, *parent;
  struct sched_proc_stats joined_stats;
  int havekids, pid, xstate, member_count, group_active;
  struct sched_metrics metrics;
  struct proc *p = myproc();
  uint64 pinned_pages[4];
  int pinned_count = 0;

  parent = p->group;
  pinned_count = kwait_pin_range(parent->pid, addr, sizeof(xstate),
                                 pinned_pages, pinned_count);
  pinned_count = kwait_pin_range(parent->pid, metrics_addr, sizeof(metrics),
                                 pinned_pages, pinned_count);
  acquire(&wait_lock);

  for (;;) {
rescan:
    havekids = 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
      if (pp->parent_group == parent) {
        acquire(&pp->lock);
        havekids = 1;
        if (pp->state == ZOMBIE) {
          group = pp->group;
          release(&pp->lock);

          acquire(&group->lock);
          group_active = group->active_threads;
          pid = group->pid;
          xstate = group->exit_status;
          leader = group->leader;
          joined_stats = group->joined_stats;
          member_count = 0;
          for (struct proc *member = group->threads; member;
               member = member->thread_next) {
            if (member_count == NPROC)
              panic("thread group too large");
            members[member_count++] = member;
          }
          release(&group->lock);

          if (group_active != 0)
            continue;

          int all_zombie = 1;
          for (int i = 0; i < member_count; i++) {
            acquire(&members[i]->lock);
            if (members[i]->state != ZOMBIE)
              all_zombie = 0;
            release(&members[i]->lock);
          }
          if (!all_zombie)
            continue;

          if (metrics_addr != 0) {
            memset(&metrics, 0, sizeof(metrics));
            metrics.arrival_time =
                joined_stats.arrival_set ? joined_stats.arrival_time : ~0ULL;
            metrics.first_execution_time =
                joined_stats.started ? joined_stats.first_execution_time
                                     : ~0ULL;
            metrics.completion_time = joined_stats.completion_time;
            metrics.cpu_execution_time = joined_stats.cpu_execution_time;
            metrics.waiting_time = joined_stats.waiting_time;
            metrics.context_switch_count =
                joined_stats.context_switch_count;
            acquire(&leader->lock);
            if (leader->sched_stats.arrival_set &&
                leader->sched_stats.arrival_time < metrics.arrival_time)
              metrics.arrival_time = leader->sched_stats.arrival_time;
            release(&leader->lock);
            for (int i = 0; i < member_count; i++) {
              struct proc *member = members[i];
              acquire(&member->lock);
              if (member->sched_stats.arrival_set &&
                  member->sched_stats.arrival_time < metrics.arrival_time)
                metrics.arrival_time = member->sched_stats.arrival_time;
              if (member->sched_stats.started &&
                  member->sched_stats.first_execution_time <
                      metrics.first_execution_time)
                metrics.first_execution_time =
                    member->sched_stats.first_execution_time;
              if (member->sched_stats.completion_time >
                  metrics.completion_time)
                metrics.completion_time =
                    member->sched_stats.completion_time;
              metrics.cpu_execution_time = sched_sat_add(
                  metrics.cpu_execution_time,
                  member->sched_stats.cpu_execution_time);
              metrics.waiting_time = sched_sat_add(
                  metrics.waiting_time, member->sched_stats.waiting_time);
              metrics.context_switch_count = sched_sat_add(
                  metrics.context_switch_count,
                  member->sched_stats.context_switch_count);
              release(&member->lock);
            }
            if (metrics.arrival_time == ~0ULL)
              metrics.arrival_time = 0;
            if (metrics.first_execution_time == ~0ULL)
              metrics.first_execution_time = 0;
            metrics.response_time =
                metrics.first_execution_time >= metrics.arrival_time
                    ? metrics.first_execution_time - metrics.arrival_time
                    : 0;
            metrics.turnaround_time =
                metrics.completion_time >= metrics.arrival_time
                    ? metrics.completion_time - metrics.arrival_time
                    : 0;
          }

          release(&wait_lock);
          if (addr != 0 &&
              copyout(parent->address_space.pagetable,
                      parent->address_space.sz, addr, (char *)&xstate,
                      sizeof(xstate)) < 0) {
            kwait_unpin_pages(parent->pid, pinned_pages, pinned_count);
            return -1;
          }
          if (metrics_addr != 0 &&
              copyout(parent->address_space.pagetable,
                      parent->address_space.sz, metrics_addr,
                      (char *)&metrics, sizeof(metrics)) < 0) {
            kwait_unpin_pages(parent->pid, pinned_pages, pinned_count);
            return -1;
          }

          acquire(&wait_lock);
          acquire(&pp->lock);
          if (pp->pid != pid || pp->parent_group != parent ||
              pp->state != ZOMBIE || pp->group != group) {
            release(&pp->lock);
            goto rescan;
          }
          release(&pp->lock);

          acquire(&group->lock);
          if (group->active_threads != 0) {
            release(&group->lock);
            goto rescan;
          }
          member_count = 0;
          for (struct proc *member = group->threads; member;
               member = member->thread_next) {
            if (member_count == NPROC)
              panic("thread group too large");
            members[member_count++] = member;
          }
          group->threads = 0;
          release(&group->lock);

          for (int i = 0; i < member_count; i++) {
            struct proc *member = members[i];
            acquire(&member->lock);
            if (member->state != ZOMBIE || member->group != group)
              panic("reaping active thread");
            member->thread_next = 0;
            freeproc(member);
            release(&member->lock);
          }
          release(&wait_lock);
          kwait_unpin_pages(parent->pid, pinned_pages, pinned_count);
          return pid;
        }
        release(&pp->lock);
      }
    }

    // No point waiting if we don't have any children.
    if (!havekids || killed(p)) {
      release(&wait_lock);
      kwait_unpin_pages(parent->pid, pinned_pages, pinned_count);
      return -1;
    }

    // Wait for a child to exit.
    sleep_prepare(parent); //DOC: wait-sleep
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
      copyout(p->address_space->pagetable, p->address_space->sz,
              stats_addr, (char *)&stats,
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
  uint64 satp = MAKE_SATP(p->address_space->pagetable);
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
  if (p->chan != 0 && !p->killed) {
    p->state = SLEEPING;
    sched();
  } else if (p->killed) {
    p->chan = 0;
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
  int found = 0;

  if (pid == 0)
    return -1;

  acquire(&scheduler_lock);
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE) {
      p->killed = 1;
      found = 1;
      if (p->state == SLEEPING) {
        // Wake process from sleep().
        markrunnable(p);
      }
    }
    release(&p->lock);
  }
  release(&scheduler_lock);
  return found ? 0 : -1;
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
    return copyout(p->address_space->pagetable,
                   p->address_space->sz, dst, src, len);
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
    return copyin(p->address_space->pagetable,
                  p->address_space->sz, dst, src, len);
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
