#pragma once
#include <csetjmp>
/// Recovery point for speculative guest memory reads on this thread (never taken on Switch:
/// bb_switch_bbgpu.c).
extern "C" __thread sigjmp_buf* runtime_fault_recover;
