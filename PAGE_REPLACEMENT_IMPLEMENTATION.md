# Page Replacement Implementation Report

## Objective

This document describes the implemented page-replacement components in the
repository and identifies the remaining limitations. It does not claim full
completion beyond executable behavior verified by this task.

## Important kernel changes

### Swap storage

`kernel/param.h` reserves 2048 4 KiB swap pages after `FSSIZE`:

- filesystem size: 2000 1 KiB blocks
- swap start: block 2000
- swap capacity: 8192 1 KiB blocks
- raw disk image size: 10192 blocks

`mkfs/mkfs.c` expands the raw image to `DISK_SIZE`. The filesystem superblock
still uses `FSSIZE`, so normal filesystem allocation remains outside the swap
tail.

`kernel/swap.c` provides:

- locked slot allocation
- duplicate-free slot release
- slot validation
- 4 KiB page read/write through existing virtio/buffer-cache code
- disk error propagation through `buf.error`

### Page metadata

`kernel/page.h` and `kernel/page.c` provide:

- PID and virtual/physical address tracking
- FIFO arrival sequence
- software LRU access sequence
- resident, evicting, swapped, loading, and free states
- dirty state
- swap-slot state
- eligibility and PTE permissions
- active-operation pinning and cleanup request fields
- fixed metadata pool

The pool size is 32768 records.

### Allocation integration

`uvmalloc()`, `uvmcopy()`, lazy `vmfault()`, `uvmunmap()`, and
`proc_freepagetable()` call the page subsystem.

When a 4 KiB physical frame is unavailable, `page_alloc_frame()` invokes
FIFO or LRU victim selection.

### FIFO

FIFO selects the resident eligible page with the smallest arrival sequence.
Eviction:

1. reserves `PAGE_EVICTING`
2. allocates a swap slot when the victim is dirty
3. writes dirty contents
4. validates the owner PTE
5. clears the PTE
6. flushes the local TLB
7. marks `PAGE_SWAPPED`
8. returns the physical frame

### LRU

LRU selects the resident eligible page with the smallest software access
sequence.

The repository has no hardware A/D PTE support. Switching to LRU clears
`PTE_U` on eligible resident pages and uses load/store faults to restore access
and advance the access sequence. Store faults mark dirty.

### Page restoration

Swapped metadata lookup in `vmfault()`:

1. validates process address and eligibility
2. distinguishes resident and swapped records
3. marks `PAGE_LOADING`
4. obtains a frame
5. reads the swap slot
6. restores PTE permissions
7. flushes the local TLB
8. releases the swap slot
9. marks the page resident

Missing metadata and invalid addresses do not become zero-filled allocations.

### Process lifecycle

Resident fork pages are copied into independent child frames.
Swapped fork pages are read and copied to independent child swap slots.

Exit, wait, process reuse, exec, and shrink paths call page metadata cleanup.
Active copy operations pin resident pages.

### Counters and interface

`sys_pagectl` supports:

- `PAGECTL_GET_POLICY`
- `PAGECTL_SET_POLICY`
- `PAGECTL_RESET_STATS`
- `PAGECTL_GET_STATS`

Statistics include page faults, replacements, disk reads, disk writes,
access count, and execution time.

User commands:

- `pageselect get|fifo|lru`
- `pagectl get|fifo|lru`
- `pagetest [fifo|lru]`
- `pagecompare`

## Known incomplete areas

- Full multicore TLB shootdown is not implemented.
- The 32-page comparison workload does not force physical-memory replacement.
- Actual replacement/restore behavior is not covered by a deterministic
  physical-pressure test in the delivered report.
- The isolated `usertests mem` test currently panics with `sched locks`.
- This failure prevents the module from being marked complete under
  Card 12's full completion criteria.

## Build result

The project builds with `make && make fs.img`. The kernel linker retains the
existing RWX LOAD-segment warning.
