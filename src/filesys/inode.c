#include "filesys/inode.h"
#include <list.h>
#include <debug.h>
#include <round.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "filesys/cache.h"
#include "filesys/filesys.h"
#include "filesys/free-map.h"
#include "threads/malloc.h"
#include "threads/synch.h"

/* Identifies an inode. */
#define INODE_MAGIC 0x494e4f44

#define DIRECT_CNT 123
#define PTRS_PER_BLOCK (BLOCK_SECTOR_SIZE / sizeof (block_sector_t))
#define INDIRECT_START DIRECT_CNT
#define DINDIRECT_START (INDIRECT_START + PTRS_PER_BLOCK)
#define MAX_SECTORS (DINDIRECT_START + PTRS_PER_BLOCK * PTRS_PER_BLOCK)

/* On-disk inode.
   Must be exactly BLOCK_SECTOR_SIZE bytes long. */
struct inode_disk
  {
    block_sector_t direct[DIRECT_CNT];
    block_sector_t indirect;
    block_sector_t dindirect;
    off_t length;                       /* File size in bytes. */
    unsigned magic;                     /* Magic number. */
    uint32_t is_dir;
  };

/* Returns the number of sectors to allocate for an inode SIZE
   bytes long. */
static inline size_t
bytes_to_sectors (off_t size)
{
  return DIV_ROUND_UP (size, BLOCK_SECTOR_SIZE);
}

/* In-memory inode. */
struct inode
  {
    struct list_elem elem;              /* Element in inode list. */
    block_sector_t sector;              /* Sector number of disk location. */
    int open_cnt;                       /* Number of openers. */
    bool removed;                       /* True if deleted, false otherwise. */
    int deny_write_cnt;                 /* 0: writes ok, >0: deny writes. */
    bool is_dir;
    struct lock grow_lock;              /* Serializes file extension. */
    struct lock dir_lock;               /* Serializes directory updates. */
  };

/* List of open inodes, so that opening a single inode twice
   returns the same `struct inode'. */
static struct list open_inodes;
static struct lock open_lock;

static block_sector_t
read_ptr (block_sector_t sector, size_t idx)
{
  block_sector_t p;
  cache_read (sector, &p, idx * sizeof p, sizeof p, true);
  return p;
}

static void
write_ptr (block_sector_t sector, size_t idx, block_sector_t p)
{
  cache_write (sector, &p, idx * sizeof p, sizeof p, true);
}

#define DISK_FIELD(INODE, FIELD, DST)                                   \
  cache_read ((INODE)->sector, (DST), offsetof (struct inode_disk, FIELD), \
              sizeof *(DST), true)

/* Returns the sector holding the IDX'th data block of INODE,
   or 0 if it is not allocated. */
static block_sector_t
index_to_sector (const struct inode *inode, size_t idx)
{
  block_sector_t s;

  if (idx < DIRECT_CNT)
    return read_ptr (inode->sector, idx);
  idx -= DIRECT_CNT;
  if (idx < PTRS_PER_BLOCK)
    {
      DISK_FIELD (inode, indirect, &s);
      return s != 0 ? read_ptr (s, idx) : 0;
    }
  idx -= PTRS_PER_BLOCK;
  if (idx >= PTRS_PER_BLOCK * PTRS_PER_BLOCK)
    return 0;
  DISK_FIELD (inode, dindirect, &s);
  if (s == 0)
    return 0;
  s = read_ptr (s, idx / PTRS_PER_BLOCK);
  return s != 0 ? read_ptr (s, idx % PTRS_PER_BLOCK) : 0;
}

static bool
alloc_block (block_sector_t *sp, bool meta)
{
  if (*sp != 0)
    return true;
  if (!free_map_allocate (1, sp))
    return false;
  cache_zero (*sp, meta);
  return true;
}

/* Allocates data blocks [START, END) under the tree rooted at *SP.
   LEVEL is the height of the tree, 0 meaning *SP is a data block.
   Slots that are already filled are left alone. */
static bool
grow_tree (block_sector_t *sp, int level, size_t start, size_t end)
{
  size_t span, i;

  if (!alloc_block (sp, level > 0))
    return false;
  if (level == 0)
    return true;

  span = level == 1 ? 1 : PTRS_PER_BLOCK;
  for (i = start / span; i * span < end; i++)
    {
      size_t base = i * span;
      size_t lo = start > base ? start - base : 0;
      size_t hi = end - base < span ? end - base : span;
      block_sector_t child = read_ptr (*sp, i);
      block_sector_t old = child;
      bool ok = grow_tree (&child, level - 1, lo, hi);

      if (child != old)
        write_ptr (*sp, i, child);
      if (!ok)
        return false;
    }
  return true;
}

static bool
grow_disk (struct inode_disk *d, size_t from, size_t to)
{
  size_t i;

  if (to > MAX_SECTORS)
    return false;
  if (from >= to)
    return true;

  for (i = from; i < to && i < DIRECT_CNT; i++)
    if (!alloc_block (&d->direct[i], false))
      return false;

  if (to > INDIRECT_START && from < DINDIRECT_START)
    {
      size_t lo = from > INDIRECT_START ? from - INDIRECT_START : 0;
      size_t hi = (to < DINDIRECT_START ? to : DINDIRECT_START)
                  - INDIRECT_START;
      if (!grow_tree (&d->indirect, 1, lo, hi))
        return false;
    }

  if (to > DINDIRECT_START)
    {
      size_t lo = from > DINDIRECT_START ? from - DINDIRECT_START : 0;
      if (!grow_tree (&d->dindirect, 2, lo, to - DINDIRECT_START))
        return false;
    }
  return true;
}

static void
free_tree (block_sector_t sector, int level)
{
  size_t i;

  if (sector == 0)
    return;
  if (level > 0)
    for (i = 0; i < PTRS_PER_BLOCK; i++)
      free_tree (read_ptr (sector, i), level - 1);
  free_map_release (sector, 1);
}

static void
free_disk (struct inode_disk *d)
{
  size_t i;

  for (i = 0; i < DIRECT_CNT; i++)
    free_tree (d->direct[i], 0);
  free_tree (d->indirect, 1);
  free_tree (d->dindirect, 2);
}

/* Initializes the inode module. */
void
inode_init (void)
{
  list_init (&open_inodes);
  lock_init (&open_lock);
}

/* Initializes an inode with LENGTH bytes of data and
   writes the new inode to sector SECTOR on the file system
   device.
   Returns true if successful.
   Returns false if memory or disk allocation fails. */
bool
inode_create (block_sector_t sector, off_t length, bool is_dir)
{
  struct inode_disk *disk_inode = NULL;
  bool success = false;

  ASSERT (length >= 0);

  /* If this assertion fails, the inode structure is not exactly
     one sector in size, and you should fix that. */
  ASSERT (sizeof *disk_inode == BLOCK_SECTOR_SIZE);

  disk_inode = calloc (1, sizeof *disk_inode);
  if (disk_inode != NULL)
    {
      disk_inode->magic = INODE_MAGIC;
      disk_inode->is_dir = is_dir;
      if (grow_disk (disk_inode, 0, bytes_to_sectors (length)))
        {
          disk_inode->length = length;
          cache_write (sector, disk_inode, 0, BLOCK_SECTOR_SIZE, true);
          success = true;
        }
      else
        free_disk (disk_inode);
      free (disk_inode);
    }
  return success;
}

/* Reads an inode from SECTOR
   and returns a `struct inode' that contains it.
   Returns a null pointer if memory allocation fails. */
struct inode *
inode_open (block_sector_t sector)
{
  struct list_elem *e;
  struct inode *inode;
  uint32_t is_dir;

  cache_read (sector, &is_dir, offsetof (struct inode_disk, is_dir),
              sizeof is_dir, true);

  lock_acquire (&open_lock);
  for (e = list_begin (&open_inodes); e != list_end (&open_inodes);
       e = list_next (e))
    {
      inode = list_entry (e, struct inode, elem);
      if (inode->sector == sector)
        {
          inode->open_cnt++;
          lock_release (&open_lock);
          return inode;
        }
    }

  inode = malloc (sizeof *inode);
  if (inode != NULL)
    {
      list_push_front (&open_inodes, &inode->elem);
      inode->sector = sector;
      inode->open_cnt = 1;
      inode->deny_write_cnt = 0;
      inode->removed = false;
      inode->is_dir = is_dir != 0;
      lock_init (&inode->grow_lock);
      lock_init (&inode->dir_lock);
    }
  lock_release (&open_lock);
  return inode;
}

/* Reopens and returns INODE. */
struct inode *
inode_reopen (struct inode *inode)
{
  if (inode != NULL)
    {
      lock_acquire (&open_lock);
      inode->open_cnt++;
      lock_release (&open_lock);
    }
  return inode;
}

/* Returns INODE's inode number. */
block_sector_t
inode_get_inumber (const struct inode *inode)
{
  return inode->sector;
}

/* Closes INODE and writes it to disk.
   If this was the last reference to INODE, frees its memory.
   If INODE was also a removed inode, frees its blocks. */
void
inode_close (struct inode *inode)
{
  bool last;

  if (inode == NULL)
    return;

  lock_acquire (&open_lock);
  last = --inode->open_cnt == 0;
  if (last)
    list_remove (&inode->elem);
  lock_release (&open_lock);
  if (!last)
    return;

  if (inode->removed)
    {
      struct inode_disk *d = malloc (sizeof *d);
      if (d != NULL)
        {
          cache_read (inode->sector, d, 0, BLOCK_SECTOR_SIZE, true);
          free_disk (d);
          free (d);
        }
      free_map_release (inode->sector, 1);
    }
  free (inode);
}

/* Marks INODE to be deleted when it is closed by the last caller who
   has it open. */
void
inode_remove (struct inode *inode)
{
  ASSERT (inode != NULL);
  inode->removed = true;
}

bool
inode_is_removed (const struct inode *inode)
{
  return inode->removed;
}

bool
inode_is_dir (const struct inode *inode)
{
  return inode->is_dir;
}

void
inode_lock (struct inode *inode)
{
  lock_acquire (&inode->dir_lock);
}

void
inode_unlock (struct inode *inode)
{
  lock_release (&inode->dir_lock);
}

/* Reads SIZE bytes from INODE into BUFFER, starting at position OFFSET.
   Returns the number of bytes actually read, which may be less
   than SIZE if an error occurs or end of file is reached. */
off_t
inode_read_at (struct inode *inode, void *buffer_, off_t size, off_t offset)
{
  uint8_t *buffer = buffer_;
  off_t bytes_read = 0;
  off_t length = inode_length (inode);

  while (size > 0 && offset < length)
    {
      block_sector_t sector_idx;
      int sector_ofs = offset % BLOCK_SECTOR_SIZE;
      off_t inode_left = length - offset;
      int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
      int chunk_size = inode_left < sector_left ? inode_left : sector_left;
      if (size < chunk_size)
        chunk_size = size;

      sector_idx = index_to_sector (inode, offset / BLOCK_SECTOR_SIZE);
      cache_read (sector_idx, buffer + bytes_read, sector_ofs, chunk_size,
                  inode->is_dir);

      size -= chunk_size;
      offset += chunk_size;
      bytes_read += chunk_size;
    }

  if (bytes_read > 0 && !inode->is_dir)
    {
      size_t next = DIV_ROUND_UP (offset, BLOCK_SECTOR_SIZE);
      if ((off_t) next * BLOCK_SECTOR_SIZE < length)
        cache_prefetch (index_to_sector (inode, next));
    }
  return bytes_read;
}

static bool
extend (struct inode *inode, off_t from, off_t to)
{
  struct inode_disk *d = malloc (sizeof *d);
  bool ok;

  if (d == NULL)
    return false;
  cache_read (inode->sector, d, 0, BLOCK_SECTOR_SIZE, true);
  ok = grow_disk (d, bytes_to_sectors (from), bytes_to_sectors (to));
  cache_write (inode->sector, d, 0, BLOCK_SECTOR_SIZE, true);
  free (d);
  return ok;
}

/* Writes SIZE bytes from BUFFER into INODE, starting at OFFSET.
   Returns the number of bytes actually written, which may be
   less than SIZE if an error occurs.  Writing past the end of
   the file extends it; the new length only becomes visible once
   the data is in place. */
off_t
inode_write_at (struct inode *inode, const void *buffer_, off_t size,
                off_t offset)
{
  const uint8_t *buffer = buffer_;
  off_t bytes_written = 0;
  off_t end;
  bool growing = false;

  if (inode->deny_write_cnt || size <= 0 || offset < 0
      || size > INT32_MAX - offset)
    return 0;
  end = offset + size;

  if (end > inode_length (inode))
    {
      lock_acquire (&inode->grow_lock);
      off_t length = inode_length (inode);
      if (end > length)
        {
          growing = true;
          if (!extend (inode, length, end))
            {
              lock_release (&inode->grow_lock);
              return 0;
            }
        }
      else
        lock_release (&inode->grow_lock);
    }

  while (size > 0)
    {
      block_sector_t sector_idx;
      int sector_ofs = offset % BLOCK_SECTOR_SIZE;
      int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
      int chunk_size = size < sector_left ? size : sector_left;

      sector_idx = index_to_sector (inode, offset / BLOCK_SECTOR_SIZE);
      cache_write (sector_idx, buffer + bytes_written, sector_ofs, chunk_size,
                   inode->is_dir);

      size -= chunk_size;
      offset += chunk_size;
      bytes_written += chunk_size;
    }

  if (growing)
    {
      cache_write (inode->sector, &end, offsetof (struct inode_disk, length),
                   sizeof end, true);
      lock_release (&inode->grow_lock);
    }
  return bytes_written;
}

/* Disables writes to INODE.
   May be called at most once per inode opener. */
void
inode_deny_write (struct inode *inode)
{
  lock_acquire (&open_lock);
  inode->deny_write_cnt++;
  ASSERT (inode->deny_write_cnt <= inode->open_cnt);
  lock_release (&open_lock);
}

/* Re-enables writes to INODE.
   Must be called once by each inode opener who has called
   inode_deny_write() on the inode, before closing the inode. */
void
inode_allow_write (struct inode *inode)
{
  lock_acquire (&open_lock);
  ASSERT (inode->deny_write_cnt > 0);
  ASSERT (inode->deny_write_cnt <= inode->open_cnt);
  inode->deny_write_cnt--;
  lock_release (&open_lock);
}

/* Returns the length, in bytes, of INODE's data. */
off_t
inode_length (const struct inode *inode)
{
  off_t length;
  DISK_FIELD (inode, length, &length);
  return length;
}
