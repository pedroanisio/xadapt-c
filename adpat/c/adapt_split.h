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
    static const int8_t map[256] = {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 62, -1, -1,
        52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, -1, -1, -1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
        15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, 63,
        -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
        41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    };
    return c < 256 ? map[c] : -1;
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
        /* Ten full four-sextet groups and the canonical three-sextet
         * tail hold a 32-byte digest. Reject every invalid character. */
        for (i = 0; i < 10; i++) {
            const uint8_t *q = p + 7 + 4 * i;
            int a = split_digit(q[0]), b = split_digit(q[1]);
            int c = split_digit(q[2]), d = split_digit(q[3]);
            if ((a | b | c | d) < 0) return 0;
            value[3 * i] = (uint8_t)((a << 2) | (b >> 4));
            value[3 * i + 1] = (uint8_t)((b << 4) | (c >> 2));
            value[3 * i + 2] = (uint8_t)((c << 6) | d);
        }
        {
            int a = split_digit(p[47]), b = split_digit(p[48]), c = split_digit(p[49]);
            if ((a | b | c) < 0 || (c & 3)) return 0;
            value[30] = (uint8_t)((a << 2) | (b >> 4));
            value[31] = (uint8_t)((b << 4) | (c >> 2));
        }
        *kind = SPLIT_SHA;
        return 50;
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
        memcpy(out, "sha256=", 7);
        out += 7;
        for (i = 0; i < 30; i += 3) {
            unsigned a = value[i], b = value[i + 1], c = value[i + 2];
            *out++ = (uint8_t)split_alphabet[a >> 2];
            *out++ = (uint8_t)split_alphabet[((a & 3) << 4) | (b >> 4)];
            *out++ = (uint8_t)split_alphabet[((b & 15) << 2) | (c >> 6)];
            *out++ = (uint8_t)split_alphabet[c & 63];
        }
        *out++ = (uint8_t)split_alphabet[value[30] >> 2];
        *out++ = (uint8_t)split_alphabet[((value[30] & 3) << 4) | (value[31] >> 4)];
        *out = (uint8_t)split_alphabet[(value[31] & 15) << 2];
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

/* Method 8. File sizes occupy their own arithmetic stream. Learn the
 * bit length with a small binary tree, then send the low bits verbatim.
 * A block has fewer than 5000 digest rows, so counts fit in uint16_t. */
typedef struct record_tree {
    uint16_t count[128];
} record_tree;

static inline uint32_t record_prob(const record_tree *tree, unsigned node) {
    unsigned a = tree->count[node * 2], b = tree->count[node * 2 + 1];
    return 1 + (4094u * (b + 1)) / (a + b + 2);
}

static inline void record_number(record_tree *tree, arith_enc *e, uint32_t number) {
    unsigned bits = 0, node = 1;
    for (uint32_t v = number; v; v >>= 1) bits++;
    for (int i = 5; i >= 0; i--) {
        unsigned bit = (bits >> i) & 1;
        arith_encode(e, bit, record_prob(tree, node), 12);
        node = 2 * node + bit;
        tree->count[node]++;
    }
    for (int i = (int)bits - 2; i >= 0; i--)
        arith_encode(e, (number >> i) & 1, 2048, 12);
}

static inline int record_value(record_tree *tree, arith *a, uint32_t *value) {
    unsigned node = 1;
    while (node < 64) {
        node = 2 * node + arith_decode(a, record_prob(tree, node), 12);
        tree->count[node]++;
    }
    if (node > 96) return 0;
    *value = node != 64;
    for (unsigned i = 65; i < node; i++) *value = (*value << 1) | arith_decode(a, 2048, 12);
    return 1;
}

static inline size_t record_digits(uint32_t value, uint8_t digits[10]) {
    size_t length = 0;
    do {
        digits[length++] = (uint8_t)('0' + value % 10);
        value /= 10;
    } while (value);
    return length;
}

#define RECORD_HEADER 12u
#define RECORD_DIR 0u
#define RECORD_ALIAS 1u
#define RECORD_FRAGMENT 2u
#define RECORD_END 3u
#define RECORD_SUFFIXES 7u
static const char *const record_suffix[] = {"", ".py", ".pyi", ".h", ".hpp", ".pyc"};

/* Method 11 differs from method 8 only in the number lane. File sizes
 * share statistics by suffix. For a repeated digest, send a flag and
 * omit the number when it equals the first occurrence's size. Even
 * deliberately inconsistent RECORD files must restore exactly.
 * The fixed-size index fits in the existing per-worker headroom. */
typedef struct record_numbers {
    record_tree length[RECORD_SUFFIXES];
    uint16_t low[RECORD_SUFFIXES][32][2];
    uint16_t same[2];
    uint32_t first[ADAPT_BLOCK_BYTES / 32];
} record_numbers;

static inline void record_numbers_init(record_numbers *state) {
    /* Every first[] entry is written before an in-range reference can
     * read it. Do not touch the entire size index on a small block. */
    memset(state, 0, offsetof(record_numbers, first));
}

static inline uint32_t record_pair_prob(const uint16_t count[2], unsigned prior) {
    return 1 + (4094u * (count[1] + prior)) / (count[0] + count[1] + 2 * prior);
}

static inline void record_numbers_put(record_numbers *state, arith_enc *e, unsigned suffix,
                                      unsigned type, size_t index, uint32_t value) {
    record_tree *tree = &state->length[suffix];
    unsigned bits = 0, node = 1;
    if (type == 2) {
        unsigned same = value == state->first[index];
        arith_encode(e, same, record_pair_prob(state->same, 1), 12);
        state->same[same]++;
        if (same) return;
    } else {
        state->first[index] = value;
    }
    for (uint32_t v = value; v; v >>= 1) bits++;
    for (int i = 5; i >= 0; i--) {
        unsigned bit = (bits >> i) & 1;
        arith_encode(e, bit, record_prob(tree, node), 12);
        node = 2 * node + bit;
        tree->count[node]++;
    }
    for (int i = (int)bits - 2; i >= 0; i--) {
        uint16_t *count = state->low[suffix][i];
        unsigned bit = (value >> i) & 1;
        arith_encode(e, bit, record_pair_prob(count, 8), 12);
        count[bit]++;
    }
}

static inline int record_numbers_get(record_numbers *state, arith *a, unsigned suffix,
                                     unsigned type, size_t index, uint32_t *value) {
    record_tree *tree = &state->length[suffix];
    unsigned node = 1;
    if (type == 2) {
        unsigned same = arith_decode(a, record_pair_prob(state->same, 1), 12);
        state->same[same]++;
        if (same) {
            *value = state->first[index];
            return 1;
        }
    }
    while (node < 64) {
        node = 2 * node + arith_decode(a, record_prob(tree, node), 12);
        tree->count[node]++;
    }
    if (node > 96) return 0;
    *value = node != 64;
    for (int i = (int)node - 66; i >= 0; i--) {
        uint16_t *count = state->low[suffix][i];
        unsigned bit = arith_decode(a, record_pair_prob(count, 8), 12);
        count[bit]++;
        *value = (*value << 1) | bit;
    }
    if (type == 1) state->first[index] = *value;
    return 1;
}


/* Stream tokens into the output block. Each block starts with empty
 * history. 256 is an end-of-stream sentinel, never a literal. */
typedef struct token_input {
    arith a;
    const uint8_t *literal;
    model *m;
    size_t left;
} token_input;

static inline unsigned token_get(token_input *r) {
    uint8_t b;
    if (!r->left) return 256;
    r->left--;
    if (r->literal) return *r->literal++;
    decode_bytes(r->m, &r->a, 1, &b, 0);
    return b;
}

static inline int token_begin(token_input *r, model *m, const uint8_t *p, size_t coded) {
    r->m = m;
    if (coded == r->left) {
        r->literal = p;
        observe_bytes(m, p, coded);
    } else {
        if (coded < 4 || coded > r->left) return 0;
        arith_init(&r->a, p, coded);
    }
    return 1;
}

/* A fixed synthetic path prior, independent of any input corpus. Its
 * bytes are part of the new RECORD wire methods; never change them in
 * place. Only a fresh predictor may observe this data. */
static inline void record_cold_prior(model *m) {
    static const uint8_t training[] =
        "\000\000package/\000__init__\007base\007config\007constants\007core\007helpers\007interf"
        "ace\012main\007models\007settings\007utils\007version\012builder\007loader\007parser\007"
        "reader\007writer\007server\007client\007handler\007processor\007factory\007\000\010tests"
        "/\000__init__\007test_config\012test_core\007test_models\007test_utils\007test_version"
        "\007test_interface\007test_reader\007test_writer\007test_server\007test_client\007test_p"
        "arser\007test_factory\007\000\010module/\000__init__\007_internal\007_private\007common"
        "\007get_value\007get_values\007set_value\012set_values\012types\007typing\007abstract"
        "\007adapter\007backend\007cache\007manager\007registry\007serializer\007validator\012ope"
        "rations\007\000\010data/\000example.json\004example.txt\004README.md\004LICENSE.txt\004c"
        "onfiguration.yaml\004data.csv\004values.json\004template.html\004\000\010include/\000api"
        "\015config\020definitions\015internal\020implementation\015algorithm\015container\020sto"
        "rage\015memory\015interface\020runtime\020platform\015utility\015\000\010subsystem/\000_"
        "_init__\007engine\007generator\007iterator\012scheduler\007transform\007configuration"
        "\007exception\007exceptions\007errors\007logging\007events\007plugin\012handlers\007asyn"
        "c_io\012network\007connection\007request\012response\007\000\010resources/\000example.cs"
        "s\004example.js\004index.html\004style.css\004image.png\004icon.svg\004schema.json\004"
        "\000\010examples/\000__init__\007basic_example\007advanced_example\007sample_code\012qui"
        "ck_start\007use_case\007usage\007demo\007tutorial\007\000\001roject/library/\000__init__"
        "\007_internal\007_compat\007_version\007array\007binary\007buffer\007collection\012compa"
        "t\012context\007dynamic\012exception\007executor\012format\007filesystem\007function\007"
        "groups\007import\007internal\012io\007keys\007math\007memory\007module\007object\007opti"
        "ons\007path\007platform\007process\007profile\012record\007reference\007registry\007reso"
        "urce\007result\012runtime\007stream\007string\012structure\007system\007table\007task"
        "\007thread\007token\007trace\007transform\012types\007validation\007value\007vector\007v"
        "ersion\007worker\007\000\020tests/\000__init__\007test_array\007test_binary\007test_buff"
        "er\007test_collection\012test_context\007test_dynamic\012test_exception\007test_executor"
        "\007test_format\007test_filesystem\012test_function\007test_import\007test_internal\007t"
        "est_memory\007test_module\007test_object\007test_options\007test_path\007test_platform"
        "\007test_process\007test_profile\007test_record\007test_reference\012test_registry\007te"
        "st_resource\007test_result\007test_runtime\007test_stream\007test_string\007test_structu"
        "re\012test_system\007test_table\007test_task\012test_thread\007test_token\007test_trace"
        "\007test_transform\007test_types\007test_validation\007test_value\007test_vector\007test"
        "_version\007test_worker\007\000\010include/library/\000algorithm\020allocator\015array"
        "\020atomic\015base\020buffer\020common\020compatibility\020container\015context\015conve"
        "rsion\015definitions\020detail\015error\020exception\020file\020function\015header\015io"
        "\020iterator\015limits\020map\020math\020memory\020mutex\020numeric\020platform\020queue"
        "\015random\015range\015runtime\020set\015string\015tensor\020thread\020tuple\015type\020"
        "unicode\020utility\015vector\015version\015\000\010metadata/\000README.md\004LICENSE.md"
        "\004MANIFEST.in\004METADATA\007RECORD\007INSTALLER\007WHEEL\007entry_points.txt\004top_l"
        "evel.txt\004";
    observe_bytes(m, training, sizeof(training) - 1);
}

static inline int record_decode(model *m, size_t raw, const uint8_t *p, size_t n, uint8_t *out, int extended) {
    record_numbers number_state;
    record_tree tree = {{0}};
    token_input r = {0};
    arith numbers;
    size_t side, sizes, coded, pos = 0, used = 0, dir = 0, prefix = 0, names = 0;
    size_t extension = 0, extlen = 0;
    uint32_t starts[256];
    uint8_t lengths[256];
    if (n < RECORD_HEADER) return 0;
    side = le32(p);
    sizes = le32(p + 4);
    r.left = le32(p + 8);
    p += RECORD_HEADER;
    n -= RECORD_HEADER;
    if (!side || side % 32 || side > ADAPT_BLOCK_BYTES || side > n || sizes < 4 || sizes > n - side || !r.left || r.left > raw) return 0;
    if (extended) record_numbers_init(&number_state);
    arith_init(&numbers, p + side, sizes);
    coded = n - side - sizes;
    if (!token_begin(&r, m, p + side + sizes, coded)) return 0;
    while (r.left) {
        unsigned c = token_get(&r), type, suffix;
        size_t start, stem, len;
        if (c == RECORD_FRAGMENT) {
            unsigned lo = token_get(&r);
            unsigned hi = token_get(&r);
            size_t count = lo + 256u * hi;
            if (lo > 255 || hi > 255 || !count || count > raw - pos || count > r.left) return 0;
            while (count--) out[pos++] = (uint8_t)token_get(&r);
            continue;
        }
        if (c == RECORD_DIR) {
            unsigned shared = token_get(&r);
            if (shared > 255 || shared > prefix || shared > raw - pos) return 0;
            if (shared) memcpy(out + pos, out + dir, shared);
            dir = pos;
            pos += shared;
            while ((c = token_get(&r)) != RECORD_DIR) {
                if (c > 255 || pos == raw) return 0;
                out[pos++] = (uint8_t)c;
            }
            prefix = pos - dir;
            c = token_get(&r);
        } else {
            if (prefix > raw - pos) return 0;
            if (prefix) memcpy(out + pos, out + dir, prefix);
            pos += prefix;
        }
        start = pos;
        if (c == RECORD_ALIAS) {
            unsigned back = token_get(&r);
            size_t slot = (names - back - 1) & 255;
            if (back >= names || back > 255 || !lengths[slot] || lengths[slot] > raw - pos) return 0;
            memcpy(out + pos, out + starts[slot], lengths[slot]);
            pos += lengths[slot];
            c = token_get(&r);
        }
        while (c >= 32) {
            if (pos == raw || c > 255) return 0;
            out[pos++] = (uint8_t)c;
            c = token_get(&r);
        }
        if (c < RECORD_END || c >= RECORD_END + RECORD_SUFFIXES * 3) return 0;
        suffix = (c - RECORD_END) / 3;
        type = (c - RECORD_END) % 3;
        if (suffix == RECORD_SUFFIXES - 1) {
            if (type || !extlen || extlen > raw - pos) return 0;
            len = extlen;
            memcpy(out + pos, out + extension, len);
        } else {
            len = strlen(record_suffix[suffix]);
            if (len > raw - pos) return 0;
            memcpy(out + pos, record_suffix[suffix], len);
        }
        pos += len;
        if (raw - pos < 4) return 0;
        if (!type) {
            for (stem = start; stem < pos && out[stem] != '.'; stem++) {}
            starts[names & 255] = (uint32_t)start;
            lengths[names++ & 255] = stem - start > 255 ? 0 : (uint8_t)(stem - start);
            extension = stem;
            extlen = pos - stem;
            memcpy(out + pos, ",,\r\n", 4);
            pos += 4;
        } else {
            size_t offset = used;
            uint8_t digits[10];
            uint32_t value;
            if (type == 2) {
                unsigned lo = token_get(&r);
                unsigned hi = token_get(&r);
                offset = (lo + 256u * hi) * 32u;
                if (lo > 255 || hi > 255 || offset >= used) return 0;
            } else {
                if (used == side) return 0;
                used += 32;
            }
            if (extended) {
                if (!record_numbers_get(&number_state, &numbers, suffix, type, offset / 32, &value)) return 0;
            } else if (!record_value(&tree, &numbers, &value)) return 0;
            len = record_digits(value, digits);
            if (54 + len > raw - pos) return 0;
            out[pos++] = ',';
            split_render(out + pos, p + offset, SPLIT_SHA);
            pos += 50;
            out[pos++] = ',';
            while (len) out[pos++] = digits[--len];
            out[pos++] = '\r';
            out[pos++] = '\n';
        }
    }
    return pos == raw && used == side && arith_consumed_exactly(&numbers) &&
           (r.literal || arith_consumed_exactly(&r.a));
}

static inline int record_warm_decode(model *m, size_t raw, const uint8_t *p, size_t n, uint8_t *out) {
    if (m->n || n < 2 || (p[0] != 8 && p[0] != 11)) return 0;
    record_cold_prior(m);
    return record_decode(m, raw, p + 1, n - 1, out, p[0] == 11);
}

/* Method 12 wraps a normal RECORD block with an implicit Python cache
 * row transform. All rows must be complete, sorted by unique path, and
 * a generated cache path must match a literal empty-field row. The
 * interpreter tag is stored, not inferred from the decoder's host. */
#define RECORD_PAIR_HEADER 8u
#define RECORD_PAIR_ROWS 8192u
#define RECORD_PAIR_TAG_MAX 8u
#define RECORD_PAIR_MIN 24u
typedef struct record_pair_row {
    const uint8_t *p;
    uint16_t path, len;
} record_pair_row;

static inline int record_pair_read(record_pair_row *row, const uint8_t *p, size_t n) {
    const uint8_t *end = memchr(p, '\n', n), *comma;
    size_t path, len;
    if (!end || end - p < 4 || end - p >= 1024 || end[-1] != '\r') return 0;
    len = (size_t)(end - p) + 1;
    comma = memchr(p, ',', len);
    if (!comma || comma == p || end - comma < 3) return 0;
    path = (size_t)(comma - p);
    for (size_t i = 0; i < path; i++) if (p[i] < 32) return 0;
    if (len != path + 4 && (len < path + 55 || memcmp(comma + 1, "sha256=", 7))) return 0;
    if (len == path + 4 && comma[1] != ',') return 0;
    row->p = p;
    row->path = (uint16_t)path;
    row->len = (uint16_t)len;
    return 1;
}

static inline int record_pair_cmp(const record_pair_row *a, const record_pair_row *b) {
    size_t n = a->path < b->path ? a->path : b->path;
    int c = memcmp(a->p, b->p, n);
    return c ? c : (int)a->path - (int)b->path;
}

static inline int record_pair_sort(const void *a, const void *b) {
    return record_pair_cmp((const record_pair_row *)a, (const record_pair_row *)b);
}

static inline int record_pair_source(const record_pair_row *r) {
    return r->len != r->path + 4 && r->path > 3 && !memcmp(r->p + r->path - 3, ".py", 3);
}

/* Create a source's unique derived cache row. A path without a directory
 * uses the same convention. A bounded output buffer is checked before
 * every copy; return the row size, or zero. */
static inline size_t record_pair_render(const record_pair_row *r, const uint8_t *tag, size_t taglen,
                                        uint8_t *out, size_t cap) {
    static const char folder[] = "__pycache__/";
    static const char prefix[] = ".cpython-";
    size_t dir = r->path - 3, stem, len;
    while (dir && r->p[dir - 1] != '/') dir--;
    stem = r->path - 3 - dir;
    len = dir + sizeof(folder) - 1 + stem + sizeof(prefix) - 1 + taglen + 8;
    if (!stem || len > cap || len > 1024) return 0;
    memcpy(out, r->p, dir);
    out += dir;
    memcpy(out, folder, sizeof(folder) - 1);
    out += sizeof(folder) - 1;
    memcpy(out, r->p + dir, stem);
    out += stem;
    memcpy(out, prefix, sizeof(prefix) - 1);
    out += sizeof(prefix) - 1;
    memcpy(out, tag, taglen);
    memcpy(out + taglen, ".pyc,,\r\n", 8);
    return len;
}

static inline int record_pair_decode(model *m, size_t raw, const uint8_t *p, size_t n, uint8_t *out) {
    uint8_t compact[ADAPT_BLOCK_BYTES], made[ADAPT_BLOCK_BYTES];
    record_pair_row rows[RECORD_PAIR_ROWS];
    size_t reduced, taglen, bits, masks, pos = 0, used = 0, count = 0, bit = 0, wrote = 0;
    const uint8_t *tag, *mask;
    unsigned inner, warm;
    int ordered = 1;
    record_pair_row prev = {0}, row;
    if (n < RECORD_PAIR_HEADER) return 0;
    reduced = le32(p);
    bits = p[4] + 256u * p[5];
    taglen = p[6];
    inner = p[7] & 127u;
    warm = p[7] >> 7;
    masks = (bits + 7) / 8;
    if (!reduced || reduced >= raw || !taglen || taglen > RECORD_PAIR_TAG_MAX ||
        (inner != 8 && inner != 11) || RECORD_PAIR_HEADER + taglen + masks >= n) return 0;
    tag = p + RECORD_PAIR_HEADER;
    mask = tag + taglen;
    for (size_t i = 0; i < taglen; i++) if (tag[i] < '0' || tag[i] > '9') return 0;
    if ((bits & 7) && (mask[masks - 1] >> (bits & 7))) return 0;
    p = mask + masks;
    n -= RECORD_PAIR_HEADER + taglen + masks;
    if (warm) {
        if (m->n) return 0;
        record_cold_prior(m);
    }
    if (!record_decode(m, reduced, p, n, compact, inner == 11)) return 0;
    while (pos < reduced) {
        size_t len;
        if (!record_pair_read(&row, compact + pos, reduced - pos) ||
            (pos && record_pair_cmp(&prev, &row) >= 0)) return 0;
        prev = row;
        pos += row.len;
        if (!record_pair_source(&row)) continue;
        if (bits) {
            if (bit == bits) return 0;
            {
                unsigned included = mask[bit / 8] & (1u << (bit & 7));
                bit++;
                if (!included) continue;
            }
        }
        if (count == RECORD_PAIR_ROWS || used >= raw - reduced) return 0;
        len = record_pair_render(&row, tag, taglen, made + used, raw - reduced - used);
        if (!len) return 0;
        rows[count].p = made + used;
        rows[count].len = (uint16_t)len;
        rows[count].path = (uint16_t)(len - 4);
        if (count && record_pair_cmp(rows + count - 1, rows + count) >= 0) ordered = 0;
        used += len;
        count++;
    }
    if ((bits && bit != bits) || used != raw - reduced || count < RECORD_PAIR_MIN) return 0;
    if (!ordered) qsort(rows, count, sizeof(*rows), record_pair_sort);
    for (size_t i = 1; i < count; i++) if (record_pair_cmp(rows + i - 1, rows + i) >= 0) return 0;
    pos = 0;
    if (!record_pair_read(&row, compact, reduced)) return 0;
    for (size_t i = 0; i < count; i++) {
        while (pos < reduced) {
            int cmp = record_pair_cmp(&row, rows + i);
            if (!cmp) return 0;
            if (cmp > 0) break;
            memcpy(out + wrote, row.p, row.len);
            wrote += row.len;
            pos += row.len;
            if (pos < reduced && !record_pair_read(&row, compact + pos, reduced - pos)) return 0;
        }
        memcpy(out + wrote, rows[i].p, rows[i].len);
        wrote += rows[i].len;
    }
    memcpy(out + wrote, compact + pos, reduced - pos);
    return wrote + reduced - pos == raw;
}

/* Method 10 has its own tag space. No lookups survive a block. A
 * numeric reference reads a fixed-width unsigned decimal in the output,
 * so intervening literals and different line lengths need no state. */
#define FIELD_UUID 1u
#define FIELD_COPY 2u

static inline int field_number(const uint8_t *p, size_t width, uint64_t *value) {
    uint64_t v = 0;
    for (size_t i = 0; i < width; i++) {
        unsigned d = (unsigned)p[i] - '0';
        if (d > 9) return 0;
        v = v * 10 + d;
    }
    *value = v;
    return 1;
}

static inline int field_dash(size_t i) {
    return i == 8 || i == 13 || i == 18 || i == 23;
}

static inline int fields_decode(model *m, size_t raw, const uint8_t *p, size_t n, uint8_t *out) {
    token_input r = {0};
    size_t side, coded, used = 0, pos = 0;
    if (n < SPLIT_HEADER) return 0;
    side = le32(p);
    r.left = le32(p + 4);
    p += SPLIT_HEADER;
    if (side % 16 || side > n - SPLIT_HEADER || !r.left || r.left >= raw) return 0;
    coded = n - SPLIT_HEADER - side;
    if (!token_begin(&r, m, p + side, coded)) return 0;
    while (r.left) {
        unsigned c = token_get(&r);
        if (pos == raw) return 0;
        if (c) {
            out[pos++] = (uint8_t)c;
            continue;
        }
        c = token_get(&r);
        if (!c) {
            out[pos++] = 0;
        } else if (c == FIELD_UUID) {
            static const char hex[] = "0123456789abcdef";
            if (raw - pos < 36 || side - used < 16) return 0;
            for (size_t j = 0; j < 36;) {
                if (field_dash(j)) {
                    out[pos++] = '-';
                    j++;
                } else {
                    out[pos++] = (uint8_t)hex[p[used] >> 4];
                    out[pos++] = (uint8_t)hex[p[used++] & 15];
                    j += 2;
                }
            }
        } else {
            size_t distance, width = c;
            if (r.left < 3) return 0;
            distance = token_get(&r);
            distance += 256u * token_get(&r);
            if (distance > pos) return 0;
            if (c == FIELD_COPY) {
                if (r.left < 2) return 0;
                width = token_get(&r);
                width += 256u * token_get(&r);
                if (width < 64 || width > distance || width > raw - pos) return 0;
                memcpy(out + pos, out + pos - distance, width);
            } else {
                uint64_t v;
                unsigned delta = token_get(&r);
                if (width < 6 || width > 18 || width > distance || width > raw - pos ||
                    !field_number(out + pos - distance, width, &v) || v + delta < 128) return 0;
                v = v + delta - 128;
                for (size_t j = width; j; j--) {
                    out[pos + j - 1] = (uint8_t)('0' + v % 10);
                    v /= 10;
                }
                if (v) return 0;
            }
            pos += width;
        }
    }
    return used == side && pos == raw && (r.literal || arith_consumed_exactly(&r.a));
}
#endif
