// clang-format off
struct buf;
struct context;
struct file;
struct inode;
struct pipe;
struct proc;
struct spinlock;
struct sleeplock;
struct stat;
struct superblock;
struct sysinfo;
struct pagestats;
struct thread_group;

// bio.c
void            binit(void);
struct buf*     bread(uint, uint);
void            brelse(struct buf*);
void            bwrite(struct buf*);
void            bpin(struct buf*);
void            bunpin(struct buf*);

// console.c
void            consoleinit(void);
void            consoleintr(int);
void            consputc(int);

// exec.c
int             kexec(char*, char**);

// file.c
struct file*    filealloc(void);
void            fileclose(struct file*);
struct file*    filedup(struct file*);
void            fileinit(void);
int             fileread(struct file*, uint64, int n);
int             filestat(struct file*, uint64 addr);
int             filewrite(struct file*, uint64, int n);

// fs.c
void            fsinit(int);
int             dirlink(struct inode*, char*, uint);
struct inode*   dirlookup(struct inode*, char*, uint*);
struct inode*   ialloc(uint, short);
struct inode*   idup(struct inode*);
void            iinit();
void            ilock(struct inode*);
void            iput(struct inode*);
void            iunlock(struct inode*);
void            iunlockput(struct inode*);
void            iupdate(struct inode*);
int             namecmp(const char*, const char*);
struct inode*   namei(char*);
struct inode*   nameiparent(char*, char*);
int             readi(struct inode*, int, uint64, uint, uint);
void            stati(struct inode*, struct stat*);
int             writei(struct inode*, int, uint64, uint, uint);
void            itrunc(struct inode*);
void            ireclaim(int);

// kalloc.c
void*           kalloc(void);
void            kfree(void *);
void            getmemstats(struct sysinfo *);
void            kinit(void);

// log.c
void            initlog(int, struct superblock*);
void            log_write(struct buf*);
void            begin_op(void);
void            end_op(void);

// pipe.c
int             pipealloc(struct file**, struct file**);
void            pipeclose(struct pipe*, int);
int             piperead(struct pipe*, uint64, int);
int             pipewrite(struct pipe*, uint64, int);

// printk.c
int             printk(char*, ...) __attribute__ ((format (printf, 1, 2)));
void            panic(char*) __attribute__((noreturn));
void            printkinit(void);

// proc.c
int             cpuid(void);
void            kexit(int);
void            kthread_exit(uint64) __attribute__((noreturn));
int             kfork(void);
int             kthread_create(uint64, uint64, uint64, uint64, uint64);
int             kthread_join(int, uint64);
int             kthread_mutex_init(uint64);
int             kthread_mutex_lock(uint64);
int             kthread_mutex_unlock(uint64);
void            kthread_mutex_group_cleanup(struct thread_group *);
int             growproc(int);
int             proc_sbrk(int, int, uint64 *);
void            proc_sync_address_space(struct proc *, uint64, pagetable_t);
void            proc_mapstacks(pagetable_t);
pagetable_t     proc_pagetable(struct proc *);
void            proc_freepagetable(pagetable_t, uint64, uint64, int);
int             kkill(int);
int             killed(struct proc*);
void            setkilled(struct proc*);
struct cpu*     mycpu(void);
struct proc*    myproc();
void            procinit(void);
void            scheduler(void) __attribute__((noreturn));
void            sched(void);
int             sched_quantum_expired(void);
int             sched_get_algorithm(void);
int             sched_set_algorithm(int);
int             sched_set_self_priority(int);
int             sched_set_next_child_priority(int);
void            sleep_prepare(void*);
void            sleep(void);
void            userinit(void);
int             kwait(uint64);
int             kschedwait(uint64, uint64);
int             kschedstats(int, int, uint64);
void            wakeup(void*);
void            yield(void);
int             either_copyout(int user_dst, uint64 dst, void *src, uint64 len);
int             either_copyin(void *dst, int user_src, uint64 src, uint64 len);
void            procdump(void);

// swtch.S
void            swtch(struct context*, struct context*);

// spinlock.c
void            acquire(struct spinlock*);
int             holding(struct spinlock*);
void            initlock(struct spinlock*, char*);
void            release(struct spinlock*);
void            push_off(void);
void            pop_off(void);

// sleeplock.c
void            acquiresleep(struct sleeplock*);
void            releasesleep(struct sleeplock*);
int             holdingsleep(struct sleeplock*);
void            initsleeplock(struct sleeplock*, char*);

// string.c
int             memcmp(const void*, const void*, uint);
void*           memmove(void*, const void*, uint);
void*           memset(void*, int, uint);
char*           safestrcpy(char*, const char*, int);
int             strlen(const char*);
int             strncmp(const char*, const char*, uint);
char*           strncpy(char*, const char*, int);

// syscall.c
void            argint(int, int*);
int             argstr(int, char*, int);
void            argaddr(int, uint64 *);
int             fetchstr(uint64, char*, int);
int             fetchaddr(uint64, uint64*);
void            syscall();
void            getprocstats(struct sysinfo *);
void            cpu_tick_busy(void);
void            cpu_tick_idle(void);
void            syscallstatsinit(void);
void            getsyscallstats(struct sysinfo *);

// trap.c
extern uint     ticks;
void            trapinit(void);
void            trapinithart(void);
extern struct spinlock tickslock;
void            prepare_return(void);

// uart.c
void            uartinit(void);
void            uartintr(void);
void            uartwrite(char [], int);
void            uartputc_sync(int);

// vm.c
void            kvminit(void);
void            kvminithart(void);
void            kvmmap(pagetable_t, uint64, uint64, uint64, int);
int             mappages(pagetable_t, uint64, uint64, uint64, int);
pagetable_t     uvmcreate(void);
uint64          uvmalloc(pagetable_t, uint64, uint64, int);
uint64          uvmdealloc(pagetable_t, uint64, uint64);
int             uvmcopy(pagetable_t, pagetable_t, uint64, int, int);
void            uvmfree(pagetable_t, uint64);
void            uvmunmap(pagetable_t, uint64, uint64, int);
void            uvmclear(pagetable_t, uint64);
pte_t *         walk(pagetable_t, uint64, int);
uint64          walkaddr(pagetable_t, uint64);
int             copyout(pagetable_t, uint64, uint64, char *, uint64);
int             copyin(pagetable_t, uint64, char *, uint64, uint64);
int             copyinstr(pagetable_t, uint64, char *, uint64, uint64);
int             ismapped(pagetable_t, uint64);
uint64          vmfault(pagetable_t, uint64, uint64, int);

// plic.c
void            plicinit(void);
void            plicinithart(void);
int             plic_claim(void);
void            plic_complete(int);

// virtio_disk.c
void            virtio_disk_init(void);
int             virtio_disk_rw(struct buf *, int);
void            virtio_disk_intr(void);

// swap.c
void            swapinit(void);
int             swap_alloc(void);
int             swap_free(int);
int             swap_slot_valid(int);
int             swap_free_slots(void);
int             swap_write_page(int, void *);
int             swap_read_page(int, void *);

// page.c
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

// number of elements in fixed-size array
#define NELEM(x) (sizeof(x) / sizeof((x)[0]))
