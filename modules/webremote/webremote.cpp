// webremote.cpp — the Web Remote plugin (plugin ABI 4, resident): the
// device's screen and input in a web browser on the local network.
//
// The app (Tools > Web Remote) hands over its settings with commands and
// starts the service. The plugin then:
//  - serves the app's page files (index.html, app.js, style.css, read into
//    PSRAM at the start, so the card is not touched while it runs) over
//    HTTP on the port the app gave;
//  - takes one viewer at a time on /ws (RFC 6455 WebSocket): a 16-byte
//    random challenge, the page answers with HMAC-SHA256(PIN, challenge),
//    five wrong answers in a row lock the remote for 60 s; a second viewer
//    gets "busy";
//  - sends the logged-in viewer the screen copy (plugin_abi.h screen calls):
//    the changed rows as bands of at most 64 rows, each a PNG of the
//    firmware's encoder (png_encode) in the picture mode the app set; a
//    band is made only once the one before is handed to the socket, so a
//    slow link sends what has changed by then (latest wins);
//  - turns the viewer's keys (HID keyboard reports, through src/hid/
//    hid_kbd.h's translation into the input calls), touch points and
//    wheel (a spot, then the notches) into the device's input;
//  - holds auto standby off while a viewer is logged in, and posts a
//    notice ("Web Remote: viewer <address>") when one logs in;
//  - with the full-speed setting, holds WiFi awake (api->awake: modem sleep
//    off) while a viewer is logged in; the firmware lets it go while
//    Bluetooth runs, and the status line says which applies.
//
// The wire (binary WebSocket messages, the first byte the type, numbers
// little-endian; the page's app.js has the same table):
//   device -> page
//     01 challenge: nonce[16], wrong (1 after a wrong answer), tries left
//     02 hello:     w u16, h u16, generation u32, picture u8, fw u16,
//                   board length u8, board
//     03 rect:      x u16, y u16, w u16, h u16, mode u8 (PLUGIN_PNG_*;
//                   the half modes' PNG is w/2 x h/2), then the PNG
//     04 sync:      w u16, h u16, generation u32 (a new picture: clear)
//     05 bye:       why (text)
//     06 pong
//     07 field:     selected (0 no text field, 1 with its text, 2 its text
//                   stays on the device), id u16, then the selected text
//                   field's text (UTF-8) for the page's text box; sent at
//                   the login and at each change
//     08 field at:  the field's id u16, then its place on the screen: x1, y1,
//                   x2, y2 s16; after each field message, and when it moves
//   page -> device
//     11 auth:      HMAC-SHA256(PIN, nonce)[32]
//     12 keys:      modifier byte, count, the usages held (at most 16)
//     13 touch:     count (0 to 2), then x u16, y u16 each
//     14 wheel:     x u16, y u16, notches s8 (> 0 away from the user)
//     15 ping
//     16 text:      characters to type (ASCII, US layout; '\n' is Enter,
//                   '\b' Backspace), each pressed and released here
//     17 hold:      modifier byte, usage, ms u16: one key held that long
//                   here (the home chord: Alt + Backspace for 1.6 s)
//     18 field set: flags (1 first chunk, 2 last chunk), the field's id
//                   u16, then a chunk of the text that replaces the
//                   field's (UTF-8, kFieldMax bytes in all)
//     19 lifted:    a phone's finger left the picture: an on-screen keyboard
//                   it opened on the device closes (the phone has its own)
// Keys and touches are applied through a queue that keeps each state at
// least 40 ms (input pacing, below), so text and holds are timed here, not
// by the network.
//
// App commands (_plugin_write("webremote", ...)), each answered with one
// result line:
//   start <port>|<picture>|<fw level>|<PIN>|<board>|<the app's folder>|<awake>
//          -> "started" | "error <why>": the settings and the start in one
//             command (the app writes it at once, also at boot);
//             picture = auto, sharp, fast or fastest; awake = 1 for full
//             WiFi speed while viewing, 0 for not
//   pin <PIN>         -> "ok": the next login's PIN
//   picture <picture> -> "ok": from the next rect on
//   awake 0|1         -> "ok": at once, also for the viewer logged in
//   status            -> the status line
//   field -           (no answer) no text field is selected
//   field <id> -      (no answer) one is, and its text stays with the app
//   field <id> <first><last> <bytes>
//                     (no answer) the selected text field's text in chunks
//                     (first and last are 0 or 1); the app's service.lua
//                     watches the focus and sends it at each change
//   at <id> <x1> <y1> <x2> <y2>
//                     (no answer) that field's place on the screen
// Unloading the plugin (_plugin_unload) stops the service: the viewer gets
// "bye stopped".
// Results the worker publishes on its own (events only: a closed app's
// queue fills and drops them): "listening <address> <port>", "viewer
// <address>", "viewer gone <why>", "locked", "error <why>". Also "set <id>
// <first><last> <bytes>": the page's text for field <id>, in chunks the app
// puts into the field, and "lifted": a phone's finger left the picture (not
// in a game); these are kept until the queue takes them. The status line
// (_plugin_status) says what runs now, with the viewer's rects/s and KB/s.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "plugin_abi.h"
#include "hid_kbd.h"
#include "wr_crypto.h"

namespace {

const PluginHostApi* api;

// ── Limits ───────────────────────────────────────────────────────────────────

constexpr int      kConns      = 3;        // sockets besides the listener (the host gives 4)
constexpr int      kReqMax     = 1024;     // an HTTP request's head
constexpr int      kHeadMax    = 384;      // a response's head
constexpr int      kWsInMax    = 256;      // one WebSocket message from the page
constexpr int      kMaxRows    = 1024;     // screen heights this plugin takes
constexpr int      kBandRows   = 64;       // rows of one rect at most
constexpr int      kBandGap    = 8;        // unchanged rows a band may carry between changed ones
constexpr int      kMaxTries   = 5;        // wrong answers before the lock
constexpr uint32_t kLockMs     = 60000;
constexpr uint32_t kRequestMs  = 10000;    // an HTTP connection that sends no full request
constexpr uint32_t kStatsMs    = 2000;
constexpr uint32_t kRelistenMs = 5000;     // after a listen that failed
constexpr uint32_t kTxSmall    = 1024;     // the send queue before the login
constexpr uint32_t kBounce     = 1024;     // needs.blocks[0]: internal RAM for file_read
constexpr uint32_t kFieldMax   = 4000;     // a text field's text, in bytes
constexpr uint32_t kSetChunk   = 960;      // of a "set" result (PLUGIN_RESULT_MAX 1024)

enum : uint8_t {
    MSG_CHALLENGE = 0x01, MSG_HELLO = 0x02, MSG_RECT = 0x03, MSG_SYNC = 0x04,
    MSG_BYE = 0x05, MSG_PONG = 0x06, MSG_FIELD = 0x07, MSG_FIELD_AT = 0x08,
    MSG_AUTH = 0x11, MSG_KEYS = 0x12, MSG_TOUCH = 0x13, MSG_WHEEL = 0x14, MSG_PING = 0x15,
    MSG_TEXT = 0x16, MSG_HOLD = 0x17, MSG_FIELD_SET = 0x18, MSG_LIFTED = 0x19,
};

enum { PIC_AUTO = 0, PIC_SHARP, PIC_FAST, PIC_FASTEST };

// ── Settings ─────────────────────────────────────────────────────────────────

char pin[17];
int  port = 80;
int  picture = PIC_AUTO;
int  fw_level = 0;
char board[32] = "Meshpunk";
char dir[160];
// Full WiFi speed while viewing: the plugin holds a keep-awake (api->awake)
// while a viewer is logged in; the firmware lets it go while Bluetooth runs.
bool awake_on = false;     // the setting
bool awake_held = false;   // the keep-awake is held now

// ── Page files ───────────────────────────────────────────────────────────────

struct PageFile {
    const char* name;
    const char* type;
    uint8_t*    data;     // PSRAM (psram_alloc), nullptr until loaded
    uint32_t    len;
};

PageFile page[] = {
    { "index.html", "text/html; charset=utf-8",       nullptr, 0 },
    { "app.js",     "text/javascript; charset=utf-8", nullptr, 0 },
    { "style.css",  "text/css; charset=utf-8",        nullptr, 0 },
};
constexpr int kPageFiles = sizeof(page) / sizeof(page[0]);

uint8_t* bounce;   // needs.blocks[0]

// ── Status ───────────────────────────────────────────────────────────────────

// The status line, written by the worker into the buffer status() is not
// reading, then flipped: status() runs on the Lua task.
char         status_buf[2][PLUGIN_STATUS_MAX];
volatile int status_cur;

void set_status(const char* fmt, ...) {
    const int next = status_cur ^ 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(status_buf[next], PLUGIN_STATUS_MAX, fmt, ap);
    va_end(ap);
    status_cur = next;
}

// A result for the app; dropped when its queue is full (the app is closed).
void publishf(const char* fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    api->publish(line, (uint32_t)strlen(line));
}

void dotted(unsigned ip, char* out, size_t cap) {
    snprintf(out, cap, "%u.%u.%u.%u", (ip >> 24) & 255u, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u);
}

// ── Connections ──────────────────────────────────────────────────────────────

enum { C_FREE = 0, C_REQUEST, C_SENDING, C_WS };

struct Conn {
    int            state;
    int            sock;
    unsigned       ip;
    uint32_t       t0;               // accepted at
    char           req[kReqMax + 1];
    int            reqlen;
    char           head[kHeadMax];   // C_SENDING: the response head
    int            headlen, headoff;
    const uint8_t* body;             // C_SENDING: the file after the head
    uint32_t       bodylen, bodyoff;
};

Conn     conns[kConns];
int      lsock = -1;
bool     started;
uint32_t listen_retry_ms;

// The viewer: the one C_WS connection.
Conn*    viewer;
bool     authed;
uint8_t  nonce[16];
int      tries;
uint32_t locked_until;       // 0 = not locked
uint8_t  rx[kWsInMax + 14];  // the page's frame being read
int      rxlen;
uint8_t* tx;                 // the send queue: PSRAM
uint32_t txcap, txoff, txlen;
uint8_t  tx_small[kTxSmall]; // the queue before the login

// The screen: the copy's size and generation, the rows marked since they
// were last sent (x0 = 0xFFFF: not marked).
bool     reader;
uint16_t sw, sh;
uint32_t sgen;
uint16_t mark_x0[kMaxRows], mark_x1[kMaxRows];
int      marked;
int      next_row;   // where the next band's search starts: below the last band sent

// Input.
bool     input;
HidKbd   kbd;

// Stats, for the status line while a viewer is logged in.
uint32_t stats_t0, stats_rects, stats_bytes;
char     viewer_ip[16];

// The device's selected text field, as the app reports it ("field"
// commands): its text for the page's text box (field_hidden: the app keeps
// the text). field_whole is false while its chunks still come in; field_news
// = the viewer has not been sent it.
char     field[kFieldMax];
uint32_t field_len;
uint16_t field_id;
bool     field_on, field_hidden, field_whole, field_news;

// That field's place on the screen ("at" commands): x1, y1, x2, y2; at_news =
// the viewer has not been sent it. It goes out after its field message.
int16_t  field_at[4];
uint16_t at_id;
bool     at_news;

// The page's text for that field (MSG_FIELD_SET chunks), then on its way to
// the app as "set" results from set_sent on.
char     set_buf[kFieldMax];
uint32_t set_len, set_sent;
uint16_t set_id;
bool     set_open, set_ready;
bool     lifted_news;   // MSG_LIFTED, on its way to the app as "lifted"

void conn_close(Conn* c) {
    if (c->state != C_FREE) api->net_close(c->sock);
    c->state = C_FREE;
    c->sock = -1;
}

// ── The keyboard's sink: hid_kbd.h's translation into the input calls ───────

void sink_key(void*, uint8_t code, bool pressed)                   { api->input_key(code, pressed); }
void sink_held(void*, const bool held[128], int n)                 { api->input_set_held(held, n); }
void sink_nav(void*, int u, int d, int l, int r, int c)            { api->input_nav(u, d, l, r, c); }
void sink_pointer(void*, int dx, int dy, int wheel, uint32_t b)    { api->input_pointer(dx, dy, wheel, b); }
bool sink_module_active(void*)                                     { return api->input_module_active(); }
uint32_t sink_ticks(void*)                                         { return api->ticks_ms(); }
void sink_kbd_nav(void*, int u, int d, int l, int r)               { api->input_kbd_nav(u, d, l, r); }
void sink_mods(void*, uint32_t levels)                             { api->input_mods(levels); }

const HidSink kSink = {
    nullptr, sink_key, sink_held, sink_nav, sink_pointer, sink_module_active, sink_ticks,
    nullptr, nullptr, sink_kbd_nav, sink_mods,
};

// ── Input pacing ─────────────────────────────────────────────────────────────
// The page's messages can reach the device in bursts: while the WiFi radio
// sleeps between beacons (modem sleep, in force whenever Bluetooth is up) a
// key pressed and released 60 ms apart in the browser comes in one packet.
// The UI reads the held keys and the touch points once per refresh
// (LV_DEF_REFR_PERIOD, 16 ms), and LVGL takes one key per read, so a press
// and its release applied in one pass are never seen. Every key and touch
// state therefore goes through this queue and stays applied at least its
// hold (kStepMs, or a hold message's) before the next one is.

constexpr int      kQueue  = 600;   // states waiting: a text message's 255 characters make 510
constexpr uint32_t kStepMs = 40;    // over two UI reads

enum : uint8_t { IN_KEYS = 0, IN_TOUCH };

struct InputState {
    uint8_t  kind;                // IN_*
    uint8_t  n;                   // keys held, or touch points
    uint8_t  mods;                // IN_KEYS: the modifier byte
    bool     move;                // IN_TOUCH: the points before it were as many (a move)
    uint16_t hold;                // ms it stays applied before the next state
    uint8_t  keys[HID_KBD_KEYS];  // IN_KEYS: the usages held
    int16_t  x[2], y[2];          // IN_TOUCH
};

InputState queue[kQueue];
int        q_head, q_len;
uint32_t   q_next_ms;             // the next state applies from then on
int        q_touch_n;             // points of the last touch state queued

void queue_clear() {
    q_head = q_len = 0;
    q_touch_n = 0;
}

// The next free entry, or nullptr when the queue is full: then it is emptied
// and everything released (a key whose release was dropped would stay held).
InputState* queue_push() {
    if (q_len == kQueue) {
        api->log("input queue full: %d states dropped, keys and touches released", q_len);
        queue_clear();
        hid_kbd_release_all(&kbd, &kSink);
        api->input_touch(0, nullptr, nullptr);
        return nullptr;
    }
    InputState* s = &queue[(q_head + q_len) % kQueue];
    q_len++;
    memset(s, 0, sizeof(*s));
    s->hold = kStepMs;
    return s;
}

void queue_keys(uint8_t mods, const uint8_t* keys, int n, uint32_t hold) {
    InputState* s = queue_push();
    if (!s) return;
    s->kind = IN_KEYS;
    s->mods = mods;
    s->n = (uint8_t)n;
    if (n) memcpy(s->keys, keys, (size_t)n);
    s->hold = (uint16_t)hold;
}

// A move replaces a move still waiting at the queue's end: only the newest
// spot matters. A touch that starts or ends a point always queues.
void queue_touch(int n, const int16_t* xs, const int16_t* ys) {
    const bool move = n > 0 && n == q_touch_n;
    q_touch_n = n;
    InputState* s = nullptr;
    if (move && q_len) {
        InputState* tail = &queue[(q_head + q_len - 1) % kQueue];
        if (tail->kind == IN_TOUCH && tail->move) s = tail;
    }
    if (!s) {
        s = queue_push();
        if (!s) return;
    }
    s->kind = IN_TOUCH;
    s->n = (uint8_t)n;
    s->move = move;
    for (int i = 0; i < n; i++) {
        s->x[i] = xs[i];
        s->y[i] = ys[i];
    }
}

// The next state, when the one before has been applied for its hold.
void queue_step() {
    const uint32_t now = api->ticks_ms();
    if (!q_len || (int32_t)(now - q_next_ms) < 0) return;
    const InputState& s = queue[q_head];
    if (s.kind == IN_KEYS) hid_kbd_report(&kbd, s.mods, s.keys, s.n, &kSink);
    else api->input_touch(s.n, s.x, s.y);
    q_next_ms = now + s.hold;
    q_head = (q_head + 1) % kQueue;
    q_len--;
}

// A character typed as a press and a release of its key (US layout:
// hid_kbd.h's own tables read backwards); false when no key makes it.
bool queue_char(uint8_t c) {
    if (c == 0 || c >= 0x80) return false;
    if (c == '\n') c = 0x0D;
    for (uint8_t shift = 0; shift < 2; shift++) {
        const uint8_t* table = shift ? kHidKbdCharShift : kHidKbdChar;
        for (uint8_t u = 0x04; u < 0x39; u++) {
            if (table[u] != c) continue;
            queue_keys(shift ? 0x02 : 0, &u, 1, kStepMs);
            queue_keys(0, nullptr, 0, kStepMs);
            return true;
        }
    }
    return false;
}

// ── The send queue ───────────────────────────────────────────────────────────

// Room for n more bytes at the queue's end, moving what waits to the front.
bool tx_room(uint32_t n) {
    if (txoff && txlen) memmove(tx, tx + txoff, txlen);
    txoff = 0;
    return txlen + n <= txcap;
}

int ws_header(uint8_t* p, uint32_t len) {
    p[0] = 0x82;   // FIN, binary
    if (len < 126) { p[1] = (uint8_t)len; return 2; }
    if (len < 65536) {
        p[1] = 126;
        p[2] = (uint8_t)(len >> 8);
        p[3] = (uint8_t)len;
        return 4;
    }
    p[1] = 127;
    memset(p + 2, 0, 4);
    wr::put_be32(p + 6, len);
    return 10;
}

// One message (type, then n bytes) at the queue's end. False when it does
// not fit: the caller drops the viewer.
bool tx_msg(uint8_t type, const void* data, uint32_t n) {
    if (!tx_room(n + 11)) return false;
    uint8_t* p = tx + txlen;
    const int hs = ws_header(p, n + 1);
    p[hs] = type;
    if (n) memcpy(p + hs + 1, data, n);
    txlen += (uint32_t)hs + 1 + n;
    return true;
}

// Raw bytes (the 101 response) at the queue's end.
bool tx_raw(const void* data, uint32_t n) {
    if (!tx_room(n)) return false;
    memcpy(tx + txlen, data, n);
    txlen += n;
    return true;
}

void viewer_close(const char* why);

// Hand the queue to the socket as far as it takes it.
void tx_flush() {
    while (viewer && txlen) {
        const int n = api->net_send(viewer->sock, tx + txoff, (int)txlen);
        if (n < 0) { viewer_close("link lost"); return; }
        if (n == 0) return;
        txoff += (uint32_t)n;
        txlen -= (uint32_t)n;
        stats_bytes += (uint32_t)n;
    }
    if (!txlen) txoff = 0;
}

void put16(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

// ── The screen ───────────────────────────────────────────────────────────────

void mark_all() {
    for (int y = 0; y < sh && y < kMaxRows; y++) {
        mark_x0[y] = 0;
        mark_x1[y] = (uint16_t)(sw - 1);
    }
    marked = sh;
}

void mark_none() {
    for (int y = 0; y < kMaxRows; y++) mark_x0[y] = 0xFFFF;
    marked = 0;
    next_row = 0;
}

// The send queue for a logged-in viewer: one band of the widest screen
// seen, as a PNG at its largest (stored blocks), with the headers.
bool tx_size_for_screen() {
    const uint32_t need = (uint32_t)sw * kBandRows * 3 + kBandRows + 2048;
    if (tx != tx_small && txcap >= need) return true;
    uint8_t* big = (uint8_t*)api->psram_alloc(need);
    if (!big) return false;
    if (txlen) memcpy(big, tx + txoff, txlen);
    if (tx != tx_small) api->psram_free(tx);
    tx = big;
    txcap = need;
    txoff = 0;
    return true;
}

bool send_sync() {
    uint8_t m[8];
    put16(m, sw);
    put16(m + 2, sh);
    m[4] = (uint8_t)sgen;
    m[5] = (uint8_t)(sgen >> 8);
    m[6] = (uint8_t)(sgen >> 16);
    m[7] = (uint8_t)(sgen >> 24);
    return tx_msg(MSG_SYNC, m, sizeof(m));
}

// Every pending row of the copy into the marks; a new generation (a game's
// start or end) is sent as a sync and marks every row.
void drain() {
    uint16_t y, x0, x1;
    uint32_t gen;
    while (api->screen_take(&y, &x0, &x1, &gen)) {
        if (gen != sgen) {
            uint16_t w = 0, h = 0;
            api->screen_info(&w, &h, &sgen);
            if (h > kMaxRows) h = kMaxRows;
            sw = w;
            sh = h;
            if (!tx_size_for_screen() || !send_sync()) { viewer_close("no memory"); return; }
            mark_none();
            mark_all();
            continue;
        }
        if (y >= sh || y >= kMaxRows) continue;
        if (mark_x0[y] == 0xFFFF) {
            mark_x0[y] = x0;
            mark_x1[y] = x1;
            marked++;
        } else {
            if (x0 < mark_x0[y]) mark_x0[y] = x0;
            if (x1 > mark_x1[y]) mark_x1[y] = x1;
        }
    }
}

uint32_t png_mode() {
    switch (picture) {
        case PIC_SHARP:   return PLUGIN_PNG_SHARP;
        case PIC_FAST:    return PLUGIN_PNG_HALF;
        case PIC_FASTEST: return PLUGIN_PNG_HALFPAL;
        default:          return api->input_module_active() ? PLUGIN_PNG_HALF : PLUGIN_PNG_SHARP;
    }
}

struct RectRows {
    uint16_t x, y;
};

const uint16_t* rect_row(void* ctx, uint16_t r) {
    const RectRows* c = (const RectRows*)ctx;
    const uint16_t* row = api->screen_row((uint16_t)(c->y + r));
    return row ? row + c->x : nullptr;
}

// The next band of marked rows into the (empty) send queue as one rect: the
// first marked row at or below the last band sent, wrapping to the top. A
// game redraws its whole frame between two sends, so a search from the top
// would send the top band every time and never the rows under it.
void send_band() {
    int y0 = next_row < sh ? next_row : 0;
    while (y0 < sh && mark_x0[y0] == 0xFFFF) y0++;
    if (y0 >= sh) {
        y0 = 0;
        while (y0 < sh && mark_x0[y0] == 0xFFFF) y0++;
        if (y0 >= sh) { marked = 0; return; }
    }
    int y1 = y0, x0 = mark_x0[y0], x1 = mark_x1[y0];
    for (int y = y0 + 1; y < sh && y - y0 < kBandRows; y++) {
        if (mark_x0[y] == 0xFFFF) {
            if (y - y1 > kBandGap) break;
            continue;
        }
        y1 = y;
        if (mark_x0[y] < x0) x0 = mark_x0[y];
        if (mark_x1[y] > x1) x1 = mark_x1[y];
    }
    const uint32_t mode = png_mode();
    const bool half = (mode == PLUGIN_PNG_HALF || mode == PLUGIN_PNG_HALFPAL);
    if (half) {
        x0 &= ~1;
        y0 &= ~1;
        x1 |= 1;
        y1 |= 1;
        if (x1 >= sw) x1 = sw - 1;
        if (y1 >= sh) y1 = sh - 1;
        if (y1 - y0 + 1 > kBandRows) y1 = y0 + kBandRows - 1;
    }
    const int w = x1 - x0 + 1, h = y1 - y0 + 1;
    for (int y = y0; y <= y1; y++) {
        if (mark_x0[y] != 0xFFFF) marked--;
        mark_x0[y] = 0xFFFF;
    }
    next_row = y1 + 1;
    if (w < 1 || h < 1 || (half && (w < 2 || h < 2))) return;

    // The PNG at tx + 20; the rect's header (10 bytes) and the WebSocket
    // header (2, 4 or 10) go right in front of it.
    RectRows rr = { (uint16_t)x0, (uint16_t)y0 };
    const uint32_t len = api->png_encode((uint16_t)w, (uint16_t)h, rect_row, &rr, mode, tx + 20, txcap - 20);
    if (!len) return;   // the copy changed size meanwhile: the next drain sees its new generation
    uint8_t* m = tx + 10;
    m[0] = MSG_RECT;
    put16(m + 1, (uint32_t)x0);
    put16(m + 3, (uint32_t)y0);
    put16(m + 5, (uint32_t)w);
    put16(m + 7, (uint32_t)h);
    m[9] = (uint8_t)mode;
    uint8_t hdr[10];
    const int hs = ws_header(hdr, len + 10);
    memcpy(tx + 10 - hs, hdr, (size_t)hs);
    txoff = (uint32_t)(10 - hs);
    txlen = (uint32_t)hs + 10 + len;
    stats_rects++;
}

// ── The text box ─────────────────────────────────────────────────────────────

// The selected field and its text (or that none is selected, or that the app
// keeps its text) into the send queue.
void send_field() {
    const uint32_t n = field_on && !field_hidden ? field_len : 0;
    if (!tx_room(n + 14)) return;
    uint8_t* p = tx + txlen;
    const int hs = ws_header(p, n + 4);
    p[hs] = MSG_FIELD;
    p[hs + 1] = !field_on ? 0 : field_hidden ? 2 : 1;
    put16(p + hs + 2, field_id);
    if (n) memcpy(p + hs + 4, field, n);
    txlen += (uint32_t)hs + 4 + n;
    field_news = false;
}

// The selected field's place into the send queue.
void send_at() {
    uint8_t m[10];
    put16(m, at_id);
    for (int i = 0; i < 4; i++) put16(m + 2 + 2 * i, (uint16_t)field_at[i]);
    if (tx_msg(MSG_FIELD_AT, m, sizeof(m))) at_news = false;
}

// The page's text to the app, as many "set" results as its queue takes now.
void publish_set() {
    static char line[kSetChunk + 32];
    while (set_ready) {
        uint32_t n = set_len - set_sent;
        if (n > kSetChunk) n = kSetChunk;
        const bool first = set_sent == 0, last = set_sent + n == set_len;
        const int h = snprintf(line, sizeof(line), "set %u %d%d ", (unsigned)set_id, first ? 1 : 0, last ? 1 : 0);
        memcpy(line + h, set_buf + set_sent, n);
        if (!api->publish(line, (uint32_t)h + n)) return;
        set_sent += n;
        if (last) set_ready = false;
    }
}

// "field -": no text field is selected. "field <id> -": one is, and its text
// stays with the app. "field <id> <first><last> <bytes>": the selected
// field's text, in chunks. A text over kFieldMax counts as no field.
void set_field(const char* a, uint32_t n) {
    if (n == 1 && a[0] == '-') {
        field_on = false;
        field_whole = field_news = true;
        at_news = false;
        return;
    }
    const char* end = a;
    uint32_t v = 0;
    while (*end >= '0' && *end <= '9') v = v * 10 + (uint32_t)(*end++ - '0');
    const uint16_t id = (uint16_t)v;
    if (end == a || end[0] != ' ') return;
    if (end[1] == '-') {
        field_id = id;
        field_on = field_hidden = field_whole = field_news = true;
        return;
    }
    if ((end[1] != '0' && end[1] != '1') || (end[2] != '0' && end[2] != '1') || end[3] != ' ') return;
    const char* text = end + 4;
    const uint32_t k = n - (uint32_t)(text - a);
    if (end[1] == '1') {
        field_len = 0;
        field_id = id;
        field_on = true;
        field_hidden = false;
        field_whole = false;
    } else if (field_whole || field_id != id) {
        return;   // a chunk of a text whose start did not come
    }
    if (field_len + k > kFieldMax) {
        field_on = false;
        field_whole = field_news = true;
        return;
    }
    memcpy(field + field_len, text, k);
    field_len += k;
    if (end[2] == '1') field_whole = field_news = true;
}

// "at <id> <x1> <y1> <x2> <y2>": the selected field's place on the screen.
void set_at(const char* a) {
    long v[5];
    for (int i = 0; i < 5; i++) {
        char* end;
        v[i] = strtol(a, &end, 10);
        if (end == a) return;
        a = end;
    }
    at_id = (uint16_t)v[0];
    for (int i = 0; i < 4; i++) field_at[i] = (int16_t)v[i + 1];
    at_news = true;
}

// ── The viewer ───────────────────────────────────────────────────────────────

void send_challenge(bool wrong) {
    uint8_t m[18];
    api->random(nonce, sizeof(nonce));
    memcpy(m, nonce, 16);
    m[16] = wrong ? 1 : 0;
    m[17] = (uint8_t)(kMaxTries - tries);
    if (!tx_msg(MSG_CHALLENGE, m, sizeof(m))) viewer_close("no room");
}

void viewer_live() {
    char ip[16];
    authed = true;
    tries = 0;
    input = api->input_open();
    hid_kbd_init(&kbd);
    queue_clear();
    q_next_ms = api->ticks_ms();
    reader = api->screen_open();
    if (!reader) { viewer_close("the screen copy is busy"); return; }
    uint16_t w = 0, h = 0;
    api->screen_info(&w, &h, &sgen);
    sw = w;
    sh = h > kMaxRows ? kMaxRows : h;
    if (!tx_size_for_screen()) { viewer_close("no memory"); return; }
    mark_none();
    mark_all();
    api->hold(true);
    if (awake_on) {
        api->awake(true);
        awake_held = true;
    }
    dotted(viewer->ip, ip, sizeof(ip));
    memcpy(viewer_ip, ip, sizeof(viewer_ip));
    char line[48];
    snprintf(line, sizeof(line), "Web Remote: viewer %s", ip);
    api->notice(line);
    publishf("viewer %s", ip);
    char here[16];
    dotted(api->net_local_ip(), here, sizeof(here));
    set_status("on %s:%d, viewer %s", here, port, ip);
    uint8_t m[8 + 1 + 2 + 1 + sizeof(board)];
    const uint32_t nb = (uint32_t)strlen(board);
    put16(m, sw);
    put16(m + 2, sh);
    m[4] = (uint8_t)sgen;
    m[5] = (uint8_t)(sgen >> 8);
    m[6] = (uint8_t)(sgen >> 16);
    m[7] = (uint8_t)(sgen >> 24);
    m[8] = (uint8_t)picture;
    put16(m + 9, (uint32_t)fw_level);
    m[11] = (uint8_t)nb;
    memcpy(m + 12, board, nb);
    if (!tx_msg(MSG_HELLO, m, 12 + nb)) { viewer_close("no room"); return; }
    field_news = true;   // this viewer has not seen the selected field
    at_news = field_on;
    stats_t0 = api->ticks_ms();
    stats_rects = stats_bytes = 0;
}

void viewer_close(const char* why) {
    if (!viewer) return;
    Conn* c = viewer;
    if (authed) {
        queue_clear();
        hid_kbd_release_all(&kbd, &kSink);
        api->input_touch(0, nullptr, nullptr);
        publishf("viewer gone %s", why);
    }
    if (input) api->input_close();
    input = false;
    if (reader) api->screen_close();
    reader = false;
    if (authed) api->hold(false);
    if (awake_held) api->awake(false);
    awake_held = false;
    set_open = false;
    lifted_news = false;
    // A last word when the queue has room; whatever the socket takes now.
    if (tx_msg(MSG_BYE, why, (uint32_t)strlen(why))) {
        while (txlen) {
            const int n = api->net_send(c->sock, tx + txoff, (int)txlen);
            if (n <= 0) break;
            txoff += (uint32_t)n;
            txlen -= (uint32_t)n;
        }
    }
    if (tx && tx != tx_small) api->psram_free(tx);
    tx = nullptr;
    txcap = txoff = txlen = 0;
    viewer = nullptr;
    authed = false;
    rxlen = 0;
    conn_close(c);
    if (started && lsock >= 0) {
        char ip[16];
        dotted(api->net_local_ip(), ip, sizeof(ip));
        set_status("listening on %s:%d", ip, port);
    }
}

void handle_message(const uint8_t* p, int n) {
    if (n < 1) return;
    if (p[0] == MSG_PING) {
        if (!tx_msg(MSG_PONG, nullptr, 0)) viewer_close("no room");
        return;
    }
    if (!authed) {
        if (p[0] != MSG_AUTH || n != 33) return;
        uint8_t want[32];
        wr::hmac_sha256(pin, (uint32_t)strlen(pin), nonce, sizeof(nonce), want);
        if (wr::same_bytes(want, p + 1, 32)) {
            viewer_live();
            return;
        }
        tries++;
        if (tries >= kMaxTries) {
            tries = 0;
            locked_until = api->ticks_ms() + kLockMs;
            if (!locked_until) locked_until = 1;
            publishf("locked");
            viewer_close("locked");
            return;
        }
        send_challenge(true);
        return;
    }
    switch (p[0]) {
        case MSG_KEYS: {
            if (n < 3) return;
            int k = p[2];
            if (k > HID_KBD_KEYS) k = HID_KBD_KEYS;
            if (n < 3 + k) return;
            queue_keys(p[1], p + 3, k, kStepMs);
            break;
        }
        case MSG_TOUCH: {
            if (n < 2) return;
            int k = p[1];
            if (k > 2) k = 2;
            if (n < 2 + 4 * k) return;
            int16_t xs[2], ys[2];
            for (int i = 0; i < k; i++) {
                int x = get16(p + 2 + 4 * i), y = get16(p + 4 + 4 * i);
                xs[i] = (int16_t)(x < sw ? x : sw - 1);
                ys[i] = (int16_t)(y < sh ? y : sh - 1);
            }
            queue_touch(k, xs, ys);
            break;
        }
        case MSG_TEXT:
            for (int i = 1; i < n; i++) queue_char(p[i]);
            break;
        case MSG_HOLD: {
            if (n < 5) return;
            uint32_t ms = get16(p + 3);
            if (ms > 5000) ms = 5000;
            queue_keys(p[1], p + 2, 1, ms);
            queue_keys(0, nullptr, 0, kStepMs);
            break;
        }
        case MSG_WHEEL: {
            if (n < 6) return;
            api->input_place(get16(p + 1), get16(p + 3));
            api->input_pointer(0, 0, (int8_t)p[5], 0);
            break;
        }
        case MSG_FIELD_SET: {
            if (n < 4) return;
            if (p[1] & 1) {
                set_len = 0;
                set_id = get16(p + 2);
                set_open = true;
                set_ready = false;
            }
            if (!set_open || get16(p + 2) != set_id) return;
            const uint32_t k = (uint32_t)n - 4;
            if (set_len + k > kFieldMax) { set_open = false; return; }
            memcpy(set_buf + set_len, p + 4, k);
            set_len += k;
            if (p[1] & 2) {
                set_open = false;
                set_sent = 0;
                set_ready = true;
            }
            break;
        }
        case MSG_LIFTED:
            // In a game no Lua runs to take the result, and lib/osk is closed.
            lifted_news = !api->input_module_active();
            break;
        default:
            break;
    }
}

// The page's frames: whole ones are handled, a close ends the viewer.
void viewer_read() {
    for (;;) {
        if (rxlen < (int)sizeof(rx)) {
            const int n = api->net_recv(viewer->sock, rx + rxlen, (int)sizeof(rx) - rxlen);
            if (n < 0) { viewer_close("link lost"); return; }
            rxlen += n;
        }
        if (rxlen < 2) return;
        const uint8_t op = rx[0] & 0x0F;
        const bool fin = (rx[0] & 0x80) != 0;
        const bool masked = (rx[1] & 0x80) != 0;
        uint32_t len = rx[1] & 0x7F;
        int hs = 2;
        if (len == 126) {
            if (rxlen < 4) return;
            len = ((uint32_t)rx[2] << 8) | rx[3];
            hs = 4;
        } else if (len == 127) {
            viewer_close("message too long");
            return;
        }
        // Control frames (close, ping, pong) carry at most 125 bytes (RFC 6455
        // 5.5): a pong's answer then has a one-byte length.
        if (!fin || !masked || len > kWsInMax || (op >= 0x8 && len > 125)) {
            viewer_close("protocol");
            return;
        }
        if (rxlen < hs + 4 + (int)len) {
            if (rxlen == (int)sizeof(rx)) { viewer_close("protocol"); return; }
            return;
        }
        uint8_t* data = rx + hs + 4;
        for (uint32_t i = 0; i < len; i++) data[i] ^= rx[hs + (i & 3)];
        const int used = hs + 4 + (int)len;
        if (op == 0x2) {
            handle_message(data, (int)len);
        } else if (op == 0x8) {
            viewer_close("closed by the page");
            return;
        } else if (op == 0x9) {
            // A ping frame: the pong carries its payload back.
            uint8_t pong[2 + 125];
            pong[0] = 0x8A;
            pong[1] = (uint8_t)len;
            memcpy(pong + 2, data, len);
            if (!tx_raw(pong, 2 + len)) { viewer_close("no room"); return; }
        } else if (op != 0xA) {
            viewer_close("protocol");
            return;
        }
        if (!viewer) return;
        memmove(rx, rx + used, (size_t)(rxlen - used));
        rxlen -= used;
    }
}

// ── HTTP ─────────────────────────────────────────────────────────────────────

char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

// The value of header `name` (lower case) in the request head, trimmed,
// into out; false when the head has none.
bool header(const char* req, const char* name, char* out, int cap) {
    const int nl = (int)strlen(name);
    for (const char* line = strstr(req, "\r\n"); line; line = strstr(line, "\r\n")) {
        line += 2;
        int i = 0;
        while (i < nl && line[i] && lower(line[i]) == name[i]) i++;
        if (i == nl && line[i] == ':') {
            const char* v = line + i + 1;
            while (*v == ' ' || *v == '\t') v++;
            int k = 0;
            while (v[k] && v[k] != '\r' && k < cap - 1) { out[k] = v[k]; k++; }
            while (k > 0 && (out[k - 1] == ' ' || out[k - 1] == '\t')) k--;
            out[k] = 0;
            return true;
        }
    }
    return false;
}

bool contains_word(const char* s, const char* word) {
    const int n = (int)strlen(word);
    for (; *s; s++) {
        int i = 0;
        while (i < n && s[i] && lower(s[i]) == word[i]) i++;
        if (i == n) return true;
    }
    return false;
}

void respond(Conn* c, const char* status, const char* type, const uint8_t* body, uint32_t len) {
    c->headlen = snprintf(c->head, sizeof(c->head),
                          "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
                          "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                          status, type, (unsigned)len);
    c->headoff = 0;
    c->body = body;
    c->bodylen = len;
    c->bodyoff = 0;
    c->state = C_SENDING;
}

void respond_text(Conn* c, const char* status, const char* text) {
    respond(c, status, "text/plain; charset=utf-8", (const uint8_t*)text, (uint32_t)strlen(text));
}

// The 101 response for a WebSocket key into buf; its length.
int switching(const char* key, char* buf, int cap) {
    static const char kGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t d[20];
    char accept[32];
    wr::sha1_2(key, (uint32_t)strlen(key), kGuid, (uint32_t)strlen(kGuid), d);
    wr::base64(d, sizeof(d), accept);
    return snprintf(buf, (size_t)cap,
                    "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                    "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept);
}

// A WebSocket that is turned away: the 101, one bye, then the connection
// closes.
void refuse_ws(Conn* c, const char* key, const char* why) {
    c->headlen = switching(key, c->head, kHeadMax - 64);
    const uint32_t n = (uint32_t)strlen(why);
    uint8_t* p = (uint8_t*)c->head + c->headlen;
    const int hs = ws_header(p, n + 1);
    p[hs] = MSG_BYE;
    memcpy(p + hs + 1, why, n);
    c->headlen += hs + 1 + (int)n;
    c->headoff = 0;
    c->body = nullptr;
    c->bodylen = c->bodyoff = 0;
    c->state = C_SENDING;
}

void open_ws(Conn* c, const char* key) {
    tx = tx_small;
    txcap = sizeof(tx_small);
    txoff = txlen = 0;
    rxlen = 0;
    char head[192];
    const int n = switching(key, head, sizeof(head));
    viewer = c;
    authed = false;
    tries = 0;
    c->state = C_WS;
    if (!tx_raw(head, (uint32_t)n)) { viewer_close("no room"); return; }
    send_challenge(false);
}

void handle_request(Conn* c) {
    char path[64];
    const char* r = c->req;
    if (strncmp(r, "GET ", 4) != 0) { respond_text(c, "405 Method Not Allowed", "GET only"); return; }
    r += 4;
    int k = 0;
    while (*r && *r != ' ' && *r != '?' && k < (int)sizeof(path) - 1) path[k++] = *r++;
    path[k] = 0;
    if (!strcmp(path, "/ws")) {
        char key[64], upgrade[32];
        if (!header(c->req, "sec-websocket-key", key, sizeof(key)) ||
            !header(c->req, "upgrade", upgrade, sizeof(upgrade)) || !contains_word(upgrade, "websocket")) {
            respond_text(c, "400 Bad Request", "WebSocket only");
            return;
        }
        if (locked_until) {
            char why[32];
            snprintf(why, sizeof(why), "locked %u",
                     (unsigned)((locked_until - api->ticks_ms()) / 1000 + 1));
            refuse_ws(c, key, why);
        } else if (viewer) {
            refuse_ws(c, key, "busy");
        } else {
            open_ws(c, key);
        }
        return;
    }
    const char* name = !strcmp(path, "/") ? "index.html" : path + 1;
    for (int i = 0; i < kPageFiles; i++) {
        if (!strcmp(name, page[i].name)) {
            respond(c, "200 OK", page[i].type, page[i].data, page[i].len);
            return;
        }
    }
    respond_text(c, "404 Not Found", "not found");
}

void conn_read(Conn* c) {
    const int room = kReqMax - c->reqlen;
    if (room <= 0) { respond_text(c, "431 Request Header Fields Too Large", "too large"); return; }
    const int n = api->net_recv(c->sock, c->req + c->reqlen, room);
    if (n < 0) { conn_close(c); return; }
    c->reqlen += n;
    c->req[c->reqlen] = 0;
    if (strstr(c->req, "\r\n\r\n")) handle_request(c);
    else if (api->ticks_ms() - c->t0 > kRequestMs) conn_close(c);
}

void conn_send(Conn* c) {
    while (c->headoff < c->headlen) {
        const int n = api->net_send(c->sock, c->head + c->headoff, c->headlen - c->headoff);
        if (n < 0) { conn_close(c); return; }
        if (n == 0) return;
        c->headoff += n;
    }
    while (c->bodyoff < c->bodylen) {
        const int n = api->net_send(c->sock, c->body + c->bodyoff, (int)(c->bodylen - c->bodyoff));
        if (n < 0) { conn_close(c); return; }
        if (n == 0) return;
        c->bodyoff += (uint32_t)n;
    }
    conn_close(c);
}

// ── The service ──────────────────────────────────────────────────────────────

void free_page() {
    for (int i = 0; i < kPageFiles; i++) {
        if (page[i].data) api->psram_free(page[i].data);
        page[i].data = nullptr;
        page[i].len = 0;
    }
}

// The page files from the app's folder into PSRAM; the reason when one
// cannot be read.
bool load_page(char* why, size_t cap) {
    char path[200];
    for (int i = 0; i < kPageFiles; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, page[i].name);
        const int h = api->file_open(path);
        if (h < 0) { snprintf(why, cap, "cannot open %s", page[i].name); return false; }
        const uint32_t size = api->file_size(h);
        page[i].data = (uint8_t*)api->psram_alloc(size ? size : 1);
        if (!page[i].data) {
            api->file_close(h);
            snprintf(why, cap, "no memory for %s", page[i].name);
            return false;
        }
        uint32_t got = 0;
        while (got < size) {
            const uint32_t want = size - got < kBounce ? size - got : kBounce;
            const int32_t n = api->file_read(h, bounce, want);
            if (n <= 0) break;
            memcpy(page[i].data + got, bounce, (size_t)n);
            got += (uint32_t)n;
        }
        api->file_close(h);
        if (got != size) { snprintf(why, cap, "cannot read %s", page[i].name); return false; }
        page[i].len = size;
    }
    return true;
}

void close_all(const char* why) {
    viewer_close(why);
    for (int i = 0; i < kConns; i++) conn_close(&conns[i]);
    if (lsock >= 0) api->net_close(lsock);
    lsock = -1;
}

void accept_new() {
    for (int i = 0; i < kConns; i++) {
        if (conns[i].state != C_FREE) continue;
        unsigned ip = 0;
        int peer_port = 0;
        const int s = api->net_accept(lsock, &ip, &peer_port);
        if (s < 0) return;
        Conn* c = &conns[i];
        c->state = C_REQUEST;
        c->sock = s;
        c->ip = ip;
        c->t0 = api->ticks_ms();
        c->reqlen = 0;
        c->req[0] = 0;
    }
}

// One pass of the service; the worker's wait in ms until the next.
uint32_t service() {
    const uint32_t now = api->ticks_ms();
    if (locked_until && (int32_t)(now - locked_until) >= 0) locked_until = 0;
    publish_set();
    if (lifted_news && api->publish("lifted", 6)) lifted_news = false;
    if (!api->net_up()) {
        if (lsock >= 0) {
            close_all("link lost");
            set_status("no network");
            publishf("error no network");
        }
        return 100;
    }
    if (lsock < 0) {
        if (listen_retry_ms && (int32_t)(now - listen_retry_ms) < 0) return 100;
        lsock = api->net_listen(port);
        char ip[16];
        dotted(api->net_local_ip(), ip, sizeof(ip));
        if (lsock < 0) {
            listen_retry_ms = now + kRelistenMs;
            set_status("cannot listen on port %d", port);
            publishf("error cannot listen on port %d", port);
            return 100;
        }
        listen_retry_ms = 0;
        set_status("listening on %s:%d", ip, port);
        publishf("listening %s %d", ip, port);
    }
    accept_new();
    for (int i = 0; i < kConns; i++) {
        Conn* c = &conns[i];
        if (c->state == C_REQUEST) conn_read(c);
        if (c->state == C_SENDING) conn_send(c);
    }
    if (!viewer) return 20;
    viewer_read();
    if (!viewer) return 20;
    if (authed) {
        queue_step();
        hid_kbd_tick(&kbd, &kSink);
        drain();
        if (!viewer) return 20;
        // A running game has no text field; the app reports anew after it.
        if (field_on && api->input_module_active()) set_field("-", 1);
        if (!txlen && field_news && field_whole) send_field();
        if (!txlen && at_news && !field_news) send_at();
        if (!txlen && marked) send_band();
        // stats_t0 can be later than now: the login set it in this pass.
        if ((int32_t)(now - stats_t0) >= (int32_t)kStatsMs) {
            const uint32_t dt = now - stats_t0;
            char here[16];
            dotted(api->net_local_ip(), here, sizeof(here));
            // A repeated awake(true) counts once and reads the state.
            const char* wifi = !awake_held ? ""
                             : api->awake(true) ? ", WiFi full speed"
                             : ", WiFi power save (Bluetooth on)";
            set_status("on %s:%d, viewer %s, %u rects/s, %u KB/s%s", here, port, viewer_ip,
                       (unsigned)(stats_rects * 1000 / dt), (unsigned)(stats_bytes * 1000 / dt / 1024),
                       wifi);
            stats_t0 = now;
            stats_rects = stats_bytes = 0;
        }
    }
    tx_flush();
    if (!viewer) return 20;
    return txlen ? 2 : 5;
}

// ── Commands ─────────────────────────────────────────────────────────────────

void reply(const char* s) { api->publish(s, (uint32_t)strlen(s)); }

// An error for the app: its result line and the status line.
void fail(const char* why) {
    char line[200];
    snprintf(line, sizeof(line), "error %s", why);
    reply(line);
    set_status("error: %s", why);
}

bool set_pin(const char* p) {
    const int n = (int)strlen(p);
    if (n < 1 || n >= (int)sizeof(pin)) return false;
    memcpy(pin, p, (size_t)n + 1);
    return true;
}

bool set_picture(const char* p) {
    if (!strcmp(p, "auto"))         picture = PIC_AUTO;
    else if (!strcmp(p, "sharp"))   picture = PIC_SHARP;
    else if (!strcmp(p, "fast"))    picture = PIC_FAST;
    else if (!strcmp(p, "fastest")) picture = PIC_FASTEST;
    else return false;
    return true;
}

// The full-speed setting ("0" or "1"); with a viewer logged in it takes or
// gives back the keep-awake at once.
bool set_awake(const char* v) {
    if (strcmp(v, "0") && strcmp(v, "1")) return false;
    awake_on = (v[0] == '1');
    if (viewer && authed && awake_on != awake_held) {
        api->awake(awake_on);
        awake_held = awake_on;
    }
    return true;
}

// "start <port>|<picture>|<fw>|<PIN>|<board>|<folder>|<awake>": the fields
// cut in place at each '|'.
void start(char* args) {
    char* f[7];
    int n = 0;
    f[n++] = args;
    for (char* p = args; *p && n < 7; p++) {
        if (*p == '|') {
            *p = 0;
            f[n++] = p + 1;
        }
    }
    if (n != 7) { fail("start: port|picture|fw|PIN|board|folder|awake"); return; }
    if (started) { reply("started"); return; }
    const long p = strtol(f[0], nullptr, 10);
    if (p < 1 || p > 65535) { fail("the port is 1 to 65535"); return; }
    if (!set_picture(f[1])) { fail("picture: auto, sharp, fast or fastest"); return; }
    if (!set_pin(f[3])) { fail("the PIN is 1 to 16 characters"); return; }
    if (!set_awake(f[6])) { fail("awake: 0 or 1"); return; }
    port = (int)p;
    fw_level = (int)strtol(f[2], nullptr, 10);
    strncpy(board, f[4], sizeof(board) - 1);
    board[sizeof(board) - 1] = 0;
    strncpy(dir, f[5], sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = 0;
    char why[64];
    if (!load_page(why, sizeof(why))) {
        free_page();
        fail(why);
        return;
    }
    started = true;
    listen_retry_ms = 0;
    set_status("starting");
    reply("started");
}

void handle_command(char* cmd, uint32_t n) {
    if (!strncmp(cmd, "field ", 6)) {
        set_field(cmd + 6, n - 6);
    } else if (!strncmp(cmd, "at ", 3)) {
        set_at(cmd + 3);
    } else if (!strncmp(cmd, "start ", 6)) {
        start(cmd + 6);
    } else if (!strncmp(cmd, "pin ", 4)) {
        if (set_pin(cmd + 4)) reply("ok");
        else fail("the PIN is 1 to 16 characters");
    } else if (!strncmp(cmd, "picture ", 8)) {
        if (set_picture(cmd + 8)) reply("ok");
        else fail("picture: auto, sharp, fast or fastest");
    } else if (!strncmp(cmd, "awake ", 6)) {
        if (set_awake(cmd + 6)) reply("ok");
        else fail("awake: 0 or 1");
    } else if (!strcmp(cmd, "status")) {
        reply(status_buf[status_cur]);
    } else {
        reply("error unknown command");
    }
}

// ── Plugin entry points ──────────────────────────────────────────────────────

bool wr_init(const PluginHostApi* a, void* const* blocks) {
    api = a;
    bounce = (uint8_t*)blocks[0];
    field_whole = true;   // no field selected until the app says so
    for (int i = 0; i < kConns; i++) {
        conns[i].state = C_FREE;
        conns[i].sock = -1;
    }
    status_cur = 0;
    snprintf(status_buf[0], PLUGIN_STATUS_MAX, "stopped");
    return a->abi >= 4 && bounce;   // the screen, input and network calls are version 4's
}

void wr_worker(const PluginHostApi* a) {
    char cmd[PLUGIN_CMD_MAX + 1];
    uint32_t wait_ms = 100;
    while (!a->should_stop()) {
        a->wait(wait_ms);
        uint32_t n;
        while ((n = a->command(cmd, PLUGIN_CMD_MAX)) != 0) {
            if (n > PLUGIN_CMD_MAX) n = PLUGIN_CMD_MAX;
            cmd[n] = 0;
            handle_command(cmd, n);
        }
        wait_ms = started ? service() : 100;
    }
    close_all("stopped");
    free_page();
    started = false;
}

void wr_status(char* out, uint32_t n) {
    snprintf(out, n, "%s", status_buf[status_cur]);
}

void wr_deinit(const PluginHostApi* a) { (void)a; }

}  // namespace

// The module's one export (build.ps1 hides every other symbol). The worker's
// stack is internal RAM the whole time the remote runs, taken from what a
// game's stack can have: 6 KB, the measured peak (3,408 bytes on the Wio L2:
// logins, HTTP, frames, keys, the wheel, a game run) and room for the paths
// a bench does not reach.
extern "C" __attribute__((visibility("default"))) const PluginDesc plugin_ops = {
    PLUGIN_ABI_VERSION,
    "webremote",
    { { { kBounce, PLUGIN_MEM_INTERNAL }, { 0, PLUGIN_MEM_NONE }, { 0, PLUGIN_MEM_NONE }, { 0, PLUGIN_MEM_NONE } },
      6144 },
    wr_init,
    wr_worker,
    wr_status,
    wr_deinit,
    PLUGIN_LIFETIME_RESIDENT,
};
