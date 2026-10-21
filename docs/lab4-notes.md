# lab4 设计笔记（上下文切换、休眠唤醒与 MLFQ 调度）

> 学号 2024302111292
> 个性化参数：`LAB4_POLICY_ID=2`（4 级 MLFQ）、`LAB2_TICK=3`、默认票数 `7 + 2024302111292 % 13 = 13`
> 基线：`lab4-start`（3800727）　当前 HEAD：`7424239`（`feat: add alt.c`）
> 交付：待打 `lab4-submit`
>
> 本文按说明书阶段组织：每个机制说明**实现、不变式、实测证据**；SMP 挑战单列一节；最后记录已知取舍与待交付项。

---

## 一、总览

| 阶段 | 主要内容 | 代码位置 |
| --- | --- | --- |
| 一 锁与上下文重构 | `struct cpu`、每进程 `p->lock`、`wait_lock`、`sched()` 四不变式、`yield()`、`scheduler()`、`forkret` | `kernel/proc.h`、`kernel/proc.c`、`kernel/spinlock.c` |
| 二 调度主循环与抢占 | 两步法选择、时钟抢占、`wfi`、`require_resched` | `kernel/proc.c`、`kernel/trap.c` |
| 三 休眠与唤醒 | 标准 `sleep(chan, lk)`、`wakeup(chan)`、`pause(n)`、`kill(pid)` | `kernel/proc.c`、`kernel/sysproc.c`、`kernel/console.c`、`kernel/uart.c` |
| 四 观测接口与策略 | `schedstat`、`time_rdtime`、`setickets`、4 级 MLFQ、MLFQ 观测程序 | `kernel/sysproc.c`、`kernel/syscall.c`、`kernel/proc.c`、`kernel/trap.c`、`user/mlfq_test.c` |
| 可选双核 | 每核启动栈、`tp`/hartid、`started` 屏障、`lk->cpu`、PLIC/ticks、`CPUS`、`alt` | `kernel/entry.S`、`kernel/start.c`、`kernel/main.c`、`kernel/spinlock.c`、`kernel/plic.c`、`Makefile`、`user/alt.c` |

本学号的策略不是彩票/步长，而是 **4 级 MLFQ**。`kernel/course_sid.h` 中 `LAB4_POLICY_ID` 的注释（"2=步长"）是旧占位文字，按说明书分配表，ID 2 为 MLFQ，不能按注释实现。

### 1.1 tick 口径

当前实现：

- `clockintr()` 每次把 `stimecmp` 设为 `r_time() + 1000000`，一次时钟中断即一个 tick；
- `usertrap()` 的时钟分支每 tick 对当前进程 `cpu_ticks++`、`last_slice_ticks++`；
- `LAB2_TICK = 3` 被解释为"每个时间片包含的时钟中断次数"。

所以 ID 2 的四级时间片是：

```text
level 0: 3 tick
level 1: 6 tick
level 2: 12 tick
level 3: 24 tick
```

设计笔记明确采用这一口径；若改成"时钟中断周期的倍数"，最高级时间片会是 1 tick，与当前实测数据不符。

---

## 二、`swtch`、context 与栈

### 2.1 `swtch.S` 的四个问题

1. **两个参数在哪个寄存器？**
   `swtch(struct context *old, struct context *new)` 按 RISC-V C 调用约定，`old` 在 `a0`，`new` 在 `a1`。

2. **保存/恢复哪些寄存器？`ra` 的作用？**
   `swtch.S` 依次保存/恢复 `ra`、`sp`、`s0`--`s11`，共 14 个 callee-saved 寄存器，偏移 0、8、16 … 104。
   `ra` 是 `swtch` 的返回地址，也是被换出执行流恢复后要跳回的地址。`swtch` 不显式保存 PC，因为 RISC-V 的 `ret` 会跳到 `ra`；保存 `ra` 就等价于保存了"切换点"。

3. **caller-saved 为什么不用保存？**
   C 调用约定规定 `a0`--`a7`、`t0`--`t6` 等 caller-saved 寄存器在函数调用后可能被破坏。调用 `swtch` 的 C 代码如果需要跨调用保留这些值，会由编译器自己保存；`swtch` 只需要遵守 callee-saved 约定。因此保存 14 个寄存器足够。

4. **新进程的 `context.ra`/`sp` 设为什么？**
   `allocproc()` 中：

   ```c
   memset(&p->context, 0, sizeof(p->context));
   p->context.ra = (uint64)forkret;
   p->context.sp = p->kstack + PGSIZE;
   ```

   新进程第一次被调度时，`swtch` 恢复 `ra = forkret`、`sp = 内核栈顶`，于是从 `forkret` 开始执行。

### 2.2 `forkret` 的锁交接

- `forkret()` 第一件事是 `release(&p->lock)`：调度器选中新进程时持有 `p->lock`，新进程第一次执行不经过 `sched()`，所以必须由 `forkret` 释放这把锁。
- 首次 `forkret` 会 `kexec("sh", 0)`，之后 `prepare_return()` + 跳 `userret` 返回用户态。
- `forkret` 不做 `sched()` 的 `intena` 恢复；它依靠调度器在切换前设置的 `c->intena` 和 `release`/`prepare_return` 的 `intr_off` 路径。

### 2.3 trapframe 与 context 的区别

| | trapframe | context |
| --- | --- | --- |
| 用途 | 用户态 ↔ 内核态 | 内核执行流 ↔ 内核执行流 |
| 保存者 | `trampoline.S` | `swtch.S` |
| 内容 | 31 个通用寄存器、`epc`、`kernel_*` 等 | `ra`、`sp`、`s0`--`s11` |
| 位置 | 独立 trapframe 页（`TRAPFRAME`） | `struct proc` 内 |
| 何时 | 每次陷入/返回 | 每次进程切换 |

`trapframe` 保存的是"用户现场"；`context` 保存的是"内核栈上的执行流现场"。用户态寄存器中的 caller-saved 不能被 `swtch` 省略，因为它们在 `trapframe` 里已经完整保存，与内核切换无关。

### 2.4 从 A 用户态切到 B 用户态的栈路径

```text
A 用户栈
  → A 的 trapframe（trampoline.uservec）
  → A 的内核栈（usertrap）
  → swtch(&A.context, &scheduler.context)
  → 调度器启动栈（每个 CPU 的 boot stack / stack0）
  → scheduler 选中 B
  → swtch(&scheduler.context, &B.context)
  → B 的内核栈
  → B 的 trapframe（trampoline.userret）
  → B 用户栈
```

调度器不能直接在 A 的内核栈上完成换出，因为 A 可能正在 `exit()`，它退出后内核栈会被回收；调度器必须使用自己的栈。当前实现中 `struct cpu` 的 `context` 保存调度器现场，调度器运行在每核启动栈上，而不是任何进程的内核栈上。

---

## 三、阶段一：锁与上下文重构

### 3.1 数据结构

- `struct cpu`：`proc`、调度器 `context`、`noff`、`intena`、`rr_idx`、`need_resched`；
- `struct proc`：`lock`、状态、`chan`、`parent`、统计字段、`mlfq_level`、`preempted`、内核栈、页表、`trapframe`、`context`；
- 锁：每进程 `p->lock`，全局 `wait_lock`、`pid_lock`、`tickslock`、`cons.lock`、UART `tx_lock`。

### 3.2 进程状态机

```text
UNUSED --allocproc--> USED --kfork/userinit--> RUNNABLE
RUNNABLE --scheduler--> RUNNING
RUNNING --yield/preempt--> RUNNABLE
RUNNING --sleep--> SLEEPING
SLEEPING --wakeup/kill--> RUNNABLE
RUNNING --exit--> ZOMBIE
ZOMBIE --wait/freeproc--> UNUSED
USED --alloc 失败--> UNUSED
```

每条边上修改状态的函数和锁：

| 转换 | 函数 | 持有的锁 |
| --- | --- | --- |
| UNUSED→USED | `allocproc` | `p->lock` |
| USED→RUNNABLE | `kfork`/`userinit` | `p->lock`（`parent` 另需 `wait_lock`） |
| RUNNABLE→RUNNING | `scheduler` | `p->lock` |
| RUNNING→RUNNABLE | `yield`/抢占 | `p->lock` |
| RUNNING→SLEEPING | `sleep` | `p->lock`，进入前持有条件锁 |
| SLEEPING→RUNNABLE | `wakeup`/`kkill` | 目标 `p->lock` |
| RUNNING→ZOMBIE | `kexit` | `wait_lock` + `p->lock` |
| ZOMBIE→UNUSED | `kwait`/`freeproc` | `wait_lock` + `p->lock` |

### 3.3 锁序

固定顺序：

```text
wait_lock / tickslock / cons.lock / tx_lock
        →  p->lock
```

即条件锁先于进程锁。`wait_lock` 保护父子关系与 ZOMBIE 检查；`tickslock` 保护 `ticks`；`cons.lock` 保护控制台环形缓冲；`tx_lock` 保护 UART 发送条件。

`wakeup()` 遍历进程表时逐个获取 `p->lock`；它跳过当前进程，避免自己已经持有 `p->lock` 时再次 `acquire` 造成死锁。

### 3.4 `sched()` 的四条不变式

```c
if (!holding(&p->lock))       panic("sched p->lock");
if (mycpu()->noff != 1)       panic("sched locks");
if (p->state == RUNNING)      panic("sched RUNNING");
if (intr_get())               panic("sched interruptible");
```

解释：

1. 调用者必须持有当前进程的 `p->lock`；
2. 除 `p->lock` 外不能持有其他自旋锁，`noff` 必须为 1；
3. 状态必须已改为 `RUNNABLE`/`SLEEPING`/`ZOMBIE`，不能仍是 `RUNNING`；
4. 中断必须关闭。

`intena` 在 `swtch` 前保存、返回后恢复，因为切换期间 CPU 会执行别的进程，`intena` 是"这个执行流"的属性，不是 CPU 的永久属性。

### 3.5 锁在 `swtch` 两侧的交接

- `scheduler` 选中进程时获取 `p->lock`，`swtch` 切入；
- 进程被换出时（`yield`/`sched`）持有 `p->lock` 切回调度器，这把锁由调度器在 `swtch` 返回后释放；
- 调度器再次选中该进程时获取 `p->lock`，切入后由进程在 `sched`/`yield` 返回路径释放；
- 新进程第一次被调度不经过 `sched`，所以 `forkret` 必须先释放 `p->lock`。

不能在 `swtch` 前提前释放 `p->lock`：否则进程已改成 `RUNNABLE`，但尚未离开自己的内核栈，其他执行流可能选中它并切入同一个内核栈。

### 3.6 阶段一验证

QEMU 冒烟：

```text
sh> hi
hi: user program running, pid=2

sh> badaccess
TEST-3a PASS: wild write killed (status=-1)
TEST-3b PASS: beyond-sbrk access killed (status=-1)

sh> memcap
TEST-4 PASS: OOM returned error after 2029 chunks; existing alloc intact; kernel alive
```

启动时 `DUMP-PAGETABLE begin/end` 正常；没有出现 `sched p->lock`、`sched locks`、`sched RUNNING` panic。

---

## 四、阶段二：调度器主循环与时钟抢占

### 4.1 调度器每轮做什么

`scheduler()` 每轮：

1. 短暂 `intr_on()` 再 `intr_off()`，处理可能在关中断期间到达的时钟/UART 中断；
2. 扫描 `proc[]`，在每把 `p->lock` 下检查 `state == RUNNABLE` 与 `mlfq_level`；
3. 选 level 最小（最高优先级）的进程；同层用 `rr_idx` 轮转；
4. 获取选中进程 `p->lock`，设 `RUNNING`、`c->proc`，`swtch`；
5. 返回后清 `c->proc`，释放 `p->lock`；
6. 没有可运行进程时 `wfi`。

为什么扫描前要短暂开中断：所有进程都可能 SLEEPING，只有时钟/UART 中断能唤醒它们；如果调度器一直关中断扫描，系统再也收不到中断，会停在 `wfi`/扫描循环中。

### 4.2 抢占点

阶段二最初的抢占点是：

```c
if (which_dev == 2 && ticks % LAB2_TICK == 0)
  yield();
```

它实现了轮转，但这是"全局 tick 取模"，不是按进程时间片，阶段四被替换。

`kerneltrap()` 中的时钟 `yield()` 已移除。原因：

- 说明书只要求 `usertrap()` 抢占；内核态抢占需要额外保存/恢复 `sepc`、`sstatus`，且会打断 `sched()` 的时间片统计；
- 关闭内核态抢占后，系统调用和内核临界区不会在任意点被换出。

### 4.3 `alt` 验证

`user/alt.c` 两个子进程分别打印 A/B；构建器把用户程序平铺嵌入内核，`kexec()` 从偏移 0 开始执行，所以 `main()` 必须是文件中的第一个函数。

单核：

```text
sh> alt
AABBBBAAAAAAAAAAAABBBBBBBBBBBBAAAAAAAAAAAAAAAAAAAAAAABBBBBBBBBBBBBBBBBBBBBBBAAAB
alt done
```

双核（`CPUS=2`）：

```text
hart 1 starting
sh> alt
ABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABAB
alt done
```

A/B 交错说明时钟抢占和上下文切换生效；双核下两进程可以真正并行。

---

## 五、阶段三：休眠与唤醒

### 5.1 标准 `sleep(chan, lk)`

当前实现（`kernel/proc.c`）：

```c
void sleep(void* chan, struct spinlock* lk) {
  struct proc* p = myproc();

  if (chan == 0)       panic("sleep: zero chan");
  if (!holding(lk))    panic("sleep: lock");

  acquire(&p->lock);
  release(lk);

  p->chan = chan;
  p->preempted = 0;
  p->state = SLEEPING;
  sched();

  p->chan = 0;
  release(&p->lock);
  acquire(lk);
}
```

锁序与说明书一致：

```text
调用者持有 lk
  → acquire(p->lock)
  → release(lk)
  → p->chan = chan
  → p->state = SLEEPING
  → sched()
  → p->chan = 0
  → release(p->lock)
  → acquire(lk) 并返回
```

`p->lock` 跨越"修改状态 + 切换内核栈"整个过程；`lk` 在 `sched` 前释放，醒来后重新获取。返回时 `lk` 仍由调用者持有。

### 5.2 各个调用点的条件锁

| 调用点 | `chan` | `lk` |
| --- | --- | --- |
| `kwait` | 父进程 `p` | `wait_lock` |
| `sys_pause` | `&ticks` | `tickslock` |
| `consoleread` | `&cons.r` | `cons.lock` |
| `uartwrite` | `&tx_chan` | `tx_lock` |

`uartwrite` 原来没有外部锁，使用标准 `sleep(chan,lk)` 后补了 `tx_lock`；`uartintr` 在 `wakeup(&tx_chan)` 前先获取 `tx_lock`，保证不会在"写者检查 LSR 忙"和"写者设置 chan/SLEEPING"之间丢失 TX 中断唤醒。

### 5.3 丢失唤醒的时序

错误做法：先释放条件锁，再获取 `p->lock`：

```text
A: 检查条件为假
A: release(lk)
B: acquire(lk); 生产资源; wakeup(chan)
B: 扫描进程表，A 还不是 SLEEPING，唤醒落空
A: acquire(p->lock); p->state=SLEEPING; sched()
```

A 永久睡眠。

正确做法：

```text
A: 持 lk 进入 sleep
A: acquire(p->lock)
A: release(lk)
B: acquire(lk); 生产资源; wakeup(chan)
   → wakeup 尝试 acquire(A->p->lock)，但 A 仍持有
A: p->chan=chan; p->state=SLEEPING; sched()
B: 获得 A->p->lock，看到 SLEEPING，置 RUNNABLE，清 chan
```

因此"把状态改为 SLEEPING 并让出 CPU"和"唤醒方扫描进程表"必须由 `p->lock` 串行化；`sleep` 的锁序不能反过来。

`wakeup` 必须持有目标 `p->lock` 去改状态；遍历时跳过当前进程，避免当前执行流已持有自己的 `p->lock` 时再次 `acquire` 死锁。

### 5.4 `pause(n)` 与 `kill(pid)`

`pause`：

```c
acquire(&tickslock);
ticks0 = ticks;
while (ticks - ticks0 < n) {
  if (killed(myproc())) { release(&tickslock); return -1; }
  sleep(&ticks, &tickslock);
}
release(&tickslock);
```

`clockintr()` 在主核持有 `tickslock` 时 `ticks++` 并 `wakeup(&ticks)`；`pause` 被唤醒后重新检查差值，返回时 `tickslock` 仍持有。

`kill`：

- `kkill` 只置 `killed=1`；若目标 `SLEEPING`，改为 `RUNNABLE`；
- 目标在返回用户态前检查 `killed` 并 `kexit(-1)`；
- 不能在 `kill` 中直接释放目标资源：目标可能仍在运行、持有锁、使用内核栈/页表；资源必须由目标自己 `exit`，再由父进程 `wait/freeproc` 回收。

`kill` 是可选功能，但本实现已接入 `SYS_kill`。

### 5.5 `wait`/`exit` 的锁序

- `kwait` 持 `wait_lock` 扫描子进程；无 ZOMBIE 时 `sleep(p, &wait_lock)`；
- `kexit` 持 `wait_lock` 唤醒父进程，再获取自己的 `p->lock`，置 ZOMBIE，释放 `wait_lock`，`sched()`；
- `c->proc` 由调度器在 `swtch` 返回后清空，`exit` 不提前清空；
- `wait(&st)` 在释放目标 `p->lock`/`wait_lock` 前把 `xstate` 拷贝到局部，再 `copyout` 到用户空间。

### 5.6 阶段三验证

`bench`（单核）：

```text
RESULT avg_fork_wait = 9694
RESULT concurrent_children = 8
PASS: bench
```

`bench` 第一部分 100 轮 `fork → exit → wait`，第二部分 8 个混合负载子进程并发，退出码 1..8 全部回收。`time_rdtime` 已实现，因此 `deadline_after`/`burn_until`/`mixed_until` 使用真实硬件时间，不再是假通过。

`inject_uart` 单核：

```text
boot ok
EXPECT 失败 0 条
```

---

## 六、阶段四：观测接口与 MLFQ

### 6.1 三个系统调用

#### `schedstat(pid, &cpu, &slice)`

`kernel/sysproc.c`：

- `pid == -1` 查自身；
- `pid > 0` 扫描 `proc[]`，在目标 `p->lock` 下检查 `pid` 与状态；
- `UNUSED`/`ZOMBIE` 或不存在返回 `-1`；
- 在 `p->lock` 下把 `cpu_ticks`、`last_slice_ticks` 读入局部变量；
- **释放锁后**再用当前进程的 `pagetable`/`sz` `copyout`，避免在持有进程锁时访问用户页表（`copyout` 可能触发 `vmfault`）。

#### `time_rdtime()`

```c
uint64 sys_time_rdtime(void) {
  return r_time();
}
```

返回 `time` CSR 计数（QEMU virt 约 10MHz），不是 `ticks`。

#### `setickets(n)`

```c
if (tickets < 1) return -1;
acquire(&p->lock);
p->tickets = tickets;
release(&p->lock);
return 0;
```

ID 2 的 MLFQ 不按票数调度，但接口仍记录票数并返回 0；`fork` 默认票数为 `7 + COURSE_SID % 13 = 13`。

### 6.2 ID 2 的 4 级 MLFQ

- `MLFQ_NLEVEL = 4`，level 0 最高，level 3 最低；
- 时间片 `mlfq_quantum(level) = LAB2_TICK << level`，即 3/6/12/24 tick；
- 新进程在 `allocproc()` 中置 `mlfq_level = 0`；`fork` 出的子进程也从 level 0 开始；
- `usertrap()` 时钟分支：

  ```c
  p->cpu_ticks++;
  p->last_slice_ticks++;
  if (p->last_slice_ticks >= mlfq_quantum(p->mlfq_level)) {
    if (p->mlfq_level < MLFQ_NLEVEL - 1)
      p->mlfq_level++;
    yield();
  }
  ```

  只有用户态时钟中断计数；主动 `sleep` 不经过这里，不降级。

- 调度器两步法：

  ```c
  int best = -1, best_level = MLFQ_NLEVEL;
  for (int n = 0; n < NPROC; n++) {
    int i = (c->rr_idx + 1 + n) % NPROC;
    struct proc* p = &proc[i];
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->mlfq_level < best_level) {
      best = i;
      best_level = p->mlfq_level;
    }
    release(&p->lock);
  }
  ```

  选中后再获取 `best` 的 `p->lock`，复查 `RUNNABLE`，设 `RUNNING`、`c->proc`，`swtch`。`rr_idx` 每次更新到选中下标，下一轮从其后开始，避免同层固定从 `proc[0]` 扫描导致饥饿。

### 6.3 交互进程的及时抢占

- `wakeup()` 把进程从 SLEEPING 改为 RUNNABLE 时，如果被唤醒进程的 `mlfq_level` 小于当前进程的 level，置 `c->need_resched = 1`；
- `usertrap()` 在时钟中断或系统调用返回前检查 `need_resched`，清除并 `yield()`；
- `yield` 前设置 `p->preempted = 1`，表示这次让出是被高优先级唤醒抢占，而不是新时间片开始；
- `scheduler()` 只在 `!p->preempted` 时清零 `last_slice_ticks`，然后清 `preempted`；
- 主动 `sleep` 时把 `preempted=0`，下一次分发重新开始时间片。

这样交互进程可以在一到两个 tick 内抢占 level 3 的后台计算进程，而不是等它跑完 24 tick。

### 6.4 `last_slice_ticks` 清零时机的说明

说明书文字是"调度器选中进程、执行 `swtch` 之前，把 `last_slice_ticks` 清零"；如果逐字实现，且允许高优先级中途抢占，会出现：

- 进程在 level 1 跑 2 tick 被抢占；
- 下次恢复时清零，永远攒不到 6；
- 永远不降级，`schedstat` 也看不到 6/12/24。

因此当前实现把清零时机定义为"开始新时间片时清零"：

- 被高优先级抢占后恢复：保留；
- 主动 sleep 唤醒后：清零；
- 时间片用完降级后的下一次分发：清零；
- 新进程第一次分发：清零。

这个取舍已在 MLFQ 观测程序中验证：不保留就会只看到 1 tick，保留后才看到 3/6/12/24。严格字面与"优先级抢占"之间存在张力；本实现选择符合 MLFQ 语义的一侧。

### 6.5 MLFQ 观测程序 `user/mlfq_test.c`

- 用例一：3 个纯计算子进程从 level 0 开始，父进程每 10 tick 采样，记录 `last_slice_ticks` 的 3/6/12/24 档位；
- 用例二：先让一个后台计算子进程跑 40 tick 降到 level 3，再创建每轮约 1.2 tick 工作后 `pause(1)` 的交互子进程；采样 `cpu_ticks` 和 `last_slice_ticks`，验证交互进程仍获得 CPU 且 `max_islice < 3`。

实测（单核/双核均通过）：

```text
RESULT mlfq_slices = 3:1 6:1 12:1 24:1
RESULT mlfq_interactive = i:13 bg:52 islice:1
PASS: mlfq
```

注意：该程序按平铺二进制入口约定，把所有逻辑放在 `main()` 中，不能把静态辅助函数放在 `main` 前面。

---

## 七、双核挑战

### 7.1 7 项清单

| # | 项目 | 实现 |
| --- | --- | --- |
| 1 | 每核启动栈、放行副核 | `entry.S` 按 `mhartid` 设 `sp = stack0 + (mhartid+1)*LAB1_STACK_KB*1024`；`start.c` 的 `stack0` 按 `NCPU` 分配；没有把副核拦在死循环。 |
| 2 | `tp` 保存 hartid | `start.c` `w_tp(r_mhartid())`；`prepare_return` `tf->kernel_hartid = r_tp()`；`kernelvec.S` 不恢复 `tp`；`trampoline.S` 用 `kernel_hartid` 恢复内核 `tp`。 |
| 3 | 主/副核初始化屏障 | `started` 使用 `__atomic_store_n(..., RELEASE)` 与 `__atomic_load_n(..., ACQUIRE)`；主核完成全局初始化后才置 1；副核只做本核硬件初始化后进调度器。 |
| 4 | 自旋锁记录持锁核 | `struct spinlock` 有 `struct cpu *cpu`；`acquire` 设 `lk->cpu = mycpu()`，`release` 清 0；`holding` 判断 `lk->locked && lk->cpu == mycpu()`。 |
| 5 | PLIC 与 ticks 职责 | `plicinithart/claim/complete` 用 `cpuid()`；`clockintr()` 仅 `cpuid()==0` 时 `ticks++/wakeup`。 |
| 6 | Makefile 的 CPUS | `CPUS ?= 1`，`-smp $(CPUS)`；`make qemu` 默认单核，`make qemu CPUS=2` 双核。 |
| 7 | 双核测试 | `bench`、`alt`、`mlfq_test`、`hi`/`badaccess`/`memcap` 在 `CPUS=2` 下通过；`lottery_test`/`stride_test` 按说明书只在单核下验证份额。 |

### 7.2 启动屏障与 `started`

当前：

```c
volatile static int started = 0;
...
__atomic_store_n(&started, 1, __ATOMIC_RELEASE);
...
while (__atomic_load_n(&started, __ATOMIC_ACQUIRE) == 0)
  ;
```

说明书的示例是全局 `volatile int started`；当前 `static` 只在 `main.c` 使用，功能等价。release/acquire 比单纯的 `__sync_synchronize()` 更明确地建立了"主核初始化 → 副核读全局表"的 happens-before。

副核仍打印一行 `hart 1 starting`。它不是 lab1 启动横幅，也不重复初始化全局表；如果严格按"副核只做硬件初始化"要求，可以删掉这行。

### 7.3 双核测试记录

`CPUS=2`：

```text
qemu-system-riscv64 ... -smp 2
hart 1 starting
sh> bench
RESULT avg_fork_wait = 9942
RESULT concurrent_children = 8
PASS: bench

sh> mlfq_test
RESULT mlfq_slices = 3:1 6:1 12:1 24:1
RESULT mlfq_interactive = i:13 bg:52 islice:1
PASS: mlfq

sh> alt
ABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABAB
alt done
```

历史回归（`CPUS=2`）：

```text
hi: user program running, pid=2
TEST-3a PASS: wild write killed (status=-1)
TEST-3b PASS: beyond-sbrk access killed (status=-1)
TEST-4 PASS: OOM returned error after 2029 chunks; existing alloc intact; kernel alive
```

单核默认（`make qemu`，`CPUS=1`）：

```text
sh> bench
RESULT avg_fork_wait = 9694
RESULT concurrent_children = 8
PASS: bench
```

### 7.4 双核下的已知并发注意点

- `cpu_ticks++`、`last_slice_ticks++`、`mlfq_level` 由运行核在 `usertrap` 中写，`schedstat` 可能由另一核读；严格 C 语义下不是完全同步的，当前测试通过，但属于可加固点。
- `need_resched` 是每 CPU 字段；在 A 核 `wakeup` 设置的抢占标志不会自动打断 B 核正在运行的低优先级进程，B 核只能在自己的调度点响应。挑战测试通过，但不是跨核 IPI 级实时抢占。
- `alt` 的双核输出证明两个用户进程可以同时在两个 hart 上推进；`bench`/`mlfq_test` 证明锁和进程表在多核下没有明显破坏。

---

## 八、验证与回归

### 8.1 构建

```bash
make
make qemu                 # CPUS=1
make qemu CPUS=2          # 双核挑战
make dump                 # dump_pagetable
python3 support/inject_uart.py --tree . --script storm.txt
```

### 8.2 测试矩阵

| 测试 | 环境 | 结果 |
| --- | --- | --- |
| `bench` | `CPUS=1` | PASS |
| `bench` | `CPUS=2` | PASS |
| `mlfq_test` | `CPUS=1`/`CPUS=2` | PASS；3/6/12/24 + 交互用例 |
| `alt` | `CPUS=1` | A/B 交错 + `alt done` |
| `alt` | `CPUS=2` | A/B 交错 + `alt done` |
| `hi`/`badaccess`/`memcap` | `CPUS=1`/`CPUS=2` | PASS |
| `make dump` | 单核 | `DUMP-PAGETABLE begin/end` 正常 |
| `inject_uart.py` | 单核 | `boot ok`，0 条 EXPECT 失败 |

`lottery_test`/`stride_test` 适用于 ID 3–7，不适用于 ID 2；且说明书要求份额测试在单核下执行。本学号的策略测试是 `mlfq_test`，不要用彩票/步长断言判断 ID 2 是否完成。

### 8.3 关键实测输出

单核 `bench`：

```text
RESULT avg_fork_wait = 9694
RESULT concurrent_children = 8
PASS: bench
```

双核 `bench`：

```text
RESULT avg_fork_wait = 9942
RESULT concurrent_children = 8
PASS: bench
```

MLFQ：

```text
RESULT mlfq_slices = 3:1 6:1 12:1 24:1
RESULT mlfq_interactive = i:13 bg:52 islice:1
PASS: mlfq
```

单核 `alt`：

```text
AABBBBAAAAAAAAAAAABBBBBBBBBBBBAAAAAAAAAAAAAAAAAAAAAAABBBBBBBBBBBBBBBBBBBBBBBAAAB
alt done
```

双核 `alt`：

```text
ABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABAB
alt done
```

---

## 九、已知取舍与待收尾

### 9.1 已知取舍

1. **`last_slice_ticks` 只在"新时间片开始"时清零**
   与说明书"每次 swtch 前清零"的字面写法不同；理由见 §6.4。它保证 MLFQ 的时间片是累计 CPU 时间，而不是"连续不被抢占的长度"。

2. **新进程从 level 0 开始**
   `fork` 不从父进程继承 `mlfq_level`；`allocproc` 置 0。这样新交互/新命令可以及时获得高优先级；代价是从低优先级进程 fork 的子进程也会回到 level 0。若按传统 MLFQ 继承父级，需要额外设计避免低优先级子进程饥饿。

3. **`setickets` 只记录**
   ID 2 的调度不按票数；`setickets` 仍实现 `n < 1 → -1`、成功存储并返回 0，满足接口。

4. **`kill` 是可选功能**
   已实现；目标进程自己 `exit`，不在 `kill` 中释放其资源。

5. **UART 的 `tx_lock`**
   标准 `sleep(chan, lk)` 需要外部条件锁；UART 原有两段式代码没有锁，补了 `tx_lock`，`uartintr` 在 `wakeup` 前获取它，避免 TX 唤醒丢失。

### 9.2 待收尾

- `lab4-submit` 标签尚未创建；
- `提交-lab4-<学号>.zip` 尚未生成；
- `CPUS` 开关、启动屏障、`alt.c` 已提交（HEAD `7424239`）；当前工作区只有本文 `docs/lab4-notes.md` 未跟踪；
- `proc.h` 仍未自包含 `spinlock.h`（依赖各 `.c` 的包含顺序）；
- `mlfq_test.c` 文件头注释仍写 `mlfq_obs.c` 和 "five children"，实际 `NCHILD=3`，属于注释陈旧；
- 双核统计字段的严格同步、跨核 `need_resched` IPI 尚未处理，属于挑战的可加固点。

---

## 附录 A：关键代码摘录

### A.1 `sleep(chan, lk)`

```c
void sleep(void* chan, struct spinlock* lk) {
  struct proc* p = myproc();

  if (chan == 0)       panic("sleep: zero chan");
  if (!holding(lk))    panic("sleep: lock");

  acquire(&p->lock);
  release(lk);

  p->chan = chan;
  p->preempted = 0;
  p->state = SLEEPING;
  sched();

  p->chan = 0;
  release(&p->lock);
  acquire(lk);
}
```

### A.2 调度器两步法（核心）

```c
int best = -1, best_level = MLFQ_NLEVEL;
for (int n = 0; n < NPROC; n++) {
  int i = (c->rr_idx + 1 + n) % NPROC;
  struct proc* p = &proc[i];

  acquire(&p->lock);
  if (p->state == RUNNABLE && p->mlfq_level < best_level) {
    best = i;
    best_level = p->mlfq_level;
  }
  release(&p->lock);
}
```

### A.3 `usertrap` 的 MLFQ 计数与抢占

```c
if (which_dev == 2) {
  p->cpu_ticks++;
  p->last_slice_ticks++;

  if (p->last_slice_ticks >= mlfq_quantum(p->mlfq_level)) {
    if (p->mlfq_level < MLFQ_NLEVEL - 1)
      p->mlfq_level++;
    p->preempted = 0;
    yield();
  } else if (mycpu()->need_resched) {
    p->preempted = 1;
    mycpu()->need_resched = 0;
    yield();
  }
}
```

### A.4 `schedstat` 的锁与 `copyout`

```c
int found = 0, cpu = 0, slice = 0;
struct proc* cur = myproc();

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
if (copyout(cur->pagetable, cur->sz, ucpu, (char*)&cpu, sizeof(cpu)) < 0)
  return -1;
if (copyout(cur->pagetable, cur->sz, uslice, (char*)&slice, sizeof(slice)) < 0)
  return -1;
return 0;
```

### A.5 `alt.c` 的入口约束

`alt.c` 的 `main()` 必须是文件中的第一个函数；不能把 `run()` 放在前面，否则 `kexec()` 从偏移 0 执行到 `run()`，会挂起。当前实现把 A/B 的循环内联在 `main()` 的两个子进程分支中。

---

## 附录 B：测试命令与现象

```text
# 单核
make qemu
sh> bench                 → PASS: bench
sh> mlfq_test             → PASS: mlfq
sh> alt                   → A/B 交错 + alt done

# 双核挑战
make qemu CPUS=2
sh> bench                 → PASS: bench
sh> mlfq_test             → PASS: mlfq
sh> alt                   → AB 交错 + alt done

# 回归
make dump                 → DUMP-PAGETABLE begin/end
python3 support/inject_uart.py --tree . --script storm.txt
                          → boot ok, EXPECT 失败 0 条
```

`bench` 的 `avg_fork_wait` 是 `time_rdtime` 计数，不是微秒；数量级约 9k–11k，随 QEMU 负载浮动。`mlfq_test` 是 tick 级测试，正常运行约几十秒。

---

## 附录 C：待提交清单

```bash
git add -A
git commit -m "feat(lab4): context switch and scheduling policy"
git tag lab4-submit
git archive --format=zip -o 提交-lab4-2024302111292.zip lab4-submit
```

提交前确认：

- `make qemu` 默认 `CPUS=1`；`make qemu CPUS=2` 用于挑战；
- `lab4-start` 已存在，`lab4-submit` 尚未创建；
- `CPUS`/`main.c`/`alt.c` 已提交（HEAD `7424239`）；当前工作区仅 `docs/lab4-notes.md` 未跟踪；
- `docs/lab4-notes.md` 即本文。
