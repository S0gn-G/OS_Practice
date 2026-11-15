//
// 物理页分配器(lab3 阶段一):位图空闲管理 + 中点顺序 + 内存配额。
//
//   位图: 有序空闲链表单页释放是 O(n), memcap 的万页级回收会退化成 O(n^2);
//         位图 1 bit/页(128MB 仅 4KB 元数据, 静态放 .bss), 释放 O(1),
//         分配顺序只是"扫描方向"的选择。
//   中点: 本学号 LAB3_ALLOC_ORDER=2, 策略直接写死为"从受管区间中点向两侧
//         扩散", 不做宏分支。
//   配额: 内存上限 = 总页数 - LAB3_MEMCAP_DELTA。kinit 只把前 usable_pages 页
//         标为空闲, 顶部 delta 页从不进位图 —— 上限是硬保证, nfree 归零即 OOM。
//   锁:   kalloc/kfree 会被多个 hart 并发调用, 位图、nfree、中点游标与
//         refcnt[] 统一由 kmem.lock 保护。kalloc 在锁内摘页并置 refcnt=1、
//         锁外清零(页已私有); kfree 在锁内递减 refcnt, 仅当归零时才填垃圾
//         并置位, 置位后页才重新对其他 hart 可见。
//
//   refcnt: lab5 的物理页引用计数。同一物理页可被父子进程的页表同时映射,
//         因此 kfree 的语义从"立即回收"变为"递减计数, 仅归零时回收"。
//
#include "types.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "course_sid.h"
#include "defs.h"

extern char end[]; // first address after kernel, defined by kernel.ld

// 位图按"全部 RAM 都受管"的上界静态开辟: (PHYSTOP-KERNBASE)/PGSIZE/64 = 512 字
#define BITMAP_WORDS (((PHYSTOP - KERNBASE) / PGSIZE) / 64)

// 物理页总数(128MB / 4KB = 32768)。refcnt[] 按 (pa - KERNBASE) >> 12 索引,
// 每个物理页 1 项(uint16, 共 64KB), 与空闲位图共用 kmem.lock。
#define TOTAL_PAGES (((PHYSTOP - KERNBASE) / PGSIZE))

//
// 分配器的全部状态。kmem.lock 保护可变部分(位图、nfree、中点游标): 它们必须
// 作为一个整体原子地修改, 否则两个 hart 可能摘到同一页, 或 nfree 与位图失配。
// total_pages/usable_pages 只在 kinit 的锁内写入, 之后只读, 故统计接口免锁。
//
static struct {
  struct spinlock lock; // kmem.lock

  uint64 freebitmap[BITMAP_WORDS];
  uint16 refcnt[TOTAL_PAGES]; // 每页引用计数, 0 表示空闲, kalloc 置 1

  uint64 managed_start; // 第一个受管物理页(已页对齐)
  uint64 total_pages;   // 受管页数
  uint64 usable_pages;  // 可分配页数 = total_pages - LAB3_MEMCAP_DELTA
  uint64 nfree;         // 当前空闲(可分配)页数

  uint64 cow_copy_count; // lab5: cow_alloc 实际分配并拷贝的累计次数(pmc(0))

  uint64 mid;              // 中点序起点
  uint64 cur_up, cur_down; // 两个只前进的游标
  int up_alive, down_alive;
} kmem;

#define BIT_ISSET(i) (((kmem.freebitmap[(i) / 64]) >> ((i) % 64)) & 1UL)
#define BIT_SET(i) (kmem.freebitmap[(i) / 64] |= (1UL << ((i) % 64)))
#define BIT_CLR(i) (kmem.freebitmap[(i) / 64] &= ~(1UL << ((i) % 64)))

//
// 物理地址 -> 位图下标。只接受受管且可分配区间内的页: 顶部 LAB3_MEMCAP_DELTA
// 页是保留配额, 从未发出, 因此合法释放不会落到那里。
// 调用者必须持有 kmem.lock。
//
static int pa2idx(uint64 pa, uint64* idx) {
  if ((pa % PGSIZE) != 0 || pa < kmem.managed_start)
    return -1;
  uint64 i = (pa - kmem.managed_start) / PGSIZE;
  if (i >= kmem.usable_pages)
    return -1;
  *idx = i;
  return 0;
}

//
// 物理地址 -> refcnt[] 下标。refcnt 按 lab5 约定覆盖整个 RAM:
//   refcnt[(pa - KERNBASE) / PGSIZE]
// 先用 pa2idx 校验该页确实属于可分配区间, 避免对内核映像或顶部保留区
// 误加/误减计数。调用者必须持有 kmem.lock。
//
static int pa2refidx(uint64 pa, uint64* idx) {
  uint64 bidx;

  if (pa2idx(pa, &bidx) != 0)
    return -1;
  *idx = (pa - KERNBASE) / PGSIZE;
  return 0;
}

//
// 从 from(含)向上找第一个空闲位; 成功写 *out 返回 0, 找不到返回 -1。
// 逐位判而不用 __builtin_ctzl: rv64gc 无 Zbb, 内建函数会落到 libgcc 的
// __ctzdi2, 而本工程用裸 ld + -nostdlib 链接, 会造成未定义符号。
// 调用者必须持有 kmem.lock。
//
static int find_up(uint64 from, uint64* out) {
  if (from >= kmem.usable_pages)
    return -1;
  uint64 w = from / 64;
  uint64 b = from % 64;
  for (;;) {
    uint64 word = kmem.freebitmap[w];
    for (; b < 64; b++) {
      if (word & (1UL << b)) {
        uint64 i = w * 64 + b;
        if (i >= kmem.usable_pages)
          return -1; // 哨兵位, 正常不会置位
        *out = i;
        return 0;
      }
    }
    if (++w >= (uint64)BITMAP_WORDS)
      return -1;
    b = 0;
  }
}

// 从 from(含)向下找第一个空闲位。调用者必须持有 kmem.lock。
static int find_down(uint64 from, uint64* out) {
  if (from >= kmem.usable_pages)
    from = kmem.usable_pages - 1;
  uint64 w = from / 64;
  uint64 b = from % 64;
  for (;;) {
    uint64 word = kmem.freebitmap[w];
    for (;;) {
      if (word & (1UL << b)) {
        *out = w * 64 + b;
        return 0;
      }
      if (b == 0)
        break;
      b--;
    }
    if (w == 0)
      return -1;
    w--;
    b = 63;
  }
}

//
// 中点序: 分配序列为 mid, mid-1, mid+1, mid-2, mid+2, ...
// 每轮先试离 mid 更近的一侧(等距时优先低地址, 保证首取正是 mid); 某方向扫到
// 边界即报废; 两游标都报废而 nfree 仍大于 0, 说明释放出的空洞落在游标身后,
// 此时把游标重置回 mid 再试一轮(回绕)。
// 调用者必须持有 kmem.lock。
//
static int mid_alloc(uint64* out) {
  int wrapped = 0;

  for (;;) {
    uint64 du = kmem.up_alive ? (kmem.cur_up - kmem.mid) : (uint64)-1;
    uint64 dd = kmem.down_alive ? (kmem.mid - kmem.cur_down) : (uint64)-1;

    if (!kmem.up_alive && !kmem.down_alive) {
      if (wrapped)
        return -1; // 真的没有空闲页了
      kmem.cur_up = kmem.mid;
      kmem.cur_down = (kmem.mid == 0) ? 0 : kmem.mid - 1;
      kmem.up_alive = 1;
      kmem.down_alive = (kmem.mid > 0);
      wrapped = 1;
      continue;
    }

    if (dd <= du) {
      if (find_down(kmem.cur_down, out) == 0) {
        if (*out == 0)
          kmem.down_alive = 0;
        else
          kmem.cur_down = *out - 1;
        return 0;
      }
      kmem.down_alive = 0; // 本侧已扫尽
    } else {
      if (find_up(kmem.cur_up, out) == 0) {
        if (*out + 1 >= kmem.usable_pages)
          kmem.up_alive = 0;
        else
          kmem.cur_up = *out + 1;
        return 0;
      }
      kmem.up_alive = 0;
    }
  }
}

//
// 初始化: 界定受管区间, 把前 usable_pages 页标为空闲(顶部 delta 页不置位)。
// 先建锁再改状态; kinit 在其它 hart 启动前由 main 调用, 加锁只是让"所有状态
// 访问都持 kmem.lock"这条不变量没有例外。
//
void kinit() {
  initlock(&kmem.lock, "kmem");
  acquire(&kmem.lock);

  kmem.managed_start = PGROUNDUP((uint64)end);
  if (kmem.managed_start >= PHYSTOP)
    panic("kinit: no managed memory");
  kmem.total_pages = (PHYSTOP - kmem.managed_start) / PGSIZE;
  if (kmem.total_pages <= (uint64)LAB3_MEMCAP_DELTA)
    panic("kinit: LAB3_MEMCAP_DELTA too large");
  kmem.usable_pages = kmem.total_pages - (uint64)LAB3_MEMCAP_DELTA;

  // 空闲页的 refcnt 为 0; kalloc 摘页时置 1。不沿用"kinit 先置 1 再
  // 逐页 kfree"的写法, 因为本分配器是直接置位图入池, 没有初始 kfree 循环。
  memset(kmem.refcnt, 0, sizeof(kmem.refcnt));
  kmem.cow_copy_count = 0;

  memset(kmem.freebitmap, 0, sizeof(kmem.freebitmap));
  for (uint64 i = 0; i < kmem.usable_pages; i++)
    BIT_SET(i);
  kmem.nfree = kmem.usable_pages;

  kmem.mid = kmem.usable_pages / 2;
  kmem.cur_up = kmem.mid;
  kmem.cur_down = (kmem.mid == 0) ? 0 : kmem.mid - 1;
  kmem.up_alive = 1;
  kmem.down_alive = (kmem.mid > 0);

  release(&kmem.lock);
}

//
// 释放一页。先递减 refcnt: 仍有其他页表映射(refcnt > 0)时直接返回, 绝不动
// 页内容; 仅当归零时才填垃圾并归还空闲位图。非法地址/未对齐/计数下溢
// 都视为不变量违反, 直接 panic。
//
void kfree(void* pa) {
  uint64 idx, ridx;

  acquire(&kmem.lock);

  if (pa2idx((uint64)pa, &idx) != 0)
    panic("kfree: bad pa");
  if (pa2refidx((uint64)pa, &ridx) != 0)
    panic("kfree: bad pa");
  if (kmem.refcnt[ridx] < 1)
    panic("kfree: refcnt underflow");

  kmem.refcnt[ridx]--;

  // 仍被其他页表共享: 保留数据, 不回收。
  if (kmem.refcnt[ridx] > 0) {
    release(&kmem.lock);
    return;
  }

  // 归零: 此时才允许毒化并归还空闲池。
  if (BIT_ISSET(idx))
    panic("kfree: double free");

  memset(pa, 0x5a, PGSIZE); // junk, 仅在真正回收时执行
  BIT_SET(idx);
  kmem.nfree++;

  release(&kmem.lock);
}

//
// 分配一页: 4KB 对齐、内容清零(数据安全隔离); 无空闲页(含触顶配额)返回空指针。
// 摘页与 refcnt 置 1 在锁内完成; 清零在锁外做, 因为该页从 release 起已归本
// hart 私有。
//
void* kalloc(void) {
  uint64 idx, ridx;
  void* pa;

  acquire(&kmem.lock);

  if (kmem.nfree == 0) {
    release(&kmem.lock);
    return 0;
  }
  if (mid_alloc(&idx) != 0)
    panic("kalloc: nfree inconsistent"); // nfree>0 却找不到空闲位 = 位图坏了

  BIT_CLR(idx);
  kmem.nfree--;

  pa = (void*)(kmem.managed_start + idx * PGSIZE);
  if (pa2refidx((uint64)pa, &ridx) != 0)
    panic("kalloc: bad page");
  kmem.refcnt[ridx] = 1; // 新分配的页从 1 开始计数

  release(&kmem.lock);

  memset(pa, 0, PGSIZE);
  return pa;
}

// ---- lab5: 物理页引用计数接口(kref_*) ----

//
// 递增一页的引用计数。只接受已分配(refcnt >= 1)、且属于可分配区间的页;
// 对空闲页递增说明调用方漏掉了分配或重复映射, 直接 panic。
//
void kref_inc(uint64 pa) {
  uint64 ridx;

  acquire(&kmem.lock);
  if (pa2refidx(pa, &ridx) != 0)
    panic("kref_inc: bad pa");
  if (kmem.refcnt[ridx] == 0)
    panic("kref_inc: free page");
  if (kmem.refcnt[ridx] == (uint16)-1)
    panic("kref_inc: refcnt overflow");
  kmem.refcnt[ridx]++;
  release(&kmem.lock);
}

//
// 读取一页的引用计数。调用者用它判断 COW 页是否已独占(refcnt == 1)。
// 非法地址同样视为不变量违反。
//
uint64 kref_get(uint64 pa) {
  uint64 ridx;
  uint64 n;

  acquire(&kmem.lock);
  if (pa2refidx(pa, &ridx) != 0)
    panic("kref_get: bad pa");
  n = kmem.refcnt[ridx];
  release(&kmem.lock);
  return n;
}

// 当前处于共享状态(refcnt > 1)的物理页数, 供 pmc(1) 读取。
uint64 kshared_count(void) {
  uint64 n = 0;

  acquire(&kmem.lock);
  for (uint64 i = 0; i < TOTAL_PAGES; i++)
    if (kmem.refcnt[i] > 1)
      n++;
  release(&kmem.lock);
  return n;
}

// 自启动以来 cow_alloc 实际分配新页并拷贝的累计次数, 供 pmc(0) 读取。
uint64 kcow_copy_count(void) {
  uint64 n;

  acquire(&kmem.lock);
  n = kmem.cow_copy_count;
  release(&kmem.lock);
  return n;
}

// 供 stage 3 的 cow_alloc 在真正完成一次拷贝后调用。
void kcow_copy_inc(void) {
  acquire(&kmem.lock);
  kmem.cow_copy_count++;
  release(&kmem.lock);
}

// ---- 只读统计接口(自检、回滚验证与现场演示用) ----

uint64 kalloc_nfree(void) {
  acquire(&kmem.lock);
  uint64 n = kmem.nfree;
  release(&kmem.lock);
  return n;
}

uint64 kalloc_total(void) {
  return kmem.total_pages; // kinit 之后不再改变
}

uint64 kalloc_usable(void) {
  return kmem.usable_pages; // kinit 之后不再改变
}

//
// lab5 阶段一自测: 分配 -> 两次 kref_inc -> 两次 kfree -> 第三次 kfree。
// 验证 kalloc 置 1、共享递增、归零前不毒化、第三次归零后空闲页数复原。
//
void kref_selftest(void) {
  const uint64 pattern = 0x1122334455667788ULL;
  volatile uint64* p;
  uint64 free0, shared0;

  free0 = kalloc_nfree();
  shared0 = kshared_count();

  p = (volatile uint64*)kalloc();
  if (p == 0)
    panic("kref_selftest: kalloc");

  if (kref_get((uint64)p) != 1)
    panic("kref_selftest: kalloc refcnt != 1");

  kref_inc((uint64)p);
  kref_inc((uint64)p);
  if (kref_get((uint64)p) != 3)
    panic("kref_selftest: two inc refcnt != 3");
  if (kshared_count() != shared0 + 1)
    panic("kref_selftest: shared count != shared0 + 1");
  printk("kref selftest: kalloc refcnt=1, +2 inc -> 3, shared=%lu\n", shared0 + 1);

  // 填满整页, 用于验证共享释放路径不会提前毒化数据。
  for (uint64 i = 0; i < PGSIZE / sizeof(uint64); i++)
    p[i] = pattern;

  kfree((void*)p);
  if (kref_get((uint64)p) != 2)
    panic("kref_selftest: first kfree refcnt != 2");
  kfree((void*)p);
  if (kref_get((uint64)p) != 1)
    panic("kref_selftest: second kfree refcnt != 1");
  if (p[0] != pattern || p[PGSIZE / sizeof(uint64) - 1] != pattern)
    panic("kref_selftest: shared page poisoned before refcnt reached 0");
  printk("kref selftest: refcnt 3 -> 2 -> 1, page data intact\n");

  kfree((void*)p);
  if (kalloc_nfree() != free0)
    panic("kref_selftest: free page count not restored");
  if (kshared_count() != shared0)
    panic("kref_selftest: shared count not restored");
  printk("kref selftest: PASS free=%lu shared=%lu\n", kalloc_nfree(), kshared_count());
}
