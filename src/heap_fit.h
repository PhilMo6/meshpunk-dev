// heap_fit.h — a size the heap does not round up.
//
// ESP-IDF's heap (TLSF) rounds the size it looks for up to a multiple of a
// step, 1/16 of the size's power of two in a heap of 16 to 256 KB
// (heap/tlsf/tlsf_control_functions.h, mapping_search; tlsf.c, tlsf_malloc
// cuts the block to that size). The size it looks for is the request plus
// the heap's own bytes per block: 12 on the S3 boards
// (CONFIG_HEAP_POISONING_LIGHT). A request of 16,384 bytes takes a block of
// 17,408 there, one of 16,368 a block of 16,384. The step is 64 bytes for
// 1 to 2 KB, 128 for 2 to 4 KB, 256 for 4 to 8 KB, 512 for 8 to 16 KB and
// 1,024 for 16 to 32 KB. An aligned request (heap_caps_aligned_alloc) is
// cut to its own size.
//
// HEAP_FIT(n): n less the 16 bytes that keep the block at n, for an n that is
// a multiple of its step (every multiple of 1,024 up to 32 KB is). For task
// stacks and buffers whose size is a round number by choice.
#pragma once

#define HEAP_FIT(n) ((n) - 16)
