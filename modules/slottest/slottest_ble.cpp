// slottest_ble.cpp — the BLE slot's test protocol,
// slottest.bleproto[.rv32].elf (README.md). start() asks for the slot's own
// task and opens nothing; the binding opens and closes the scan or the
// central, and stop() closes whichever is open. Its Lua binding
// _slottest_ble(cmd, ...) runs one command against the BLE slot's host API
// (ble_proto_abi.h, version 3) and returns what it gave. loop() counts, and
// takes the central's events into the module's own ring, with the time from
// the stack's delivery to the take (the report delay on the slot task).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "ble_proto_abi.h"
#include "slottest.h"

static const BleHostApi* H = nullptr;
static bool     s_started = false;   // start() returned true
static uint32_t s_loops = 0;         // loop() calls since init()
static bool     s_scan = false;      // the binding opened the scan
static bool     s_central = false;   // the binding opened the central

// The host's report ring holds 64 reports (ble_proto_abi.h scan_read); one
// "read" takes at most that many.
#define ST_RING 64
static BleAdvReport s_reports[ST_RING];

// The central's events as loop() took them: a ring of 64, the newest kept.
// taken: millis32 when loop() took the event.
#define ST_EVENTS 64
struct StEvent {
    BleEvent ev;
    uint32_t taken;
};
static StEvent  s_events[ST_EVENTS];
static int      s_ev_head = 0;
static int      s_ev_count = 0;
static uint32_t s_ev_lost = 0;       // events replaced in s_events

// Delay of NOTIFY events, stack delivery to loop() take, in ms.
static uint32_t s_dl_n = 0, s_dl_max = 0, s_dl_sum = 0, s_dl_over10 = 0;

static BleGattEntry s_table[BLE_GATT_ENTRIES];
static uint8_t      s_value[BLE_GATT_VALUE_MAX];
static BleBond      s_bonds[16];

// The address as written out: addr[5] first (addr[0] is the least
// significant byte, ble_proto_abi.h). out: 18 bytes.
static void st_addr(const uint8_t* a, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        const uint8_t b = a[5 - i];
        out[3 * i]     = kDigits[b >> 4];
        out[3 * i + 1] = kDigits[b & 0x0F];
        out[3 * i + 2] = (i < 5) ? ':' : '\0';
    }
}

static int st_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Argument arg as "AA:BB:CC:DD:EE:FF" into out[6] (out[0] least
// significant); anything else raises a Lua error.
static void st_addr_arg(lua_State* L, int arg, uint8_t* out) {
    size_t len = 0;
    const char* t = luaL_checklstring(L, arg, &len);
    bool ok = len == 17;
    for (int i = 0; i < 6 && ok; i++) {
        const int hi = st_hexval(t[3 * i]);
        const int lo = st_hexval(t[3 * i + 1]);
        ok = hi >= 0 && lo >= 0 && (i == 5 || t[3 * i + 2] == ':');
        if (ok) out[5 - i] = (uint8_t)(hi * 16 + lo);
    }
    if (!ok) luaL_error(L, "address: AA:BB:CC:DD:EE:FF expected");
}

// Argument arg as a hex string into out (at most max bytes); the byte count.
static int st_hex_arg(lua_State* L, int arg, uint8_t* out, int max) {
    size_t len = 0;
    const char* t = luaL_checklstring(L, arg, &len);
    if (len % 2 != 0 || (int)(len / 2) > max) luaL_error(L, "data: an even count of hex digits, at most %d bytes", max);
    for (size_t i = 0; i < len / 2; i++) {
        const int hi = st_hexval(t[2 * i]);
        const int lo = st_hexval(t[2 * i + 1]);
        if (hi < 0 || lo < 0) luaL_error(L, "data: hex digits expected");
        out[i] = (uint8_t)(hi * 16 + lo);
    }
    return (int)(len / 2);
}

static int st_link_arg(lua_State* L, int arg) {
    return (int)st_int_arg(L, arg, true, 0, 0, BLE_LINKS_MAX - 1, "link");
}

// The central's events into s_events (called from loop()).
static void st_take_events(void) {
    BleEvent batch[8];
    for (;;) {
        const int n = H->event_read(batch, 8);
        if (n <= 0) return;
        const uint32_t now = H->host.millis32();
        for (int i = 0; i < n; i++) {
            if (batch[i].kind == BLE_EV_NOTIFY) {
                const uint32_t d = now - batch[i].ms;
                s_dl_n++;
                s_dl_sum += d;
                if (d > s_dl_max) s_dl_max = d;
                if (d > 10) s_dl_over10++;
            }
            if (s_ev_count == ST_EVENTS) {
                s_ev_count--;
                s_ev_lost++;
            }
            s_events[s_ev_head].ev = batch[i];
            s_events[s_ev_head].taken = now;
            s_ev_head = (s_ev_head + 1) % ST_EVENTS;
            s_ev_count++;
        }
        if (n < 8) return;
    }
}

// ── The binding ─────────────────────────────────────────────────────────────
// _slottest_ble(cmd, ...): README.md lists every command.
static int st_lua(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const char* cmd = luaL_checklstring(L, 1, nullptr);
    const int common = st_common_cmd(L, cmd, "ble", BLE_PROTO_ABI_VERSION, s_started, s_loops);
    if (common >= 0) return common;

    // ── Ownership of the stack ──
    if (strcmp(cmd, "scan_open") == 0) {
        s_scan = H->scan_open();
        lua_pushboolean(L, s_scan ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "scan_close") == 0) {
        H->scan_close();
        s_scan = false;
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "central_open") == 0) {
        s_central = H->central_open();
        lua_pushboolean(L, s_central ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "central_close") == 0) {
        H->central_close();
        s_central = false;
        lua_pushboolean(L, 1);
        return 1;
    }

    // ── The scan (also while the central is open) ──
    if (strcmp(cmd, "start") == 0) {
        const bool active = st_bool_arg(L, 2, "start: active");
        const lua_Integer interval = st_int_arg(L, 3, false, 0, 0, 65535, "start: interval_ms");
        const lua_Integer window = st_int_arg(L, 4, false, 0, 0, 65535, "start: window_ms");
        lua_pushboolean(L, H->scan_start(active, (uint16_t)interval, (uint16_t)window) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "stop") == 0) {
        H->scan_stop();
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "read") == 0) {
        const int max = (int)st_int_arg(L, 2, false, ST_RING, 1, ST_RING, "read: max");
        const int n = H->scan_read(s_reports, max);
        lua_createtable(L, n > 0 ? n : 0, 0);
        for (int i = 0; i < n; i++) {
            const BleAdvReport* r = &s_reports[i];
            char addr[18];
            char data[2 * sizeof(r->data) + 1];
            const int len = r->data_len <= (int)sizeof(r->data) ? r->data_len : (int)sizeof(r->data);
            st_addr(r->addr, addr);
            st_hex(r->data, len, data);
            lua_createtable(L, 0, 6);
            st_set_str(L, "addr", addr);
            st_set_int(L, "type", (lua_Integer)r->addr_type);
            st_set_int(L, "rssi", (lua_Integer)r->rssi);
            st_set_int(L, "adv", (lua_Integer)r->adv_type);
            st_set_str(L, "data", data);
            st_set_int(L, "ms", (lua_Integer)r->ms);
            lua_rawseti(L, -2, i + 1);
        }
        return 1;
    }

    // ── Links ──
    if (strcmp(cmd, "connect") == 0) {
        uint8_t a[6];
        st_addr_arg(L, 2, a);
        const lua_Integer type = st_int_arg(L, 3, true, 0, 0, 3, "connect: type");
        const lua_Integer tmo = st_int_arg(L, 4, false, 0, 0, 60000, "connect: timeout_ms");
        lua_pushinteger(L, (lua_Integer)H->link_connect(a, (uint8_t)type, (uint32_t)tmo));
        return 1;
    }
    if (strcmp(cmd, "disconnect") == 0) {
        H->link_disconnect(st_link_arg(L, 2));
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "link") == 0) {
        BleLinkInfo li;
        if (!H->link_info(st_link_arg(L, 2), &li)) return st_fail(L, "link_info refused");
        char a[18], ida[18];
        st_addr(li.addr, a);
        st_addr(li.id_addr, ida);
        lua_createtable(L, 0, 12);
        st_set_int(L, "state", (lua_Integer)li.state);
        st_set_str(L, "addr", a);
        st_set_int(L, "type", (lua_Integer)li.addr_type);
        st_set_str(L, "id_addr", ida);
        st_set_int(L, "id_type", (lua_Integer)li.id_addr_type);
        st_set_bool(L, "encrypted", li.encrypted);
        st_set_bool(L, "authenticated", li.authenticated);
        st_set_bool(L, "bonded", li.bonded);
        st_set_int(L, "interval", (lua_Integer)li.interval);
        st_set_int(L, "latency", (lua_Integer)li.latency);
        st_set_int(L, "timeout", (lua_Integer)li.timeout);
        st_set_int(L, "mtu", (lua_Integer)li.mtu);
        return 1;
    }
    if (strcmp(cmd, "secure") == 0) {
        lua_pushboolean(L, H->link_secure(st_link_arg(L, 2)) ? 1 : 0);
        return 1;
    }

    // ── Bonds ──
    if (strcmp(cmd, "bonds") == 0) {
        const int n = H->bond_list(s_bonds, 16);
        if (n < 0) return st_fail(L, "bond_list refused");
        lua_createtable(L, n, 0);
        for (int i = 0; i < n; i++) {
            char a[18];
            st_addr(s_bonds[i].addr, a);
            lua_createtable(L, 0, 5);
            st_set_str(L, "addr", a);
            st_set_int(L, "type", (lua_Integer)s_bonds[i].addr_type);
            st_set_str(L, "owner", s_bonds[i].owner);
            st_set_str(L, "label", s_bonds[i].label);
            st_set_bool(L, "connected", s_bonds[i].connected);
            lua_rawseti(L, -2, i + 1);
        }
        return 1;
    }
    if (strcmp(cmd, "label") == 0) {
        uint8_t a[6];
        st_addr_arg(L, 2, a);
        const lua_Integer type = st_int_arg(L, 3, true, 0, 0, 3, "label: type");
        const char* text = luaL_checklstring(L, 4, nullptr);
        lua_pushboolean(L, H->bond_label(a, (uint8_t)type, text) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "forget") == 0) {
        uint8_t a[6];
        st_addr_arg(L, 2, a);
        const lua_Integer type = st_int_arg(L, 3, true, 0, 0, 3, "forget: type");
        lua_pushboolean(L, H->bond_delete(a, (uint8_t)type) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "capacity") == 0) {
        lua_pushinteger(L, (lua_Integer)H->bond_capacity());
        return 1;
    }

    // ── GATT ──
    if (strcmp(cmd, "discover") == 0) {
        const int link = st_link_arg(L, 2);
        uint16_t uuids[8];
        int n = lua_gettop(L) - 2;
        if (n > 8) return luaL_error(L, "discover: at most 8 service UUIDs");
        for (int i = 0; i < n; i++)
            uuids[i] = (uint16_t)st_int_arg(L, 3 + i, true, 0, 1, 0xFFFF, "discover: uuid16");
        lua_pushboolean(L, H->gatt_discover(link, uuids, n) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "table") == 0) {
        const int n = H->gatt_table(st_link_arg(L, 2), s_table, BLE_GATT_ENTRIES);
        lua_createtable(L, n, 0);
        for (int i = 0; i < n; i++) {
            const BleGattEntry* e = &s_table[i];
            char uuid[33];
            // Most significant byte first, as UUIDs are written.
            uint8_t be[16];
            for (int k = 0; k < e->uuid_len; k++) be[k] = e->uuid[e->uuid_len - 1 - k];
            st_hex(be, e->uuid_len, uuid);
            lua_createtable(L, 0, 6);
            st_set_int(L, "kind", (lua_Integer)e->kind);
            st_set_int(L, "parent", e->parent == 0xFF ? -1 : (lua_Integer)e->parent + 1);
            st_set_int(L, "props", (lua_Integer)e->props);
            st_set_str(L, "uuid", uuid);
            st_set_int(L, "handle", (lua_Integer)e->handle);
            st_set_int(L, "end", (lua_Integer)e->end_handle);
            lua_rawseti(L, -2, i + 1);
        }
        return 1;
    }
    if (strcmp(cmd, "gread") == 0) {
        const int link = st_link_arg(L, 2);
        const lua_Integer h = st_int_arg(L, 3, true, 0, 1, 0xFFFF, "gread: handle");
        lua_pushboolean(L, H->gatt_read(link, (uint16_t)h) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "value") == 0) {
        const int n = H->gatt_value(st_link_arg(L, 2), s_value, BLE_GATT_VALUE_MAX);
        static char hex[2 * BLE_GATT_VALUE_MAX + 1];
        st_hex(s_value, n, hex);
        lua_pushstring(L, hex);
        return 1;
    }
    if (strcmp(cmd, "write") == 0) {
        const int link = st_link_arg(L, 2);
        const lua_Integer h = st_int_arg(L, 3, true, 0, 1, 0xFFFF, "write: handle");
        const int n = st_hex_arg(L, 4, s_value, BLE_GATT_VALUE_MAX);
        const bool rsp = lua_gettop(L) >= 5 ? st_bool_arg(L, 5, "write: with_response") : true;
        lua_pushboolean(L, H->gatt_write(link, (uint16_t)h, s_value, n, rsp) ? 1 : 0);
        return 1;
    }

    // ── Input sockets (ProtoInput) ──
    if (strcmp(cmd, "in_held") == 0) {
        // "in_held" [, code, ...]: these character codes held now (none = nothing).
        static bool held[128];
        memset(held, 0, sizeof(held));
        int n = 0;
        for (int a = 2; a <= lua_gettop(L); a++) {
            const lua_Integer c = st_int_arg(L, a, true, 0, 1, 127, "in_held: code");
            if (!held[c]) n++;
            held[c] = true;
        }
        H->input->set_held(held, n);
        lua_pushinteger(L, n);
        return 1;
    }
    if (strcmp(cmd, "in_key") == 0) {
        const lua_Integer c = st_int_arg(L, 2, true, 0, 0, 255, "in_key: code");
        H->input->key((uint8_t)c, st_bool_arg(L, 3, "in_key: pressed"));
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "in_nav") == 0) {
        H->input->nav((int)st_int_arg(L, 2, false, 0, 0, 100, "in_nav: up"),
                      (int)st_int_arg(L, 3, false, 0, 0, 100, "in_nav: down"),
                      (int)st_int_arg(L, 4, false, 0, 0, 100, "in_nav: left"),
                      (int)st_int_arg(L, 5, false, 0, 0, 100, "in_nav: right"),
                      (int)st_int_arg(L, 6, false, 0, 0, 100, "in_nav: click"));
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "in_kbd_nav") == 0) {
        H->input->kbd_nav((int)st_int_arg(L, 2, false, 0, 0, 100, "in_kbd_nav: up"),
                          (int)st_int_arg(L, 3, false, 0, 0, 100, "in_kbd_nav: down"),
                          (int)st_int_arg(L, 4, false, 0, 0, 100, "in_kbd_nav: left"),
                          (int)st_int_arg(L, 5, false, 0, 0, 100, "in_kbd_nav: right"));
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "in_pointer") == 0) {
        H->input->pointer((int)st_int_arg(L, 2, false, 0, -1000, 1000, "in_pointer: dx"),
                          (int)st_int_arg(L, 3, false, 0, -1000, 1000, "in_pointer: dy"),
                          (int)st_int_arg(L, 4, false, 0, -100, 100, "in_pointer: wheel"),
                          (uint32_t)st_int_arg(L, 5, false, 0, 0, 7, "in_pointer: buttons"));
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "in_mods") == 0) {
        H->input->mods((uint32_t)st_int_arg(L, 2, true, 0, 0, 15, "in_mods: levels"));
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "in_active") == 0) {
        lua_pushboolean(L, H->input->module_active() ? 1 : 0);
        return 1;
    }

    // ── Events, as loop() took them ──
    if (strcmp(cmd, "events") == 0) {
        const int max = (int)st_int_arg(L, 2, false, ST_EVENTS, 1, ST_EVENTS, "events: max");
        const int n = s_ev_count < max ? s_ev_count : max;
        lua_createtable(L, n, 0);
        for (int i = 0; i < n; i++) {
            const int at = (s_ev_head - s_ev_count + ST_EVENTS) % ST_EVENTS;
            const StEvent* se = &s_events[at];
            s_ev_count--;
            char data[2 * BLE_EVENT_DATA + 1];
            st_hex(se->ev.data, se->ev.len <= BLE_EVENT_DATA ? se->ev.len : BLE_EVENT_DATA, data);
            lua_createtable(L, 0, 8);
            st_set_int(L, "kind", (lua_Integer)se->ev.kind);
            st_set_int(L, "link", (lua_Integer)se->ev.link);
            st_set_int(L, "handle", (lua_Integer)se->ev.handle);
            st_set_int(L, "status", (lua_Integer)se->ev.status);
            st_set_int(L, "value", (lua_Integer)se->ev.value);
            st_set_int(L, "ms", (lua_Integer)se->ev.ms);
            st_set_int(L, "delay", (lua_Integer)(se->taken - se->ev.ms));
            st_set_str(L, "data", data);
            lua_rawseti(L, -2, i + 1);
        }
        return 1;
    }
    if (strcmp(cmd, "delay") == 0) {
        lua_createtable(L, 0, 5);
        st_set_int(L, "n", (lua_Integer)s_dl_n);
        st_set_int(L, "max", (lua_Integer)s_dl_max);
        st_set_int(L, "sum", (lua_Integer)s_dl_sum);
        st_set_int(L, "over10", (lua_Integer)s_dl_over10);
        st_set_int(L, "lost", (lua_Integer)s_ev_lost);
        if (lua_gettop(L) >= 2 && lua_toboolean(L, 2)) {
            s_dl_n = s_dl_max = s_dl_sum = s_dl_over10 = 0;
            s_ev_lost = 0;
        }
        return 1;
    }
    return st_unknown_cmd(L, cmd, "ble");
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool st_init(const void* host, const char* dir) {
    (void)dir;
    const BleHostApi* h = (const BleHostApi*)host;
    if (!h || h->host.abi < BLE_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_loops = 0;
    s_scan = false;
    s_central = false;
    s_ev_head = s_ev_count = 0;
    s_ev_lost = 0;
    s_dl_n = s_dl_max = s_dl_sum = s_dl_over10 = 0;
    H->host.log("slottest: init");
    return true;
}

// The slot's own task: loop() runs there (ble_proto_abi.h own_task).
static bool st_start(void) {
    if (!H->own_task(true)) {
        H->host.log("slottest: own_task refused");
        return false;
    }
    s_started = true;
    H->host.log("slottest: started on the slot task, nothing open");
    return true;
}

static void st_loop(void) {
    s_loops++;
    if (s_central) st_take_events();
}

// ble_proto_abi.h: a protocol that opened the scan or the central closes
// it in stop(); the stack goes down and its RAM is freed.
static void st_stop(void) {
    s_started = false;
    if (s_scan) H->scan_close();
    if (s_central) H->central_close();
    s_scan = false;
    s_central = false;
}

static void st_lua_open(void* L) {
    H->host.lua_bind(L, "_slottest_ble", st_lua);
}

extern "C" const BleProtoOps bleproto_ops = {
    BLE_PROTO_ABI_VERSION,
    SLOTTEST_ID,
    SLOTTEST_NAME,
    nullptr,            // needs: none
    st_init,
    st_start,
    st_loop,
    st_stop,
    nullptr,            // flush: nothing to persist
    st_lua_open,
    nullptr,            // lua_close: no reference to a Lua state is kept
    nullptr,            // lua_tick
};
