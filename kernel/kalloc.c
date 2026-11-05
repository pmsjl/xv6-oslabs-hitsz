// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem[NCPU]; // 每个 CPU 使用独立的空闲页链表和锁。

void
kinit()
{
  for(int cpu = 0; cpu < NCPU; cpu++)
    initlock(&kmem[cpu].lock, "kmem");
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}

// Free the page of physical memory pointed at by v,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  // 关闭中断，保持获取和使用的 CPU 编号一致。
  push_off();
  int cpu = cpuid();
  acquire(&kmem[cpu].lock);
  r->next = kmem[cpu].freelist;
  kmem[cpu].freelist = r;
  release(&kmem[cpu].lock);
  pop_off();
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  // 使用本地链表前关闭中断，直到完成借页过程。
  push_off();
  int cpu = cpuid();
  acquire(&kmem[cpu].lock);
  r = kmem[cpu].freelist;
  if(r)
    kmem[cpu].freelist = r->next;
  release(&kmem[cpu].lock);

  // 本地没有空闲页时，依次从其他 CPU 借取一批页。
  for(int offset = 1; r == 0 && offset < NCPU; offset++) {
    int donor = (cpu + offset) % NCPU;
    acquire(&kmem[donor].lock);
    r = kmem[donor].freelist;
    struct run *last = r;
    if(last) {
      // 一次最多取出 32 页，并从来源链表移除。
      for(int count = 1; count < 32 && last->next; count++)
        last = last->next;
      kmem[donor].freelist = last->next;
      last->next = 0;
    }
    release(&kmem[donor].lock);
    // 保留首个页面用于本次分配，其余页面加入本地链表。
    if(r && r->next) {
      acquire(&kmem[cpu].lock);
      last->next = kmem[cpu].freelist;
      kmem[cpu].freelist = r->next;
      release(&kmem[cpu].lock);
    }
  }
  pop_off();

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
}
