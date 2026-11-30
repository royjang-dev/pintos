#ifndef FILESYS_DCACHE_H
#define FILESYS_DCACHE_H

#include <stdbool.h>
#include "devices/block.h"

extern bool dcache_enabled;

void dcache_init (void);
void dcache_acquire (void);
void dcache_release (void);
bool dcache_lookup (const char *path, block_sector_t *inumber);
void dcache_insert (const char *path, block_sector_t inumber);
void dcache_invalidate (block_sector_t inumber, bool is_dir);

#endif /* filesys/dcache.h */
