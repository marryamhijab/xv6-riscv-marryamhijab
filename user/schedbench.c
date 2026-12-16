#include "kernel/types.h"
#include "kernel/sched.h"
#include "kernel/sysinfo.h"
#include "user/user.h"
#include "schedwork.h"

#define SCHEDBENCH_MAX_TRIALS 5

static const int algorithms[] = {
  SCHED_ALG_RR,
  SCHED_ALG_FCFS,
  SCHED_ALG_PRIORITY,
};

struct comparison_result {
  struct sched_metrics metrics[SCHED_WORKLOAD_MAX_JOBS];
  struct sched_aggregate aggregate;
  int pids[SCHED_WORKLOAD_MAX_JOBS];
};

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
    return "unknown";
  }
}

static int
check_no_conflicting_workload(void)
{
  struct sysinfo info;

  if (sysinfo(&info) < 0) {
    fprintf(2, "schedbench: could not inspect active processes\n");
    return -1;
  }
  if (info.active_processes != 3 ||
      info.running_processes + info.runnable_processes != 1 ||
      info.sleeping_processes != 2) {
    fprintf(2, "schedbench: run from an idle shell with no other active "
                "processes\n");
    return -1;
  }
  return 0;
}

static int
scenario_index(char *name)
{
  if (strcmp(name, "all") == 0)
    return -2;
  for (int i = 0; i < SCHED_WORKLOAD_COUNT; i++)
    if (strcmp(name, sched_workloads[i].name) == 0)
      return i;
  return -1;
}

static int
parse_trials(char *value)
{
  int result = 0;

  if (*value == 0)
    return -1;
  for (int i = 0; value[i]; i++) {
    if (value[i] < '0' || value[i] > '9')
      return -1;
    if (result > SCHEDBENCH_MAX_TRIALS / 10)
      return -1;
    result = result * 10 + value[i] - '0';
    if (result > SCHEDBENCH_MAX_TRIALS)
      return -1;
  }
  return result > 0 ? result : -1;
}

static void
usage(char *command)
{
  fprintf(2, "usage: %s [small|durations|arrivals|cpu|priority|all] "
             "[trials]\n", command);
  fprintf(2, "       %s [trials]\n", command);
  exit(1);
}

static int
run_workload(const struct sched_workload_scenario *scenario, int algorithm,
             struct comparison_result *result)
{
  struct sched_aggregate aggregate;
  int pids[SCHED_WORKLOAD_MAX_JOBS];
  int seen[SCHED_WORKLOAD_MAX_JOBS] = {0};
  int created = 0;
  int failed = 0;

  if (scenario == 0 || scenario->job_count <= 0 ||
      scenario->job_count > SCHED_WORKLOAD_MAX_JOBS) {
    fprintf(2, "schedbench: workload is empty or invalid\n");
    return -1;
  }
  if (check_no_conflicting_workload() < 0)
    return -1;
  if (schedctl(SCHEDCTL_SET_ALGORITHM, algorithm) < 0 ||
      schedstats(SCHEDSTATS_RESET, algorithm, 0) < 0) {
    fprintf(2, "schedbench: could not initialize %s statistics\n",
            algorithm_name(algorithm));
    return -1;
  }

  for (int i = 0; i < scenario->job_count; i++) {
    const struct sched_workload_job *job = &scenario->jobs[i];
    int pid;

    if (job->arrival_delay_ticks > 0 &&
        pause(job->arrival_delay_ticks) < 0) {
      fprintf(2, "schedbench: arrival delay failed\n");
      failed = 1;
      break;
    }

    if (schedctl(SCHEDCTL_SET_NEXT_CHILD_PRIORITY, job->priority) < 0) {
      fprintf(2, "schedbench: could not configure worker priority\n");
      failed = 1;
      break;
    }
    pid = fork();
    if (pid < 0) {
      fprintf(2, "schedbench: worker fork failed\n");
      failed = 1;
      break;
    }
    if (pid == 0) {
      sched_work_checksum(job->iterations);
      exit(0);
    }
    pids[created++] = pid;
  }

  if (created != scenario->job_count)
    failed = 1;

  for (int i = 0; i < created; i++) {
    struct sched_metrics metrics;
    int status = -1;
    int child_pid = schedwait(&status, &metrics);
    int job_index = -1;

    if (child_pid < 0) {
      fprintf(2, "schedbench: failed to collect worker metrics\n");
      failed = 1;
      for (int j = i; j < created; j++)
        wait(0);
      break;
    }

    for (int j = 0; j < created; j++)
      if (pids[j] == child_pid)
        job_index = j;
    if (job_index < 0 || seen[job_index]) {
      fprintf(2, "schedbench: unexpected worker completion\n");
      failed = 1;
    } else {
      seen[job_index] = 1;
      result->metrics[job_index] = metrics;
      result->pids[job_index] = child_pid;
    }
    if (status != 0) {
      fprintf(2, "schedbench: worker exited with status %d\n", status);
      failed = 1;
    }
  }

  for (int i = 0; i < created; i++)
    if (!seen[i])
      failed = 1;
  if (failed)
    return -1;

  if (schedstats(SCHEDSTATS_GET, algorithm, &aggregate) < 0) {
    fprintf(2, "schedbench: could not retrieve aggregate statistics\n");
    return -1;
  }
  if (aggregate.completed_processes == 0) {
    fprintf(2, "schedbench: no completed processes in statistics\n");
    return -1;
  }
  if (aggregate.total_processes != scenario->job_count ||
      aggregate.completed_processes != scenario->job_count) {
    fprintf(2, "schedbench: aggregate process counts do not match workload\n");
    return -1;
  }

  result->aggregate = aggregate;
  return 0;
}

static void
print_policy_result(const struct sched_workload_scenario *scenario,
                    int algorithm, const struct comparison_result *result)
{
  printf("policy=%s completed=%lu avg_waiting=%lu avg_turnaround=%lu "
         "avg_response=%lu total_cpu=%lu total_switches=%lu\n",
         algorithm_name(algorithm), result->aggregate.completed_processes,
         result->aggregate.average_waiting_time,
         result->aggregate.average_turnaround_time,
         result->aggregate.average_response_time,
         result->aggregate.total_cpu_execution_time,
         result->aggregate.total_context_switches);
  for (int i = 0; i < scenario->job_count; i++) {
    const struct sched_workload_job *job = &scenario->jobs[i];
    const struct sched_metrics *metrics = &result->metrics[i];

    printf("  job=%d pid=%d iterations=%lu priority=%d arrival=%lu "
           "first=%lu completion=%lu response=%lu waiting=%lu "
           "turnaround=%lu cpu=%lu switches=%lu\n",
           i, result->pids[i], job->iterations, job->priority,
           metrics->arrival_time, metrics->first_execution_time,
           metrics->completion_time, metrics->response_time,
           metrics->waiting_time, metrics->turnaround_time,
           metrics->cpu_execution_time, metrics->context_switch_count);
  }
}

#define COMPARISON_ROWS 6
#define COMPARISON_COLUMNS 5
#define COMPARISON_VALUE_SIZE 21

static void
format_uint64(uint64 value, char *buffer)
{
  char reversed[COMPARISON_VALUE_SIZE];
  int digits = 0;

  do {
    reversed[digits++] = '0' + value % 10;
    value /= 10;
  } while (value != 0);

  for (int i = 0; i < digits; i++)
    buffer[i] = reversed[digits - i - 1];
  buffer[digits] = 0;
}

static void
format_best_metric(uint64 values[SCHED_ALGORITHM_COUNT], char *buffer)
{
  uint64 best = values[0];
  int length = 0;

  for (int i = 1; i < SCHED_ALGORITHM_COUNT; i++)
    if (values[i] < best)
      best = values[i];

  buffer[0] = 0;
  for (int i = 0; i < SCHED_ALGORITHM_COUNT; i++) {
    if (values[i] == best) {
      if (length > 0)
        buffer[length++] = '/';
      char *name = algorithm_name(algorithms[i]);
      int name_length = strlen(name);
      memmove(buffer + length, name, name_length + 1);
      length += name_length;
    }
  }
}

static void
print_table_border(int widths[COMPARISON_COLUMNS])
{
  printf("+");
  for (int column = 0; column < COMPARISON_COLUMNS; column++) {
    for (int i = 0; i < widths[column] + 2; i++)
      printf("-");
    printf("+");
  }
  printf("\n");
}

static void
print_table_row(const char *cells[COMPARISON_COLUMNS],
                int widths[COMPARISON_COLUMNS])
{
  printf("|");
  for (int column = 0; column < COMPARISON_COLUMNS; column++) {
    int padding = widths[column] - strlen(cells[column]);

    printf(" ");
    if (column > 0 && column < 4)
      for (int i = 0; i < padding; i++)
        printf(" ");
    printf("%s", cells[column]);
    if (column == 0 || column == 4)
      for (int i = 0; i < padding; i++)
        printf(" ");
    printf(" |");
  }
  printf("\n");
}

static void
print_comparison(const struct sched_workload_scenario *scenario, int trial,
                 struct comparison_result results[SCHED_ALGORITHM_COUNT])
{
  static const char *metric_names[COMPARISON_ROWS] = {
    "Completed Processes",
    "Average Waiting Time",
    "Average Turnaround Time",
    "Average Response Time",
    "Total CPU Execution Time",
    "Context Switches",
  };
  static const char *headers[COMPARISON_COLUMNS] = {
    "Metric", "RR", "FCFS", "Priority", "Best",
  };
  uint64 values[COMPARISON_ROWS][SCHED_ALGORITHM_COUNT];
  char value_text[COMPARISON_ROWS][SCHED_ALGORITHM_COUNT]
                 [COMPARISON_VALUE_SIZE];
  char best_text[COMPARISON_ROWS][COMPARISON_VALUE_SIZE];
  int widths[COMPARISON_COLUMNS] = {24, 9, 9, 9, 8};

  printf("Scenario: %s | Trial: %d\n", scenario->name, trial);
  printf("Timing values use RISC-V time-counter units.\n");
  for (int i = 0; i < SCHED_ALGORITHM_COUNT; i++) {
    struct sched_aggregate *aggregate = &results[i].aggregate;

    values[0][i] = aggregate->completed_processes;
    values[1][i] = aggregate->average_waiting_time;
    values[2][i] = aggregate->average_turnaround_time;
    values[3][i] = aggregate->average_response_time;
    values[4][i] = aggregate->total_cpu_execution_time;
    values[5][i] = aggregate->total_context_switches;
  }

  for (int row = 0; row < COMPARISON_ROWS; row++) {
    for (int i = 0; i < SCHED_ALGORITHM_COUNT; i++) {
      format_uint64(values[row][i], value_text[row][i]);
      int column = i + 1;
      int length = strlen(value_text[row][i]);
      if (length > widths[column])
        widths[column] = length;
    }
    if (row == 0 || row == 5) {
      strcpy(best_text[row], "-");
    } else {
      format_best_metric(values[row], best_text[row]);
    }
    int best_length = strlen(best_text[row]);
    if (best_length > widths[4])
      widths[4] = best_length;
  }

  for (int column = 0; column < COMPARISON_COLUMNS; column++) {
    int length = strlen(headers[column]);
    if (length > widths[column])
      widths[column] = length;
  }

  const char *cells[COMPARISON_COLUMNS];
  print_table_border(widths);
  for (int column = 0; column < COMPARISON_COLUMNS; column++)
    cells[column] = headers[column];
  print_table_row(cells, widths);
  print_table_border(widths);

  for (int row = 0; row < COMPARISON_ROWS; row++) {
    cells[0] = metric_names[row];
    for (int i = 0; i < SCHED_ALGORITHM_COUNT; i++)
      cells[i + 1] = value_text[row][i];
    cells[4] = best_text[row];
    print_table_row(cells, widths);
  }
  print_table_border(widths);
}

int
main(int argc, char *argv[])
{
  int first_scenario = 0;
  int last_scenario = SCHED_WORKLOAD_COUNT - 1;
  int trials = 1;
  int previous_algorithm;

  if (argc > 3)
    usage(argv[0]);
  if (argc == 2) {
    int parsed_trials = parse_trials(argv[1]);
    if (parsed_trials > 0) {
      trials = parsed_trials;
    } else {
      int selected = scenario_index(argv[1]);
      if (selected == -1)
        usage(argv[0]);
      if (selected >= 0)
        first_scenario = last_scenario = selected;
    }
  } else if (argc == 3) {
    int selected = scenario_index(argv[1]);
    trials = parse_trials(argv[2]);
    if (selected == -1 || trials < 1)
      usage(argv[0]);
    if (selected >= 0)
      first_scenario = last_scenario = selected;
  }

  if (check_no_conflicting_workload() < 0)
    exit(1);
  previous_algorithm = schedctl(SCHEDCTL_GET_ALGORITHM, 0);
  if (previous_algorithm < 0) {
    fprintf(2, "schedbench: could not retrieve active scheduling policy\n");
    exit(1);
  }

  for (int scenario = first_scenario; scenario <= last_scenario; scenario++) {
    for (int trial = 1; trial <= trials; trial++) {
      struct comparison_result results[SCHED_ALGORITHM_COUNT];

      for (int i = 0; i < SCHED_ALGORITHM_COUNT; i++) {
        printf("Running scenario=%s trial=%d algorithm=%s\n",
               sched_workloads[scenario].name, trial,
               algorithm_name(algorithms[i]));
        if (run_workload(&sched_workloads[scenario], algorithms[i],
                         &results[i]) < 0) {
          fprintf(2, "schedbench: comparison incomplete for %s trial=%d "
                     "policy=%s\n",
                  sched_workloads[scenario].name, trial,
                  algorithm_name(algorithms[i]));
          if (i > 0)
            printf("partial comparison scenario=%s trial=%d\n",
                   sched_workloads[scenario].name, trial);
          for (int j = 0; j < i; j++)
            print_policy_result(&sched_workloads[scenario], algorithms[j],
                                &results[j]);
          if (schedctl(SCHEDCTL_SET_ALGORITHM, previous_algorithm) < 0)
            fprintf(2, "schedbench: failed to restore scheduling policy\n");
          exit(1);
        }
      }
      print_comparison(&sched_workloads[scenario], trial, results);
    }
  }

  if (schedctl(SCHEDCTL_SET_ALGORITHM, previous_algorithm) < 0) {
    fprintf(2, "schedbench: failed to restore scheduling policy\n");
    exit(1);
  }
  return 0;
}
