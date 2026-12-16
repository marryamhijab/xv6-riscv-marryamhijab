#include "kernel/types.h"
#include "kernel/page.h"
#include "kernel/riscv.h"
#include "user/user.h"

#define PAGE_COMPARE_PAGES 32200
#define PAGE_COMPARE_VERIFY_PAGES 64
#define PAGE_COMPARE_HOT_PAGES 128

static uint32
page_pattern(int page)
{
  return (uint32)page ^ 0x5a5aa5a5;
}

static int
run_workload(int policy, struct pagestats *stats)
{
  volatile char *pages;

  if (pagectl(PAGECTL_SET_POLICY, policy, 0) < 0)
    return -1;
  pagectl(PAGECTL_RESET_STATS, 0, 0);

  pages = sbrklazy(PAGE_COMPARE_PAGES * PGSIZE);
  if (pages == SBRK_ERROR)
    return -1;

  for (int i = 0; i < PAGE_COMPARE_PAGES; i++)
    *(volatile uint32 *)(pages + (uint64)i * PGSIZE) = page_pattern(i);
  for (int i = PAGE_COMPARE_PAGES - PAGE_COMPARE_HOT_PAGES;
       i < PAGE_COMPARE_PAGES; i++)
    (void)*(volatile uint32 *)(pages + (uint64)i * PGSIZE);
  for (int i = 0; i < PAGE_COMPARE_VERIFY_PAGES; i++)
    if (*(volatile uint32 *)(pages + (uint64)i * PGSIZE) !=
        page_pattern(i))
      return -1;

  if (pagectl(PAGECTL_GET_STATS, 0, stats) < 0)
    return -1;
  sbrk(-PAGE_COMPARE_PAGES * PGSIZE);
  if (stats->replacements == 0 || stats->disk_writes == 0 ||
      stats->disk_reads == 0)
    return -1;
  return 0;
}

int
main(void)
{
  struct pagestats fifo;
  struct pagestats lru;

  printf("========================================\n");
  printf("       PAGE REPLACEMENT COMPARISON\n");
  printf("========================================\n");
  printf("\nMetric                  FIFO       LRU\n");
  printf("----------------------------------------\n");

  if (run_workload(PAGE_POLICY_FIFO, &fifo) < 0) {
    fprintf(2, "pagecompare: FIFO workload failed\n");
    exit(1);
  }
  if (run_workload(PAGE_POLICY_LRU, &lru) < 0) {
    fprintf(2, "pagecompare: LRU workload failed\n");
    exit(1);
  }

  printf("Page Faults             %lu         %lu\n",
         fifo.page_faults, lru.page_faults);
  printf("Replacements            %lu         %lu\n",
         fifo.replacements, lru.replacements);
  printf("Disk Reads              %lu         %lu\n",
         fifo.disk_reads, lru.disk_reads);
  printf("Disk Writes             %lu         %lu\n",
         fifo.disk_writes, lru.disk_writes);
  printf("Execution Time (ticks)  %lu         %lu\n",
         fifo.execution_time, lru.execution_time);
  printf("Average Page Access     %lu         %lu\n",
         fifo.access_count ? fifo.execution_time / fifo.access_count : 0,
         lru.access_count ? lru.execution_time / lru.access_count : 0);
  printf("----------------------------------------\n");
  exit(0);
}
