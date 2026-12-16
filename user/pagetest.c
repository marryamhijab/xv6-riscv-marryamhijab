#include "kernel/types.h"
#include "kernel/page.h"
#include "user/user.h"

#define PAGE_TEST_PAGES 32200
#define PAGE_TEST_VERIFY_PAGES 64
#define PAGE_TEST_HOT_PAGES 128

static uint32
page_pattern(int page)
{
  return (uint32)page ^ 0x5a5aa5a5;
}

int
main(int argc, char *argv[])
{
  volatile char *pages;
  int old_policy;
  struct pagestats stats;

  if (argc > 2) {
    fprintf(2, "usage: pagetest [fifo|lru]\n");
    exit(1);
  }

  if (argc == 2) {
    int policy;
    if (strcmp(argv[1], "fifo") == 0)
      policy = PAGE_POLICY_FIFO;
    else if (strcmp(argv[1], "lru") == 0)
      policy = PAGE_POLICY_LRU;
    else {
      fprintf(2, "pagetest: unknown policy '%s'\n", argv[1]);
      exit(1);
    }
    if (pagectl(PAGECTL_SET_POLICY, policy, 0) < 0) {
      fprintf(2, "pagetest: could not select policy\n");
      exit(1);
    }
  }
  pagectl(PAGECTL_RESET_STATS, 0, 0);

  old_policy = pagectl(PAGECTL_GET_POLICY, 0, 0);
  if (old_policy < 0) {
    fprintf(2, "pagetest: could not retrieve policy\n");
    exit(1);
  }

  pages = sbrklazy(PAGE_TEST_PAGES * 4096);
  if (pages == SBRK_ERROR) {
    fprintf(2, "pagetest: could not extend memory\n");
    exit(1);
  }

  for (int i = 0; i < PAGE_TEST_PAGES; i++) {
    *(volatile uint32 *)(pages + (uint64)i * 4096) = page_pattern(i);
  }

  for (int i = PAGE_TEST_PAGES - PAGE_TEST_HOT_PAGES;
       i < PAGE_TEST_PAGES; i++)
    (void)*(volatile uint32 *)(pages + (uint64)i * 4096);

  for (int i = 0; i < PAGE_TEST_VERIFY_PAGES; i++)
    if (*(volatile uint32 *)(pages + (uint64)i * 4096) !=
        page_pattern(i)) {
      fprintf(2, "pagetest: page content mismatch at page %d\n", i);
      exit(1);
    }

  if (pagectl(PAGECTL_GET_STATS, 0, &stats) < 0) {
    fprintf(2, "pagetest: could not retrieve page statistics\n");
    exit(1);
  }
  if (stats.replacements == 0 || stats.disk_writes == 0 ||
      stats.disk_reads == 0) {
    fprintf(2, "pagetest: workload did not verify eviction and restoration "
            "(replacements=%lu disk_reads=%lu disk_writes=%lu)\n",
            stats.replacements, stats.disk_reads, stats.disk_writes);
    exit(1);
  }
  printf("pagetest: policy=%s pages=%d faults=%lu replacements=%lu "
         "disk_reads=%lu disk_writes=%lu: OK\n",
         old_policy == PAGE_POLICY_FIFO ? "FIFO" : "LRU",
         PAGE_TEST_PAGES, stats.page_faults, stats.replacements,
         stats.disk_reads, stats.disk_writes);
  exit(0);
}
