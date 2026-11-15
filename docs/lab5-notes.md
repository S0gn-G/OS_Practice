# lab5 设计笔记（COW fork、物理页引用计数与 exec 参数栈）

> 学号 2024302111292
> 个性化参数：`LAB5_REFCNT_SCHEME=2`、`LAB5_KILL_SEMANTICS=0`、`LAB5_COW_BUDGET=188`（128 + 60）
> 相关参数：`LAB3_GUARD_PAGES=1`、`LAB3_MEMCAP_DELTA=12`、`USERSTACK=1`、`MAXARG=32`
> 基线：`lab5-start`（ba3a644）　交付：待打 `lab5-submit`
>
> 本文按说明书阶段组织：先说清楚状态与不变式，再给出代码落点；最后统一记录测试证据、思考题和已知边界。

---

## 一、总览

| 阶段 | 主要内容 | 代码位置 |
| --- | --- | --- |
| 一 | 物理页 `refcnt[]`、`kalloc/kfree` 计数语义、`kref_*`、`pmc`、启动自测 | `kernel/kalloc.c`、`kernel/defs.h`、`kernel/sysproc.c`、`kernel/syscall.c`、`kernel/main.c` |
| 二 | `uvmcopy` 只读共享映射、代码段/guard 页处理、TLB 与回滚 | `kernel/vm.c`、`kernel/riscv.h` |
| 三 | `cow_alloc`、`usertrap` 的 `scause==15`、`copyout` COW 兼容、预算与 SMP 锁 | `kernel/vm.c`、`kernel/trap.c`、`kernel/proc.h`、`kernel/proc.c` |
| 四 | `exec` 参数提取与新用户栈 argc/argv 装配 | `kernel/sysfile.c`、`kernel/exec.c` |
| 交付 | 综合自测 `cowtest`、课程测试与回归 | `user/cowtest.c`、`Makefile` |

核心不变式：

1. 所有可分配物理页的权威计数是 `kmem.refcnt[]`，受 `kmem.lock` 保护；
2. `kalloc` 后计数为 1，`kfree` 先递减，只有递减到 0 才毒化并归还位图；
3. 可写页在 fork 后父子 PTE 都必须是 `PTE_W=0, PTE_COW=1`，只读代码段不带 `PTE_COW`；
4. 写缺页只有在“用户页、有效、带 `PTE_COW`、当前为只读”时才走 COW 分离；
5. 任何 PTE 修改后都要在返回用户态前执行 `sfence_vma()`。

---

## 二、COW 三张状态快照（设计笔记第一题）

以父子共享的一个可写数据页 `PA_0` 为例。页表项权限用简写：

```text
PTE：V R W X U COW（COW = bit 8）
```

### 时刻一：`fork()` 刚完成

`uvmcopy()` 对可写页执行：

```c
flags = (flags & ~PTE_W) | PTE_COW;  // 父子使用同一 flags
*pte = PA2PTE(pa) | flags;            // 父进程 PTE 也改成只读
mappages(new, i, PGSIZE, pa, flags);  // 子进程映射同一物理页
kref_inc(pa);
```

状态：

```text
父进程 PTE: PA_0 | V R - - U COW      (W=0, COW=1)
子进程 PTE: PA_0 | V R - - U COW      (W=0, COW=1)
物理页 PA_0: refcnt = 2
```

要点：

- 父 PTE 必须同步清 `PTE_W`；只改子 PTE 会导致父进程后续写入直接篡改共享页。
- 只读代码段（原本 `PTE_W=0` 且没有 `PTE_COW`）只 `kref_inc`，绝不加 COW 标记。
- guard 页和未映射空洞不参与，详见阶段二。

### 时刻二：子进程首次写入，触发 `scause=15`

`cow_alloc()` 读到 `refcnt == 2`，走慢路径：

```text
kalloc() -> PA_1（refcnt=1）
memmove(PA_1, PA_0, PGSIZE)
子 PTE = PA_1 | V R W U        (W=1, COW=0)
kcow_copy_inc()                 // pmc(0) + 1
kfree(PA_0)                     // refcnt 2 -> 1，不毒化
sfence_vma()
```

状态：

```text
父进程 PTE: PA_0 | V R - - U COW      (W=0, COW=1)
子进程 PTE: PA_1 | V R W U -          (W=1, COW=0)
PA_0: refcnt = 1（父进程独占，但 PTE 仍是 COW 只读）
PA_1: refcnt = 1（子进程私有可写）
```

`kfree(PA_0)` 后计数仍为 1，所以 `kfree` 必须直接返回，不能执行 `memset(0x5a)`；否则父进程的数据会被抹掉。

### 时刻三：父进程随后也写入

父进程再次触发 `scause=15`，`cow_alloc()` 读到 `refcnt == 1`：

```text
不调用 kalloc，不 memmove
父 PTE: PA_0 | V R W U -   (清 COW，置 W)
sfence_vma()
```

状态：

```text
父进程 PTE: PA_0 | V R W U -
子进程 PTE: PA_1 | V R W U -
PA_0: refcnt = 1
PA_1: refcnt = 1
```

此时**不需要第三块物理页**。最终只有两块物理页，各自 refcnt=1，父子数据已经隔离。若这里仍调用 `kalloc`，`cowpair` 的 `pmc(0)` 会从 2 变成 3 或 4，直接失败。

---

## 三、引用计数四个关键场景（设计笔记第二题）

| 场景 | 内核函数 | 对 refcnt 的操作 | 不这么做的后果 |
| --- | --- | --- | --- |
| 分配新物理页 | `kalloc()` | 摘页成功、离开临界区前置 `refcnt[idx] = 1` | 初始计数错误；第一次 `kfree` 下溢，或页面被提前回收 |
| fork 建立共享映射 | `uvmcopy()` | `mappages` 成功后 `kref_inc(pa)`；可写页同时清 W/置 COW，代码页只递增 | 先退出的进程把计数减到 0 并填 `0x5a`，另一进程数据损坏 |
| 写缺页分离旧页 | `cow_alloc()` | `kref_get(old_pa)`；`refcnt > 1` 时拷贝后 `kfree(old_pa)` 递减 | 旧页计数虚高，所有进程退出后仍不归零，物理页永久泄漏 |
| 进程退出解除映射 | `uvmunmap()` → `kfree()` | 每个映射递减一次；仅归零时毒化并归还空闲池 | 重复释放 panic，或页面不归还导致 memcap 提前 OOM |

代码落点：

- `kalloc()`：置 1；
- `uvmcopy()`：`mappages` 成功后 `kref_inc`，失败走 `uvmunmap` 回滚；
- `cow_alloc()`：快路径 `refcnt == 1` 原地恢复；慢路径拷贝后 `kfree(old_pa)`；
- `uvmunmap()`/`uvmfree()`：调用 `kfree`，最终由 `kfree` 递减。

### `kinit()` 与说明书的差异

说明书假设 `kinit()` 通过循环 `kfree(pa)` 把所有页放入空闲池，因此提示“在 kfree 前先把 refcnt 置 1 避免下溢”。本工程的 lab3 分配器是**直接置位图入池**，没有初始 `kfree` 循环，所以本实现采用：

```text
kinit(): refcnt[] 全部清 0，空闲页计数为 0
kalloc(): 从位图摘页后置 1
kfree(): 从 1 减到 0 时毒化并归还位图
```

这样既避免了下溢，也不需要伪造“初始引用”。若机械照搬“kinit 先置 1 再逐页 kfree”，反而会多一套与位图不一致的初始化逻辑。

### `kfree()` 的毒化位置

lab3 的 `kfree` 在函数开头就 `memset(pa, 0x01, PGSIZE)`。lab5 要求改为：

```c
if (kmem.refcnt[idx] < 1)
  panic("kfree: refcnt underflow");
if (--kmem.refcnt[idx] > 0) {
  release(&kmem.lock);
  return;                    // 仍被共享，绝不动数据
}
memset(pa, 0x5a, PGSIZE);    // 仅真正回收时毒化
BIT_SET(idx);
kmem.nfree++;
```

毒化值从 lab3 的 `0x01` 改成 lab5 规定的 `0x5a`；lab3 笔记中旧的 `0x01` 描述不再作为 lab5 的依据。

---

## 四、三种引用计数方案对比

本学号 `LAB5_REFCNT_SCHEME = 2`，但三种方案的比较仍然要能回答。

| 方案 | 内存开销 | 时间/并发 | 架构与接口约束 |
| --- | --- | --- | --- |
| 0：PTE 保留位 | 只需页表项 RSW 位 | 读写 PTE 快，但共享计数受位宽限制 | SV39 RSW 只有 bit 8/9；bit 8 给 `PTE_COW` 后只剩 bit 9，最多表达“溢出”而不能表达任意计数；`kfree(void *pa)` 没有 pagetable 参数，进程 B 也无法改进程 A 的 PTE |
| 1：全局物理页数组 | `32768 × 2B = 64KB` | `kalloc/kfree/kref_*` 都是 O(1)，同一把 `kmem.lock` | 简单、无架构位宽限制；`refcnt[]` 是权威计数 |
| 2：页表反向扫描 | 理论上可省 64KB，但扫描需要遍历页表 | 若每次 `kfree` 都扫描：约 `O(N_proc × N_pages²)` | 内核栈页、页表页本身不是用户叶子 PTE；退出路径已持有 `wait_lock`/`p->lock`，再跨进程扫描页表容易锁序死锁 |

### 为什么方案 2 仍然保留全局 `refcnt[]`

方案 2 的“反向扫描”适合用来**推导/核对**，不适合放进 `kfree` 热路径：

- `kfree` 必须对任意物理页 O(1) 完成递减与回收，否则 memcap 回收约 3.2 万页时会超时；
- 内核栈页、页表页不在用户叶子 PTE 中，扫描无法覆盖；
- `kfree` 只拿到 `pa`，没有“当前进程页表”参数，无法保证扫描到所有映射；
- 退出路径的锁序复杂，跨进程扫描会引入死锁风险。

因此本实现：

- `PTE_COW = (1L << 8)` 只表示写时复制共享态；
- 日常计数与回收全部使用 `kmem.refcnt[]`；
- 反向扫描只作为设计分析（可选在阶段一自测中写辅助函数核对单进程映射数），不在 `kfree` 主路径；
- 方案 0 才需要额外的 `PTE_RSW1`（bit 9）表达“三路及以上共享溢出”，本学号方案 2 不引入该位。

内存账：`(PHYSTOP - KERNBASE) / PGSIZE = 32768` 项，`uint16` 共 64KB；位图 4KB；两者都在 `.bss`。启动时 `kref_selftest()` 会打印 `free0`，当前约 32694 页（含内核映像和 12 页 memcap 保留区）。

---

## 五、阶段一：引用计数、分配器与 `pmc`

### 5.1 数据结构与锁

`kernel/kalloc.c` 的 `kmem` 增加：

```c
uint16 refcnt[TOTAL_PAGES];   // TOTAL_PAGES = (PHYSTOP-KERNBASE)/PGSIZE
uint64 cow_copy_count;       // 累计真实 COW 拷贝次数
```

`refcnt` 用 `(pa - KERNBASE) / PGSIZE` 索引，与位图索引不同；`pa2refidx()` 先调用 `pa2idx()` 校验该页确实在可分配区间，避免对内核映像或顶部 memcap 保留区误加减。位图、`nfree`、中点游标、`refcnt[]` 和 `cow_copy_count` 共用 `kmem.lock`。

### 5.2 接口

- `kref_inc(uint64 pa)`：只接受已分配（refcnt>=1）的可分配页；0 计数或 0xffff 溢出直接 panic。
- `kref_get(uint64 pa)`：读取计数，非法地址 panic。
- `kshared_count()`：扫描 `refcnt[i] > 1` 的页数，供 `pmc(1)`。
- `kcow_copy_count()` / `kcow_copy_inc()`：累计真实拷贝次数，供 `pmc(0)`。
- `kref_selftest()`：启动时验证 kalloc/inc/kfree 守恒。

### 5.3 `sys_pmc`

`SYS_pmc = 26`，在 `syscall.c` 注册，`sysproc.c` 实现：

```c
which == 0 -> kcow_copy_count()
which == 1 -> kshared_count()
其他       -> -1
```

`pmc(0)` 只统计 `cow_alloc` 中真正 `kalloc + memmove` 的次数；`refcnt == 1` 的原地恢复不计入。`pmc(1)` 是当前 `refcnt > 1` 的物理页数，包含代码页共享，因此测试中应使用“前后基线差”而不是绝对为 0 的假设。

### 5.4 启动自测

`main()` 在 `kinit()` 后调用 `kref_selftest()`：

- `free0` 记录初始空闲页；
- `kalloc` 后 `kref_get == 1`；
- 两次 `kref_inc` 后 `kref_get == 3`、`kshared_count == shared0 + 1`；
- 两次 `kfree` 后计数为 2、1，整页数据仍是测试图案，没有被 `0x5a` 覆盖；
- 第三次 `kfree` 后 `kalloc_nfree() == free0`、`kshared_count() == shared0`。

实测输出：

```text
kref selftest: kalloc refcnt=1, +2 inc -> 3, shared=1
kref selftest: refcnt 3 -> 2 -> 1, page data intact
kref selftest: PASS free=32694 shared=0
```

---

## 六、阶段二：`uvmcopy` 只读共享

### 6.1 实现

对父进程 `[0, sz)` 的每一页：

1. `walk` 为空或 `PTE_V == 0`：跳过未分配页；
2. `PTE_U == 0`：跳过 guard 页（见 6.2）；
3. 取 `pa = PTE2PA(*pte)`、`flags = PTE_FLAGS(*pte)`；
4. 若 `flags & PTE_W`：
   - `flags = (flags & ~PTE_W) | PTE_COW`；
   - `*pte = PA2PTE(pa) | flags`，父进程自己也变只读；
5. `mappages(new, i, PGSIZE, pa, flags)`；
6. **成功之后**才 `kref_inc(pa)`；
7. 循环结束 `sfence_vma()`。

只读代码段原本没有 `PTE_W`，保持原 flags 共享并 `kref_inc`；绝不加 `PTE_COW`，否则非法写代码段会被误判成合法 COW 写。

### 6.2 为什么还要跳过 `PTE_U == 0`

说明书按“guard 页 `PTE_V == 0`”描述，但本工程 lab3 的 guard 页是**有效但清 `PTE_U`** 的哑映射（`uvmclear` 只清 `PTE_U`，保留 `PTE_V/R/W`）。因此 `uvmcopy` 必须同时检查：

```c
if ((*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
  continue;
```

这样 guard 页不会进入 COW，也不会被错误共享。`TRAMPOLINE`/`TRAPFRAME` 在 `[0, sz)` 之外，本来就不会经过 `uvmcopy`。

### 6.3 TLB 与回滚

- 父 PTE 修改后，父进程 TLB 可能仍缓存可写翻译；`uvmcopy` 返回前执行 `sfence_vma()`。
- `mappages` 失败：
  - 第 i 页尚未 `kref_inc`，不会多计数；
  - `uvmunmap(new, 0, i / PGSIZE, 1)` 释放前面已映射的 child 页，每页 `kfree` 递减一次；
  - 错误路径也执行 `sfence_vma()`，父 PTE 的只读改动立即生效；
  - 第 i 页父 PTE 可能已经改成 COW 但 refcnt 仍为 1；父进程下次写该页会走 `refcnt == 1` 原地恢复，不会泄漏。

只完成阶段二、不完成阶段三时，`sh` fork 返回用户态后的第一次写栈就会触发 `scause=15` 并被杀死，所以两阶段必须联合验证。

---

## 七、阶段三：写缺页、`cow_alloc` 与 `copyout`

### 7.1 `cow_alloc` 的判定顺序

对 `va`：

1. `va >= MAXVA` → -1；
2. `PGROUNDDOWN(va)` 后 `walk`，PTE 为空或 `PTE_V == 0` → -1；
3. `PTE_U == 0` → -1（guard/非用户页）；
4. `PTE_W != 0` → 0（已经可写，无需处理）；
5. `PTE_COW == 0` → -1（只读代码段或普通只读页，非法写）。

通过后再取 `old_pa = PTE2PA(*pte)`，用 `kref_get(old_pa)` 分流。

### 7.2 快路径：`refcnt == 1`

说明其他共享者已经分离或退出，本进程是唯一持有者：

```c
*pte = (*pte & ~PTE_COW) | PTE_W;
sfence_vma();
```

不 `kalloc`、不 `memmove`、不增加 `p->cow_copies`、不计入 `pmc(0)`。这是 `cowpair` 增量严格为 2 的关键。

### 7.3 慢路径：`refcnt > 1`

```text
new_pa = kalloc()
p->cow_copies++
if (p->cow_copies == 188) 打印一次 [cow] 降级告警
memmove(new_pa, old_pa, PGSIZE)        // 先拷贝
*pte = PA2PTE(new_pa) | (PTE_FLAGS(*pte) & ~PTE_COW) | PTE_W
kcow_copy_inc()
kfree(old_pa)                          // 后递减旧页
sfence_vma()
```

顺序不能反：

- 先 `kfree(old_pa)` 再拷贝，旧页计数可能归零并被 `0x5a` 毒化，拷贝到的是垃圾；
- 先改 PTE 再拷贝，其他 hart 可能通过新映射读到未初始化数据；
- 不 `kfree(old_pa)` 会永久泄漏旧页。

### 7.4 SMP 串行化

`cow_alloc` 外层用 `cow_lock` 包住“检查 refcnt → kalloc/memmove → kfree old”的整个过程。若两个 hart 同时读到 `refcnt == 2`，会各自分配并拷贝一次，`cowpair` 的 delta 会变成 3/4。锁序为：

```text
cow_lock -> kmem.lock
```

`kfree`/`kref_*` 只拿 `kmem.lock`，没有反向路径；`uvmcopy` 不拿 `cow_lock`，但父进程在 fork 时不会同时在自己的另一 hart 上执行用户写缺页。

### 7.5 `usertrap` 的 `scause == 15`

本学号 `LAB5_KILL_SEMANTICS = 0`：

```c
if (LAB5_KILL_SEMANTICS == 0 && killed(p))
  kexit(-1);                 // 已 killed：不调用 cow_alloc，不做复制
if (cow_alloc(p->pagetable, va) < 0) {
  if (vmfault(p->pagetable, p->sz, va, 0) == 0) {
    printk(...); setkilled(p);
  }
}
```

为什么还要在 `cow_alloc` 失败后调用一次 `vmfault`：

- `scause=15` 不只来自 COW，本工程 `sbrk` 支持 lazy 分配；
- 对 `[0, p->sz)` 内尚未映射的页，`vmfault` 会按需建立可写页；
- 对于代码页、guard 页、越界页，`vmfault` 看到已映射或越界会返回 0，随后打印并 kill；
- 若不保留这条兼容路径，memcap 等依赖 lazy sbrk 的测试会失败。

`scause == 13` 仍走原来的 `vmfault` 读缺页路径；COW 页的 `PTE_R` 一直保留，读操作不会触发 COW。

### 7.6 `copyout` 兼容

内核写用户缓冲区（`read`、`wait` 的 status、`schedstat`）不经过用户态缺页，必须由软件查页表：

```c
pte = walk(pagetable, va0, 0);
if ((*pte & PTE_W) == 0) {
  if ((*pte & PTE_COW) == 0)
    return -1;
  if (cow_alloc(pagetable, va0) < 0)
    return -1;
  pa0 = walkaddr(pagetable, va0);
  pte = walk(pagetable, va0, 0);
  if (pa0 == 0 || pte == 0 || (*pte & PTE_W) == 0)
    return -1;
}
```

`sh` 的 `static char buf[64]` 位于 `.bss` 的 0x1000 页；第一次 fork 后该页变成 COW。下一轮 `gets(buf)` → `read` → `consoleread` → `either_copyout` → `copyout`，若不在这里分离，`read` 返回 -1，`sh` 会无限刷 `sh>`。

### 7.7 `uvm_check_range` 的说明

说明书提到同时修改 `copyout()` 与 `uvm_check_range()`，但本工程中**没有 `uvm_check_range()` 这个函数**：lab2/lab3 的 `sys_read` 走 `consoleread → either_copyout → copyout`，写权限最终都落在 `copyout`。因此本实现只改 `copyout`，并在阶段三测试中通过 `sh` 连续命令验证；这属于“按本工程实际调用链适配”，不是遗漏。

### 7.8 配额

`struct proc` 增加 `int cow_copies`，`allocproc()` 初始化为 0。`cow_alloc` 只在真正拷贝时递增；达到 `LAB5_COW_BUDGET=188` 时打印一次：

```text
[cow] pid=<pid> reached LAB5_COW_BUDGET=188, downgrade: continue copying
```

然后继续拷贝，不杀进程、不设全局上限。子进程 fork 后 `cow_copies` 从 0 开始（`allocproc` 初始化），父进程的计数持续到进程退出。

---

## 八、阶段四：exec 参数栈

### 8.1 `sys_exec` 提取参数

`sys_exec()` 已经完成：

- `argstr(0, path, MAXPATH)` 取程序名；
- `argaddr(1, &uargv)` 取用户态 `char **`；
- 循环 `0 <= i < MAXARG`：`fetchaddr(uargv + i*8)` 取字符串指针，`fetchstr` 拷入内核页；
- 遇到 `uarg == 0` 结束并设 `argv[i] = 0`；
- 任何非法指针立即释放已分配的字符串页并返回 -1；
- `kexec` 返回后统一 `kfree` 这些临时页。

当前实现是“每个字符串一页”（最多 32 页），而不是说明书建议的“整次 exec 一页临时缓冲区”。这样做的原因：

- 避免 4KB 内核栈上开大数组；
- 每个字符串独立页，`fetchstr` 最大 `PGSIZE`，释放路径简单；
- 32 页约 128KB，在 128MB 物理内存和 memcap 上限内可接受。

### 8.2 `kexec` 的栈布局

算法：

1. 统计 `argc`；`argv == 0` 视为 `argc = 0`（`forkret` 执行首个 `sh` 时使用）；
2. 在新 pagetable 上映射代码/数据段、guard 页、`USERSTACK` 页；
3. 从 `sp = totalsz` 开始，对 `i = 0..argc-1`：
   ```text
   sp -= strlen(argv[i]) + 1;
   sp &= ~0xf;
   copyout(pagetable, totalsz, sp, argv[i], len);
   ustack[i] = sp;
   ```
4. `ustack[argc] = 0`；
5. `sp -= (argc + 1) * 8; sp &= ~0xf;`
6. `copyout(pagetable, totalsz, sp, (char *)ustack, (argc + 1) * 8)`；
7. 设置 `tf->sp = sp`、`tf->a1 = sp`，`kexec` 返回 `argc`；
8. 提交 `p->pagetable = pagetable`、`p->sz = totalsz`，释放旧页表。

以 `exec("echo", ["echo", "hi", 0])`、`stack_top = 0x5000` 为例（本实现按 i=0..argc-1 向低地址压，字符串地址顺序与说明书示意图相反，但指针数组指向正确位置）：

```text
0x5000  栈顶
0x4ff0  "echo\0" + 11B 对齐填充      ustack[0] = 0x4ff0
0x4fe0  "hi\0"   + 13B 对齐填充      ustack[1] = 0x4fe0
0x4fd8  .. 0x4fdf  8B 对齐间隙
0x4fd0  argv[2] = 0x0000000000000000
0x4fc8  argv[1] = 0x0000000000004fe0
0x4fc0  argv[0] = 0x0000000000004ff0
最终 sp = 0x4fc0（16 字节对齐），tf->a1 = 0x4fc0，kexec 返回 argc=2
```

判定只看：

- `sp % 16 == 0`；
- `argv[0]` 指向字符串；
- `argv[argc] == 0`；
- 每个 `argv[i]` 是有效非空字符串。

字符串的排列顺序不影响这些判据；本实现把 argv[0] 放在高地址，argv[argc-1] 放在低地址，符合“从高到低压栈”的算法。

### 8.3 `argc` 的返回路径

关键点：`syscall()` 在系统调用处理函数返回后执行：

```c
p->trapframe->a0 = syscalls[num]();
```

所以 `kexec` 成功时必须 `return argc`，`sys_exec` 原样返回它；若仍 `return 0`，用户程序收到的 `argc` 永远是 0，`echo hi` 会报：

```text
T5-3 FAIL: invalid argc=0
```

`tf->a1` 由 `kexec` 设置为 `sp`；`tf->a0` 不在这里写，留给 `syscall()`（或 `forkret` 中的赋值）写入。

### 8.4 失败路径

- 所有 `copyout`、`uvmalloc`、`mappages` 失败都走 `bad:`；
- `bad:` 按 `totalsz`（若尚未计算则按 `sz`）释放新 pagetable；
- **在参数栈复制成功之前不修改 `p->trapframe`**，因此 `exec` 失败时旧进程的寄存器、epc、sp 和旧地址空间都保持不变；
- `argv == 0` 时仍写入一个 `argv[0] = 0` 的哨兵数组，`a1` 指向它；`sh` 的 `main(void)` 不关心。

### 8.5 `zerocopy` 为什么 delta 不超过 2

`fork()` 后子进程立即 `exec("hi", argv)`：

- 子进程在 exec 前唯一会写的是自己的用户栈（构造 argv 局部变量、函数调用压栈）；
- 栈页在 fork 后是 COW；子进程写栈时，若父进程仍在共享，`refcnt=2`，发生 1 次拷贝；父进程随后通常不写同一栈页，命中 `refcnt=1` 原地恢复；
- exec 立即替换地址空间，父进程的代码/数据/堆页从未被复制；
- 因此 `pmc(0)` 增量通常为 1，最多 2（栈页先后写各一次）。

实测：

```text
T5-1 copies: 0 -> 1 (delta 1)
T5-1 PASS: fork-immediately-exec ~zero copy
```

---

## 九、测试与证据

### 9.1 课程测试

| 测试 | 结果 |
| --- | --- |
| `cowpair` | `T5-2 copies delta = 2 (expect 2)`、`T5-2 PASS`（`-smp 1` 和 `-smp 2` 均通过） |
| `zerocopy` | `T5-1 copies: 0 -> 1 (delta 1)`、`T5-1 PASS` |
| `echo hi` | `T5-3 PASS: argc=2 argv[0]=echo aligned` |
| `badaccess` | `TEST-3a PASS`、`TEST-3b PASS` |
| `memcap` | `TEST-4 PASS: OOM returned error after 2027 chunks` |
| `bench` | `RESULT concurrent_children = 8`、`PASS: bench` |

### 9.2 自编 `cowtest`

`user/cowtest.c` 覆盖五项：

1. 单页 3 轮父子交替 COW 写，检查数据隔离与 `pmc(1)` 回到基线；
2. 4 个子进程并发写同一 COW 页，全部退出后共享页数回基线；
3. 子进程写虚拟地址 0（只读代码段）被内核杀死，父进程和内核继续运行；
4. 200 页 COW 写，超过 `LAB5_COW_BUDGET=188`，验证 `[cow]` 降级告警后继续完成；
5. `exec("echo", argv)` 参数传递成功；非法 argv 指针、非法字符串指针均返回 -1。

实测：

```text
T5-4-1 PASS: single-page COW rounds=3 shared=0 copies=6
T5-4-2 PASS: 4 concurrent COW children, shared=0
T5-4-3 PASS: read-only code write killed (status=-1), kernel alive
[cow] pid=11 reached LAB5_COW_BUDGET=188, downgrade: continue copying
T5-4-4 PASS: budget downgrade survived, copies delta=201 (expect >=200, warn at 188)
T5-3 PASS: argc=2 argv[0]=echo aligned
T5-4-5 PASS: exec argv delivered, invalid pointers rejected
T5-4 PASS: cowtest all checks passed
```

以上 `cowtest` 在 `-smp 1` 与 `-smp 2` 下均通过。

`cowtest` 的一个实现细节：用户程序被内核从虚拟地址 0 进入，因此 `cowtest.c` 必须让 `main` 位于 `.text` 的最前面。GCC 会把静态辅助函数重排到 `main` 前，所以本程序用：

```c
#define HELPER __attribute__((section(".text.helpers")))
```

把所有辅助函数/测试函数放到 `.text.helpers`，`main` 留在 `.text` 起始处；否则会从 `fill_page` 的 `sb` 指令开始执行，出现 `stval=0x1` 的假故障。这个坑与 lab5 的 COW 逻辑无关，但属于本工程“入口固定为 0”的构建约束。

### 9.3 边界观察

- `echo hi` 的 `hi` 行后可能多一个空行：预置 `sh.c` 的 `parse_args` 只按空格/Tab 分词，`gets` 把行尾 `\n` 留在 `argv[1]` 中；`echo` 再补一个换行。`echo.c` 的断言和 `T5-3 PASS` 不受影响，且预置 `sh.c` 明确标注“请勿修改”，故未改动。
- `pmc(1)` 是全局共享页数，测试中应比较前后基线；`sh` 自身在 fork 等待期间也可能持有共享页。
- `kref_selftest()` 不是运行 COW 的必要条件，但它是阶段一说明书要求的启动自测和现场证据，保留。

---

## 十、思考题

### 1. `scause == 15` 如何区分合法 COW 与非法写？

依次检查：

1. `va < MAXVA`；
2. `walk(pagetable, PGROUNDDOWN(va), 0)` 非空，且 `PTE_V != 0`；
3. `PTE_U != 0`；
4. 若 `PTE_W != 0`，说明已经可写，直接返回成功；
5. 若 `PTE_COW == 0`，说明是只读代码段/普通只读页，非法，返回 -1；
6. 只有 `PTE_COW != 0` 才进入分离。

只要任何一步失败，`usertrap` 再调用 `vmfault` 尝试 lazy-sbrk；`vmfault` 也失败就打印并 `setkilled`。这样：

- 写代码段：PTE 有效、U=1，但没有 COW → kill；
- 写 guard 页：U=0 → kill；
- 写未映射的 lazy 页：PTE 无效，但 `va < p->sz` → `vmfault` 分配；
- 写越界地址：`vmfault` 检查 `va >= psz` 返回 0 → kill。

### 2. 为什么 trampoline/trapframe 绝不能参与 COW？

- `TRAMPOLINE`/`TRAPFRAME` 由 `proc_pagetable()` 单独映射，地址在 `[0, sz)` 之外，`uvmcopy` 不会遍历到它们。
- `trapframe` 是每个进程私有的“寄存器现场”：`trampoline.S` 的 `uservec` 一进入内核就用 `sd` 把用户寄存器保存到 `TRAPFRAME`，`userret` 再 `ld` 恢复；其中还有 `kernel_sp`、`kernel_satp`、`kernel_trap`、`kernel_hartid` 等内核返回现场。
- 若把 trapframe 清 `PTE_W`：
  - `uservec` 的第一条 `sd` 就会向只读页写，产生 Store Page Fault；此时仍在 trampoline 的汇编路径、尚未进入正常的 `usertrap` C 代码，内核没有为这个地址准备 COW 分离，通常会落到 `kerneltrap` 的 unexpected scause/panic，或在 trap 入口反复异常。
- 若让父子共享 trapframe：
  - 父/子任意一方进入内核都会覆盖同一份 `a0`、`epc`、`kernel_sp`、`kernel_satp`；返回用户态时恢复到错误的寄存器/页表/栈，轻则数据错乱，重则跳到错误地址或使用错误 `satp`。
- `TRAMPOLINE` 本身是只读代码映射，所有进程共享同一物理页，但它从不被写，也不需要 COW；`trapframe` 必须每个进程独立且可写。

### 3. 双核下引用计数为什么必须加锁？

`refcnt` 的“读-改-写”不是原子操作。反例（refcnt 初值为 1）：

```text
hart A: kfree(pa) 读 refcnt = 1
hart B: kfree(pa) 读 refcnt = 1
hart A: refcnt = 0，毒化、归还位图
hart B: refcnt = 0，再次毒化/归还位图
```

结果：同一页被释放两次，位图 double-free panic，或该页已分给其他进程后被 B 再次毒化/回收，造成 UAF。

另一个交错：

```text
hart A: kref_inc(pa) 读 refcnt = 1
hart B: kfree(pa)    读 refcnt = 1，写 0，回收
hart A: 写 refcnt = 2
```

结果：页面已经回到空闲池，但计数变成 2，后续分配者拿到该页后又被旧映射写入，数据损坏/泄漏。

本实现：

- `kref_inc`、`kref_get`、`kfree`、`kshared_count`、`kcow_copy_count` 全部在 `kmem.lock` 内完成读改写；
- `cow_alloc` 再用 `cow_lock` 串行化“检查 refcnt → kalloc/memmove → kfree old”，避免两个 hart 同时看到 `refcnt == 2` 各复制一次；
- 锁序固定为 `cow_lock -> kmem.lock`，没有反向获取，避免死锁。

---

## 十一、已知边界与交付清单

已完成：

- 阶段一：refcnt、kalloc/kfree、kref 接口、`pmc`、`kref_selftest`；
- 阶段二：`uvmcopy` 只读共享、代码段/guard、TLB、回滚；
- 阶段三：`cow_alloc`、`usertrap scause=15`、`copyout`、预算、SMP 锁；
- 阶段四：exec 参数栈、`echo hi`、`zerocopy`；
- 自编 `cowtest.c` 并加入 `UPROGS`；
- 课程测试和 lab2/lab3/lab4 回归。

待交付：

- 打 `lab5-submit` 标签；
- `git archive --format=zip -o 提交-lab5-2024302111292.zip lab5-submit`；
- 可选：更新 lab0 图纸二，补注 exec 真实栈顶 argc/argv 十六进制布局和 COW 引用计数演进，作为加分参考。
