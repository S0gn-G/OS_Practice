#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "course_sid.h"
#include "defs.h"

volatile static int started = 0;

static char digits[] = "0123456789abcdef";

//
// 输出一行文本, 并返回该行所有字节的 ASCII 码累加和(32 位回绕)。
// 输出与统计在同一遍循环里完成, 因此校验和必然与实跑输出逐字节一致。
//
static uint32 emitline(char *s) {
  uint32 chk = 0;

  for (; *s != '\0'; s++) {
    consputc(*s & 0xff);
    chk = (chk + (uint32)(*s & 0xff)) & 0xffffffffu;
  }

  return chk;
}

//
// 除基取余法把无符号数转成文本: 先得到低位到高位, 再逆序写入 buf,
// 返回写出的字节数(不含结尾 '\0')。fmtuint 是格式化层与上层
// (main.c 的 Banner)共用的唯一一份数值转换实现。
//
int fmtuint(uint64 x, int base, char *buf) {
  char tmp[24];
  int k = 0;
  int n = 0;

  do {
    tmp[k++] = digits[x % base];
  } while ((x /= base) != 0);

  // tmp 中是逆序的低位->高位, 逆序搬回 buf。
  while (k > 0)
    buf[n++] = tmp[--k];

  buf[n] = '\0';
  return n;
}

//
// 生成协议 0 的正文到 buf(含行尾换行), 返回字节数。
// 数值部分调用 fmtuint, 与 printk 的 %d / %x 使用同一份转换实现。
//
static int buildbanner(char *buf, int cap) {
  int n = 0;
  char *p;
  char num[24];
  int k, i;

  // "OSLAB1 sid="
  for (p = "OSLAB1 sid="; *p && n < cap - 1; p++)
    buf[n++] = *p;

  // 学号十进制(%d 的等价转换)
  k = fmtuint((uint64)COURSE_SID, 10, num);
  for (i = 0; i < k && n < cap - 1; i++)
    buf[n++] = num[i];

  // " mod97=0x"
  for (p = " mod97=0x"; *p && n < cap - 1; p++)
    buf[n++] = *p;

  // 学号 % 97 的小写十六进制, 无前导零
  k = fmtuint((uint64)(COURSE_SID % 97), 16, num);
  for (i = 0; i < k && n < cap - 1; i++)
    buf[n++] = num[i];

  // 行尾换行
  if (n < cap - 1)
    buf[n++] = '\n';

  buf[n] = '\0';
  return n;
}

//
// 学号 Banner 协议(见 kernel/course_sid.h 的 LAB1_BANNER_PROTOCOL):
//   协议 0: 输出一行, 行尾换行;
//   协议 1: 在协议 0 基础上, 每个字节(含行尾换行)后紧跟一个 '.';
//   协议 2: 在协议 0 基础上, 换行后追加一行 [chk=校验和](校验和为最后输出)。
//
static void banner(void) {
  char line[64];
  uint32 chk;
  int n, i;

  n = buildbanner(line, sizeof(line));

  switch (LAB1_BANNER_PROTOCOL) {
  case 1:
    // 逐字节输出, 每个字节(含行尾 '\n')后紧跟一个 '.'。
    for (i = 0; i < n; i++) {
      printk("%c", line[i]);
      printk(".");
    }
    break;

  case 2:
    // 输出正文(ASCII 累加和/32 位回绕), 换行后回显校验和。
    chk = emitline(line);
    printk("[chk=%d]\n", chk);
    break;

  default:
    // 协议 0: 直接输出正文本行。
    printk("%s", line);
    break;
  }
}

// start() jumps here in supervisor mode on all CPUs.
void main() {
  if (cpuid() == 0) {
    consoleinit();
    printkinit();

    banner();

    kinit();            // physical page allocator //
    kref_selftest();    // lab5 stage 1: refcnt conservation self-test
    kvminit();          // create kernel page table
    kvminithart();      // turn on paging
    procinit();         // process table
    trapinit();         // trap vectors
    trapinithart();     // install kernel trap vector
    plicinit();         // set up interrupt controller
    plicinithart();     // ask PLIC for device interrupts
    // binit();            // buffer cache
    // iinit();            // inode table
    // fileinit();         // file table
    // virtio_disk_init(); // emulated hard disk
    userinit();         // first user process

    __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
  } else {
    while (__atomic_load_n(&started, __ATOMIC_ACQUIRE) == 0)
      ;

    printk("hart %d starting\n", cpuid());
    kvminithart();  // turn on paging
    trapinithart(); // install kernel trap vector
    plicinithart(); // ask PLIC for device interrupts
  }

  scheduler();
}
