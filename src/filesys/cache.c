#include "filesys/cache.h"
#include <debug.h>
#include <string.h>
#include "filesys/filesys.h"
#include "devices/timer.h"
#include "threads/synch.h"
#include "threads/thread.h"

#define CACHE_SIZE 64
#define NO_SECTOR ((block_sector_t) -1)
#define FLUSH_PERIOD TIMER_FREQ
#define RA_SIZE 16

struct cache_entry
  {
    block_sector_t sector;
    block_sector_t evicting;    /* Old sector still being written back. */
    bool valid;
    bool dirty;
    bool busy;                  /* Disk I/O for this slot in progress. */
    bool writing;               /* Flush of this slot in progress. */
    bool meta;
    int users;
    int chance;
    uint8_t data[BLOCK_SECTOR_SIZE];
  };

static struct cache_entry cache[CACHE_SIZE];
static struct lock cache_lock;
static struct condition cache_cond;
static size_t clock_hand;

static block_sector_t ra_queue[RA_SIZE];
static size_t ra_head, ra_cnt;
static struct lock ra_lock;
static struct condition ra_cond;

static void flush_thread (void *);
static void ra_thread (void *);

void
cache_init (void)
{
  size_t i;

  lock_init (&cache_lock);
  cond_init (&cache_cond);
  lock_init (&ra_lock);
  cond_init (&ra_cond);
  for (i = 0; i < CACHE_SIZE; i++)
    {
      cache[i].valid = false;
      cache[i].evicting = NO_SECTOR;
    }
  thread_create ("cache-flush", PRI_DEFAULT, flush_thread, NULL);
  thread_create ("cache-ra", PRI_DEFAULT, ra_thread, NULL);
}

static struct cache_entry *
find_entry (block_sector_t sector)
{
  size_t i;

  for (i = 0; i < CACHE_SIZE; i++)
    {
      struct cache_entry *e = &cache[i];
      if ((e->valid && e->sector == sector)
          || (e->busy && e->evicting == sector))
        return e;
    }
  return NULL;
}

/* Clock replacement.  Metadata gets an extra trip around the
   clock before it is thrown out. */
static struct cache_entry *
pick_victim (void)
{
  size_t i;

  for (i = 0; i < 3 * CACHE_SIZE; i++)
    {
      struct cache_entry *e = &cache[clock_hand];
      clock_hand = (clock_hand + 1) % CACHE_SIZE;
      if (!e->valid)
        return e;
      if (e->busy || e->writing || e->users > 0)
        continue;
      if (e->chance > 0)
        {
          e->chance--;
          continue;
        }
      return e;
    }
  return NULL;
}

/* Returns the slot holding SECTOR with a reference held.  On a
   miss the slot is filled from INIT if given, from disk otherwise. */
static struct cache_entry *
cache_get (block_sector_t sector, bool meta, const void *init)
{
  struct cache_entry *e;

  lock_acquire (&cache_lock);
  for (;;)
    {
      e = find_entry (sector);
      if (e != NULL)
        {
          if (e->busy)
            {
              cond_wait (&cache_cond, &cache_lock);
              continue;
            }
          e->users++;
          break;
        }

      e = pick_victim ();
      if (e == NULL)
        {
          cond_wait (&cache_cond, &cache_lock);
          continue;
        }

      bool write_back = e->valid && e->dirty;
      block_sector_t old = e->sector;
      e->evicting = write_back ? old : NO_SECTOR;
      e->sector = sector;
      e->valid = true;
      e->dirty = false;
      e->busy = true;
      e->meta = false;
      e->users = 1;
      lock_release (&cache_lock);

      if (write_back)
        block_write (fs_device, old, e->data);
      if (init != NULL)
        memcpy (e->data, init, BLOCK_SECTOR_SIZE);
      else
        block_read (fs_device, sector, e->data);

      lock_acquire (&cache_lock);
      e->busy = false;
      e->evicting = NO_SECTOR;
      cond_broadcast (&cache_cond, &cache_lock);
      break;
    }
  if (meta)
    e->meta = true;
  e->chance = e->meta ? 2 : 1;
  lock_release (&cache_lock);
  return e;
}

static void
cache_put (struct cache_entry *e, bool dirty)
{
  lock_acquire (&cache_lock);
  if (dirty)
    e->dirty = true;
  if (--e->users == 0)
    cond_broadcast (&cache_cond, &cache_lock);
  lock_release (&cache_lock);
}

void
cache_read (block_sector_t sector, void *buf, size_t ofs, size_t size,
            bool meta)
{
  ASSERT (ofs + size <= BLOCK_SECTOR_SIZE);
  struct cache_entry *e = cache_get (sector, meta, NULL);
  memcpy (buf, e->data + ofs, size);
  cache_put (e, false);
}

void
cache_write (block_sector_t sector, const void *buf, size_t ofs, size_t size,
             bool meta)
{
  ASSERT (ofs + size <= BLOCK_SECTOR_SIZE);
  bool whole = ofs == 0 && size == BLOCK_SECTOR_SIZE;
  struct cache_entry *e = cache_get (sector, meta, whole ? buf : NULL);
  memcpy (e->data + ofs, buf, size);
  cache_put (e, true);
}

void
cache_zero (block_sector_t sector, bool meta)
{
  static const uint8_t zeros[BLOCK_SECTOR_SIZE];
  cache_write (sector, zeros, 0, BLOCK_SECTOR_SIZE, meta);
}

void
cache_flush (void)
{
  size_t i;

  lock_acquire (&cache_lock);
  for (i = 0; i < CACHE_SIZE; i++)
    {
      struct cache_entry *e = &cache[i];
      if (!e->valid || !e->dirty || e->busy || e->writing)
        continue;
      e->writing = true;
      e->dirty = false;
      lock_release (&cache_lock);

      block_write (fs_device, e->sector, e->data);

      lock_acquire (&cache_lock);
      e->writing = false;
      cond_broadcast (&cache_cond, &cache_lock);
    }
  lock_release (&cache_lock);
}

/* Final write-back on shutdown.  Waits for in-flight I/O so no
   dirty block can slip past. */
void
cache_done (void)
{
  size_t i;

  lock_acquire (&cache_lock);
  for (i = 0; i < CACHE_SIZE; i++)
    while (cache[i].busy || cache[i].writing)
      cond_wait (&cache_cond, &cache_lock);
  for (i = 0; i < CACHE_SIZE; i++)
    if (cache[i].valid && cache[i].dirty)
      {
        block_write (fs_device, cache[i].sector, cache[i].data);
        cache[i].dirty = false;
      }
  lock_release (&cache_lock);
}

void
cache_prefetch (block_sector_t sector)
{
  lock_acquire (&ra_lock);
  if (ra_cnt < RA_SIZE)
    {
      ra_queue[(ra_head + ra_cnt) % RA_SIZE] = sector;
      ra_cnt++;
      cond_signal (&ra_cond, &ra_lock);
    }
  lock_release (&ra_lock);
}

static void
ra_thread (void *aux UNUSED)
{
  for (;;)
    {
      block_sector_t sector;

      lock_acquire (&ra_lock);
      while (ra_cnt == 0)
        cond_wait (&ra_cond, &ra_lock);
      sector = ra_queue[ra_head];
      ra_head = (ra_head + 1) % RA_SIZE;
      ra_cnt--;
      lock_release (&ra_lock);

      cache_put (cache_get (sector, false, NULL), false);
    }
}

static void
flush_thread (void *aux UNUSED)
{
  for (;;)
    {
      timer_sleep (FLUSH_PERIOD);
      cache_flush ();
    }
}
