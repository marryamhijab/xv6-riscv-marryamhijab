#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "defs.h"

#define SWAP_BITMAP_WORDS ((SWAP_PAGES + 63) / 64)

struct swap_state {
  struct spinlock lock;
  uint64 used[SWAP_BITMAP_WORDS];
  int free_slots;
  int initialized;
};

static struct swap_state swap;



void
swapinit(void)
{
  initlock(&swap.lock, "swap");

  acquire(&swap.lock);
  for (int i = 0; i < SWAP_BITMAP_WORDS; i++)
    swap.used[i] = 0;
  swap.free_slots = SWAP_PAGES;
  swap.initialized = 1;
  release(&swap.lock);
}

int
swap_slot_valid(int slot)
{
  return slot >= 0 && slot < SWAP_PAGES;
}

int
swap_free_slots(void)
{
  int count;

  acquire(&swap.lock);
  count = swap.initialized ? swap.free_slots : -1;
  release(&swap.lock);
  return count;
}

int
swap_alloc(void)
{
  int slot = -1;

  acquire(&swap.lock);
  if (!swap.initialized) {
    release(&swap.lock);
    return -1;
  }

  for (int i = 0; i < SWAP_BITMAP_WORDS && slot < 0; i++) {
    if (swap.used[i] == ~0ULL)
      continue;
    for (int bit = 0; bit < 64; bit++) {
      int candidate = i * 64 + bit;
      if (candidate >= SWAP_PAGES)
        break;
      if ((swap.used[i] & (1ULL << bit)) == 0) {
        slot = candidate;
        swap.used[i] |= 1ULL << bit;
        swap.free_slots--;
        break;
      }
    }
  }
  release(&swap.lock);
  return slot;
}

int
swap_free(int slot)
{
  int word;
  int bit;

  if (!swap_slot_valid(slot))
    return -1;

  word = slot / 64;
  bit = slot % 64;

  acquire(&swap.lock);
  if (!swap.initialized) {
    release(&swap.lock);
    return -1;
  }
  if ((swap.used[word] & (1ULL << bit)) == 0) {
    release(&swap.lock);
    return -1;
  }
  swap.used[word] &= ~(1ULL << bit);
  swap.free_slots++;
  release(&swap.lock);
  return 0;
}

int
swap_write_page(int slot, void *pa)
{
  uint64 page;
  uint block;
  struct buf *bp;

  if (!swap_slot_valid(slot) || pa == 0 ||
      ((uint64)pa % PGSIZE) != 0)
    return -1;

  acquire(&swap.lock);
  if (!swap.initialized) {
    release(&swap.lock);
    return -1;
  }
  if ((swap.used[slot / 64] & (1ULL << (slot % 64))) == 0) {
    release(&swap.lock);
    return -1;
  }
  release(&swap.lock);

  page = (uint64)pa;
  block = SWAP_START + slot * SWAP_BLOCKS_PER_PAGE;
  for (int i = 0; i < SWAP_BLOCKS_PER_PAGE; i++) {
    bp = bread(ROOTDEV, block + i);
    if (bp == 0 || bp->error != 0) {
      if (bp != 0)
        brelse(bp);
      return -1;
    }
    memmove(bp->data, (char *)page + i * BSIZE, BSIZE);
    bwrite(bp);
    if (bp->error != 0) {
      brelse(bp);
      return -1;
    }
    brelse(bp);
  }
  page_record_disk_write();
  return 0;
}

int
swap_read_page(int slot, void *pa)
{
  uint64 page;
  uint block;
  struct buf *bp;

  if (!swap_slot_valid(slot) || pa == 0 ||
      ((uint64)pa % PGSIZE) != 0)
    return -1;

  acquire(&swap.lock);
  if (!swap.initialized) {
    release(&swap.lock);
    return -1;
  }
  if ((swap.used[slot / 64] & (1ULL << (slot % 64))) == 0) {
    release(&swap.lock);
    return -1;
  }
  release(&swap.lock);

  page = (uint64)pa;
  block = SWAP_START + slot * SWAP_BLOCKS_PER_PAGE;
  for (int i = 0; i < SWAP_BLOCKS_PER_PAGE; i++) {
    bp = bread(ROOTDEV, block + i);
    if (bp == 0 || bp->error != 0) {
      if (bp != 0)
        brelse(bp);
      return -1;
    }
    memmove((char *)page + i * BSIZE, bp->data, BSIZE);
    brelse(bp);
  }
  page_record_disk_read();
  return 0;
}
