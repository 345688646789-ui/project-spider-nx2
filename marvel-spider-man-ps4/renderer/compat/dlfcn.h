// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: no dynamic loader on Switch; every lookup fails, so optional
// libraries (renderdoc, DLSS, ...) report themselves absent.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#define RTLD_LAZY 0x1
#define RTLD_NOW 0x2
#define RTLD_LOCAL 0x0
#define RTLD_GLOBAL 0x100
#define RTLD_NOLOAD 0x4
#define RTLD_DEFAULT ((void *)0)
#define RTLD_NEXT ((void *)-1)
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
static inline void *dlopen(const char *f, int m) { (void)f; (void)m; return 0; }
static inline void *dlsym(void *h, const char *s) { (void)h; (void)s; return 0; }
static inline int dlclose(void *h) { (void)h; return 0; }
static inline const char *dlerror(void) { return "no dynamic loader on Switch"; }
static inline int dladdr(const void *a, Dl_info *i) { (void)a; (void)i; return 0; }
#ifdef __cplusplus
}
#endif
