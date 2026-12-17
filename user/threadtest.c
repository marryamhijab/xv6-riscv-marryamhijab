#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

#define THREAD_STACK_SIZE 4096
#define MUTEX_WORKERS 4
#define MUTEX_ITERATIONS 500
#define IDENTITY_WORKERS 3

struct thread_observation {
  int index;
  int tid;
  int pid;
  int shared_value;
  uint64 stack_base;
  uint64 stack_marker;
};

static struct thread_mutex counter_mutex;
static struct thread_observation observations[IDENTITY_WORKERS];
static volatile int shared_counter;
static volatile int shared_visibility;
static volatile int next_visibility_writer;
static volatile int identity_workers_done;
static volatile int identity_release;
static volatile int mutex_error;
static volatile int unlock_attempt_done;
static volatile int leader_exit_started;
static volatile int target_finished;
static volatile int target_pid_ok;
static volatile int target_tid;
static volatile int exit_worker_started;
static volatile int unsupported_ops_done;
static int nonowner_unlock_result;
static int multithread_fork_result;
static int multithread_exec_result;
static int process_id;
static int leader_tid;

static void
identity_worker(void *arg)
{
  struct thread_observation *observation = arg;
  volatile int stack_marker = observation->index;

  while (next_visibility_writer != observation->index)
    pause(1);
  observation->tid = thread_self();
  observation->pid = getpid();
  observation->shared_value = shared_visibility;
  observation->stack_marker = (uint64)&stack_marker;
  shared_visibility = 1000 + observation->index;
  next_visibility_writer++;
  identity_workers_done++;
  while (!identity_release)
    pause(1);
  thread_exit((void *)(uint64)(observation->index + 100));
}

static void
demo_fail(char *message)
{
  printf("%s FAILED\n", message);
  exit(1);
}

static void
unlock_attempt(void *arg)
{
  (void)arg;
  nonowner_unlock_result = thread_mutex_unlock(&counter_mutex);
  unlock_attempt_done = 1;
}

static void
counter_worker(void *arg)
{
  (void)arg;
  for (int i = 0; i < MUTEX_ITERATIONS; i++) {
    if (thread_mutex_lock(&counter_mutex) < 0) {
      mutex_error = 1;
      return;
    }
    shared_counter++;
    if (i == 0)
      pause(1);
    if (thread_mutex_unlock(&counter_mutex) < 0) {
      mutex_error = 1;
      return;
    }
  }
}

static void
target(void *arg)
{
  (void)arg;
  target_pid_ok = getpid() == process_id;
  target_finished = 1;
  thread_exit((void *)(uint64)0x1234);
}

static void
exit_sleeper(void *arg)
{
  (void)arg;
  exit_worker_started = 1;
  for (;;)
    pause(10);
}

static void
unsupported_ops(void *arg)
{
  (void)arg;
  char *args[] = {"echo", "unexpected", 0};

  multithread_fork_result = fork();
  multithread_exec_result = exec("/echo", args);
  unsupported_ops_done = 1;
}

static void
joiner(void *arg)
{
  (void)arg;
  void *target_value = 0;
  void *leader_value = 0;
  int tid = thread_self();
  int passed = tid != process_id && tid != leader_tid;

  while (!leader_exit_started || !target_finished)
    pause(1);
  if (!target_pid_ok)
    passed = 0;

  if (thread_join(-1, 0) != -1)
    passed = 0;
  if (thread_join(target_tid, (void **)1) != -1)
    passed = 0;
  if (thread_join(target_tid, &target_value) != 0 ||
      target_value != (void *)(uint64)0x1234)
    passed = 0;
  if (thread_join(target_tid, 0) != -1)
    passed = 0;
  if (thread_join(tid, 0) != -1)
    passed = 0;
  if (thread_join(leader_tid, &leader_value) != 0 ||
      leader_value != (void *)(uint64)0x5678)
    passed = 0;

  if (!passed) {
    printf("Thread exit/join validation .... FAILED\n");
    exit(1);
  }
  printf("\n========================================\n");
  printf("       THREADING DEMO PASSED\n");
  printf("========================================\n");
}

int
main(void)
{
  void *stack;
  int identity_tids[IDENTITY_WORKERS];
  int worker_tids[MUTEX_WORKERS];
  int unlock_tid;
  int child_status = -1;

  leader_tid = thread_self();
  process_id = getpid();

  printf("========================================\n");
  printf("       KERNEL LEVEL THREADING DEMO\n");
  printf("========================================\n\n");

  printf("[STEP 1] THREAD CREATION\n");
  shared_visibility = 700;
  for (int i = 0; i < IDENTITY_WORKERS; i++) {
    stack = malloc(THREAD_STACK_SIZE);
    if (stack == 0) {
      printf("Creating Thread %d ........ FAILED\n", i + 1);
      exit(1);
    }
    observations[i].index = i;
    observations[i].stack_base = (uint64)stack;
    observations[i].tid = 0;
    observations[i].pid = 0;
    observations[i].shared_value = 0;
    observations[i].stack_marker = 0;
    identity_tids[i] = thread_create(identity_worker, &observations[i],
                                     stack, THREAD_STACK_SIZE);
    if (identity_tids[i] < 0) {
      printf("Creating Thread %d ........ FAILED\n", i + 1);
      exit(1);
    }
    printf("Creating Thread %d ........ SUCCESS\n", i + 1);
  }

  while (identity_workers_done != IDENTITY_WORKERS)
    pause(1);

  for (int i = 0; i < IDENTITY_WORKERS; i++) {
    if (observations[i].tid != identity_tids[i] ||
        observations[i].tid == leader_tid ||
        observations[i].pid != process_id) {
      demo_fail("Thread identification ........");
    }
    for (int j = 0; j < i; j++)
      if (observations[i].tid == observations[j].tid ||
          (observations[i].stack_base <
               observations[j].stack_base + THREAD_STACK_SIZE &&
           observations[j].stack_base <
               observations[i].stack_base + THREAD_STACK_SIZE))
        demo_fail("Thread identification ........");
  }

  printf("\n[STEP 2] THREAD IDENTIFICATION\n");
  printf("Process ID (PID) ........  %d\n", process_id);
  printf("Thread 1 ID (TID) .......  %d\n", observations[0].tid);
  printf("Thread 2 ID (TID) .......  %d\n", observations[1].tid);

  printf("\n[STEP 3] SHARED ADDRESS SPACE\n");
  for (int i = 0; i < IDENTITY_WORKERS; i++) {
    int expected_shared_value = i == 0 ? 700 : 999 + i;

    if (observations[i].shared_value != expected_shared_value)
      demo_fail("Shared variable access ..");
    if (observations[i].stack_marker < observations[i].stack_base ||
        observations[i].stack_marker >=
            observations[i].stack_base + THREAD_STACK_SIZE)
      demo_fail("Thread stack isolation ....");
    for (int j = 0; j < i; j++)
      if (observations[i].stack_base <
              observations[j].stack_base + THREAD_STACK_SIZE &&
          observations[j].stack_base <
              observations[i].stack_base + THREAD_STACK_SIZE)
        demo_fail("Thread stack isolation ....");
  }
  printf("Shared variable access .. SUCCESS\n");
  if (shared_visibility != 1000 + IDENTITY_WORKERS - 1)
    demo_fail("Shared memory update ....");
  printf("Shared memory update .... SUCCESS\n");

  printf("\n[STEP 4] THREAD SCHEDULING\n");
  if (identity_workers_done != IDENTITY_WORKERS)
    demo_fail("Thread execution ........");
  printf("Thread execution ........ SUCCESS\n");

  identity_release = 1;
  for (int i = 0; i < IDENTITY_WORKERS; i++) {
    void *retval = 0;

    if (thread_join(identity_tids[i], &retval) < 0 ||
        retval != (void *)(uint64)(i + 100) ||
        observations[i].tid != identity_tids[i])
      demo_fail("Thread termination ........");
  }
  printf("\n[STEP 5] THREAD EXIT & JOIN\n");
  printf("Thread termination ...... SUCCESS\n");
  printf("Thread join ............. SUCCESS\n");

  printf("\n[STEP 6] MUTEX SYNCHRONIZATION\n");
  if (thread_mutex_init(&counter_mutex) < 0 ||
      thread_mutex_init((struct thread_mutex *)(uint64)1) != -1)
    demo_fail("Mutex initialization ....");
  printf("Mutex initialization .... SUCCESS\n");

  if (thread_mutex_lock(&counter_mutex) < 0)
    demo_fail("Mutex lock .............");
  stack = malloc(THREAD_STACK_SIZE);
  if (stack == 0)
    demo_fail("Mutex lock .............");
  unlock_tid = thread_create(unlock_attempt, 0, stack, THREAD_STACK_SIZE);
  if (unlock_tid < 0)
    demo_fail("Mutex lock .............");
  while (!unlock_attempt_done)
    pause(1);
  if (thread_join(unlock_tid, 0) < 0 ||
      nonowner_unlock_result != -1 ||
      thread_mutex_unlock(&counter_mutex) < 0)
    demo_fail("Mutex unlock ...........");

  for (int i = 0; i < MUTEX_WORKERS; i++) {
    stack = malloc(THREAD_STACK_SIZE);
    if (stack == 0)
      demo_fail("Mutex lock .............");
    worker_tids[i] =
        thread_create(counter_worker, 0, stack, THREAD_STACK_SIZE);
    if (worker_tids[i] < 0)
      demo_fail("Mutex lock .............");
  }
  for (int i = 0; i < MUTEX_WORKERS; i++)
    if (thread_join(worker_tids[i], 0) < 0)
      demo_fail("Mutex unlock ...........");
  if (mutex_error || shared_counter != MUTEX_WORKERS * MUTEX_ITERATIONS)
    demo_fail("Counter verification ...");
  printf("Mutex lock ............. SUCCESS\n");
  printf("Mutex unlock ........... SUCCESS\n");
  printf("Counter verification ... %d\n", shared_counter);

  stack = malloc(THREAD_STACK_SIZE);
  if (stack == 0)
    demo_fail("Multithread lifecycle .........");
  int unsupported_tid =
      thread_create(unsupported_ops, 0, stack, THREAD_STACK_SIZE);
  if (unsupported_tid < 0)
    demo_fail("Multithread lifecycle .........");
  while (!unsupported_ops_done)
    pause(1);
  if (thread_join(unsupported_tid, 0) < 0 ||
      multithread_fork_result != -1 || multithread_exec_result != -1) {
    demo_fail("Multithread lifecycle .........");
  }

  int child = fork();
  if (child == 0)
    exit(thread_mutex_lock(&counter_mutex) == -1 ? 0 : 1);
  if (child < 0 || wait(&child_status) != child || child_status != 0) {
    demo_fail("Cross-group mutex ..............");
  }

  child = fork();
  if (child == 0) {
    stack = malloc(THREAD_STACK_SIZE);
    if (stack == 0 ||
        thread_create(exit_sleeper, 0, stack, THREAD_STACK_SIZE) < 0)
      exit(1);
    while (!exit_worker_started)
      pause(1);
    pause(1);
    exit(0);
  }
  child_status = -1;
  if (child < 0 || wait(&child_status) != child || child_status != 0) {
    demo_fail("Process exit cleanup ...........");
  }

  void *target_stack = malloc(THREAD_STACK_SIZE);
  void *joiner_stack = malloc(THREAD_STACK_SIZE);
  if (target_stack == 0 || joiner_stack == 0)
    demo_fail("Thread exit/join validation ....");
  target_tid = thread_create(target, 0, target_stack, THREAD_STACK_SIZE);
  if (target_tid < 0 ||
      thread_create(joiner, 0, joiner_stack, THREAD_STACK_SIZE) < 0) {
    demo_fail("Thread exit/join validation ....");
  }

  leader_exit_started = 1;
  thread_exit((void *)(uint64)0x5678);
}
