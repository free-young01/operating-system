#include "filesys/directory.h"
#include <string.h>
#include "filesys/filesys.h"
#include "filesys/inode.h"
#include "threads/malloc.h"

struct dir
  {
    struct inode *inode;
    off_t pos;
  };

struct dir_entry
  {
    block_sector_t inode_sector;
    char name[NAME_MAX + 1];
    bool in_use;
  };

#define FIRST_CHILD (2 * sizeof (struct dir_entry))

/* Write the two reserved entries before exposing a new directory. */
bool
dir_init (block_sector_t sector, block_sector_t parent)
{
  struct dir_entry entries[2] = { { sector, ".", true },
                                  { parent, "..", true } };
  struct inode *inode = inode_open (sector);
  bool written;

  if (inode == NULL)
    return false;
  written = inode_write_at (inode, entries, sizeof entries, 0) == sizeof entries;
  inode_close (inode);
  return written;
}

struct dir *
dir_open (struct inode *inode)
{
  struct dir *dir = NULL;

  if (inode != NULL && inode_is_dir (inode))
    dir = malloc (sizeof *dir);
  if (dir != NULL)
    {
      dir->inode = inode;
      dir->pos = FIRST_CHILD;
    }
  else
    inode_close (inode);
  return dir;
}

struct dir *
dir_open_root (void)
{
  return dir_open (inode_open (ROOT_DIR_SECTOR));
}

struct dir *
dir_reopen (struct dir *dir)
{
  return dir_open (inode_reopen (dir->inode));
}

void
dir_close (struct dir *dir)
{
  if (dir != NULL)
    {
      inode_close (dir->inode);
      free (dir);
    }
}

struct inode *
dir_get_inode (struct dir *dir)
{
  return dir->inode;
}

static bool
valid_child_name (const char *name)
{
  return *name != '\0' && strlen (name) <= NAME_MAX && strchr (name, '/') == NULL
         && strcmp (name, ".") != 0 && strcmp (name, "..") != 0;
}

/* Search a directory while its namespace lock is held. */
static bool
lookup (const struct dir *dir, const char *name, struct dir_entry *entry,
        off_t *found_at)
{
  off_t ofs;

  for (ofs = 0; inode_read_at (dir->inode, entry, sizeof *entry, ofs)
                == sizeof *entry; ofs += sizeof *entry)
    if (entry->in_use && strcmp (name, entry->name) == 0)
      {
        if (found_at != NULL)
          *found_at = ofs;
        return true;
      }
  return false;
}

bool
dir_lookup (const struct dir *dir, const char *name, struct inode **inode)
{
  struct dir_entry entry;

  inode_dir_lock (dir->inode);
  *inode = lookup (dir, name, &entry, NULL) ? inode_open (entry.inode_sector)
                                          : NULL;
  inode_dir_unlock (dir->inode);
  return *inode != NULL;
}

bool
dir_add (struct dir *dir, const char *name, block_sector_t inode_sector)
{
  struct dir_entry entry;
  off_t ofs;
  bool success = false;

  if (!valid_child_name (name))
    return false;

  inode_dir_lock (dir->inode);
  if (!lookup (dir, name, &entry, NULL))
    {
      for (ofs = FIRST_CHILD;
           inode_read_at (dir->inode, &entry, sizeof entry, ofs) == sizeof entry;
           ofs += sizeof entry)
        if (!entry.in_use)
          break;

      memset (&entry, 0, sizeof entry);
      entry.in_use = true;
      entry.inode_sector = inode_sector;
      strlcpy (entry.name, name, sizeof entry.name);
      success = inode_write_at (dir->inode, &entry, sizeof entry, ofs)
                == sizeof entry;
    }
  inode_dir_unlock (dir->inode);
  return success;
}

/* The caller holds the child's directory lock. */
static bool
is_empty (struct inode *inode)
{
  struct dir_entry entry;
  off_t ofs;

  for (ofs = FIRST_CHILD;
       inode_read_at (inode, &entry, sizeof entry, ofs) == sizeof entry;
       ofs += sizeof entry)
    if (entry.in_use)
      return false;
  return true;
}

bool
dir_remove (struct dir *dir, const char *name, bool directory_required)
{
  struct dir_entry entry;
  struct inode *inode = NULL;
  off_t ofs;
  bool success = false;

  if (!valid_child_name (name))
    return false;

  inode_dir_lock (dir->inode);
  if (!lookup (dir, name, &entry, &ofs))
    goto done;
  inode = inode_open (entry.inode_sector);
  if (inode == NULL || (directory_required && !inode_is_dir (inode)))
    goto done;
  if (inode_is_dir (inode))
    {
      bool removable;
      /* Only real child links reach here.  Directory locks are taken
         parent before child, including for the emptiness check. */
      inode_dir_lock (inode);
      removable = !inode_has_other_openers (inode) && is_empty (inode);
      inode_dir_unlock (inode);
      if (!removable)
        goto done;
    }

  entry.in_use = false;
  if (inode_write_at (dir->inode, &entry, sizeof entry, ofs) == sizeof entry)
    {
      inode_remove (inode);
      success = true;
    }

 done:
  inode_dir_unlock (dir->inode);
  inode_close (inode);
  return success;
}

bool
dir_readdir (struct dir *dir, char name[NAME_MAX + 1])
{
  struct dir_entry entry;
  bool found = false;

  inode_dir_lock (dir->inode);
  while (inode_read_at (dir->inode, &entry, sizeof entry, dir->pos)
         == sizeof entry)
    {
      dir->pos += sizeof entry;
      if (entry.in_use)
        {
          strlcpy (name, entry.name, NAME_MAX + 1);
          found = true;
          break;
        }
    }
  inode_dir_unlock (dir->inode);
  return found;
}
