# lab6 设计笔记（块缓存、写前日志与崩溃一致性）

> 学号 2024302111292
> 个性化参数：`LAB6_REPLACE_POLICY=0`（LRU）、`LAB6_BUF_SLOTS=12`、`LAB6_LOG_BLOCKS=36`
> 派生预算：`LOG_PIN_CAP = LAB6_BUF_SLOTS - 3 = 9`、`OP_MAX_BLOCKS = LOG_PIN_CAP = 9`
> 基线：`lab6-start`；已完成提交：`dc6c669`（阶段一/二）、`af9578b`（阶段三）
>
> 本文按说明书阶段组织：先给出状态与不变式，再说明代码落点，最后统一记录
> 测试证据、思考题答案与已知边界。

---

## 一、总览

| 阶段 | 主要内容 | 代码位置 |
| --- | --- | --- |
| 一 | 睡眠锁、12 槽块缓存、LRU 淘汰、脏块写回、双锁与单例不变式、`bio_selftest` | `kernel/sleeplock.c`、`kernel/buf.h`、`kernel/bio.c` |
| 二 | WAL 四步提交、同块吸收、`LOG_PIN_CAP` 准入、启动重放、`log_selftest` | `kernel/log.c`、`kernel/file.c`、`mkfs/mkfs.c` |
| 三 | MMIO 映射、`SYS_crash_at`、五个断电钩子、六阶段矩阵 | `kernel/vm.c`、`kernel/crash.c`、`kernel/log.c`、`kernel/syscall.c` |
| 四 | `bmap`/`itrunc`/`iput`、目录与路径、文件描述符、磁盘 ELF `exec`、`fstest` | `kernel/fs.c`、`kernel/file.c`、`kernel/sysfile.c`、`kernel/exec.c`、`kernel/proc.c`、`user/fstest.c` |

### 1.1 参数与布局

| 宏 | 取值 | 推导 |
| --- | --- | --- |
| `LAB6_REPLACE_POLICY` | 0（LRU） | 学号 % 4 = 0 |
| `LAB6_BUF_SLOTS` | 12 | 8 + 学号 % 8 = 8 + 4 |
| `LAB6_LOG_BLOCKS` | 36 | 24 + 学号 % 16 = 24 + 12 |
| `LOG_PIN_CAP` | 9 | `min(12 - 3, 36)` |
| `OP_MAX_BLOCKS` | 9 | `min(9, MAXOPBLOCKS=10)` |

`mkfs` 实测输出与超级块：

```text
nmeta 53 (boot, super, log blocks 37, inode blocks 13, bitmap blocks 1) blocks 1947 total 2000
magic=0x10203040 size=2000 nblocks=1947 ninodes=200 nlog=37
logstart=2 inodestart=39 bmapstart=52
```

即：boot 块 0、super 块 1、日志区 2–38（1 个头块 + 36 个数据块）、inode 区 39–51、
位图块 52、数据区 53–1999。

### 1.2 核心不变式

1. 同一 `(dev, blockno)` 在内存块缓存中**至多一个有效槽位**；
2. 槽位的身份（`dev/blockno/valid/refcnt/dirty/last_use`）只在持有 `bcache.lock` 时变更，
   槽位数据只在持有 `b->lock` 时读写；
3. 事务登记过的脏块在提交前 `refcnt > 0`（被 `bpin` 固定），永远不会被选为牺牲槽；
4. 单笔事务登记块数 ≤ `LOG_PIN_CAP = 9`，始终保留 3 个槽位给目录查找、位图扫描与
   `commit()` 搬运；
5. **提交点**是磁盘日志头 `n > 0` 落盘的瞬间：此前的崩溃必然不重放，此后的崩溃必然重放；
6. 重放幂等：日志数据块在提交点之前已完整落盘，重放只是把同一份字节覆盖回原位块。

---

## 二、阶段一：睡眠锁与块缓存

### 2.1 数据结构与两类锁的分工

`struct buf`（`kernel/buf.h`）：

```c
struct buf {
  int valid;         // 数据是否已从磁盘读入
  int disk;          // 磁盘是否占用该 buf（virtio_disk.c 使用）
  int dirty;         // 数据与磁盘不一致
  uint dev, blockno; // 槽位身份
  struct sleeplock lock;
  uint refcnt;
  uint64 last_use;   // LRU 逻辑时钟
  uchar data[BSIZE];
};
```

缓存池（`kernel/bio.c`）：`struct buf buf[LAB6_BUF_SLOTS]` + 全局逻辑时钟 `clock`。
不使用 `param.h` 的 `NBUF = 30`，该宏已删除。

| 锁 | 保护对象 | 能否在其中睡眠 |
| --- | --- | --- |
| `bcache.lock`（自旋锁） | 池内所有槽位的 `dev/blockno/valid/dirty/refcnt/last_use`，以及 `bvictim()` 的选槽过程 | **不能** |
| `b->lock`（睡眠锁） | 单个槽位的数据区 `data[]` 与该槽位的磁盘 I/O；`bwrite`/`brelse` 用 `holdingsleep` 断言 | 能，且必须 |

**为什么等磁盘中断时绝不能持有 `bcache.lock`**：`virtio_disk_rw()` 会 `sleep()` 等待完成中断；
若此时还持有 `bcache.lock`，则：

1. `sleep()` 要求把 CPU 让给调度器，而调度器/其他进程一旦也需要 `bcache.lock`（任何
   `bread` 都会）就会自旋等待；单核下等待者永远得不到 CPU，形成死锁；
2. `sched()` 断言 `mycpu()->noff == 1`（只持有一把锁即 `p->lock`），持有自旋锁时
   中断被 `push_off` 关闭，磁盘完成中断无法到达，I/O 永远完不成。

因此 `bget()` 的做法是：在 `bcache.lock` 下只完成“选槽 + 更新元数据 + `refcnt++`”，
然后**先释放**它，再 `acquiresleep(&b->lock)` 去读盘；脏块写回同样先把 `refcnt` 钉成 1，
释放自旋锁后才发 I/O。

### 2.2 `bget()` 的三条路径

`kernel/bio.c:103`：

```text
bget(dev, blockno)
 ├─ 命中（bfind 找到 refcnt>0||valid 的同名槽）
 │    refcnt++; last_use = ++clock; 释放 bcache.lock; acquiresleep; return
 ├─ 未命中，牺牲槽是干净/未使用
 │    refcnt=1; dev/blockno 换新; valid=0; dirty=0; last_use=++clock;
 │    释放 bcache.lock; acquiresleep; return
 └─ 未命中，牺牲槽是 valid&&dirty
      refcnt=1（钉住，防止被重复选中）
      释放 bcache.lock
      acquiresleep; virtio_disk_rw(b, 1); dirty=0
      重新 acquire(bcache.lock)
        ├─ refcnt > 1：写回窗口内有人又开始用旧块 → refcnt--、放睡眠锁、goto retry
        ├─ bfind(dev, blockno) 命中别的槽 → 释放本槽、放睡眠锁、goto retry
        └─ 否则：换 dev/blockno、valid=0、last_use=++clock，保持 refcnt=1 且持有睡眠锁返回
```

其中 `bfind()` 的命中判据是 `(refcnt > 0 || valid) && dev/blockno 相同`：从未使用过的
槽位是 `dev=0, blockno=0, valid=0, refcnt=0`，不会被误命中；而任何一个曾经交给过调用者的
槽位，要么还有引用，要么已置 `valid=1`，因此判据不会漏掉真正缓存着的块。

### 2.3 单例不变式（说明书 §0.4 第 1 问）

**为什么绝不能有两个副本**：块缓存是磁盘块的唯一内存权威副本。如果 `(dev, bn)` 同时存在
槽 A 和槽 B：

- 进程 P1 通过 A 读到 `data = X`，进程 P2 通过 B 读到 `data = Y`，两者都以为自己持有
  该块的最新内容；
- P1 修改 A 中的位图/inode/目录项并 `log_write(A)`，提交时把 A 的版本写入日志与原位；
- P2 随后修改 B 中的同一块（基于旧的 Y）并 `log_write(B)`，提交时又把 B 的版本写回；
- 最终磁盘上只剩后写的一份，A 中的修改被静默丢弃——表现为“目录项消失”“位图位回退”
  “inode 大小回退”等不一致，且没有任何报错。

**`bget()` 如何保证单例**：查找与占用在同一个 `bcache.lock` 临界区内完成（`bfind` +
`refcnt++`）。两个进程同时未命中时，只能有一个先进入临界区完成“选槽 + 写身份 + `refcnt=1`”；
另一个进入时 `bfind()` 必然看到该槽（`refcnt>0`），从而走命中路径并等待 `b->lock`，不会
再分配第二个槽位。

**写回窗口的二次复核**：脏块写回需要先释放 `bcache.lock`（不能持锁等 I/O），这段窗口里
池子是可变的，所以重新取锁后必须复核两件事，见 2.2 的分支——这正是单例不变式在
“淘汰 + 写回”复合操作上的补丁。

### 2.4 LRU 替换

- 元数据只有一个 64 位 `last_use`；
- 命中时 `btouch(b)`：`b->last_use = ++bcache.clock`；装入新块时同样刷新；
- `bvictim()`（`kernel/bio.c:87`）在 `refcnt == 0` 的槽中取 `last_use` 最小者；
- `binit` 把 `last_use` 清零，因此从未使用过的空槽（`last_use == 0`）总是最先被选中。

这与 FIFO 的区别正是自测第 3 项验证的内容：先按序装入 `A0..A11`，再命中一次 `A0`，
然后装入 `A12`——LRU 淘汰最久未用的 `A1` 并保留 `A0`，FIFO 则会淘汰最早装入的 `A0`。

### 2.5 `bpin` / `bunpin`

```c
void bpin(struct buf* b)   { acquire(&bcache.lock); b->refcnt++; release(&bcache.lock); }
void bunpin(struct buf* b) { acquire(&bcache.lock); b->refcnt--; release(&bcache.lock); }
```

`log_write()` 每登记一个新块就 `bpin` 一次，使 `refcnt ≥ 1`；`bvictim()` 只考虑
`refcnt == 0`，因此这笔未提交事务的脏块在 `commit()` 之前不可能被淘汰写回。
`install_trans(0)` 写完原位块后才 `bunpin`，块重新变为可淘汰。

### 2.6 自测与结果

`bio_selftest()`（`kernel/bio.c:262`，在 `forkret` 首次分支、`fsinit` 之前运行）：

1. 同一块连续两次 `bread`，磁盘读计数 `bio_reads` 只增加 1；
2. 把一块数据标脏后释放，再读入 `LAB6_BUF_SLOTS + 1` 个不同块强制淘汰，重读该块数据完好；
3. 按 2.4 的访问序列验证淘汰顺序为 LRU。

实测启动输出：

```text
bio selftest: 1 PASS same block re-read hits cache
bio selftest: 2 PASS dirty victim written back intact
bio selftest: 3 PASS LRU keeps the recently used block
```

自测使用高端未分配块（800–812、900–912、1000–1011、`FSSIZE-9`），不触碰文件系统元数据区。

---

## 三、阶段二：写前日志

### 3.1 日志头与磁盘结构

```c
struct logheader { int n; int block[LAB6_LOG_BLOCKS]; };   // 4 + 36*4 = 148 < BSIZE
```

- `n == 0`：无已提交事务；`n > 0`：接下来 `n` 个日志数据块
  （`log.start + 1 .. log.start + n`）依次对应原位块 `block[0..n-1]`；
- `mkfs` 按 `LAB6_LOG_BLOCKS + 1` 预留日志区，因此内核与镜像的日志容量一致
  （这是把 `param.h` 的 `LOGBLOCKS`/`NBUF` 删掉、统一改用 `course_sid.h` 的原因）。

### 3.2 四步提交与原子提交点（说明书 §0.4 第 3 问）

```text
事务在缓存中修改 b0..bn-1（log_write 已 bpin）
   │
   ├─(1) write_log()      日志数据块 log.start+1..+n   ← 顺序追加
   │        ⚡ Stage 1：写到一半断电，头 n=0 → 不重放 → 旧内容
   │
   ├─ ⚡ Stage 2：数据已全部落盘、头未写，n=0 → 不重放 → 旧内容
   │
   ├─(2) write_head()     日志头 n>0 落盘               ★ 原子提交点（Commit Point）
   │
   ├─ ⚡ Stage 3：头已为 n>0、尚未安装 → 重放 → 新内容
   │
   ├─(3) install_trans(0) 原位块写回 + bunpin
   │        ⚡ Stage 4：安装到一半 → 重放（幂等）→ 新内容
   │
   ├─ ⚡ Stage 5：全部安装完、头未清 → 幂等重放 → 新内容
   │
   └─(4) n=0; write_head() 清空头
```

**创建新文件至少涉及的三类元数据块**（以 `open(O_CREATE|O_RDWR)` 后写入为例）：

1. **位图块**（`bmapstart`）：`balloc` 置位，标记新数据块已分配；
2. **inode 块**（`IBLOCK`）：新文件的 `dinode`（type/nlink/size/addrs）与父目录
   inode 的大小更新；
3. **父目录的数据块**：`dirlink` 写入的新 `dirent`。

**若写完其中两块后断电会怎样**：

- 位图块与 inode 块已写、目录数据块未写：重启后 inode 已分配（`type==T_FILE`,
  `nlink==1`）却没有任何目录项指向它。`fsinit` 的 `ireclaim` 只回收
  `type!=0 && nlink==0` 的 inode，这种“有链接但不可达”的 inode 会被永久泄漏；
- 目录数据块已写、新文件 inode 块未写：目录项 `inum` 指向一个 `type==0` 的空闲 inode。
  之后 `namei` 返回该 inode，`ilock` 读到 `type==0` 直接
  `panic("ilock: no type")`；若该 inode 又被 `ialloc` 分配给另一个文件，还会出现
  “两个名字共享一个 inode”的串写。

### 3.3 `begin_op()` 准入与 `LOG_PIN_CAP`（思考题 3）

```c
#define LOG_PIN_CAP (LAB6_BUF_SLOTS - 3)   // 9
#define OP_MAX_BLOCKS LOG_PIN_CAP          // 9

if (log.committing ||
    log.lh.n + (log.outstanding + 1) * OP_MAX_BLOCKS > LOG_PIN_CAP)
    sleep(&log, &log.lock);
else
    log.outstanding++;
```

本学号 `LAB6_BUF_SLOTS = 12` 小于 `LAB6_LOG_BLOCKS = 36`。如果 `begin_op()` 按日志容量
放行并发事务，那么内存中被 `bpin` 固定的脏块可能超过 12 个；此时所有槽位
`refcnt > 0`，任何 `bread()` 都找不到牺牲槽，只能
`panic("bget: no buffers")`。`LOG_PIN_CAP = 9` 预留 3 个槽给目录查找、位图扫描和
`commit()` 搬运，从源头上保证固定块数不超过池容量。

**为什么不能强驱一个 `refcnt > 0` 的槽位**：`refcnt > 0` 表示还有进程持有该槽的指针
（正在读写 `data[]` 或已 `bpin`）。强行复用会：

- 让持有者的 `b->data` 突然变成另一个块的内容，后续写回把错误数据写进新块；
- 让 `bpin` 固定的未提交块被写回原位，破坏 WAL 的原子性（见 3.5）；
- 让 `brelse` 递减的是别人的引用计数，引用计数彻底失衡。

所以 `bget` 的正确反应是 `panic` 而不是“强驱”；而 `LOG_PIN_CAP` 的职责就是让这种
情况在正常负载下不发生。

### 3.4 `log_write()` 的合并吸收（思考题 1）

**随机写变成了什么写**：把“分散在磁盘各处的原位块随机写”变成“日志区里按登记顺序的
连续顺序写”，并且只在提交点写一次日志头、提交后批量回写原位。顺序写减少了寻道/随机
I/O，也让“一次事务”成为一个可原子判定的整体。

**为什么同一位图块/目录块多次修改不会耗尽槽位**：`log_write()` 在 `log.lock` 下线性
扫描 `log.lh.block[0..n-1]`，命中已有块号就复用原下标并直接返回，既不占用新槽位，也
不重复 `bpin`；只有首次出现的块才 `bpin` 并追加。于是“同一事务内改同一块 100 次”始终
只占 1 个日志槽位，且提交时写回的是这块的最终内容。

### 3.5 绝不允许提前原位回写（思考题 2）

**反例**：事务要创建文件 `x` 并写入数据，登记了位图块 `B`、inode 块 `I`、父目录数据块
`D`。假设在提交点之前，`bget()` 因为“没有空闲槽位”选中了已修改的 `I` 并把旧脏数据
写回原位：

- 若此时断电：`I` 在磁盘上已经是“新文件 inode（type/nlink/addrs 已就绪）”，但 `B` 和
  `D` 还是旧状态——位图没标记数据块已用、目录里没有 `x`。重启后 `recover_from_log`
  看不到已提交事务（头 `n=0`），会正确地“什么都不做”，但这个提前写回已经让磁盘处于
  不一致状态：inode 已分配却不可达，块被永久泄漏。
- 更糟的顺序是先写回 `D`：目录项指向新 inum，而 `I` 仍是空闲 inode（`type==0`），
  重启后打开该路径会 `panic("ilock: no type")`；如果该 inode 被重新分配，还会出现
  两个目录项共享同一 inode 的串写。

**阻止它的两个配合点**：

1. `log_write()` 里对每个新登记块调用 `bpin(b)`，使 `refcnt ≥ 1`；`bvictim()` 只考虑
   `refcnt == 0` 的槽，因此固定块在提交前不可能被选中；
2. `begin_op()` 用 `LOG_PIN_CAP` 限制在途事务的登记块总数，保证 `bpin` 的块数始终小于
   槽位数，因而 `bget()` 永远有干净的周转槽，不会被迫挑已固定的脏块。

真正解除固定的是 `commit()` → `install_trans(0)` 里的 `bunpin(dbuf)`——它在原位块写回
之后才执行，顺序不可颠倒。

### 3.6 启动重放与幂等性

`recover_from_log()`（`kernel/log.c:131`）：

```c
read_head();
if (log.lh.n < 0 || log.lh.n > LAB6_LOG_BLOCKS) panic("bad log header");
if (log.lh.n > 0) {
    install_trans(1);   // 只读日志、写原位，不 bunpin
    log.lh.n = 0;
    write_head();       // 清头
}
```

- 恢复阶段没有 `bpin` 过任何块，所以 `install_trans(1)` 不调用 `bunpin`；
- 幂等性来源：日志数据块在提交点之前已完整落盘，重放只是把同一份字节覆盖回原位块，
  连续重放任意多次结果相同；Stage 4/5 的“部分安装”因此都能被一次重放修正。

### 3.7 单文件最大容量

`kernel/fs.h`：`NDIRECT = 12`、`NINDIRECT = BSIZE / sizeof(uint) = 1024 / 4 = 256`、
`addrs[NDIRECT + 1]`（12 个直接块 + 1 个一级间接块）：

```text
最大逻辑块数 = 12 + 256 = 268 块
最大字节数   = 268 × 1024 = 274432 B = 268 KB
```

`bmap()` 在 `bn < 12` 时直接用 `addrs[bn]`；`12 ≤ bn < 268` 时读
`addrs[NDIRECT]` 指向的间接块，用 `a[bn - NDIRECT]` 寻址，新增映射时对间接块调用
`log_write(bp)`，把“间接块本身的修改”也纳入同一事务。

### 3.8 自测与结果

`log_selftest()`（`kernel/log.c:295`，`fsinit` 之后运行）：在同一笔事务内对同一测试块
连续 `log_write` 5 次，断言 `log.lh.n == 1`；`end_op()` 提交后驱逐缓存再读盘，验证
落盘内容是最后一次写入（全 4）。

```text
log selftest: PASS 5 log_write -> n=1, committed content ok
```

---

## 四、阶段三：六阶段受控断电

### 4.1 接线

- **MMIO**：`kvmmake()` 增加 `TEST_DEVICE_PA = 0x100000` 的恒等映射（`PTE_R|PTE_W`）；
  否则 `crash_at()` 的 store 会触发 S 态页错误（`scause=15`），复位写不出去。
- **系统调用**：`SYS_crash_at = 27` 在 `syscall.c` 注册到 `sys_crash_at`；
  `defs.h` 声明 `crash_at()` / `crash_should_fire()`。
- **驱动适配**：`crash.c` 使用 `printk` 与两参 `argint(0, &stage)`，并加入 `OBJS`。
- **钩子**（`kernel/log.c`）：Stage 1 在 `write_log()` 循环内（208-209）；Stage 2/3/5 在
  `commit()`（217-218、221-222、225-226）；Stage 4 在 `install_trans()`（97-98）。

### 4.2 延迟武装

- `crash_at(0)`：立即向测试设备写 `0x7777`，整机热复位（磁盘镜像保留）；
- `crash_at(1..5)`：只设置 `armed_crash_stage = stage` 并返回，等下一次文件系统写事务
  进入 `log.c` 的对应位置时，`crash_should_fire(stage)` 为真再复位。

这样用户程序在 `crash_at(stage)` 之后紧接着发起的 `write()` 才是“被断电的那笔事务”。

### 4.3 六阶段矩阵（实测）

| 阶段 | 断电点 | 重启时头 | 恢复动作 | `cat crashfile` |
| :---: | --- | :---: | --- | --- |
| 0 | `begin_op` 之前 | n=0 | 不重放 | `OLD-CONTENT` |
| 1 | `write_log()` 写一半 | n=0 | 不重放 | `OLD-CONTENT` |
| 2 | `write_log()` 完成、头未写 | n=0 | 不重放 | `OLD-CONTENT` |
| 3 | 头落盘后、安装前 | n=2 | 重放 2 块 | `STAGE-3-COMMITTED` |
| 4 | 原位安装一半 | n=2 | 幂等重放 2 块 | `STAGE-4-COMMITTED` |
| 5 | 安装完成、头未清 | n=2 | 幂等重放 2 块 | `STAGE-5-COMMITTED` |

被断电的事务是对 `crashfile` 的 18 字节写入（偏移 12），涉及数据块与 inode 块共 2 块，
因此 `header.n == 2`；Stage 3/4/5 重启时打印：

```text
recovering tail 0 dst 253
recovering tail 1 dst 40
```

（`dst 253` 是 `crashfile` 的数据块，`dst 40` 是 inode 块；块号随镜像布局而定。）

### 4.4 为什么 Stage 4 钩子要限定 `recovering == 0`

`install_trans()` 同时被正常提交和启动重放调用。如果恢复路径也检查 Stage 4，那么一次
“上次断电在 Stage 4”的重启会在重放到一半时再次断电，永远无法完成恢复。因此钩子只在
`recovering == 0`（正常提交）时生效，恢复路径必须能一次跑完。

---

## 五、阶段四：inode、路径、文件描述符与 ELF `exec`

### 5.1 `bmap`：直接块与一级间接块

`kernel/fs.c:388`：

- `bn < 12`：读 `addrs[bn]`，为 0 则 `balloc` 并更新 `addrs[bn]`；
- `12 ≤ bn < 268`：`addrs[NDIRECT]` 为 0 时先 `balloc` 一个间接块；`bread` 间接块后
  检查 `a[bn-12]`，为 0 则 `balloc` 数据块、写入并 `log_write(bp)`（间接块修改必须
  进同一事务）；最后 `brelse` 并返回物理块号；
- 超出 `MAXFILE` 时 `panic("bmap: out of range")`（`writei` 另有 `MAXFILE*BSIZE` 上限
  检查）。

### 5.2 `itrunc` 与 `iput` 的延迟回收

`itrunc()`（`kernel/fs.c:429`）：释放 12 个直接块；若有间接块，`bread` 后逐一 `bfree`
其中 256 个非零数据块，`brelse` 后再 `bfree` 间接块自身；最后 `size = 0` 并 `iupdate`。

`iput()`（`kernel/fs.c:323`）的延迟回收机制：

```c
int last = (ip->ref == 1 && ip->valid && ip->nlink == 0);
uint dev = ip->dev, inum = ip->inum;      // ref-- 前捕获，防止槽位被 iget 复用
if (last) { acquiresleep(&ip->lock); ... itrunc(ip); ip->valid = 0; ... }
ip->ref--;
if (last) ifree(dev, inum);               // 磁盘 dinode 的 type 清零
```

只有 `ref == 1 && valid && nlink == 0`（即最后一个内存引用、且文件已被 unlink）时才真正
回收；否则仅递减引用计数。

**“先 open、再 unlink、后继续读写”时 `sys_unlink` 与 `fileclose → iput` 如何配合**：

1. `sys_unlink` 在事务内清掉目录项、`ip->nlink--`、`iupdate`；此时 `ip->ref > 1`
   （`struct file` 还持有），`iput` 只递减引用，**不释放数据块**；
2. 用户继续用 fd 读写，`fileread/filewrite` 通过 `f->ip` 访问，数据仍然有效；
3. 最后一次 `close` → `fileclose` 递减 `ftable` 引用，归零后在
   `begin_op/end_op` 内 `iput(ip)`；此时 `ref == 1`、`nlink == 0`，进入 `last` 分支：
   `itrunc` 释放全部直接/间接数据块，`ifree` 把 dinode 的 type 清零。

`fstest` 第 2 项验证的正是这条链路：unlink 后仍能读回并追加写，两个名字都删掉后
新 `open` 失败，直到 `close` 才完成回收。

### 5.3 `namex` 路径解析与加锁顺序

`kernel/fs.c:641`：

- 以 `/` 开头从根目录 `iget(ROOTDEV, ROOTINO)` 起步，否则 `idup(myproc()->cwd)`；
- 每轮 `ilock(ip)` 校验 `type == T_DIR`（并拒绝 `nlink == 0` 的已删除目录）；
- `nameiparent && *path == '\0'` 时 `iunlock` 并返回父目录；
- 否则 `dirlookup(ip, name, 0)` 取得下一级（**不加新 inode 的睡眠锁**，避免父子目录
  锁重入死锁），`iunlockput(ip)` 后再进入下一轮。

### 5.4 `kexec` 的 `bad:` 回滚清单

`kernel/exec.c:139`：

1. 若 `pagetable` 已创建：`proc_freepagetable(pagetable, sz)`，释放已分配的物理页与
   页表页；
2. 若 `ip != 0`：`iunlockput(ip)` 放掉 inode 引用；
3. 调用 `end_op()` 关闭事务（若已执行过 `end_op`，`ip` 已置 0，不会重复关闭）。

任何一步失败都不会泄漏物理页、inode 引用或半开事务；`fstest`/`cowtest` 中的非法 exec
路径（`cowtest` 的 invalid pointers 用例）验证了失败后内核仍然存活。

### 5.5 `forkret()` 的启动上下文

`main()` 在 `scheduler()` 之前运行，此时 `myproc() == 0` 且关中断；`fsinit` →
`readsb`/`initlog` → `bread` → `sleep` 会立刻 `panic("sched locks")`。因此：

- `main()` 只做静态初始化：`binit/iinit/fileinit/virtio_disk_init`；
- `fsinit(ROOTDEV)` 放在首个进程 `forkret()` 的 `first == 1` 分支：`release(&p->lock)`、
  `intr_on()` 之后调用，此时有进程上下文、能睡眠、能收磁盘中断；
- 随后 `p->cwd = namei("/")`，再由 `/init` 打开 `/console` 并 `dup` 出 fd 0/1/2，
  最后 `exec("sh")` 进入 `sh>`（说明书允许“在 `/console` 设备节点上打开 fd 0/1/2”
  这一方式）。

`kexec` 的用户栈装配复用 lab5：`LAB3_GUARD_PAGES` 页无 `PTE_U` 的栈下保护页 + 1 页
可读写栈，`argv[]` 字符串与指针数组按 16 字节对齐压栈。

### 5.6 `fstest` 与覆盖

`user/fstest.c` 覆盖说明书要求的四类：

1. 创建 / 写入 / `fstat`（type、nlink、size、ino）/ 重读逐字节比对；
2. `link` + `unlink`，含“先 open、再 unlink、后继续读写并 close 延迟释放”；
3. 16 KB 文件（跨 12 KB 直接块边界，覆盖一级间接块），连续 3 轮创建/校验/删除；
4. `mkdir`/`chdir` 嵌套路径、非空目录禁止 `unlink`、`.`/`..` 禁止 `unlink`。

实测：

```text
FSTEST 1 PASS: create/write/fstat/re-read
FSTEST 2 PASS: link/unlink + open-then-unlink delayed free
FSTEST 3 PASS: 16KB indirect blocks, 3 create/verify/unlink rounds
FSTEST 4 PASS: mkdir/chdir nesting, non-empty dir protected
FSTEST PASS: all checks passed
```

---

## 六、测试证据汇总

### 6.1 启动自测

```text
kref selftest: PASS free=32693 shared=0
bio selftest: 1 PASS same block re-read hits cache
bio selftest: 2 PASS dirty victim written back intact
bio selftest: 3 PASS LRU keeps the recently used block
log selftest: PASS 5 log_write -> n=1, committed content ok
```

### 6.2 课程测试与回归

| 测试 | 结果 |
| --- | --- |
| `fsstress` | `T1 PASS: concurrent rw + link/unlink consistent` |
| `cowtest` | `T5-4 PASS`（含 exec 与非法指针用例） |
| `zerocopy` / `cowpair` | `T5-1 PASS` / `T5-2 PASS` |
| `echo hi` | `T5-3 PASS: argc=2 argv[0]=echo aligned` |
| `bench` | `PASS`（avg_fork_wait、concurrent_children=8） |
| `memcap` / `badaccess` | `TEST-4 PASS` / `TEST-3a/3b PASS` |
| `inject_uart.py` | `boot ok`，EXPECT 失败 0 条 |
| `crashtest 0..5` | 0/1/2 → `OLD-CONTENT`；3/4/5 → `STAGE-N-COMMITTED` |

### 6.3 构建

`make clean && make fs.img && make` 通过，除 linker 的
`LOAD segment with RWX permissions` 提示外无告警；`mkfs` 输出
`nmeta 53 (boot, super, log blocks 37, inode blocks 13, bitmap blocks 1)`。

---

## 七、已知边界与取舍

1. **并发度**：本学号 `OP_MAX_BLOCKS = LOG_PIN_CAP = 9`，`begin_op` 的准入条件
   （`lh.n + (outstanding+1)*9 > 9`）使文件系统事务基本串行化。这是 12 个缓存槽与
   36 块日志容量共同决定的正确性优先选择，`fsstress` 仍能通过。
2. **自测占用高端块**：`bio_selftest` 在 `fsinit` 之前直接读写 800–812、900–912、
   1000–1011、`FSSIZE-9`。在当前镜像上这些块空闲；若同一镜像被长期使用且文件增长到
   这些块，需要把 `LAB6_SELFTEST` 置 0 或调整测试区域。
3. **`/init` 与 `/sh`**：首个进程是 `/init`，由它打开 `/console` 并 `exec("sh")`；
   与说明书“在 `forkret` 中绑定 fd 0/1/2”等价（说明书给了 `/console` 备选方案），
   并保留了 `sh` 退出后自动重启的能力。
4. **`objcopy -S`**：用户程序链接后精简（`fstest` 41304 → 12984 字节），减小镜像占用；
   内核未精简，内核调试符号保留。
5. **Makefile 无头文件依赖**：修改 `course_sid.h`/`param.h`/`defs.h` 后需要
   `make clean` 才能确保全部重编。
6. **`vmtest` 缺失**：说明书回归清单中的 lab3 `vmtest` 在仓库与 git 历史中都不存在，
   当前回归覆盖 `badaccess`/`memcap`；若需要 `vmtest` 应单独补充程序。

---

## 八、设计问题速查

| 问题 | 答案位置 |
| --- | --- |
| 块缓存为什么不能有两个副本、`bget` 如何保证单例 | §2.3 |
| `bcache.lock` 与 `b->lock` 的分工、为何不能持自旋锁等中断 | §2.1 |
| WAL 的原子提交点、三类元数据块、断电反例、单文件容量 | §3.2、§3.5、§3.7 |
| WAL 把随机写变成什么写、同块多次修改为何不耗槽 | §3.4 |
| `bget` 为何不能把事务内脏块提前写回、靠哪两个函数阻止 | §3.5 |
| 槽位全被固定时为何不能强驱、`LOG_PIN_CAP` 的作用 | §2.5、§3.3 |
| `fsinit` 为何必须在 `forkret` 而不能在 `main` | §5.5 |
| open 后被 unlink 的延迟回收链路 | §5.2 |
| `kexec` 失败时的 `bad:` 回滚清单 | §5.4 |
