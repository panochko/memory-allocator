# Memory Allocator

A simplified `malloc` / `free` written in C on top of `mmap`, built as a systems programming course assignment at ITMO University from a course template.

## How it works

- The heap is a linked list of blocks. Each block has a packed header: pointer to the next block, capacity and a free flag.
- `_malloc` uses first fit. It merges adjacent free blocks while searching and splits a block that is too large. The minimum block capacity is 24 bytes.
- When no block fits, the heap grows with `mmap`: first right after the last block, otherwise wherever the kernel chooses.
- `_free` marks a block as free and merges it with the free blocks that follow it.
- `heap_term` unmaps all heap regions.

## API

    void* heap_init(size_t initial_size);
    void* _malloc(size_t query);
    void  _free(void* mem);
    void  heap_term(void);

## Build and test

Requires Linux, CMake 3.12+ and GCC or Clang.

    cmake -B build
    cmake --build build --target check

## Limitations

- Not thread-safe.
- Payload addresses are not guaranteed to be 16-byte aligned.
- `_free` does not merge with the preceding block; that happens during a later allocation.
