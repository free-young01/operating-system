#include "filesys/free-map.h"
#include <bitmap.h>
#include <debug.h>
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "filesys/inode.h"
#include "threads/synch.h"

static struct file *free_map_file;
static struct bitmap *free_map;
static struct lock free_map_lock;
static size_t next_free;

void
free_map_init (void)
{
  lock_init (&free_map_lock);
  free_map = bitmap_create (block_size (fs_device));
  if (free_map == NULL)
    PANIC ("bitmap creation failed--file system device is too large");
  bitmap_mark (free_map, FREE_MAP_SECTOR);
  bitmap_mark (free_map, ROOT_DIR_SECTOR);
  next_free = ROOT_DIR_SECTOR + 1;
}

/* Allocate a single sector, so available space need not be contiguous.
   The preallocated bitmap file never grows while this lock is held. */
bool
free_map_allocate (block_sector_t *sectorp)
{
  size_t sector;

  lock_acquire (&free_map_lock);
  sector = bitmap_scan_and_flip (free_map, next_free, 1, false);
  if (sector != BITMAP_ERROR)
    {
      if (free_map_file != NULL && !bitmap_write (free_map, free_map_file))
        {
          bitmap_reset (free_map, sector);
          sector = BITMAP_ERROR;
        }
      else
        {
          next_free = sector + 1;
          *sectorp = sector;
        }
    }
  lock_release (&free_map_lock);
  return sector != BITMAP_ERROR;
}

void
free_map_release (block_sector_t sector)
{
  lock_acquire (&free_map_lock);
  ASSERT (sector > ROOT_DIR_SECTOR && bitmap_test (free_map, sector));
  bitmap_reset (free_map, sector);
  if (sector < next_free)
    next_free = sector;
  if (free_map_file != NULL && !bitmap_write (free_map, free_map_file))
    PANIC ("can't update free map");
  lock_release (&free_map_lock);
}

void
free_map_open (void)
{
  free_map_file = file_open (inode_open (FREE_MAP_SECTOR));
  if (free_map_file == NULL)
    PANIC ("can't open indexed free map; format a new file system with -f");
  if (!bitmap_read (free_map, free_map_file))
    PANIC ("can't read free map");
}

void
free_map_close (void)
{
  lock_acquire (&free_map_lock);
  file_close (free_map_file);
  free_map_file = NULL;
  lock_release (&free_map_lock);
}

void
free_map_create (void)
{
  if (!inode_create (FREE_MAP_SECTOR, bitmap_file_size (free_map), false))
    PANIC ("free map creation failed");

  free_map_file = file_open (inode_open (FREE_MAP_SECTOR));
  if (free_map_file == NULL)
    PANIC ("can't open free map");
  if (!bitmap_write (free_map, free_map_file))
    PANIC ("can't write free map");
}
