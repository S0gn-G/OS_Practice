// 自编综合测试 · lab6 阶段四
//
// 覆盖《实验说明书》第 4 节要求的四类场景：
//   1. 普通文件的创建、写入、fstat 元数据校验与重读比对；
//   2. 硬链接 link/unlink，含"先 open、再 unlink、后继续读写并 close
//      延迟释放"的场景；
//   3. 跨越 12 KB NDIRECT 边界的 16 KB 大文件，覆盖一级间接块分配与
//      unlink 后的块回收；
//   4. mkdir / chdir 嵌套路径解析，以及非空目录禁止 unlink。
#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#define BIGSZ (16 * 1024) // 12 KB 直接块 + 4 KB 落入一级间接块

static char wbuf[BIGSZ];
static char rbuf[BIGSZ];

static void fail(const char *what, int line) {
  printf("FSTEST FAIL: %s (line %d)\n", what, line);
  exit(1);
}

#define CHECK(cond, what)                                                      \
  do {                                                                         \
    if (!(cond))                                                               \
      fail(what, __LINE__);                                                    \
  } while (0)

// 清掉上一次运行可能留下的文件，保证 fstest 可以重复执行。
static void cleanup(void) {
  unlink("f1");
  unlink("f2");
  unlink("f2l");
  unlink("big");
  unlink("d1/d2/f4");
  unlink("d1/d2");
  unlink("d1/d3");
  unlink("d1");
}

// 1. 创建 / 写入 / fstat 元数据 / 重读比对。
static void test_basic(void) {
  struct stat st;
  int fd, i, n;

  for (i = 0; i < 512; i++)
    wbuf[i] = (char)('A' + i % 26);

  fd = open("f1", O_CREATE | O_RDWR | O_TRUNC);
  CHECK(fd >= 0, "create f1");
  CHECK(write(fd, wbuf, 512) == 512, "write f1");
  CHECK(fstat(fd, &st) == 0, "fstat f1");
  CHECK(st.type == T_FILE, "f1 type");
  CHECK(st.nlink == 1, "f1 nlink");
  CHECK(st.size == 512, "f1 size");
  CHECK(st.ino > 0, "f1 ino");
  close(fd);

  fd = open("f1", O_RDONLY);
  CHECK(fd >= 0, "reopen f1");
  n = read(fd, rbuf, sizeof(rbuf));
  CHECK(n == 512, "read f1");
  for (i = 0; i < 512; i++)
    CHECK(rbuf[i] == wbuf[i], "f1 content");
  close(fd);
  CHECK(unlink("f1") == 0, "unlink f1");
  printf("FSTEST 1 PASS: create/write/fstat/re-read\n");
}

// 2. 硬链接 + 先 open 再 unlink 的延迟释放。
static void test_link_unlink(void) {
  struct stat st;
  int fd, fd2, n;

  fd = open("f2", O_CREATE | O_RDWR | O_TRUNC);
  CHECK(fd >= 0, "create f2");
  CHECK(write(fd, "hello", 5) == 5, "write f2");
  close(fd);

  CHECK(link("f2", "f2l") == 0, "link f2 -> f2l");
  fd = open("f2", O_RDWR);
  CHECK(fd >= 0, "open f2");
  CHECK(fstat(fd, &st) == 0, "fstat f2");
  CHECK(st.nlink == 2, "f2 nlink after link");

  // 删掉其中一个名字后，已经打开的描述符必须仍然可用。
  CHECK(unlink("f2") == 0, "unlink f2");
  n = read(fd, rbuf, 5);
  CHECK(n == 5, "read after unlink");
  CHECK(memcmp(rbuf, "hello", 5) == 0, "content after unlink");
  CHECK(write(fd, "world", 5) == 5, "write after unlink");

  // 通过另一个链接名读到的应是同一份数据。
  fd2 = open("f2l", O_RDONLY);
  CHECK(fd2 >= 0, "open f2l");
  n = read(fd2, rbuf, 10);
  CHECK(n == 10, "read via f2l");
  CHECK(memcmp(rbuf, "helloworld", 10) == 0, "shared content");
  close(fd2);

  // 最后一个名字也删掉，但 fd 仍打开，磁盘 inode 不应被立即回收。
  CHECK(unlink("f2l") == 0, "unlink f2l");
  CHECK(open("f2l", O_RDONLY) < 0, "f2l no longer resolvable");
  close(fd); // 最后一个引用关闭，itrunc + ifree 在此发生
  CHECK(open("f2l", O_RDONLY) < 0, "f2l gone after close");
  printf("FSTEST 2 PASS: link/unlink + open-then-unlink delayed free\n");
}

// 3. 16 KB 大文件：覆盖一级间接块；反复创建/校验/删除验证块回收。
static void test_big(void) {
  struct stat st;
  int fd, i, n, round;

  for (round = 0; round < 3; round++) {
    for (i = 0; i < BIGSZ; i++)
      wbuf[i] = (char)(i * 7 + round * 31 + 1);

    fd = open("big", O_CREATE | O_RDWR | O_TRUNC);
    CHECK(fd >= 0, "create big");
    CHECK(write(fd, wbuf, BIGSZ) == BIGSZ, "write big");
    CHECK(fstat(fd, &st) == 0, "fstat big");
    CHECK(st.size == BIGSZ, "big size");
    close(fd);

    fd = open("big", O_RDONLY);
    CHECK(fd >= 0, "reopen big");
    n = 0;
    while (n < BIGSZ) {
      int m = read(fd, rbuf + n, BIGSZ - n);
      CHECK(m > 0, "read big");
      n += m;
    }
    CHECK(n == BIGSZ, "big read length");
    close(fd);
    for (i = 0; i < BIGSZ; i++)
      CHECK(rbuf[i] == wbuf[i], "big content");
    CHECK(unlink("big") == 0, "unlink big");
  }
  printf("FSTEST 3 PASS: 16KB indirect blocks, 3 create/verify/unlink rounds\n");
}

// 4. 目录嵌套、路径解析与非空目录保护。
static void test_dirs(void) {
  int fd;

  CHECK(mkdir("d1") == 0, "mkdir d1");
  CHECK(mkdir("d1/d2") == 0, "mkdir d1/d2");
  CHECK(unlink("d1") < 0, "unlink non-empty d1 must fail");
  CHECK(unlink(".") < 0, "unlink . must fail");
  CHECK(unlink("..") < 0, "unlink .. must fail");

  CHECK(chdir("d1") == 0, "chdir d1");
  CHECK(mkdir("d3") == 0, "mkdir d3");
  CHECK(chdir("d2") == 0, "chdir d2");
  fd = open("f4", O_CREATE | O_RDWR | O_TRUNC);
  CHECK(fd >= 0, "create d2/f4");
  CHECK(write(fd, "dir", 3) == 3, "write d2/f4");
  close(fd);

  CHECK(chdir("..") == 0, "chdir ..");
  CHECK(unlink("d2") < 0, "unlink non-empty d2 must fail");
  CHECK(unlink("d2/f4") == 0, "unlink d2/f4");
  CHECK(unlink("d2") == 0, "unlink empty d2");
  CHECK(unlink("d3") == 0, "unlink d3");
  CHECK(chdir("..") == 0, "chdir back to root");
  CHECK(unlink("d1") == 0, "unlink empty d1");
  printf("FSTEST 4 PASS: mkdir/chdir nesting, non-empty dir protected\n");
}

int main(void) {
  cleanup();
  test_basic();
  test_link_unlink();
  test_big();
  test_dirs();
  printf("FSTEST PASS: all checks passed\n");
  exit(0);
}
