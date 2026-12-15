#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Host function export entry: name → address pair
typedef struct {
    const char* name;
    void*       addr;
} elf_symbol_t;

// Sentinel for symbol table arrays
#define ELF_SYMBOL_END { NULL, NULL }

// Opaque handle for a loaded ELF module
typedef struct elf_module elf_module_t;

// Load an ELF shared object from a memory buffer.
// `data`/`size` — raw ELF file contents (caller frees after this returns).
// `exports`     — NULL-terminated array of host symbols the module may call.
// Returns a handle on success, NULL on failure (reason printed to Serial).
elf_module_t* elf_load(const void* data, size_t size,
                       const elf_symbol_t* exports);

// elf_load with a custom SEGMENT allocator (the module handle itself stays
// on the normal heap). Used by the USB driver loader to place driver
// segments in the boot-reserved low-PSRAM pool; games use plain elf_load.
// `seg_free` is remembered and used by elf_unload. NULL fns = default heap.
// `import` (NULL = none): asked for every import that neither `exports` nor
// the module itself defines; it returns the address to link, or NULL, which
// fails the load. `loading` is the module being loaded: its segments are in
// place and its symbol table is readable, so elf_lookup() on it finds the
// symbols it defines; its data is not fully relocated yet, so only data that
// holds no pointers may be read through them. This is how a module that
// depends on another loaded module (a protocol naming one in its exported
// `proto_needs` string) is linked against it.
typedef void* (*elf_alloc_fn)(size_t size, void* ctx);
typedef void  (*elf_free_fn)(void* ptr, void* ctx);
typedef void* (*elf_import_fn)(const char* name, elf_module_t* loading, void* ctx);
elf_module_t* elf_load_ex(const void* data, size_t size,
                          const elf_symbol_t* exports,
                          elf_alloc_fn seg_alloc, elf_free_fn seg_free,
                          void* seg_ctx,
                          elf_import_fn import, void* import_ctx);

// The size in bytes of the block elf_load() allocates for a module's
// segments, computed from the first `size` bytes of its ELF file (`data`,
// 4-byte aligned). 0 when those bytes do not hold an ELF header together
// with the whole program header table it points to, or the table has no
// PT_LOAD entry. On the ESP32-P4 the block is larger than the segments'
// span: the image starts on a cache line boundary inside it and fills whole
// lines (up to two lines less a byte more than the span).
uint32_t elf_image_size(const void* data, size_t size);

// The first `n` bytes of the object a module's dynamic symbol `name` names,
// copied from the module's whole ELF file (`data`, `size`, 4-byte aligned)
// without loading it. The bytes are the file's: an initialised object reads
// as the linker stored it (a pointer inside it is not relocated), a
// zero-initialised one has no bytes in the file. False when the file defines
// no such symbol or does not hold those bytes.
bool elf_image_symbol(const void* data, size_t size, const char* name,
                      void* out, size_t n);

// Allocate a block the way elf_load() allocates the one for a module's
// segments. A segment allocator given to elf_load_ex() can hand such a block
// over; elf_unload() frees it when `seg_free` was NULL.
void* elf_image_alloc(size_t size);

// Call the loaded module's entry point (its main()).
// `argc`/`argv` are forwarded as-is.
// Returns the module's return value.
int elf_run(elf_module_t* mod, int argc, char** argv);

// Look up a symbol exported by the loaded module (e.g. a callback).
// Returns the address, or NULL if not found.
void* elf_lookup(elf_module_t* mod, const char* name);
// Code addresses returned instruction-side (cross-module imports call them).
void* elf_lookup_remapped(elf_module_t* mod, const char* name);
// Run the module's C++ static constructors (.ctors reversed + .init_array).
// Explicit by design — see the definition; protocol module loads call it,
// game modules keep their historical behavior.
void elf_run_ctors(elf_module_t* mod);

// Executable range of the loaded module (instruction-side addresses) — for
// crash attribution of PCs to a resident driver module.
void elf_text_range(elf_module_t* mod, uint32_t* start, uint32_t* end);

// Unload a module: frees all memory allocated during elf_load().
void elf_unload(elf_module_t* mod);

#ifdef __cplusplus
}
#endif
