// mlfq_obs.c - lab4 MLFQ (policy ID 2) observation program.
//
// The build embeds a flat binary and kexec() starts it at offset 0, so main()
// must be the first function emitted in this file.
//
// Case 1: five pure-compute children start in level 0.  Their quanta are
// 3, 6, 12 and 24 ticks.  The parent samples schedstat(2) periodically; a
// child keeps its accumulated slice while it is preempted or waiting for its
// level to run, so all four tiers should eventually be visible.
//
// Case 2: a compute child is first allowed to fall to level 3.  Then an
// interactive child that works for about one tick and calls pause(1) is
// created.  The interactive child must keep getting CPU (it stays at level 0)
// while the level-3 compute child still makes progress.
#include "common.h"

#define NCHILD 3
#define CHILD_TICKS 500

static int kids[NCHILD];
static int seen;

int main(void) {
  unsigned long dl = deadline_after(CHILD_TICKS);

  for (int i = 0; i < NCHILD; i++) {
    int pid = fork();
    ASSERT(pid >= 0, "fork failed");
    if (pid == 0) {
      burn_until(dl);
      exit(0);
    }
    kids[i] = pid;
  }

  // Sample every 10 ticks.  Stop as soon as all four tiers have been seen.
  for (int s = 0; s < 40 && seen != 15; s++) {
    pause(10);
    for (int i = 0; i < NCHILD; i++) {
      int cpu, slice;
      if (schedstat(kids[i], &cpu, &slice) == 0) {
        if (slice == 3)
          seen |= 1;
        else if (slice == 6)
          seen |= 2;
        else if (slice == 12)
          seen |= 4;
        else if (slice == 24)
          seen |= 8;
      }
    }
  }

  for (int i = 0; i < NCHILD; i++)
    kill(kids[i]);
  for (int i = 0; i < NCHILD; i++)
    wait(0);

  printf("RESULT mlfq_slices = 3:%d 6:%d 12:%d 24:%d\n",
         !!(seen & 1), !!(seen & 2), !!(seen & 4), !!(seen & 8));
  ASSERT(seen == 15, "MLFQ slice tiers missing");

  // ---- Case 2: interactive vs level-3 compute ----
  unsigned long per = tick_cycles();
  unsigned long dl2 = deadline_after(180);

  int bg = fork();
  ASSERT(bg >= 0, "fork background failed");
  if (bg == 0) {
    burn_until(dl2);
    exit(0);
  }

  // A compute child needs 3 + 6 + 12 = 21 ticks to reach level 3.
  pause(40);

  int ip = fork();
  ASSERT(ip >= 0, "fork interactive failed");
  if (ip == 0) {
    // Work for about 1.2 ticks, then sleep.  The process never exhausts
    // its 3-tick level-0 quantum, so it stays at the top queue.
    while (time_rdtime() < dl2) {
      unsigned long t0 = time_rdtime();
      while (time_rdtime() - t0 < per * 12 / 10)
        ;
      pause(1);
    }
    exit(0);
  }

  int ibase = cpu_of(ip), bbase = cpu_of(bg);
  ASSERT(ibase >= 0 && bbase >= 0, "schedstat case2 baseline failed");

  int idelta = 0, bdelta = 0, max_islice = 0;
  for (int w = 0; w < 10; w++) {
    pause(5);
    int ic, is, bc, bs;
    ASSERT(schedstat(ip, &ic, &is) == 0, "schedstat interactive failed");
    ASSERT(schedstat(bg, &bc, &bs) == 0, "schedstat background failed");
    if (is > max_islice)
      max_islice = is;
    idelta = ic - ibase;
    bdelta = bc - bbase;
  }

  printf("RESULT mlfq_interactive = i:%d bg:%d islice:%d\n",
         idelta, bdelta, max_islice);
  ASSERT(idelta > 0, "interactive process got no CPU");
  ASSERT(bdelta > 0, "background process got no CPU");
  ASSERT(max_islice < 3, "interactive exhausted level-0 quantum");

  kill(ip);
  kill(bg);
  wait(0);
  wait(0);

  PASS("mlfq");
  return 0;
}
