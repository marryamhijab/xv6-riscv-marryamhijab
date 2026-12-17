#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "defs.h"
#include "page.h"
#include "proc.h"

extern char end[];
extern struct proc proc[NPROC];

struct {
  struct spinlock lock;
  struct replacement_page pages[PAGE_MAX_TRACKED];
  uint64 arrival_sequence;
  uint64 access_sequence;
  int resident_count;
  int policy;
  struct pagestats stats;
  uint64 stats_start;
} pagetracker;

void
pageinit(void)
{
  initlock(&pagetracker.lock, "pagetracker");
  acquire(&pagetracker.lock);
  for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
    pagetracker.pages[i].pid = 0;
    pagetracker.pages[i].va = 0;
    pagetracker.pages[i].pa = 0;
    pagetracker.pages[i].arrival_sequence = 0;
    pagetracker.pages[i].last_use_sequence = 0;
    pagetracker.pages[i].state = PAGE_FREE;
    pagetracker.pages[i].dirty = 0;
    pagetracker.pages[i].swap_slot = -1;
    pagetracker.pages[i].eligible = 0;
    pagetracker.pages[i].original_permissions = 0;
    pagetracker.pages[i].active_users = 0;
    pagetracker.pages[i].cleanup_requested = 0;
  }
  pagetracker.arrival_sequence = 0;
  pagetracker.access_sequence = 0;
  pagetracker.resident_count = 0;
  pagetracker.policy = PAGE_POLICY_FIFO;
  memset(&pagetracker.stats, 0, sizeof(pagetracker.stats));
  pagetracker.stats_start = r_time();
  release(&pagetracker.lock);
}


static struct replacement_page *
page_find_locked(int pid, uint64 va)
{
  va = PGROUNDDOWN(va);
  for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
    struct replacement_page *page = &pagetracker.pages[i];
    if (page->state != PAGE_FREE && page->pid == pid &&
        page->va == va)
      return page;
  }
  return 0;
}

static struct replacement_page *
page_find_frame_locked(uint64 pa)
{
  pa = PGROUNDDOWN(pa);
  for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
    struct replacement_page *page = &pagetracker.pages[i];
    if (page->state != PAGE_FREE && page->pa == pa)
      return page;
  }
  return 0;
}

static int
page_waiting_locked(struct replacement_page *page, int pid, uint64 start,
                    uint64 end)
{
  return page->state != PAGE_FREE && page->pid == pid &&
         page->va >= start && page->va < end &&
         (page->state == PAGE_EVICTING ||
          page->state == PAGE_LOADING || page->active_users != 0);
}

static void
page_wait_for_change(struct replacement_page *page, int pid, uint64 start,
                     uint64 end)
{
  sleep_prepare(page);
  acquire(&pagetracker.lock);
  int waiting = page_waiting_locked(page, pid, start, end);
  release(&pagetracker.lock);
  if (!waiting)
    wakeup(page);
  sleep();
}

// Returns with the owning proc lock held so its group and page table stay
// alive until the caller finishes updating the shared address space.
static pagetable_t
page_lock_owner(int pid, struct proc **owner)
{
  struct proc *p;

  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED && p->pid == pid && p->group != 0 &&
        p->group->pid == pid) {
      pagetable_t pagetable;

      acquire(&p->group->address_space.lock);
      pagetable = p->group->address_space.pagetable;
      release(&p->group->address_space.lock);
      if (pagetable != 0) {
        *owner = p;
        return pagetable;
      }
    }
    release(&p->lock);
  }
  *owner = 0;
  return 0;
}

static int
page_valid_user_va(uint64 va, uint64 sz)
{
  va = PGROUNDDOWN(va);
  if (va >= sz || va >= TRAPFRAME_BOTTOM)
    return 0;
  return 1;
}

int
page_register(int pid, uint64 va, uint64 pa, int permissions)
{
  struct replacement_page *page;
  struct replacement_page *available = 0;
  int eligible = ((permissions & PTE_U) != 0) &&
                 ((permissions & PTE_X) == 0);

  va = PGROUNDDOWN(va);
  pa = PGROUNDDOWN(pa);
  if (pid <= 0 || pa < (uint64)end || pa >= PHYSTOP ||
      va >= TRAPFRAME_BOTTOM)
    return -1;

  acquire(&pagetracker.lock);
  page = page_find_locked(pid, va);
  if (page != 0) {
    if (page->pa != pa) {
      if (page->state == PAGE_RESIDENT)
        pagetracker.resident_count--;
      page->pa = pa;
      page->state = PAGE_RESIDENT;
      page->dirty = 0;
      page->swap_slot = -1;
      page->eligible = eligible;
      page->original_permissions = permissions & 0x3FF;
      page->active_users = 0;
      page->cleanup_requested = 0;
      pagetracker.resident_count++;
    } else {
      page->eligible = eligible;
      page->original_permissions = permissions & 0x3FF;
    }
    release(&pagetracker.lock);
    return 0;
  }

  page = page_find_frame_locked(pa);
  if (page != 0) {
    if (page->pid == pid && page->va == va) {
      release(&pagetracker.lock);
      return 0;
    }
    release(&pagetracker.lock);
    return -1;
  }

  if (!eligible) {
    release(&pagetracker.lock);
    return 0;
  }

  for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
    if (pagetracker.pages[i].state == PAGE_FREE) {
      available = &pagetracker.pages[i];
      break;
    }
  }
  if (available == 0) {
    release(&pagetracker.lock);
    return -1;
  }

  page = available;
  page->pid = pid;
  page->va = va;
  page->pa = pa;
  if (pagetracker.arrival_sequence == ~0ULL) {
    release(&pagetracker.lock);
    panic("page arrival sequence overflow");
  }
  page->arrival_sequence = ++pagetracker.arrival_sequence;
  page->last_use_sequence = page->arrival_sequence;
  page->state = PAGE_RESIDENT;
  page->dirty = 0;
  page->swap_slot = -1;
  page->eligible = 1;
  page->original_permissions = permissions & 0x3FF;
  page->active_users = 0;
  page->cleanup_requested = 0;
  pagetracker.resident_count++;
  release(&pagetracker.lock);
  return 0;
}

int
page_remove(int pid, uint64 va)
{
  struct replacement_page *page;
  int slot;

  va = PGROUNDDOWN(va);
  acquire(&pagetracker.lock);
  page = page_find_locked(pid, va);
  if (page == 0) {
    release(&pagetracker.lock);
    return 0;
  }
  if (page->state == PAGE_RESIDENT)
    pagetracker.resident_count--;
  slot = page->swap_slot;
  page->pid = 0;
  page->va = 0;
  page->pa = 0;
  page->arrival_sequence = 0;
  page->last_use_sequence = 0;
  page->state = PAGE_FREE;
  page->dirty = 0;
  page->swap_slot = -1;
  page->eligible = 0;
  page->original_permissions = 0;
  page->active_users = 0;
  page->cleanup_requested = 0;
  release(&pagetracker.lock);
  if (slot >= 0)
    swap_free(slot);
  return 0;
}

int
page_remove_frame(uint64 pa)
{
  struct replacement_page *page;
  int slot;

  pa = PGROUNDDOWN(pa);
  acquire(&pagetracker.lock);
  page = page_find_frame_locked(pa);
  if (page == 0) {
    release(&pagetracker.lock);
    return 0;
  }
  if (page->state == PAGE_RESIDENT)
    pagetracker.resident_count--;
  slot = page->swap_slot;
  page->pid = 0;
  page->va = 0;
  page->pa = 0;
  page->arrival_sequence = 0;
  page->last_use_sequence = 0;
  page->state = PAGE_FREE;
  page->dirty = 0;
  page->swap_slot = -1;
  page->eligible = 0;
  page->original_permissions = 0;
  page->active_users = 0;
  page->cleanup_requested = 0;
  release(&pagetracker.lock);
  if (slot >= 0)
    swap_free(slot);
  return 0;
}

int
page_remove_process(int pid)
{
  int removed = 0;

  for (;;) {
    struct replacement_page *wait_page = 0;

    acquire(&pagetracker.lock);
    for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
      struct replacement_page *page = &pagetracker.pages[i];
      if (page->state != PAGE_FREE && page->pid == pid &&
          (page->state == PAGE_EVICTING ||
           page->state == PAGE_LOADING || page->active_users != 0)) {
        page->cleanup_requested = 1;
        wait_page = page;
        break;
      }
    }
    if (wait_page != 0) {
      release(&pagetracker.lock);
      page_wait_for_change(wait_page, pid, 0, MAXVA);
      continue;
    }

    for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
      struct replacement_page *page = &pagetracker.pages[i];
      if (page->state != PAGE_FREE && page->pid == pid) {
        int slot = page->swap_slot;
        if (page->state == PAGE_RESIDENT)
          pagetracker.resident_count--;
        page->pid = 0;
        page->va = 0;
        page->pa = 0;
        page->arrival_sequence = 0;
        page->last_use_sequence = 0;
        page->state = PAGE_FREE;
        page->dirty = 0;
        page->swap_slot = -1;
        page->eligible = 0;
        page->original_permissions = 0;
        page->active_users = 0;
        page->cleanup_requested = 0;
        removed++;
        if (slot >= 0)
          swap_free(slot);
      }
    }
    release(&pagetracker.lock);
    return removed;
  }
}

int
page_find(int pid, uint64 va)
{
  int found;

  acquire(&pagetracker.lock);
  found = page_find_locked(pid, va) != 0;
  release(&pagetracker.lock);
  return found;
}

int
page_mark_accessed(int pid, uint64 va)
{
  struct replacement_page *page;

  acquire(&pagetracker.lock);
  page = page_find_locked(pid, va);
  if (page == 0 || page->state != PAGE_RESIDENT ||
      !page->eligible) {
    release(&pagetracker.lock);
    return -1;
  }
  if (pagetracker.access_sequence == ~0ULL) {
    release(&pagetracker.lock);
    panic("page access sequence overflow");
  }
  page->last_use_sequence = ++pagetracker.access_sequence;
  pagetracker.stats.access_count++;
  release(&pagetracker.lock);
  return 0;
}

int
page_mark_dirty(int pid, uint64 va)
{
  struct replacement_page *page;

  acquire(&pagetracker.lock);
  page = page_find_locked(pid, va);
  if (page == 0 || page->state != PAGE_RESIDENT ||
      !page->eligible) {
    release(&pagetracker.lock);
    return -1;
  }
  page->dirty = 1;
  release(&pagetracker.lock);
  return 0;
}

int
page_pin(int pid, uint64 va)
{
  struct replacement_page *page;

  va = PGROUNDDOWN(va);
  for (;;) {
    acquire(&pagetracker.lock);
    page = page_find_locked(pid, va);
    if (page != 0 && page->state == PAGE_RESIDENT && page->eligible) {
      if (page->active_users == ~0U)
        panic("page pin overflow");
      page->active_users++;
      release(&pagetracker.lock);
      return 0;
    }
    if (page != 0 && (page->state == PAGE_EVICTING ||
                      page->state == PAGE_LOADING)) {
      release(&pagetracker.lock);
      page_wait_for_change(page, pid, va, va + PGSIZE);
      continue;
    }
    release(&pagetracker.lock);
    return -1;
  }
}

void
page_unpin(int pid, uint64 va)
{
  struct replacement_page *page;
  int wake = 0;

  va = PGROUNDDOWN(va);
  acquire(&pagetracker.lock);
  page = page_find_locked(pid, va);
  if (page != 0 && page->active_users > 0) {
    page->active_users--;
    wake = 1;
  }
  release(&pagetracker.lock);
  if (wake)
    wakeup(page);
}


int
page_resident_count(void)
{
  int count;

  acquire(&pagetracker.lock);
  count = pagetracker.resident_count;
  release(&pagetracker.lock);
  return count;
}

void
page_reset_stats(void)
{
  acquire(&pagetracker.lock);
  memset(&pagetracker.stats, 0, sizeof(pagetracker.stats));
  pagetracker.stats_start = r_time();
  release(&pagetracker.lock);
}

void
page_get_stats(struct pagestats *stats)
{
  acquire(&pagetracker.lock);
  *stats = pagetracker.stats;
  stats->execution_time = r_time() - pagetracker.stats_start;
  release(&pagetracker.lock);
}

void
page_record_fault(void)
{
  acquire(&pagetracker.lock);
  pagetracker.stats.page_faults++;
  release(&pagetracker.lock);
}

void
page_record_replacement(void)
{
  acquire(&pagetracker.lock);
  pagetracker.stats.replacements++;
  release(&pagetracker.lock);
}

void
page_record_access(uint64 elapsed)
{
  acquire(&pagetracker.lock);
  pagetracker.stats.access_count++;
  pagetracker.stats.execution_time += elapsed;
  release(&pagetracker.lock);
}

void
page_record_disk_read(void)
{
  acquire(&pagetracker.lock);
  pagetracker.stats.disk_reads++;
  release(&pagetracker.lock);
}

void
page_record_disk_write(void)
{
  acquire(&pagetracker.lock);
  pagetracker.stats.disk_writes++;
  release(&pagetracker.lock);
}

int
page_is_valid_user_mapping(int pid, uint64 va, uint64 sz)
{
  return pid > 0 && page_valid_user_va(va, sz);
}

int
page_remove_range(int pid, uint64 start, uint64 end)
{
  int removed = 0;

  start = PGROUNDUP(start);
  end = PGROUNDUP(end);
  for (;;) {
    struct replacement_page *wait_page = 0;

    acquire(&pagetracker.lock);
    for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
      struct replacement_page *page = &pagetracker.pages[i];
      if (page_waiting_locked(page, pid, start, end)) {
        page->cleanup_requested = 1;
        wait_page = page;
        break;
      }
    }
    if (wait_page != 0) {
      release(&pagetracker.lock);
      page_wait_for_change(wait_page, pid, start, end);
      continue;
    }

    for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
      struct replacement_page *page = &pagetracker.pages[i];
      if (page->state != PAGE_FREE && page->pid == pid &&
          page->va >= start && page->va < end) {
        int slot = page->swap_slot;
        if (page->state == PAGE_RESIDENT)
          pagetracker.resident_count--;
        page->pid = 0;
        page->va = 0;
        page->pa = 0;
        page->arrival_sequence = 0;
        page->last_use_sequence = 0;
        page->state = PAGE_FREE;
        page->dirty = 0;
        page->swap_slot = -1;
        page->eligible = 0;
        page->original_permissions = 0;
        page->active_users = 0;
        page->cleanup_requested = 0;
        removed++;
        if (slot >= 0)
          swap_free(slot);
      }
    }
    release(&pagetracker.lock);
    return removed;
  }
}

int
page_copy_for_fork(pagetable_t new, int oldpid, int newpid, uint64 va)
{
  struct replacement_page *parent;
  uint64 pa;
  int slot = -1;
  int permissions = 0;
  int dirty = 0;

  va = PGROUNDDOWN(va);
  for (;;) {
    acquire(&pagetracker.lock);
    parent = page_find_locked(oldpid, va);
    if (parent == 0 || !parent->eligible) {
      release(&pagetracker.lock);
      return 0;
    }
    if (parent->state == PAGE_EVICTING ||
        parent->state == PAGE_LOADING) {
      release(&pagetracker.lock);
      page_wait_for_change(parent, oldpid, va, va + PGSIZE);
      continue;
    }
    if (parent->state == PAGE_RESIDENT) {
      pa = parent->pa;
      permissions = parent->original_permissions;
      dirty = parent->dirty;
      parent->active_users++;
    } else if (parent->state == PAGE_SWAPPED) {
      pa = 0;
      slot = parent->swap_slot;
      permissions = parent->original_permissions;
      dirty = parent->dirty;
    } else {
      release(&pagetracker.lock);
      return 0;
    }
    release(&pagetracker.lock);
    break;
  }

  if (pa != 0) {
    void *childpa = page_alloc_frame();
    if (childpa == 0)
      goto fail_parent;
    memmove(childpa, (void *)pa, PGSIZE);
    if (mappages(new, va, PGSIZE, (uint64)childpa, permissions) < 0) {
      kfree(childpa);
      goto fail_parent;
    }
    if (page_register(newpid, va, (uint64)childpa, permissions) < 0) {
      uvmunmap(new, va, 1, 1);
      goto fail_parent;
    }
    if (dirty)
      page_mark_dirty(newpid, va);
fail_parent:
    page_unpin(oldpid, va);
    return pa == 0 ? -1 : 0;
  }

  if (slot < 0 || !swap_slot_valid(slot))
    return -1;
  void *buffer = kalloc();
  if (buffer == 0)
    return -1;
  if (swap_read_page(slot, buffer) < 0) {
    kfree(buffer);
    return -1;
  }
  int childslot = swap_alloc();
  if (childslot < 0) {
    kfree(buffer);
    return -1;
  }
  if (swap_write_page(childslot, buffer) < 0) {
    swap_free(childslot);
    kfree(buffer);
    return -1;
  }
  kfree(buffer);

  acquire(&pagetracker.lock);
  struct replacement_page *child = 0;
  for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
    if (pagetracker.pages[i].state == PAGE_FREE) {
      child = &pagetracker.pages[i];
      break;
    }
  }
  if (child == 0) {
    release(&pagetracker.lock);
    swap_free(childslot);
    return -1;
  }
  child->pid = newpid;
  child->va = va;
  child->pa = 0;
  if (pagetracker.arrival_sequence == ~0ULL) {
    release(&pagetracker.lock);
    swap_free(childslot);
    panic("page arrival sequence overflow");
  }
  child->arrival_sequence = ++pagetracker.arrival_sequence;
  child->last_use_sequence = child->arrival_sequence;
  child->state = PAGE_SWAPPED;
  child->dirty = dirty;
  child->swap_slot = childslot;
  child->eligible = 1;
  child->original_permissions = permissions & 0x3FF;
  child->active_users = 0;
  child->cleanup_requested = 0;
  release(&pagetracker.lock);
  return 0;
}

void *
page_alloc_frame(void)
{
  void *frame = kalloc();

  if (frame != 0)
    return frame;
  acquire(&pagetracker.lock);
  int policy = pagetracker.policy;
  release(&pagetracker.lock);
  if (policy == PAGE_POLICY_LRU) {
    if (page_evict_lru() < 0)
      return 0;
  } else if (page_evict_fifo() < 0) {
    return 0;
  }
  return kalloc();
}

int
page_evict_fifo(void)
{
  struct replacement_page *victim = 0;
  uint64 victim_va = 0;
  uint64 victim_pa = 0;
  uint64 victim_pid = 0;
  pagetable_t pagetable;
  int slot = -1;

  acquire(&pagetracker.lock);
  for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
    struct replacement_page *page = &pagetracker.pages[i];
    if (page->state != PAGE_RESIDENT || !page->eligible ||
        page->pid <= 0 || page->active_users != 0 ||
        page->cleanup_requested)
      continue;
    if (victim == 0 ||
        page->arrival_sequence < victim->arrival_sequence)
      victim = page;
  }
  if (victim == 0) {
    release(&pagetracker.lock);
    return -1;
  }
  victim_va = victim->va;
  victim_pa = victim->pa;
  victim_pid = victim->pid;
  victim->state = PAGE_EVICTING;
  release(&pagetracker.lock);

  if (1) {
    slot = swap_alloc();
    if (slot < 0) {
      acquire(&pagetracker.lock);
      for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
        if (&pagetracker.pages[i] == victim &&
            victim->state == PAGE_EVICTING &&
            victim->pid == victim_pid && victim->va == victim_va &&
            victim->pa == victim_pa) {
          victim->state = PAGE_RESIDENT;
          break;
        }
      }
      release(&pagetracker.lock);
      wakeup(victim);
      return -1;
    }
    if (swap_write_page(slot, (void *)victim_pa) < 0) {
      swap_free(slot);
      acquire(&pagetracker.lock);
      if (victim->state == PAGE_EVICTING &&
          victim->pid == victim_pid &&
          victim->va == victim_va &&
          victim->pa == victim_pa)
        victim->state = PAGE_RESIDENT;
      release(&pagetracker.lock);
      wakeup(victim);
      return -1;
    }
  }

  struct proc *p = 0;
  pagetable = page_lock_owner((int)victim_pid, &p);
  if (p == 0) {
    if (slot >= 0)
      swap_free(slot);
    acquire(&pagetracker.lock);
    if (victim->state == PAGE_EVICTING &&
        victim->pid == victim_pid && victim->va == victim_va &&
        victim->pa == victim_pa)
      victim->state = PAGE_RESIDENT;
    release(&pagetracker.lock);
    wakeup(victim);
    return -1;
  }

  acquire(&pagetracker.lock);
  if (victim->state != PAGE_EVICTING ||
      victim->pid != victim_pid ||
      victim->va != victim_va ||
      victim->pa != victim_pa) {
    release(&pagetracker.lock);
    release(&p->lock);
    if (slot >= 0)
      swap_free(slot);
    wakeup(victim);
    return -1;
  }
  if (victim->cleanup_requested) {
    if (victim->state == PAGE_EVICTING)
      victim->state = PAGE_RESIDENT;
    release(&pagetracker.lock);
    release(&p->lock);
    if (slot >= 0)
      swap_free(slot);
    wakeup(victim);
    return -1;
  }
  pte_t *pte = walk(pagetable, victim_va, 0);
  if (p->state == UNUSED || pte == 0 ||
      (*pte & PTE_V) == 0 ||
      PTE2PA(*pte) != victim_pa) {
    if (victim->state == PAGE_EVICTING)
      victim->state = PAGE_RESIDENT;
    release(&pagetracker.lock);
    release(&p->lock);
    if (slot >= 0)
      swap_free(slot);
    wakeup(victim);
    return -1;
  }

  *pte = 0;
  sfence_vma();
  if (slot >= 0) {
    victim->swap_slot = slot;
  } else {
    victim->swap_slot = -1;
  }
  victim->pa = 0;
  victim->state = PAGE_SWAPPED;
  victim->dirty = 0;
  int cleanup_requested = victim->cleanup_requested;
  victim->cleanup_requested = 0;
  pagetracker.resident_count--;
  if (cleanup_requested) {
    if (victim->swap_slot >= 0)
      swap_free(victim->swap_slot);
    victim->pid = 0;
    victim->va = 0;
    victim->pa = 0;
    victim->state = PAGE_FREE;
    victim->swap_slot = -1;
  }
  release(&pagetracker.lock);
  release(&p->lock);

  wakeup(victim);
  kfree((void *)victim_pa);
  page_record_replacement();
  return 0;
}

int
page_set_policy(int policy)
{
  if (policy != PAGE_POLICY_FIFO && policy != PAGE_POLICY_LRU)
    return -1;

  acquire(&pagetracker.lock);
  pagetracker.policy = policy;
  release(&pagetracker.lock);

  if (policy == PAGE_POLICY_LRU) {
    acquire(&pagetracker.lock);
    for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
      struct replacement_page *page = &pagetracker.pages[i];
      if (page->state == PAGE_RESIDENT && page->eligible) {
        int pid = page->pid;
        uint64 va = page->va;
        uint64 pa = page->pa;
        page->active_users++;
        release(&pagetracker.lock);

        struct proc *owner = 0;
        pagetable_t pagetable = page_lock_owner(pid, &owner);
        if (owner != 0) {
          pte_t *pte = walk(pagetable, va, 0);
          if (pte != 0 && (*pte & PTE_V) && PTE2PA(*pte) == pa)
            *pte &= ~PTE_U;
          if (pte != 0)
            sfence_vma();
          release(&owner->lock);
        }
        page_unpin(pid, va);
        acquire(&pagetracker.lock);
      }
    }
    release(&pagetracker.lock);
  }
  return 0;
}

int
page_get_policy(void)
{
  int policy;

  acquire(&pagetracker.lock);
  policy = pagetracker.policy;
  release(&pagetracker.lock);
  return policy;
}

uint64
page_handle_resident_fault(uint64 *pagetable, int pid, uint64 va, int read)
{
  struct replacement_page *page;
  uint64 pa = 0;
  int original_permissions = 0;

  va = PGROUNDDOWN(va);
  acquire(&pagetracker.lock);
  page = page_find_locked(pid, va);
  if (page == 0 || page->state != PAGE_RESIDENT ||
      !page->eligible) {
    release(&pagetracker.lock);
    return 0;
  }
  pa = page->pa;
  original_permissions = page->original_permissions;
  if (read == 0 &&
      (original_permissions & PTE_W) == 0) {
    release(&pagetracker.lock);
    return 0;
  }
  if (page->active_users == ~0U)
    panic("page pin overflow");
  page->active_users++;
  if (pagetracker.access_sequence == ~0ULL) {
    release(&pagetracker.lock);
    panic("page access sequence overflow");
  }
  page->last_use_sequence = ++pagetracker.access_sequence;
  pagetracker.stats.access_count++;
  if (read == 0)
    page->dirty = 1;
  release(&pagetracker.lock);

  pte_t *pte = walk((pagetable_t)pagetable, va, 0);
  if (pte == 0 || (*pte & PTE_V) == 0 ||
      PTE2PA(*pte) != pa) {
    page_unpin(pid, va);
    return 0;
  }
  *pte = PA2PTE(pa) | original_permissions | PTE_V | PTE_U;
  sfence_vma();
  page_unpin(pid, va);
  return pa;
}

uint64
page_restore_swapped(uint64 *pagetable, int pid, uint64 va, int read)
{
  struct replacement_page *page;
  uint64 pa;
  int slot;
  int permissions;

  va = PGROUNDDOWN(va);

  for (;;) {
    acquire(&pagetracker.lock);
    page = page_find_locked(pid, va);
    if (page == 0 || !page->eligible)
      goto missing;
    if (page->state == PAGE_RESIDENT) {
      pa = page->pa;
      release(&pagetracker.lock);
      return pa;
    }
    if (page->state == PAGE_EVICTING ||
        page->state == PAGE_LOADING) {
      release(&pagetracker.lock);
      page_wait_for_change(page, pid, va, va + PGSIZE);
      continue;
    }
    if (page->state != PAGE_SWAPPED)
      goto missing;
    slot = page->swap_slot;
    permissions = page->original_permissions;

    if (read == 0 && (permissions & PTE_W) == 0)
      goto missing;
    if (slot < 0 || !swap_slot_valid(slot))
      goto missing;

    page->state = PAGE_LOADING;
    release(&pagetracker.lock);
    break;

missing:
    release(&pagetracker.lock);
    return 0;
  }

  pa = (uint64)page_alloc_frame();
  if (pa == 0) {
    acquire(&pagetracker.lock);
    if (page->pid == pid && page->va == va &&
        page->state == PAGE_LOADING)
      page->state = PAGE_SWAPPED;
    release(&pagetracker.lock);
    wakeup(page);
    return 0;
  }

  if (swap_read_page(slot, (void *)pa) < 0) {
    kfree((void *)pa);
    acquire(&pagetracker.lock);
    if (page->pid == pid && page->va == va &&
        page->state == PAGE_LOADING)
      page->state = PAGE_SWAPPED;
    release(&pagetracker.lock);
    wakeup(page);
    return 0;
  }

  acquire(&pagetracker.lock);
  if (page->pid != pid || page->va != va ||
      page->state != PAGE_LOADING) {
    release(&pagetracker.lock);
    kfree((void *)pa);
    wakeup(page);
    return 0;
  }
  pte_t *pte = walk((pagetable_t)pagetable, va, 0);
  if (pte == 0 || (*pte & PTE_V) != 0) {
    page->state = PAGE_SWAPPED;
    release(&pagetracker.lock);
    kfree((void *)pa);
    wakeup(page);
    return 0;
  }
  *pte = PA2PTE(pa) | permissions | PTE_V | PTE_U;
  sfence_vma();

  if (pagetracker.arrival_sequence == ~0ULL) {
    release(&pagetracker.lock);
    kfree((void *)pa);
    wakeup(page);
    panic("page arrival sequence overflow");
  }
  page->arrival_sequence = ++pagetracker.arrival_sequence;
  page->last_use_sequence = page->arrival_sequence;
  if (pagetracker.access_sequence != ~0ULL)
    page->last_use_sequence =
        ++pagetracker.access_sequence;
  page->pa = pa;
  page->swap_slot = -1;
  page->state = PAGE_RESIDENT;
  page->dirty = 0;
  pagetracker.resident_count++;
  release(&pagetracker.lock);

  swap_free(slot);
  wakeup(page);
  return pa;
}

int
page_evict_lru(void)
{
  struct replacement_page *victim = 0;
  uint64 victim_va = 0;
  uint64 victim_pa = 0;
  uint64 victim_pid = 0;
  pagetable_t pagetable;
  int slot = -1;

  acquire(&pagetracker.lock);
  for (int i = 0; i < PAGE_MAX_TRACKED; i++) {
    struct replacement_page *page = &pagetracker.pages[i];
    if (page->state != PAGE_RESIDENT || !page->eligible ||
        page->pid <= 0 || page->active_users != 0 ||
        page->cleanup_requested)
      continue;
    if (victim == 0 ||
        page->last_use_sequence < victim->last_use_sequence)
      victim = page;
  }
  if (victim == 0) {
    release(&pagetracker.lock);
    return -1;
  }
  victim_va = victim->va;
  victim_pa = victim->pa;
  victim_pid = victim->pid;
  victim->state = PAGE_EVICTING;
  release(&pagetracker.lock);

  if (1) {
    slot = swap_alloc();
    if (slot < 0) {
      acquire(&pagetracker.lock);
      if (victim->state == PAGE_EVICTING &&
          victim->pid == victim_pid &&
          victim->va == victim_va && victim->pa == victim_pa)
        victim->state = PAGE_RESIDENT;
      release(&pagetracker.lock);
      wakeup(victim);
      return -1;
    }
    if (swap_write_page(slot, (void *)victim_pa) < 0) {
      swap_free(slot);
      acquire(&pagetracker.lock);
      if (victim->state == PAGE_EVICTING &&
          victim->pid == victim_pid &&
          victim->va == victim_va && victim->pa == victim_pa)
        victim->state = PAGE_RESIDENT;
      release(&pagetracker.lock);
      wakeup(victim);
      return -1;
    }
  }

  struct proc *p = 0;
  pagetable = page_lock_owner((int)victim_pid, &p);
  if (p == 0) {
    if (slot >= 0)
      swap_free(slot);
    acquire(&pagetracker.lock);
    if (victim->state == PAGE_EVICTING &&
        victim->pid == victim_pid && victim->va == victim_va &&
        victim->pa == victim_pa)
      victim->state = PAGE_RESIDENT;
    release(&pagetracker.lock);
    wakeup(victim);
    return -1;
  }

  acquire(&pagetracker.lock);
  if (victim->state != PAGE_EVICTING ||
      victim->pid != victim_pid ||
      victim->va != victim_va ||
      victim->pa != victim_pa) {
    release(&pagetracker.lock);
    release(&p->lock);
    if (slot >= 0)
      swap_free(slot);
    wakeup(victim);
    return -1;
  }
  if (victim->cleanup_requested) {
    victim->state = PAGE_RESIDENT;
    release(&pagetracker.lock);
    release(&p->lock);
    if (slot >= 0)
      swap_free(slot);
    wakeup(victim);
    return -1;
  }
  pte_t *pte = walk(pagetable, victim_va, 0);
  if (p->state == UNUSED || pte == 0 ||
      (*pte & PTE_V) == 0 ||
      PTE2PA(*pte) != victim_pa) {
    if (victim->state == PAGE_EVICTING)
      victim->state = PAGE_RESIDENT;
    release(&pagetracker.lock);
    release(&p->lock);
    if (slot >= 0)
      swap_free(slot);
    wakeup(victim);
    return -1;
  }
  *pte = 0;
  sfence_vma();
  victim->swap_slot = slot;
  victim->pa = 0;
  victim->state = PAGE_SWAPPED;
  victim->dirty = 0;
  int cleanup_requested = victim->cleanup_requested;
  victim->cleanup_requested = 0;
  pagetracker.resident_count--;
  if (cleanup_requested) {
    if (victim->swap_slot >= 0)
      swap_free(victim->swap_slot);
    victim->pid = 0;
    victim->va = 0;
    victim->pa = 0;
    victim->state = PAGE_FREE;
    victim->swap_slot = -1;
  }
  release(&pagetracker.lock);
  release(&p->lock);
  wakeup(victim);
  kfree((void *)victim_pa);
  page_record_replacement();
  return 0;
}
