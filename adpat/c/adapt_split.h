/* Split blocks (versions 92/93). Only the structure trains the mid
 * predictor. The binary lane is local to one block, even in a segment.
 * Included by adapt_crc32.h after le32 and the arithmetic coder. */
#ifndef ADAPT_SPLIT_H
#define ADAPT_SPLIT_H

#define SPLIT_HEADER 8u
#define SPLIT_SHA 1u
#define SPLIT_HEX16 2u
#define SPLIT_HEX32 3u
#define SPLIT_REF 4u
static const char split_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static inline int split_digit(unsigned c) {
    if (c >= 'A' && c <= 'Z') return (int)c - 'A';
    if (c >= 'a' && c <= 'z') return (int)c - 'a' + 26;
    if (c >= '0' && c <= '9') return (int)c - '0' + 52;
    return c == '-' ? 62 : c == '_' ? 63 : -1;
}

static inline int split_hex(unsigned c) {
    if (c >= '0' && c <= '9') return (int)c - '0';
    return c >= 'a' && c <= 'f' ? (int)c - 'a' + 10 : -1;
}

/* Return the original width, or zero for a literal. Do not split a
 * noncanonical last sextet or a prefix of a longer identifier. */
static inline size_t split_field(const uint8_t *p, size_t n, uint8_t *value, unsigned *kind) {
    size_t i;
    if (n >= 50 && !memcmp(p, "sha256=", 7) && (n == 50 || split_digit(p[50]) < 0)) {
        unsigned bits = 0, acc = 0, at = 0;
        for (i = 7; i < 50; i++) {
            int v = split_digit(p[i]);
            if (v < 0) return 0;
            acc = (acc << 6) | (unsigned)v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                value[at++] = (uint8_t)(acc >> bits);
            }
        }
        *kind = SPLIT_SHA;
        return (acc & 3) ? 0 : 50;
    }
    for (i = 0; i < n && i <= 64 && split_hex(p[i]) >= 0; i++) {}
    if (i != 32 && i != 64) return 0;
    *kind = i == 32 ? SPLIT_HEX16 : SPLIT_HEX32;
    for (size_t j = 0; j < i; j += 2)
        value[j / 2] = (uint8_t)(16 * split_hex(p[j]) + split_hex(p[j + 1]));
    return i;
}

static inline void split_render(uint8_t *out, const uint8_t *value, unsigned kind) {
    static const char hex[] = "0123456789abcdef";
    size_t i;
    if (kind == SPLIT_SHA) {
        unsigned bits = 0, acc = 0;
        memcpy(out, "sha256=", 7);
        out += 7;
        for (i = 0; i < 32; i++) {
            acc = (acc << 8) | value[i];
            bits += 8;
            while (bits >= 6) {
                bits -= 6;
                *out++ = (uint8_t)split_alphabet[(acc >> bits) & 63];
            }
        }
        *out = (uint8_t)split_alphabet[(acc << 2) & 63];
    } else {
        for (i = 0; i < (kind == SPLIT_HEX16 ? 16u : 32u); i++) {
            *out++ = (uint8_t)hex[value[i] >> 4];
            *out++ = (uint8_t)hex[value[i] & 15];
        }
    }
}

/* Decode straight into the caller's block. No second block allocation.
 * Equal coded and structure lengths designate an observed literal lane. */
static inline int split_decode(model *m, size_t raw, const uint8_t *p, size_t n, uint8_t *out) {
    size_t side, len, coded, used = 0, pos = 0, i;
    unsigned state = 0, kind = 0, index = 0;
    arith a = {0};
    const uint8_t *s;
    if (n < SPLIT_HEADER) return 0;
    side = le32(p);
    len = le32(p + 4);
    p += SPLIT_HEADER;
    if (!side || side % 16 || side > n - SPLIT_HEADER || !len || len >= raw) return 0;
    s = p + side;
    coded = n - SPLIT_HEADER - side;
    if (coded > len || (coded != len && coded < 4)) return 0;
    if (coded == len) observe_bytes(m, s, len);
    else arith_init(&a, s, coded);
    for (i = 0; i < len; i++) {
        size_t width, bytes, offset;
        uint8_t c;
        if (coded == len) c = s[i];
        else decode_bytes(m, &a, 1, &c, 0);
        if (state == 0 && !c) {
            state = 1;
            continue;
        }
        if (state == 0 || (state == 1 && !c)) {
            if (pos == raw) return 0;
            out[pos++] = c;
            state = 0;
            continue;
        }
        if (state == 1) {
            kind = c & ~SPLIT_REF;
            if (kind < SPLIT_SHA || kind > SPLIT_HEX32) return 0;
            if (c & SPLIT_REF) {
                state = 2;
                continue;
            }
        } else if (state == 2) {
            index = c;
            state = 3;
            continue;
        }
        bytes = kind == SPLIT_HEX16 ? 16 : 32;
        width = kind == SPLIT_SHA ? 50 : bytes * 2;
        if (width > raw - pos) return 0;
        if (state == 3) {
            offset = (index + 256u * c) * 16u;
            if (offset > used || bytes > used - offset) return 0;
        } else {
            if (bytes > side - used) return 0;
            offset = used;
            used += bytes;
        }
        split_render(out + pos, p + offset, kind);
        pos += width;
        state = 0;
    }
    return !state && used == side && pos == raw && (coded == len || arith_consumed_exactly(&a));
}
#endif
