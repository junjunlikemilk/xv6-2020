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

// define hash bucket
#define Nbuf_BUCKET 13
#define BUFMAP_HASH(dev, blockno) ((((dev) << 27) | (blockno)) % Nbuf_BUCKET)
struct
{
  
  struct buf buf[NBUF];

  // hash map
  struct buf bufmap[Nbuf_BUCKET];
  struct spinlock bufmap_lock[Nbuf_BUCKET];
  struct spinlock eviction_lock; // avoid duplicate evict cache
  // Linked list of all buffers, through prev/next.
  // Sorted by how recently the buffer was used.
  // head.next is most recent, head.prev is least.
  struct buf head;
} bcache;

void binit(void)
{
  for(int i=0;i<Nbuf_BUCKET;i++)
  {
    initlock(&bcache.bufmap_lock[i], "cache_bucket_lock");
     bcache.bufmap[i].next = 0;
  }
  for (int i = 0; i < NBUF; i++)
  {
    
    struct buf *b = &bcache.buf[i];
    initsleeplock(&b->lock, "buffer");
    b->lastuse = 0;
    b->refcnt = 0;
    b->next = bcache.bufmap[0].next;
    bcache.bufmap[0].next = b;
  }

  initlock(&bcache.eviction_lock, "eviction_lock");
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf *
bget(uint dev, uint blockno)
{
  struct buf *b;
  uint key = BUFMAP_HASH(dev, blockno);

  acquire(&bcache.bufmap_lock[key]);

  // Is the block already cached?
  for (b = bcache.bufmap[key].next; b; b = b->next)
  {
    if (b->dev == dev && b->blockno == blockno)
    {
      b->refcnt++;
      release(&bcache.bufmap_lock[key]);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // Not cached.
  // Recycle the least recently used (LRU) unused buffer.
  release(&bcache.bufmap_lock[key]);
  acquire(&bcache.eviction_lock);
  for (b = bcache.bufmap[key].next; b; b = b->next)
  {
    if (b->dev == dev && b->blockno == blockno)
    {
      acquire(&bcache.bufmap_lock[key]);
      b->refcnt++;
      release(&bcache.bufmap_lock[key]);
      release(&bcache.eviction_lock);
      acquiresleep(&b->lock);
      return b;
    }
  }
  struct buf *lru_prev = 0;// lru node prev 
  uint holding_buckets = -1;
  for (int i = 0; i < Nbuf_BUCKET; i++)
  {
    acquire(&bcache.bufmap_lock[i]);
    int newfound = 0;
    for (b = &bcache.bufmap[i]; b->next; b = b->next)
    {
      if (b->next->refcnt == 0 && (!lru_prev || b->next->lastuse < lru_prev->next->lastuse))
      {
        lru_prev = b;
        newfound = 1;
      }
    }
    if (!newfound)
    {
      release(&bcache.bufmap_lock[i]);
    }
    else
    {
      if (holding_buckets != -1)
      {
        release(&bcache.bufmap_lock[holding_buckets]);
      }
      holding_buckets = i;
    }
  }
  if (!lru_prev)
  {
    panic("bget :no buffers");
  }
  b = lru_prev->next;
  if (holding_buckets != key)
  {
    lru_prev->next = b->next;
    release(&bcache.bufmap_lock[holding_buckets]);
    acquire(&bcache.bufmap_lock[key]);
    b->next = bcache.bufmap[key].next;
    bcache.bufmap[key].next = b;
  }

  b->dev = dev;
  b->blockno = blockno;
  b->valid = 0;
  b->refcnt = 1;
  release(&bcache.bufmap_lock[key]);
  release(&bcache.eviction_lock);
  acquiresleep(&b->lock);
  return b;
}

// Return a locked buf with the contents of the indicated block.
struct buf *
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if (!b->valid)
  {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk.  Must be locked.
void bwrite(struct buf *b)
{
  if (!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
// Move to the head of the most-recently-used list.
void brelse(struct buf *b)
{
  if (!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);
  uint key=BUFMAP_HASH(b->dev,b->blockno);

  acquire(&bcache.bufmap_lock[key]);
  b->refcnt--;
  if (b->refcnt == 0)
  {
    // no one is waiting for it.
    b->lastuse=ticks;
  }

  release(&bcache.bufmap_lock[key]);
}

void bpin(struct buf *b)
{
  uint key=BUFMAP_HASH(b->dev,b->blockno);
  acquire(&bcache.bufmap_lock[key]);
  b->refcnt++;
  release(&bcache.bufmap_lock[key]);
}

void bunpin(struct buf *b)
{
  uint key=BUFMAP_HASH(b->dev,b->blockno);
  acquire(&bcache.bufmap_lock[key]);
  b->refcnt--;
  release(&bcache.bufmap_lock[key]);
}
