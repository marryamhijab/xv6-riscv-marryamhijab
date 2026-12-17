#include "kernel/types.h"
#include "kernel/sysinfo.h"
#include "user/user.h"

static char *syscall_names[] = {
  [1] = "fork", [2] = "exit", [3] = "wait", [4] = "pipe",
  [5] = "read", [6] = "kill", [7] = "exec", [8] = "fstat",
  [9] = "chdir", [10] = "dup", [11] = "getpid", [12] = "sbrk",
  [13] = "pause", [14] = "uptime", [15] = "open", [16] = "write",
  [17] = "mknod", [18] = "unlink", [19] = "link", [20] = "mkdir",
  [21] = "close", [22] = "sync", [23] = "sysinfo",
  [24] = "schedctl",
  [25] = "schedwait",
  [26] = "schedstats",
  [27] = "pagectl",
  [28] = "clone",
  [29] = "thread_self",
  [30] = "thread_exit",
  [31] = "thread_join",
  [32] = "thread_mutex_init",
  [33] = "thread_mutex_lock",
  [34] = "thread_mutex_unlock",
};

int
main(int argc, char *argv[])
{
  struct sysinfo info;

  if (sysinfo(&info) < 0) {
    fprintf(2, "sysstat: failed to retrieve system statistics\n");
    exit(1);
  }

  printf("SYSTEM INFORMATION\n");
  printf("  System Uptime: %ld ticks\n", info.uptime);
  printf("  Total Processes Created: %ld\n", info.total_processes);
  printf("  Active Processes: %ld\n", info.active_processes);
  printf("  Completed Processes: %ld\n", info.completed_processes);

  printf("\nCPU STATISTICS\n");
  printf("  Total CPU Time: %ld ticks\n", info.total_cpu_time);
  printf("  CPU Idle Time: %ld ticks\n", info.cpu_idle_time);
  printf("  CPU Utilization: %ld%%\n", info.cpu_utilization);
  printf("  Context Switches: %ld\n", info.context_switches);

  printf("\nMEMORY STATISTICS\n");
  printf("  Total Memory: %ld bytes\n", info.total_memory);
  printf("  Used Memory: %ld bytes\n", info.used_memory);
  printf("  Free Memory: %ld bytes\n", info.free_memory);
  printf("  Memory Utilization: %ld%%\n", info.memory_utilization);
  printf("  Page Allocations: %ld\n", info.page_allocations);

  printf("\nPROCESS STATISTICS\n");
  printf("  Running Processes: %ld\n", info.running_processes);
  printf("  Runnable Processes: %ld\n", info.runnable_processes);
  printf("  Sleeping Processes: %ld\n", info.sleeping_processes);
  printf("  Zombie Processes: %ld\n", info.zombie_processes);

  printf("\nSYSTEM CALL STATISTICS\n");
  printf("  Total System Calls: %ld\n", info.total_syscalls);
  if (info.most_used_syscall >= 0 &&
      info.most_used_syscall < NSYSCALL &&
      syscall_names[info.most_used_syscall])
    printf("  Most Used System Call: %s\n",
           syscall_names[info.most_used_syscall]);
  else
    printf("  Most Used System Call: unavailable\n");

  if (info.least_used_syscall >= 0 &&
      info.least_used_syscall < NSYSCALL &&
      syscall_names[info.least_used_syscall])
    printf("  Least Used System Call: %s\n",
           syscall_names[info.least_used_syscall]);
  else
    printf("  Least Used System Call: unavailable\n");

  printf("  Individual System Call Counts:\n");
  for (int i = 1; i < NSYSCALL; i++) {
    if (syscall_names[i])
      printf("    %s: %ld\n", syscall_names[i], info.syscall_counts[i]);
  }

  exit(0);
}
