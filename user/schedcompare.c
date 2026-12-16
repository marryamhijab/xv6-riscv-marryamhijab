#include "kernel/types.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  (void)argc;

  printf("Available scheduling algorithms: Round Robin (rr), FCFS (fcfs), "
         "Priority (priority)\n");
  printf("Comparing all three algorithms with the same workload.\n");
  exec("schedbench", argv);
  fprintf(2, "schedcompare: could not start the comparison engine\n");
  exit(1);
}
