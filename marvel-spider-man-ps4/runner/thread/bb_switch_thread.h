// SPDX-License-Identifier: GPL-2.0-or-later
// Switch 2 guest pthread bridge for the supported Bloodborne 1.09 image.
#pragma once

#include <pthread.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>

typedef void *(*BbSwitchThreadAlloc)(size_t bytes, void *opaque);
typedef uint64_t (*BbSwitchThreadEnter)(uintptr_t entry, uintptr_t argument,
                                        void *guest_stack, size_t stack_size,
                                        void *opaque);
typedef void (*BbSwitchThreadSetPointer)(uintptr_t tcb, void *opaque);
typedef void (*BbSwitchThreadSetLabel)(const char *name, void *opaque);
typedef void (*BbSwitchThreadWritten)(uintptr_t address, size_t bytes,
                                      void *opaque);
typedef void (*BbSwitchThreadLog)(const char *message, void *opaque);

typedef struct {
    BbSwitchThreadAlloc alloc_guest;
    BbSwitchThreadEnter enter_guest;
    BbSwitchThreadSetPointer set_pointer;
    BbSwitchThreadSetLabel set_label;
    BbSwitchThreadWritten written;
    BbSwitchThreadLog log;
    void *opaque;
} BbSwitchThreadCallbacks;

typedef struct {
    BbSwitchThreadCallbacks callbacks;
    const uint8_t *main_tls_template;
    uint64_t main_tls_filesz, main_tls_memsz, main_tls_align;
    pthread_mutex_t lock;
    void *threads;
    void *attributes;
    size_t created, joined, exited;
    uintptr_t guest_base;
    size_t guest_size;
} BbSwitchThreadState;

// Install once, before guest code runs. The template must remain valid for
// the lifetime of all guest threads. No native execution of guest pointers.
int bb_switch_thread_init(BbSwitchThreadState *state,
                          const BbSwitchThreadCallbacks *callbacks,
                          const void *main_tls_template, uint64_t filesz,
                          uint64_t memsz, uint64_t align);

// Replace bootrun's temporary TCB setup with the same variant-II TLS layout
// used for every spawned guest pthread. Sets bbcpu's thread pointer and label
// through callbacks. Returns zero on success.
int32_t *bb_switch_thread_errno_slot(void);
int bb_switch_thread_attach_main(BbSwitchThreadState *state);

// Exact function NIDs from upstream runtime_thread.c. Unknown/data imports
// return zero, so the caller keeps a named diagnostic trap.
uintptr_t bb_switch_thread_resolve(const char *nid, int is_data, void *context);

// The game's main thread runs on a host thread main.c owns; it ends for the launcher by
// a longjmp to `point` (set on that thread, before the game is entered; NULL clears it).
void bb_switch_thread_set_leave_point(jmp_buf *point);
// Game threads started and not yet ended (the main one is main.c's), with their names.
size_t bb_switch_thread_unfinished(char *names, size_t size);

// A guest thread (its own TCB and TLS, so game code it calls back into finds them) whose
// start is the native ENTRY: the online module's dispatcher, which runs the game's matching and
// signaling callbacks. STACK 0: the default. 0 or a positive errno value (the module's host
// interface, bbnet.h). Joined and ended like the game's threads.
int32_t bb_switch_thread_spawn_native(void **out, void *(*entry)(void *), void *argument,
                                      uint64_t stack, const char *name);
int32_t bb_switch_thread_join_native(void *thread, void **result);
void bb_switch_thread_exit_native(void *value) __attribute__((noreturn));
