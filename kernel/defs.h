// number of elements in fixed-size array
#define NELEM(x) (sizeof(x) / sizeof((x)[0]))

// clang-format off
struct context;
struct proc;
struct spinlock;

// console.c
void            consoleinit(void);
void            consoleintr(int);
int             consoleread(int user_dst, uint64 dst, int n);
int             consolewrite(int user_src, uint64 src, int n);
void            consputc(int);

// exec.c
int             kexec(char*, char**);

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
