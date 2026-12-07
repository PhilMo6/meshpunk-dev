// LoRa-protocol module memory pool.
//
// Same rationale and mechanics as the USB dynamic-driver pool (usb_pool.cpp):
// a fixed multi_heap reserved ONCE, very early in setup() — before the mesh
// allocation, the theme fonts, the 1MB Lua gap and the Lua arena — so
// .loraproto.elf segments and the protocol's own state live low in PSRAM and
// never fragment the coalescible region the ELF games need. Holds the
// module's code/data segments plus the protocol's own heap via the host
// API's mem_alloc.

#include "proto_pool.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <multi_heap.h>
#include <LittleFS.h>
#include "../storage/sd_dev.h"

#include "lora_slot.h"          // lora_slot, proto_slot_saved (pool sizing)
#include "../meshpunk_sync.h"   // SLog, sd_spi_take

extern bool sd_mounted;           // main.cpp — the card mounted at boot
extern void sd_spi_release();     // main.cpp

// Sized by what THIS boot will load (the pref precedes us; an idle reserve
// is a real tax on the big-game PSRAM ceiling — the skyloopers lesson):
//   meshcore PACKAGE installed+requested: 768KB — measured need ~645KB
//   (242 protocol elf + ~40 companion elf + 162 PunkMesh + 192 ARCHIVE INDEX
//   (the line item the 512 estimate missed) + tables/queues).
//   anything else: 256KB — the months-proven module size (mtlite ~150KB
//   peak) with room for BLE-protocol elfs.
#define PROTO_POOL_KB_PACKAGE 768
#define PROTO_POOL_KB_DEFAULT 256

static multi_heap_handle_t s_pool     = nullptr;
static void*               s_pool_mem = nullptr;
// The pool's lock: multi_heap takes it around each of its operations once
// multi_heap_set_lock has named it (a heap from multi_heap_register has
// none). Two tasks use the pool at the same time: the slot engine loads
// modules on the Lua task without the mesh lock, and a running protocol
// allocates on the mesh task.
static portMUX_TYPE        s_pool_lock = portMUX_INITIALIZER_UNLOCKED;

void proto_pool_init(void) {
    if (s_pool) return;
    size_t kb = PROTO_POOL_KB_DEFAULT;
    // The LoRa slot is registered and the settings file has given it its
    // saved choice before this runs (setup()).
    if (strcmp(proto_slot_saved(lora_slot()), "meshcore") == 0) {
        // The package may live on either drive (the slot engine looks in the
        // same order: internal first, then the mounted card).
        bool have = LittleFS.exists("/meshpunk/lora_protos/meshcore");
        if (!have && sd_mounted) {
            sd_spi_take();
            have = sd_dev_fs().exists("/meshpunk/lora_protos/meshcore");
            sd_spi_release();
        }
        if (have) kb = PROTO_POOL_KB_PACKAGE;
    }
    s_pool_mem = heap_caps_malloc(kb * 1024,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_pool_mem) {
        SLog.printf("[proto_pool] reserve FAILED (%uKB) — LoRa protocol modules disabled\n",
                    (unsigned)kb);
        return;
    }
    s_pool = multi_heap_register(s_pool_mem, kb * 1024);
    if (s_pool) multi_heap_set_lock(s_pool, &s_pool_lock);
    SLog.printf("[proto_pool] %uKB @%p (low PSRAM) for LoRa protocol modules\n",
                (unsigned)kb, s_pool_mem);
}

void* proto_pool_alloc(size_t size) {
    void* p = s_pool ? multi_heap_malloc(s_pool, size) : nullptr;
    if (!p) {
        // An exhausted pool must NEVER be a silent NULL — a starved protocol
        // allocation surfaces as a mystery crash ticks later (the 5f boot
        // loop: the archive index missing from the pool budget).
        SLog.printf("[proto_pool] ALLOC FAILED size=%u free=%u\n",
                    (unsigned)size, (unsigned)proto_pool_free_bytes());
    }
    return p;
}

void proto_pool_free(void* p) {
    if (s_pool && p) multi_heap_free(s_pool, p);
}

size_t proto_pool_free_bytes(void) {
    return s_pool ? multi_heap_free_size(s_pool) : 0;
}
