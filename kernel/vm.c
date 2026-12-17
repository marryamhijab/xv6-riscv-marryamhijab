#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "page.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[]; // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

static uint64 vmfault_locked(pagetable_t, uint64, uint64, int);

static uint64
copy_user_page(pagetable_t pagetable, uint64 psz, uint64 va, int read,
               struct proc *p, int *pinned)
{
  uint64 pa;

  for (;;) {
    *pinned = p != 0 && page_pin(p->group->pid, va) == 0;
    pa = walkaddr(pagetable, va);
    if (pa != 0)
      return pa;
    if (*pinned) {
      page_unpin(p->group->pid, va);
      *pinned = 0;
    }
    if (vmfault_locked(pagetable, psz, va, read) == 0)
      return 0;
  }
}

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t)kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext - KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP - (uint64)etext,
         PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);

  return kpgtbl;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if (mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if (va >= MAXVA)
    panic("walk");

  for (int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if (*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if (!alloc || (pagetable = (pde_t *)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;

  if (va >= MAXVA)
    return 0;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    return 0;
  if ((*pte & PTE_V) == 0)
    return 0;
  if ((*pte & PTE_U) == 0)
    return 0;
  pa = PTE2PA(*pte);
  return pa;
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if ((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if (size == 0)
    panic("mappages: size");

  a = va;
  last = va + size - PGSIZE;
  for (;;) {
    if ((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if (*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if (a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t)kalloc();
  if (pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;
  int changed = 0;

  if ((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  for (a = va; a < va + npages * PGSIZE; a += PGSIZE) {
    if ((pte = walk(pagetable, a, 0)) == 0) // leaf page table entry allocated?
      continue;
    if ((*pte & PTE_V) == 0) // has physical page been allocated?
      continue;
    if (do_free) {
      uint64 pa = PTE2PA(*pte);
      page_remove_frame(pa);
      kfree((void *)pa);
    }
    *pte = 0;
    changed = 1;
  }
  if (changed)
    sfence_vma();
}

// Allocate PTEs and physical memory to grow a process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;
  uint64 base;
  struct proc *p = myproc();

  if (newsz < oldsz)
    return oldsz;

  base = PGROUNDUP(oldsz);
  for (a = base; a < newsz; a += PGSIZE) {
    mem = page_alloc_frame();
    if (mem == 0) {
      uvmunmap(pagetable, base, (a - base) / PGSIZE, 1);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    if (mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R | PTE_U | xperm) !=
        0) {
      kfree(mem);
      uvmunmap(pagetable, base, (a - base) / PGSIZE, 1);
      return 0;
    }
    if (p != 0 &&
        page_register(p->group->pid, a, (uint64)mem,
                      PTE_R | PTE_U | xperm) < 0 &&
        (xperm & PTE_X) == 0) {
      uvmunmap(pagetable, base,
               (a - base + PGSIZE) / PGSIZE, 1);
      return 0;
    }
  }
  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if (newsz >= oldsz)
    return oldsz;

  if (PGROUNDUP(newsz) < PGROUNDUP(oldsz)) {
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if (pte & PTE_V) {
      kfree((void *)PTE2PA(pte));
      page_remove_frame(PTE2PA(pte));
      pagetable[i] = 0;
    }
  }
  kfree((void *)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if (sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz,
        int oldpid, int newpid)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;
  char *mem;
  (void)oldpid;

  for (i = 0; i < sz; i += PGSIZE) {
    pte = walk(old, i, 0);
    if (pte == 0)
      continue;
    if ((*pte & PTE_V) == 0) {
      if (page_copy_for_fork(new, oldpid, newpid, i) < 0)
        goto err;
      continue;
    }
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if ((flags & PTE_U) != 0 && (flags & PTE_X) == 0)
      page_pin(oldpid, i);
    if ((mem = page_alloc_frame()) == 0) {
      if ((flags & PTE_U) != 0 && (flags & PTE_X) == 0)
        page_unpin(oldpid, i);
      goto err;
    }
    memmove(mem, (char *)pa, PGSIZE);
    if ((flags & PTE_U) != 0 && (flags & PTE_X) == 0)
      page_unpin(oldpid, i);
    if (mappages(new, i, PGSIZE, (uint64)mem, flags) != 0) {
      kfree(mem);
      goto err;
    }
    if ((flags & PTE_U) != 0 && (flags & PTE_X) == 0 &&
        page_register(newpid, i, (uint64)mem, flags) < 0) {
      uvmunmap(new, i, 1, 1);
      goto err;
    }
  }
  return 0;

err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 psz, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;
  struct proc *p = myproc();
  int vm_locked = 0;
  int pinned;

  if (p && p->address_space && p->address_space->vm_lock) {
    acquiresleep(p->address_space->vm_lock);
    vm_locked = 1;
    if (pagetable == p->address_space->pagetable)
      psz = p->address_space->sz;
  }
  if (len != 0 && (dstva + len < dstva || dstva + len > psz))
    goto error;

  while (len > 0) {
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      goto error;

    pa0 = copy_user_page(pagetable, psz, va0, 0, p, &pinned);
    if (pa0 == 0)
      goto error;

    pte = walk(pagetable, va0, 0);
    // forbid copyout over read-only user text pages.
    if ((*pte & PTE_W) == 0) {
      if (pinned)
        page_unpin(p->group->pid, va0);
      goto error;
    }

    n = PGSIZE - (dstva - va0);
    if (n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);
    if (p != 0) {
      page_mark_dirty(p->group->pid, va0);
      page_mark_accessed(p->group->pid, va0);
    }
    if (pinned)
      page_unpin(p->group->pid, va0);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  if (vm_locked)
    releasesleep(p->address_space->vm_lock);
  return 0;

error:
  if (vm_locked)
    releasesleep(p->address_space->vm_lock);
  return -1;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;
  struct proc *p = myproc();
  int vm_locked = 0;
  int pinned;

  if (p && p->address_space && p->address_space->vm_lock) {
    acquiresleep(p->address_space->vm_lock);
    vm_locked = 1;
    if (pagetable == p->address_space->pagetable)
      psz = p->address_space->sz;
  }
  while (len > 0) {
    if (srcva >= psz)
      goto error;
    va0 = PGROUNDDOWN(srcva);
    pa0 = copy_user_page(pagetable, psz, va0, 1, p, &pinned);
    if (pa0 == 0)
      goto error;
    n = PGSIZE - (srcva - va0);
    if (n > len)
      n = len;
    if (n > psz - srcva)
      n = psz - srcva;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva += n;
    if (p != 0)
      page_mark_accessed(p->group->pid, va0);
    if (pinned)
      page_unpin(p->group->pid, va0);
  }
  if (vm_locked)
    releasesleep(p->address_space->vm_lock);
  return 0;

error:
  if (vm_locked)
    releasesleep(p->address_space->vm_lock);
  return -1;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva,
          uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;
  struct proc *proc = myproc();
  int vm_locked = 0;
  int pinned;

  if (proc && proc->address_space && proc->address_space->vm_lock) {
    acquiresleep(proc->address_space->vm_lock);
    vm_locked = 1;
    if (pagetable == proc->address_space->pagetable)
      psz = proc->address_space->sz;
  }

  while (got_null == 0 && max > 0) {
    if (srcva >= psz)
      goto error;
    va0 = PGROUNDDOWN(srcva);
    pa0 = copy_user_page(pagetable, psz, va0, 1, proc, &pinned);
    if (pa0 == 0)
      goto error;
    n = PGSIZE - (srcva - va0);
    if (n > max)
      n = max;
    if (n > psz - srcva)
      n = psz - srcva;

    char *p = (char *)(pa0 + (srcva - va0));
    while (n > 0) {
      if (*p == '\0') {
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
    if (proc != 0)
      page_mark_accessed(proc->group->pid, va0);
    if (pinned)
      page_unpin(proc->group->pid, va0);
  }
  if (vm_locked)
    releasesleep(proc->address_space->vm_lock);
  if (got_null) {
    return 0;
  } else {
    return -1;
  }

error:
  if (vm_locked)
    releasesleep(proc->address_space->vm_lock);
  return -1;
}

// allocate and map user memory if process is referencing a page
// that was lazily allocated in sys_sbrk().
// returns 0 if va is invalid or already mapped, or if
// out of physical memory, and physical address if successful.
static uint64
vmfault_locked(pagetable_t pagetable, uint64 psz, uint64 va, int read)
{
  uint64 mem;
  struct proc *p = myproc();

  if (va >= psz)
    return 0;
  va = PGROUNDDOWN(va);
  page_record_fault();
  if (p != 0) {
    mem = page_handle_resident_fault(pagetable, p->group->pid, va, read);
    if (mem != 0)
      return mem;
    mem = page_restore_swapped(pagetable, p->group->pid, va, read);
    if (mem != 0)
      return mem;
    if (page_find(p->group->pid, va))
      return 0;
  }
  if (ismapped(pagetable, va)) {
    return 0;
  }
  mem = (uint64)page_alloc_frame();
  if (mem == 0)
    return 0;
  memset((void *)mem, 0, PGSIZE);
  if (mappages(pagetable, va, PGSIZE, mem, PTE_W | PTE_U | PTE_R) != 0) {
    kfree((void *)mem);
    return 0;
  }
  if (p != 0 &&
      page_register(p->group->pid, va, mem,
                    PTE_W | PTE_U | PTE_R) < 0) {
    uvmunmap(pagetable, va, 1, 1);
    return 0;
  }
  if (p != 0 && read == 0)
    page_mark_dirty(p->group->pid, va);
  return mem;
}

uint64
vmfault(pagetable_t pagetable, uint64 psz, uint64 va, int read)
{
  struct proc *p = myproc();
  uint64 result;
  int vm_locked = 0;

  if (p && p->address_space && p->address_space->vm_lock) {
    acquiresleep(p->address_space->vm_lock);
    vm_locked = 1;
    if (pagetable == p->address_space->pagetable)
      psz = p->address_space->sz;
  }
  result = vmfault_locked(pagetable, psz, va, read);
  if (vm_locked)
    releasesleep(p->address_space->vm_lock);
  return result;
}

int
ismapped(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0) {
    return 0;
  }
  if (*pte & PTE_V) {
    return 1;
  }
  return 0;
}
