#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"
#include "sysinfo.h"
#include "sched.h"
#include "page.h"

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  kexit(n);
  return 0; // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_fork(void)
{
  return kfork();
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return kwait(p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  addr = myproc()->sz;

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if (addr + n < addr)
      return -1;
    if (addr + n > TRAPFRAME)
      return -1;
    myproc()->sz += n;
  }
  return addr;
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  if (n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep_prepare(&ticks);
    release(&tickslock);
    sleep();
    acquire(&tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}

uint64
sys_sysinfo(void)
{
  uint64 addr;
  struct sysinfo info;
  struct proc *p = myproc();

  argaddr(0, &addr);
  if (addr == 0)
    return -1;
  if (addr >= p->sz || addr + sizeof(info) < addr ||
      addr + sizeof(info) > p->sz)
    return -1;

  getprocstats(&info);
  if (copyout(p->pagetable, p->sz, addr, (char *)&info,
              sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_schedctl(void)
{
  int operation, value;

  argint(0, &operation);
  argint(1, &value);
  if (operation == SCHEDCTL_GET_ALGORITHM)
    return sched_get_algorithm();
  if (operation == SCHEDCTL_SET_ALGORITHM)
    return sched_set_algorithm(value);
  if (operation == SCHEDCTL_SET_SELF_PRIORITY)
    return sched_set_self_priority(value);
  if (operation == SCHEDCTL_SET_NEXT_CHILD_PRIORITY)
    return sched_set_next_child_priority(value);
  return -1;
}

uint64
sys_schedwait(void)
{
  uint64 status_addr, metrics_addr;
  struct proc *p = myproc();

  argaddr(0, &status_addr);
  argaddr(1, &metrics_addr);
  if (metrics_addr == 0 || metrics_addr >= p->sz ||
      metrics_addr + sizeof(struct sched_metrics) < metrics_addr ||
      metrics_addr + sizeof(struct sched_metrics) > p->sz)
    return -1;
  return kschedwait(status_addr, metrics_addr);
}

uint64
sys_schedstats(void)
{
  int operation, algorithm;
  uint64 stats_addr;
  struct proc *p = myproc();

  argint(0, &operation);
  argint(1, &algorithm);
  argaddr(2, &stats_addr);
  if (operation == SCHEDSTATS_GET &&
      (stats_addr == 0 || stats_addr >= p->sz ||
       stats_addr + sizeof(struct sched_aggregate) < stats_addr ||
       stats_addr + sizeof(struct sched_aggregate) > p->sz))
    return -1;
  return kschedstats(operation, algorithm, stats_addr);
}

uint64
sys_pagectl(void)
{
  int operation, policy;
  uint64 stats_addr;
  struct proc *p = myproc();
  struct pagestats stats;

  argint(0, &operation);
  argint(1, &policy);
  argaddr(2, &stats_addr);

  if (operation == PAGECTL_GET_POLICY)
    return page_get_policy();
  if (operation == PAGECTL_SET_POLICY) {
    if (policy != PAGE_POLICY_FIFO && policy != PAGE_POLICY_LRU)
      return -1;
    return page_set_policy(policy) < 0 ? -1 : 0;
  }
  if (operation == PAGECTL_RESET_STATS) {
    page_reset_stats();
    return 0;
  }
  if (operation == PAGECTL_GET_STATS) {
    if (stats_addr == 0)
      return -1;
    page_get_stats(&stats);
    if (copyout(p->pagetable, p->sz, stats_addr,
                (char *)&stats, sizeof(stats)) < 0)
      return -1;
    return 0;
  }
  return -1;
}
