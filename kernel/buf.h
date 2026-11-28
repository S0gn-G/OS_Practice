// One slot of the buffer cache.
//
// The pool has LAB6_BUF_SLOTS slots (12 for this course id) and recycles an
// unreferenced slot with LAB6_REPLACE_POLICY, which is 0 (LRU) in
// course_sid.h.  A slot therefore only needs the logical time of its last
// use; the block identity, reference count and dirty flag live next to it.
struct buf {
  int valid; // has data been read from disk?
  int disk;  // does disk "own" buf? (used by virtio_disk.c)
  int dirty; // data[] differs from the on-disk copy
  uint dev;  // device number
  uint blockno;
  struct sleeplock lock; // protects the slot while it is held
  uint refcnt;
  uint64 last_use; // LRU: logical clock value of the last access
  uchar data[BSIZE];
};
