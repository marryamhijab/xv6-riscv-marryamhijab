// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"
#include "sysinfo.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
  uint64 total_pages;
  uint64 free_pages;
  uint64 page_allocations;
} kmem;



void
getmemstats(struct sysinfo *info)
{
  acquire(&kmem.lock);
  uint64 total = kmem.total_pages * PGSIZE;
  uint64 free = kmem.free_pages * PGSIZE;
  uint64 allocs = kmem.page_allocations;
  uint64 allocated_pages =
      kmem.total_pages >= kmem.free_pages
          ? kmem.total_pages - kmem.free_pages
          : 0;
  release(&kmem.lock);

  info->total_memory = total;
  info->free_memory = free;
  info->used_memory = total >= free ? total - free : 0;
  info->memory_utilization =
      total ? (info->used_memory * 100) / total : 0;
  info->page_allocations = allocs;
  info->allocated_memory = allocated_pages * PGSIZE;
  info->current_allocated_pages = allocated_pages;
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  uint64 start = PGROUNDUP((uint64)end);
  kmem.total_pages = start < PHYSTOP ? (PHYSTOP - start) / PGSIZE : 0;
  kmem.free_pages = 0;
  kmem.page_allocations = 0;
  freerange(end, (void *)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE)
    kfree(p);
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;

  acquire(&kmem.lock);
  if (kmem.free_pages >= kmem.total_pages) {
    release(&kmem.lock);
    panic("kfree: page returned after allocator full");
  }
  r->next = kmem.freelist;
  kmem.freelist = r;
  kmem.free_pages++;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if (r) {
    kmem.freelist = r->next;
    kmem.free_pages--;
    kmem.page_allocations++;
  }
  release(&kmem.lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // fill with junk
  return (void *)r;
}
