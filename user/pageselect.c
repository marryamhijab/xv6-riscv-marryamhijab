#include "kernel/types.h"
#include "kernel/page.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  int policy;

  if (argc == 1 || (argc == 2 && strcmp(argv[1], "get") == 0)) {
  policy = pagectl(PAGECTL_GET_POLICY, 0, 0);
    if (policy == PAGE_POLICY_FIFO)
      printf("Active page replacement policy: FIFO\n");
    else if (policy == PAGE_POLICY_LRU)
      printf("Active page replacement policy: LRU\n");
    else {
      fprintf(2, "pageselect: failed to retrieve page replacement policy\n");
      exit(1);
    }
    exit(0);
  }
  if (argc != 2) {
    fprintf(2, "usage: pageselect [get|fifo|lru]\n");
    exit(1);
  }
  if (strcmp(argv[1], "fifo") == 0)
    policy = PAGE_POLICY_FIFO;
  else if (strcmp(argv[1], "lru") == 0)
    policy = PAGE_POLICY_LRU;
  else {
    fprintf(2, "pageselect: unknown policy '%s'\n", argv[1]);
    fprintf(2, "usage: pageselect [get|fifo|lru]\n");
    exit(1);
  }
  if (pagectl(PAGECTL_SET_POLICY, policy, 0) < 0) {
    fprintf(2, "pageselect: kernel rejected page replacement policy\n");
    exit(1);
  }
  printf("Active page replacement policy: %s\n",
         policy == PAGE_POLICY_FIFO ? "FIFO" : "LRU");
  exit(0);
}
