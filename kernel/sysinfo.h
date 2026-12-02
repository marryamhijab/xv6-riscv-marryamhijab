#ifndef _SYSINFO_H_
#define _SYSINFO_H_

#define NSYSCALL 24

struct sysinfo {
  uint64 uptime;
  uint64 total_processes;
  uint64 active_processes;
  uint64 completed_processes;
  uint64 total_cpu_time;
  uint64 cpu_utilization;
  uint64 context_switches;
  uint64 cpu_idle_time;
  uint64 total_memory;
  uint64 used_memory;
  uint64 free_memory;
  uint64 memory_utilization;
  uint64 page_allocations;
  uint64 allocated_memory;
  uint64 current_allocated_pages;
  uint64 running_processes;
  uint64 runnable_processes;
  uint64 sleeping_processes;
  uint64 zombie_processes;
  uint64 total_syscalls;
  uint64 syscall_counts[NSYSCALL];
  int most_used_syscall;
  int least_used_syscall;
};

#endif
