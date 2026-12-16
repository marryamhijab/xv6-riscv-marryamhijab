#ifndef _SCHEDWORK_H_
#define _SCHEDWORK_H_

#include "kernel/types.h"
#include "kernel/sched.h"

#define SCHED_WORKLOAD_COUNT 5
#define SCHED_WORKLOAD_MAX_JOBS 4

struct sched_workload_job {
  uint64 iterations;
  int arrival_delay_ticks;
  int priority;
};

struct sched_workload_scenario {
  const char *name;
  int job_count;
  struct sched_workload_job jobs[SCHED_WORKLOAD_MAX_JOBS];
};

static const struct sched_workload_scenario sched_workloads[] = {
  {
    "small",
    3,
    {
      {10000, 0, SCHED_DEFAULT_PRIORITY},
      {20000, 0, SCHED_DEFAULT_PRIORITY},
      {30000, 0, SCHED_DEFAULT_PRIORITY},
    },
  },
  {
    "durations",
    3,
    {
      {250000, 0, SCHED_DEFAULT_PRIORITY},
      {1000000, 0, SCHED_DEFAULT_PRIORITY},
      {3000000, 0, SCHED_DEFAULT_PRIORITY},
    },
  },
  {
    "arrivals",
    4,
    {
      {500000, 0, SCHED_DEFAULT_PRIORITY},
      {500000, 0, SCHED_DEFAULT_PRIORITY},
      {500000, 1, SCHED_DEFAULT_PRIORITY},
      {500000, 1, SCHED_DEFAULT_PRIORITY},
    },
  },
  {
    "cpu",
    4,
    {
      {2000000, 0, SCHED_DEFAULT_PRIORITY},
      {2000000, 0, SCHED_DEFAULT_PRIORITY},
      {2000000, 0, SCHED_DEFAULT_PRIORITY},
      {2000000, 0, SCHED_DEFAULT_PRIORITY},
    },
  },
  {
    "priority",
    4,
    {
      {1000000, 0, 3},
      {1000000, 0, 2},
      {1000000, 0, 1},
      {1000000, 0, 0},
    },
  },
};

static uint64
sched_work_checksum(uint64 iterations)
{
  volatile uint64 checksum = 0x9e3779b97f4a7c15ULL;

  for (uint64 i = 0; i < iterations; i++)
    checksum = (checksum ^ i) * 0x100000001b3ULL;
  return checksum;
}

#endif
