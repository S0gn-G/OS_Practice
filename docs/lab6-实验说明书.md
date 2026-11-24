# 实验 6：文件系统（块缓存、写前日志与崩溃一致性）

V3 版本（2026-11-11）。配套增量包：lab6-v2-20261111.zip。

在前五个实验中，用户程序由构建脚本编译为平铺二进制（flat binary）并经 kernel/userimg.S 静态内嵌进内核镜像，内核关闭电源后所有运行期状态随即丢失。本实验为内核接入持久化外部块设备——由宿主机工具 mkfs 格式化生成的虚拟磁盘镜像 fs.img。你需要在 VirtIO 磁盘驱动之上自底向上构建完整的文件系统协议栈：第一层是支持睡眠锁（Sleeplock）与个性化替换策略的块缓存（Buffer Cache）；第二层是保障多块元数据更新崩溃原子性的写前日志（Write-Ahead Logging，简称 WAL）及六阶段受控断电恢复；第三层是索引节点（Index Node，简称 inode）、一级间接块映射、目录项查找与逐级路径解析；第四层是打开文件表、文件描述符系统调用以及从磁盘动态解析可执行与可链接格式（Executable and Linkable Format，简称 ELF）程序映像的 exec("/sh")。

你在 lab0 任务一绘制的 echo hi 控制流图包含 exec 从磁盘读取程序映像的数据通路，本实验要求打通该持久化加载路径。

改造前请先执行 git tag lab6-start 标记基线。若改造过程中前序实验功能出现异常，可对比 lab5-submit 定位差异；调试受阻时请先对照第 3 节排查表自查。

## 0. 开始之前

### 0.1 合并增量包与硬件通路接线

按包内《合并说明.md》解压 lab6-v2-20261111.zip 后，依次完成以下合并与硬件接线步骤：

拷贝磁盘格式与接口事实头文件：将 gifts/kernel/ 下的 fs.h、spinlock.h、sleeplock.h、virtio.h、elf.h、file.h、syscall.h 及只读驱动 virtio_disk.c 拷入 kernel/（其中 syscall.h 在 lab5 的 SYS_pmc = 26 基础上新增 SYS_crash_at = 27）。

更新用户态系统调用声明与镜像制作工具：用 gifts/user/user.h、gifts/user/usys.pl 覆盖 user/ 下同名文件；创建 mkfs/ 目录并将 gifts/mkfs/mkfs.c 拷入 mkfs/mkfs.c。mkfs.c 直接包含 kernel/course_sid.h 读取你的 LAB6_LOG_BLOCKS 参数，确保宿主机生成的 fs.img 磁盘布局与内核日志区大小严格一致。

接入断电注入驱动、可选参考脚手架与课程测试：

将 support/crash.c 拷入 kernel/crash.c；

将 support/tests/ 下的 fsstress.c、cat.c、crashtest.c 拷入 user/，将 support/tests/crashmap.md 拷入 doc/lab6/crashmap.md；

可选参考脚手架：为降低单次实验跨多层子系统的编码跨度，support/scaffold/ 提供了带 TODO(lab6) 核心填空说明的 sleeplock.c、fs.c、file.c、sysfile.c。你可以将其拷入 kernel/ 后专注补齐核心机制，也可以对照接口约定独立从零编写。

更新 Makefile 构建与挂载规则：参照 gifts/Makefile.upgrade 完成两处修改：

第一处：紧接在原有 UPROGS 定义行之后（须位于 kernel/userimg.S: 规则之前）追加 UPROGS += fsstress cat crashtest；

第二处：删除前序实验为 inject_uart.py 临时占位的全零 fs.img:（dd if=/dev/zero）规则，并入 gifts/Makefile.upgrade 中的 QEMUOPTS_FS（含 -global virtio-mmio.force-legacy=false 与 bus=virtio-mmio-bus.0）、精简 ELF 生成规则 user/_% 及 mkfs/mkfs 构建规则。

补齐两处硬件地址映射与外部中断接线（必做前置项）： 你在 lab3 编写的内核页表与平台级中断控制器（Platform-Level Interrupt Controller，简称 PLIC）仅接入了串口 UART0，尚未接入磁盘与断电复位设备。对照 gifts/virtio-deps.md 检查并补齐：

内核页表内存映射输入输出（Memory-Mapped Input/Output，简称 MMIO）映射（kernel/vm.c:kvminit）：新增 VIRTIO0（物理地址 0x10001000，大小 PGSIZE，权限 PTE_R | PTE_W）和 SiFive 测试复位设备 TEST_DEVICE_PA（物理地址 0x100000，大小 PGSIZE，权限 PTE_R | PTE_W）的恒等映射。若遗漏此步，首条读写磁盘寄存器或触发 crash_at 的指令将直接引发 S 态页错误。

PLIC 磁盘中断使能与分发（kernel/trap.c）：在 plicinit() 中设置 *(uint32 *)(PLIC + VIRTIO0_IRQ * 4) = 1；在 plicinithart() 的 PLIC_SENABLE(hart) 位图中并入 (1 << VIRTIO0_IRQ)（VIRTIO0_IRQ = 1）；在 devintr() 的外部中断分支中新增 else if (irq == VIRTIO0_IRQ) virtio_disk_intr();。若遗漏此步，进程发起磁盘读写睡眠后将因收不到完成中断而永久挂起。

执行 make clean && make fs.img，确认终端输出 nmeta ... (boot, super, log blocks ...) 且无编译告警，随后提交基线并打上 lab6-start 标签：

git add -A && git commit -m "lab6 pack merged (v2-20261111)" && git tag lab6-start

### 0.2 磁盘物理布局与起点差异自查

磁盘按 BSIZE = 1024 字节划分为定长块。mkfs 生成的 fs.img（总计 FSSIZE = 2000 块）从低块号向高块号依次排列如下：

块 0 块 1 块 2 .. 2+nlog-1 inodestart .. bmapstart 数据块区 .. 1999
┌──────────┬──────────┬───────────────────────────┬────────────────────────┬────────────┬──────────────────┐
│ boot 保留│ super 块 │ WAL日志区(1 头块 + L 数据)│ dinode 数组区(每块 16个)│ 空闲位图块 │ 文件与目录数据块 │
└──────────┴──────────┴───────────────────────────┴────────────────────────┴────────────┴──────────────────┘

超级块（struct superblock，块 1）：记录总块数 size、数据块数 nblocks、索引节点总数 ninodes、日志区总块数 nlog = LAB6_LOG_BLOCKS + 1（含 1 个日志头块与 LAB6_LOG_BLOCKS 个日志数据块）、日志起始块号 logstart = 2、索引节点起始块号 inodestart 及位图起始块号 bmapstart。

分层架构与起点差异：对照下表梳理 lab5 结束时的内核状态与本实验的分层改造目标：

| 内核层次 | lab5 结束时的状态 | 本实验改造目标 |

| --- | --- | --- |

| 块设备与缓存层（virtio_disk.c、bio.c） | 无外部存储驱动，无块缓存与睡眠锁 | 接入 VirtIO 磁盘中断通路；实现睡眠锁与 LAB6_BUF_SLOTS 槽位块缓存，按 LAB6_REPLACE_POLICY 淘汰非固定槽位 |

| 事务日志层（log.c、crash.c） | 无崩溃一致性保护，无受控断电机制 | 实现 WAL 四步提交协议、同事务重复写吸收、启动重放 recover_from_log() 及 Stage 0..5 断电恢复验证 |

| 索引节点与路径层（fs.c） | 无位图、无 inode、无目录结构 | 实现位图分配 balloc/bfree、直接与一级间接块映射 bmap、截断释放 itrunc/iput、目录与路径解析 namei |

| 文件描述符层（file.c、sysfile.c） | sys_read/sys_write 仅硬编码读写串口 fd 0/1/2 | 建立全局打开文件表 ftable 与每进程 p->ofile[NOFILE]、p->cwd；实现 open/read/write/close/fstat/dup/link/unlink/mkdir/chdir |

| 程序加载层（proc.c:kexec、forkret） | 从内核只读段的 _uprog_table 平铺二进制表加载程序 | 在首个进程 forkret() 中初始化文件系统并绑定控制台 fd 0/1/2；kexec 通过 namei 打开磁盘 ELF 文件并按段加载 |

### 0.3 个性化参数与缓存/日志协同约束（必读）

你的个性化参数定义在 kernel/course_sid.h 中，具体取值与工程约束如下表所示：

| 参数宏 | 取值公式 | 语义与实现要求 |

| --- | --- | --- |

| LAB6_REPLACE_POLICY | 学号 % 4 | 块缓存未命中且无空闲槽位时的淘汰策略（候选集合仅限 b->refcnt == 0 的槽位）：0 = 最近最少使用（LRU），1 = 先进先出（FIFO），2 = 时钟二次机会（CLOCK），3 = 最不经常使用（LFU） |

| LAB6_BUF_SLOTS | 8 + 学号 % 8 | 块缓存池的总槽位数（取值范围 8..15），严禁在 bio.c 中使用 param.h 的 NBUF = 30 |

| LAB6_LOG_BLOCKS | 24 + 学号 % 16 | 磁盘日志区可容纳的最大日志数据块数（取值范围 24..39，不含日志头块；日志区总块数为 LAB6_LOG_BLOCKS + 1） |

> **【重要】 LAB6_BUF_SLOTS（8..16）小于 LAB6_LOG_BLOCKS（24..39）时的协同准入约束： 在写前日志协议中，事务在 begin_op() 与 end_op() 之间通过 log_write(b) 修改的每一个脏块，都必须调用 bpin(b) 递增 b->refcnt 将其固定在内存块缓存中，严禁在事务提交前被 bget() 选作牺牲槽位提前写回磁盘原位。 请注意：你的缓存总槽位数 LAB6_BUF_SLOTS 仅有 8..16 个，小于磁盘日志容量 LAB6_LOG_BLOCKS（24..39）。若 begin_op() 直接按 LAB6_LOG_BLOCKS 放行并发事务，一旦内存里被 bpin 固定的脏块总数达到 LAB6_BUF_SLOTS，后续任何 bread() 调用都会因找不到 refcnt == 0 的槽位而触发 panic("bget: no buffers")！**

统一工程协同规则：

在 log.c 与 file.c 中定义缓存固定上限与单次操作预算：

#define LOG_PIN_CAP ((LAB6_BUF_SLOTS - 3 < LAB6_LOG_BLOCKS) ? (LAB6_BUF_SLOTS - 3) : LAB6_LOG_BLOCKS)
#define OP_MAX_BLOCKS ((LOG_PIN_CAP < MAXOPBLOCKS) ? LOG_PIN_CAP : MAXOPBLOCKS)

始终预留至少 3 个非固定缓存槽位供目录查找、位图扫描及 commit() 搬运日志块周转使用。

在 begin_op() 中，当处于提交中（log.committing）或“当前已登记日志块数 + 并发活跃事务预留块数 > LOG_PIN_CAP”时，调用 sleep(&log, &log.lock) 等待前序事务提交释放槽位。

对于 LAB6_BUF_SLOTS == 8（即 学号 % 9 == 0）的同学，此时 LOG_PIN_CAP = 5、OP_MAX_BLOCKS = 5，常规公式 ((OP_MAX_BLOCKS - 4) / 2) * BSIZE 计算结果为 0：在 filewrite() 循环中须改为按单块边界切分（每次最多写入 BSIZE - (f->off % BSIZE) 字节，单笔子事务至多涉及 1 个位图块、1 个一级间接块、1 个数据块与 1 个 inode 块共 4 块 <= 5），避免写长度归零陷入死循环（support/scaffold/file.c 已内置该边界处理）。

### 0.4 动手前必须回答的三个设计问题（写入设计笔记）

块缓存的单例不变式：为什么同一个磁盘块 (dev, blockno) 在内存块缓存中绝不能同时存在两个副本？若两个进程在未命中时并发分配了两个槽位缓存同一块，后续交替读写会导致什么数据错误？你的 bget() 如何利用自旋锁保证单例性？

两类锁的职责分工：全局自旋锁 bcache.lock 与每个缓存块的睡眠锁 b->lock 各自保护哪些字段？为什么等待磁盘中断期间绝对不能持有 bcache.lock？

写前日志的原子提交点与多级索引容量：创建一个新文件至少需要修改磁盘上的哪三类元数据块？若写完其中两块后断电，文件系统会出现什么不一致？画出 commit() 四步落盘时序图并标出“原子提交点（Commit Point）”；同时根据 fs.h 中 NDIRECT = 12 与 NINDIRECT = BSIZE / sizeof(uint) 推算单个文件的最大字节容量。

## 1. 分阶段任务指引

### 阶段一：睡眠锁、块缓存与个性化替换策略

目标：完成 kernel/sleeplock.c、kernel/buf.h 与 kernel/bio.c，打通 VirtIO 磁盘读写通路，使缓存池严格受 LAB6_BUF_SLOTS 约束并按 LAB6_REPLACE_POLICY 驱逐脏块与干净块。

依次完成以下四个设计要点：

实现睡眠锁（kernel/sleeplock.c）：

acquiresleep(struct sleeplock *lk)：获取保护锁状态的内部自旋锁 lk->lk，在 while (lk->locked) 循环中调用 sleep(lk, &lk->lk) 让出处理器（sleep 内部原子释放 lk->lk 并在被唤醒后重取），跳出循环后置 lk->locked = 1、lk->pid = myproc()->pid 并释放 lk->lk。

releasesleep(struct sleeplock *lk)：获取 lk->lk，清零 lk->locked 与 lk->pid，调用 wakeup(lk) 唤醒等待进程后释放 lk->lk。

定义块缓存结构（kernel/buf.h）： 每个缓存槽位 struct buf 至少包含：有效标志 int valid（数据是否已从磁盘读入）、磁盘交互标志 int disk（供 virtio_disk.c 内部使用）、设备号 uint dev、块号 uint blockno、引用计数 uint refcnt、脏标志 int dirty、睡眠锁 struct sleeplock lock、数据区 uchar data[BSIZE]，以及你的 LAB6_REPLACE_POLICY 所需的替换元数据字段。

bget(uint dev, uint blockno) 的命中、淘汰与写回逻辑：

第一步（查重命中）：获取 bcache.lock，扫描 bcache.buf[0 .. LAB6_BUF_SLOTS - 1]。若找到匹配 (dev, blockno) 的槽位，递增 b->refcnt++，按策略更新“命中”元数据，立即释放 bcache.lock，随后调用 acquiresleep(&b->lock) 并返回 b。

第二步（未命中选牺牲槽位）：若未命中，在所有满足 b->refcnt == 0 的槽位中按你的 LAB6_REPLACE_POLICY 选出牺牲槽位（若所有槽位 refcnt > 0，触发 panic("bget: no buffers")）：

0（LRU）：维护全局递增逻辑时钟 clock；每次命中与未命中装入时均更新 b->last_use = ++clock，淘汰时选 last_use 最小者（若存在从未使用的空槽优先使用）。

1（FIFO）：维护全局入队序号 fifo_seq；仅在未命中装入新块时设置 b->seq = ++fifo_seq，缓存命中时绝不更新 b->seq，淘汰时选 seq 最小（最早装入）者。

2（CLOCK）：维护环形扫描指针 hand 与引用位 b->ref_bit；命中与装入时置 b->ref_bit = 1；淘汰时从 hand 起循环检查 refcnt == 0 的槽位——若 ref_bit == 1 则清零并推进 hand 给二次机会，若 ref_bit == 0 则选中该槽并将 hand 移至下一槽。

3（LFU）：维护访问频次 b->freq 与平局时间戳 b->stamp；装入新块时置 b->freq = 1，每次命中递增 b->freq++，淘汰时选 freq 最小者（频次相同时淘汰 stamp 更早者）。

第三步（脏块淘汰前必须先同步写回原盘块）： 若选中的牺牲槽位带有脏标志（b->valid && b->dirty），绝不能直接覆写其块号和数据！必须在持有 bcache.lock 时先将该槽位的旧块身份保存好并置 b->refcnt = 1（防止释放自旋锁写盘期间被其他核重复选中），释放 bcache.lock、获取 acquiresleep(&b->lock)，调用 virtio_disk_rw(b, 1) 将旧脏数据写回原磁盘位置并清零 b->dirty；随后重新协调更新其 (dev, blockno)、b->valid = 0 与新块替换元数据（注意重新核查写盘窗口期内是否有其他进程已装入同一目标新块，确保单例不变式严密成立）。

bread、bwrite、brelse 与 bpin/bunpin：

bread(dev, blockno)：调用 b = bget(dev, blockno)；若 !b->valid，调用 virtio_disk_rw(b, 0) 从磁盘读入数据并置 b->valid = 1。

bwrite(b)：断言 holdingsleep(&b->lock)，调用 virtio_disk_rw(b, 1) 同步写盘并清零 b->dirty。阶段一自测中也可支持延迟回写标记，进入阶段二后上层元数据修改统一经 log_write(b) 登记并置脏。

brelse(b)：断言 holdingsleep(&b->lock)，先 releasesleep(&b->lock)，再在 bcache.lock 保护下递减 b->refcnt--。

bpin(b) / bunpin(b)：在 bcache.lock 保护下递增 / 递减 b->refcnt，供阶段二日志层固定未提交脏块。

验证：编写阶段一内核自测函数 bio_selftest()（在首个进程的 forkret() 中、文件系统挂载前通过编译宏开关调用），选取空闲高端数据块验证三项性质：① 同一块连续两次 bread 仅触发 1 次底层磁盘读；② 将槽位标脏释放后连续读取超过 LAB6_BUF_SLOTS 个不同块，触发脏块写回且重读数据完好；③ 构造一次特定访问序列，验证被驱逐的块号严格符合你的 LAB6_REPLACE_POLICY（例如区分 FIFO 与 LRU）。保留测试日志备查。

### 阶段二：写前日志（WAL）事务协议与启动恢复

目标：实现 kernel/log.c（initlog、begin_op、log_write、end_op、commit、recover_from_log），为多块更新提供原子性保障。

严格对照以下五步协议规格实现：

内存与磁盘日志头结构： 日志区首块（块号 sb.logstart）存放 struct logheader，内含已提交块计数 int n 与目标原位块号数组 int block[LAB6_LOG_BLOCKS]。n == 0 表示无待重放的已提交事务；n > 0 表示该笔事务已完成提交，后续 n 个日志数据块（sb.logstart + 1 .. sb.logstart + n）依次对应原位块 block[0 .. n - 1]。

begin_op() 准入控制： 在 log.lock 保护下检查：① 若 log.committing != 0，调用 sleep(&log, &log.lock) 等待当前提交结束；② 若 log.lh.n + (log.outstanding + 1) * OP_MAX_BLOCKS > LOG_PIN_CAP（见 0.3 节），调用 sleep(&log, &log.lock) 等待前序事务落盘腾出日志与缓存槽位；③ 通过检查后递增 log.outstanding++。

log_write(struct buf *b) 与同块重复写吸收（Log Absorption）： 上层在事务内修改完缓存块 b->data 后调用 log_write(b)（替代直接调用 bwrite）。在 log.lock 保护下遍历 log.lh.block[0 .. log.lh.n - 1]：

若 b->blockno 已在当前事务列表中，直接复用已有槽位下标（原地合并吸收，不占用新日志槽位，也不重复 bpin）；

若不在列表中，断言 log.lh.n < LAB6_LOG_BLOCKS 且 log.lh.n < LOG_PIN_CAP，将其记入 log.lh.block[log.lh.n++] = b->blockno，并调用 bpin(b) 将该块固定在块缓存中。

end_op() 与 commit() 四步落盘顺序（严禁颠倒）： end_op() 递减 log.outstanding--。若仍有其他并发事务未结束（log.outstanding > 0），调用 wakeup(&log) 后返回；若 log.outstanding == 0，置 log.committing = 1，释放 log.lock 执行 commit()（期间会睡眠等待磁盘 I/O），完成后重取 log.lock 置 log.committing = 0 并 wakeup(&log)。当 log.lh.n > 0 时，commit() 严格按以下四步执行：

步骤 1（write_log）：遍历 0 .. log.lh.n - 1，将内存块缓存中的每个脏块拷贝到对应的磁盘日志数据块 log.start + 1 + tail 并调用 bwrite 落盘；

步骤 2（write_head，原子提交点 Commit Point）：将 log.lh.n（> 0）与 log.lh.block[] 写入磁盘日志头块 log.start 并调用 bwrite 落盘——该块落盘完成的瞬间，事务在语义上正式生效；

步骤 3（install_trans(0)）：遍历 0 .. log.lh.n - 1，将日志数据块内容拷回对应的原位块 log.lh.block[tail]，调用 bwrite 写回原位，并调用 bunpin(dbuf) 解除缓存固定；

步骤 4（清空日志头）：置 log.lh.n = 0，再次调用 write_head() 将磁盘日志头块的 n 清零落盘，标志事务彻底结束。

开机崩溃重放 recover_from_log()： 在 initlog(dev, sb) 末尾调用 recover_from_log()：先调用 read_head() 从磁盘日志头块读取 header.n。若 header.n > 0（校验 header.n <= LAB6_LOG_BLOCKS），说明上次断电发生在提交点之后、日志头清零之前，立即调用 install_trans(1)（注意恢复阶段无需 bunpin）将日志数据块重放写回原位块，随后置 log.lh.n = 0 并调用 write_head() 清零日志头；若 header.n == 0，则无需任何操作。

> **【警告】 fsinit() 与 recover_from_log() 的调用上下文禁区（必查）： fsinit(ROOTDEV) 内部会调用 readsb() 与 initlog() recover_from_log()，二者均通过 bread() 发起磁盘读写并调用 sleep() 等待中断。 在 main.c 启动阶段，CPU 处于关中断状态且尚无当前进程（myproc() == 0），此时直接调用 fsinit() 会立即在 sleep() 中触发空指针异常或 panic("sched locks")！ 正确位置：将 binit()、iinit()、fileinit()、virtio_disk_init() 放在 main() 中完成静态初始化；将需要读写磁盘的 fsinit(ROOTDEV) 放在 kernel/proc.c:forkret() 的首次执行分支（first == 1）中，在 release(&p->lock) 与 intr_on() 之后调用。**

验证：编写阶段二内核自测函数 log_selftest()：在单笔 begin_op() / end_op() 事务内对同一测试块连续修改并调用 log_write 5 次，验证 log.lh.n 仅占 1 个槽位（4 次被合并吸收）且 end_op() 后最终修改准确落盘。

### 阶段三：六阶段受控断电注入与崩溃一致性验证

目标：在 log.c 中接入 support/crash.c 的 crash_should_fire(1..5) 钩子，注册 27 号系统调用 sys_crash_at，配合阶段四的 crashtest 与 cat 完成六阶段断电恢复矩阵实验。

理解预置断电驱动的“延迟武装（Arming）”机制： 查看 kernel/crash.c：

当用户程序调用 crash_at(0) 时，内核在新事务开始前立即向 QEMU SiFive 测试设备（0x100000）写入 0x7777 触发整机热复位重启；

当用户程序调用 crash_at(stage)（stage 取 1..5）时，sys_crash_at 不会当场重启（否则用户程序尚未发起后续文件写入），而是将 armed_crash_stage 设为 stage。紧接着用户程序发起文件写操作进入 log.c 时，在对应位置调用 if (crash_should_fire(stage)) crash_at(stage); 即会在精确时刻触发整机热复位。

在 kernel/log.c 的五个精确位置埋入断电检查点（与 crash.c 及 doc/lab6/crashmap.md 严格对齐）：

CRASH_LOG_WRITING（阶段 1，值为 1）：放在 write_log() 循环向磁盘日志数据区写入途中（如写完前一半日志块 tail + 1 == half 时，此时 write_head() 尚未执行）；

CRASH_LOG_WRITTEN（阶段 2，值为 2）：放在 commit() 中 write_log() 全部日志数据块落盘之后、调用 write_head() 之前；

CRASH_HEADER_DONE（阶段 3，值为 3）：放在 commit() 中 write_head() 将 log.lh.n > 0 落盘之后、调用 install_trans(0) 之前；

CRASH_INSTALL_HALF（阶段 4，值为 4）：放在 install_trans(0)（须限定 recovering == 0）循环写回前一半原位块之时（如 tail + 1 == half）；

CRASH_INSTALL_DONE（阶段 5，值为 5）：放在 install_trans(0) 全部原位块写回完成之后、清零 log.lh.n = 0 的第二次 write_head() 之前。

先填预测表，再跑实机验证： 动手运行前，先在 doc/lab6/crashmap.md 中独立推演并填好下表的“预测”列，待阶段四 Shell 就绪后逐一运行 crashtest 0 ～ crashtest 5，并在重启后的 sh> 中执行 cat crashfile 核对实测结果：

| 断电阶段 | 断电触发时机 | 重启时日志头 header.n | recover_from_log 动作 | cat crashfile 可见内容 |

| --- | --- | --- | --- | --- |

| Stage 0 | begin_op 开启新事务前 | ？ | ？ | ？ |

| Stage 1 | write_log 日志数据块写入途中，write_head 前 | ？ | ？ | ？ |

| Stage 2 | write_log 日志数据落盘后，write_head 前 | ？ | ？ | ？ |

| Stage 3 | write_head 提交标记刚落盘，install_trans 前 | ？ | ？ | ？ |

| Stage 4 | install_trans 原位块写回中途 | ？ | ？ | ？ |

| Stage 5 | install_trans 全部写完，清零 header.n 前 | ？ | ？ | ？ |

### 阶段四：索引节点、路径解析、文件描述符与磁盘 ELF exec

目标：打通 fs.c、file.c、sysfile.c 与 proc.c:kexec，移除内核静态内嵌程序表依赖，从 fs.img 加载 /sh 并通过并发压力测试 fsstress 与六阶段断电实验。

为使层次脉络清晰，建议按以下四个子模块推进（若使用 support/scaffold/ 脚手架，检索其中的 TODO(lab6-stage4) 逐项补齐）：

#### 4.1 子模块 A：数据块位图、Inode 生命周期与一级间接块寻址（kernel/fs.c）

直接块与一级间接块地址映射 bmap(struct inode *ip, uint bn)： struct dinode 包含 addrs[NDIRECT + 1]（NDIRECT = 12）：

当逻辑块号 bn < NDIRECT（0..11，对应文件前 12 KB）时，直接读取 ip->addrs[bn]；若为 0，调用 balloc(ip->dev) 分配新数据块并填入 ip->addrs[bn]。

当 bn >= NDIRECT 且 bn - NDIRECT < NINDIRECT（NINDIRECT = 1024 / 4 = 256，对应逻辑块 12..267，单文件最大 (12 + 256) * 1 KB = 268 KB）时：先检查 ip->addrs[NDIRECT]，若为 0 则调用 balloc(ip->dev) 分配一级间接索引块；随后 bread(ip->dev, ip->addrs[NDIRECT]) 读出该间接块，将其视为 uint *a = (uint *)bp->data，检查 a[bn - NDIRECT]——若为 0，调用 balloc(ip->dev) 分配数据块，写入 a[bn - NDIRECT] 并调用 log_write(bp) 记录间接块修改，最后 brelse(bp) 返回物理块号。

截断释放 itrunc(ip) 与延迟回收 iput(ip)：

itrunc(ip)：遍历释放 ip->addrs[0 .. NDIRECT - 1] 中所有非零数据块；若 ip->addrs[NDIRECT] 非零，bread 读取间接块，逐一调用 bfree 释放其中 256 个槽位的非零数据块，brelse 后再调用 bfree(ip->dev, ip->addrs[NDIRECT]) 释放间接块自身，最后置 ip->size = 0 并调用 iupdate(ip)。

iput(ip)（验收必问机制）：一个文件被 unlink 删除目录项时 ip->nlink 减至 0，但若此时仍有进程持有打开该文件的 struct file（内存引用计数 ip->ref > 1），文件数据块绝不能立即释放。仅当最后一个引用调用 iput(ip) 检测到 ip->ref == 1 && ip->valid && ip->nlink == 0 时，才在 iput 内加锁调用 itrunc(ip)、置 ip->type = 0、iupdate(ip) 彻底回收磁盘 inode 与全部数据块。

#### 4.2 子模块 B：目录项查找与逐级路径解析（kernel/fs.c）

目录结构：目录本质上是 type == T_DIR 的特殊文件，其数据区连续存放定长 16 字节的 struct dirent { ushort inum; char name[DIRSIZ]; }（DIRSIZ = 14），inum == 0 表示空闲目录项槽位。

dirlookup(dp, name, poff) 与 dirlink(dp, name, inum)：

dirlookup 按 sizeof(struct dirent) 步长遍历 [0, dp->size)，跳过 de.inum == 0 的空槽；找到名字匹配项时写入 *poff 并返回 iget(dp->dev, de.inum)（注意此时不加新 inode 的睡眠锁，防止父子目录锁重入死锁）。

dirlink 先用 dirlookup 确认同名项不存在（若存在须 iput 后返回 -1），随后寻找首个 de.inum == 0 的空槽（无空槽则追加在 dp->size 末尾），调用 writei 写入新 dirent。

逐级路径解析 namex(path, nameiparent, name)：

若 *path == '/' 从根目录 iget(ROOTDEV, ROOTINO)（ROOTINO = 1）起步，否则从当前进程工作目录 idup(myproc()->cwd) 起步。

循环调用 skipelem(path, name) 剥离下一级名字：每轮 ilock(ip) 校验 ip->type == T_DIR；若 nameiparent != 0 && *path == '\0'（求父目录模式且已抵达最后一级），iunlock(ip) 后直接返回当前父目录 ip；否则调用 next = dirlookup(ip, name, 0)，iunlockput(ip) 后令 ip = next 继续下一级。

#### 4.3 子模块 C：进程文件表维护与文件系统调用（kernel/proc.c、file.c、sysfile.c）

补齐进程控制块与生命周期钩子：

在 kernel/proc.h 的 struct proc 中增加打开文件指针数组 struct file *ofile[NOFILE]; 与当前工作目录 struct inode *cwd;。

在 kfork() 中：遍历 0 .. NOFILE - 1，对非空的 p->ofile[i] 调用 np->ofile[i] = filedup(p->ofile[i])，并执行 np->cwd = idup(p->cwd)。

在 kexit() 中：遍历关闭所有打开的 p->ofile[i]（调用 fileclose 并置零），并在 begin_op() / end_op() 事务内调用 iput(p->cwd) 释放工作目录引用。

注册并实现文件系统调用：

在 kernel/syscall.c 中将原有的控制台专用 sys_read、sys_write 切换至 sysfile.c 的通用文件描述符版本，并注册 SYS_open（15）、SYS_close（21）、SYS_fstat（8）、SYS_dup（10）、SYS_link（19）、SYS_unlink（18）、SYS_mkdir（20）、SYS_chdir（9）、SYS_mknod（16）及 SYS_crash_at（27）。

重点完成 sys_open、sys_link 与 sys_unlink：所有涉及磁盘修改的路径均须严格包裹在成对的 begin_op() 与 end_op() 之间（切记检查每一条错误提前返回分支是否都执行了 end_op() 与 iunlockput()！）；sys_unlink 必须拒绝删除 "."、".." 以及非空子目录。

#### 4.4 子模块 D：从磁盘加载 ELF 的 kexec 与首个进程启动 /sh

重构 kexec(char *path, char **argv) 从文件系统加载 ELF：

兼容无前导斜杠命令名：lab5 的 user/sh.c 在用户输入 echo hi 时直接调用 exec("echo", argv)。若当前工作目录即为根目录 /，namei("echo") 与 namei("/echo") 均可解析到根目录下的 echo 文件（mkfs 打包进根目录的名字已自动剥离 user/_ 前缀）。

解析与校验 ELF 头：在 begin_op() 内调用 ip = namei(path) 并 ilock(ip)，用 readi(ip, 0, (uint64)&elf, 0, sizeof(elf)) 读出 struct elfhdr，校验 elf.magic == ELF_MAGIC。

按程序段头加载与设置页权限：创建新用户页表 pagetable = proc_pagetable(p)，遍历 0 .. elf.phnum - 1 读取 struct proghdr ph：对 ph.type == ELF_PROG_LOAD 的段，校验 ph.memsz >= ph.filesz、ph.vaddr + ph.memsz >= ph.vaddr 且 ph.vaddr % PGSIZE == 0，调用 uvmalloc(pagetable, sz, ph.vaddr + ph.memsz, flags2perm(ph.flags)) 分配虚拟内存，并用 readi 将文件中偏移 ph.off 起长 ph.filesz 字节的内容读入各虚拟页（超出 filesz 至 memsz 的 .bss 部分已在 uvmalloc 中清零）。读完所有段后立即执行 iunlockput(ip); end_op(); ip = 0;。

保护页、用户栈与 argv 装配：对齐 sz = PGROUNDUP(sz)，分配 LAB3_GUARD_PAGES 页无 PTE_U 权限的栈下保护页与 1 页可读写用户栈，直接复用你在 lab5 阶段四编写的 argv[] 字符串压栈、16 字节对齐与 p->tf->a1 = sp 逻辑，设置 p->tf->epc = elf.entry，释放旧页表并 return argc;。

bad: 错误回滚清单（写入设计笔记）：若中途任何一步失败跳转至 bad:，必须：① 若 pagetable 已创建，调用 proc_freepagetable(pagetable, sz) 释放全部已分配物理页与页表页；② 若 ip 仍非空，调用 iunlockput(ip) 并调用 end_op() 关闭事务，确保不泄漏一页内存、一个 inode 引用或半开事务。

首个用户进程在 forkret() 中挂载文件系统并启动 /sh： 在 forkret() 的 first == 1 分支（已释放 p->lock 且已开中断）中：

调用 fsinit(ROOTDEV) 完成超级块读取与崩溃日志恢复；

将当前进程的 p->cwd = namei("/")；

通过 filealloc() 为当前进程初始化标准输入 ofile[0]（FD_DEVICE, major = CONSOLE, readable = 1）及标准输出/错误 ofile[1]、ofile[2]（filedup(ofile[1])，writable = 1），确保用户态 sh 启动后即可读写串口（或在 /console 设备节点上打开 fd 0/1/2）；

若为首个进程，保留 lab3 约定的页表观测输出调用（或在首次 kexec("/sh", ...) 装载完成后调用 dump_pagetable(p->pagetable)，保持启动输出兼容前序回归脚本），从磁盘加载 /sh 返回用户态运行；确认无误后即可从 Makefile 的 OBJS 中移除不再需要的 uprog.o、userimg.o、uprog_meta.o。

验证：

执行 make clean && make qemu，确认从 fs.img 成功加载 /sh 进入 sh> 提示符，输入 echo hi 正常回显并通过断言。

在 sh> 下运行 fsstress，期望输出 T1 PASS: concurrent rw + link/unlink consistent。

依次运行 crashtest 0 ～ crashtest 5，每次自动重启后在 sh> 下运行 cat crashfile，确认阶段 0/1/2 保持旧内容 OLD-CONTENT、阶段 3/4/5 重放恢复为 STAGE-3/4/5-COMMITTED，将实测日志填入 doc/lab6/crashmap.md。

## 2. 思考题

思考题不收书面答案，但须融入设计笔记，现场验收直接从以下题目及你的方案中抽选提问：

写前日志（WAL）除了提供多块更新的崩溃原子性外，在落盘形态上把“离散位置的随机写”转化成了什么写？为什么同一事务内对同一位图块或目录块的多次修改不会耗尽日志槽位？

在 begin_op() 与 end_op() 之间，为什么绝对不允许 bget() 将当前事务已修改的脏块淘汰写回磁盘原位？请构造一个包含具体元数据块与断电时刻的反例，说明提前原位回写如何破坏文件系统一致性，以及代码中靠哪两个函数配合阻止该行为。

当块缓存全部槽位都满足 b->refcnt > 0 时，为什么不能强行挑一个槽位驱逐复用？结合你的 LAB6_BUF_SLOTS 与 LAB6_LOG_BLOCKS 取值，说明为什么必须在 begin_op() 中通过 LOG_PIN_CAP 限制并发固定块数。

## 3. 排查思路

遇到故障时先对照下表检查代码：

| 症状 | 排查方向 |

| --- | --- |

| 启动进入 virtio_disk_init 或调用 crash_at 时立即触发 S 态页错误（scause = 13/15） | 检查 kernel/vm.c:kvminit() 是否已映射 VIRTIO0（0x10001000）和 TEST_DEVICE_PA（0x100000）两页 MMIO 区域 |

| 首次调用 bread 后系统静默卡死，无任何 panic 输出 | ① 检查 kernel/trap.c 的 plicinit、plicinithart、devintr 是否均已接入 VIRTIO0_IRQ（1）；② 检查 Makefile 的 QEMUOPTS_FS 是否包含 -global virtio-mmio.force-legacy=false |

| 启动阶段在 initlog / readsb 中触发 panic("sched locks") 或空指针异常 | 检查是否误在 main()（scheduler() 启动前，myproc() == 0 且关中断）中直接调用了 fsinit(ROOTDEV)；必须移至首个进程的 forkret() 开中断后调用 |

| 运行 fsstress 中途触发 panic("bget: no buffers") | ① 检查每条 bread 路径（含出错分支）是否都配对了 brelse；② 检查 log.c 是否因直接使用 LAB6_LOG_BLOCKS（24..39）而使 bpin 固定块数超过了 LAB6_BUF_SLOTS（8..16），应改用 LOG_PIN_CAP 限流 |

| 运行大文件写入时触发 panic("too big a transaction") 或死循环 | 检查 filewrite() 的单轮字节上限是否适配了 OP_MAX_BLOCKS；当 LAB6_BUF_SLOTS == 8（OP_MAX_BLOCKS == 5）时须按 BSIZE - (f->off % BSIZE) 块边界切分子事务 |

| 进程卡死在 begin_op() 永久睡眠 | 检查 sysfile.c 或 kexec 的某条错误提前返回分支是否遗漏了 end_op()，导致 log.outstanding 永远无法归零 |

| 换出缓存块后旧文件数据丢失或错乱 | 检查 bget() 选中 dirty == 1 的牺牲槽位时，是否在改写其 blockno 前先将旧数据写回了原磁盘块，并核查写盘释放锁期间是否维持了同块单例性 |

| Stage 3 断电重启后 cat crashfile 仍是旧内容而非 STAGE-3-COMMITTED | ① 检查 log.c 中阶段 3 钩子是否误放在了 write_head() 落盘之前；② 检查启动时 fsinit initlog 是否确实调用了 recover_from_log() |

| 进入 sh 后无提示符输出，或输入命令无响应 | 检查首个进程初始化时是否为 p->ofile[0]（可读）与 p->ofile[1]、p->ofile[2]（可写）绑定了 CONSOLE 设备，以及 fileinit() 是否注册了 devsw[CONSOLE] |

## 4. 交付与验收

自测程序（user/fstest.c）与内核自测日志：

保留阶段一块缓存自测与阶段二日志合并吸收自测的运行日志；

自行编写用户态综合测试程序 user/fstest.c 并加入 UPROGS，至少覆盖：① 普通文件的创建、写入、fstat 元数据校验与重读比对；② 硬链接 link 与 unlink（含“先 open、再 unlink、后继续读写并 close 延迟释放”场景）；③ 跨越 12 KB 边界的大文件（如 16 KB，覆盖一级间接块分配与 unlink 间接块回收）完整性校验；④ mkdir、chdir 嵌套路径解析及非空目录禁止 unlink 校验。

断电恢复记录表：完成 Stage 0 ～ Stage 5 全部六个阶段的预测与实测对比，填入 doc/lab6/crashmap.md。

全量回归：将用户程序切换为从 fs.img 加载后，依次运行 lab5 的 zerocopy / cowpair / echo、lab4 的 bench、lab3 的 badaccess / memcap / vmtest 以及 lab2 的 inject_uart.py 串口测试集，确保前五个实验功能全部通过。

代码与文档归档：

git add -A
git commit -m "feat(lab6): buffer cache, WAL, crash recovery and filesystem exec"
git tag lab6-submit
git archive --format=zip -o 提交-lab6-<学号>.zip lab6-submit

现场验收内容：

现场执行 make clean && make qemu，演示从 fs.img 加载 /sh，运行 fsstress（输出 T1 PASS: concurrent rw + link/unlink consistent）与自编 fstest；

现场抽选运行两个断电阶段（如提交点前的 crashtest 2 与提交点后的 crashtest 3），重启后用 cat crashfile 演示结果并对照 crashmap.md 讲解；

运行 lab5（zerocopy/cowpair）与 lab3（memcap）回归测试；

结合设计笔记与源码回答三道问题（覆盖块缓存双锁分工与替换策略、WAL 四步提交点与 LOG_PIN_CAP 协同约束、一级间接块 bmap 与打开文件 unlink 延迟回收）。

可选加分与跨章知识对照回顾：若在完成 lab6 后更新了 lab0 图纸一（01-echo-hi控制流图.md），补齐 exec("echo", argv) 经 namei -> bread -> virtio_disk_rw -> ELF 段加载 的真实磁盘数据通路，可在现场验收时出示作为加分参考。
