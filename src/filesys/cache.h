#ifndef FILESYS_CACHE_H
#define FILESYS_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include "devices/block.h"

void cache_init (void);
void cache_read (block_sector_t, void *, size_t ofs, size_t size, bool meta);
void cache_write (block_sector_t, const void *, size_t ofs, size_t size,
                  bool meta);
void cache_zero (block_sector_t, bool meta);
void cache_prefetch (block_sector_t);
void cache_flush (void);
void cache_done (void);

#endif /* filesys/cache.h */
