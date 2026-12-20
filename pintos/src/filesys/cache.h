#ifndef FILESYS_CACHE_H
#define FILESYS_CACHE_H

#include "devices/block.h"

void cache_init (void);
void cache_flush (void);
void cache_read (block_sector_t, size_t offset, void *, size_t size);
void cache_write (block_sector_t, size_t offset, const void *, size_t size);
void cache_read_ahead (block_sector_t);

#endif /* filesys/cache.h */
