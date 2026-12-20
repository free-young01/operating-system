#include "filesys/cache.h"
#include <debug.h>
#include <string.h>
#include "devices/timer.h"
#include "filesys/filesys.h"
#include "threads/synch.h"
#include "threads/thread.h"

#define CACHE_SIZE 64
#define READ_AHEAD_SIZE 16
#define INVALID_SECTOR ((block_sector_t) -1)
#define WRITE_BEHIND_TICKS (5 * TIMER_FREQ)

struct cache_entry
  {
    /* Protected by table_lock.  A pinned entry cannot be reassigned. */
    block_sector_t sector;
    block_sector_t evicting;
    unsigned pins;
    bool accessed;

    /* Protected by data_lock, including during disk I/O. */
    struct lock data_lock;
    bool dirty;
    uint8_t data[BLOCK_SECTOR_SIZE];
  };

static struct cache_entry cache[CACHE_SIZE];
static size_t clock_hand;
static struct lock table_lock;
static struct condition table_changed;

static block_sector_t ahead_queue[READ_AHEAD_SIZE];
static size_t ahead_head;
static size_t ahead_count;
static struct lock ahead_lock;
static struct semaphore ahead_ready;

static void read_ahead_worker (void *aux);
static void write_behind_worker (void *aux);

void
cache_init (void)
{
  size_t i;

  lock_init (&table_lock);
  cond_init (&table_changed);
  for (i = 0; i < CACHE_SIZE; i++)
    {
      cache[i].sector = INVALID_SECTOR;
      cache[i].evicting = INVALID_SECTOR;
      lock_init (&cache[i].data_lock);
    }

  lock_init (&ahead_lock);
  sema_init (&ahead_ready, 0);
  if (thread_create ("fs-read-ahead", PRI_DEFAULT, read_ahead_worker, NULL)
      == TID_ERROR
      || thread_create ("fs-write-behind", PRI_DEFAULT, write_behind_worker,
                        NULL) == TID_ERROR)
    PANIC ("could not start file system cache workers");
}

/* Look for a free or unpinned entry, giving accessed entries a second
   chance.  Return NULL if all entries are pinned. */
static struct cache_entry *
select_victim (void)
{
  size_t i;

  for (i = 0; i < 2 * CACHE_SIZE; i++)
    {
      struct cache_entry *entry = &cache[clock_hand];
      clock_hand = (clock_hand + 1) % CACHE_SIZE;
      if (entry->pins != 0)
        continue;
      if (entry->sector == INVALID_SECTOR || !entry->accessed)
        return entry;
      entry->accessed = false;
    }
  return NULL;
}

/* Pin SECTOR and return its locked data.  A full-sector write can
   initialize the new entry without reading the old contents. */
static struct cache_entry *
get_entry (block_sector_t sector, bool full_write)
{
  struct cache_entry *entry;

  ASSERT (sector < block_size (fs_device));
  lock_acquire (&table_lock);
  for (;;)
    {
      size_t i;

      for (i = 0; i < CACHE_SIZE; i++)
        if (cache[i].sector == sector || cache[i].evicting == sector)
          break;

      if (i < CACHE_SIZE && cache[i].sector == sector)
        {
          entry = &cache[i];
          entry->pins++;
          entry->accessed = true;
          lock_release (&table_lock);
          lock_acquire (&entry->data_lock);
          return entry;
        }

      /* Wait for write-back of this sector or for a slot to become free. */
      if (i == CACHE_SIZE && (entry = select_victim ()) != NULL)
        break;
      cond_wait (&table_changed, &table_lock);
    }

  /* Reserve both identities until any dirty eviction reaches the disk.
     A victim has no users, so taking its data lock here cannot block. */
  lock_acquire (&entry->data_lock);
  entry->evicting = entry->sector;
  entry->sector = sector;
  entry->pins = 1;
  entry->accessed = true;
  lock_release (&table_lock);

  if (entry->dirty)
    {
      block_write (fs_device, entry->evicting, entry->data);
      entry->dirty = false;
    }
  if (!full_write)
    block_read (fs_device, sector, entry->data);

  lock_acquire (&table_lock);
  entry->evicting = INVALID_SECTOR;
  cond_broadcast (&table_changed, &table_lock);
  lock_release (&table_lock);
  return entry;
}

static void
put_entry (struct cache_entry *entry)
{
  lock_release (&entry->data_lock);
  lock_acquire (&table_lock);
  if (--entry->pins == 0)
    cond_broadcast (&table_changed, &table_lock);
  lock_release (&table_lock);
}

void
cache_read (block_sector_t sector, size_t offset, void *buffer, size_t size)
{
  struct cache_entry *entry;

  ASSERT (offset <= BLOCK_SECTOR_SIZE && size <= BLOCK_SECTOR_SIZE - offset);
  entry = get_entry (sector, false);
  memcpy (buffer, entry->data + offset, size);
  put_entry (entry);
}

void
cache_write (block_sector_t sector, size_t offset, const void *buffer,
             size_t size)
{
  struct cache_entry *entry;

  ASSERT (offset <= BLOCK_SECTOR_SIZE && size <= BLOCK_SECTOR_SIZE - offset);
  entry = get_entry (sector, offset == 0 && size == BLOCK_SECTOR_SIZE);
  memcpy (entry->data + offset, buffer, size);
  entry->dirty = true;
  put_entry (entry);
}

void
cache_flush (void)
{
  size_t i;

  for (i = 0; i < CACHE_SIZE; i++)
    {
      struct cache_entry *entry = &cache[i];
      lock_acquire (&table_lock);
      if (entry->sector == INVALID_SECTOR)
        {
          lock_release (&table_lock);
          continue;
        }
      entry->pins++;
      lock_release (&table_lock);

      lock_acquire (&entry->data_lock);
      if (entry->dirty)
        {
          block_write (fs_device, entry->sector, entry->data);
          entry->dirty = false;
        }
      put_entry (entry);
    }
}

/* Queue a best-effort hint; a full queue never delays a foreground read. */
void
cache_read_ahead (block_sector_t sector)
{
  size_t i;

  lock_acquire (&ahead_lock);
  for (i = 0; i < ahead_count; i++)
    if (ahead_queue[(ahead_head + i) % READ_AHEAD_SIZE] == sector)
      break;
  if (i == ahead_count && ahead_count < READ_AHEAD_SIZE)
    {
      ahead_queue[(ahead_head + ahead_count) % READ_AHEAD_SIZE] = sector;
      ahead_count++;
      sema_up (&ahead_ready);
    }
  lock_release (&ahead_lock);
}

static void
read_ahead_worker (void *aux UNUSED)
{
  for (;;)
    {
      block_sector_t sector;
      sema_down (&ahead_ready);
      lock_acquire (&ahead_lock);
      sector = ahead_queue[ahead_head];
      ahead_head = (ahead_head + 1) % READ_AHEAD_SIZE;
      ahead_count--;
      lock_release (&ahead_lock);

      put_entry (get_entry (sector, false));
    }
}

static void
write_behind_worker (void *aux UNUSED)
{
  for (;;)
    {
      timer_sleep (WRITE_BEHIND_TICKS);
      cache_flush ();
    }
}
