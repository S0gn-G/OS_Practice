#include "types.h"
#include "param.h"
#include "riscv.h"
#include "defs.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"

extern struct proc proc[NPROC];

uint64 sys_exit(void) {
  int n;
  argint(0, &n);
  kexit(n);
  return 0; // not reached
}

uint64 sys_getpid(void) {
  return myproc()->pid;
}

uint64 sys_fork(void) {
  return kfork();
}

uint64 sys_wait(void) {
  uint64 p;
  argaddr(0, &p);
  return kwait(p);
}

uint64 sys_sbrk(void) {
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  addr = myproc()->sz;

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if (addr + n < addr)
      return -1;
    if (addr + n > TRAPFRAME)
      return -1;
    myproc()->sz += n;
  }
  return addr;
}

uint64 sys_pause(void) {
  int n;
  uint ticks0;

  argint(0, &n);
  if (n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep(&ticks, &tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64 sys_kill(void) {
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64 sys_uptime(void) {
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}

// lab4: query a process's CPU tick counters.
// pid == -1 means the current process.
uint64 sys_schedstat(void) {
  int pid;
  uint64 ucpu, uslice;
  int cpu = 0, slice = 0, found = 0;
  struct proc* cur = myproc();

  argint(0, &pid);
  argaddr(1, &ucpu);
  argaddr(2, &uslice);

  if (pid == -1) {
    acquire(&cur->lock);
    cpu = cur->cpu_ticks;
    slice = cur->last_slice_ticks;
    release(&cur->lock);
    found = 1;
  } else if (pid > 0) {
    for (int i = 0; i < NPROC; i++) {
      struct proc* p = &proc[i];

      acquire(&p->lock);
      // An exited process is not a valid target.
      if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE) {
        cpu = p->cpu_ticks;
        slice = p->last_slice_ticks;
        found = 1;
        release(&p->lock);
        break;
      }
      release(&p->lock);
    }
  }

  if (!found)
    return -1;

  // copyout may touch the user page table, so do it after dropping p->lock.
  if (copyout(cur->pagetable, cur->sz, ucpu, (char*)&cpu, sizeof(cpu)) < 0)
    return -1;
  if (copyout(cur->pagetable, cur->sz, uslice, (char*)&slice, sizeof(slice)) < 0)
    return -1;
  return 0;
}

// lab4: return the hardware time CSR, not the tick counter.
uint64 sys_time_rdtime(void) {
  return r_time();
}

// lab4: set the current process's ticket count.
uint64 sys_setickets(void) {
  int tickets;
  struct proc* p = myproc();

  argint(0, &tickets);
  if (tickets < 1)
    return -1;

  acquire(&p->lock);
  p->tickets = tickets;
  release(&p->lock);
  return 0;
}

// lab5: physical memory / COW observation.
//   which == 0: cumulative number of real COW copies (kalloc + memmove)
//   which == 1: current number of shared physical pages (refcnt > 1)
uint64 sys_pmc(void) {
  int which;

  argint(0, &which);
  if (which == 0)
    return kcow_copy_count();
  if (which == 1)
    return kshared_count();
  return -1;
}
