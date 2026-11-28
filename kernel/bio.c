// Buffer cache (lab6).
//
// A fixed pool of LAB6_BUF_SLOTS slots (12 for this course id) caches disk
// blocks.  LAB6_REPLACE_POLICY is 0, so an unreferenced slot is recycled with
// LRU: each slot records the logical time of its last use and bget() takes
// the unreferenced slot with the smallest stamp.
//
// Two locks cooperate:
//   * bcache.lock (spinlock) protects the pool bookkeeping: dev, blockno,
//     refcnt, valid, dirty and last_use.  It is never held while waiting for
//     a disk interrupt.
//   * b->lock (sleeplock) serialises users of one slot; it is held while
//     reading/writing the disk and while the caller examines b->data.
//
// Interface:
// * bread(dev, blockno): return a locked buffer with the block's data.
// * bwrite(b): write b back to its home location (log.c only).
// * brelse(b): release a buffer.
// * bpin/bunpin: pin/unpin a buffer in the cache for the log.

#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "course_sid.h"
#include "buf.h"

#if LAB6_BUF_SLOTS < 8 || LAB6_BUF_SLOTS > 16
#error "LAB6_BUF_SLOTS must be in 8..16"
#endif

struct {
  struct spinlock lock;
  struct buf buf[LAB6_BUF_SLOTS];
  uint64 clock; // logical clock for the LRU replacement policy
} bcache;

// Instrumentation used by bio_selftest(): how many real disk reads bread()
// has issued.
static uint64 bio_reads;

void binit(void) {
  int i;

  initlock(&bcache.lock, "bcache");

  for (i = 0; i < LAB6_BUF_SLOTS; i++) {
    struct buf* b = &bcache.buf[i];

    initsleeplock(&b->lock, "buffer");
    b->valid = 0;
    b->disk = 0;
    b->dirty = 0;
    b->dev = 0;
    b->blockno = 0;
    b->refcnt = 0;
    b->last_use = 0;
  }
}

// Find the slot caching (dev, blockno).  A slot that was once handed out
// either still has a reference or holds valid data, so "refcnt > 0 ||
// valid" excludes the never-used slots (dev == 0, blockno == 0).
// Caller must hold bcache.lock.
static struct buf* bfind(uint dev, uint blockno) {
  int i;

  for (i = 0; i < LAB6_BUF_SLOTS; i++) {
    struct buf* b = &bcache.buf[i];
    if ((b->refcnt > 0 || b->valid) && b->dev == dev && b->blockno == blockno)
      return b;
  }
  return 0;
}

// Mark a slot as the most recently used one; called both on a cache hit and
// when a block is loaded into a slot.
static void btouch(struct buf* b) {
  b->last_use = ++bcache.clock;
}

// Pick the least recently used slot among those with refcnt == 0.
// Caller must hold bcache.lock.  Returns 0 if every slot is pinned.
static struct buf* bvictim(void) {
  struct buf* victim = 0;
  int i;

  for (i = 0; i < LAB6_BUF_SLOTS; i++) {
    struct buf* b = &bcache.buf[i];
    if (b->refcnt != 0)
      continue;
    if (victim == 0 || b->last_use < victim->last_use)
      victim = b;
  }
  return victim;
}

// Look through the cache for (dev, blockno), loading a slot if needed.
// Returns the buffer with its sleeplock held.
static struct buf* bget(uint dev, uint blockno) {
  struct buf* b;

retry:
  acquire(&bcache.lock);

  // 1. Cached already: take a reference and refresh its LRU stamp.
  if ((b = bfind(dev, blockno)) != 0) {
    b->refcnt++;
    btouch(b);
    release(&bcache.lock);
    acquiresleep(&b->lock);
    return b;
  }

  // 2. Not cached: pick the LRU slot among the unused ones.
  b = bvictim();
  if (b == 0)
    panic("bget: no buffers");

  if (b->valid && b->dirty) {
    // A dirty block must reach its home location before the slot is
    // recycled.  Pin the slot (refcnt == 1) so no other CPU can select it,
    // then drop bcache.lock while the disk write sleeps.
    b->refcnt = 1;
    release(&bcache.lock);

    acquiresleep(&b->lock);
    virtio_disk_rw(b, 1);
    b->dirty = 0;

    acquire(&bcache.lock);

    // Someone may have started using this same old block during the
    // write-back window; if so our reservation is not exclusive and the
    // slot must stay as it is.
    if (b->refcnt > 1) {
      b->refcnt--;
      release(&bcache.lock);
      releasesleep(&b->lock);
      goto retry;
    }
    // Another CPU may have installed the target block in a different slot
    // while bcache.lock was dropped; keep the single-copy invariant.
    struct buf* other = bfind(dev, blockno);
    if (other != 0 && other != b) {
      b->refcnt = 0;
      release(&bcache.lock);
      releasesleep(&b->lock);
      goto retry;
    }

    // Take over the slot: refcnt stays 1 and b->lock stays held.
    b->dev = dev;
    b->blockno = blockno;
    b->valid = 0;
    btouch(b);
    release(&bcache.lock);
    return b;
  }

  // 3. Clean (or never used) victim: recycle in place, no disk write.
  b->refcnt = 1;
  b->dev = dev;
  b->blockno = blockno;
  b->valid = 0;
  b->dirty = 0;
  btouch(b);
  release(&bcache.lock);

  acquiresleep(&b->lock);
  return b;
}

// Return a locked buf with the contents of the indicated block.
struct buf* bread(uint dev, uint blockno) {
  struct buf* b;

  b = bget(dev, blockno);
  if (!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
    bio_reads++;
  }
  return b;
}

// Write b's contents to disk and mark it clean.  Must be locked.
// Only the log calls bwrite.
void bwrite(struct buf* b) {
  if (!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
  b->dirty = 0;
}

// Release a locked buffer.
void brelse(struct buf* b) {
  if (!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  acquire(&bcache.lock);
  if (b->refcnt < 1)
    panic("brelse: refcnt");
  b->refcnt--;
  release(&bcache.lock);
}

// Pin a buffer in the cache: the log uses this to keep uncommitted dirty
// blocks from being chosen as a victim before commit().
void bpin(struct buf* b) {
  acquire(&bcache.lock);
  b->refcnt++;
  release(&bcache.lock);
}

void bunpin(struct buf* b) {
  acquire(&bcache.lock);
  if (b->refcnt < 1)
    panic("bunpin: refcnt");
  b->refcnt--;
  release(&bcache.lock);
}

// ---------------------------------------------------------------------------
// Stage 1 self-test.  Runs in forkret() before the file system is mounted,
// so it only touches raw, unallocated high data blocks.
// ---------------------------------------------------------------------------

// Region layout (all well past what mkfs uses for the root directory):
//   800..812  distinct blocks used to force evictions in the LRU test
//   900..912  distinct blocks used to flush the dirty test block
//   FSSIZE-9  dirty block written and read back
#define SELFTEST_FLUSH_REGION 900
#define SELFTEST_LRU_REGION 800
#define SELFTEST_DIRTY_BLK (FSSIZE - 9)

// Is (dev, blockno) in the cache right now?
static int bcached(uint dev, uint blockno) {
  int r;

  acquire(&bcache.lock);
  r = (bfind(dev, blockno) != 0);
  release(&bcache.lock);
  return r;
}

// Replace every cached block by loading LAB6_BUF_SLOTS+1 fresh ones.
static void bflushcache(uint base) {
  int i;

  for (i = 0; i <= LAB6_BUF_SLOTS; i++) {
    struct buf* t = bread(ROOTDEV, base + i);
    brelse(t);
  }
}

void bio_selftest(void) {
  struct buf* b;
  uint64 reads;
  int i;

  // (1) Two breads of the same block must cause exactly one disk read.
  reads = bio_reads;
  b = bread(ROOTDEV, SELFTEST_DIRTY_BLK + 1);
  brelse(b);
  b = bread(ROOTDEV, SELFTEST_DIRTY_BLK + 1);
  brelse(b);
  if (bio_reads - reads != 1)
    panic("bio_selftest: second bread missed the cache");
  printk("bio selftest: 1 PASS same block re-read hits cache\n");

  // (2) A dirty victim is written back before its slot is recycled.
  b = bread(ROOTDEV, SELFTEST_DIRTY_BLK);
  for (i = 0; i < BSIZE; i++)
    b->data[i] = (uchar)(i * 7 + 3);
  b->dirty = 1;
  brelse(b);

  // Load more distinct blocks than there are slots so the dirty block must
  // be evicted (and written back on the way out).
  bflushcache(SELFTEST_FLUSH_REGION);
  if (bcached(ROOTDEV, SELFTEST_DIRTY_BLK))
    panic("bio_selftest: dirty block was not evicted");
  b = bread(ROOTDEV, SELFTEST_DIRTY_BLK);
  for (i = 0; i < BSIZE; i++)
    if (b->data[i] != (uchar)(i * 7 + 3))
      panic("bio_selftest: evicted dirty block lost its data");
  brelse(b);
  printk("bio selftest: 2 PASS dirty victim written back intact\n");

  // (3) The victim must be the least recently used block.  The pool holds
  // only the flush region, so loading SELFTEST_LRU_REGION+0..+11 in order
  // fills it with exactly those blocks.  Touching +0 makes it the most
  // recently used, so loading +12 must evict +1 and keep +0.
  for (i = 0; i < LAB6_BUF_SLOTS; i++) {
    b = bread(ROOTDEV, SELFTEST_LRU_REGION + i);
    brelse(b);
  }
  b = bread(ROOTDEV, SELFTEST_LRU_REGION); // hit: +0 becomes the newest
  brelse(b);
  b = bread(ROOTDEV, SELFTEST_LRU_REGION + LAB6_BUF_SLOTS); // one more block
  brelse(b);

  if (!bcached(ROOTDEV, SELFTEST_LRU_REGION) ||
      bcached(ROOTDEV, SELFTEST_LRU_REGION + 1))
    panic("bio_selftest: LRU eviction order wrong");
  printk("bio selftest: 3 PASS LRU keeps the recently used block\n");
}
