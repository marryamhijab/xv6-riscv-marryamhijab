#ifndef _SCHED_H_
#define _SCHED_H_

enum sched_algorithm {
  SCHED_ALG_RR = 0,
  SCHED_ALG_FCFS,
  SCHED_ALG_PRIORITY,
};

#define SCHED_ALGORITHM_COUNT 3

enum schedctl_operation {
  SCHEDCTL_GET_ALGORITHM = 1,
  SCHEDCTL_SET_ALGORITHM,
  SCHEDCTL_SET_SELF_PRIORITY,
  SCHEDCTL_SET_NEXT_CHILD_PRIORITY,
};

enum schedstats_operation {
  SCHEDSTATS_GET = 1,
  SCHEDSTATS_RESET,
};

#define SCHED_DEFAULT_PRIORITY 1
#define SCHED_MIN_PRIORITY 0
#define SCHED_MAX_PRIORITY 3
#define SCHED_TIMER_INTERVAL 1000000ULL // periodic timer cadence, time units
#define SCHED_DEFAULT_TIME_QUANTUM SCHED_TIMER_INTERVAL // one timer interval

// All times are RISC-V time-counter units.
struct sched_metrics {
  uint64 arrival_time;
  uint64 first_execution_time;
  uint64 completion_time;
  uint64 cpu_execution_time;
  uint64 waiting_time;
  uint64 response_time;
  uint64 turnaround_time;
  uint64 context_switch_count;
};

struct sched_aggregate {
  uint64 total_processes;
  uint64 completed_processes;
  uint64 total_waiting_time;
  uint64 total_turnaround_time;
  uint64 total_response_time;
  uint64 total_cpu_execution_time;
  uint64 total_context_switches;
  uint64 average_waiting_time;
  uint64 average_turnaround_time;
  uint64 average_response_time;
};

// Timestamps and durations use the RISC-V time counter's units.
struct sched_proc_stats {
  uint64 arrival_time;
  uint64 ready_sequence;
  uint64 ready_since;
  uint64 first_execution_time;
  uint64 completion_time;
  uint64 run_started;
  uint64 cpu_execution_time;
  uint64 waiting_time;
  uint64 response_time;
  uint64 turnaround_time;
  uint64 context_switch_count;
  uint64 aggregate_epoch;
  int aggregate_algorithm;
  int arrival_set;
  int started;
  int aggregate_tracked;
};

struct scheduler_config {
  enum sched_algorithm algorithm;
  uint64 time_quantum;
};

#endif
