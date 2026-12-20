#include "filesys/inode.h"
#include <debug.h>
#include <list.h>
#include <round.h>
#include <string.h>
#include "filesys/filesys.h"
#include "filesys/free-map.h"
#include "threads/malloc.h"
#include "threads/synch.h"

/* Distinguishes the indexed format from the original extent format. */
#define INODE_MAGIC 0x494e4458
#define DIRECT_CNT 123
#define SECTOR_LOCK_CNT 32
#define INDIRECT_CNT (BLOCK_SECTOR_SIZE / sizeof (block_sector_t))
#define MAX_DATA_SECTORS (DIRECT_CNT + INDIRECT_CNT + INDIRECT_CNT * INDIRECT_CNT)
#define MAX_FILE_BYTES ((off_t) (MAX_DATA_SECTORS * BLOCK_SECTOR_SIZE))
#define INVALID_SECTOR ((block_sector_t) -1)

struct inode_header
  {
    off_t length;
    uint32_t magic;
    uint32_t is_directory;
  };

/* A zero pointer denotes an unused slot.  Sector zero is reserved for
   the free-map inode and cannot be allocated as a data or index block. */
struct inode_disk
  {
    struct inode_header header;
    block_sector_t direct[DIRECT_CNT];
    block_sector_t indirect;
    block_sector_t doubly_indirect;
  };

_Static_assert (sizeof (struct inode_disk) == BLOCK_SECTOR_SIZE,
                "an inode must fit in one disk sector");

struct inode
  {
    struct list_elem elem;
    block_sector_t sector;
    bool is_directory;
    int open_cnt;                      /* Protected by open_inodes_lock. */
    bool removed;
    struct lock dir_lock;              /* Protects the directory namespace. */
    struct lock growth_lock;           /* Serializes allocation and EOF changes. */
    struct lock writers_lock;
    struct condition writers_done;
    int active_writers;
    int deny_write_cnt;
  };

struct sector_slot
  {
    block_sector_t sector;
    size_t offset;
  };

static struct list open_inodes;
static struct lock open_inodes_lock;
static struct lock sector_locks[SECTOR_LOCK_CNT];
static const uint8_t zeros[BLOCK_SECTOR_SIZE];

/* Serialize operations on the same sector, including partial writes. */
static void
read_bytes (block_sector_t sector, size_t offset, void *buffer, size_t size)
{
  struct lock *sector_lock = &sector_locks[sector % SECTOR_LOCK_CNT];
  uint8_t data[BLOCK_SECTOR_SIZE];

  lock_acquire (sector_lock);
  if (offset == 0 && size == BLOCK_SECTOR_SIZE)
    block_read (fs_device, sector, buffer);
  else
    {
      block_read (fs_device, sector, data);
      memcpy (buffer, data + offset, size);
    }
  lock_release (sector_lock);
}

static void
write_bytes (block_sector_t sector, size_t offset, const void *buffer,
             size_t size)
{
  struct lock *sector_lock = &sector_locks[sector % SECTOR_LOCK_CNT];
  uint8_t data[BLOCK_SECTOR_SIZE];

  lock_acquire (sector_lock);
  if (offset == 0 && size == BLOCK_SECTOR_SIZE)
    block_write (fs_device, sector, buffer);
  else
    {
      block_read (fs_device, sector, data);
      memcpy (data + offset, buffer, size);
      block_write (fs_device, sector, data);
    }
  lock_release (sector_lock);
}

static size_t
bytes_to_sectors (off_t length)
{
  return DIV_ROUND_UP (length, BLOCK_SECTOR_SIZE);
}

static block_sector_t
read_slot (struct sector_slot slot)
{
  block_sector_t sector;
  read_bytes (slot.sector, slot.offset, &sector, sizeof sector);
  return sector;
}

static void
write_slot (struct sector_slot slot, block_sector_t sector)
{
  write_bytes (slot.sector, slot.offset, &sector, sizeof sector);
}

/* Publish a pointer only after initializing the block it refers to. */
static block_sector_t
allocate_slot (struct sector_slot slot)
{
  block_sector_t sector;

  if (!free_map_allocate (&sector))
    return 0;
  write_bytes (sector, 0, zeros, sizeof zeros);
  write_slot (slot, sector);
  return sector;
}

static block_sector_t
follow_slot (struct sector_slot slot, bool allocate)
{
  block_sector_t sector = read_slot (slot);
  if (sector == 0 && allocate)
    sector = allocate_slot (slot);
  return sector;
}

/* Locate the pointer for logical data block INDEX.  Allocate intermediate
   index blocks only for a writer holding the growth lock or a new inode. */
static struct sector_slot
data_slot (block_sector_t inode_sector, size_t index, bool allocate)
{
  struct sector_slot slot = { inode_sector, 0 };
  block_sector_t table;

  ASSERT (index < MAX_DATA_SECTORS);
  if (index < DIRECT_CNT)
    {
      slot.offset = offsetof (struct inode_disk, direct)
                    + index * sizeof (block_sector_t);
      return slot;
    }

  index -= DIRECT_CNT;
  if (index < INDIRECT_CNT)
    slot.offset = offsetof (struct inode_disk, indirect);
  else
    {
      index -= INDIRECT_CNT;
      slot.offset = offsetof (struct inode_disk, doubly_indirect);
      table = follow_slot (slot, allocate);
      if (table == 0)
        return (struct sector_slot) { INVALID_SECTOR, 0 };
      slot.sector = table;
      slot.offset = (index / INDIRECT_CNT) * sizeof (block_sector_t);
    }

  table = follow_slot (slot, allocate);
  if (table == 0)
    return (struct sector_slot) { INVALID_SECTOR, 0 };
  return (struct sector_slot) { table,
                                (index % INDIRECT_CNT) * sizeof (block_sector_t) };
}

static block_sector_t
data_sector (block_sector_t inode_sector, size_t index)
{
  struct sector_slot slot = data_slot (inode_sector, index, false);
  block_sector_t sector;

  ASSERT (slot.sector != INVALID_SECTOR);
  sector = read_slot (slot);
  ASSERT (sector != 0);
  return sector;
}

/* Release blocks in [KEEP, END), plus index blocks whose whole subtree
   was allocated in that range.  The last path may be only partly built. */
static void
release_tree (struct sector_slot slot, unsigned depth, size_t first,
              size_t capacity, size_t keep, size_t end)
{
  block_sector_t sector;

  if (first >= end || first + capacity <= keep)
    return;
  sector = read_slot (slot);
  if (sector == 0)
    return;

  if (depth > 0)
    {
      size_t child_capacity = capacity / INDIRECT_CNT;
      size_t i = keep > first ? (keep - first) / child_capacity : 0;
      for (; i < INDIRECT_CNT && first + i * child_capacity < end; i++)
        {
          struct sector_slot child = { sector, i * sizeof (block_sector_t) };
          release_tree (child, depth - 1, first + i * child_capacity,
                        child_capacity, keep, end);
        }
    }

  if (first >= keep)
    {
      write_slot (slot, 0);
      free_map_release (sector);
    }
}

static void
release_blocks (block_sector_t sector, size_t keep, size_t end)
{
  size_t i;
  struct sector_slot indirect = { sector, offsetof (struct inode_disk, indirect) };
  struct sector_slot doubled = { sector,
                                 offsetof (struct inode_disk, doubly_indirect) };

  for (i = keep; i < DIRECT_CNT && i < end; i++)
    release_tree (data_slot (sector, i, false), 0, i, 1, keep, end);
  release_tree (indirect, 1, DIRECT_CNT, INDIRECT_CNT, keep, end);
  release_tree (doubled, 2, DIRECT_CNT + INDIRECT_CNT,
                INDIRECT_CNT * INDIRECT_CNT, keep, end);
}

/* Allocate all blocks needed for the new length, or undo every new
   allocation.  Previously visible blocks and the stored EOF stay intact. */
static bool
allocate_blocks (block_sector_t sector, off_t old_length, off_t new_length)
{
  size_t first = bytes_to_sectors (old_length);
  size_t end = bytes_to_sectors (new_length);
  size_t i;

  for (i = first; i < end; i++)
    {
      struct sector_slot slot = data_slot (sector, i, true);
      if (slot.sector == INVALID_SECTOR || allocate_slot (slot) == 0)
        {
          release_blocks (sector, first, i + 1);
          return false;
        }
    }
  return true;
}

static off_t
read_length (block_sector_t sector)
{
  off_t length;
  read_bytes (sector, offsetof (struct inode_disk, header.length),
              &length, sizeof length);
  return length;
}

static void
write_length (block_sector_t sector, off_t length)
{
  write_bytes (sector, offsetof (struct inode_disk, header.length),
               &length, sizeof length);
}

void
inode_init (void)
{
  size_t i;

  list_init (&open_inodes);
  lock_init (&open_inodes_lock);
  for (i = 0; i < SECTOR_LOCK_CNT; i++)
    lock_init (&sector_locks[i]);
}

/* Create an inode in an already reserved sector.  On failure the caller
   still owns that sector; any separately allocated blocks are reclaimed. */
bool
inode_create (block_sector_t sector, off_t length, bool is_directory)
{
  struct inode_header header = { 0, INODE_MAGIC, is_directory };

  if (length < 0 || length > MAX_FILE_BYTES
      || bytes_to_sectors (length) >= block_size (fs_device))
    return false;
  write_bytes (sector, 0, zeros, sizeof zeros);
  write_bytes (sector, 0, &header, sizeof header);
  if (!allocate_blocks (sector, 0, length))
    return false;
  write_length (sector, length);
  return true;
}

/* Destroy an unlinked inode with no open references. */
void
inode_discard (block_sector_t sector)
{
  release_blocks (sector, 0, bytes_to_sectors (read_length (sector)));
  free_map_release (sector);
}

struct inode *
inode_open (block_sector_t sector)
{
  struct inode_header header;
  struct list_elem *e;
  struct inode *inode;

  if (sector >= block_size (fs_device))
    return NULL;
  read_bytes (sector, 0, &header, sizeof header);
  if (header.magic != INODE_MAGIC)
    return NULL;

  lock_acquire (&open_inodes_lock);
  for (e = list_begin (&open_inodes); e != list_end (&open_inodes);
       e = list_next (e))
    {
      inode = list_entry (e, struct inode, elem);
      if (inode->sector == sector)
        {
          inode->open_cnt++;
          lock_release (&open_inodes_lock);
          return inode;
        }
    }

  inode = calloc (1, sizeof *inode);
  if (inode != NULL)
    {
      inode->sector = sector;
      inode->is_directory = header.is_directory != 0;
      inode->open_cnt = 1;
      lock_init (&inode->dir_lock);
      lock_init (&inode->growth_lock);
      lock_init (&inode->writers_lock);
      cond_init (&inode->writers_done);
      list_push_front (&open_inodes, &inode->elem);
    }
  lock_release (&open_inodes_lock);
  return inode;
}

struct inode *
inode_reopen (struct inode *inode)
{
  if (inode != NULL)
    {
      lock_acquire (&open_inodes_lock);
      inode->open_cnt++;
      lock_release (&open_inodes_lock);
    }
  return inode;
}

block_sector_t
inode_get_inumber (const struct inode *inode)
{
  return inode->sector;
}

bool
inode_is_dir (const struct inode *inode)
{
  return inode->is_directory;
}

bool
inode_has_other_openers (const struct inode *inode)
{
  bool open;
  lock_acquire (&open_inodes_lock);
  open = inode->open_cnt > 1;
  lock_release (&open_inodes_lock);
  return open;
}

void
inode_dir_lock (struct inode *inode)
{
  ASSERT (inode_is_dir (inode));
  lock_acquire (&inode->dir_lock);
}

void
inode_dir_unlock (struct inode *inode)
{
  lock_release (&inode->dir_lock);
}

void
inode_close (struct inode *inode)
{
  if (inode == NULL)
    return;

  lock_acquire (&open_inodes_lock);
  if (--inode->open_cnt != 0)
    {
      lock_release (&open_inodes_lock);
      return;
    }
  list_remove (&inode->elem);
  lock_release (&open_inodes_lock);

  if (inode->removed)
    inode_discard (inode->sector);
  free (inode);
}

void
inode_remove (struct inode *inode)
{
  lock_acquire (&open_inodes_lock);
  inode->removed = true;
  lock_release (&open_inodes_lock);
}

/* Snapshot EOF before reading.  Blocks below that EOF remain mapped for
   as long as this inode has an open reference. */
off_t
inode_read_at (struct inode *inode, void *buffer_, off_t size, off_t offset)
{
  uint8_t *buffer = buffer_;
  off_t length = inode_length (inode);
  off_t done = 0;

  if (offset < 0 || offset >= length || size <= 0)
    return 0;
  if (size > length - offset)
    size = length - offset;

  while (done < size)
    {
      size_t sector_ofs = offset % BLOCK_SECTOR_SIZE;
      off_t chunk = BLOCK_SECTOR_SIZE - sector_ofs;
      block_sector_t sector = data_sector (inode->sector,
                                           offset / BLOCK_SECTOR_SIZE);
      if (chunk > size - done)
        chunk = size - done;
      read_bytes (sector, sector_ofs, buffer + done, chunk);
      offset += chunk;
      done += chunk;
    }

  return done;
}

off_t
inode_write_at (struct inode *inode, const void *buffer_, off_t size,
                off_t offset)
{
  const uint8_t *buffer = buffer_;
  off_t end;
  off_t done = 0;
  bool extending = false;

  if (size <= 0 || offset < 0 || offset >= MAX_FILE_BYTES
      || size > MAX_FILE_BYTES - offset)
    return 0;
  end = offset + size;

  lock_acquire (&inode->writers_lock);
  if (inode->deny_write_cnt != 0)
    {
      lock_release (&inode->writers_lock);
      return 0;
    }
  inode->active_writers++;
  lock_release (&inode->writers_lock);

  if (end > inode_length (inode))
    {
      off_t length;
      lock_acquire (&inode->growth_lock);
      length = inode_length (inode);
      if (end <= length)
        lock_release (&inode->growth_lock);
      else if (!allocate_blocks (inode->sector, length, end))
        {
          lock_release (&inode->growth_lock);
          goto done;
        }
      else
        extending = true;
    }

  while (done < size)
    {
      size_t sector_ofs = offset % BLOCK_SECTOR_SIZE;
      off_t chunk = BLOCK_SECTOR_SIZE - sector_ofs;
      block_sector_t sector = data_sector (inode->sector,
                                           offset / BLOCK_SECTOR_SIZE);
      if (chunk > size - done)
        chunk = size - done;
      write_bytes (sector, sector_ofs, buffer + done, chunk);
      offset += chunk;
      done += chunk;
    }

  /* Readers can observe the new EOF only after the data is initialized. */
  if (extending)
    {
      write_length (inode->sector, end);
      lock_release (&inode->growth_lock);
    }

 done:
  lock_acquire (&inode->writers_lock);
  if (--inode->active_writers == 0 && inode->deny_write_cnt > 0)
    cond_broadcast (&inode->writers_done, &inode->writers_lock);
  lock_release (&inode->writers_lock);
  return done;
}

void
inode_deny_write (struct inode *inode)
{
  lock_acquire (&inode->writers_lock);
  inode->deny_write_cnt++;
  while (inode->active_writers > 0)
    cond_wait (&inode->writers_done, &inode->writers_lock);
  lock_release (&inode->writers_lock);
}

void
inode_allow_write (struct inode *inode)
{
  lock_acquire (&inode->writers_lock);
  ASSERT (inode->deny_write_cnt > 0);
  inode->deny_write_cnt--;
  lock_release (&inode->writers_lock);
}

off_t
inode_length (const struct inode *inode)
{
  return read_length (inode->sector);
}
