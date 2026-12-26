/* reT2T diagnosis (-DRESOT_MEMTRACE=ON, src/memtrace_switch.c): the prefetches are recorded too. */
#pragma once
#ifdef __cplusplus
extern "C" void resot_mt_prefetch(const void *);
#else
extern void resot_mt_prefetch(const void *);
#endif
#define __builtin_prefetch(p, ...) resot_mt_prefetch((const void *)(p))
