#include "filesys/filesys.h"
#include <debug.h>
#include <stdio.h>
#include <string.h>
#include "filesys/cache.h"
#include "filesys/dcache.h"
#include "filesys/file.h"
#include "filesys/free-map.h"
#include "filesys/inode.h"
#include "filesys/directory.h"
#include "threads/malloc.h"
#include "threads/thread.h"

/* Longest path component we bother copying.  Anything longer than
   NAME_MAX can't be in a directory, so lookups on it simply fail. */
#define PART_MAX (NAME_MAX + 1)

/* Partition that contains the file system. */
struct block *fs_device;

static void do_format (void);

/* Initializes the file system module.
   If FORMAT is true, reformats the file system. */
void
filesys_init (bool format)
{
  fs_device = block_get_role (BLOCK_FILESYS);
  if (fs_device == NULL)
    PANIC ("No file system device found, can't initialize file system.");

  cache_init ();
  inode_init ();
  dcache_init ();
  free_map_init ();

  if (format)
    do_format ();

  free_map_open ();
}

/* Shuts down the file system module, writing any unwritten data
   to disk. */
void
filesys_done (void)
{
  free_map_close ();
  cache_done ();
}

static struct dir *
open_cwd (void)
{
#ifdef USERPROG
  struct dir *cwd = thread_current ()->cwd;
  if (cwd != NULL)
    return dir_reopen (cwd);
#endif
  return dir_open_root ();
}

static struct inode *
cached_inode (const char *path)
{
  block_sector_t inumber;
  struct inode *inode = NULL;

  dcache_acquire ();
  if (dcache_lookup (path, &inumber))
    inode = inode_open (inumber);
  dcache_release ();
  return inode;
}

static struct dir *
cached_dir (const char *path)
{
  struct inode *inode = cached_inode (path);

  if (inode != NULL && !inode_is_dir (inode))
    {
      inode_close (inode);
      return NULL;
    }
  return dir_open (inode);
}

static void
remember (const char *path, struct inode *inode)
{
  dcache_acquire ();
  if (!inode_is_removed (inode))
    dcache_insert (path, inode_get_inumber (inode));
  dcache_release ();
}

/* Copies the component starting at P into PART and returns the
   position just past it. */
static const char *
get_part (const char *p, char part[PART_MAX + 1])
{
  size_t n = 0;

  for (; *p != '\0' && *p != '/'; p++)
    if (n < PART_MAX)
      part[n++] = *p;
  part[n] = '\0';
  return p;
}

/* Returns the start of the last component of PATH, or a null
   pointer if PATH is nothing but slashes. */
static const char *
last_part (const char *path)
{
  const char *p, *last = NULL;

  for (p = path; *p != '\0'; p++)
    if (*p != '/' && (p == path || p[-1] == '/'))
      last = p;
  return last;
}

/* Starting from DIR, follows the components of PATH that lie
   before END.  DIR is consumed. */
static struct dir *
walk (struct dir *dir, const char *path, const char *end)
{
  char part[PART_MAX + 1];

  while (dir != NULL)
    {
      struct inode *inode;

      while (path < end && *path == '/')
        path++;
      if (path >= end)
        break;
      path = get_part (path, part);

      if (!dir_lookup (dir, part, &inode) || !inode_is_dir (inode))
        {
          inode_close (inode);
          dir_close (dir);
          return NULL;
        }
      dir_close (dir);
      dir = dir_open (inode);
    }
  return dir;
}

/* Opens the directory that holds the last component of PATH and
   copies that component into NAME.  For the root itself, NAME is
   left empty and the root is returned. */
static struct dir *
open_parent (const char *path, char name[PART_MAX + 1])
{
  const char *last = last_part (path);
  struct dir *dir;
  char *parent;
  size_t len;

  name[0] = '\0';
  if (*path == '\0')
    return NULL;
  if (last == NULL)
    return dir_open_root ();
  get_part (last, name);
  if (*path != '/')
    return walk (open_cwd (), path, last);

  len = last - path;
  while (len > 1 && path[len - 1] == '/')
    len--;
  parent = malloc (len + 1);
  if (parent == NULL)
    return NULL;
  strlcpy (parent, path, len + 1);

  dir = cached_dir (parent);
  if (dir == NULL)
    {
      dir = walk (dir_open_root (), parent, parent + len);
      if (dir != NULL)
        remember (parent, dir_get_inode (dir));
    }
  free (parent);
  return dir;
}

static struct inode *
open_inode (const char *path)
{
  char name[PART_MAX + 1];
  struct inode *inode = cached_inode (path);
  struct dir *dir;

  if (inode != NULL)
    return inode;

  dir = open_parent (path, name);
  if (dir == NULL)
    return NULL;
  if (name[0] == '\0')
    inode = inode_reopen (dir_get_inode (dir));
  else
    dir_lookup (dir, name, &inode);
  dir_close (dir);

  if (inode != NULL)
    remember (path, inode);
  return inode;
}

static bool
create (const char *path, off_t initial_size, bool is_dir)
{
  char name[PART_MAX + 1];
  block_sector_t sector = 0;
  struct inode *inode;
  struct dir *dir;
  bool success;

  inode = cached_inode (path);
  if (inode != NULL)
    {
      inode_close (inode);
      return false;
    }

  dir = open_parent (path, name);
  if (dir == NULL || name[0] == '\0' || !free_map_allocate (1, &sector))
    {
      dir_close (dir);
      return false;
    }

  if (is_dir)
    success = dir_create (sector, inode_get_inumber (dir_get_inode (dir)));
  else
    success = inode_create (sector, initial_size, false);
  if (!success)
    {
      free_map_release (sector, 1);
      dir_close (dir);
      return false;
    }

  inode = inode_open (sector);
  success = inode != NULL && dir_add (dir, name, sector);
  if (success)
    remember (path, inode);
  else if (inode != NULL)
    inode_remove (inode);
  else
    free_map_release (sector, 1);
  inode_close (inode);
  dir_close (dir);
  return success;
}

/* Creates a file named NAME with the given INITIAL_SIZE.
   Returns true if successful, false otherwise.
   Fails if a file named NAME already exists,
   or if internal memory allocation fails. */
bool
filesys_create (const char *name, off_t initial_size)
{
  return create (name, initial_size, false);
}

bool
filesys_mkdir (const char *name)
{
  return create (name, 0, true);
}

/* Opens the file with the given NAME.
   Returns the new file if successful or a null pointer
   otherwise.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
struct file *
filesys_open (const char *name)
{
  return file_open (open_inode (name));
}

/* Deletes the file named NAME.
   Returns true if successful, false on failure.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
bool
filesys_remove (const char *name)
{
  char part[PART_MAX + 1];
  struct dir *dir = open_parent (name, part);
  struct inode *inode = NULL;
  bool success = false;

  if (dir == NULL)
    return false;

  /* Hold the dentry cache across the removal so nobody can pick up
     a stale entry for the inode before it is invalidated. */
  dcache_acquire ();
  if (dir_lookup (dir, part, &inode))
    {
      bool is_dir = inode_is_dir (inode);
      success = dir_remove (dir, part);
      if (success)
        dcache_invalidate (inode_get_inumber (inode), is_dir);
    }
  dcache_release ();

  inode_close (inode);
  dir_close (dir);
  return success;
}

bool
filesys_chdir (const char *name)
{
#ifdef USERPROG
  struct inode *inode = open_inode (name);
  struct thread *cur = thread_current ();
  struct dir *dir;

  if (inode == NULL || !inode_is_dir (inode))
    {
      inode_close (inode);
      return false;
    }
  dir = dir_open (inode);
  if (dir == NULL)
    return false;
  dir_close (cur->cwd);
  cur->cwd = dir;
  return true;
#else
  return false;
#endif
}

/* Formats the file system. */
static void
do_format (void)
{
  printf ("Formatting file system...");
  free_map_create ();
  if (!dir_create (ROOT_DIR_SECTOR, ROOT_DIR_SECTOR))
    PANIC ("root directory creation failed");
  free_map_close ();
  printf ("done.\n");
}
