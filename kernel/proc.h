// Saved registers for kernel context switches.
#include "sched.h"

struct context {
  uint64 ra;
  uint64 sp;

  // callee-saved
  uint64 s0;
  uint64 s1;
  uint64 s2;
  uint64 s3;
  uint64 s4;
  uint64 s5;
  uint64 s6;
  uint64 s7;
  uint64 s8;
  uint64 s9;
  uint64 s10;
  uint64 s11;
};

// Per-CPU state.
struct cpu {
  struct proc *proc;      // The process running on this cpu, or null.
  struct context context; // swtch() here to enter scheduler().
  int noff;               // Depth of push_off() nesting.
  int intena;             // Were interrupts enabled before push_off()?
  uint64 timer_interrupts;    // Local periodic timer events.
  uint64 sched_quantum_start; // Timer count at the current dispatch.
};

extern struct cpu cpus[NCPU];
extern struct spinlock scheduler_lock;
extern struct scheduler_config scheduler_config;

// Per-thread data for trap handling in trampoline.S. Each trapframe page
// occupies a supervisor-only slot below the trampoline in the user page table.
// uservec saves user registers in the selected trapframe, then initializes
// registers from its
// kernel_sp, kernel_hartid, kernel_satp, and jumps to kernel_trap.
// prepare_return() and userret in trampoline.S set up
// the trapframe's kernel_*, restore user registers from the
// trapframe, switch to the user page table, and enter user space.
struct trapframe {
  /*   0 */ uint64 kernel_satp;   // kernel page table
  /*   8 */ uint64 kernel_sp;     // top of process's kernel stack
  /*  16 */ uint64 kernel_trap;   // usertrap()
  /*  24 */ uint64 epc;           // saved user program counter
  /*  32 */ uint64 kernel_hartid; // saved kernel tp
  /*  40 */ uint64 ra;
  /*  48 */ uint64 sp;
  /*  56 */ uint64 gp;
  /*  64 */ uint64 tp;
  /*  72 */ uint64 t0;
  /*  80 */ uint64 t1;
  /*  88 */ uint64 t2;
  /*  96 */ uint64 s0;
  /* 104 */ uint64 s1;
  /* 112 */ uint64 a0;
  /* 120 */ uint64 a1;
  /* 128 */ uint64 a2;
  /* 136 */ uint64 a3;
  /* 144 */ uint64 a4;
  /* 152 */ uint64 a5;
  /* 160 */ uint64 a6;
  /* 168 */ uint64 a7;
  /* 176 */ uint64 s2;
  /* 184 */ uint64 s3;
  /* 192 */ uint64 s4;
  /* 200 */ uint64 s5;
  /* 208 */ uint64 s6;
  /* 216 */ uint64 s7;
  /* 224 */ uint64 s8;
  /* 232 */ uint64 s9;
  /* 240 */ uint64 s10;
  /* 248 */ uint64 s11;
  /* 256 */ uint64 t3;
  /* 264 */ uint64 t4;
  /* 272 */ uint64 t5;
  /* 280 */ uint64 t6;
};

enum procstate { UNUSED, USED, SLEEPING, RUNNABLE, RUNNING, ZOMBIE };

struct proc;
struct sleeplock;

// Shared by all execution contexts that belong to one process.
struct address_space {
  struct spinlock lock; // Protects ownership metadata, not faultable VM work.
  struct sleeplock *vm_lock;
  pagetable_t pagetable;
  uint64 sz;
  uint references; // Protected by thread_group.lock.
};

struct thread_group {
  struct spinlock lock;
  int pid;
  struct proc *leader; // Stable process representative; changed if joined.
  struct thread_group *parent_group;
  struct proc *threads; // Live or unjoined slots; joined slots are removed.
  uint active_threads;  // Non-zombie execution contexts.
  uint references;      // Proc slots retaining this group; group lock protected.
  struct sched_proc_stats joined_stats; // Statistics retained after join.
  struct file *ofile[NOFILE]; // Shared open-file descriptor table.
  struct inode *cwd;           // Shared current working directory.
  char name[16];               // Shared process name.
  int exit_status;             // Status returned when the group exits.
  int exit_requested;          // Process-wide exit has selected exit_status.
  int resources_released;      // Set when the last active context exits.
  struct address_space address_space;
};

// Per-thread execution-context state.
struct proc {
  struct spinlock lock;

  // p->lock must be held when using these:
  enum procstate state; // Process state
  void *chan;           // If non-zero, sleeping on chan
  int killed;           // If non-zero, have been killed
  int pid;              // Group PID mirror for existing PID-based kernel paths.
  uint64 tid;           // Unique execution-context ID, separate from pid.
  struct thread_group *group;
  struct address_space *address_space;
  struct proc *thread_next;
  int thread_active;    // Cleared exactly once when this context exits.
  int join_claimed;     // Protected by group->lock.
  uint64 exit_value;    // Result returned by thread_join.
  int priority;         // Scheduler priority; protected by p->lock
  int next_child_priority; // One-shot priority override for the next fork.
  struct sched_proc_stats sched_stats; // Protected by p->lock

  // wait_lock must be held when using this:
  struct thread_group *parent_group;

  // these are private to the process, so p->lock need not be held.
  uint64 kstack;               // Virtual address of kernel stack
  uint64 sz;                   // Address-space size mirror for existing paths.
  uint64 user_stack_start;     // Inclusive bounds of this context's user stack.
  uint64 user_stack_end;
  pagetable_t pagetable;       // Address-space page-table mirror.
  struct trapframe *trapframe; // data page for trampoline.S
  uint64 trapframe_va;         // Per-proc-slot mapping in the shared page table.
  int trapframe_mapped;
  struct context context;      // swtch() here to run process
  char name[16];               // Per-slot diagnostic copy of the group name.
};
