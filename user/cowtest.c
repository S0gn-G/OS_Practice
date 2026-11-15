// 自编 lab5 综合测试: 单页交替 COW、多子进程并发、只读代码段非法写、
// LAB5_COW_BUDGET 降级、exec 参数传递与非法指针拒绝。
#include "kernel/types.h"
#include "user/user.h"

#define PAGE          4096
#define ROUNDS        3
#define MULTI_CHILDREN 4
#define BUDGET_PAGES  200

// Keep helpers out of .text so main() stays at virtual address 0 (the kernel
// enters user programs at 0; see kernel/exec.c).
#define HELPER __attribute__((section(".text.helpers")))

// User programs are loaded at virtual address 0 and must place main() first in
// .text; keep all helpers below this function (or provide prototypes here).
static HELPER void test_single_page(void);
static HELPER void test_multi_child(void);
static HELPER void test_bad_write(void);
static HELPER void test_budget(void);
static HELPER void test_exec(void);

int main(void) {
  printf("T5-4 cowtest begin\n");

  test_single_page();
  test_multi_child();
  test_bad_write();
  test_budget();
  test_exec();

  printf("T5-4 PASS: cowtest all checks passed\n");
  exit(0);
}

static HELPER void fail(const char* msg) {
  printf("T5-4 FAIL: %s\n", msg);
  exit(1);
}

static HELPER void fill_page(volatile char* p, unsigned char v) {
  for (int i = 0; i < PAGE; i += 64)
    p[i] = (char)v;
}

static HELPER void check_page(volatile char* p, unsigned char v, const char* msg) {
  for (int i = 0; i < PAGE; i += 64)
    if ((unsigned char)p[i] != v)
      fail(msg);
}

// 1) 单页多轮交替 COW 写，并检查每轮结束后共享页数回到基线。
static HELPER void test_single_page(void) {
  volatile char* p = (volatile char*)sbrk(PAGE);
  if (p == (volatile char*)-1)
    fail("test1 sbrk");

  fill_page(p, 0x11);
  unsigned long long shared0 = pmc(1);
  unsigned long long copies0 = pmc(0);

  for (int round = 0; round < ROUNDS; round++) {
    int pid = fork();
    if (pid < 0)
      fail("test1 fork");

    if (pid == 0) {
      fill_page(p, (unsigned char)(0x20 + round));
      check_page(p, (unsigned char)(0x20 + round), "test1 child read-back");
      exit(0);
    }

    fill_page(p, (unsigned char)(0x40 + round));
    check_page(p, (unsigned char)(0x40 + round), "test1 parent read-back");

    int st;
    if (wait(&st) != pid || st != 0)
      fail("test1 child status");
  }

  if (pmc(1) != shared0)
    fail("test1 shared page count not restored");

  printf("T5-4-1 PASS: single-page COW rounds=%d shared=%llu copies=%llu\n",
         ROUNDS, pmc(1), pmc(0) - copies0);
}

// 2) 多个子进程并发写同一 COW 页，全部退出后共享页数回到基线。
static HELPER void test_multi_child(void) {
  volatile char* p = (volatile char*)sbrk(PAGE);
  if (p == (volatile char*)-1)
    fail("test2 sbrk");

  fill_page(p, 0x11);
  unsigned long long shared0 = pmc(1);
  int pids[MULTI_CHILDREN];

  for (int i = 0; i < MULTI_CHILDREN; i++) {
    pids[i] = fork();
    if (pids[i] < 0)
      fail("test2 fork");
    if (pids[i] == 0) {
      fill_page(p, (unsigned char)(0x50 + i));
      check_page(p, (unsigned char)(0x50 + i), "test2 child read-back");
      pause(2); // 尽量让多个子进程同时处于共享/写缺页状态
      exit(0);
    }
  }

  fill_page(p, 0x66);
  check_page(p, 0x66, "test2 parent read-back");

  for (int i = 0; i < MULTI_CHILDREN; i++) {
    int st;
    if (wait(&st) != pids[i] || st != 0)
      fail("test2 child status");
  }

  if (pmc(1) != shared0)
    fail("test2 shared page count not restored");

  printf("T5-4-2 PASS: %d concurrent COW children, shared=%llu\n",
         MULTI_CHILDREN, pmc(1));
}

// 3) 写只读代码段（虚拟地址 0）必须被内核终止，父进程和内核继续存活。
static HELPER void test_bad_write(void) {
  int pid = fork();
  if (pid < 0)
    fail("test3 fork");

  if (pid == 0) {
    *(volatile int*)0 = 1; // 代码段 R-X，不应允许写
    printf("T5-4 FAIL: write to address 0 survived\n");
    exit(0);
  }

  int st;
  if (wait(&st) != pid)
    fail("test3 wait");
  if (st == 0)
    fail("test3 write to code page was not killed");

  printf("T5-4-3 PASS: read-only code write killed (status=%d), kernel alive\n", st);
}

// 4) 单进程做超过 LAB5_COW_BUDGET(188) 次真实拷贝，验证降级后继续运行。
static HELPER void test_budget(void) {
  volatile char* base = (volatile char*)sbrk(BUDGET_PAGES * PAGE);
  if (base == (volatile char*)-1)
    fail("test4 sbrk");

  for (int i = 0; i < BUDGET_PAGES; i++)
    base[i * PAGE] = 0x11;

  unsigned long long copies0 = pmc(0);
  unsigned long long shared0 = pmc(1);

  int pid = fork();
  if (pid < 0)
    fail("test4 fork");

  if (pid == 0) {
    for (int i = 0; i < BUDGET_PAGES; i++)
      base[i * PAGE] = 0x22;
    for (int i = 0; i < BUDGET_PAGES; i++)
      if (base[i * PAGE] != 0x22)
        fail("test4 child read-back");
    exit(0);
  }

  int st;
  if (wait(&st) != pid || st != 0)
    fail("test4 child status");

  for (int i = 0; i < BUDGET_PAGES; i++)
    if (base[i * PAGE] != 0x11)
      fail("test4 parent data corrupted");

  unsigned long long delta = pmc(0) - copies0;
  if (delta < BUDGET_PAGES)
    fail("test4 too few COW copies");
  if (pmc(1) != shared0)
    fail("test4 shared page count not restored");

  printf("T5-4-4 PASS: budget downgrade survived, copies delta=%llu (expect >=%d, warn at 188)\n",
         delta, BUDGET_PAGES);
}

// 5) exec 正常参数传递，以及非法 argv/字符串指针必须返回 -1 且不破坏当前进程。
static HELPER void test_exec(void) {
  int pid = fork();
  if (pid < 0)
    fail("test5 fork");

  if (pid == 0) {
    char* argv[] = {"echo", "cowtest-exec", 0};
    exec("echo", argv);
    printf("T5-4 FAIL: exec echo returned\n");
    exit(1);
  }

  int st;
  if (wait(&st) != pid || st != 0)
    fail("test5 valid exec argv");

  // 非法 argv 数组指针：应返回 -1，子进程用 42 标记“正确拒绝”。
  pid = fork();
  if (pid < 0)
    fail("test5 fork bad argv");
  if (pid == 0) {
    int r = exec("hi", (char**)0xdead0000UL);
    exit(r == -1 ? 42 : 0); // 若 exec 意外成功，hi 会以 0 退出
  }
  if (wait(&st) != pid || st != 42)
    fail("test5 bad argv not rejected");

  // 非法字符串指针：字符串页无法 copyinstr，应返回 -1。
  pid = fork();
  if (pid < 0)
    fail("test5 fork bad string");
  if (pid == 0) {
    char* bad[] = {"hi", (char*)0xdead0000UL, 0};
    int r = exec("hi", bad);
    exit(r == -1 ? 43 : 0);
  }
  if (wait(&st) != pid || st != 43)
    fail("test5 bad string not rejected");

  printf("T5-4-5 PASS: exec argv delivered, invalid pointers rejected\n");
}
