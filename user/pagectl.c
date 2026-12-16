#include "kernel/types.h"
#include "kernel/page.h"
#include "user/user.h"

static void
usage(void)
{
  fprintf(2, "usage: pagectl [get|fifo|lru]\n");
  exit(1);
}

static char *
policy_name(int policy)
{
  if (policy == PAGE_POLICY_FIFO)
    return "FIFO";
  if (policy == PAGE_POLICY_LRU)
    return "LRU";
  return 0;
}

int
main(int argc, char *argv[])
{
  int policy;

  if (argc == 1 || (argc == 2 && strcmp(argv[1], "get") == 0)) {
    policy = pagectl(PAGECTL_GET_POLICY, 0, 0);
    if (policy_name(policy) == 0) {
      fprintf(2, "pagectl: failed to retrieve page replacement policy\n");
      exit(1);
    }
    printf("Active page replacement policy: %s\n", policy_name(policy));
    exit(0);
  }

  if (argc != 2)
    usage();
  if (strcmp(argv[1], "fifo") == 0)
    policy = PAGE_POLICY_FIFO;
  else if (strcmp(argv[1], "lru") == 0)
    policy = PAGE_POLICY_LRU;
  else
    usage();

  if (pagectl(PAGECTL_SET_POLICY, policy, 0) < 0) {
    fprintf(2, "pagectl: kernel rejected page replacement policy\n");
    exit(1);
  }
  int active = pagectl(PAGECTL_GET_POLICY, 0, 0);
  if (active != policy || policy_name(active) == 0) {
    fprintf(2, "pagectl: failed to verify page replacement policy\n");
    exit(1);
  }
  printf("Active page replacement policy: %s\n", policy_name(active));
  exit(0);
}
