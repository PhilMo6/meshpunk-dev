// Protocol module memory: the shared pool and the LoRa block (proto_pool.h).
//
// The shared pool is a fixed multi_heap reserved ONCE, very early in setup(),
// before the theme fonts, the 1MB Lua gap and the Lua arena (the USB
// dynamic-driver pool's rationale, usb_pool.cpp): the modules of the slots
// that switch while the Lua session runs live low in PSRAM and never
// fragment the region the ELF games need.
//
// The LoRa block is a multi_heap of its own, allocated from the PSRAM heap
// when the LoRa slot loads a module and returned to it when that module is
// unloaded. The LoRa slot's protocol changes only while the Lua session is
// down (and at boot before the first session), so the block borders the free
// space both times: freed, it joins that space again. Everything the
// protocol allocates lives inside it, so a protocol that frees nothing
// itself (MeshCore's library objects have no destructors) gives its memory
// back with the block.

#include "proto_pool.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <multi_heap.h>

#include "../meshpunk_sync.h"   // SLog

// The shared pool's size. The largest set of module images it holds at one
// time is about 52 KB on the S3 boards and 73 KB on the T-Display P4 (the
// BLE slot's module, the WiFi slot's, the three keyboard radios'), plus what
// those protocols allocate.
#define PROTO_POOL_SHARED_KB 128

// What a multi_heap of this size needs for itself beyond the allocations'
// bytes (its control structure and the first block's header), rounded up.
#define PROTO_POOL_BOOKKEEPING 4096

struct ProtoPool {
    const char*         name;
    multi_heap_handle_t heap;
    void*               mem;
    size_t              bytes;
    // multi_heap takes this lock around each of its operations once
    // multi_heap_set_lock has named it (a heap from multi_heap_register has
    // none). Two tasks use a pool at the same time: the slot engine loads
    // modules on the Lua task without the mesh lock, and a running protocol
    // allocates on the mesh task.
    portMUX_TYPE        lock;
};

static ProtoPool s_shared = { "shared pool", nullptr, nullptr, 0, portMUX_INITIALIZER_UNLOCKED };
static ProtoPool s_lora   = { "LoRa block",  nullptr, nullptr, 0, portMUX_INITIALIZER_UNLOCKED };

static bool pool_make(ProtoPool* p, size_t bytes) {
    p->mem = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p->mem) return false;
    p->heap = multi_heap_register(p->mem, bytes);
    if (!p->heap) {
        heap_caps_free(p->mem);
        p->mem = nullptr;
        return false;
    }
    multi_heap_set_lock(p->heap, &p->lock);
    p->bytes = bytes;
    return true;
}

static void* pool_alloc(ProtoPool* p, size_t size) {
    void* ptr = p->heap ? multi_heap_malloc(p->heap, size) : nullptr;
    if (!ptr) {
        // An exhausted pool must NEVER be a silent NULL: a starved protocol
        // allocation surfaces as a mystery crash ticks later.
        SLog.printf("[proto_pool] %s: ALLOC FAILED size=%u free=%u\n", p->name, (unsigned)size,
                    (unsigned)(p->heap ? multi_heap_free_size(p->heap) : 0));
    }
    return ptr;
}

static void pool_free(ProtoPool* p, void* ptr) {
    if (p->heap && ptr) multi_heap_free(p->heap, ptr);
}

// ── The shared pool ─────────────────────────────────────────────────────────

void proto_pool_init(void) {
    if (s_shared.heap) return;
    const size_t bytes = (size_t)PROTO_POOL_SHARED_KB * 1024;
    if (!pool_make(&s_shared, bytes)) {
        SLog.printf("[proto_pool] shared pool reserve FAILED (%uKB) - protocol modules disabled\n",
                    (unsigned)PROTO_POOL_SHARED_KB);
        return;
    }
    SLog.printf("[proto_pool] shared pool %uKB @%p (low PSRAM)\n",
                (unsigned)PROTO_POOL_SHARED_KB, s_shared.mem);
}

void*  proto_pool_alloc(size_t size) { return pool_alloc(&s_shared, size); }
void   proto_pool_free(void* p)      { pool_free(&s_shared, p); }
size_t proto_pool_free_bytes(void) {
    return s_shared.heap ? multi_heap_free_size(s_shared.heap) : 0;
}
size_t proto_pool_least_free_bytes(void) {
    return s_shared.heap ? multi_heap_minimum_free_size(s_shared.heap) : 0;
}

// ── The LoRa block ──────────────────────────────────────────────────────────

bool proto_lora_block_create(size_t bytes) {
    if (s_lora.heap) {
        SLog.println("[proto_pool] LoRa block create refused: one exists");
        return false;
    }
    const size_t total = bytes + PROTO_POOL_BOOKKEEPING;
    if (!pool_make(&s_lora, total)) {
        SLog.printf("[proto_pool] LoRa block FAILED (%u B; PSRAM largest free block %u B)\n",
                    (unsigned)total, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return false;
    }
    const size_t free_b = multi_heap_free_size(s_lora.heap);
    if (free_b < bytes) {
        SLog.printf("[proto_pool] LoRa block: %u B usable of the %u B asked for\n",
                    (unsigned)free_b, (unsigned)bytes);
        heap_caps_free(s_lora.mem);
        s_lora.heap = nullptr;
        s_lora.mem = nullptr;
        s_lora.bytes = 0;
        return false;
    }
    // The block before it, for a reader of the console: a block of the same
    // size at another address shows that something was allocated where the
    // last one lay while no LoRa block existed.
    static void*  last_mem = nullptr;
    static size_t last_total = 0;
    if (last_mem) {
        SLog.printf("[proto_pool] LoRa block %u B @%p (%u B usable; the last one: %u B @%p)\n",
                    (unsigned)total, s_lora.mem, (unsigned)free_b, (unsigned)last_total, last_mem);
    } else {
        SLog.printf("[proto_pool] LoRa block %u B @%p (%u B usable)\n",
                    (unsigned)total, s_lora.mem, (unsigned)free_b);
    }
    last_mem = s_lora.mem;
    last_total = total;
    return true;
}

void proto_lora_block_destroy(void) {
    if (!s_lora.heap) return;
    multi_heap_info_t info = {};
    multi_heap_get_info(s_lora.heap, &info);
    SLog.printf("[proto_pool] LoRa block @%p returned: its heap still held %u B in %u block(s); least free %u B\n",
                s_lora.mem, (unsigned)info.total_allocated_bytes, (unsigned)info.allocated_blocks,
                (unsigned)info.minimum_free_bytes);
    heap_caps_free(s_lora.mem);
    s_lora.heap = nullptr;
    s_lora.mem = nullptr;
    s_lora.bytes = 0;
}

void*  proto_lora_alloc(size_t size) { return pool_alloc(&s_lora, size); }
void   proto_lora_free(void* p)      { pool_free(&s_lora, p); }
size_t proto_lora_free_bytes(void) {
    return s_lora.heap ? multi_heap_free_size(s_lora.heap) : 0;
}
