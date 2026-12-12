// wr_crypto.h — the Web Remote plugin's hashes (plugins import only libc and
// libm, so the plugin carries its own): SHA-1 and base64 for the WebSocket
// handshake (RFC 6455 4.2.2), SHA-256 and HMAC-SHA256 (RFC 2104) for the
// login's challenge and answer. Header-only, plain C++, no platform headers.

#pragma once

#include <stdint.h>
#include <string.h>

namespace wr {

static inline uint32_t rol32(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }
static inline uint32_t ror32(uint32_t x, int k) { return (x >> k) | (x << (32 - k)); }

static inline uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline void put_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

// One hash's running state: words, the block being filled, the length.
struct HashState {
    uint32_t h[8];
    uint8_t  block[64];
    uint32_t fill;        // bytes in block
    uint64_t bytes;       // message length so far
};

static void sha1_block(uint32_t h[8], const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                   k = 0xCA62C1D6u; }
        const uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

static const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static void sha256_block(uint32_t h[8], const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = be32(p + 4 * i);
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = hh + s1 + ch + kSha256K[i] + w[i];
        const uint32_t s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        const uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = s0 + mj;
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

typedef void (*BlockFn)(uint32_t h[8], const uint8_t* p);

static void hash_update(HashState* s, BlockFn fn, const void* data, uint32_t n) {
    const uint8_t* p = (const uint8_t*)data;
    s->bytes += n;
    while (n) {
        uint32_t k = 64 - s->fill;
        if (k > n) k = n;
        memcpy(s->block + s->fill, p, k);
        s->fill += k;
        p += k;
        n -= k;
        if (s->fill == 64) {
            fn(s->h, s->block);
            s->fill = 0;
        }
    }
}

// The padding (0x80, zeros, the length in bits big-endian) and the words
// big-endian: nwords * 4 bytes into out.
static void hash_final(HashState* s, BlockFn fn, int nwords, uint8_t* out) {
    const uint64_t bits = s->bytes * 8;
    s->block[s->fill++] = 0x80;
    if (s->fill > 56) {
        memset(s->block + s->fill, 0, 64 - s->fill);
        fn(s->h, s->block);
        s->fill = 0;
    }
    memset(s->block + s->fill, 0, 56 - s->fill);
    put_be32(s->block + 56, (uint32_t)(bits >> 32));
    put_be32(s->block + 60, (uint32_t)bits);
    fn(s->h, s->block);
    for (int i = 0; i < nwords; i++) put_be32(out + 4 * i, s->h[i]);
}

static inline void sha1_init(HashState* s) {
    static const uint32_t iv[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    memset(s, 0, sizeof(*s));
    memcpy(s->h, iv, sizeof(iv));
}

static inline void sha256_init(HashState* s) {
    static const uint32_t iv[8] = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
    memset(s, 0, sizeof(*s));
    memcpy(s->h, iv, sizeof(iv));
}

// SHA-1 of a + b (b may be NULL): the WebSocket key and its GUID.
static inline void sha1_2(const void* a, uint32_t na, const void* b, uint32_t nb, uint8_t out[20]) {
    HashState s;
    sha1_init(&s);
    hash_update(&s, sha1_block, a, na);
    if (b) hash_update(&s, sha1_block, b, nb);
    hash_final(&s, sha1_block, 5, out);
}

static inline void sha256(const void* data, uint32_t n, uint8_t out[32]) {
    HashState s;
    sha256_init(&s);
    hash_update(&s, sha256_block, data, n);
    hash_final(&s, sha256_block, 8, out);
}

// HMAC-SHA256(key, msg): a key longer than the 64-byte block is hashed first.
static void hmac_sha256(const void* key, uint32_t nkey, const void* msg, uint32_t nmsg, uint8_t out[32]) {
    uint8_t k[64];
    memset(k, 0, sizeof(k));
    if (nkey > 64) sha256(key, nkey, k);
    else memcpy(k, key, nkey);
    uint8_t pad[64];
    uint8_t inner[32];
    HashState s;
    for (int i = 0; i < 64; i++) pad[i] = (uint8_t)(k[i] ^ 0x36);
    sha256_init(&s);
    hash_update(&s, sha256_block, pad, 64);
    hash_update(&s, sha256_block, msg, nmsg);
    hash_final(&s, sha256_block, 8, inner);
    for (int i = 0; i < 64; i++) pad[i] = (uint8_t)(k[i] ^ 0x5c);
    sha256_init(&s);
    hash_update(&s, sha256_block, pad, 64);
    hash_update(&s, sha256_block, inner, 32);
    hash_final(&s, sha256_block, 8, out);
}

// n bytes as base64 with padding, NUL-terminated: 4 * ((n + 2) / 3) + 1
// bytes of out.
static void base64(const uint8_t* p, uint32_t n, char* out) {
    static const char kAlpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t i = 0;
    char* o = out;
    for (; i + 2 < n; i += 3) {
        const uint32_t v = ((uint32_t)p[i] << 16) | ((uint32_t)p[i + 1] << 8) | p[i + 2];
        *o++ = kAlpha[(v >> 18) & 63];
        *o++ = kAlpha[(v >> 12) & 63];
        *o++ = kAlpha[(v >> 6) & 63];
        *o++ = kAlpha[v & 63];
    }
    if (i < n) {
        uint32_t v = (uint32_t)p[i] << 16;
        if (i + 1 < n) v |= (uint32_t)p[i + 1] << 8;
        *o++ = kAlpha[(v >> 18) & 63];
        *o++ = kAlpha[(v >> 12) & 63];
        *o++ = (i + 1 < n) ? kAlpha[(v >> 6) & 63] : '=';
        *o++ = '=';
    }
    *o = 0;
}

// The two buffers equal, in a time that does not depend on where they differ.
static inline bool same_bytes(const uint8_t* a, const uint8_t* b, uint32_t n) {
    uint8_t d = 0;
    for (uint32_t i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

}  // namespace wr
