// png565.cpp — PNG encoder for big-endian RGB565 pixels (contract: png565.h).
//
// WHY A HAND-WRITTEN PNG WRITER: lodepng's encoder is vendored, but it
// allocates a fixed 262,144-byte hash head plus four window-sized arrays, and
// materialises both the filtered image (~231 KB at 320x240) and the whole
// compressed output in RAM: 0.8-1.1 MB peak. A screenshot has to work while
// an emulator owns most of PSRAM, so this writer streams instead: one row of
// scratch, one 4 KB deflate block, one 4 KB IDAT buffer.
//
// The compressed form is deflate with FIXED Huffman codes and an RLE-only
// matcher: every match is distance 1, so there is no hash table and no window
// buffer. Truecolour rows are Sub-filtered (PNG filter type 1), which turns
// flat areas into runs of zero bytes, exactly what a distance-1 matcher
// compresses. In SHARP mode each block is costed before it is emitted and
// falls back to a stored block when fixed Huffman would come out larger, so
// incompressible content cannot inflate the file; the speed modes skip the
// costing and always send fixed Huffman.
//
// The stream fills each byte from the least significant bit up. The fixed
// Huffman codes are sent most significant bit first, so the tables below hold
// them bit-reversed and every field goes through one LSB-first bit buffer.
// The zlib checksum (Adler-32) is reduced every ADLER_NMAX bytes instead of
// every byte: zlib's own method, the same value. Built at compile time, the
// tables live in flash and are shared by every encode.
//
// tools/screenshot_png_test compiles this file on a PC (with
// src/screenshot.cpp, SCREENSHOT_HOST_TEST) and checks the output with zlib.

#include "png565.h"

#include <string.h>

#define OUTBUF     4096   // IDAT staging: each fill becomes one IDAT chunk
#define RAWCHUNK   4096   // uncompressed bytes per deflate block
#define ADLER_NMAX 5552   // zlib's NMAX: the sums stay below 2^32

namespace {

constexpr uint16_t LEN_BASE[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51,
    59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
constexpr uint8_t LEN_EXTRA[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3,
    3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

struct Tables {
    uint32_t crc[256];        // CRC-32 (PNG chunks)
    uint16_t lit_code[256];   // fixed Huffman literal codes, bit-reversed
    uint8_t  lit_nb[256];     // their lengths: 8 or 9
    uint16_t len_code[29];    // length codes (symbols 257..285), bit-reversed
    uint8_t  len_nb[29];      // their lengths: 7 or 8
    uint8_t  len_k[259];      // match length 3..258 -> index into LEN_BASE
    uint8_t  pal[768];        // RGB332 index -> RGB888, by bit replication
};

constexpr uint32_t rev_bits(uint32_t v, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; i++) { r = (r << 1) | (v & 1u); v >>= 1; }
    return r;
}

constexpr Tables make_tables() {
    Tables t{};
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        t.crc[i] = c;
    }
    for (int b = 0; b < 256; b++) {
        if (b <= 143) { t.lit_code[b] = (uint16_t)rev_bits(0x30u + (uint32_t)b, 8);          t.lit_nb[b] = 8; }
        else          { t.lit_code[b] = (uint16_t)rev_bits(0x190u + (uint32_t)(b - 144), 9);  t.lit_nb[b] = 9; }
    }
    for (int k = 0; k < 29; k++) {
        const int sym = 257 + k;
        if (sym <= 279) { t.len_code[k] = (uint16_t)rev_bits((uint32_t)(sym - 256), 7);          t.len_nb[k] = 7; }
        else            { t.len_code[k] = (uint16_t)rev_bits((uint32_t)(0xC0 + (sym - 280)), 8); t.len_nb[k] = 8; }
    }
    for (int L = 3; L <= 258; L++) {
        int k = 28;
        while (k > 0 && L < (int)LEN_BASE[k]) k--;
        t.len_k[L] = (uint8_t)k;
    }
    for (int i = 0; i < 256; i++) {
        const uint8_t r3 = (uint8_t)(i >> 5), g3 = (uint8_t)((i >> 2) & 7), b2 = (uint8_t)(i & 3);
        t.pal[3 * i]     = (uint8_t)((r3 << 5) | (r3 << 2) | (r3 >> 1));
        t.pal[3 * i + 1] = (uint8_t)((g3 << 5) | (g3 << 2) | (g3 >> 1));
        t.pal[3 * i + 2] = (uint8_t)((b2 << 6) | (b2 << 4) | (b2 << 2) | b2);
    }
    return t;
}

constexpr Tables T = make_tables();

constexpr uint8_t SIG[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };

// The encoder's state, at the start of the caller's scratch; the row buffer
// (w * 3 + 1 bytes) follows it.
struct State {
    Png565Out out;
    void*     out_ctx;
    uint8_t   obuf[OUTBUF];
    uint8_t   raw[RAWCHUNK];
    int       outn;
    int       rawn;
    uint32_t  acc;          // stream bits not yet in a byte, LSB first
    int       nacc;         // how many: 0..7 between puts
    uint32_t  adler_a, adler_b, adler_n;
    bool      cost_blocks;  // SHARP: stored or fixed per block
    bool      err;
};

void emit(State* s, const void* p, uint32_t n) {
    if (s->err) return;
    if (!s->out(s->out_ctx, (const uint8_t*)p, n)) s->err = true;
}

uint32_t crc_run(uint32_t c, const uint8_t* d, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        c = T.crc[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c;
}

void put_be32(State* s, uint32_t v) {
    const uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
                           (uint8_t)(v >> 8),  (uint8_t)v };
    emit(s, b, 4);
}

void chunk(State* s, const char* type, const uint8_t* data, uint32_t len) {
    put_be32(s, len);
    emit(s, type, 4);
    if (len) emit(s, data, len);
    uint32_t c = crc_run(0xFFFFFFFFu, (const uint8_t*)type, 4);
    c = crc_run(c, data, len);
    put_be32(s, c ^ 0xFFFFFFFFu);
}

void idat_flush(State* s) {
    if (s->outn <= 0) return;
    chunk(s, "IDAT", s->obuf, (uint32_t)s->outn);
    s->outn = 0;
}

inline void out_byte(State* s, uint8_t b) {
    s->obuf[s->outn++] = b;
    if (s->outn >= OUTBUF) idat_flush(s);
}

// n <= 24 bits, least significant first.
inline void put(State* s, uint32_t v, int n) {
    s->acc |= v << s->nacc;
    s->nacc += n;
    while (s->nacc >= 8) {
        out_byte(s, (uint8_t)s->acc);
        s->acc >>= 8;
        s->nacc -= 8;
    }
}

inline void align(State* s) {
    if (s->nacc > 0) {
        out_byte(s, (uint8_t)s->acc);
        s->acc = 0;
        s->nacc = 0;
    }
}

// The RLE pass over one block. emit_codes false: count the bits only (the
// costing of SHARP mode).
long rle(State* s, const uint8_t* d, int n, bool emit_codes) {
    long bits = 0;
    int i = 0;
    while (i < n) {
        const uint8_t c = d[i];
        int j = i + 1;
        while (j < n && d[j] == c) j++;
        bits += T.lit_nb[c];                    // a match needs a byte behind it
        if (emit_codes) put(s, T.lit_code[c], T.lit_nb[c]);
        int rem = j - i - 1;
        while (rem >= 3) {
            // Never leave a 1 or 2 byte tail that would cost whole literals.
            const int L = (rem > 258) ? ((rem - 258 < 3) ? rem - 3 : 258) : rem;
            const int k = T.len_k[L];
            bits += T.len_nb[k] + LEN_EXTRA[k] + 5;
            if (emit_codes) {
                put(s, T.len_code[k], T.len_nb[k]);
                if (LEN_EXTRA[k]) put(s, (uint32_t)(L - (int)LEN_BASE[k]), LEN_EXTRA[k]);
                put(s, 0, 5);                   // distance code 0 = distance 1
            }
            rem -= L;
        }
        while (rem-- > 0) {
            bits += T.lit_nb[c];
            if (emit_codes) put(s, T.lit_code[c], T.lit_nb[c]);
        }
        i = j;
    }
    return bits;
}

void deflate_block(State* s, const uint8_t* d, int n, int final) {
    bool fixed = true;
    if (s->cost_blocks) {
        const long fixed_bits  = 3 + rle(s, d, n, false) + 7;   // header + data + end of block
        const long stored_bits = 3 + 7 + 32 + 8L * n;           // header + align + LEN/NLEN
        fixed = fixed_bits <= stored_bits;
    }
    if (fixed) {
        put(s, final ? 1u : 0u, 1);
        put(s, 1, 2);                           // BTYPE 01: fixed Huffman
        rle(s, d, n, true);
        put(s, 0, 7);                           // end of block (symbol 256)
    } else {
        put(s, final ? 1u : 0u, 1);
        put(s, 0, 2);                           // BTYPE 00: stored
        align(s);
        const uint16_t ln = (uint16_t)n, inv = (uint16_t)~ln;
        out_byte(s, (uint8_t)ln);  out_byte(s, (uint8_t)(ln >> 8));
        out_byte(s, (uint8_t)inv); out_byte(s, (uint8_t)(inv >> 8));
        for (int i = 0; i < n; i++) out_byte(s, d[i]);
    }
}

void raw_push(State* s, const uint8_t* d, int n) {
    uint32_t a = s->adler_a, b = s->adler_b, cnt = s->adler_n;
    for (int i = 0; i < n; i++) {
        a += d[i];
        b += a;
        if (++cnt == ADLER_NMAX) { a %= 65521u; b %= 65521u; cnt = 0; }
        s->raw[s->rawn++] = d[i];
        if (s->rawn >= RAWCHUNK) {
            deflate_block(s, s->raw, s->rawn, 0);
            s->rawn = 0;
        }
    }
    s->adler_a = a;
    s->adler_b = b;
    s->adler_n = cnt;
}

// Sub filter (PNG type 1) on RGB888 unpacked from big-endian RGB565, every
// `step`-th source pixel. 5- and 6-bit channels are expanded by bit
// replication, not a bare shift, so full-scale values stay full scale.
void row_rgb(uint8_t* dst, const uint16_t* src, int w, int step) {
    dst[0] = 1;
    uint8_t pr = 0, pg = 0, pb = 0;
    uint8_t* o = dst + 1;
    for (int x = 0; x < w; x++) {
        const uint16_t be = src[x * step];
        const uint16_t v  = (uint16_t)((be >> 8) | (be << 8));
        const uint8_t r5 = (uint8_t)((v >> 11) & 0x1F);
        const uint8_t g6 = (uint8_t)((v >> 5)  & 0x3F);
        const uint8_t b5 = (uint8_t)(v & 0x1F);
        const uint8_t r  = (uint8_t)((r5 << 3) | (r5 >> 2));
        const uint8_t g  = (uint8_t)((g6 << 2) | (g6 >> 4));
        const uint8_t b  = (uint8_t)((b5 << 3) | (b5 >> 2));
        *o++ = (uint8_t)(r - pr);
        *o++ = (uint8_t)(g - pg);
        *o++ = (uint8_t)(b - pb);
        pr = r; pg = g; pb = b;
    }
}

// Filter None on RGB332 indices of big-endian RGB565, every `step`-th pixel.
void row_pal(uint8_t* dst, const uint16_t* src, int w, int step) {
    dst[0] = 0;
    for (int x = 0; x < w; x++) {
        const uint16_t be = src[x * step];
        const uint16_t v  = (uint16_t)((be >> 8) | (be << 8));
        dst[1 + x] = (uint8_t)(((((v >> 11) & 0x1F) >> 2) << 5) |
                               ((((v >> 5) & 0x3F) >> 3) << 2) |
                               ((v & 0x1F) >> 3));
    }
}

}  // namespace

size_t png565_scratch_bytes(int w) {
    return sizeof(State) + (size_t)(w > 0 ? w : 0) * 3 + 1;
}

bool png565_encode(void* scratch, int w, int h, Png565Mode mode,
                   Png565Row row, void* row_ctx, Png565Out out, void* out_ctx) {
    if (!scratch || !row || !out) return false;
    const int  step = (mode == PNG565_HALF || mode == PNG565_HALFPAL) ? 2 : 1;
    const bool pal  = (mode == PNG565_PAL  || mode == PNG565_HALFPAL);
    const int  ow = w / step, oh = h / step;
    if (ow < 1 || oh < 1) return false;

    State* s = (State*)scratch;
    memset(s, 0, sizeof(State));
    s->out = out;
    s->out_ctx = out_ctx;
    s->adler_a = 1;
    s->cost_blocks = (mode == PNG565_SHARP);
    uint8_t* rowbuf = (uint8_t*)(s + 1);
    const int rowlen = pal ? ow + 1 : ow * 3 + 1;

    emit(s, SIG, 8);
    const uint8_t ihdr[13] = {
        (uint8_t)(ow >> 24), (uint8_t)(ow >> 16), (uint8_t)(ow >> 8), (uint8_t)ow,
        (uint8_t)(oh >> 24), (uint8_t)(oh >> 16), (uint8_t)(oh >> 8), (uint8_t)oh,
        8,                                      // bit depth
        (uint8_t)(pal ? 3 : 2),                 // colour type: palette / truecolour RGB
        0, 0, 0
    };
    chunk(s, "IHDR", ihdr, sizeof(ihdr));
    if (pal) chunk(s, "PLTE", T.pal, sizeof(T.pal));

    // zlib header: CM 8 / CINFO 7, no dictionary, check bits chosen so the
    // pair is a multiple of 31.
    out_byte(s, 0x78);
    out_byte(s, 0x01);

    for (int y = 0; y < oh && !s->err; y++) {
        const uint16_t* src = row(row_ctx, y * step);
        if (!src) { s->err = true; break; }
        if (pal) row_pal(rowbuf, src, ow, step);
        else     row_rgb(rowbuf, src, ow, step);
        raw_push(s, rowbuf, rowlen);
    }
    if (s->err) return false;

    // Always closes with a final block, even when the last push emptied the
    // buffer exactly (an empty fixed block is legal and costs 10 bits).
    deflate_block(s, s->raw, s->rawn, 1);
    s->rawn = 0;
    align(s);
    s->adler_a %= 65521u;
    s->adler_b %= 65521u;
    out_byte(s, (uint8_t)(s->adler_b >> 8)); out_byte(s, (uint8_t)s->adler_b);
    out_byte(s, (uint8_t)(s->adler_a >> 8)); out_byte(s, (uint8_t)s->adler_a);
    idat_flush(s);
    chunk(s, "IEND", nullptr, 0);
    return !s->err;
}
