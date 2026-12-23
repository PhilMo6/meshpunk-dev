// mesh_store.cpp — shared message store. See mesh_store.h for the API and
// locking contract. The bulk of this file is the store machinery lifted
// verbatim from punkmesh.cpp (2026-08-24 bisection); PunkMesh keeps thin
// idx->name wrappers over it.

#include "mesh_store.h"

#include <Arduino.h>
#include <FS.h>
#include <LittleFS.h>
#include <RTClib.h>      // DateTime (routing-store day buckets)
extern "C" {
#include <lua.h>
#include <lualib.h>
}
#include <esp_heap_caps.h>
#include <new>
#include <stdarg.h>

#include "meshpunk_sync.h"   // SLog, sd_spi_take / sd_spi_release, SPI lock, meshpunk_gps_last_fix
#include "usb_manager.h"     // usbdrive_active
#include "notify.h"          // notify_post: the bell notice of a failed write

// Declared here, not through emoji_font.h: that header includes lvgl.h.
extern "C" char * emoji_compose(const char * in);

// Hex codec — byte-identical to the MeshCore Utils versions this code used
// before the lift (uppercase output; lowercase accepted on parse), so records
// written by older firmware read back unchanged.
static const char mstore_hex_chars[] = "0123456789ABCDEF";
static void mstore_to_hex(char* dest, const uint8_t* src, size_t len) {
    while (len > 0) {
        uint8_t b = *src++;
        *dest++ = mstore_hex_chars[b >> 4];
        *dest++ = mstore_hex_chars[b & 0x0F];
        len--;
    }
    *dest = 0;
}
static uint8_t mstore_hex_val(char c) {
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= '0' && c <= '9') return c - '0';
    return 0;
}
static bool mstore_from_hex(uint8_t* dest, int dest_size, const char* src_hex) {
    int len = strlen(src_hex);
    if (len != dest_size * 2) return false;
    uint8_t* dp = dest;
    while (dp - dest < dest_size) {
        char ch = *src_hex++;
        char cl = *src_hex++;
        *dp++ = (mstore_hex_val(ch) << 4) | mstore_hex_val(cl);
    }
    return true;
}

// Normalize UTF-8 smart quotes to ASCII equivalents. See mesh_store.h for
// rationale — montserrat_14 doesn't cover U+2018-U+201D, so leaving them
// in place renders tofu in LVGL labels.
size_t normalize_smart_quotes(const char* in, char* out, size_t outlen) {
    if (outlen == 0) return 0;
    if (!in) { out[0] = '\0'; return 0; }

    size_t w = 0;
    size_t i = 0;
    while (in[i] && w + 1 < outlen) {
        unsigned char c0 = (unsigned char)in[i];
        // Smart quotes are U+2018..U+201D, encoded as 0xE2 0x80 0x98..0x9D.
        if (c0 == 0xE2 && in[i+1] && in[i+2]) {
            unsigned char c1 = (unsigned char)in[i+1];
            unsigned char c2 = (unsigned char)in[i+2];
            if (c1 == 0x80 && (c2 == 0x98 || c2 == 0x99)) {
                out[w++] = '\'';
                i += 3;
                continue;
            }
            if (c1 == 0x80 && (c2 == 0x9C || c2 == 0x9D)) {
                out[w++] = '"';
                i += 3;
                continue;
            }
        }
        out[w++] = in[i++];
    }
    out[w] = '\0';
    return w;
}

namespace mstore {

// ── State ────────────────────────────────────────────────────────────────────
#define MSTORE_UNREAD_CH_SLOTS (MSTORE_MAX_CHANNELS + 4)
#define MSTORE_UNREAD_DM_SLOTS 16
// One retention-sweep path slot: messages_dir() + '/' + a file name of up to
// 255 characters (the FAT long-name limit) + NUL.
#define MSTORE_SWEEP_PATH_MAX 304

// ── SD card wear protection: the write queue's block ─────────────────────────
// One PSRAM block while the setting runs (wear_* in mesh_store.h). The arena
// holds chunks [file index][length, 2 bytes little-endian][record bytes] in
// arrival order, so each file's records keep their order.
#define WB_FILES    16
#define WB_PATH_MAX 96
#define WB_ARENA    12288
enum : uint8_t { WB_MSGLOG = 1, WB_PATHS = 2, WB_ROUTE = 3 };

struct WbFile {
    char     path[WB_PATH_MAX];
    fs::FS*  fs;
    uint32_t first_ms;   // millis() when its oldest waiting record was queued
    uint16_t bytes;      // its waiting record bytes
    uint16_t msgs;       // its waiting message records
    uint8_t  kind;       // WB_MSGLOG / WB_PATHS / WB_ROUTE
    uint8_t  used;
    uint8_t  pad[2];
};
struct WbBlock {
    uint16_t used;       // arena bytes in use
    uint16_t msgs;       // waiting message records, every file
    uint16_t files;      // table entries in use
    uint16_t pad;
    WbFile   file[WB_FILES];
    uint8_t  arena[WB_ARENA];
};
static_assert(sizeof(WbFile) == 112, "WbFile layout");
static_assert(sizeof(WbBlock) == 14088, "WbBlock layout: 8 + 16 x 112 + 12,288 bytes");

struct MStoreState {
    fs::FS*  storage = nullptr;
    String   prefix;
    // Per-protocol namespace: "" = the legacy root (MeshCore keeps its
    // existing files); another protocol id (e.g. "mtlite") folders that
    // protocol's messages/route under <prefix>/<ns>/ so protocols never
    // share or collide on conversation files.
    String   ns;
    int      max_messages = 400;
    uint16_t retain_days = 30;
    volatile bool prune_due = false;
    // Incremental retention sweep cursor (prune_step, Core 0 only). The
    // paths of the sweep in progress sit in fixed slots inside this state:
    // storing one allocates nothing on the heap.
    bool     sweep_active = false;
    int      sweep_idx = 0, sweep_count = 0;
    uint32_t sweep_cutoff = 0;
    char     sweep_files[64][MSTORE_SWEEP_PATH_MAX] = {};
    // Unread counters, name-keyed; a slot is reusable once its count is 0.
    struct Unread { char name[32]; uint16_t count; };
    Unread   unread_ch[MSTORE_UNREAD_CH_SLOTS] = {};
    Unread   unread_dm[MSTORE_UNREAD_DM_SLOTS] = {};
    // SD card wear protection (wear_* in mesh_store.h). The block and its
    // table change under the SD lock; tick() reads wb_files, wb_drain and
    // wb_due_ms without it.
    WbBlock* wb = nullptr;
    bool     wb_requested = false;        // the saved choice, for the first set_storage
    bool     wb_boot_done = false;        // the first set_storage has run
    volatile bool     wb_drain = false;   // MSTORE_WEAR_MSGS reached: write every file
    volatile uint16_t wb_files = 0;       // table entries in use
    volatile uint32_t wb_due_ms = 0;      // millis() when the oldest file is due
    uint32_t wb_flush_ms = 600000;        // the flush time
    uint32_t wb_cost = 0;                 // PSRAM the block takes, measured at boot
    char     wb_notice[96] = {};          // boot allocation failure (bell text)
    bool     write_failing = false;       // the last store write failed
    // A failed write's bell notice, posted by tick() outside the SD lock.
    char     bell[128] = {};
    volatile bool bell_pending = false;
};

// Allocated in PSRAM on first touch (setup's set_storage), keeping the state
// and counters off the internal pool like the PunkMesh members they replace.
// (A String member's characters are a separate heap allocation.)
static MStoreState& SS() {
    static MStoreState* p = nullptr;
    if (!p) {
        void* mem = heap_caps_malloc(sizeof(MStoreState),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!mem) mem = malloc(sizeof(MStoreState));
        p = new (mem) MStoreState();
    }
    return *p;
}

// Recover orphaned .tmp files left by interrupted compaction.
static void recover_tmp_files(fs::FS* storage, const String& dir) {
    if (!storage) return;
    File root = storage->open(dir.c_str());
    if (!root || !root.isDirectory()) return;

    File entry = root.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            if (name.endsWith(".tmp")) {
                String log_path = name.substring(0, name.length() - 4);
                if (storage->exists(log_path.c_str())) {
                    storage->remove(name.c_str());
                    SLog.printf("[STORAGE] Removed stale tmp: %s\n", name.c_str());
                } else {
                    storage->rename(name.c_str(), log_path.c_str());
                    SLog.printf("[STORAGE] Recovered tmp: %s -> %s\n",
                                  name.c_str(), log_path.c_str());
                }
            }
        }
        entry = root.openNextFile();
    }
    root.close();
}

// Sanitize a peer name into something safe for a filename fragment.
// Letters / digits / dash / underscore pass through; anything else → '_'.
// Capped at 32 chars so the filename stays short.
static void sanitize_peer_name(const char* in, char* out, size_t outlen) {
    if (outlen == 0) return;
    size_t n = 0;
    for (size_t i = 0; in && in[i] && n + 1 < outlen; i++) {
        char c = in[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_';
        out[n++] = ok ? c : '_';
    }
    out[n] = '\0';
    if (n == 0) {
        // All-invalid input (e.g. pure emoji); give it a placeholder
        // to avoid empty filenames.
        const char* fb = "peer";
        for (size_t i = 0; i < 4 && i + 1 < outlen; i++) out[i] = fb[i];
        out[4 < outlen ? 4 : outlen - 1] = '\0';
    }
}

// Directory + path helpers. Storage follows SS().prefix so SD installs
// get "/meshpunk/messages/..." and LittleFS gets "/messages/...".
static String messages_dir(const String& prefix) {
    if (SS().ns.length()) return prefix + "/" + SS().ns + "/messages";
    return prefix + "/messages";
}

static String channel_msg_path(const String& prefix, const char* ch_name) {
    char safe[33];
    sanitize_peer_name(ch_name, safe, sizeof(safe));
    return messages_dir(prefix) + "/ch_" + String(safe) + ".log";
}
static String dm_msg_path(const String& prefix, const char* peer) {
    char safe[33];
    sanitize_peer_name(peer, safe, sizeof(safe));
    return messages_dir(prefix) + "/dm_" + String(safe) + ".log";
}

static void ensure_messages_dir(fs::FS* fs, const String& prefix) {
    if (!fs) return;
    // Cache by FS pointer AND resolved dir so the common path (every message
    // append) skips the exists() stat. setStorage() flips the pointer,
    // set_namespace() changes the dir — either re-creates on first use.
    // The dir is a char array, not a String: a String's buffer would be a
    // heap block made at the first stored message, wherever the heap had room
    // then, and kept for good. A dir longer than the array is stored cut
    // short, never matches, and is checked every time.
    static fs::FS* ready_for = nullptr;
    static char    ready_dir[96];
    String dir = messages_dir(prefix);
    if (fs == ready_for && strcmp(dir.c_str(), ready_dir) == 0) return;
    if (!fs->exists(dir.c_str())) fs->mkdir(dir.c_str());
    ready_for = fs;
    strlcpy(ready_dir, dir.c_str(), sizeof(ready_dir));
}

static void fill_stored_msg(StoredMsg& m, int channel_idx, const char* from,
                            const char* peer, const char* text,
                            uint32_t timestamp, float snr, float rssi,
                            uint8_t hops, bool direct, bool is_dm,
                            uint16_t path_len = 0, const uint8_t* path_data = nullptr,
                            const uint8_t* pkt_hash = nullptr,
                            const uint8_t* pub_key = nullptr,
                            uint32_t sender_ts = 0) {
    memset(&m, 0, sizeof(m));
    m.timestamp   = timestamp;   // authoritative (our RX/send clock)
    m.sender_ts   = sender_ts;   // sender's claimed clock — recorded only
    m.snr         = snr;
    m.rssi        = rssi;
    m.channel_idx = (int8_t)channel_idx;
    m.hops        = hops;
    m.flags       = (direct ? 0x01 : 0x00) | (is_dm ? 0x02 : 0x00);
    if (from) strncpy(m.from, from, sizeof(m.from) - 1);
    if (peer) strncpy(m.peer, peer, sizeof(m.peer) - 1);
    if (text) strncpy(m.text, text, sizeof(m.text) - 1);
    m.path_len = path_len;
    if (path_data && path_len) {
        uint8_t byte_len = ((path_len & 63) * ((path_len >> 6) + 1));
        if (byte_len > MSTORE_PATH_MAX) byte_len = MSTORE_PATH_MAX;
        memcpy(m.path, path_data, byte_len);
    }
    if (pkt_hash) {
        memcpy(m.pkt_hash, pkt_hash, MSTORE_HASH_SIZE);
        m.has_hash = true;
    }
    if (pub_key) {
        memcpy(m.sender_pub_key, pub_key, 6);
        m.has_pub_key = true;
    }
    // Stamp our last known GPS location (if any). Omitted entirely when there's
    // no fix, so those records save exactly like before.
    double glat, glon;
    if (meshpunk_gps_last_fix(&glat, &glon)) {
        m.lat = glat;
        m.lon = glon;
        m.has_loc = true;
    }
}

// Push path hashes as a Lua table of hex strings.
void push_path_table(lua_State* L, uint16_t path_len, const uint8_t* path) {
    lua_newtable(L);
    uint8_t hash_size = (path_len >> 6) + 1;
    uint8_t hash_count = path_len & 63;
    char hex[9];  // up to 4-byte hashes (8 hex chars + NUL)
    for (int j = 0; j < hash_count && (j + 1) * hash_size <= MSTORE_PATH_MAX; j++) {
        mstore_to_hex(hex, &path[j * hash_size], hash_size);
        lua_pushstring(L, hex);
        lua_rawseti(L, -2, j + 1);
    }
}

// ── Text-format message persistence ──────────────────────────────
// Each record is a block of key=value lines terminated by "---".
// Unknown keys are ignored on load (forward-compatible).

// Where a stored record's bytes go: straight into an open File, or into a
// memory buffer (the wear-protection queue). The record writers below feed
// both through the same calls, so both get the same bytes.
struct RecSink {
    File*  f    = nullptr;  // non-null: write into this file
    char*  buf  = nullptr;  // else: write here, up to cap bytes
    size_t cap  = 0;
    size_t len  = 0;        // bytes taken so far
    bool   over = false;    // buf too small: the record is incomplete
    bool   err  = false;    // the file took fewer bytes than it was given

    void put(const char* s, size_t n) {
        if (f) {
            size_t w = f->write((const uint8_t*)s, n);
            if (w != n) err = true;
            len += w;
            return;
        }
        if (over) return;
        if (n > cap - len) { over = true; return; }
        memcpy(buf + len, s, n);
        len += n;
    }
    void puts(const char* s) { put(s, strlen(s)); }
    void printf(const char* fmt, ...) {
        va_list ap;
        if (f) {
            // As Print::printf: a 64-byte buffer, a heap one for longer text.
            char small[64];
            va_start(ap, fmt);
            int n = vsnprintf(small, sizeof(small), fmt, ap);
            va_end(ap);
            if (n < 0) { err = true; return; }
            if ((size_t)n < sizeof(small)) { put(small, (size_t)n); return; }
            char* big = (char*)malloc((size_t)n + 1);
            if (!big) { err = true; return; }
            va_start(ap, fmt);
            vsnprintf(big, (size_t)n + 1, fmt, ap);
            va_end(ap);
            put(big, (size_t)n);
            free(big);
            return;
        }
        if (over) return;
        size_t room = cap - len;
        va_start(ap, fmt);
        int n = vsnprintf(buf + len, room, fmt, ap);
        va_end(ap);
        if (n < 0 || (size_t)n >= room) { over = true; return; }
        len += (size_t)n;
    }
};

// Write path hashes as "aa,bb,cc" (no key, no newline). Shared by the path=
// field, the inline rpath= line, and the .paths sidecar.
static void put_path_hex(RecSink& s, uint16_t path_len, const uint8_t* path) {
    uint8_t hash_size = (path_len >> 6) + 1;
    uint8_t hash_count = path_len & 63;
    char hex[9];  // up to 4-byte hashes
    for (int j = 0; j < hash_count && (j + 1) * hash_size <= MSTORE_PATH_MAX; j++) {
        if (j > 0) s.puts(",");
        mstore_to_hex(hex, &path[j * hash_size], hash_size);
        s.puts(hex);
    }
}

// The per-conversation path sidecar beside a message log: ch_X.log -> ch_X.paths.
// Append-only "<hash_hex> <pathhex>;snr;rssi;direct" records, joined back to
// messages by hash on read (see read_msg_text_file). Keeps extra-path
// persistence O(1) instead of rewriting the whole message log per repeat heard.
// "<hash_hex> <word>" lines in the same file say what became of a message we
// sent (fill_outcome).
static String paths_sidecar_for(const String& msg_log_path) {
    if (msg_log_path.endsWith(".log"))
        return msg_log_path.substring(0, msg_log_path.length() - 4) + ".paths";
    return msg_log_path + ".paths";
}

static void put_path_field(RecSink& s, uint16_t path_len, const uint8_t* path) {
    if ((path_len & 63) == 0) return;
    s.puts("path=");
    put_path_hex(s, path_len, path);
    s.puts("\n");
}

static void put_rpath_line(RecSink& s, uint16_t path_len, const uint8_t* path,
                           float snr, float rssi, bool is_direct) {
    s.puts("rpath=");
    put_path_hex(s, path_len, path);
    s.printf(";%.2f;%.2f;%d\n", snr, rssi, is_direct ? 1 : 0);
}

// Buffered line reader: pulls a File in 512-byte blocks instead of one byte at a
// time. Per-byte fs::File::read() carries heavy virtual-call overhead that makes
// scanning a large log take seconds; block reads cut that by ~100x. next() fills
// `out` with the next line (NUL-terminated, trailing CR/LF stripped, chars past
// outsz-1 dropped) and returns its length, or -1 at end of file. The SD lock may
// be released between next() calls (the pending bytes live in RAM); the actual
// file read only happens inside next(), under the caller's lock.
struct BlockLineReader {
    File*   f;
    uint8_t buf[512];
    int     len = 0;   // valid bytes in buf
    int     pos = 0;   // next byte to consume
    explicit BlockLineReader(File* file) : f(file) {}
    int next(char* out, int outsz) {
        int n = 0;
        bool saw = false;
        for (;;) {
            if (pos >= len) {
                len = f->read(buf, sizeof(buf));
                pos = 0;
                if (len <= 0) break;            // EOF (or read error)
            }
            saw = true;
            char c = (char)buf[pos++];
            if (c == '\n') { out[n] = '\0'; return n; }
            if (c == '\r') continue;
            if (n < outsz - 1) out[n++] = c;     // overflow chars dropped
        }
        out[n] = '\0';
        return (saw || n > 0) ? n : -1;          // last line, or -1 at true EOF
    }
};

static int count_text_records(File& f) {
    f.seek(0);
    int count = 0;
    char line[256];
    while (f.available()) {
        int len = 0;
        while (f.available() && len < (int)sizeof(line) - 1) {
            char ch = f.read();
            if (ch == '\n' || ch == '\r') break;
            line[len++] = ch;
        }
        line[len] = '\0';
        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') count++;
    }
    return count;
}

// Per-append safety valve only — days-based retention is handled by the periodic
// age prune (prune_msg_file_by_age via pruneStep). Gated on file SIZE so the common
// path is an O(1) size check (no per-append record-count scan); only a pathologically large
// file (one runaway day) gets rewritten, keeping the newest records.
static const size_t MSG_FILE_SAFETY_BYTES = 768 * 1024;  // ~3000 msgs before it acts
static const int    MSG_FILE_SAFETY_KEEP  = 2000;
static void trim_msg_text_file(fs::FS* storage, const String& path, int cap) {
    (void)cap;  // retention is by days now; this is just a size-gated backstop
    if (!storage) return;
    File f = storage->open(path.c_str(), "r");
    if (!f) return;
    if ((size_t)f.size() < MSG_FILE_SAFETY_BYTES) { f.close(); return; }
    int count = count_text_records(f);
    int keep = MSG_FILE_SAFETY_KEEP;
    int max_count = keep + 100;
    if (count <= max_count) { f.close(); return; }
    int skip = count - keep;
    f.seek(0);
    char line[256];
    int skipped = 0;
    while (f.available() && skipped < skip) {
        int len = 0;
        while (f.available() && len < (int)sizeof(line) - 1) {
            char ch = f.read();
            if (ch == '\n' || ch == '\r') break;
            line[len++] = ch;
        }
        line[len] = '\0';
        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') skipped++;
    }

    size_t keep_start = f.position();
    size_t remaining = f.size() - keep_start;
    uint8_t* buf = (uint8_t*)malloc(remaining);
    if (!buf) { f.close(); return; }
    size_t got = f.read(buf, remaining);
    f.close();

    String tmp = path + ".tmp";
    File wf = storage->open(tmp.c_str(), "w", true);
    if (wf) {
        wf.write(buf, got);
        wf.close();
        storage->remove(path.c_str());
        if (!storage->rename(tmp.c_str(), path.c_str())) {
            SLog.printf("[STORAGE] rename failed: %s -> %s\n",
                          tmp.c_str(), path.c_str());
        }
    }
    free(buf);
}

// One message's text record: key=value lines, "---" last. The longest one
// the fields allow is 1,571 bytes (every float at its largest printed width),
// so a record always fits an empty queue arena.
static void put_msg_record(RecSink& s, const StoredMsg& m) {
    s.printf("ts=%u\n", m.timestamp);          // authoritative (our RX/send clock)
    if (m.sender_ts) s.printf("sender_ts=%u\n", m.sender_ts);  // sender's claimed clock
    s.printf("from=%s\n", m.from);
    if (m.peer[0]) s.printf("peer=%s\n", m.peer);
    s.printf("text=%s\n", m.text);
    s.printf("ch=%d\n", (int)m.channel_idx);
    s.printf("hops=%d\n", (int)m.hops);
    s.printf("snr=%.2f\n", m.snr);
    s.printf("rssi=%.2f\n", m.rssi);
    s.printf("direct=%d\n", (m.flags & 0x01) ? 1 : 0);
    s.printf("dm=%d\n", (m.flags & 0x02) ? 1 : 0);
    put_path_field(s, m.path_len, m.path);
    if (m.has_hash) {
        char hash_hex[MSTORE_HASH_SIZE * 2 + 1];
        mstore_to_hex(hash_hex, m.pkt_hash, MSTORE_HASH_SIZE);
        s.printf("hash=%s\n", hash_hex);
        put_rpath_line(s, m.path_len, m.path, m.snr, m.rssi,
                       (m.flags & 0x01) != 0);
    }
    if (m.has_pub_key) {
        char pk_hex[13];
        mstore_to_hex(pk_hex, m.sender_pub_key, 6);
        s.printf("pubkey=%s\n", pk_hex);
    }
    if (m.has_loc) {
        s.printf("lat=%.6f\n", m.lat);
        s.printf("lon=%.6f\n", m.lon);
    }
    s.puts("---\n");
}

static void fill_msg(RecSink& s, const void* ctx) {
    put_msg_record(s, *(const StoredMsg*)ctx);
}

// Pushes the File's buffered bytes to the card, compares the size the card
// then reports with `expect`, and closes the file. Arduino's write() only
// fills the stdio buffer and close() reports nothing, so this is where a
// write the card refused shows. flush() syncs the file; the close after it
// writes nothing more.
static bool file_finish(File& f, size_t expect) {
    f.flush();
    bool ok = ((size_t)f.size() == expect);
    f.close();
    return ok;
}

// Logs a failed store write; the first failure after a good write also
// queues a bell notice, which tick() posts (the writers hold the SD lock,
// and notify_post takes the sound mutex). `what` = the file, `bytes` = what
// was not saved (0 = the file did not open, before the record was formatted).
static void store_write_result(bool ok, const String& what, size_t bytes) {
    if (ok) { SS().write_failing = false; return; }
    if (bytes) SLog.printf("[STORE] FAIL: write to %s, %u bytes not saved\n",
                           what.c_str(), (unsigned)bytes);
    else       SLog.printf("[STORE] FAIL: cannot open %s, record not saved\n", what.c_str());
    if (SS().write_failing) return;
    SS().write_failing = true;
    int slash = what.lastIndexOf('/');
    snprintf(SS().bell, sizeof(SS().bell), "SD card write failed: %s not saved",
             what.c_str() + (slash >= 0 ? slash + 1 : 0));
    SS().bell_pending = true;
}

// The wear-protection queue (defined with the routing store below).
typedef void (*WbFill)(RecSink& s, const void* ctx);
static bool wb_put(fs::FS* fs, const String& path, uint8_t kind, bool is_msg,
                   WbFill fill, const void* ctx);

static void append_msg_text(fs::FS* storage, const String& prefix,
                            const String& fpath, const StoredMsg& m, int cap) {
    if (!storage) return;
    bool is_sd = (storage != &LittleFS);
    if (is_sd) sd_spi_take();
    if (!wb_put(storage, fpath, WB_MSGLOG, true, fill_msg, &m)) {
        ensure_messages_dir(storage, prefix);
        // open("a", true) creates on demand — no separate exists() probe.
        size_t size0 = 0, n = 0;
        bool ok = false;
        File f = storage->open(fpath.c_str(), "a", true);
        if (f) {
            size0 = f.size();
            RecSink s;
            s.f = &f;
            put_msg_record(s, m);
            n = s.len;
            ok = file_finish(f, size0 + n) && !s.err;
        }
        store_write_result(ok, fpath, n);
        // Size-gated backstop. Retention by days is handled separately (pruneStep).
        if (ok && size0 + n >= MSG_FILE_SAFETY_BYTES) trim_msg_text_file(storage, fpath, cap);
    }
    if (is_sd) sd_spi_release();
}

// ── Per-message extra-path sidecar (append-only) ────────────────────────────
// When a stored message is heard again via a NEW route, record that path here.
// One append is O(1); the old approach rewrote the whole message log per repeat,
// churning large PSRAM blocks and fragmenting the heap. Joined to messages by
// hash on read (read_msg_text_file). What became of a message we sent is a line
// in the same file.
static const size_t PATHS_FILE_SAFETY_BYTES = 256 * 1024;  // sidecar size backstop

// Keep only the most-recent tail of an oversized sidecar. Streamed in fixed
// chunks (no whole-file buffer). Caller holds the SD lock.
static void trim_paths_sidecar(fs::FS* storage, const String& spath) {
    File f = storage->open(spath.c_str(), "r");
    if (!f) return;
    size_t sz = f.size();
    if (sz < PATHS_FILE_SAFETY_BYTES) { f.close(); return; }
    f.seek(sz - PATHS_FILE_SAFETY_BYTES / 2);            // drop the oldest half
    while (f.available()) { if (f.read() == '\n') break; }  // align to a record start
    String tmp = spath + ".tmp";
    File wf = storage->open(tmp.c_str(), "w", true);
    if (!wf) { f.close(); return; }
    uint8_t chunk[512];
    while (f.available()) {
        int n = f.read(chunk, sizeof(chunk));
        if (n <= 0) break;
        wf.write(chunk, n);
    }
    wf.close();
    f.close();
    storage->remove(spath.c_str());
    if (!storage->rename(tmp.c_str(), spath.c_str()))
        SLog.printf("[STORAGE] paths sidecar trim rename failed: %s\n", spath.c_str());
}

// The start of every .paths line: the message's hash in hex and a space.
static void put_line_hash(RecSink& s, const uint8_t* hash) {
    char hash_hex[MSTORE_HASH_SIZE * 2 + 1];
    mstore_to_hex(hash_hex, hash, MSTORE_HASH_SIZE);
    s.puts(hash_hex);
    s.puts(" ");
}

// A route line, one repeat heard: "<hash_hex> <pathhex>;snr;rssi;direct".
struct PathRec { const uint8_t* hash; const ObservedPath* op; };

static void fill_path(RecSink& s, const void* ctx) {
    const PathRec* p = (const PathRec*)ctx;
    put_line_hash(s, p->hash);
    put_path_hex(s, p->op->path_len, p->op->path);
    s.printf(";%.2f;%.2f;%d\n", p->op->snr, p->op->rssi, p->op->is_direct ? 1 : 0);
}

// An outcome line, what became of a message we sent: "<hash_hex> <word>". It
// has no ';', so the route readers pass over it. A message can get several;
// the last one counts.
struct OutcomeRec { const uint8_t* hash; const char* word; };

static bool outcome_ok(const char* w) {
    size_t n = 0;
    for (; w[n]; n++)
        if (!((w[n] >= 'a' && w[n] <= 'z') || w[n] == '_')) return false;
    return n >= 1 && n <= MSTORE_OUTCOME_MAX;
}

static void fill_outcome(RecSink& s, const void* ctx) {
    const OutcomeRec* r = (const OutcomeRec*)ctx;
    put_line_hash(s, r->hash);
    s.puts(r->word);
    s.puts("\n");
}

// Append one line to the conversation's .paths sidecar. Self-locks the SD bus.
static void append_paths_line(fs::FS* storage, const String& msg_log_path,
                              WbFill fill, const void* ctx) {
    if (!storage) return;
    bool is_sd = (storage != &LittleFS);
    if (is_sd) sd_spi_take();
    String spath = paths_sidecar_for(msg_log_path);
    if (!wb_put(storage, spath, WB_PATHS, false, fill, ctx)) {
        size_t size0 = 0, n = 0;
        bool ok = false;
        File f = storage->open(spath.c_str(), "a", true);
        if (f) {
            size0 = f.size();
            RecSink s;
            s.f = &f;
            fill(s, ctx);
            n = s.len;
            ok = file_finish(f, size0 + n) && !s.err;
        }
        store_write_result(ok, spath, n);
        if (ok && size0 + n >= PATHS_FILE_SAFETY_BYTES) trim_paths_sidecar(storage, spath);
    }
    if (is_sd) sd_spi_release();
}

// ── Routing store (daily, sender-indexed) ───────────────────────────────────
// A compact, denormalized projection of channel traffic for meshprint/replay:
// one tiny binary record per channel message — { from, ts, lat, lon, path } — in
// a per-day log, with a per-day {sender,offset} index for fast sender lookup. No
// message text or channel; DMs excluded. Daily files make retention a file
// delete (no rewrite) and give a free time index. On-device little-endian.
//   <prefix>/route/YYYY-MM-DD.log : u16 reclen | u8 from_len | from |
//                                   u32 ts | i32 lat_e6 | i32 lon_e6 |
//                                   u16 path_len | u8 path_nbytes | path
//   <prefix>/route/YYYY-MM-DD.idx : u8 from_len | from | u32 offset
static String route_dir(const String& prefix) {
    if (SS().ns.length()) return prefix + "/" + SS().ns + "/route";
    return prefix + "/route";
}

static void route_date_str(uint32_t ts, char* out /* >= 11 bytes */) {
    // RTClib's DateTime(uint32_t) subtracts SECONDS_FROM_1970_TO_2000, so any ts
    // below that offset underflows into the far future (~2106). Bucket those under
    // a sentinel that sorts before every real date instead of misdating them.
    if (ts < 946684800u) { strcpy(out, "0000-00-00"); return; }  // SECONDS_FROM_1970_TO_2000
    DateTime dt = DateTime(ts);
    snprintf(out, 11, "%04d-%02d-%02d", dt.year(), dt.month(), dt.day());
}

// Delete route .log/.idx whose date is older than retain_days. Lexicographic
// compare works since YYYY-MM-DD sorts chronologically. 0 = keep all. Caller
// holds the SD lock; runs once per day (first record of a new day file).
static void prune_routing_logs(fs::FS* storage, const String& prefix, uint32_t cutoff_ts) {
    if (!storage || cutoff_ts == 0) return;
    char cutoff[11];
    route_date_str(cutoff_ts, cutoff);

    String dir = route_dir(prefix);
    File root = storage->open(dir.c_str());
    if (!root || !root.isDirectory()) { if (root) root.close(); return; }

    // Collect victims first; deleting during openNextFile iteration is unsafe.
    String victims[64];
    int nv = 0;
    File entry = root.openNextFile();
    while (entry && nv < 64) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            int slash = name.lastIndexOf('/');
            String base = (slash >= 0) ? name.substring(slash + 1) : name;
            if ((base.endsWith(".log") || base.endsWith(".idx")) && base.length() >= 10
                && base.substring(0, 10) < String(cutoff)) {
                victims[nv++] = dir + "/" + base;
            }
        }
        entry = root.openNextFile();
    }
    root.close();
    for (int i = 0; i < nv; i++) {
        storage->remove(victims[i].c_str());
        SLog.printf("[ROUTE] pruned %s\n", victims[i].c_str());
    }
}

// Age-prune one text-message log: rewrite it keeping only records with ts >=
// cutoff. Records ("ts=..\n..\n---\n") are append/oldest-first, so the scan
// finds the first keeper's byte offset and the tail is copied out.
//
// Both phases run in 512-byte chunks. A per-byte File::read()/available()
// pair costs a full stdio/VFS round trip per byte — slow enough that scanning
// the old prefix of a design-normal file (MSG_FILE_SAFETY_BYTES allows 768KB)
// from the Core-0 loop starves IDLE0 past the 5s task watchdog and reboots
// the device; with the sweep restarting on the same file each boot, that is
// a boot loop (hw-observed, ~360KB prefix).
//
// Every read is checked: a short or failed read at either phase leaves the
// file untouched on disk — a partial tail must never be renamed over good
// data. delay(1) every 128KB keeps IDLE0 fed even on a slow card. Caller
// holds MESH_LOCK and the SD lock, so the file cannot grow mid-rewrite.
// .tmp + rename keeps it crash-safe like the count trim.
static void prune_msg_file_by_age(fs::FS* storage, const String& path, uint32_t cutoff_ts) {
    if (!storage || cutoff_ts == 0) return;
    File f = storage->open(path.c_str(), "r");
    if (!f) return;
    const long fsize = (long)f.size();

    long keep_start = -1;
    long rec_start = 0;
    uint32_t cur_ts = 0;
    char line[256];
    int  llen = 0;
    uint8_t buf[512];
    long consumed = 0;         // bytes handed to the parser so far
    long since_yield = 0;
    bool read_err = false;

    while (consumed < fsize && keep_start < 0) {
        int n = f.read(buf, sizeof(buf));
        if (n <= 0) { read_err = true; break; }
        for (int i = 0; i < n && keep_start < 0; i++) {
            char ch = (char)buf[i];
            bool eol = (ch == '\n' || ch == '\r');
            if (!eol && llen < (int)sizeof(line) - 1) line[llen++] = ch;
            // A line ends at its terminator or at the buffer cap; the rest of
            // an over-long line parses as its own line, as it always has.
            if (eol || llen >= (int)sizeof(line) - 1) {
                line[llen] = '\0';
                if (llen == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') {
                    if (cur_ts >= cutoff_ts) {
                        keep_start = rec_start;
                    } else {
                        rec_start = consumed + i + 1;  // next record starts after '\n'
                        cur_ts = 0;
                    }
                } else if (strncmp(line, "ts=", 3) == 0) {
                    cur_ts = strtoul(line + 3, nullptr, 10);
                }
                llen = 0;
            }
        }
        consumed += n;
        since_yield += n;
        if (since_yield >= 128 * 1024) { since_yield = 0; delay(1); }
    }
    if (read_err) {
        f.close();
        SLog.printf("[PRUNE] scan read failed at %ld/%ld - leaving %s untouched\n",
                    consumed, fsize, path.c_str());
        return;
    }
    if (keep_start < 0) keep_start = fsize;      // every record older than cutoff
    if (keep_start == 0) { f.close(); return; }  // nothing to drop

    if (!f.seek(keep_start)) {
        f.close();
        SLog.printf("[PRUNE] seek failed - leaving %s untouched\n", path.c_str());
        return;
    }
    String tmp = path + ".tmp";
    File wf = storage->open(tmp.c_str(), "w", true);
    if (!wf) { f.close(); return; }
    const long expect = fsize - keep_start;
    long copied = 0;
    since_yield = 0;
    while (copied < expect) {
        int n = f.read(buf, sizeof(buf));
        if (n <= 0) break;
        if ((long)wf.write(buf, n) != (long)n) break;   // write error / card full
        copied += n;
        since_yield += n;
        if (since_yield >= 128 * 1024) { since_yield = 0; delay(1); }
    }
    wf.close();
    f.close();
    if (copied != expect) {
        storage->remove(tmp.c_str());
        SLog.printf("[PRUNE] tail copy short (%ld/%ld) - leaving %s untouched\n",
                    copied, expect, path.c_str());
        return;
    }
    storage->remove(path.c_str());
    if (!storage->rename(tmp.c_str(), path.c_str()))
        SLog.printf("[STORAGE] age-prune rename failed: %s\n", path.c_str());
}

// Collect channel/DM text-log paths into `out` (up to `max`); returns the count.
// Caller holds the SD lock. Used by the incremental retention sweep (pruneStep),
// which then rewrites each file under its OWN lock so the bus is freed between
// files (never held for the whole multi-file sweep). A path that does not fit
// a slot is logged and left out of the sweep.
static int collect_message_logs(fs::FS* storage, const String& prefix,
                                char (*out)[MSTORE_SWEEP_PATH_MAX], int max) {
    int nf = 0;
    String dir = messages_dir(prefix);
    File root = storage->open(dir.c_str());
    if (!root || !root.isDirectory()) { if (root) root.close(); return 0; }
    File e = root.openNextFile();
    while (e && nf < max) {
        if (!e.isDirectory()) {
            String name = e.name();
            int slash = name.lastIndexOf('/');
            String base = (slash >= 0) ? name.substring(slash + 1) : name;
            if (base.endsWith(".log") && (base.startsWith("ch_") || base.startsWith("dm_"))) {
                int n = snprintf(out[nf], MSTORE_SWEEP_PATH_MAX, "%s/%s",
                                 dir.c_str(), base.c_str());
                if (n > 0 && n < MSTORE_SWEEP_PATH_MAX) {
                    nf++;
                } else {
                    SLog.printf("[STORAGE] retention sweep: path too long, not swept: %s/%s\n",
                                dir.c_str(), base.c_str());
                }
            }
        }
        e = root.openNextFile();
    }
    root.close();
    return nf;
}

#define ROUTE_REC_MAX (2 + 1 + 31 + 4 + 4 + 4 + 2 + 1 + MSTORE_PATH_MAX)
#define ROUTE_IDX_MAX (1 + 31 + 4)

// The routing record of `m` (layout above, on-device little-endian) into
// `buf`; returns its length, 0 when m has no valid clock or no sender.
static int build_route_record(const StoredMsg& m, uint8_t* buf /* ROUTE_REC_MAX */) {
    if (m.timestamp < 86400) return 0;   // no valid clock / bad ts — would misbucket
    if (m.from[0] == '\0') return 0;
    uint8_t from_len = strlen(m.from);
    if (from_len > 31) from_len = 31;
    uint8_t path_nbytes = (uint8_t)((m.path_len & 63) * ((m.path_len >> 6) + 1));
    if (path_nbytes > MSTORE_PATH_MAX) path_nbytes = MSTORE_PATH_MAX;
    int32_t lat_e6 = m.has_loc ? (int32_t)(m.lat * 1000000.0 + (m.lat >= 0 ? 0.5 : -0.5)) : 0;
    int32_t lon_e6 = m.has_loc ? (int32_t)(m.lon * 1000000.0 + (m.lon >= 0 ? 0.5 : -0.5)) : 0;
    uint16_t body = (uint16_t)(1 + from_len + 4 + 4 + 4 + 2 + 1 + path_nbytes);

    int q = 0;
    memcpy(buf + q, &body, 2);            q += 2;
    buf[q++] = from_len;
    memcpy(buf + q, m.from, from_len);    q += from_len;
    memcpy(buf + q, &m.timestamp, 4);     q += 4;
    memcpy(buf + q, &lat_e6, 4);          q += 4;
    memcpy(buf + q, &lon_e6, 4);          q += 4;
    memcpy(buf + q, &m.path_len, 2);      q += 2;
    buf[q++] = path_nbytes;
    if (path_nbytes) { memcpy(buf + q, m.path, path_nbytes); q += path_nbytes; }
    return q;
}

// The .idx record {from_len, from, offset} of the routing record `rec`
// stored at byte `offset` of its day log; returns its length.
static int build_route_idx(const uint8_t* rec, uint32_t offset,
                           uint8_t* out /* ROUTE_IDX_MAX */) {
    uint8_t from_len = rec[2];
    if (from_len > 31) from_len = 31;
    int ip = 0;
    out[ip++] = from_len;
    memcpy(out + ip, rec + 3, from_len);  ip += from_len;
    memcpy(out + ip, &offset, 4);         ip += 4;
    return ip;
}

// Lock-free core: append one built routing record and its .idx record to the
// day files of `logpath`. CALLER HOLDS the SD lock. Returns true if this was
// the first record of a new day file. The .idx record is written only when
// the .log write succeeded.
static bool route_write_record(fs::FS* storage, const String& logpath,
                               const uint8_t* rec, int len) {
    String dir = logpath.substring(0, logpath.lastIndexOf('/'));
    String idxpath = logpath.substring(0, logpath.length() - 4) + ".idx";
    if (!storage->exists(dir.c_str())) storage->mkdir(dir.c_str());
    bool new_day = !storage->exists(logpath.c_str());

    uint32_t offset = 0;
    bool ok = false;
    File lf = storage->open(logpath.c_str(), "a", true);
    if (lf) {
        offset = lf.size();   // append position = start of this record
        size_t w = lf.write(rec, len);
        ok = file_finish(lf, offset + len) && w == (size_t)len;
    }
    store_write_result(ok, logpath, len);
    if (!ok) return new_day;

    uint8_t ibuf[ROUTE_IDX_MAX];
    int ip = build_route_idx(rec, offset, ibuf);
    bool iok = false;
    File xf = storage->open(idxpath.c_str(), "a", true);
    if (xf) {
        size_t x0 = xf.size();
        size_t w = xf.write(ibuf, ip);
        iok = file_finish(xf, x0 + ip) && w == (size_t)ip;
    }
    store_write_result(iok, idxpath, ip);
    return new_day;
}

struct RouteRec { const uint8_t* rec; int len; };

static void fill_route(RecSink& s, const void* ctx) {
    const RouteRec* r = (const RouteRec*)ctx;
    s.put((const char*)r->rec, (size_t)r->len);
}

// Locking wrapper for the live append path. new_day → caller flags a deferred
// retention sweep (run off this locked path on the device clock). See pruneStep.
// A queued record decides new_day when its file is written (wb_write_file).
static bool append_routing_record(fs::FS* storage, const String& prefix,
                                  const StoredMsg& m) {
    if (!storage) return false;
    uint8_t rec[ROUTE_REC_MAX];
    int len = build_route_record(m, rec);
    if (len == 0) return false;
    char datestr[11];
    route_date_str(m.timestamp, datestr);
    String logpath = route_dir(prefix) + "/" + datestr + ".log";

    bool is_sd = (storage != &LittleFS);
    if (is_sd) sd_spi_take();
    bool new_day = false;
    RouteRec rr = { rec, len };
    if (!wb_put(storage, logpath, WB_ROUTE, false, fill_route, &rr))
        new_day = route_write_record(storage, logpath, rec, len);
    if (is_sd) sd_spi_release();
    return new_day;
}

// ── SD card wear protection: the write queue ────────────────────────────────
// The block, its table and its arena change only under the SD lock
// (sd_spi_take). The block exists only on the SD backend.

static inline uint16_t wb_chunk_len(const uint8_t* c) {
    return (uint16_t)(c[1] | (c[2] << 8));
}

// For tick()'s unlocked checks: entries in use, and when the oldest is due.
static void wb_publish(WbBlock* b) {
    uint32_t now = millis();
    uint32_t left_min = SS().wb_flush_ms;
    for (int i = 0; i < WB_FILES; i++) {
        const WbFile& e = b->file[i];
        if (!e.used) continue;
        uint32_t age = now - e.first_ms;
        uint32_t left = (age >= SS().wb_flush_ms) ? 0 : SS().wb_flush_ms - age;
        if (left < left_min) left_min = left;
    }
    SS().wb_due_ms = now + left_min;
    SS().wb_files = b->files;
}

// The entry for (fs, path), created when absent; -1 when every entry is in use.
static int wb_entry(WbBlock* b, fs::FS* fs, const String& path, uint8_t kind) {
    int free_i = -1;
    for (int i = 0; i < WB_FILES; i++) {
        const WbFile& e = b->file[i];
        if (e.used) {
            if (e.fs == fs && path.equals(e.path)) return i;
        } else if (free_i < 0) {
            free_i = i;
        }
    }
    if (free_i < 0) return -1;
    WbFile& e = b->file[free_i];
    memset(&e, 0, sizeof(e));
    memcpy(e.path, path.c_str(), path.length() + 1);
    e.fs = fs;
    e.kind = kind;
    e.used = 1;
    e.first_ms = millis();
    b->files++;
    return free_i;
}

// The entry holding the most waiting bytes; -1 when no entry is in use.
static int wb_largest(const WbBlock* b) {
    int best = -1;
    for (int i = 0; i < WB_FILES; i++) {
        if (!b->file[i].used) continue;
        if (best < 0 || b->file[i].bytes > b->file[best].bytes) best = i;
    }
    return best;
}

// Removes entry fi and its chunks; the other chunks keep their order.
static void wb_drop(WbBlock* b, int fi) {
    uint16_t rd = 0, wr = 0;
    while (rd < b->used) {
        uint16_t sz = 3 + wb_chunk_len(b->arena + rd);
        if (b->arena[rd] != fi) {
            if (wr != rd) memmove(b->arena + wr, b->arena + rd, sz);
            wr += sz;
        }
        rd += sz;
    }
    b->used = wr;
    b->msgs -= b->file[fi].msgs;
    memset(&b->file[fi], 0, sizeof(WbFile));
    b->files--;
    if (b->files == 0) SS().wb_drain = false;
    wb_publish(b);
}

// Writes entry fi's waiting records to its file (one open, one sync), then
// drops them from the queue, written or not. A route log's .idx records are
// made from its records here. The 768 KB / 256 KB size backstops run only
// when `backstops` is set.
static void wb_write_file(WbBlock* b, int fi, bool backstops) {
    const WbFile& e = b->file[fi];
    fs::FS* fs = e.fs;
    const String path(e.path);
    const uint8_t kind = e.kind;
    const size_t waiting = e.bytes;

    if (kind == WB_ROUTE) {
        String dir = path.substring(0, path.lastIndexOf('/'));
        if (!fs->exists(dir.c_str())) fs->mkdir(dir.c_str());
        if (!fs->exists(path.c_str())) SS().prune_due = true;   // first record of a new day file
    } else {
        ensure_messages_dir(fs, SS().prefix);
    }

    size_t size0 = 0, done = 0;
    int recs = 0;
    bool ok = false;
    File f = fs->open(path.c_str(), "a", true);
    if (f) {
        size0 = f.size();
        bool wrote_all = true;
        for (uint16_t p = 0; p < b->used; p += 3 + wb_chunk_len(b->arena + p)) {
            const uint8_t* c = b->arena + p;
            if (c[0] != fi) continue;
            uint16_t n = wb_chunk_len(c);
            if (f.write(c + 3, n) != n) wrote_all = false;
            done += n;
            recs++;
        }
        ok = file_finish(f, size0 + done) && wrote_all;
    }
    store_write_result(ok, path, waiting);

    if (ok && kind == WB_ROUTE) {
        String idx = path.substring(0, path.length() - 4) + ".idx";
        size_t x0 = 0, idone = 0;
        bool iok = false;
        File xf = fs->open(idx.c_str(), "a", true);
        if (xf) {
            x0 = xf.size();
            bool wrote_all = true;
            uint32_t off = (uint32_t)size0;
            for (uint16_t p = 0; p < b->used; p += 3 + wb_chunk_len(b->arena + p)) {
                const uint8_t* c = b->arena + p;
                if (c[0] != fi) continue;
                uint8_t ib[ROUTE_IDX_MAX];
                int il = build_route_idx(c + 3, off, ib);
                if (xf.write(ib, il) != (size_t)il) wrote_all = false;
                idone += il;
                off += wb_chunk_len(c);
            }
            iok = file_finish(xf, x0 + idone) && wrote_all;
        }
        store_write_result(iok, idx, idone);
    }

    if (ok) {
        SLog.printf("[STORE] saved %d record%s, %u B: %s\n", recs, recs == 1 ? "" : "s",
                    (unsigned)done, path.c_str());
        if (backstops) {
            if (kind == WB_MSGLOG && size0 + done >= MSG_FILE_SAFETY_BYTES)
                trim_msg_text_file(fs, path, SS().max_messages);
            else if (kind == WB_PATHS && size0 + done >= PATHS_FILE_SAFETY_BYTES)
                trim_paths_sidecar(fs, path);
        }
    }
    wb_drop(b, fi);
}

// Queues one record for `path`. Returns false when the queue does not run,
// and the caller writes the record now. Caller holds the SD lock. When the
// record does not fit, or every entry is in use, the file holding the most
// bytes is written first, here.
static bool wb_put(fs::FS* fs, const String& path, uint8_t kind, bool is_msg,
                   WbFill fill, const void* ctx) {
    WbBlock* b = SS().wb;
    if (!b || fs == &LittleFS) return false;
    if (path.length() >= WB_PATH_MAX) {
        SLog.printf("[STORE] FAIL: path longer than the write queue holds, written now: %s\n",
                    path.c_str());
        return false;
    }
    for (;;) {
        int fi = wb_entry(b, fs, path, kind);
        if (fi >= 0) {
            WbFile& e = b->file[fi];
            size_t room = WB_ARENA - b->used;
            if (room > 3) {
                RecSink s;
                s.buf = (char*)(b->arena + b->used + 3);
                s.cap = room - 3;
                fill(s, ctx);
                if (!s.over) {
                    uint8_t* c = b->arena + b->used;
                    c[0] = (uint8_t)fi;
                    c[1] = (uint8_t)(s.len & 0xFF);
                    c[2] = (uint8_t)(s.len >> 8);
                    b->used += 3 + s.len;
                    if (e.bytes == 0) e.first_ms = millis();
                    e.bytes += s.len;
                    if (is_msg) {
                        e.msgs++;
                        b->msgs++;
                        if (b->msgs >= MSTORE_WEAR_MSGS) SS().wb_drain = true;
                    }
                    wb_publish(b);
                    return true;
                }
            }
            if (e.bytes == 0) {   // the entry was made for this record
                memset(&e, 0, sizeof(WbFile));
                b->files--;
            }
        }
        int big = wb_largest(b);
        if (big < 0) {
            // Only an empty arena is left, and every record fits that
            // (put_msg_record: at most 1,571 bytes of WB_ARENA).
            SLog.printf("[STORE] FAIL: record does not fit the empty write queue, written now: %s\n",
                        path.c_str());
            wb_publish(b);
            return false;
        }
        wb_write_file(b, big, true);
    }
}

// Writes the waiting records of `path`, for a reader that is about to read
// it. No backstops. Takes the SD lock.
static void wb_flush_path(fs::FS* fs, const String& path) {
    if (!SS().wb || usbdrive_active()) return;
    sd_spi_take();
    WbBlock* b = SS().wb;
    if (b) {
        for (int i = 0; i < WB_FILES; i++) {
            const WbFile& e = b->file[i];
            if (e.used && e.fs == fs && path.equals(e.path)) {
                wb_write_file(b, i, false);
                break;
            }
        }
    }
    sd_spi_release();
}

// Writes every waiting file of one kind (readers that list or scan a whole
// folder). No backstops. Takes the SD lock.
static void wb_flush_kind(uint8_t kind) {
    if (!SS().wb || usbdrive_active()) return;
    sd_spi_take();
    WbBlock* b = SS().wb;
    if (b) {
        for (int i = 0; i < WB_FILES; i++)
            if (b->file[i].used && b->file[i].kind == kind) wb_write_file(b, i, false);
    }
    sd_spi_release();
}

// The first set_storage (boot) measures what the block costs the PSRAM heap:
// the heap's free count before and after allocating it, so the heap's own
// bytes for the block (heap poisoning, block header) are included. It keeps
// the block when the saved choice is on and the store is on the SD card, and
// frees it at once otherwise, so the cost is known before the setting is on.
// setup() makes this call before it starts the mesh and GPS tasks, BLE, WiFi,
// sound and the Lua session.
static void wb_boot_alloc(fs::FS* fs) {
    if (SS().wb_boot_done) return;
    SS().wb_boot_done = true;
    bool keep = SS().wb_requested && fs != &LittleFS;
    if (SS().wb_requested && !keep)
        SLog.println("[STORE] SD wear protection: the store is on the internal drive, not started");
    size_t free_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    WbBlock* b = (WbBlock*)heap_caps_malloc(sizeof(WbBlock), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) {
        if (keep) {
            snprintf(SS().wb_notice, sizeof(SS().wb_notice),
                     "SD wear protection is not running: no memory for its %u-byte block",
                     (unsigned)sizeof(WbBlock));
            SLog.printf("[STORE] FAIL: %s\n", SS().wb_notice);
        } else {
            SLog.printf("[STORE] FAIL: no PSRAM for the %u-byte SD wear protection block; its cost is not measured\n",
                        (unsigned)sizeof(WbBlock));
        }
        return;
    }
    SS().wb_cost = (uint32_t)(free_before - heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (!keep) {
        heap_caps_free(b);
        SLog.printf("[STORE] SD wear protection off; on, it takes %u bytes of PSRAM\n",
                    (unsigned)SS().wb_cost);
        return;
    }
    memset(b, 0, sizeof(*b));
    SS().wb = b;
    SLog.printf("[STORE] SD wear protection on: %u bytes of PSRAM (a %u-byte block) at %p; a file is written at %d waiting messages or after %lu s\n",
                (unsigned)SS().wb_cost, (unsigned)sizeof(WbBlock), (void*)b, MSTORE_WEAR_MSGS,
                (unsigned long)(SS().wb_flush_ms / 1000));
}

static uint32_t wear_clamp_ms(uint32_t secs) {
    if (secs < 60) secs = 60;
    if (secs > 3600) secs = 3600;
    return secs * 1000;
}

void wear_configure(bool on, uint32_t flush_secs) {
    SS().wb_requested = on;
    SS().wb_flush_ms = wear_clamp_ms(flush_secs);
}

bool        wear_active()      { return SS().wb != nullptr; }
uint32_t    wear_bytes()       { return SS().wb_cost; }
uint32_t    wear_secs()        { return SS().wb_flush_ms / 1000; }
const char* wear_boot_notice() { return SS().wb_notice[0] ? SS().wb_notice : nullptr; }

void wear_set_secs(uint32_t flush_secs) {
    sd_spi_take();
    SS().wb_flush_ms = wear_clamp_ms(flush_secs);
    if (SS().wb) wb_publish(SS().wb);
    sd_spi_release();
}

void wear_flush_all() {
    if (!SS().wb || usbdrive_active()) return;
    // One file per lock hold, so the bus is free between files.
    for (;;) {
        sd_spi_take();
        WbBlock* b = SS().wb;
        int fi = b ? wb_largest(b) : -1;
        if (fi >= 0) wb_write_file(b, fi, false);
        else SS().wb_drain = false;
        sd_spi_release();
        if (fi < 0) break;
    }
}

void wear_off() {
    if (!SS().wb) return;
    wear_flush_all();
    sd_spi_take();
    WbBlock* b = SS().wb;
    if (b) {
        // Records queued since the pass above.
        for (int i = 0; i < WB_FILES; i++)
            if (b->file[i].used) wb_write_file(b, i, false);
    }
    SS().wb = nullptr;
    SS().wb_files = 0;
    SS().wb_drain = false;
    sd_spi_release();
    if (b) {
        heap_caps_free(b);
        SLog.printf("[STORE] SD wear protection off: %u bytes freed\n", (unsigned)SS().wb_cost);
    }
}

void tick(uint32_t now_ms) {
    if (SS().bell_pending) {
        char msg[sizeof(SS().bell)];
        sd_spi_take();
        memcpy(msg, SS().bell, sizeof(msg));
        SS().bell_pending = false;
        sd_spi_release();
        notify_post(msg);
    }
    if (!SS().wb_files) return;
    if (!SS().wb_drain && (int32_t)(now_ms - SS().wb_due_ms) < 0) return;
    if (usbdrive_active()) return;
    sd_spi_take();
    WbBlock* b = SS().wb;
    if (b && b->files) {
        int fi = -1;
        if (SS().wb_drain) {
            fi = wb_largest(b);
        } else {
            uint32_t now = millis();
            uint32_t oldest = 0;
            for (int i = 0; i < WB_FILES; i++) {
                const WbFile& e = b->file[i];
                if (!e.used) continue;
                uint32_t age = now - e.first_ms;
                if (age >= SS().wb_flush_ms && (fi < 0 || age > oldest)) { fi = i; oldest = age; }
            }
        }
        if (fi >= 0) wb_write_file(b, fi, true);
        else wb_publish(b);
        if (b->files == 0) SS().wb_drain = false;
    }
    sd_spi_release();
}

// ── Backend + accessors ──────────────────────────────────────────────────────

void set_storage(fs::FS* fs, const char* pfx) {
    // A switch to the other backend writes the queue's records to the old
    // one first and stops the queue; only the first call (boot) starts it.
    if (SS().wb && fs != SS().storage) wear_off();
    SS().storage = fs;
    SS().prefix = String(pfx);
    SLog.printf("[STORAGE] Set to %s, prefix=\"%s\"\n",
        (fs == &LittleFS) ? "LittleFS" : "SD", pfx);
    recover_tmp_files(SS().storage, messages_dir(SS().prefix));
    wb_boot_alloc(fs);
}
fs::FS*       storage() { return SS().storage; }
const String& prefix()  { return SS().prefix; }

void set_namespace(const char* ns) {
    const char* want = ns ? ns : "";
    if (SS().ns == want) {
        SLog.printf("[STORAGE] store namespace: \"%s\"\n", want);
        return;
    }
    // A change: the records waiting in the write queue are written first;
    // the unread counters (the last protocol's conversations) are cleared; a
    // retention sweep in progress (files of the last namespace) is dropped
    // and one is marked due for the new one; the new folder's leftover .tmp
    // files are recovered.
    wear_flush_all();
    SLog.printf("[STORAGE] store namespace: \"%s\" (was \"%s\")\n", want, SS().ns.c_str());
    SS().ns = String(want);
    memset(SS().unread_ch, 0, sizeof(SS().unread_ch));
    memset(SS().unread_dm, 0, sizeof(SS().unread_dm));
    SS().sweep_active = false;
    SS().sweep_idx = 0;
    SS().sweep_count = 0;
    SS().prune_due = true;
    if (!SS().storage) return;
    const bool is_sd = (SS().storage != &LittleFS);
    if (is_sd) sd_spi_take();
    recover_tmp_files(SS().storage, messages_dir(SS().prefix));
    if (is_sd) sd_spi_release();
}
const String& ns() { return SS().ns; }

String messages_dir_path()                      { return messages_dir(SS().prefix); }
String channel_msg_path_for(const char* ch_name){ return channel_msg_path(SS().prefix, ch_name); }
String dm_msg_path_for(const char* peer)        { return dm_msg_path(SS().prefix, peer); }

void     set_max_messages(int n)        { if (n > 0 && n <= 5000) SS().max_messages = n; }
void     set_retain_days(uint16_t days) { SS().retain_days = days; }
uint16_t retain_days()                  { return SS().retain_days; }
void     prune_mark_due()               { SS().prune_due = true; }

// ── Unread counters ──────────────────────────────────────────────────────────
// Name-keyed both kinds (the idx-keyed MeshCore surface translates in
// punkmesh.cpp). NO internal lock — callers hold MESH_LOCK (see mesh_store.h).

static MStoreState::Unread* unread_find(MStoreState::Unread* arr, int n,
                                        const char* name, bool alloc) {
    if (!name || !name[0]) return nullptr;
    int free_slot = -1;
    for (int i = 0; i < n; i++) {
        if (arr[i].count > 0 && strcmp(arr[i].name, name) == 0) return &arr[i];
        if (free_slot < 0 && arr[i].count == 0) free_slot = i;
    }
    if (!alloc || free_slot < 0) return nullptr;
    strncpy(arr[free_slot].name, name, sizeof(arr[free_slot].name) - 1);
    arr[free_slot].name[sizeof(arr[free_slot].name) - 1] = '\0';
    arr[free_slot].count = 0;
    return &arr[free_slot];
}

void unread_bump_channel(const char* ch_name) {
    MStoreState::Unread* u = unread_find(SS().unread_ch, MSTORE_UNREAD_CH_SLOTS, ch_name, true);
    if (u && u->count < 0xFFFF) u->count++;
}
void unread_bump_dm(const char* name) {
    MStoreState::Unread* u = unread_find(SS().unread_dm, MSTORE_UNREAD_DM_SLOTS, name, true);
    if (u && u->count < 0xFFFF) u->count++;
}
void unread_clear_channel(const char* ch_name) {
    MStoreState::Unread* u = unread_find(SS().unread_ch, MSTORE_UNREAD_CH_SLOTS, ch_name, false);
    if (u) u->count = 0;
}
void unread_clear_dm(const char* name) {
    MStoreState::Unread* u = unread_find(SS().unread_dm, MSTORE_UNREAD_DM_SLOTS, name, false);
    if (u) u->count = 0;
}
uint16_t unread_channel(const char* ch_name) {
    MStoreState::Unread* u = unread_find(SS().unread_ch, MSTORE_UNREAD_CH_SLOTS, ch_name, false);
    return u ? u->count : 0;
}
uint16_t unread_dm(const char* name) {
    MStoreState::Unread* u = unread_find(SS().unread_dm, MSTORE_UNREAD_DM_SLOTS, name, false);
    return u ? u->count : 0;
}
uint32_t unread_total() {
    uint32_t total = 0;
    for (int i = 0; i < MSTORE_UNREAD_CH_SLOTS; i++) total += SS().unread_ch[i].count;
    for (int i = 0; i < MSTORE_UNREAD_DM_SLOTS; i++) total += SS().unread_dm[i].count;
    return total;
}

// ── Write paths ──────────────────────────────────────────────────────────────

void append_channel_message(const char* ch_name, int channel_idx,
                            const char* from, const char* text,
                            uint32_t timestamp, float snr, float rssi,
                            uint8_t hops, bool direct,
                            uint16_t path_len, const uint8_t* path,
                            const uint8_t* pkt_hash, uint32_t sender_ts) {
    if (!ch_name || !ch_name[0] || channel_idx < 0) return;
    StoredMsg m;
    fill_stored_msg(m, channel_idx, from, /*peer*/ "", text,
                    timestamp, snr, rssi, hops, direct, /*is_dm*/ false,
                    path_len, path, pkt_hash, /*pub_key*/ nullptr, sender_ts);
    append_msg_text(SS().storage, SS().prefix,
                    channel_msg_path(SS().prefix, ch_name),
                    m, SS().max_messages);
    // Compact routing projection for meshprint/replay (sender-indexed, daily).
    if (append_routing_record(SS().storage, SS().prefix, m)) SS().prune_due = true;
}

void append_dm_message(const char* peer, const char* from, const char* text,
                       uint32_t timestamp, float snr, float rssi,
                       uint8_t hops, bool direct,
                       uint16_t path_len, const uint8_t* path,
                       const uint8_t* pkt_hash,
                       const uint8_t* sender_pub_key, uint32_t sender_ts) {
    if (!peer || peer[0] == '\0') return;
    StoredMsg m;
    fill_stored_msg(m, /*ch_idx*/ -1, from, peer, text,
                    timestamp, snr, rssi, hops, direct, /*is_dm*/ true,
                    path_len, path, pkt_hash, sender_pub_key, sender_ts);
    append_msg_text(SS().storage, SS().prefix,
                    dm_msg_path(SS().prefix, peer),
                    m, SS().max_messages);
}

void append_extra_path(const String& msg_log_path, const uint8_t* hash,
                       const ObservedPath& op) {
    PathRec pr = { hash, &op };
    append_paths_line(SS().storage, msg_log_path, fill_path, &pr);
}

void append_msg_outcome(const String& msg_log_path, const uint8_t* hash,
                        const char* word) {
    if (!outcome_ok(word)) {
        SLog.printf("[STORE] FAIL: \"%s\" is no outcome word, not saved\n", word);
        return;
    }
    OutcomeRec r = { hash, word };
    append_paths_line(SS().storage, msg_log_path, fill_outcome, &r);
}

static void str_tolower_buf(char* s) { for (; *s; ++s) if (*s >= 'A' && *s <= 'Z') *s += 32; }

// Decode one routing record at the file's current position; advances past it.
// Pushes {from,timestamp,lat,lon,path} at out_idx when the record matches the
// optional lowercased sender `want_lc` and ts is in [since,until] (0 = open).
// Returns: 1 pushed, 0 skipped (filtered, or internally malformed but framing
// intact — caller continues), -1 unrecoverable (EOF / lost framing — caller stops).
static int route_decode_and_push(lua_State* L, File& f, const char* want_lc,
                                 uint32_t since_ts, uint32_t until_ts, int out_idx) {
    uint16_t reclen = 0;
    if (f.read((uint8_t*)&reclen, 2) != 2) return -1;                // EOF
    if (reclen < (1 + 4 + 4 + 4 + 2 + 1) || reclen > 200) return -1; // framing lost
    uint8_t body[200];
    if (f.read(body, reclen) != (int)reclen) return -1;             // partial last record
    // Past this point exactly `reclen` bytes were consumed, so a record with a
    // bad interior can be SKIPPED (return 0) without losing later records' framing.
    int p = 0;
    uint8_t from_len = body[p++];
    if (from_len > 31 || p + from_len + 4 + 4 + 4 + 2 + 1 > reclen) return 0;
    char from[32];
    memcpy(from, body + p, from_len); from[from_len] = '\0'; p += from_len;
    uint32_t ts;       memcpy(&ts, body + p, 4);       p += 4;
    int32_t  lat_e6;   memcpy(&lat_e6, body + p, 4);   p += 4;
    int32_t  lon_e6;   memcpy(&lon_e6, body + p, 4);   p += 4;
    uint16_t path_len; memcpy(&path_len, body + p, 2); p += 2;
    uint8_t  path_nbytes = body[p++];
    if (p + path_nbytes > reclen) return 0;

    if (want_lc && want_lc[0]) {
        char fl[32]; strncpy(fl, from, sizeof(fl) - 1); fl[sizeof(fl) - 1] = '\0';
        str_tolower_buf(fl);
        if (strcmp(fl, want_lc) != 0) return 0;
    }
    if (since_ts && ts < since_ts) return 0;
    if (until_ts && ts > until_ts) return 0;

    lua_newtable(L);
    lua_pushstring(L, from);                lua_setfield(L, -2, "from");
    lua_pushinteger(L, ts);                 lua_setfield(L, -2, "timestamp");
    lua_pushnumber(L, lat_e6 / 1000000.0);  lua_setfield(L, -2, "lat");
    lua_pushnumber(L, lon_e6 / 1000000.0);  lua_setfield(L, -2, "lon");
    push_path_table(L, path_len, body + p); lua_setfield(L, -2, "path");
    lua_rawseti(L, -2, out_idx);
    return 1;
}

// Query the routing store. Day files in [since_date, until_date] are walked in
// directory order (caller/Lua sorts if it needs chronology). With a sender, the
// per-day .idx supplies offsets so non-matching records are never decoded and a
// day without the sender is skipped entirely. The .log handle IS the iterated
// dir entry, so only the .idx is opened separately. Output is capped to bound
// PSRAM (meshprint tallies; replay trims to its own max).
int push_routing_query(lua_State* L, const char* sender,
                               uint32_t since_ts, uint32_t until_ts) {
    lua_newtable(L);
    if (!SS().storage) return 1;
    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_kind(WB_ROUTE);   // queued route records reach the day files first

    char want[32] = {0};
    bool filter_sender = sender && sender[0];
    if (filter_sender) { strncpy(want, sender, sizeof(want) - 1); str_tolower_buf(want); }

    // 0 means "open" on each side. Do NOT feed 0 to route_date_str: RTClib's
    // DateTime(uint32_t) subtracts the 1970→2000 offset, so 0 underflows to ~2106
    // and would exclude every real file. Use bound strings that sort past any date.
    char since_date[11], until_date[11];
    if (since_ts == 0) strcpy(since_date, "0000-00-00");
    else               route_date_str(since_ts, since_date);
    if (until_ts == 0) strcpy(until_date, "9999-99-99");
    else               route_date_str(until_ts, until_date);

    if (is_sd) sd_spi_take();
    String dir = route_dir(SS().prefix);
    File root = SS().storage->open(dir.c_str());
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        if (is_sd) sd_spi_release();
        return 1;
    }

    const int MAX_OUT = 2000;
    int out_idx = 1, produced = 0, yctr = 0;

    File entry = root.openNextFile();
    while (entry && produced < MAX_OUT) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            int slash = name.lastIndexOf('/');
            String base = (slash >= 0) ? name.substring(slash + 1) : name;
            if (base.endsWith(".log") && base.length() >= 14) {   // YYYY-MM-DD.log
                String d = base.substring(0, 10);
                if (d >= String(since_date) && d <= String(until_date)) {
                    if (filter_sender) {
                        String idxpath = dir + "/" + d + ".idx";
                        File xf = SS().storage->open(idxpath.c_str(), "r");
                        if (xf) {
                            while (xf.available() && produced < MAX_OUT) {
                                uint8_t fl = 0;
                                if (xf.read(&fl, 1) != 1) break;
                                if (fl > 31) fl = 31;
                                char fn[32] = {0};
                                if (xf.read((uint8_t*)fn, fl) != fl) break;
                                fn[fl] = '\0';
                                uint32_t off = 0;
                                if (xf.read((uint8_t*)&off, 4) != 4) break;
                                str_tolower_buf(fn);
                                if (strcmp(fn, want) != 0) continue;
                                entry.seek(off);
                                if (route_decode_and_push(L, entry, want, since_ts, until_ts, out_idx) == 1) {
                                    out_idx++; produced++;
                                }
                                if (is_sd && (++yctr % 50 == 0)) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
                            }
                            xf.close();
                        } else {
                            // No .idx (e.g. a crash between the .log and .idx writes):
                            // sequential scan filtering by sender so the day's records
                            // aren't silently dropped.
                            entry.seek(0);
                            while (entry.available() && produced < MAX_OUT) {
                                int r = route_decode_and_push(L, entry, want, since_ts, until_ts, out_idx);
                                if (r < 0) break;
                                if (r == 1) { out_idx++; produced++; }
                                if (is_sd && (++yctr % 50 == 0)) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
                            }
                        }
                    } else {
                        entry.seek(0);
                        while (entry.available() && produced < MAX_OUT) {
                            int r = route_decode_and_push(L, entry, nullptr, since_ts, until_ts, out_idx);
                            if (r < 0) break;
                            if (r == 1) { out_idx++; produced++; }
                            if (is_sd && (++yctr % 50 == 0)) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
                        }
                    }
                }
            }
        }
        entry = root.openNextFile();
    }
    root.close();
    if (is_sd) sd_spi_release();
    return 1;
}

// Distinct sender names from the routing-store index, matching the optional
// lowercased substring `query` (nullptr/"" = all). Built for the meshprint node
// search: the .idx files are {from_len, from, offset} per record, so we read just
// the names — never message bodies. Streams ONE .idx at a time and drops it before
// opening the next; only the bounded distinct-name set is held. Returns a Lua array
// of up to `max` original-case names. .idx files are tiny, so the whole sweep is a
// quick bounded read (no per-record yield needed).
//
// The Lua pushes happen AFTER the walk, with the SD lock released and the dir
// handle closed — a lua_pushstring longjmp on true OOM must not strand the SPI
// lock (mesh-task deadlock). The name buffer leaking on that path is accepted.
int push_routing_senders(lua_State* L, const char* query, int max) {
    if (!SS().storage) {
        lua_newtable(L);
        return 1;
    }
    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_kind(WB_ROUTE);   // queued route records reach the day files first

    char want[32] = {0};
    bool filter = query && query[0];
    if (filter) { strncpy(want, query, sizeof(want) - 1); str_tolower_buf(want); }

    if (max <= 0 || max > 128) max = 64;
    const int NAMESZ = 32;
    // One block, two halves: [0..max) lowercased dedup set, [max..2*max)
    // original-case names for the deferred push phase.
    char* seen = (char*)malloc((size_t)max * NAMESZ * 2);
    if (!seen) {
        lua_newtable(L);
        return 1;
    }
    char* orig = seen + (size_t)max * NAMESZ;
    int nseen = 0;

    if (is_sd) sd_spi_take();
    String dir = route_dir(SS().prefix);
    File root = SS().storage->open(dir.c_str());
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        if (is_sd) sd_spi_release();
        free(seen);
        lua_newtable(L);
        return 1;
    }

    File entry = root.openNextFile();
    while (entry && nseen < max) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            int slash = name.lastIndexOf('/');
            String base = (slash >= 0) ? name.substring(slash + 1) : name;
            if (base.endsWith(".idx")) {
                // Index record: u8 from_len | from | u32 offset.
                while (entry.available() && nseen < max) {
                    uint8_t fl = 0;
                    if (entry.read(&fl, 1) != 1) break;
                    if (fl > 31) fl = 31;
                    char fn[32] = {0};
                    if (entry.read((uint8_t*)fn, fl) != (int)fl) break;
                    fn[fl] = '\0';
                    uint32_t off;
                    if (entry.read((uint8_t*)&off, 4) != 4) break;  // advance past offset

                    char lc[32];
                    strncpy(lc, fn, sizeof(lc) - 1); lc[sizeof(lc) - 1] = '\0';
                    str_tolower_buf(lc);
                    if (filter && !strstr(lc, want)) continue;
                    bool dup = false;
                    for (int i = 0; i < nseen; i++) {
                        if (strcmp(seen + (size_t)i * NAMESZ, lc) == 0) { dup = true; break; }
                    }
                    if (dup) continue;
                    strncpy(seen + (size_t)nseen * NAMESZ, lc, NAMESZ - 1);
                    seen[(size_t)nseen * NAMESZ + NAMESZ - 1] = '\0';
                    strncpy(orig + (size_t)nseen * NAMESZ, fn, NAMESZ - 1);
                    orig[(size_t)nseen * NAMESZ + NAMESZ - 1] = '\0';
                    nseen++;
                }
            }
        }
        entry = root.openNextFile();   // drop this file before the next
    }
    root.close();
    if (is_sd) sd_spi_release();

    lua_newtable(L);
    for (int i = 0; i < nseen; i++) {
        lua_pushstring(L, orig + (size_t)i * NAMESZ);   // original case for display
        lua_rawseti(L, -2, i + 1);
    }
    free(seen);
    return 1;
}

// Incremental retention sweep, driven by SS().prune_due (set on a new-day routing
// record or at boot). Called from the Core-0 main loop. Phase 1 (first call
// after the flag) deletes old routing day-files and snapshots the text-log list;
// each later call rewrites ONE text log. Every disk step takes its own
// MESH_LOCK+SPI and releases it before returning, so the radio and UI are never
// blocked for more than a single file's rewrite (bounded by the size-safety cap).
void prune_step(uint32_t now_ts) {
    if (!SS().sweep_active) {
        if (!SS().prune_due) return;
        SS().prune_due = false;
        if (!SS().storage || SS().retain_days == 0) return;  // unlimited: nothing to do
        // now_ts is supplied by the caller (device clock authority).
        if (now_ts < 86400) { SS().prune_due = true; return; }  // no clock yet — retry later
        SS().sweep_cutoff = (now_ts > (uint32_t)SS().retain_days * 86400u)
                        ? now_ts - (uint32_t)SS().retain_days * 86400u : 0;
        if (SS().sweep_cutoff == 0) return;
        bool is_sd = (SS().storage != &LittleFS);
        MESH_LOCK();
        {
            if (is_sd) sd_spi_take();
            prune_routing_logs(SS().storage, SS().prefix, SS().sweep_cutoff);  // quick deletes
            SS().sweep_count = collect_message_logs(SS().storage, SS().prefix, SS().sweep_files, 64);
            if (is_sd) sd_spi_release();
        }
        MESH_UNLOCK();
        SS().sweep_idx = 0;
        SS().sweep_active = (SS().sweep_count > 0);
        return;
    }
    if (SS().sweep_idx >= SS().sweep_count) { SS().sweep_active = false; return; }
    bool is_sd = (SS().storage != &LittleFS);
    MESH_LOCK();
    {
        if (is_sd) sd_spi_take();
        String path(SS().sweep_files[SS().sweep_idx]);
        wb_flush_path(SS().storage, path);   // the rewrite starts from every record
        prune_msg_file_by_age(SS().storage, path, SS().sweep_cutoff);
        if (is_sd) sd_spi_release();
    }
    MESH_UNLOCK();
    SS().sweep_idx++;
    if (SS().sweep_idx >= SS().sweep_count) SS().sweep_active = false;
}

// Push one {path, hops, direct, snr, rssi} table for an observed route of a
// message. Leaves the table on the stack. Shared by push_stored_msg_table (for
// inline rpaths) and the .paths-sidecar join in read_msg_text_file.
static void push_one_rpath_entry(lua_State* L, const ObservedPath& rp) {
    lua_newtable(L);
    push_path_table(L, rp.path_len, rp.path);
    lua_setfield(L, -2, "path");
    lua_pushinteger(L, rp.path_len & 63); lua_setfield(L, -2, "hops");
    lua_pushboolean(L, rp.is_direct);     lua_setfield(L, -2, "direct");
    lua_pushnumber(L, rp.snr);            lua_setfield(L, -2, "snr");
    lua_pushnumber(L, rp.rssi);           lua_setfield(L, -2, "rssi");
}

static void push_stored_msg_table(lua_State* L, const StoredMsg& m) {
    lua_newtable(L);
    lua_pushstring(L, m.from);      lua_setfield(L, -2, "from");
    lua_pushstring(L, m.peer);      lua_setfield(L, -2, "peer");
    {   // UI space carries composed (PUA) text; the log files keep real Unicode
        char * comp = emoji_compose(m.text);
        lua_pushstring(L, comp ? comp : m.text);
        if (comp) free(comp);
    }
    lua_setfield(L, -2, "text");
    lua_pushinteger(L, m.timestamp); lua_setfield(L, -2, "timestamp");   // authoritative
    lua_pushinteger(L, m.sender_ts); lua_setfield(L, -2, "sender_ts");   // recorded extra
    lua_pushinteger(L, m.hops);      lua_setfield(L, -2, "hops");
    lua_pushnumber(L, m.snr);        lua_setfield(L, -2, "snr");
    lua_pushnumber(L, m.rssi);       lua_setfield(L, -2, "rssi");
    lua_pushboolean(L, (m.flags & 0x01) != 0); lua_setfield(L, -2, "direct");
    lua_pushboolean(L, (m.flags & 0x02) != 0); lua_setfield(L, -2, "is_dm");
    lua_pushinteger(L, m.channel_idx); lua_setfield(L, -2, "channel_idx");
    if (m.has_loc) {
        lua_pushnumber(L, m.lat); lua_setfield(L, -2, "lat");
        lua_pushnumber(L, m.lon); lua_setfield(L, -2, "lon");
    }
    push_path_table(L, m.path_len, m.path);
    lua_setfield(L, -2, "path");
    if (m.has_hash) {
        char hex[MSTORE_HASH_SIZE * 2 + 1];
        mstore_to_hex(hex, m.pkt_hash, MSTORE_HASH_SIZE);
        lua_pushstring(L, hex);
        lua_setfield(L, -2, "hash");
    }
    if (m.rpath_count > 0) {
        lua_newtable(L);
        for (int i = 0; i < m.rpath_count; i++) {
            push_one_rpath_entry(L, m.rpaths[i]);
            lua_rawseti(L, -2, i + 1);
        }
        lua_setfield(L, -2, "rpaths");
    }
}

// Parse a "path=aa,bb,cc" value into path[] and return encoded path_len.
static uint16_t parse_path_field(const char* val, uint8_t* path_out) {
    if (!val || val[0] == '\0') return 0;
    uint8_t count = 0;
    const char* p = val;
    while (*p && count < 63) {
        const char* comma = strchr(p, ',');
        size_t tok_len = comma ? (size_t)(comma - p) : strlen(p);
        uint8_t hash_size = tok_len / 2;
        if (hash_size == 0 || hash_size > 4) break;
        // never write past the fixed path buffer (corrupt/oversized lines)
        if ((size_t)(count + 1) * hash_size > MSTORE_PATH_MAX) break;
        for (size_t i = 0; i < hash_size; i++) {
            char byte_hex[3] = { p[i*2], p[i*2+1], '\0' };
            path_out[count * hash_size + i] = (uint8_t)strtoul(byte_hex, nullptr, 16);
        }
        count++;
        if (!comma) break;
        p = comma + 1;
    }
    if (count == 0) return 0;
    size_t first_tok_len = strchr(val, ',') ? (size_t)(strchr(val, ',') - val) : strlen(val);
    uint8_t hash_size = first_tok_len / 2;
    return ((hash_size - 1) << 6) | count;
}

// Parse a "<pathhex>;snr;rssi;direct" value (mutates the buffer) into rp.
// Returns false if there's no field separator. Shared by the inline rpath= key
// and the .paths sidecar.
static bool parse_rpath_value(char* val, ObservedPath& rp) {
    char* semi1 = strchr(val, ';');
    if (!semi1) return false;
    *semi1 = '\0';
    memset(&rp, 0, sizeof(rp));
    rp.path_len = parse_path_field(val, rp.path);
    char* semi2 = strchr(semi1 + 1, ';');
    if (semi2) {
        *semi2 = '\0';
        rp.snr = atof(semi1 + 1);
        char* semi3 = strchr(semi2 + 1, ';');
        if (semi3) {
            *semi3 = '\0';
            rp.rssi = atof(semi2 + 1);
            rp.is_direct = atoi(semi3 + 1) != 0;
        } else {
            rp.rssi = atof(semi2 + 1);
        }
    } else {
        rp.snr = atof(semi1 + 1);
    }
    return true;
}

// Parse one "key=value" record line into m. Mutates `line` (the '=' is cut).
// Lines without '=' are ignored; the "---" record terminator is handled by the
// callers. Shared by the full-file reader (read_msg_text_file) and the
// summary scanner (scan_msg_records).
static void parse_msg_line(char* line, StoredMsg& m) {
    char* eq = strchr(line, '=');
    if (!eq) return;
    *eq = '\0';
    const char* key = line;
    const char* val = eq + 1;

    if (strcmp(key, "ts") == 0) m.timestamp = strtoul(val, nullptr, 10);
    else if (strcmp(key, "sender_ts") == 0) m.sender_ts = strtoul(val, nullptr, 10);
    else if (strcmp(key, "from") == 0) strncpy(m.from, val, sizeof(m.from) - 1);
    else if (strcmp(key, "peer") == 0) strncpy(m.peer, val, sizeof(m.peer) - 1);
    else if (strcmp(key, "text") == 0) strncpy(m.text, val, sizeof(m.text) - 1);
    else if (strcmp(key, "ch") == 0) m.channel_idx = (int8_t)atoi(val);
    else if (strcmp(key, "hops") == 0) m.hops = (uint8_t)atoi(val);
    else if (strcmp(key, "snr") == 0) m.snr = atof(val);
    else if (strcmp(key, "rssi") == 0) m.rssi = atof(val);
    else if (strcmp(key, "direct") == 0) { if (atoi(val)) m.flags |= 0x01; }
    else if (strcmp(key, "dm") == 0) { if (atoi(val)) m.flags |= 0x02; }
    else if (strcmp(key, "path") == 0) m.path_len = parse_path_field(val, m.path);
    else if (strcmp(key, "hash") == 0) {
        if (strlen(val) == MSTORE_HASH_SIZE * 2) {
            mstore_from_hex(m.pkt_hash, MSTORE_HASH_SIZE, val);
            m.has_hash = true;
        }
    }
    else if (strcmp(key, "pubkey") == 0 && strlen(val) == 12) {
        mstore_from_hex(m.sender_pub_key, 6, val);
        m.has_pub_key = true;
    }
    else if (strcmp(key, "lat") == 0) { m.lat = atof(val); m.has_loc = true; }
    else if (strcmp(key, "lon") == 0) { m.lon = atof(val); m.has_loc = true; }
    else if (strcmp(key, "rpath") == 0 && m.rpath_count < MSTORE_RPATHS_MAX) {
        // Inline (legacy) extra path: "hop_hashes;snr;rssi;direct"
        char rval[256];
        strncpy(rval, val, sizeof(rval) - 1);
        rval[sizeof(rval) - 1] = '\0';
        if (parse_rpath_value(rval, m.rpaths[m.rpath_count])) m.rpath_count++;
    }
}

// max_records 0 = read everything; N > 0 = only the newest N records reach Lua
// (count-then-skip: pass 1 counts "---" terminators, pass 2 skips the surplus
// records without parsing). Materializing a whole multi-thousand-record log as
// Lua tables can exceed the Lua arena and silently spill into the shared PSRAM
// heap (lua_spill), fragmenting it — the tail window keeps the transient bounded.
static int read_msg_text_file(lua_State* L, fs::FS* storage, const String& fpath,
                              int max_records) {
    lua_newtable(L);
    int msgs_idx = lua_gettop(L);
    if (!storage) return 1;
    bool is_sd = (storage != &LittleFS);
    wb_flush_path(storage, fpath);                      // queued records first
    wb_flush_path(storage, paths_sidecar_for(fpath));
    if (is_sd) sd_spi_take();
    if (!storage->exists(fpath.c_str())) {
        if (is_sd) sd_spi_release();
        return 1;
    }
    File f = storage->open(fpath.c_str(), "r");
    if (!f) {
        if (is_sd) sd_spi_release();
        return 1;
    }

    // Pass 1 (only when windowing): count complete records, then rewind. Uses
    // the same terminator test as the parse pass below, so count and skip can
    // never disagree on what a record boundary is. No parsing, no Lua here.
    int skip = 0;
    if (max_records > 0) {
        int total = 0, clc = 0, clen;
        char cline[8];   // terminator detection only; longer lines report >3 anyway
        BlockLineReader cr(&f);
        while ((clen = cr.next(cline, sizeof(cline))) >= 0) {
            if (is_sd && ++clc % 100 == 0) {
                sd_spi_release();
                vTaskDelay(1);
                sd_spi_take();
            }
            if (clen == 3 && cline[0] == '-' && cline[1] == '-' && cline[2] == '-') total++;
        }
        if (total > max_records) skip = total - max_records;
        f.seek(0);
    }

    // Only build the hash-hex -> message lookup (used to join the .paths sidecar
    // of extra routes back to each message) when a sidecar actually exists — most
    // conversations have none, so skip both the table and the per-record insert.
    String spath = paths_sidecar_for(fpath);
    bool have_sidecar = storage->exists(spath.c_str());
    int lookup_idx = 0;
    if (have_sidecar) {
        lua_newtable(L);
        lookup_idx = lua_gettop(L);
    }

    int idx = 1;
    int line_count = 0;
    StoredMsg m;
    memset(&m, 0, sizeof(m));
    char line[256];

    BlockLineReader lr(&f);   // fresh reader: pass 1 left its buffer stale
    int len;
    while ((len = lr.next(line, sizeof(line))) >= 0) {
        if (len == 0) continue;

        // Yield every 100 lines so a large log can't trip the task watchdog.
        if (is_sd && ++line_count % 100 == 0) {
            sd_spi_release();
            vTaskDelay(1);
            sd_spi_take();
        }

        // Tail window: fast-skip the surplus head records (no parsing). The
        // terminator that takes skip to 0 ends the last skipped record, so
        // parsing starts at the first line of the first kept record.
        if (skip > 0) {
            if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') skip--;
            continue;
        }

        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') {
            push_stored_msg_table(L, m);                 // msgtbl on top
            if (have_sidecar && m.has_hash) {
                char hx[MSTORE_HASH_SIZE * 2 + 1];
                mstore_to_hex(hx, m.pkt_hash, MSTORE_HASH_SIZE);
                lua_pushvalue(L, -1);                    // dup msgtbl
                lua_setfield(L, lookup_idx, hx);         // lookup[hx] = msgtbl
            }
            lua_rawseti(L, msgs_idx, idx++);             // msgs[idx] = msgtbl
            memset(&m, 0, sizeof(m));
            continue;
        }

        parse_msg_line(line, m);
    }
    f.close();

    // Join the .paths sidecar: each "<hash_hex> <pathhex>;snr;rssi;direct" line
    // appends one observed route to the matching message's rpaths.
    if (have_sidecar) {
        File sf = storage->open(spath.c_str(), "r");
        if (sf) {
            int slc = 0;
            char sline[256];
            BlockLineReader slr(&sf);
            int slen;
            while ((slen = slr.next(sline, sizeof(sline))) >= 0) {
                if (slen == 0) continue;
                if (is_sd && ++slc % 100 == 0) {
                    sd_spi_release(); vTaskDelay(1); sd_spi_take();
                }
                char* sp = strchr(sline, ' ');
                if (!sp) continue;
                *sp = '\0';
                if (strlen(sline) != MSTORE_HASH_SIZE * 2) continue;   // sline = hash hex
                lua_getfield(L, lookup_idx, sline);                 // msgtbl | nil
                if (lua_istable(L, -1)) {
                    ObservedPath rp;
                    if (parse_rpath_value(sp + 1, rp)) {
                        lua_getfield(L, -1, "rpaths");              // msgtbl, rpaths|nil
                        if (!lua_istable(L, -1)) {
                            lua_pop(L, 1);
                            lua_newtable(L);                        // msgtbl, rpaths
                            lua_pushvalue(L, -1);
                            lua_setfield(L, -3, "rpaths");          // msgtbl.rpaths = rpaths
                        }
                        int n = (int)lua_rawlen(L, -1);
                        if (n < MSTORE_RPATHS_MAX) {
                            push_one_rpath_entry(L, rp);            // msgtbl, rpaths, entry
                            lua_rawseti(L, -2, n + 1);
                        }
                        lua_pop(L, 1);                              // pop rpaths
                    }
                }
                lua_pop(L, 1);                                      // pop msgtbl|nil
            }
            sf.close();
        }
    }

    if (is_sd) sd_spi_release();
    if (have_sidecar) lua_remove(L, lookup_idx);   // drop lookup; leaves msgs on top
    return 1;
}

// Call WITHOUT MESH_LOCK held: the file read + Lua pushes run unlocked — a
// lua_push longjmp on true OOM must not strand the lock (mesh-task deadlock),
// and a multi-second read of a large log must not stall the radio. Channel
// name resolution (the one thing that needed the lock) happens in the caller.
int push_channel_messages(lua_State* L, const char* ch_name, int max_records) {
    if (!ch_name || !ch_name[0]) { lua_newtable(L); return 1; }
    return read_msg_text_file(L, SS().storage,
                              channel_msg_path(SS().prefix, ch_name),
                              max_records);
}

int push_dm_messages(lua_State* L, const char* peer, int max_records) {
    if (!peer || peer[0] == '\0') { lua_newtable(L); return 1; }
    return read_msg_text_file(L, SS().storage, dm_msg_path(SS().prefix, peer),
                              max_records);
}

// Enumerate dm_*.log files and return an array of the real peer names
// (recovered from the `peer` field stored inside the file, not the
// sanitized filename).
int push_dm_thread_names(lua_State* L) {
    lua_newtable(L);
    if (!SS().storage) return 1;

    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_kind(WB_MSGLOG);   // a thread whose records all wait gets its file
    if (is_sd) sd_spi_take();

    String dir = messages_dir(SS().prefix);
    File root = SS().storage->open(dir.c_str());
    if (!root || !root.isDirectory()) {
        if (is_sd) sd_spi_release();
        return 1;
    }

    int idx = 1;
    int iter = 0;
    File entry = root.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            // Basename check: endsWith(".log") and contains "dm_"
            int slash = name.lastIndexOf('/');
            String base = (slash >= 0) ? name.substring(slash + 1) : name;
            if (base.startsWith("dm_") && base.endsWith(".log")) {
                char line[256];
                char peer[32] = {0};
                while (entry.available()) {
                    int len = 0;
                    while (entry.available() && len < (int)sizeof(line) - 1) {
                        char ch = entry.read();
                        if (ch == '\n' || ch == '\r') break;
                        line[len++] = ch;
                    }
                    line[len] = '\0';
                    if (len == 0) continue;
                    if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') break;
                    if (strncmp(line, "peer=", 5) == 0) {
                        strncpy(peer, line + 5, sizeof(peer) - 1);
                        break;
                    }
                }
                if (peer[0] != '\0') {
                    lua_pushstring(L, peer);
                    lua_rawseti(L, -2, idx++);
                }
            }
        }
        // Yield every 10 files to prevent task watchdog timeout
        if (is_sd && ++iter % 10 == 0) {
            sd_spi_release();
            vTaskDelay(1);
            sd_spi_take();
        }
        entry = root.openNextFile();
    }
    root.close();
    if (is_sd) sd_spi_release();
    return 1;
}

// Single-pass summary scan of one open message log: record count + a copy of
// the LAST record. peer_out (nullable) receives the thread's real peer name —
// the first non-empty peer= field seen (DM filenames are sanitized, so the
// name must come from the records). Shares parse_msg_line with the full
// reader but allocates nothing in Lua, so the inbox can list every
// conversation without materializing histories. Caller holds the SD lock when
// the file is on SD; like the full reader, it's released/retaken every 100
// lines so a big log can't starve the bus or trip the watchdog.
// Returns true when the file held at least one complete record.
static bool scan_msg_records(File& f, bool is_sd, StoredMsg& last, int& count,
                             char* peer_out, size_t peer_sz) {
    count = 0;
    if (peer_out && peer_sz) peer_out[0] = '\0';

    StoredMsg m;
    memset(&m, 0, sizeof(m));
    char line[256];
    int line_count = 0;

    BlockLineReader lr(&f);
    int len;
    while ((len = lr.next(line, sizeof(line))) >= 0) {
        if (len == 0) continue;
        if (is_sd && ++line_count % 100 == 0) {
            sd_spi_release();
            vTaskDelay(1);
            sd_spi_take();
        }
        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') {
            if (peer_out && peer_sz && peer_out[0] == '\0' && m.peer[0] != '\0') {
                strncpy(peer_out, m.peer, peer_sz - 1);
                peer_out[peer_sz - 1] = '\0';
            }
            last = m;   // struct copy; cheaper than re-seeking the tail
            count++;
            memset(&m, 0, sizeof(m));
            continue;
        }
        parse_msg_line(line, m);
    }
    return count > 0;
}

// One lightweight summary entry per stored conversation, for the Messenger
// inbox:
//   { kind="channel", idx=N, name=..., count=N, last=<msg table> }
//   { kind="dm",      name=peer,       count=N, last=<msg table> }
// Only count + last record are read per log (scan_msg_records) instead of
// materializing whole histories in Lua; the full history of ONE conversation
// loads on demand when its chat opens (pushChannel/DMMessagesToLua).
//
// Two-phase: phase A gathers every summary into a transient PSRAM array with
// the SD lock held (MESH_LOCK only for the channel-table snapshot); phase B
// builds the Lua tables holding NO locks. lua_push* can longjmp on a true OOM,
// and an escape with the SPI lock held would stall the mesh task forever — the
// transient array leaking on that path is the acceptable trade.
// The channel list comes from the caller (built from the active protocol's
// channel table under that protocol's lock) so the store never touches it.
int push_msg_summaries(lua_State* L, const MStoreChanRef* chans, int nch) {
    if (!SS().storage) {
        lua_newtable(L);
        return 1;
    }

    struct SumRec {
        bool is_dm;
        int idx;
        char name[32];
        int count;
        StoredMsg last;
    };
    // Channel cap + a generous DM-thread cap; ~1KB/record, transient.
    const int SUM_MAX = 96;
    SumRec* recs = (SumRec*)heap_caps_malloc(sizeof(SumRec) * SUM_MAX,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!recs) {
        lua_newtable(L);
        return 1;
    }
    int nrec = 0;

    // ── Phase A: file I/O only, no Lua calls ──
    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_kind(WB_MSGLOG);   // every conversation's queued records first
    if (is_sd) sd_spi_take();

    StoredMsg last;
    int count;
    for (int c = 0; c < nch && nrec < SUM_MAX; c++) {
        String path = channel_msg_path(SS().prefix, chans[c].name);
        if (!SS().storage->exists(path.c_str())) continue;
        File f = SS().storage->open(path.c_str(), "r");
        if (!f) continue;
        bool ok = scan_msg_records(f, is_sd, last, count, nullptr, 0);
        f.close();
        if (!ok) continue;
        SumRec& r = recs[nrec++];
        r.is_dm = false;
        r.idx = chans[c].idx;
        strncpy(r.name, chans[c].name, sizeof(r.name) - 1);
        r.name[sizeof(r.name) - 1] = '\0';
        r.count = count;
        r.last = last;
    }

    // DM logs: directory pass (same shape as push_dm_thread_names), scanning
    // each iterated entry handle directly — no re-open by path.
    String dir = messages_dir(SS().prefix);
    File root = SS().storage->open(dir.c_str());
    if (root && root.isDirectory()) {
        int iter = 0;
        File entry = root.openNextFile();
        while (entry) {
            if (nrec >= SUM_MAX) {
                SLog.printf("[MSG] summary cap (%d) hit - remaining DM threads skipped\n", SUM_MAX);
                break;
            }
            if (!entry.isDirectory()) {
                String name = entry.name();
                int slash = name.lastIndexOf('/');
                String base = (slash >= 0) ? name.substring(slash + 1) : name;
                if (base.startsWith("dm_") && base.endsWith(".log")) {
                    char peer[32];
                    if (scan_msg_records(entry, is_sd, last, count,
                                         peer, sizeof(peer)) && peer[0] != '\0') {
                        SumRec& r = recs[nrec++];
                        r.is_dm = true;
                        r.idx = -1;
                        strncpy(r.name, peer, sizeof(r.name) - 1);
                        r.name[sizeof(r.name) - 1] = '\0';
                        r.count = count;
                        r.last = last;
                    }
                }
            }
            if (is_sd && ++iter % 10 == 0) {
                sd_spi_release();
                vTaskDelay(1);
                sd_spi_take();
            }
            entry = root.openNextFile();
        }
        root.close();
    } else if (root) {
        root.close();
    }

    if (is_sd) sd_spi_release();

    // ── Phase B: build the Lua array, nothing held ──
    lua_newtable(L);
    for (int i = 0; i < nrec; i++) {
        const SumRec& r = recs[i];
        lua_newtable(L);
        lua_pushstring(L, r.is_dm ? "dm" : "channel"); lua_setfield(L, -2, "kind");
        if (!r.is_dm) {
            lua_pushinteger(L, r.idx);                 lua_setfield(L, -2, "idx");
        }
        lua_pushstring(L, r.name);                     lua_setfield(L, -2, "name");
        lua_pushinteger(L, r.count);                   lua_setfield(L, -2, "count");
        push_stored_msg_table(L, r.last);              lua_setfield(L, -2, "last");
        lua_rawseti(L, -2, i + 1);
    }
    heap_caps_free(recs);
    return 1;
}

int enumerate_message_files(MsgFileInfo* out, int max_paths) {
    if (!SS().storage || max_paths <= 0) return 0;
    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_kind(WB_MSGLOG);   // the sizes include every queued record
    if (is_sd) sd_spi_take();

    String dir = messages_dir(SS().prefix);
    File root = SS().storage->open(dir.c_str());
    if (!root || !root.isDirectory()) {
        if (is_sd) sd_spi_release();
        return 0;
    }

    int count = 0;
    File entry = root.openNextFile();
    while (entry && count < max_paths) {
        if (!entry.isDirectory()) {
            String name = entry.name();
            int slash = name.lastIndexOf('/');
            String base = (slash >= 0) ? name.substring(slash + 1) : name;
            if (base.endsWith(".log") &&
                (base.startsWith("dm_") || base.startsWith("ch_"))) {
                String full = dir + "/" + base;
                strncpy(out[count].path, full.c_str(), (int)sizeof(out[0].path) - 1);
                out[count].path[(int)sizeof(out[0].path) - 1] = '\0';
                out[count].size = (uint32_t)entry.size();
                count++;
            }
        }
        entry = root.openNextFile();
    }
    root.close();
    if (is_sd) sd_spi_release();
    return count;
}

// Shared key=value field mapping for stored-message records (used by both
// the byte-wise read_one_record and the block-buffered batch reader).
static void apply_record_field(StoredMsg& m, const char* key, const char* val);

static bool read_one_record(File& f, StoredMsg& m) {
    memset(&m, 0, sizeof(m));
    char line[256];
    bool has_data = false;

    while (f.available()) {
        int len = 0;
        while (f.available() && len < (int)sizeof(line) - 1) {
            char ch = f.read();
            if (ch == '\n' || ch == '\r') break;
            line[len++] = ch;
        }
        line[len] = '\0';
        if (len == 0) continue;

        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-')
            return has_data;

        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        has_data = true;
        apply_record_field(m, line, eq + 1);
    }
    return false;
}

static void apply_record_field(StoredMsg& m, const char* key, const char* val) {
    if (strcmp(key, "ts") == 0) m.timestamp = strtoul(val, nullptr, 10);
        else if (strcmp(key, "sender_ts") == 0) m.sender_ts = strtoul(val, nullptr, 10);
        else if (strcmp(key, "from") == 0) strncpy(m.from, val, sizeof(m.from) - 1);
        else if (strcmp(key, "peer") == 0) strncpy(m.peer, val, sizeof(m.peer) - 1);
        else if (strcmp(key, "text") == 0) strncpy(m.text, val, sizeof(m.text) - 1);
        else if (strcmp(key, "ch") == 0) m.channel_idx = (int8_t)atoi(val);
        else if (strcmp(key, "hops") == 0) m.hops = (uint8_t)atoi(val);
        else if (strcmp(key, "snr") == 0) m.snr = atof(val);
        else if (strcmp(key, "rssi") == 0) m.rssi = atof(val);
        else if (strcmp(key, "direct") == 0) { if (atoi(val)) m.flags |= 0x01; }
        else if (strcmp(key, "dm") == 0) { if (atoi(val)) m.flags |= 0x02; }
        else if (strcmp(key, "path") == 0) m.path_len = parse_path_field(val, m.path);
        else if (strcmp(key, "pubkey") == 0 && strlen(val) == 12) {
            mstore_from_hex(m.sender_pub_key, 6, val);
            m.has_pub_key = true;
        }
}

int read_one_stored_msg(fs::FS* storage, const char* path,
                               size_t offset, StoredMsg& m) {
    if (!storage) return -1;
    bool is_sd = (storage != &LittleFS);
    wb_flush_path(storage, String(path));   // queued records first
    if (is_sd) sd_spi_take();

    File f = storage->open(path, "r");
    if (!f) {
        if (is_sd) sd_spi_release();
        return -1;
    }
    if (offset >= f.size()) {
        f.close();
        if (is_sd) sd_spi_release();
        return -1;
    }
    f.seek(offset);

    bool ok = read_one_record(f, m);
    size_t end_pos = f.position();
    f.close();
    if (is_sd) sd_spi_release();
    return ok ? (int)end_pos : -1;
}

int read_all_stored_msgs(const char* path, StoredMsg* out, int max_count) {
    if (!SS().storage || max_count <= 0) return 0;
    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_path(SS().storage, String(path));   // queued records first
    if (is_sd) sd_spi_take();

    File f = SS().storage->open(path, "r");
    if (!f) {
        if (is_sd) sd_spi_release();
        return 0;
    }

    int count = 0;
    while (f.available() && count < max_count) {
        StoredMsg m;
        if (read_one_record(f, m))
            out[count++] = m;
        else
            break;
    }

    f.close();
    if (is_sd) sd_spi_release();
    return count;
}

// Block-buffered line reader that tracks the exact file offset of the next
// unconsumed byte (BlockLineReader drops that information). Offsets returned
// to callers always land on record boundaries.
struct CountingLineReader {
    File*    f;
    uint8_t  buf[512];
    int      len = 0;
    int      pos = 0;
    uint32_t consumed;   // absolute file offset of the next unconsumed byte
    CountingLineReader(File* file, uint32_t start) : f(file), consumed(start) {}
    int next(char* out, int outsz) {
        int n = 0;
        bool saw = false;
        for (;;) {
            if (pos >= len) {
                len = f->read(buf, sizeof(buf));
                pos = 0;
                if (len <= 0) break;             // EOF (or read error)
            }
            saw = true;
            char c = (char)buf[pos++];
            consumed++;
            if (c == '\n') { out[n] = '\0'; return n; }
            if (c == '\r') continue;
            if (n < outsz - 1) out[n++] = c;     // overflow chars dropped
        }
        out[n] = '\0';
        return (saw || n > 0) ? n : -1;          // last line, or -1 at true EOF
    }
};

int read_stored_msgs_from(const char* path, uint32_t start_offset,
                                 StoredMsg* out, uint32_t* end_offsets, int max_count,
                                 uint32_t* next_offset, uint32_t* file_size) {
    *next_offset = start_offset;
    *file_size = 0;
    if (!SS().storage || max_count <= 0) return 0;
    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_path(SS().storage, String(path));   // queued records first
    if (is_sd) sd_spi_take();

    File f = SS().storage->open(path, "r");
    if (!f) {
        if (is_sd) sd_spi_release();
        return 0;
    }
    uint32_t fsize = (uint32_t)f.size();
    *file_size = fsize;
    if (start_offset >= fsize) {
        f.close();
        if (is_sd) sd_spi_release();
        return 0;   // nothing new (or caller must handle offset > size = compaction)
    }
    f.seek(start_offset);

    CountingLineReader lr(&f, start_offset);
    char line[256];
    StoredMsg m;
    memset(&m, 0, sizeof(m));
    bool has_data = false;
    int count = 0, parsed = 0, llen;

    // Parse at most max_count COMPLETE records per call (keeps every call
    // bounded even when none of them yield a record).
    while (parsed < max_count && (llen = lr.next(line, sizeof(line))) >= 0) {
        if (llen == 0) continue;

        if (llen == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') {
            parsed++;
            *next_offset = lr.consumed;          // record boundary
            if (has_data) {
                out[count] = m;
                end_offsets[count] = lr.consumed;
                count++;
            }
            memset(&m, 0, sizeof(m));
            has_data = false;
            if (count >= max_count) break;
            continue;
        }

        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        has_data = true;
        apply_record_field(m, line, eq + 1);
    }
    // An unterminated tail record (crash mid-append) is never returned and
    // never advances *next_offset — it re-parses once its "---" lands.

    f.close();
    if (is_sd) sd_spi_release();
    return count;
}


// A record is a run of "key=value" lines closed by a lone "---", so record
// starts are only reachable by scanning forward. Both helpers assume the caller
// holds the SD lock and has seeked; they drop it every 100 lines so a whole-file
// scan cannot monopolise the bus.

// Below the smallest real record on purpose: the size gate in
// offsetOfNewestRecords may then scan when it need not, but never skips a trim
// that was due.
static const uint32_t MSG_MIN_REC_BYTES = 24;

static int count_records_to_eof(File& f, bool is_sd, uint32_t from) {
    CountingLineReader lr(&f, from);
    char line[256];
    int len, lc = 0, total = 0;
    while ((len = lr.next(line, sizeof(line))) >= 0) {
        if (is_sd && ++lc % 100 == 0) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') total++;
    }
    return total;                                  // complete records only
}

// Offset just past the `skip`-th record terminator at or after `from`.
static uint32_t skip_records(File& f, bool is_sd, uint32_t from, int skip) {
    CountingLineReader lr(&f, from);
    char line[256];
    int len, lc = 0, seen = 0;
    while (seen < skip && (len = lr.next(line, sizeof(line))) >= 0) {
        if (is_sd && ++lc % 100 == 0) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') {
            if (++seen >= skip) return lr.consumed;
        }
    }
    return from;                                   // fewer boundaries than asked
}

uint32_t offset_of_newest_records(const char* path, uint32_t start_offset, int n) {
    if (!SS().storage || n < 1) return start_offset;
    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_path(SS().storage, String(path));   // queued records first
    if (is_sd) sd_spi_take();

    uint32_t res = start_offset;
    File f = SS().storage->open(path, "r");
    if (f) {
        uint32_t fsize = (uint32_t)f.size();
        // A span this small cannot hold more than n records, so skip the scan:
        // keeps the steady-state sync (a few appended records) free of file work.
        if (fsize > start_offset &&
            (fsize - start_offset) > (uint32_t)n * MSG_MIN_REC_BYTES) {
            f.seek(start_offset);
            int total = count_records_to_eof(f, is_sd, start_offset);
            if (total > n) {
                f.seek(start_offset);
                res = skip_records(f, is_sd, start_offset, total - n);
            }
        }
        f.close();
    }

    if (is_sd) sd_spi_release();
    return res;
}

// ── Chat pager (Messenger sliding-window scroll) ─────────────────────────────
// Pages a conversation log by BYTE OFFSET so the chat view can hold a bounded
// window of message bubbles and slide it as the user scrolls — the whole thread
// never materializes in Lua. Records are variable-length ("key=value\n..\n---\n"),

// so forward paging is O(1) from an offset but backward paging must locate the
// start of the Nth record before a cursor via a forward scan (chat_find_back_start).
#define CHAT_PAGE_MAX 64   // ring/clamp bound for `count` (a page is ~20)

// Start offset of the `count`-th complete record before byte `end_off` (0 = fewer
// than `count` records precede it, so start at the file head). Scans from 0 with a
// ring of record-start offsets; same "---" terminator test as the parser.
static uint32_t chat_find_back_start(File& f, bool is_sd, uint32_t end_off, int count) {
    if (end_off == 0 || count < 1) return 0;
    if (count > CHAT_PAGE_MAX) count = CHAT_PAGE_MAX;
    f.seek(0);
    CountingLineReader lr(&f, 0);
    uint32_t ring[CHAT_PAGE_MAX];
    int rn = 0, rhead = 0;
    uint32_t rec_start = 0;
    char line[256];
    int len, lc = 0;
    while ((len = lr.next(line, sizeof(line))) >= 0) {
        if (is_sd && ++lc % 100 == 0) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') {
            uint32_t rec_end = lr.consumed;
            if (rec_end > end_off) break;         // this record isn't before end_off
            ring[rhead] = rec_start;
            rhead = (rhead + 1) % count;
            if (rn < count) rn++;
            rec_start = rec_end;                  // next record starts past this "---"
            if (rec_end >= end_off) break;        // reached the boundary exactly
        }
    }
    if (rn < count) return 0;                     // fewer than count records: read from head
    return ring[rhead];                           // full ring: rhead is the oldest entry
}

// The first route of a record written for a message we sent: no hops and no
// signal values. It is not a repeat that was heard (a received record's rssi is
// never 0).
static bool route_is_filler(const ObservedPath& rp) {
    return (rp.path_len & 63) == 0 && rp.snr == 0.0f && rp.rssi == 0.0f;
}

// Our own messages on one chat page and what the .paths sidecar says about
// them. The rows live in a Lua userdata: the UI task's stack is 16 KB.
struct OwnRef {
    uint8_t  hash[MSTORE_HASH_SIZE];
    uint16_t at;                               // its index in the page's list
    uint16_t repeats;                          // repeats heard
    char     outcome[MSTORE_OUTCOME_MAX + 1];  // the last word saved, "" = none
};
struct OwnRefs {
    const char* me;                            // our node name
    int         n;
    OwnRef      ref[CHAT_PAGE_MAX];            // the userdata holds `count` of them
};

static void own_add(OwnRefs* own, const StoredMsg& m, int at) {
    if (!m.has_hash || strcmp(m.from, own->me) != 0) return;
    // Received from another node of the same name: its first route is a real one.
    if (m.rpath_count == 0 || !route_is_filler(m.rpaths[0])) return;
    OwnRef& o = own->ref[own->n++];
    memset(&o, 0, sizeof(o));
    memcpy(o.hash, m.pkt_hash, MSTORE_HASH_SIZE);
    o.at = (uint16_t)at;
    o.repeats = m.rpath_count - 1;   // an old log can hold repeats in the record
}

// One pass over the sidecar for all own messages of the page. Takes the SD
// lock and lets go of it every 100 lines, as the other readers do.
static void own_read_sidecar(fs::FS* storage, const String& spath, OwnRefs* own) {
    bool is_sd = (storage != &LittleFS);
    wb_flush_path(storage, spath);   // queued lines first
    if (is_sd) sd_spi_take();
    if (storage->exists(spath.c_str())) {
        File f = storage->open(spath.c_str(), "r");
        if (f) {
            const int HEX_LEN = MSTORE_HASH_SIZE * 2;
            BlockLineReader lr(&f);
            char line[256];
            int len, lc = 0;
            while ((len = lr.next(line, sizeof(line))) >= 0) {
                if (is_sd && ++lc % 100 == 0) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
                if (len <= HEX_LEN || line[HEX_LEN] != ' ') continue;
                line[HEX_LEN] = '\0';
                uint8_t hash[MSTORE_HASH_SIZE];
                if (!mstore_from_hex(hash, MSTORE_HASH_SIZE, line)) continue;
                const char* val = line + HEX_LEN + 1;
                for (int i = 0; i < own->n; i++) {
                    OwnRef& o = own->ref[i];
                    if (memcmp(o.hash, hash, MSTORE_HASH_SIZE) != 0) continue;
                    if (strchr(val, ';')) o.repeats++;
                    else if (outcome_ok(val)) strcpy(o.outcome, val);
                }
            }
            f.close();
        }
    }
    if (is_sd) sd_spi_release();
}

// Read up to `count` complete records forward from `start_off`, pushing each as a
// msg table (annotated off0/off1) into the array at stack index `list_idx`. Stops
// early if a record ends past `limit_off` (0 = read to EOF). *idx is the running
// 1-based array index. `own` (null = not asked for) collects our own messages.
// Caller holds the SD lock.
static void chat_read_forward(lua_State* L, int list_idx, int* idx, File& f, bool is_sd,
                              uint32_t start_off, int count, uint32_t limit_off,
                              OwnRefs* own) {
    if (!f.seek(start_off)) return;
    CountingLineReader lr(&f, start_off);
    StoredMsg m;
    memset(&m, 0, sizeof(m));
    uint32_t rec_start = start_off;
    char line[256];
    int len, lc = 0, got = 0;
    while (got < count && (len = lr.next(line, sizeof(line))) >= 0) {
        if (is_sd && ++lc % 100 == 0) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
        if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-') {
            uint32_t rec_end = lr.consumed;
            if (limit_off && rec_end > limit_off) break;   // past the requested window
            if (own) own_add(own, m, *idx);
            push_stored_msg_table(L, m);                   // msgtbl on top
            lua_pushinteger(L, (lua_Integer)rec_start); lua_setfield(L, -2, "off0");
            lua_pushinteger(L, (lua_Integer)rec_end);   lua_setfield(L, -2, "off1");
            lua_rawseti(L, list_idx, (*idx)++);
            memset(&m, 0, sizeof(m));
            rec_start = rec_end;
            got++;
            continue;
        }
        parse_msg_line(line, m);
    }
}

// mode 0 tail (newest count) / 1 older (count before cursor) / 2 newer (from cursor).
// Pushes ONE table { list = { <msg w/ off0,off1>, ... }, size = <file bytes> }.
// With `me`, each message from that name also gets `repeats` and, when one is
// saved, `outcome`.
static int read_chat_page(lua_State* L, fs::FS* storage, const String& fpath,
                          int mode, uint32_t cursor, int count, const char* me) {
    if (count < 1) count = 1;
    if (count > CHAT_PAGE_MAX) count = CHAT_PAGE_MAX;

    OwnRefs* own = nullptr;
    if (me && me[0]) {
        own = (OwnRefs*)lua_newuserdatauv(
            L, offsetof(OwnRefs, ref) + (size_t)count * sizeof(OwnRef), 0);
        own->me = me;
        own->n = 0;
    }

    lua_newtable(L);                       // list (filled below, index-stable)
    int list_idx = lua_gettop(L);
    int idx = 1;
    uint32_t fsize = 0;

    if (storage) {
        bool is_sd = (storage != &LittleFS);
        wb_flush_path(storage, fpath);   // queued records first
        if (is_sd) sd_spi_take();
        if (storage->exists(fpath.c_str())) {
            File f = storage->open(fpath.c_str(), "r");
            if (f) {
                fsize = (uint32_t)f.size();
                uint32_t start_off = 0, limit_off = 0;
                bool ok = true;
                if (mode == 1) {                    // older: `count` records before cursor
                    if (cursor == 0) ok = false;
                    else { start_off = chat_find_back_start(f, is_sd, cursor, count); limit_off = cursor; }
                } else if (mode == 2) {             // newer: forward from cursor
                    if (cursor >= fsize) ok = false;
                    else start_off = cursor;
                } else {                            // tail: newest `count`
                    start_off = chat_find_back_start(f, is_sd, fsize, count);
                }
                if (ok) chat_read_forward(L, list_idx, &idx, f, is_sd, start_off, count, limit_off,
                                          own);
                f.close();
            }
        }
        if (is_sd) sd_spi_release();
    }

    if (own && own->n > 0) {
        own_read_sidecar(storage, paths_sidecar_for(fpath), own);
        for (int i = 0; i < own->n; i++) {
            const OwnRef& o = own->ref[i];
            lua_rawgeti(L, list_idx, o.at);
            lua_pushinteger(L, o.repeats);
            lua_setfield(L, -2, "repeats");
            if (o.outcome[0]) {
                lua_pushstring(L, o.outcome);
                lua_setfield(L, -2, "outcome");
            }
            lua_pop(L, 1);
        }
    }

    lua_newtable(L);                       // result
    lua_pushvalue(L, list_idx);
    lua_setfield(L, -2, "list");
    lua_pushinteger(L, (lua_Integer)fsize);
    lua_setfield(L, -2, "size");
    lua_remove(L, list_idx);               // drop the bare list; leave result on top
    if (own) lua_remove(L, list_idx - 1);  // and the own rows, pushed before the list
    return 1;
}

static int push_empty_page(lua_State* L) {
    lua_newtable(L);                       // result
    lua_newtable(L); lua_setfield(L, -2, "list");
    lua_pushinteger(L, 0); lua_setfield(L, -2, "size");
    return 1;
}

// Call WITHOUT MESH_LOCK held (same contract as push_channel_messages);
// channel name resolution happens in the caller.
int push_chat_page(lua_State* L, bool channel, const char* name, int mode,
                   uint32_t cursor, int count, const char* me) {
    if (!name || !name[0]) return push_empty_page(L);
    return read_chat_page(L, SS().storage,
                          channel ? channel_msg_path(SS().prefix, name)
                                  : dm_msg_path(SS().prefix, name),
                          mode, cursor, count, me);
}

int push_chat_page_channel(lua_State* L, const char* ch_name, int mode,
                           uint32_t cursor, int count) {
    return push_chat_page(L, true, ch_name, mode, cursor, count, nullptr);
}

int push_chat_page_dm(lua_State* L, const char* peer, int mode,
                      uint32_t cursor, int count) {
    return push_chat_page(L, false, peer, mode, cursor, count, nullptr);
}

int lookup_persisted_paths(lua_State* L, const char* hash_hex,
                           const char* ch_name, const char* peer) {
    lua_newtable(L);
    if (!SS().storage || strlen(hash_hex) != MSTORE_HASH_SIZE * 2) return 1;

    String fpath;
    if (ch_name && ch_name[0]) {
        fpath = channel_msg_path(SS().prefix, ch_name);
    } else if (peer && peer[0]) {
        fpath = dm_msg_path(SS().prefix, peer);
    } else {
        return 1;
    }

    bool is_sd = (SS().storage != &LittleFS);
    wb_flush_path(SS().storage, fpath);                      // queued records first
    wb_flush_path(SS().storage, paths_sidecar_for(fpath));
    if (is_sd) sd_spi_take();

    int rpath_idx = 1;

    // 1) The inline first route: scan the message log for this hash's record and
    //    read its rpath= line. Block-buffered (BlockLineReader) and yields every
    //    100 lines, so even a large log scanned to its end can't starve the UI
    //    thread's watchdog.
    File f = SS().storage->open(fpath.c_str(), "r");
    if (f) {
        char target[6 + MSTORE_HASH_SIZE * 2 + 1];
        snprintf(target, sizeof(target), "hash=%s", hash_hex);
        BlockLineReader lr(&f);
        char line[256];
        bool found_hash = false;
        int line_count = 0, len;
        while ((len = lr.next(line, sizeof(line))) >= 0) {
            if (len == 0) continue;
            if (is_sd && ++line_count % 100 == 0) {
                sd_spi_release(); vTaskDelay(1); sd_spi_take();
            }
            if (found_hash) {
                if (len == 3 && line[0] == '-' && line[1] == '-' && line[2] == '-')
                    break;  // end of matching record
                if (strncmp(line, "rpath=", 6) == 0) {
                    ObservedPath rp;
                    char rval[256];
                    strncpy(rval, line + 6, sizeof(rval) - 1);
                    rval[sizeof(rval) - 1] = '\0';
                    if (parse_rpath_value(rval, rp) && !route_is_filler(rp)) {
                        push_one_rpath_entry(L, rp);
                        lua_rawseti(L, -2, rpath_idx++);
                    }
                }
            } else if (strcmp(line, target) == 0) {
                found_hash = true;
            }
        }
        f.close();
    }

    // 2) Extra routes from the .paths sidecar (where repeats heard via new routes
    //    are now recorded). Each line is "<hash_hex> <pathhex>;snr;rssi;direct";
    //    pick the ones keyed by this hash. Yields on the same cadence.
    String spath = paths_sidecar_for(fpath);
    if (SS().storage->exists(spath.c_str())) {
        File sf = SS().storage->open(spath.c_str(), "r");
        if (sf) {
            size_t hlen = strlen(hash_hex);
            BlockLineReader lr(&sf);
            char sline[256];
            int slc = 0, slen;
            while ((slen = lr.next(sline, sizeof(sline))) >= 0) {
                if (slen == 0) continue;
                if (is_sd && ++slc % 100 == 0) {
                    sd_spi_release(); vTaskDelay(1); sd_spi_take();
                }
                // Match "<hash_hex> ..." (our hash, then a single space).
                if ((size_t)slen <= hlen || sline[hlen] != ' ') continue;
                if (strncmp(sline, hash_hex, hlen) != 0) continue;
                ObservedPath rp;
                if (parse_rpath_value(sline + hlen + 1, rp)) {
                    push_one_rpath_entry(L, rp);
                    lua_rawseti(L, -2, rpath_idx++);
                }
            }
            sf.close();
        }
    }

    if (is_sd) sd_spi_release();
    return 1;
}

}  // namespace mstore
