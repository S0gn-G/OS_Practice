# 实验5：系统调用与写时复制（COW）fork

V3 版本（2026-11-09）。配套增量包：lab5-v2-20261109.zip。

在 lab3 与 lab4 完成的内核中，`fork()` 通过 `uvmcopy()` 将父进程用户地址空间的每一页物理内存完整拷贝一份给子进程。然而在 Shell 的日常工作流中，`fork()` 之后往往立即调用 `exec()` 加载新程序映像，此前全量复制的数十个物理页随即被全部释放。本实验将 `fork()` 重构为写时复制（Copy-on-Write，简称 COW）机制：`fork()` 时仅复制页表映射而不复制物理页数据，父子进程共享同一批物理页并将双方页表项均设为只读；仅当任一进程尝试写入共享页触发写缺页异常（Store/AMO Page Fault，`scause = 15`）时，内核才按需分配新物理页、拷贝数据并恢复写权限。同时，本实验补齐 `exec()` 的用户栈 argc/argv 参数规整装配，并实现物理页计数观测系统调用 `pmc`。

你在 lab0 任务二绘制的 exec 数据结构快照图对应本实验的用户页表与用户栈顶参数布局，本实验要求将该图纸落成可运行的内核代码。

重构前请先执行 `git tag lab5-start` 标记基线。若重构过程中前序实验功能出现异常，可对比 `lab4-submit` 定位问题；调试受阻时请先对照第 3 节排查表自查。

## 0. 开始之前

### 0.1 合并增量包

按包内《合并说明.md》解压 `lab5-v2-20261109.zip` 后，依次完成以下步骤：

1. **覆盖系统调用头文件与桩生成脚本**：用增量包 `gifts/kernel/syscall.h`、`gifts/user/user.h`、`gifts/user/usys.pl` 覆盖工程对应文件（在 lab4 的 23-25 号系统调用基础上新增 `SYS_pmc = 26`）。
2. **覆盖升级版最小 Shell**：用 `gifts/user/sh.c` 覆盖 `user/sh.c`。升级后的 `sh.c` 支持按空白字符切分命令行参数并构造 `argv[]` 数组传给 `exec(argv[0], argv)`，用于在阶段四直接输入 `echo hi` 验证参数栈装配。
3. **接入课程测试程序**：将 `support/tests/` 下的 `zerocopy.c`、`cowpair.c`、`echo.c` 拷贝到 `user/`，参照 `gifts/Makefile.upgrade` 在 Makefile 的 `UPROGS` 定义后追加：
   ```makefile
   UPROGS += zerocopy cowpair echo
   ```
4. 通读《能力目标与接口约定.md》与 `support/tests/README-tests.md`（前置能力清单与三项测试判据）。
5. 执行 `make clean && make`，确认 lab4 已有的 sh、hi、bench 编译运行正常，随后提交并打上 `lab5-start` 标签：
   ```bash
   git add -A && git commit -m "lab5 pack merged (v2-20261109)" && git tag lab5-start
   ```

### 0.2 起点自查与 COW 三张状态快照（设计笔记第一题）

动手前先对照下表，梳理 lab4 结束时的内核实现与本实验目标的差异：

| 模块与函数 | lab3 / lab4 结束时的实现 | 本实验目标 |
|---|---|---|
| 物理页分配与释放（`kalloc.c`） | 位图分配器仅记录空闲位（0/1），`kfree(pa)` 立即填 `0x5a` 并归还空闲池 | 每个物理页维护引用计数 `refcnt`：`kalloc` 置 1，共享递增，`kfree` 递减且仅当计数归 0 时填 `0x5a` 并回收 |
| 父子页表复制（`vm.c:uvmcopy`） | 逐页调用 `kalloc` 分配新物理页并 `memmove` 全量拷贝 | 不分配新物理页；将父子可写页同时清除 `PTE_W`、置 `PTE_COW`，共享同一物理页并调用 `kref_inc(pa)`，刷新快表（Translation Lookaside Buffer，简称 TLB） |
| 写缺页异常处理（`trap.c:usertrap`） | 未处理 `scause == 15`，遇到写缺页直接判定为未知异常杀死进程 | 新增 `scause == 15` 分支调用 `cow_alloc`：合法 COW 页按需分配拷贝（或 `refcnt == 1` 原地恢复 `PTE_W`），非法写终止进程 |
| 内核向用户空间拷贝（`vm.c:copyout` / `uvm_check_range`） | 仅检查 `*pte & PTE_W`，为 0 则拒绝写入返回 -1 | 若 `*pte & PTE_W` 为 0 但带有 `PTE_COW`，先调用 `cow_alloc` 分离出独占可写页，再写入数据 |
| 程序加载与参数传递（`proc.c:kexec`） | 忽略 argv 参数，新用户栈顶为空，a0 恒返回 0 | 提取 `argv[]` 字符串压入新用户栈顶，压入 `argv[0..argc]` 指针数组并按 16 字节对齐 sp，设置 `tf->a1 = sp` 并返回 argc |

**COW 的三张状态快照（设计笔记第一题）：**

在设计笔记中画出同一可写数据页在以下三个时刻的"父进程页表项（Page Table Entry，简称 PTE）+ 子进程 PTE + 物理页 + 引用计数 refcnt"状态图：

1. **时刻一：fork() 刚完成（uvmcopy 建立只读共享映射）：**
   - 父进程 PTE 与子进程 PTE 指向哪个物理页？谁的 PTE 带有 `PTE_W`？谁的 PTE 带有 `PTE_COW`？该物理页的 refcnt 是多少？
2. **时刻二：一方（如子进程）首次写入该页之后：**
   - 写入方（子进程）的 PTE 指向哪里？权限位 `PTE_W` 与 `PTE_COW` 如何变化？新物理页的 refcnt 是多少？
   - 未写入方（父进程）的 PTE 指向哪里？原物理页的 refcnt 变成了多少？
3. **时刻三：另一方（父进程）随后也写入该页之后：**
   - 当父进程触发写缺页时，原物理页的 refcnt 已经是 1，此时是否还需要调用 `kalloc` 分配第三块物理页？父进程 PTE 的权限位如何更新？最终共有几块物理页、各自的 refcnt 是多少？

```
【时刻一：fork() 刚完成（uvmcopy 建立只读共享映射）】
父进程 PTE (PTE_W=0, PTE_COW=1)
    |→ [物理页 PA_0] (refcnt = 2)
子进程 PTE (PTE_W=0, PTE_COW=1)

【时刻二：子进程首次写入触发 scause=15 分离】
父进程 PTE (PTE_W=0, PTE_COW=1) → [物理页 PA_0] (refcnt = 1, 由 kfree 递减)
子进程 PTE (PTE_W=1, PTE_COW=0) → [物理页 PA_1] (refcnt = 1, 新分配并拷贝)

【时刻三：父进程随后写入触发 scause=15 独占恢复】
父进程 PTE (PTE_W=2, PTE_COW=0) → [物理页 PA_0] (refcnt = 1, 原地恢复 PTE_W, 零拷贝)
子进程 PTE (PTE_W=3, PTE_COW=0) → [物理页 PA_1] (refcnt = 1)
```

### 0.3 引用计数四个关键场景与方案选型（设计笔记第二题）

当同一物理页可被多个进程页表同时映射时，"释放物理页"的语义从"立即归还空闲位图"变为"递减引用计数，仅当计数归零时真正回收"。请将下表完整填入设计笔记（填写中间操作列及对应代码位置）：

| 场景 | 对应内核函数 | 对引用计数做什么 | 不这么做的后果 |
|---|---|---|---|
| 分配新物理页 | `kalloc()` | ? | 初始计数错误，后续首次 `kfree` 触发下溢断言或提前回收 |
| fork 建立共享映射 | `uvmcopy()` | ? | 先退出的进程将 refcnt 减至 0 并覆写 `0x5a`，另一存活进程数据损坏 |
| 写缺页分离旧页 | `cow_alloc()` | ? | 旧页计数虚高，即使所有进程退出后仍大于 0，造成永久物理内存泄漏 |
| 进程退出解除映射 | `uvmunmap()` → `kfree()` | ? | 重复释放 panic，或物理页未归还空闲池导致 memcap OOM 提前触发 |

**引用计数方案分析与工程落地约定（`LAB5_REFCNT_SCHEME = 学号 % 3`）：**

基线 `kernel/course_sid.h` 给出了 `LAB5_REFCNT_SCHEME` 的三个取值：0（PTE 架构保留位）、1（全局物理页数组）、2（页表反向扫描）。请在设计笔记中对比三种方案的内存开销、时间复杂度与架构约束：

1. **硬件与接口约束分析（验收必问）：**
   - **纯 PTE 保留位方案的硬件局限**：RISC-V SV39 的 PTE 软件保留位 RSW 仅有 2 个比特（bit 8、bit 9），其中 bit 8 被 `PTE_COW` 占用后仅剩 bit 9（1 个比特），一旦超过 2 个进程共享同一物理页（如父进程连续 fork 多个子进程）即发生位宽溢出；更重要的是，`kfree(void *pa)` 接口只接收物理地址 pa 而不含页表指针，且进程 B 退出或分离时无法直接修改进程 A 私有页表中的 PTE 位。
   - **纯页表反向扫描方案的性能与锁序局限**：若不在分配器维护计数，每次 `kfree(pa)` 都必须遍历全部 64 个进程的三级页表统计映射次数。这不仅在已持有 `wait_lock` 或 `p->lock` 的退出路径中容易引发跨进程锁序死锁，而且内核栈页、页表页自身并不作为用户叶子 PTE 映射；在运行 memcap 释放约 3.2 万页时，时间复杂度会退化为 $O(N_{\mathrm{proc}} \cdot N_{\mathrm{pages}}^{2})$ 导致测试超时。

2. **统一工程落地方案**：为保证 `kfree(void *pa)` 在 $O(1)$ 时间内无死锁地完成计数递减与回收，所有学号统一在 `kernel/kalloc.c` 中维护受 `kmem.lock` 保护的全局引用计数数组 `refcnt[TOTAL_PAGES]`（每个物理页 1 项，按 `(pa - KERNBASE) >> 12` 索引）作为物理页回收的权威计数，并按你的 `LAB5_REFCNT_SCHEME` 完成对应方案特征与设计笔记分析：
   - `LAB5_REFCNT_SCHEME == 0`：在维护全局 `refcnt[]` 的同时，完整利用 PTE 的两个 RSW 位——定义 `PTE_COW = (1L << 8)` 标识写时复制只读共享态，定义 `PTE_RSW1 = (1L << 9)` 标识三路及以上共享溢出态（在 `uvmcopy` 中检测到 `kref_get(pa) >= 2` 时置 `PTE_RSW1`，在 `cow_alloc` 恢复独占时一并清除 `PTE_COW | PTE_RSW1`）。
   - `LAB5_REFCNT_SCHEME == 1`：定义 `PTE_COW = (1L << 8)`，直接使用 `kalloc.c` 的全局 `refcnt[]` 数组完成全部引用计数管理。
   - `LAB5_REFCNT_SCHEME == 2`：定义 `PTE_COW = (1L << 8)`，日常分配回收使用 `refcnt[]` 数组保证 O(1) 性能，并在设计笔记中给出页表反向扫描的时间复杂度推导与锁序分析（可选在阶段一自测中编写辅助扫描函数核对单进程页表映射数与 refcnt 一致）。

### 0.4 个性化参数与新增系统调用速查表

你的个性化参数定义在 `kernel/course_sid.h` 中，具体含义与实现要求如下表所示：

| 参数宏/接口 | 取值公式 | 语义与实现要求 |
|---|---|---|
| `LAB5_REFCNT_SCHEME` | 学号 % 3 | 引用计数方案分析与实现（见 0.3 节） |
| `LAB5_KILL_SEMANTICS` | 学号 % 2 | 0：在 `usertrap` 处理 `scause == 15` 时若进程已被置 killed，立即终止且不执行页面复制；1：允许先调用 `cow_alloc` 完成当前缺页复制，再在 `usertrap` 末尾检查 killed 退出 |
| `LAB5_COW_BUDGET` | 128 + 学号 % 128 | 单进程写时复制配额上限。在 `struct proc` 中维护当前进程的 COW 拷贝计数 `p->cow_copies`。当单进程累计拷贝达到 `LAB5_COW_BUDGET` 时，推荐采用"打印一次内核告警并继续完成页面拷贝"的容错降级策略（若直接杀死进程或令全局配额耗尽报错，会导致 lab4 的 bench 在执行 100 轮 fork/wait 时因耗尽配额而中断） |
| `pmc(int which)` | `SYS_pmc = 26` | 物理内存计数观测系统调用：`which == 0` 返回自启动以来 `cow_alloc` 中实际调用 `kalloc` 分配新页并完成 `memmove` 拷贝的累计次数（`refcnt == 1` 原地恢复写权限不计入）；`which == 1` 返回当前物理页池中满足 `refcnt > 1` 的共享物理页总数 |

### 0.5 两个关键硬件事实

1. **SV39 页表项的软件保留位（RSW）**：SV39 PTE 的 bit 8 与 bit 9 为硬件忽略、专供操作系统软件使用的保留位（Reserved for Software）。可在 `kernel/vm.h` 中定义 `#define PTE_COW (1L << 8)`。
2. **写缺页异常编码**：当用户态或内核态向 `PTE_W == 0` 的页面执行存储指令（如 `sd`、`sw`、`sb`）时，硬件触发 Store/AMO Page Fault，此时 `r_scause() == 15`（0xf），引发异常的故障虚拟地址保存在 `r_stval()` 中。

## 1. 分阶段任务指引

### 阶段一：物理页引用计数、分配器改造与 sys_pmc 观测接口

**目标**：在 `kernel/kalloc.c` 中建立受 `kmem_lock` 保护的引用计数机制，确保 `kfree` 仅在计数归零时真正回收物理页；同步实现 `sys_pmc`（26 号系统调用），并通过内核自测验证计数守恒。

**设计要点：**

#### 1）数据结构与锁保护

- 在 `kalloc.c` 的 `kmem` 结构体中增加 `uint16 refcnt[TOTAL_PAGES];`（128 MB 物理内存共 32768 页，占 64 KB），与空闲位图共用同一把自旋锁 `kmem_lock`，使"修改引用计数"与"修改空闲位图"在同一临界区内原子完成，消除跨锁死锁风险。
- 提供 `kref_inc(uint64 pa)`、`kref_get(uint64 pa)`、`kshared_count(void)`（统计 `refcnt > 1` 的页数）与 `kcow_copy_count(void)`（统计累计 COW 拷贝次数）接口，并在 `kernel/defs.h` 中声明。

#### 2）kalloc() 与 kfree() 的计数规则

- `kalloc()`：从空闲位图分配到物理页 `pa` 后，在持有 `kmem_lock` 期间设置 `kmem.refcnt[idx] = 1`。
- `kfree(void *pa)`：在持有 `kmem_lock` 期间检查 `kmem.refcnt[idx]`。若 `refcnt < 1` 则触发 `panic("kfree: refcnt underflow")`；否则执行 `--kmem.refcnt[idx]`。若递减后 `refcnt > 0`，说明仍有其他页表映射该页，直接释放锁并返回；仅当递减后 `refcnt == 0` 时，才将该页归还空闲位图。

#### 3）实现 sys_pmc（SYS_pmc = 26）

- 在 `kernel/syscall.c` 中注册 `[SYS_pmc] sys_pmc`。读取第一个整型参数 `which`：`which == 0` 返回 `kcow_copy_count()`，`which == 1` 返回 `kshared_count()`，其余值返回 -1。

> **【警告】阶段一的两个高频致错点（必查）：**
>
> 1. **`kinit()` 初始释放与下溢断言的配合**：`kinit()` 会循环调用 `kfree((void *)pa)` 将所有可用物理页逐页放入空闲位图。若 `kmem.refcnt[]` 初始为 0 而直接调用 `kfree()`，第一次递减就会下溢。因此，必须在 `kinit()` 调用 `kfree((void *)pa)` 之前先将该页的 `kmem.refcnt[idx]` 置为 1（或编写专用的初始入池函数），从而保证运行期 `kfree()` 能够严格启用 `refcnt < 1` 的下溢 panic 断言。
> 2. **`memset(pa, 0x5a, PGSIZE)` 毒化内存的位置约束**：你在 lab3 编写的 `kfree(void *pa)` 在函数开头执行了 `memset(pa, 0x5a, PGSIZE)`。进入 lab5 后，必须将该 `memset` 移至确认 `--refcnt == 0` 之后执行！若保留在函数开头递减计数之前执行，一旦任一进程退出或触发写缺页分离调用 `kfree(old_pa)`，就会把另一存活进程正在使用的共享物理页直接抹成 `0x5a` 垃圾数据。

**验证**：在 `kalloc.c` 中编写自测函数 `kref_selftest(void)`（由 `main.c` 在启动时调用）：记录初始空闲页数 `free0` → 调用 `p = kalloc()`（验证 `kref_get(p) == 1`）→ 调用两次 `kref_inc(p)`（验证 `kref_get(p) == 3` 且 `kshared_count() == 1`）→ 连续调用两次 `kfree(p)`（验证计数依次降为 2、1 且页面数据未被 `0x5a` 覆写）→ 第三次调用 `kfree(p)`（验证 `kfree_count() == free0` 且 `kshared_count() == 0`）。打印通过日志存档备查。

### 阶段二：改造 uvmcopy 建立只读共享映射

**目标**：修改 `kernel/vm.c` 中的 `uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)`，使 `fork()` 不再分配新物理页拷贝数据，而是让父子页表共享同一物理页、同步清除 `PTE_W` 并标记 `PTE_COW`。

动手前逐项核对以下四个关键机制：

1. **父进程自身的 PTE 必须同步清除 `PTE_W`**：遍历父进程 `[0, sz)` 区间时，若原页面带有写权限（`flags & PTE_W`），必须清除 `PTE_W` 并设置 `PTE_COW`（`flags = (flags & ~PTE_W) | PTE_COW`），同时用新 flags 原地更新父进程自身的 `*pte`，并以相同 flags 调用 `mappages(new, i, PGSIZE, pa, flags)` 映射给子进程。若只把子进程 PTE 设为只读而保留父进程可写，父进程随后的写入不会触发缺页异常，会直接篡改子进程看到的共享数据。
2. **跳过未映射保护页空洞与区分只读代码段**：
   - **跳过 `LAB3_GUARD_PAGES` 空洞**：你在 lab3 实现的用户地址空间在用户栈下方留有 `LAB3_GUARD_PAGES` 页未映射保护页（`PTE_V == 0`）。因此 `uvmcopy` 循环中遇到 `(pte = walk(old, i, 0)) == 0` 或 `(*pte & PTE_V) == 0` 时，应执行 `continue` 跳过，切勿调用 `panic`。
   - **只读代码段不打 `PTE_COW` 标记**：对于原本就没有 `PTE_W` 的只读代码段（`.text`、`PTE_R | PTE_X | PTE_U`），如果还没有打过 `PTE_COW`，则保持原只读权限共享物理页并递增 `kref_inc(pa)`，绝不能为其加上 `PTE_COW`。这样当程序非法写代码段触发 `scause == 15` 时，内核才能因 `(*pte & PTE_COW) == 0` 准确识别并杀死进程。
   - **TRAMPOLINE 与 TRAPFRAME 不在 `[0, sz)` 内**：这两页由 `proc_pagetable()` 单独映射，不经过 `uvmcopy`，绝不参与 COW。
3. **修改父进程 PTE 后必须刷新 TLB**：父进程在调用 `fork()` 前已经读写过自身的数据段与用户栈，硬件 TLB 中缓存着这些虚拟页带有 `PTE_W = 1` 的旧翻译项。在 `uvmcopy` 结束返回前，必须调用 `sfence_vma()` 刷新当前核 TLB，确保父进程返回用户态后写保护立即生效。
4. **`mappages` 失败回滚时的引用计数守恒**：在 `uvmcopy` 循环的第 i 页中，先调用 `mappages(new, i, PGSIZE, pa, flags)`，确认返回 0（成功）之后再调用 `kref_inc(pa)`。若第 i 页 `mappages` 因内存耗尽失败，第 i 页尚未递增计数，跳转至错误分支执行 `uvmunmap(new, 0, i / PGSIZE, 1)` 时，前序已成功映射的 `0..i - PGSIZE` 页会逐页调用 `kfree(pa)` 将各自的 `refcnt` 减 1，引用计数与空闲页数严格恢复原状。

> **【重要】阶段二与阶段三需联合验证（为什么不能只改完阶段二就单独运行 `sh`）：** 一旦 `uvmcopy` 将父子进程的用户栈页设为只读（`PTE_W = 0, PTE_COW = 1`），`sh` 调用 `fork()` 返回用户态后的第一条写栈指令（如保存返回值或函数调用压栈）就会立即触发 `scause = 15` 写缺页异常。若尚未实现阶段三的写缺页处理与 `copyout` 兼容，进程会被 `usertrap` 直接杀死。因此，请继续完成阶段三后一并运行 `cowpair` 验证。

### 阶段三：写缺页处理（scause == 15）、独占优化与 copyout 兼容

**目标**：编写 `cow_alloc(pagetable_t pagetable, uint64 va)`，在 `usertrap()` 中挂载 `scause == 15` 分支，并在 `copyout()` 与 `uvm_check_range()` 中兼容 `PTE_COW` 页面，使合法 COW 写入透明分离、非法写入安全终止。

依次实现以下五个环节：

#### 1）合法 COW 写缺页的四步判定条件

在 `cow_alloc(pagetable, va)` 中，对故障虚拟地址 `va` 依次检查：

- `va < MAXVA`（未越过用户最高虚拟地址）；
- `pte = walk(pagetable, PGROUNDDOWN(va), 0)` 非空且 `(*pte & PTE_V) != 0`（排除未映射空洞与栈下保护页）；
- `(*pte & PTE_U) != 0`（排除非用户态页面）；
- `(*pte & PTE_COW) != 0`（若已具有 `PTE_W` 则直接返回 0；若既无 `PTE_W` 又无 `PTE_COW`，说明是非法写入只读代码段，返回 -1）。

#### 2）refcnt == 1 的独占原地恢复优化与 cowpair 精确计数对账

- 取出旧物理页地址 `old_pa = PTE2PA(*pte)`。若检查发现 `kref_get(old_pa) == 1`，说明此前共享该页的其他进程已经完成分离或已经退出，当前进程是 `old_pa` 的唯一持有者。此时无需调用 `kalloc` 分配新页，也无需 `memmove` 拷贝，直接原地清除 `PTE_COW`（及 `PTE_RSW1`）、置上 `PTE_W`、调用 `sfence_vma()` 并返回 0，且不递增 `pmc(0)` 拷贝计数。
- **为什么 cowpair 的 `pmc(0)` 增量严格等于 2？** 在 `cowpair` 中，`fork()` 后父子进程共享用户栈页与 sbrk 堆页（共 2 页可写页处于 COW 态）。当父子进程各自执行栈写入和堆写入时：栈页的先写方看到 `refcnt == 2` 触发 1 次拷贝（`refcnt` 降为 1，`pmc(0)` 加 1），栈页的后写方看到 `refcnt == 1` 走原地恢复（0 次拷贝）；同理，堆页的先写方触发 1 次拷贝（`pmc(0)` 加 1），堆页的后写方走原地恢复（0 次拷贝）。因此栈页 1 次加堆页 1 次，`pmc(0)` 总增量恒等于 2。
- **双核（-smp 2）同步提示**：若你的内核支持双核并发，当父子进程在两颗核心上同时对同一 `refcnt == 2` 的页面触发 `cow_alloc` 时，需在 `cow_alloc` 外层加一把自旋锁（如 `cow_lock`）串行化"检查 `kref_get(old_pa)` 与递减旧页计数"的过程，防止两颗核心同时读到 `refcnt == 2` 而各自拷贝一次导致 cowpair 计数变为 3 或 4。

#### 3）refcnt > 1 时的物理页分离与 LAB5_COW_BUDGET 记账

- 递增当前进程的 `p->cow_copies++`；当 `p->cow_copies == LAB5_COW_BUDGET` 时，按 0.4 节要求打印一次配额降级告警（如 `printf("[cow] pid=%d reached LAB5_COW_BUDGET=%d, downgrade: continue copying\n", p->pid, LAB5_COW_BUDGET);`）并继续执行分配。
- 调用 `new_pa = kalloc()`：若返回 0（物理内存耗尽），返回 -1。
- **严格先拷贝后减计数**：先执行 `memmove(new_pa, (void *)old_pa, PGSIZE)`，将 `*pte` 更新为 `PA2PTE(new_pa) | ((PTE_FLAGS(*pte) & ~PTE_COW) | PTE_W)`，递增全局累计拷贝计数（供 `pmc(0)` 读取），最后再调用 `kfree((void *)old_pa)` 递减旧页引用计数并执行 `sfence_vma()`。

#### 4）usertrap() 中的 scause == 15 分支与 LAB5_KILL_SEMANTICS

- 在 `kernel/trap.c:usertrap()` 中增加 `else if (scause == 15)` 分支：
  - 若 `LAB5_KILL_SEMANTICS == 0` 且 `killed(p)` 为真，直接执行 `kexit(-1)` 终止进程，不调用 `cow_alloc`；
  - 若 `LAB5_KILL_SEMANTICS == 1`，先调用 `cow_alloc(p->pagetable, r_stval())`，若返回负值（非法写或物理内存耗尽）则打印陷阱信息并调用 `setkilled(p)`，随后在 `usertrap()` 末尾由 `if (killed(p)) kexit(-1);` 统一退出。

#### 5）copyout() 与 uvm_check_range() 的 COW 兼容（必改）

> **【警告】为什么只改 `copyout()` 仍会导致 sh 在第一次 fork() 后陷入死循环？** 内核在 `sys_read`、`sys_wait`、`sys_schedstat` 中通过软件查页表向用户缓冲区写入数据，不会触发硬件用户态缺页异常。更关键的是，你在 lab3 实现 `sys_read` 时，在调用 `consoleread` / `copyout` 之前先调用了 `uvm_check_range(p->pagetable, buf, n, PTE_W)` 校验缓冲区写权限！而 sh 的命令缓冲区 `static char buf[64]` 位于 `.bss` 段（0x1000 页）。当 sh 执行完第一次 `fork()` 后，sh 自身的 0x1000 页变为 `PTE_W = 0, PTE_COW = 1`。下一轮循环 sh 调用 `gets(buf)` → `read(0, buf, 1)` 时，若 `uvm_check_range` 或 `copyout` 只认 `PTE_W == 1` 而不识别 `PTE_COW`，read 就会直接返回 -1，导致 sh 无限刷屏打印 `sh>`！

**修复方法**：在 `kernel/vm.c` 的 `copyout()` 以及 `uvm_check_range()`（当 `want_perm & PTE_W` 时）中，若发现目标页 `(*pte & PTE_W) == 0`：

- 先检查 `(*pte & PTE_COW) != 0`：若成立，调用 `cow_alloc(pagetable, va0)` 完成物理页分离并重新获取 pte；
- 若不带 `PTE_COW` 或 `cow_alloc` 返回负值，再返回 -1 拒绝写入。

**验证**：编译启动进入 `sh>`，依次运行 `hi` 与 `cowpair`。期望 cowpair 输出 `T5-2 copies delta = 2 (expect 2)` 与 `T5-2 PASS: pair-write exact 2 copies, data isolated`。

### 阶段四：exec 参数栈规整装配与零复制验证

**目标**：完善 `sys_exec` 与 `load_program / kexec`，将用户传入的 `argv[]` 参数按 RISC-V ABI 规整装配至新用户栈顶，并通过 `echo hi` 与 `zerocopy` 验证。

#### 1）提取用户空间参数字符串（sys_exec）

在 `sys_exec()` 中，除读取第 0 个参数 `path` 外，读取第 1 个参数 `uint64 uargv`（即用户态 `char **argv` 的首地址）。

为避免在 4 KB 内核栈上开辟大数组导致内核栈溢出，建议通过 `kalloc()` 分配 1 页临时内核缓冲区，在循环（下标 `0 <= argc < MAXARG`）中先用 `copyin` 从 `uargv + argc * sizeof(uint64)` 读出字符串指针 `uarg`：若 `uarg == 0` 则结束循环；否则用 `copyinstr` 将字符串拷入临时内核缓冲区，并在 `kexec` 返回后调用 `kfree` 释放该临时内核页。任何越界或非法指针均立即释放临时页并返回 -1。

#### 2）新用户栈顶的 argc / argv 规整布局

以执行 `exec("echo", ["echo", "hi", 0])`、新用户栈顶边界 `stack_top = 0x5000` 为例，从高地址向低地址依次压入：

**第一步（压入字符串本体）**：对于 `i = 0 .. argc - 1`，将 `sp` 下移 `strlen(argv[i]) + 1` 并按 16 字节向下对齐（`sp &= ~0xfull`），调用 `copyout` 将字符串拷入 `sp`，同时把该字符串的用户虚拟地址记录在内核数组 `ustack[i] = sp` 中。循环结束后置结尾哨兵 `ustack[argc] = 0`。

**第二步（对齐并压入指针数组 `ustack[0..argc]`）**：将 `sp` 下移 `(argc + 1) * sizeof(uint64)`，再执行一次 `sp &= ~0xfull`（将 8 字节对齐填充置于 `ustack[argc]` 哨兵与上方字符串区之间，确保最终 `sp` 既是 16 字节对齐栈顶，又是 `argv[0]` 的精确首地址），调用 `copyout` 将 `ustack[0..argc]` 一次性写入 `sp`。

```
stack_top = 0x5000 ———————— 用户栈顶高地址边界 ————————
0x4ff0 .. 0x4fff: 参数字符串 "hi\0" + 16B 对齐填充 (ustack[1] = 0x4ff0)
0x4fe0 .. 0x4fef: 参数字符串 "echo\0" + 16B 对齐填充 (ustack[0] = 0x4fe0)
0x4fd8 .. 0x4fdf: 8 字节对齐填充 (位于 ustack[2] 与字符串区之间)
0x4fd0 .. 0x4fd7: argv[2] = 0x0000000000000000 (NULL 结尾哨兵)
0x4fc8 .. 0x4fcf: argv[1] = 0x0000000000004ff0 (指向 "hi\0")
0x4fc0 .. 0x4fc7: argv[0] = 0x0000000000004fe0 (指向 "echo\0")
<—— 最终 p->tf->sp = 0x4fc0, p->tf->a1 = 0x4fc0 (满足 sp % 16 == 0)
```

> **【警告】`kexec` 返回值覆盖 `p->tf->a0` 的关键机制（必查）：** 在 RISC-V LP64 调用约定中，用户态 `main(int argc, char **argv)` 通过 `a0` 接收 `argc`、通过 `a1` 接收 `argv`。请注意：在 `kernel/syscall.c` 的 `syscall()` 函数中，系统调用处理函数返回后会执行 `p->tf->a0 = syscalls[num]()`；如果你在 `kexec` 中设置了 `p->tf->a0 = argc; p->tf->a1 = sp`；但函数末尾仍沿用 `lab2-lab4` 的写法 `return 0`；那么 `syscall()` 会用返回值 `0` 把 `p->tf->a0` 覆盖掉，导致用户程序收到的 `argc` 永远为 `0`！正确写法：设置 `p->tf->sp = sp; p->tf->a1 = sp`；并令 `load_program / kexec / sys_exec` 成功时 `return argc;`（失败时返回 `-1`）。

**验证：**

1. 在 `sh` 下输入 `echo hi`，期望输出第一行 `hi`，第二行 `T5-3 PASS: argc=2 argv[0]=echo aligned`。
2. 在 `sh` 下输入 `zerocopy`，期望子进程运行 `hi` 后输出 `T5-1 copies: ... (delta 1)`（或 `delta <= 2`）与 `T5-1 PASS: fork-immediately-exec ~zero copy`。在设计笔记中解释：为什么 fork 后立即 exec 时 `pmc(0)` 的增量不超过 2（提示：父子进程在 exec 替换地址空间前唯一会写入的是各自的用户栈页，且后写方会命中 `refcnt == 1` 原地恢复）。

## 2. 思考题

思考题不收书面答案，但须融入设计笔记，现场验收直接从以下题目及你的方案选型中抽选提问：

1. 写缺页异常（`scause == 15`）发生时，内核依据哪些条件区分"合法的 COW 页面写入"与"向只读代码段或未映射地址的非法写入"？判定依据依次检查 PTE 的哪些标志位？
2. trampoline 与 trapframe 页为什么绝不能参与 COW？假设错误地把 trapframe 页也设为父子共享或清除 `PTE_W` 设为只读，系统会在哪个具体瞬间、哪条汇编指令处以什么方式崩溃？
3. 在双核（-smp 2）并发环境下，物理页引用计数的增减为什么必须加自旋锁（或使用硬件原子指令）保护？请构造一个具体的双核指令交错序列，说明不加锁时引用计数如何被算错，以及算错后会引发怎样的释放后使用（Use-After-Free）或双重释放连锁故障。

## 3. 排查思路

遇到故障时先对照下表检查代码：

| 症状 | 排查方向 |
|---|---|
| 阶段一启动即触发 `panic("kfree: refcnt underflow")` | 检查 `kinit()` 初始化空闲物理页池时，是否在调用 `kfree(pa)` 前将该页的 `refcnt` 预置为 1 |
| 启动后 sh 首次运行命令即崩溃，或父子进程数据出现大量 `0x5a` | 检查 `kfree(void *pa)` 中的 `memset(pa, 0x5a, PGSIZE)` 是否已移至 `--refcnt == 0` 分支内部（若留在函数开头，任一进程分离或退出都会抹毁共享物理页） |
| 阶段二改完 `uvmcopy` 后，一运行 fork 就触发 `panic("uvmcopy")` | 检查 `uvmcopy` 是否对 `PTE_V == 0` 的页面调用了 `panic`（必须改为 `continue` 跳过 `LAB3_GUARD_PAGES` 栈下未映射保护页） |
| sh 执行完第一条命令回到提示符后，无限快速刷屏打印 `sh>` | sh 的 `static char buf[64]` 在首次 fork 后变为 COW 只读页；检查 `uvm_check_range(..., PTE_W)` 与 `copyout()` 是否均已支持对 `PTE_COW` 页面调用 `cow_alloc` 分离 |
| 程序一写变量就卡死，终端无输出或反复触发同一地址的 `scause=15` | 检查 `uvmcopy` 与 `cow_alloc` 修改 PTE 后是否调用了 `sfence_vma()` 刷新 TLB；检查 `cow_alloc` 是否确实置上了 `PTE_W` 并清除了 `PTE_COW` |
| fork 后父子进程修改各自变量却互相污染对方数据 | 检查 `uvmcopy` 是否只清除了子进程 PTE 的 `PTE_W` 而忘记清除父进程自身 `*pte` 的 `PTE_W`（或未执行 `sfence_vma()`） |
| cowpair 数据校验通过，但报 `T5-2 copies delta = 4 (expect 2)` | ① 检查 `cow_alloc` 是否实现了 `kref_get(old_pa) == 1` 原地恢复 `PTE_W` 的优化；② 检查是否误将原地恢复也计入了 `pmc(0)`；③ 双核下检查 `cow_alloc` 是否加锁防止双核同时看到 `refcnt == 2` 重复拷贝 |
| `echo hi` 报 `T5-3 FAIL: invalid argc=0` | 检查 `kexec / load_program` 成功时是否 `return argc;`（若 `return 0;`，`syscall()` 中的 `p->tf->a0 = syscalls[num]()` 会用 0 覆盖 `p->tf->a0`） |
| `echo hi` 报 `T5-3 FAIL: argv=... not 16-byte aligned` | 检查压入 `(argc + 1) * sizeof(uint64)` 指针数组前是否对最终 `sp` 执行了 `sp &= ~0xfULL`，且对齐填充必须位于 `ustack[argc]` 与字符串区之间而非 `argv[0]` 下方 |
| 运行 lab4 回归测试 bench 时中途失败退出，随后 sh 无法再 fork | 检查是否将 `LAB5_COW_BUDGET` 实现成了"全局累计达上限即报错杀死进程"；应改为按单进程计数并在达上限时打印一次降级告警后继续完成拷贝 |

## 4. 交付与验收

- **自测程序（`user/cowtest.c`）**：自行编写综合测试程序并加入 `UPROGS`，至少覆盖：
  1. 单页多轮交替 COW 写与引用计数守恒；
  2. 多子进程并发 COW 写与退出后 `pmc(1)` 归零；
  3. 向只读代码段（如虚拟地址 0x0）非法写入被内核终止且内核继续正常运行；
  4. 触发 `LAB5_COW_BUDGET` 配额降级行为；
  5. exec 参数传递与非法指针拒绝。

- **全量回归**：依次运行 lab4 的 bench、lab3 的 badaccess/memcap/vmtest、lab2 的 `inject_uart.py` 串口测试集，确保全部通过。

- **代码与文档归档**：
  ```bash
  git add -A
  git commit -m "feat(lab5): copy-on-write fork and argv stack setup"
  git tag lab5-submit
  git archive --format=zip -o 提交-lab5-<学号>.zip lab5-submit
  ```

- **现场验收内容**：
  1. 现场运行课程测试 `zerocopy`（T5-1 PASS，delta <= 2）、`cowpair`（T5-2 PASS，delta == 2）、`echo hi`（T5-3 PASS）及自编 `cowtest`；
  2. 运行 lab4 回归测试 bench 与 lab3 回归测试 memcap（验证无物理页泄漏）；
  3. 结合设计笔记与源码回答三道问题（覆盖 COW 三阶段状态演进、`copyout` 写 COW 页与 `sfence_vma`、exec 参数栈布局与寄存器交接）。

- **可选加分与跨章知识对照回顾**：若在完成 lab5 后更新了 lab0 图纸二（`02-exec 数据结构快照.md`），补注 exec 真实用户栈顶 argc/argv 十六进制布局及 fork -> COW 共享 -> 写缺页分离 -> exit 物理页引用计数演进，可在现场验收时出示作为加分参考。