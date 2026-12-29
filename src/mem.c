#define _DEFAULT_SOURCE

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "mem_internals.h"
#include "mem.h"
#include "util.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

void debug_block(struct block_header* b, const char* fmt, ... );
void debug(const char* fmt, ... );

extern inline block_size size_from_capacity( block_capacity cap );
extern inline block_capacity capacity_from_size( block_size sz );

static bool            block_is_big_enough( size_t query, struct block_header* block ) { return block->capacity.bytes >= query; }
static size_t          pages_count   ( size_t mem )                      { return mem / getpagesize() + ((mem % getpagesize()) > 0); }
static size_t          round_pages   ( size_t mem )                      { return getpagesize() * pages_count( mem ) ; }

static void block_init( void* restrict addr, block_size block_sz, void* restrict next ) {
  *((struct block_header*)addr) = (struct block_header) {
    .next = next,
    .capacity = capacity_from_size(block_sz),
    .is_free = true
  };
}

static size_t region_actual_size( size_t query ) { return size_max( round_pages( query ), REGION_MIN_SIZE ); }

extern inline bool region_is_invalid( const struct region* r );



static void* map_pages(void const* addr, size_t length, int additional_flags) {
  return mmap( (void*) addr, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | additional_flags , -1, 0 );
}

/*  allocate a memory region and initialize it with a single block */
static struct region alloc_region  ( void const * addr, size_t query ) {
  const size_t size = region_actual_size( size_from_capacity( (block_capacity) { query } ).bytes );

  void* mapped = map_pages( addr, size, MAP_FIXED_NOREPLACE );
  if ( mapped == MAP_FAILED ) {
    mapped = map_pages( addr, size, 0 );
  }
  if ( mapped == MAP_FAILED ) return REGION_INVALID;

  block_init( mapped, (block_size) { size }, NULL );
  return (struct region) { .addr = mapped, .size = size, .extends = mapped == addr };
}

static void* block_after( struct block_header const* block )         ;

void* heap_init( size_t initial ) {
  const struct region region = alloc_region( HEAP_START, initial );
  if ( region_is_invalid(&region) ) return NULL;

  return region.addr;
}

/*  release all memory allocated for the heap */
void heap_term( ) {
  struct block_header* block = (struct block_header*) HEAP_START;

  while ( block ) {
    void* const region_start = block;
    size_t region_size = 0;
    struct block_header* next_region = NULL;

    for ( struct block_header* cur = block; cur; cur = cur->next ) {
      region_size += size_from_capacity( cur->capacity ).bytes;
      if ( cur->next == NULL || (void*) cur->next != block_after( cur ) ) {
        next_region = cur->next;
        break;
      }
    }

    munmap( region_start, region_size );
    block = next_region;
  }
}

#define BLOCK_MIN_CAPACITY 24

/*  --- Splitting blocks (when the free block found is too large) --- */

static bool block_splittable( struct block_header* restrict block, size_t query) {
  return block-> is_free && query + offsetof( struct block_header, contents ) + BLOCK_MIN_CAPACITY <= block->capacity.bytes;
}

static bool split_if_too_big( struct block_header* block, size_t query ) {
  if ( !block_splittable( block, query ) ) return false;

  struct block_header* const second = (struct block_header*) ( block->contents + query );
  const block_size second_size = { block->capacity.bytes - query };

  block_init( second, second_size, block->next );
  block->capacity.bytes = query;
  block->next = second;
  return true;
}


/*  --- Merging adjacent free blocks --- */

static void* block_after( struct block_header const* block )              {
  return  (void*) (block->contents + block->capacity.bytes);
}
static bool blocks_continuous (
                               struct block_header const* fst,
                               struct block_header const* snd ) {
  return (void*)snd == block_after(fst);
}

static bool mergeable(struct block_header const* restrict fst, struct block_header const* restrict snd) {
  return fst->is_free && snd->is_free && blocks_continuous( fst, snd ) ;
}

static bool try_merge_with_next( struct block_header* block ) {
  struct block_header* const next = block->next;
  if ( next == NULL || !mergeable( block, next ) ) return false;

  block->capacity.bytes += size_from_capacity( next->capacity ).bytes;
  block->next = next->next;
  return true;
}


/*  --- ... when the current heap size is enough --- */

struct block_search_result {
  enum {BSR_FOUND_GOOD_BLOCK, BSR_REACHED_END_NOT_FOUND, BSR_CORRUPTED} type;
  struct block_header* block;
};


static struct block_search_result find_good_or_last  ( struct block_header* restrict block, size_t sz )    {
  if ( block == NULL ) return (struct block_search_result) { BSR_CORRUPTED, NULL };

  struct block_header* last = block;
  while ( block ) {
    while ( try_merge_with_next( block ) ) { }

    if ( block->is_free && block_is_big_enough( sz, block ) )
      return (struct block_search_result) { BSR_FOUND_GOOD_BLOCK, block };

    last = block;
    block = block->next;
  }
  return (struct block_search_result) { BSR_REACHED_END_NOT_FOUND, last };
}

/*  Try to allocate memory starting from `block` without growing the heap.
 Can be reused once the heap has been grown. */
static struct block_search_result try_memalloc_existing ( size_t query, struct block_header* block ) {
  struct block_search_result result = find_good_or_last( block, query );

  if ( result.type == BSR_FOUND_GOOD_BLOCK ) {
    split_if_too_big( result.block, query );
    result.block->is_free = false;
  }
  return result;
}



static struct block_header* grow_heap( struct block_header* restrict last, size_t query ) {
  if ( last == NULL ) return NULL;

  const struct region region = alloc_region( block_after( last ), query );
  if ( region_is_invalid( &region ) ) return NULL;

  last->next = (struct block_header*) region.addr;

  if ( region.extends && try_merge_with_next( last ) ) return last;
  return (struct block_header*) region.addr;
}

/*  Core malloc logic: returns the header of the allocated block */
static struct block_header* memalloc( size_t query, struct block_header* heap_start) {
  query = size_max( query, BLOCK_MIN_CAPACITY );

  struct block_search_result result = try_memalloc_existing( query, heap_start );
  if ( result.type == BSR_FOUND_GOOD_BLOCK ) return result.block;

  if ( result.type == BSR_REACHED_END_NOT_FOUND ) {
    struct block_header* const grown = grow_heap( result.block, query );
    if ( grown == NULL ) return NULL;

    result = try_memalloc_existing( query, grown );
    if ( result.type == BSR_FOUND_GOOD_BLOCK ) return result.block;
  }

  return NULL;
}

void* _malloc( size_t query ) {
  struct block_header* const addr = memalloc( query, (struct block_header*) HEAP_START );
  if (addr) return addr->contents;
  else return NULL;
}

static struct block_header* block_get_header(void* contents) {
  return (struct block_header*) (((uint8_t*)contents)-offsetof(struct block_header, contents));
}

void _free( void* mem ) {
  if (!mem) return ;
  struct block_header* header = block_get_header( mem );
  header->is_free = true;
  while ( try_merge_with_next( header ) ) { }
}
