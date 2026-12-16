# Page Replacement Test Report

## Test environment

- RISC-V xv6 in QEMU
- Single CPU for focused tests
- Isolated copy of `fs.img`
- Native build and filesystem generation completed

## Build verification

| Check | Result |
| --- | --- |
| `make` | PASS |
| `make fs.img` | PASS |
| Native `git diff --check` | PASS |

The existing RWX kernel load-segment linker warning remains.

## FIFO/LRU smoke tests

| Test | Result |
| --- | --- |
| `pageselect get` | PASS; default FIFO |
| `pagetest fifo` | PASS; 32 faults, 0 replacements |
| `pagetest lru` | PASS; 32 faults, 0 replacements |
| `pagecompare` | PASS; table produced with actual counters |

Measured current comparison:

| Metric | FIFO | LRU |
| --- | ---: | ---: |
| Page Faults | 32 | 32 |
| Replacements | 0 | 0 |
| Disk Reads | 0 | 0 |
| Disk Writes | 0 | 0 |

The workloads did not exhaust available physical memory. They verify fault
counting and content correctness, but do not demonstrate an eviction/disk
replacement under pressure.

## Swap tests

Slot allocation/release, read/write, and invalid-slot code compile and are
present, but no dedicated storage-exhaustion or I/O-failure QEMU workload
was completed.

## Process tests

| Test | Result |
| --- | --- |
| `forktest` | PASS |
| `usertests sbrkbasic` | PASS |
| `usertests sbrkmuch` | PASS after tracker pool expansion |

## Existing quick regression

`usertests -q` passed many tests, including scheduling, metrics, workload,
fork/wait, file operations, and `sbrkbasic`, but stopped at `test mem`.

## Critical unresolved regression

`usertests mem` fails with:

```text
test mem: panic: sched locks
```

The failure was reproduced by:

```text
usertests mem
```

The lock invariant failure occurs in memory allocation/free churn and prevents
the module from meeting the lifecycle/memory-safety completion criteria.

## Not verified

- Actual FIFO eviction under proven physical-pressure workload
- Actual LRU eviction under proven physical-pressure workload
- Dirty victim write plus exact restoration
- Swap exhaustion stress
- Disk I/O failure injection
- Multicore concurrent fault/eviction
- Remote TLB shootdown
- Full `usertests` slow suite

## Final status

The module is **NOT COMPLETE**. Build, basic page faulting, policy selection,
fork/sbrk smoke tests, scheduling, and System Statistics/scheduling focused
checks can be reported, but the unresolved `mem` panic and lack of
pressure-based FIFO/LRU verification are completion blockers.
