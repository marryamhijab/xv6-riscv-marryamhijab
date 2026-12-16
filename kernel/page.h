#ifndef _PAGE_H_
#define _PAGE_H_

#include "types.h"

typedef uint64 *pagetable_t;

#define PAGE_MAX_TRACKED 32768

#define PAGE_POLICY_FIFO 0
#define PAGE_POLICY_LRU 1

#define PAGECTL_GET_POLICY 1
#define PAGECTL_SET_POLICY 2
#define PAGECTL_RESET_STATS 3
#define PAGECTL_GET_STATS 4

struct pagestats {
  uint64 page_faults;
  uint64 replacements;
  uint64 disk_reads;
  uint64 disk_writes;
  uint64 access_count;
  uint64 execution_time;
};

enum page_state {
  PAGE_FREE = 0,
  PAGE_RESIDENT,
  PAGE_EVICTING,
  PAGE_SWAPPED,
  PAGE_LOADING,
};

struct replacement_page {
  int pid;
  uint64 va;
  uint64 pa;
  uint64 arrival_sequence;
  uint64 last_use_sequence;
  enum page_state state;
  int dirty;
  int swap_slot;
  int eligible;
  int original_permissions;
  int active_users;
  int cleanup_requested;
};

void            pageinit(void);
int             page_register(int, uint64, uint64, int);
int             page_remove(int, uint64);
int             page_remove_frame(uint64);
int             page_remove_process(int);
int             page_find(int, uint64);
int             page_mark_accessed(int, uint64);
int             page_mark_dirty(int, uint64);
int             page_resident_count(void);
int             page_is_valid_user_mapping(int, uint64, uint64);
void            *page_alloc_frame(void);
int             page_evict_fifo(void);
int             page_evict_lru(void);
int             page_set_policy(int);
int             page_get_policy(void);
uint64          page_handle_resident_fault(uint64 *, int, uint64, int);
uint64          page_restore_swapped(uint64 *, int, uint64, int);
int             page_pin(int, uint64);
void            page_unpin(int, uint64);
int             page_copy_for_fork(pagetable_t, int, int, uint64);
int             page_remove_range(int, uint64, uint64);
void            page_reset_stats(void);
void            page_get_stats(struct pagestats *);
void            page_record_fault(void);
void            page_record_replacement(void);
void            page_record_access(uint64);
void            page_record_disk_read(void);
void            page_record_disk_write(void);

#endif
