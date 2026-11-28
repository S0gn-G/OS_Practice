// number of elements in fixed-size array
#define NELEM(x) (sizeof(x) / sizeof((x)[0]))

// clang-format off
struct buf;
struct context;
struct file;
struct inode;
struct proc;
struct sleeplock;
struct spinlock;
struct stat;
struct superblock;

// bio.c
void            binit(void);
void            bio_selftest(void);
void            bpin(struct buf*);
struct buf*     bread(uint, uint);
void            brelse(struct buf*);
void            bunpin(struct buf*);
void            bwrite(struct buf*);

// console.c
void            consoleinit(void);
void            consoleintr(int);
int             consoleread(int user_dst, uint64 dst, int n);
int             consolewrite(int user_src, uint64 src, int n);
void            consputc(int);

// crash.c
void            crash_at(int);
int             crash_should_fire(int);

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
extern struct superblock sb;
int             dirlink(struct inode*, char*, uint);
struct inode*   dirlookup(struct inode*, char*, uint*);
void            fsinit(int);
struct inode*   ialloc(uint, short);
struct inode*   idup(struct inode*);
void            iinit();
void            ilock(struct inode*);
void            iput(struct inode*);
void            ireclaim(int);
void            itrunc(struct inode*);
void            iunlock(struct inode*);
void            iunlockput(struct inode*);
void            iupdate(struct inode*);
int             namecmp(const char*, const char*);
struct inode*   namei(char*);
struct inode*   nameiparent(char*, char*);
int             readi(struct inode*, int, uint64, uint, uint);
void            stati(struct inode*, struct stat*);
int             writei(struct inode*, int, uint64, uint, uint);

// kalloc.c
void*           kalloc(void);
uint64          kalloc_nfree(void);
uint64          kalloc_total(void);
uint64          kalloc_usable(void);
uint64          kcow_copy_count(void);
void            kcow_copy_inc(void);
void            kfree(void*);
void            kinit(void);
uint64          kref_get(uint64);
void            kref_inc(uint64);
void            kref_selftest(void);
uint64          kshared_count(void);

// log.c
void            begin_op(void);
void            end_op(void);
void            initlog(int, struct superblock*);
void            log_selftest(void);
void            log_write(struct buf*);

// plic.c
void            plicinit(void);
void            plicinithart(void);
int             plic_claim(void);
void            plic_complete(int);

// printk.c
void            panic(char*) __attribute__((noreturn));
int             printk(char*, ...) __attribute__ ((format (printf, 1, 2)));
void            printkinit(void);

// proc.c
int             cpuid(void);
int             either_copyin(void* dst, int user_src, uint64 src, uint64 len);
int             either_copyout(int user_dst, uint64 dst, void* src, uint64 len);
int             growproc(int);
void            kexit(int);
int             kfork(void);
int             killed(struct proc*);
int             kkill(int);
int             kwait(uint64);
int             mlfq_quantum(int);
struct cpu*     mycpu(void);
struct proc*    myproc();
void            procdump(void);
void            procinit(void);
void            proc_freepagetable(pagetable_t, uint64);
void            proc_mapstacks(pagetable_t);
pagetable_t     proc_pagetable(struct proc*);
void            sched(void);
void            scheduler(void) __attribute__((noreturn));
void            setkilled(struct proc*);
void            sleep(void*, struct spinlock*);
void            userinit(void);
void            wakeup(void*);
void            yield(void);

// sleeplock.c
void            acquiresleep(struct sleeplock*);
int             holdingsleep(struct sleeplock*);
void            initsleeplock(struct sleeplock*, char*);
void            releasesleep(struct sleeplock*);

// spinlock.c
void            acquire(struct spinlock*);
int             holding(struct spinlock*);
void            initlock(struct spinlock*, char*);
void            release(struct spinlock*);
void            push_off(void);
void            pop_off(void);

// string.c
void*           memmove(void*, const void*, uint);
void*           memset(void*, int, uint);
char*           safestrcpy(char*, const char*, int);
int             strlen(const char*);
int             strncmp(const char*, const char*, uint);
char*           strncpy(char*, const char*, int);

// swtch.S
void            swtch(struct context*, struct context*);

// syscall.c
void            argint(int, int*);
void            argaddr(int, uint64*);
int             argstr(int, char*, int);
int             fetchaddr(uint64, uint64*);
int             fetchstr(uint64, char*, int);
void            syscall();

// trap.c
extern uint     ticks;
extern struct spinlock tickslock;
void            prepare_return(void);
void            trapinit(void);
void            trapinithart(void);

// uart.c
void            uartinit(void);
void            uartintr(void);
void            uartputc_sync(int);
void            uartwrite(char [], int);

// virtio_disk.c
void            virtio_disk_init(void);
void            virtio_disk_intr(void);
void            virtio_disk_rw(struct buf*, int);

// vm.c
int             copyin(pagetable_t, uint64, char*, uint64, uint64);
int             copyinstr(pagetable_t, uint64, char*, uint64, uint64);
int             copyout(pagetable_t, uint64, uint64, char*, uint64);
int             cow_alloc(pagetable_t, uint64);
void            dump_pagetable(pagetable_t);
int             ismapped(pagetable_t, uint64);
void            kvminit(void);
void            kvminithart(void);
void            kvmmap(pagetable_t, uint64, uint64, uint64, int);
int             mappages(pagetable_t, uint64, uint64, uint64, int);
uint64          uvmalloc(pagetable_t, uint64, uint64, int);
void            uvmclear(pagetable_t, uint64);
int             uvmcopy(pagetable_t, pagetable_t, uint64);
pagetable_t     uvmcreate(void);
uint64          uvmdealloc(pagetable_t, uint64, uint64);
void            uvmfree(pagetable_t, uint64);
void            uvmunmap(pagetable_t, uint64, uint64, int);
uint64          vmfault(pagetable_t, uint64, uint64, int);
pte_t*          walk(pagetable_t, uint64, int);
uint64          walkaddr(pagetable_t, uint64);
