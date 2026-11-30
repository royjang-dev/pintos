#include "filesys/dcache.h"
#include <debug.h>
#include <hash.h>
#include <string.h>
#include "threads/malloc.h"
#include "threads/synch.h"

/* Maps an absolute path to the inumber it resolved to.  Lookups,
   inserts and invalidation must be done with the lock held. */
struct dentry
  {
    struct hash_elem elem;
    char *path;
    block_sector_t inumber;
    struct dentry *next;
  };

bool dcache_enabled = true;

static struct hash dentries;
static struct lock dcache_lock;

static unsigned
dentry_hash (const struct hash_elem *e, void *aux UNUSED)
{
  return hash_string (hash_entry (e, struct dentry, elem)->path);
}

static bool
dentry_less (const struct hash_elem *a, const struct hash_elem *b,
             void *aux UNUSED)
{
  return strcmp (hash_entry (a, struct dentry, elem)->path,
                 hash_entry (b, struct dentry, elem)->path) < 0;
}

void
dcache_init (void)
{
  hash_init (&dentries, dentry_hash, dentry_less, NULL);
  lock_init (&dcache_lock);
}

void
dcache_acquire (void)
{
  lock_acquire (&dcache_lock);
}

void
dcache_release (void)
{
  lock_release (&dcache_lock);
}

static struct dentry *
find (const char *path)
{
  struct dentry key;
  struct hash_elem *e;

  key.path = (char *) path;
  e = hash_find (&dentries, &key.elem);
  return e != NULL ? hash_entry (e, struct dentry, elem) : NULL;
}

bool
dcache_lookup (const char *path, block_sector_t *inumber)
{
  struct dentry *d;

  ASSERT (lock_held_by_current_thread (&dcache_lock));
  if (!dcache_enabled || path[0] != '/')
    return false;
  d = find (path);
  if (d == NULL)
    return false;
  *inumber = d->inumber;
  return true;
}

void
dcache_insert (const char *path, block_sector_t inumber)
{
  struct dentry *d;
  size_t len;

  ASSERT (lock_held_by_current_thread (&dcache_lock));
  if (!dcache_enabled || path[0] != '/')
    return;

  d = find (path);
  if (d != NULL)
    {
      d->inumber = inumber;
      return;
    }

  len = strlen (path);
  d = malloc (sizeof *d);
  if (d == NULL)
    return;
  d->path = malloc (len + 1);
  if (d->path == NULL)
    {
      free (d);
      return;
    }
  strlcpy (d->path, path, len + 1);
  d->inumber = inumber;
  hash_insert (&dentries, &d->elem);
}

static bool
has_dotdot (const char *path)
{
  const char *p;

  for (p = path; (p = strstr (p, "..")) != NULL; p += 2)
    if ((p == path || p[-1] == '/') && (p[2] == '\0' || p[2] == '/'))
      return true;
  return false;
}

/* Drops every entry that resolves to INUMBER.  When a directory
   goes away, paths that pass through it and climb back out with
   ".." would now be wrong too, so those are dropped as well. */
void
dcache_invalidate (block_sector_t inumber, bool is_dir)
{
  struct hash_iterator i;
  struct dentry *doomed = NULL;

  ASSERT (lock_held_by_current_thread (&dcache_lock));

  hash_first (&i, &dentries);
  while (hash_next (&i))
    {
      struct dentry *d = hash_entry (hash_cur (&i), struct dentry, elem);
      if (d->inumber == inumber || (is_dir && has_dotdot (d->path)))
        {
          d->next = doomed;
          doomed = d;
        }
    }

  while (doomed != NULL)
    {
      struct dentry *d = doomed;
      doomed = d->next;
      hash_delete (&dentries, &d->elem);
      free (d->path);
      free (d);
    }
}
