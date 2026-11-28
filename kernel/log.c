#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "course_sid.h"
#include "buf.h"

// Write-ahead log (lab6).
//
// A transaction may modify at most LOG_PIN_CAP blocks.  Every block that
// log_write() registers is pinned with bpin() so the buffer cache (which
// is smaller than the on-disk log: LAB6_BUF_SLOTS < LAB6_LOG_BLOCKS) can
// never write an uncommitted block back to its home location.
//
// Commit is the classic four-step protocol:
//   1. copy the dirty cache blocks into the log data blocks (write_log)
//   2. write the log header with n > 0 (write_head) -- the commit point
//   3. copy the log data blocks back to their home blocks (install_trans)
//   4. zero the log header's n (write_head again)
//
// recover_from_log() replays step 3 at boot when the header survived with
// n > 0, i.e. when the machine died between the commit point and step 4.

// Cache-pinning budget and per-operation block budget (see section 0.3 of
// the lab manual).  Always keep 3 slots free for directory lookups, bitmap
// scans and the buffers commit() needs to move the log blocks around.
// For this course id LAB6_BUF_SLOTS is 12, so LAB6_BUF_SLOTS - 3 == 9 is
// smaller than both LAB6_LOG_BLOCKS (36) and MAXOPBLOCKS (10).
#define LOG_PIN_CAP (LAB6_BUF_SLOTS - 3) // 9
#define OP_MAX_BLOCKS LOG_PIN_CAP        // 9

// Crash injection points used by stage 3.  The numbers must match the stage
// numbering in kernel/crash.c and doc/lab6/crashmap.md.
#define CRASH_LOG_WRITING  1 // write_log(): log data blocks half written
#define CRASH_LOG_WRITTEN  2 // commit(): log data written, header not yet
#define CRASH_HEADER_DONE  3 // commit(): header (n > 0) durable, no install
#define CRASH_INSTALL_HALF 4 // install_trans(): home blocks half written
#define CRASH_INSTALL_DONE 5 // install done, header not yet cleared

// On-disk log header: n == 0 means no committed transaction; n > 0 means
// the following n log data blocks (log.start+1 .. log.start+n) belong to
// the committed transaction and must be installed at block[0..n-1].
struct logheader {
  int n;
  int block[LAB6_LOG_BLOCKS];
};

struct log {
  struct spinlock lock;
  int start;
  int outstanding; // how many FS sys calls are executing.
  int committing;  // in commit(), please wait.
  int dev;
  int ncommit;
  struct logheader lh;
};
struct log log;

static void recover_from_log(void);
static void commit(void);

void initlog(int dev, struct superblock* sb) {
  if (sizeof(struct logheader) >= BSIZE)
    panic("initlog: too big logheader");

  initlock(&log.lock, "log");
  log.start = sb->logstart;
  log.dev = dev;
  recover_from_log();
}

// Copy committed blocks from log to their home location.
static void install_trans(int recovering) {
  int tail;
  int half = log.lh.n / 2;
  if (half == 0)
    half = 1; // a one-block transaction dies after its only block

  for (tail = 0; tail < log.lh.n; tail++) {
    if (recovering) {
      printk("recovering tail %d dst %d\n", tail, log.lh.block[tail]);
    }
    struct buf* lbuf = bread(log.dev, log.start + tail + 1); // read log block
    struct buf* dbuf = bread(log.dev, log.lh.block[tail]);   // read dst
    memmove(dbuf->data, lbuf->data, BSIZE); // copy block to dst
    bwrite(dbuf);                           // write dst to disk
    if (recovering == 0)
      bunpin(dbuf);
    brelse(lbuf);
    brelse(dbuf);
    // Stage 4: die with half of the home blocks installed.  Never during
    // boot-time replay, which must be able to restore the whole log.
    if (recovering == 0 && tail + 1 == half &&
        crash_should_fire(CRASH_INSTALL_HALF))
      crash_at(CRASH_INSTALL_HALF);
  }
}

// Read the log header from disk into the in-memory log header.
static void read_head(void) {
  struct buf* buf = bread(log.dev, log.start);
  struct logheader* lh = (struct logheader*)(buf->data);
  int i;

  log.lh.n = lh->n;
  for (i = 0; i < log.lh.n && i < LAB6_LOG_BLOCKS; i++)
    log.lh.block[i] = lh->block[i];
  brelse(buf);
}

// Write in-memory log header to disk.
// This is the true point at which the current transaction commits.
static void write_head(void) {
  struct buf* buf = bread(log.dev, log.start);
  struct logheader* hb = (struct logheader*)(buf->data);
  int i;

  hb->n = log.lh.n;
  for (i = 0; i < log.lh.n; i++)
    hb->block[i] = log.lh.block[i];
  bwrite(buf);
  brelse(buf);
}

// Called from initlog() at boot: if the header says a transaction was
// committed, replay it.  install_trans(1) must not bunpin(): the blocks
// are only read back from the log, nothing is pinned yet.
static void recover_from_log(void) {
  read_head();

  if (log.lh.n < 0 || log.lh.n > LAB6_LOG_BLOCKS)
    panic("recover_from_log: bad log header");

  if (log.lh.n > 0) {
    install_trans(1); // if committed, copy from log to disk
    log.lh.n = 0;
    write_head(); // clear the log
  }
}

// Called at the start of each FS system call.
void begin_op(void) {
  acquire(&log.lock);
  for (;;) {
    if (log.committing) {
      sleep(&log, &log.lock);
    } else if (log.lh.n + (log.outstanding + 1) * OP_MAX_BLOCKS > LOG_PIN_CAP) {
      // This op might exhaust the pinned-block budget (and therefore the
      // cache slots); wait for the outstanding transactions to commit.
      sleep(&log, &log.lock);
    } else {
      log.outstanding += 1;
      release(&log.lock);
      break;
    }
  }
}

// Called at the end of each FS system call.
// Commits if this was the last outstanding operation.
void end_op(void) {
  int do_commit = 0;

  acquire(&log.lock);
  log.outstanding -= 1;
  if (log.committing)
    panic("log.committing");
  if (log.outstanding == 0) {
    do_commit = 1;
    log.committing = 1;
  } else {
    // begin_op() may be waiting for log space, and decrementing
    // log.outstanding has decreased the amount of reserved space.
    wakeup(&log);
  }
  release(&log.lock);

  if (do_commit) {
    // Call commit w/o holding locks, since not allowed to sleep with locks.
    commit();
    acquire(&log.lock);
    log.committing = 0;
    log.ncommit += 1;
    wakeup(&log);
    release(&log.lock);
  }
}

// Copy modified blocks from cache to log (step 1 of the commit).
static void write_log(void) {
  int tail;
  int half = log.lh.n / 2;
  if (half == 0)
    half = 1; // a one-block transaction dies after its only block

  for (tail = 0; tail < log.lh.n; tail++) {
    struct buf* to = bread(log.dev, log.start + tail + 1); // log block
    struct buf* from = bread(log.dev, log.lh.block[tail]); // cache block
    memmove(to->data, from->data, BSIZE);
    bwrite(to); // write the log
    brelse(from);
    brelse(to);
    // Stage 1: die halfway through the log data blocks; write_head() has
    // not run yet, so the transaction must not survive the reboot.
    if (tail + 1 == half && crash_should_fire(CRASH_LOG_WRITING))
      crash_at(CRASH_LOG_WRITING);
  }
}

static void commit(void) {
  if (log.lh.n > 0) {
    write_log(); // 1. Write modified blocks from cache to log
    // Stage 2: all log data blocks are durable, header is not.
    if (crash_should_fire(CRASH_LOG_WRITTEN))
      crash_at(CRASH_LOG_WRITTEN);
    write_head(); // 2. Write header to disk -- the real commit
    // Stage 3: the header (n > 0) is durable, install has not started.
    if (crash_should_fire(CRASH_HEADER_DONE))
      crash_at(CRASH_HEADER_DONE);
    install_trans(0); // 3. Now install writes to home locations
    // Stage 5: every home block is written, the header is not cleared.
    if (crash_should_fire(CRASH_INSTALL_DONE))
      crash_at(CRASH_INSTALL_DONE);
    log.lh.n = 0;
    write_head(); // 4. Erase the transaction from the log
  }
}

// Caller has modified b->data and is done with the buffer.
// Record the block number and pin in the cache by increasing refcnt.
// commit()/write_log() will do the disk write.
//
// log_write() replaces bwrite(); a typical use is:
//   bp = bread(...)
//   modify bp->data[]
//   log_write(bp)
//   brelse(bp)
void log_write(struct buf* b) {
  int i;

  acquire(&log.lock);
  if (log.outstanding < 1)
    panic("log_write outside of trans");

  // Log absorption: a block already registered in this transaction keeps
  // its slot, so repeated updates to the same bitmap/inode/dir block cost
  // one log slot and one pin.
  for (i = 0; i < log.lh.n; i++) {
    if (log.lh.block[i] == b->blockno)
      break;
  }

  if (i == log.lh.n) { // Add block to log?
    if (log.lh.n >= LAB6_LOG_BLOCKS)
      panic("too big a transaction");
    if (log.lh.n >= LOG_PIN_CAP)
      panic("log_write: too many pinned buffers");
    bpin(b);
    log.lh.block[i] = b->blockno;
    log.lh.n++;
  }

  // The block is now dirty but must not reach its home location before the
  // commit point; bpin() above is what keeps bget() from recycling it.
  b->dirty = 1;

  release(&log.lock);
}

uint64 sys_sync(void) {
  acquire(&log.lock);
  if (log.committing || log.outstanding > 0) {
    int n = log.ncommit + 1;
    while (log.ncommit < n) {
      sleep(&log, &log.lock);
    }
  }
  release(&log.lock);
  return 0;
}

// ---------------------------------------------------------------------------
// Stage 2 self-test: one transaction writes the same block five times; the
// log must absorb the four repeats into a single slot, and the last value
// must be what ends up on disk after end_op() commits.
// ---------------------------------------------------------------------------

// Blocks 1000..1011 are data blocks; reading them is enough to evict the
// cached copy of the test block without writing anything.
#define SELFTEST_EVICT_REGION 1000

void log_selftest(void) {
  uint blk = sb.size - 3; // high, unallocated data block
  struct buf* b;
  int i, round;

  begin_op();
  b = bread(log.dev, blk);
  for (round = 0; round < 5; round++) {
    memset(b->data, round, BSIZE);
    log_write(b);
  }
  if (log.lh.n != 1)
    panic("log_selftest: log absorption did not merge five writes");
  brelse(b);
  end_op();

  // Drop the cached copy so the re-read below really comes from the disk.
  for (i = 0; i < LAB6_BUF_SLOTS; i++) {
    struct buf* t = bread(log.dev, SELFTEST_EVICT_REGION + i);
    brelse(t);
  }

  b = bread(log.dev, blk);
  for (i = 0; i < BSIZE; i++)
    if (b->data[i] != 4)
      panic("log_selftest: committed content is not the last write");
  brelse(b);

  printk("log selftest: PASS 5 log_write -> n=1, committed content ok\n");
}
