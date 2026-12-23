// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: newlib errno plus Linux codes the renderer's event queues return.
#pragma once
#include_next <errno.h>
#ifndef ESHUTDOWN
#define ESHUTDOWN 108
#endif
