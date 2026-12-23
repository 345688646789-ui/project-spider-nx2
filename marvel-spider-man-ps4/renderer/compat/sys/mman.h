// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: the mmap subset the renderer uses, for libnx. Anonymous mappings are
// zeroed page-aligned heap blocks (committed at once); file and fixed mappings fail.
// mprotect cannot change heap permissions on Switch: it records the request and returns 0
// (the renderer runs with software write tracking there, not page protection).
#pragma once
#include <stddef.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PROT_NONE 0x0
#define PROT_READ 0x1
#define PROT_WRITE 0x2
#define PROT_EXEC 0x4
#define MAP_SHARED 0x01
#define MAP_PRIVATE 0x02
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON MAP_ANONYMOUS
#define MAP_NORESERVE 0x4000
#define MAP_FIXED_NOREPLACE 0x100000
#define MAP_FAILED ((void *)-1)
#define MADV_DONTNEED 4
#define MADV_FREE 8
#define MADV_WILLNEED 3
void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void *addr, size_t length);
int mprotect(void *addr, size_t len, int prot);
int madvise(void *addr, size_t length, int advice);
/* Diagnostics for the bridge: bytes currently mapped and mprotect calls ignored. */
size_t bbswitch_mmap_bytes(void);
unsigned long bbswitch_mprotect_ignored(void);
#ifdef __cplusplus
}
#endif
