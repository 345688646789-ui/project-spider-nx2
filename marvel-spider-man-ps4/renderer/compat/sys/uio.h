// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: struct iovec comes from libnx (sys/_iovec.h); no vectored I/O or
// process_vm_* calls exist on Switch.
#pragma once
#include <stddef.h>
#include <sys/types.h>
#include <sys/_iovec.h>
