// Buffer cache.
//
// The buffer cache is a linked list of buf structures holding
// cached copies of disk block contents.  Caching disk blocks
// in memory reduces the number of disk reads and also provides
// a synchronization point for disk blocks used by multiple processes.
//
// Interface:
// * To get a buffer for a particular disk block, call bread.
// * After changing buffer data, call bwrite to write it to disk.
// * When done with the buffer, call brelse.
// * Do not use the buffer after calling brelse.
// * Only one process at a time can use a buffer,
//     so do not keep them longer than necessary.


#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

#define NBUCKET 13 // 按设备号和块号将缓存分配到不同桶。

struct {
  struct spinlock eviction; // 协调缓存未命中时的替换过程。
  struct buf buf[NBUF];
  uint next_victim; // 下一次替换时开始检查的缓存下标。
  struct {
    struct spinlock lock;
    struct buf *head;
  } bucket[NBUCKET];
} bcache;

static uint
bucket_index(uint dev, uint blockno)
{
  return (dev * 31U + blockno) % NBUCKET;
}

void
binit(void)
{
  struct buf *b;

  initlock(&bcache.eviction, "bcache.eviction");
  for(int index = 0; index < NBUCKET; index++)
    initlock(&bcache.bucket[index].lock, "bcache.bucket");
  // 将全部缓存初始化并加入对应桶。
  for(b = bcache.buf; b < bcache.buf+NBUF; b++){
    b->dev = ~0U;
    b->blockno = b - bcache.buf;
    uint index = bucket_index(b->dev, b->blockno);
    b->next = bcache.bucket[index].head;
    bcache.bucket[index].head = b;
    initsleeplock(&b->lock, "buffer");
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;

  // 命中时只需要锁住目标桶并增加引用计数。
  uint target = bucket_index(dev, blockno);
  acquire(&bcache.bucket[target].lock);

  // Is the block already cached?
  for(b = bcache.bucket[target].head; b; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bcache.bucket[target].lock);
      acquiresleep(&b->lock);
      return b;
    }
  }
  release(&bcache.bucket[target].lock);

  // 获取替换锁后重新查找，防止并发创建同一磁盘块的缓存。
  acquire(&bcache.eviction);
  acquire(&bcache.bucket[target].lock);
  for(b = bcache.bucket[target].head; b; b = b->next) {
    if(b->dev == dev && b->blockno == blockno) {
      b->refcnt++;
      release(&bcache.bucket[target].lock);
      release(&bcache.eviction);
      acquiresleep(&b->lock);
      return b;
    }
  }
  release(&bcache.bucket[target].lock);

  // Round-robin across actual buffers: always starting at bucket 0 can
  // repeatedly evict its newest idle entry while other buffers stay unused.
  for(uint offset = 0; offset < NBUF; offset++) {
    uint candidate = (bcache.next_victim + offset) % NBUF;
    b = &bcache.buf[candidate];
    uint donor = bucket_index(b->dev, b->blockno);
    // 按桶编号顺序加锁；来源桶与目标桶相同时只加锁一次。
    uint first = donor < target ? donor : target;
    uint second = donor < target ? target : donor;
    acquire(&bcache.bucket[first].lock);
    if(first != second) acquire(&bcache.bucket[second].lock);
    struct buf **link = &bcache.bucket[donor].head;
    // 仅替换没有引用的缓存。
    if(b->refcnt == 0) {
      // 从来源桶移除，再以新的设备号和块号加入目标桶。
      while(*link != b) link = &(*link)->next;
      *link = b->next;
      bcache.next_victim = (candidate + 1) % NBUF;
      b->dev = dev;
      b->blockno = blockno;
      b->valid = 0;
      b->refcnt = 1;
      b->next = bcache.bucket[target].head;
      bcache.bucket[target].head = b;
      if(first != second) release(&bcache.bucket[second].lock);
      release(&bcache.bucket[first].lock);
      release(&bcache.eviction);
      acquiresleep(&b->lock);
      return b;
    }
    if(first != second) release(&bcache.bucket[second].lock);
    release(&bcache.bucket[first].lock);
  }
  panic("bget: no buffers");
}

// Return a locked buf with the contents of the indicated block.
struct buf*
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if(!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk.  Must be locked.
void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  // 引用计数由所属桶的锁保护。
  uint index = bucket_index(b->dev, b->blockno);
  acquire(&bcache.bucket[index].lock);
  b->refcnt--;
  release(&bcache.bucket[index].lock);
}

void
bpin(struct buf *b) {
  uint index = bucket_index(b->dev, b->blockno);
  acquire(&bcache.bucket[index].lock);
  b->refcnt++;
  release(&bcache.bucket[index].lock);
}

void
bunpin(struct buf *b) {
  uint index = bucket_index(b->dev, b->blockno);
  acquire(&bcache.bucket[index].lock);
  b->refcnt--;
  release(&bcache.bucket[index].lock);
}
