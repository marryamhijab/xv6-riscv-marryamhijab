#include "kernel/types.h"
#include "kernel/sched.h"
#include "user/user.h"

static char *
algorithm_name(int algorithm)
{
  switch (algorithm) {
  case SCHED_ALG_RR:
    return "RR";
  case SCHED_ALG_FCFS:
    return "FCFS";
  case SCHED_ALG_PRIORITY:
    return "Priority";
  default:
    return 0;
  }
}

static void usage(void) __attribute__((noreturn));

static void
usage(void)
{
  fprintf(2, "usage: schedctl [get|rr|fcfs|priority]\n");
  exit(1);
}

int
main(int argc, char *argv[])
{
  int algorithm;

  if (argc == 1 || (argc == 2 && strcmp(argv[1], "get") == 0)) {
    algorithm = schedctl(SCHEDCTL_GET_ALGORITHM, 0);
    if (algorithm < 0 || algorithm_name(algorithm) == 0) {
      fprintf(2, "schedctl: failed to retrieve active scheduling algorithm\n");
      exit(1);
    }
    printf("Active scheduling algorithm: %s\n", algorithm_name(algorithm));
    exit(0);
  }

  if (argc != 2)
    usage();
  if (strcmp(argv[1], "rr") == 0)
    algorithm = SCHED_ALG_RR;
  else if (strcmp(argv[1], "fcfs") == 0)
    algorithm = SCHED_ALG_FCFS;
  else if (strcmp(argv[1], "priority") == 0)
    algorithm = SCHED_ALG_PRIORITY;
  else {
    fprintf(2, "schedctl: unknown algorithm '%s'\n", argv[1]);
    usage();
  }

  if (schedctl(SCHEDCTL_SET_ALGORITHM, algorithm) < 0) {
    fprintf(2, "schedctl: kernel rejected scheduling algorithm\n");
    exit(1);
  }
  int active = schedctl(SCHEDCTL_GET_ALGORITHM, 0);
  if (active < 0 || active != algorithm || algorithm_name(active) == 0) {
    fprintf(2, "schedctl: failed to verify scheduling algorithm change\n");
    exit(1);
  }
  printf("Active scheduling algorithm: %s\n", algorithm_name(active));
  printf("Changes apply at subsequent scheduling decisions; switch policies "
         "between benchmark workloads.\n");
  exit(0);
}
