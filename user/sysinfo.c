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
    fprintf(2, "sysinfo: failed\n");
    exit(1);
  }

  printf("uptime %ld\n", info.uptime);
  printf("total_processes %ld\n", info.total_processes);
  printf("active_processes %ld\n", info.active_processes);
  printf("completed_processes %ld\n", info.completed_processes);
  printf("total_cpu_time %ld\n", info.total_cpu_time);
  printf("cpu_utilization %ld%%\n", info.cpu_utilization);
  printf("context_switches %ld\n", info.context_switches);
  printf("cpu_idle_time %ld\n", info.cpu_idle_time);
  printf("total_memory %ld\n", info.total_memory);
  printf("used_memory %ld\n", info.used_memory);
  printf("free_memory %ld\n", info.free_memory);
  printf("memory_utilization %ld%%\n", info.memory_utilization);
  printf("page_allocations %ld\n", info.page_allocations);
  printf("allocated_memory %ld\n", info.allocated_memory);
  printf("current_allocated_pages %ld\n", info.current_allocated_pages);
  printf("running_processes %ld\n", info.running_processes);
  printf("runnable_processes %ld\n", info.runnable_processes);
  printf("sleeping_processes %ld\n", info.sleeping_processes);
  printf("zombie_processes %ld\n", info.zombie_processes);
  printf("total_syscalls %ld\n", info.total_syscalls);
  for (int i = 1; i < NSYSCALL; i++)
    printf("syscall_%s %ld\n", syscall_names[i], info.syscall_counts[i]);
  if (info.most_used_syscall >= 0)
    printf("most_used_syscall %s\n",
           syscall_names[info.most_used_syscall]);
  else
    printf("most_used_syscall none\n");
  if (info.least_used_syscall >= 0)
    printf("least_used_syscall %s\n",
           syscall_names[info.least_used_syscall]);
  else
    printf("least_used_syscall none\n");
  exit(0);
}
