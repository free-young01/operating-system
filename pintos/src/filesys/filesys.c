#include "filesys/filesys.h"
#include <debug.h>
#include <stdio.h>
#include <string.h>
#include "filesys/cache.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/free-map.h"
#include "filesys/inode.h"
#include "threads/thread.h"

struct block *fs_device;

static void do_format (void);

void
filesys_init (bool format)
{
  fs_device = block_get_role (BLOCK_FILESYS);
  if (fs_device == NULL)
    PANIC ("No file system device found, can't initialize file system.");

  cache_init ();
  inode_init ();
  free_map_init ();
  if (format)
    do_format ();
  free_map_open ();
}

void
filesys_done (void)
{
  if (fs_device != NULL)
    {
      free_map_close ();
      cache_flush ();
    }
}

/* Parse one path component.  Return 1 on success, 0 at the end, and
   -1 for an overlong component.  Repeated separators are skipped. */
static int
next_component (const char **path, char name[NAME_MAX + 1])
{
  const char *p = *path;
  size_t length = 0;

  while (*p == '/')
    p++;
  while (*p != '\0' && *p != '/')
    {
      if (length == NAME_MAX)
        return -1;
      name[length++] = *p++;
    }
  name[length] = '\0';
  while (*p == '/')
    p++;
  *path = p;
  return length > 0;
}

/* Open the parent of the last path component.  A path consisting only
   of slashes returns the root with an empty final component. */
static struct dir *
resolve_parent (const char *path, char name[NAME_MAX + 1])
{
  struct dir *dir;
  struct dir *cwd = thread_current ()->cwd;
  const char *rest = path;
  int component;

  if (*path == '\0')
    return NULL;
  dir = *path == '/' || cwd == NULL ? dir_open_root () : dir_reopen (cwd);
  while (dir != NULL)
    {
      struct inode *child;
      component = next_component (&rest, name);
      if (component >= 0 && *rest == '\0')
        return dir;
      if (component < 0)
        break;

      dir_lookup (dir, name, &child);
      dir_close (dir);
      dir = dir_open (child);
    }
  dir_close (dir);
  return NULL;
}

static bool
ends_in_slash (const char *path)
{
  return path[strlen (path) - 1] == '/';
}

static bool
create (const char *path, off_t length, bool is_directory)
{
  char name[NAME_MAX + 1];
  struct dir *parent = resolve_parent (path, name);
  block_sector_t sector;
  bool success = false;

  if (parent == NULL)
    return false;
  if (name[0] != '\0' && strcmp (name, ".") != 0 && strcmp (name, "..") != 0
      && (is_directory || !ends_in_slash (path))
      && free_map_allocate (&sector))
    {
      if (!inode_create (sector, length, is_directory))
        free_map_release (sector);
      else
        {
          if (!is_directory
              || dir_init (sector, inode_get_inumber (dir_get_inode (parent))))
            success = dir_add (parent, name, sector);
          if (!success)
            inode_discard (sector);
        }
    }
  dir_close (parent);
  return success;
}

bool
filesys_create (const char *path, off_t initial_size)
{
  return create (path, initial_size, false);
}

bool
filesys_mkdir (const char *path)
{
  return create (path, 0, true);
}

struct inode *
filesys_open_inode (const char *path)
{
  char name[NAME_MAX + 1];
  struct dir *parent = resolve_parent (path, name);
  struct inode *inode = NULL;

  if (parent == NULL)
    return NULL;
  if (name[0] == '\0')
    inode = inode_reopen (dir_get_inode (parent));
  else
    dir_lookup (parent, name, &inode);
  dir_close (parent);

  if (inode != NULL && ends_in_slash (path) && !inode_is_dir (inode))
    {
      inode_close (inode);
      return NULL;
    }
  return inode;
}

struct file *
filesys_open (const char *path)
{
  return file_open (filesys_open_inode (path));
}

bool
filesys_chdir (const char *path)
{
  struct thread *cur = thread_current ();
  struct dir *dir = dir_open (filesys_open_inode (path));

  if (dir == NULL)
    return false;
  dir_close (cur->cwd);
  cur->cwd = dir;
  return true;
}

bool
filesys_remove (const char *path)
{
  char name[NAME_MAX + 1];
  struct dir *parent = resolve_parent (path, name);
  bool removed = false;

  if (parent != NULL)
    {
      removed = dir_remove (parent, name, ends_in_slash (path));
      dir_close (parent);
    }
  return removed;
}

static void
do_format (void)
{
  printf ("Formatting file system...");
  free_map_create ();
  if (!inode_create (ROOT_DIR_SECTOR, 0, true)
      || !dir_init (ROOT_DIR_SECTOR, ROOT_DIR_SECTOR))
    PANIC ("root directory creation failed");
  free_map_close ();
  printf ("done.\n");
}
