/*
 * adapt_encode.c — the encoding entry points: the sizes for an input and a
 * budget, the streaming and in-memory encoders, and the proof that what
 * was written decodes back. The model and framing rules shared with the
 * decoder are defined in adapt_model.h.
 *
 * Authored by Pedro Anisio de Luna e Silva (pedroanisio@faz.ai), 2026-09-12.
 *
 * Three block methods keep the encoder's and decoder's model states equal
 * no matter which way a block went: modeled (1), the payload an
 * arithmetic-coded stream; stored, observed (0), the raw bytes, which the
 * model has already learned and the decoder feeds through it too; stored,
 * skipped (2), the raw bytes of a block a histogram and a repeat scan found
 * no evidence of compressing, which neither side runs the predictor over.
 * The trailer carries the length and checksum because the encoder learns
 * them last: it reads its input once and writes as it goes. The class-
 * history width is chosen from the first block by three trial encodings of
 * its first 32 KiB and carried in the header; a first block the model
 * would not run on declines the context.
 */
/* For the tables' mapping (adapt_model.h): mmap, MAP_ANONYMOUS, madvise. */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif
#include "adapt.h"
#include "adapt_model.h"
#include "adapt_text.h"

#include <stdlib.h>
#include <string.h>
#ifdef ADAPT_THREADS
#include <pthread.h>
#endif

/* Bytes of the first block the encoder codes under each class-history
 * width before choosing one for the file. */
#define CLASS_SAMPLE ((size_t)1 << 15)
/* A lean context set must code the sample this fraction smaller than the
 * full set to be considered, and the whole first block this fraction
 * smaller to be kept. */
#define SET_MARGIN(size) ((size) - (size) / 512)
#define PROOF_MARGIN(size) ((size) - (size) / 256)
/* Coded bytes a sample must produce before its ranking of the widths
 * counts. */
#define CLASS_EVIDENCE 2048
/* A class-history width the sample puts within this fraction of none,
 * either way, is proved on the whole first block instead — on an input
 * the sizer gave a table of CLASS_PROOF_TABLE_LOG blocks or more (4 MiB
 * and up at the tiers that hold it), where the proof's two block codings
 * are a small part of the encode and the width has the length to pay. */
#define CLASS_BAND 256
#define CLASS_PROOF_TABLE_LOG 21
/* Order-0 entropy, in 1/256 bits per byte, above which a block may be
 * stored without modeling if it has no repeated sequences: 7.94 bits. */
#define SKIP_ENTROPY_256 2033
/* Blocks the encoder may run ahead of its verifier thread. Built with
 * ADAPT_THREADS the port runs the same queue on a POSIX thread; without
 * it each block is proven before the next is coded, and the memory the
 * queue would take is counted either way so the two refuse the same
 * budgets. */
#define VERIFY_QUEUE 2
/* Bytes of the repeat scans' window. */
#define SCAN 8
/* Grow recall to the format limit only when budget remains after table
 * and window allocation. Normal/fast use the separate cap below. */
#define RECALL_LOG_SPARE 24
/* The window a context-first sizing serves before it turns to the recall
 * index and the table's fraction, on an input longer than this whose
 * table stays below its target: 64 MiB (adapt_sizes_prioritize_context). */
#define WINDOW_LOG_SERVED 26
/* Recall growth cap for the normal and fast profiles. */
#define RECALL_LOG_SPARE_NORMAL 22
/* The most bytes a block's coded form can take: at most four settled bytes
 * per bit, eight bits for the byte that crosses the line, four final. */
#define CODED_SLACK 36

/* ------------------------------------------------------------------------
 * Sizes
 * --------------------------------------------------------------------- */

int adapt_sizes_valid(adapt_sizes sizes) {
    return sizes_valid(sizes);
}

uint64_t adapt_encode_memory_bound(adapt_sizes sizes) {
    /* With the x86 transform the encoder keeps the untransformed block as
     * well, for the proof to compare against. */
    return adapt_decode_memory_bound(sizes) + ((sizes.x86 || sizes.bmp) ? (uint64_t)ADAPT_BLOCK_BYTES : 0);
}

uint64_t adapt_verified_memory_bound(adapt_sizes sizes) {
    return adapt_encode_memory_bound(sizes) + adapt_model_bytes(sizes) +
           (uint64_t)(VERIFY_QUEUE + 2) * 2 * ((uint64_t)ADAPT_BLOCK_BYTES + ADAPT_BLOCK_HEADER_BYTES + CODED_SLACK);
}

adapt_sizes adapt_sizes_max(adapt_sizes sizes) {
    sizes.max = 1;
    sizes.fast = 0;
    sizes.mid = 0;
    sizes.split = 0;
    sizes.keys = ADAPT_KEYS_CLASSIC;
    sizes.adaptive = 0;
    sizes.bmp = 0;
    sizes.bmp_offset = sizes.bmp_width = sizes.bmp_rows = 0;
    return sizes;
}

adapt_sizes adapt_sizes_mid(adapt_sizes sizes) {
    sizes.mid = 1;
    sizes.split = 0;
    sizes.fast = 0;
    sizes.max = 0;
    sizes.keys = ADAPT_KEYS_CLASSIC;
    sizes.compact = 0;
    sizes.lean = 0;
    sizes.table_frac = 0;
    sizes.low_start = 0;
    sizes.model2 = 0;
    sizes.precise = 0;
    sizes.adaptive = 0;
    sizes.bmp = 0;
    sizes.bmp_offset = sizes.bmp_width = sizes.bmp_rows = 0;
    sizes.set_code = 0;
    sizes.contexts = ADAPT_CONTEXTS_AUTO;
    return sizes;
}

adapt_sizes adapt_sizes_fast(adapt_sizes sizes) {
    sizes.fast = 1;
    sizes.mid = 0;
    sizes.split = 0;
    sizes.keys = ADAPT_KEYS_CLASSIC;
    sizes.max = 0;
    sizes.compact = 0;
    sizes.lean = 0;
    sizes.table_frac = 0;
    sizes.low_start = 0;
    sizes.model2 = 0;
    sizes.precise = 0;
    sizes.adaptive = 0;
    sizes.bmp = 0;
    sizes.bmp_offset = sizes.bmp_width = sizes.bmp_rows = 0;
    if (sizes.table_log > ADAPT_FAST_TABLE_LOG_MAX) {
        sizes.table_log = ADAPT_FAST_TABLE_LOG_MAX;
    }
    sizes.set_code = 0;
    sizes.period = 0;
    sizes.contexts = ADAPT_CONTEXTS_AUTO;
    return sizes;
}

/* Container — detect_period: byte equality per lag up to ADAPT_PERIOD_MAX
 * on the first sample; the strongest short lag is the stride, the period
 * the strongest multiple of it that stands out from the other multiples
 * and from its neighbours. Integer arithmetic, so both codecs decide alike. */
static int compare_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

uint16_t adapt_detect_period(const uint8_t *sample, size_t n) {
    const size_t STRIDE_MAX = 64;
    size_t max_lag, lag, stride = 0, period = 0, k, count;
    uint32_t stride_score = 0, best = 0, median, neighbours, *scores, *multiples;
    if (n > ((size_t)1 << 15)) {
        n = (size_t)1 << 15;
    }
    if (n < 4096) {
        return 0;
    }
    max_lag = ADAPT_PERIOD_MAX < n / 4 ? ADAPT_PERIOD_MAX : n / 4;
    scores = calloc(max_lag + 2, sizeof(uint32_t));
    if (scores == NULL) {
        return 0;
    }
    for (lag = 1; lag <= max_lag; lag++) {
        size_t i, equal = 0;
        for (i = lag; i < n; i++) {
            equal += sample[i] == sample[i - lag];
        }
        scores[lag] = (uint32_t)((uint64_t)equal << 16) / (uint32_t)(n - lag);
    }
    for (lag = 1; lag <= STRIDE_MAX && lag <= max_lag; lag++) {
        if (scores[lag] >= stride_score) {
            stride_score = scores[lag];
            stride = lag;
        }
    }
    if (stride == 0 || stride_score < (1u << 14)) {
        free(scores);
        return 0;
    }
    for (lag = 2 * stride; lag <= max_lag; lag += stride) {
        if (scores[lag] > best) {
            best = scores[lag];
            period = lag;
        }
    }
    if (period == 0 || best < stride_score / 4 * 3) {
        free(scores);
        return 0;
    }
    count = max_lag / stride - 1;
    multiples = malloc(count * sizeof(uint32_t));
    if (multiples == NULL) {
        free(scores);
        return 0;
    }
    for (k = 2; k <= max_lag / stride; k++) {
        multiples[k - 2] = scores[k * stride];
    }
    qsort(multiples, count, sizeof(uint32_t), compare_u32);
    median = multiples[count / 2];
    free(multiples);
    neighbours = scores[period - 1] > scores[period + 1] ? scores[period - 1] : scores[period + 1];
    free(scores);
    if (best < median / 20 * 21 || best < neighbours / 2 * 3) {
        return 0;
    }
    return (uint16_t)period;
}

/* floor(log2(max(n, 1))) + 1 */
static unsigned bits(uint64_t n) {
    unsigned b = 0;
    if (n == 0) {
        n = 1;
    }
    while (n != 0) {
        b++;
        n >>= 1;
    }
    return b;
}

static uint8_t clamp_u8(unsigned v, uint8_t lo, uint8_t hi) {
    return v < lo ? lo : (v > hi ? hi : (uint8_t)v);
}

uint8_t adapt_table_log_for(uint64_t length) {
    unsigned b = bits(length);
    uint8_t sweet = clamp_u8(b + 5, 18, 20);
    uint8_t grown = clamp_u8(b > 2 ? b - 2 : 0, 18, TABLE_LOG_MAX);
    return sweet > grown ? sweet : grown;
}

static adapt_status sizes_for_input_profile(int length_known, uint64_t length, uint64_t max_memory, int max, unsigned adaptive,
                                            adapt_sizes *sizes, adapt_error *error) {
    adapt_sizes floor = {0}, s = {0};
    uint64_t (*bound)(adapt_sizes);
    uint8_t cap;
    if (sizes == NULL) {
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    }
    floor.table_log = TABLE_LOG_MIN;
    floor.match_log = MATCH_LOG_MIN;
    floor.window_log = WINDOW_LOG_MIN;
    floor.class_code = 0;
    floor.set_code = 0;
    floor.fast = 0;
    floor.period = 0;
    floor.segmented = 0;
    floor.max = (uint8_t)max;
    floor.x86 = 0;
    floor.archive = 0;
    floor.adaptive = (uint8_t)adaptive;
    /* the max profile is written as its second model (ADAPT_SIZING_MODEL2) */
    floor.model2 = (uint8_t)(max && !adaptive);
    bound = (!length_known && adapt_verified_memory_bound(floor) <= max_memory) ? adapt_verified_memory_bound
                                                                                : adapt_encode_memory_bound;
    if (length_known) {
        s.table_log = clamp_u8(bits(length) + 5, 18, 20);
        s.match_log = clamp_u8(bits(length), 12, 20);
    } else {
        s.table_log = 20;
        s.match_log = 20;
    }
    s.window_log = WINDOW_LOG_MIN;
    s.class_code = 0;
    s.set_code = 0;
    s.fast = 0;
    s.period = 0;
    s.segmented = 0;
    s.max = (uint8_t)max;
    s.x86 = 0;
    s.archive = 0;
    s.adaptive = (uint8_t)adaptive;
    s.model2 = (uint8_t)(max && !adaptive);
    while (bound(s) > max_memory) {
        uint64_t table_bytes = (uint64_t)16 << s.table_log;
        uint64_t match_bytes = (uint64_t)4 << s.match_log;
        if (s.table_log > TABLE_LOG_MIN && (table_bytes >= match_bytes || s.match_log == MATCH_LOG_MIN)) {
            s.table_log--;
        } else if (s.match_log > MATCH_LOG_MIN) {
            s.match_log--;
        } else {
            break;
        }
    }
    /* The largest window the budget holds, no larger than the input. */
    cap = length_known ? clamp_u8(bits(length > 0 ? length - 1 : 0), WINDOW_LOG_MIN, WINDOW_LOG_MAX) : WINDOW_LOG_MAX;
    for (;;) {
        adapt_sizes wider = s;
        if (s.window_log >= cap) {
            break;
        }
        wider.window_log = s.window_log + 1;
        if (bound(wider) > max_memory) {
            break;
        }
        s.window_log = wider.window_log;
    }
    /* The table past its sweet spot, once the window has all it can use;
     * then the recall index past its usual cap, to RECALL_LOG_SPARE, from
     * what is left: a budget with room to spare keeps more of a long
     * input's positions (enwik8 at the default budget: 2^22 entries,
     * 18,544,485 -> 18,509,977 bytes with --allocation context), and one
     * without gives the index nothing the table or the window wanted. */
    if (length_known) {
        uint8_t target = adapt_table_log_for(length);
        uint8_t recall = clamp_u8(bits(length > 0 ? length - 1 : 0), MATCH_LOG_MIN, max ? RECALL_LOG_SPARE : RECALL_LOG_SPARE_NORMAL);
        while (s.window_log == cap && s.table_log < target) {
            adapt_sizes larger = s;
            larger.table_log = s.table_log + 1;
            if (bound(larger) > max_memory) {
                break;
            }
            s.table_log = larger.table_log;
        }
        while (s.window_log == cap && s.match_log < recall) {
            adapt_sizes larger = s;
            larger.match_log = s.match_log + 1;
            if (bound(larger) > max_memory) {
                break;
            }
            s.match_log = larger.match_log;
        }
    }
    if (check_memory(adapt_encode_memory_bound(s), max_memory, error) != ADAPT_OK) {
        return ADAPT_ERROR_MEMORY_LIMIT;
    }
    /* the text transform pays from ADAPT_TEXT_MIN_BYTES; a length unknown
     * cannot be judged, so a pipe gets it only when asked for */
    s.text = (uint8_t)(length_known && length >= ADAPT_TEXT_MIN_BYTES ? ADAPT_TEXT_AUTO : ADAPT_TEXT_OFF);
    *sizes = s;
    return fail(error, ADAPT_OK, 0, 0);
}

adapt_status adapt_sizes_for_input(int length_known, uint64_t length, uint64_t max_memory, adapt_sizes *sizes,
                                   adapt_error *error) {
    return sizes_for_input_profile(length_known, length, max_memory, 0, 0, sizes, error);
}

adapt_status adapt_sizes_for_input_max(int length_known, uint64_t length, uint64_t max_memory, adapt_sizes *sizes,
                                       adapt_error *error) {
    return sizes_for_input_profile(length_known, length, max_memory, 1, 0, sizes, error);
}

adapt_status adapt_sizes_for_input_adaptive(int length_known, uint64_t length, uint64_t max_memory,
                                           unsigned mode, adapt_sizes *sizes, adapt_error *error) {
    if (mode > 3) return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, mode, 3);
    return sizes_for_input_profile(length_known, length, max_memory, 0, mode, sizes, error);
}

adapt_status adapt_sizes_for_input_max_adaptive(int length_known, uint64_t length, uint64_t max_memory,
                                           unsigned mode, adapt_sizes *sizes, adapt_error *error) {
    if (mode > 3) return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, mode, 3);
    return sizes_for_input_profile(length_known, length, max_memory, 1, mode, sizes, error);
}

/* Segmented encoding: output bounds, per-worker memory and model sizing.
 * Sizes depend on the requested count, while scheduling can use fewer
 * workers without changing the serialized segments. */
uint64_t adapt_segment_out_bound(uint64_t segment_bytes) {
    return 1 + segment_bytes + (segment_bytes + ADAPT_BLOCK_BYTES - 1) / ADAPT_BLOCK_BYTES * ADAPT_BLOCK_HEADER_BYTES;
}

uint64_t adapt_threads_encode_memory_bound(adapt_sizes sizes, uint64_t threads, uint64_t segment_bytes) {
    uint64_t each = adapt_model_bytes(sizes) + block_workspace() + adapt_segment_out_bound(segment_bytes);
    return saturating_add(saturating_mul(each, threads), HEADROOM);
}

/* A policy affects resource allocation only; the selected sizes travel in
 * the ordinary header (FMT-2/FMT-6). Bounds include every live worker. */
static uint64_t context_allocation_bound(adapt_sizes s, uint64_t workers,
                                          uint64_t segment_bytes, int verified) {
    /* Keep 0.13's table/window/recall choices. Reinvesting the savings
     * changes encoded bytes at tier boundaries. This is a sizing policy
     * only: actual allocations and public runtime bounds stay compact. */
    uint64_t reserve = (s.mid || s.fast ? extra_arbiter_bytes(0, 0, 0) : 0) +
                       (s.fast ? calibration_bytes(0, 0) : 0);
    if (workers >= 2) {
        uint64_t per_worker = adapt_model_bytes(s) + reserve + block_workspace() + adapt_segment_out_bound(segment_bytes);
        return saturating_add(saturating_mul(per_worker, workers), HEADROOM);
    }
    return verified ? adapt_verified_memory_bound(s) + 2 * reserve : adapt_encode_memory_bound(s) + reserve;
}

adapt_status adapt_sizes_prioritize_context(int length_known, uint64_t length, uint64_t max_memory,
                                            uint64_t threads, uint64_t segment_bytes,
                                            adapt_sizes *sizes, adapt_error *error) {
    adapt_sizes s, floor, next;
    uint64_t workers = length_known ? threads : 1;
    uint8_t target, cap;
    int verified = 0, served;
    if (sizes == NULL || !sizes_valid(*sizes) || threads == 0 ||
        (threads >= 2 && !adapt_segment_bytes_valid(segment_bytes)))
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    s = *sizes;
    floor = s;
    floor.table_log = TABLE_LOG_MIN;
    floor.match_log = MATCH_LOG_MIN;
    floor.window_log = WINDOW_LOG_MIN;
    if (!length_known && context_allocation_bound(floor, 1, segment_bytes, 1) <= max_memory) verified = 1;
    /* The supplied sizes must already fit: this policy never silently shrinks
     * a caller's table or recall index to repair an invalid budget. */
    if (check_memory(context_allocation_bound(s, workers, segment_bytes, verified), max_memory, error) != ADAPT_OK)
        return ADAPT_ERROR_MEMORY_LIMIT;
    if (workers >= 2 && length > segment_bytes) length = segment_bytes;
    target = length_known ? adapt_table_log_for(length) : TABLE_LOG_MAX;
    if (s.fast && target > ADAPT_FAST_TABLE_LOG_MAX) target = ADAPT_FAST_TABLE_LOG_MAX;
    cap = length_known ? clamp_u8(bits(length > 0 ? length - 1 : 0), WINDOW_LOG_MIN, WINDOW_LOG_MAX) : WINDOW_LOG_MAX;
    s.window_log = WINDOW_LOG_MIN;
    /* the recall index back at its usual cap, as the window is at its
     * floor: what the plain sizing grew from spare budget is re-spent
     * here, on the table and the window first */
    if (length_known) {
        uint8_t usual = clamp_u8(bits(length), MATCH_LOG_MIN, 20);
        if (s.match_log > usual) s.match_log = usual;
    }
    while (s.table_log < target) {
        next = s;
        next.table_log++;
        if (context_allocation_bound(next, workers, segment_bytes, verified) > max_memory) break;
        s = next;
    }
    /* Compact side tables release space for contexts when the full-table
     * model remains below its target. Restrict this tradeoff to small
     * tables and never shrink the context capacity already obtained. */
    if (s.max && !s.adaptive && !s.bmp && !s.compact && s.table_log <= ADAPT_COMPACT_TABLE_LOG &&
        s.table_log < target) {
        next = s;
        next.compact = 1;
        if (context_allocation_bound(next, workers, segment_bytes, verified) <= max_memory) {
            s = next;
            while (s.table_log < target) {
                next = s;
                next.table_log++;
                if (context_allocation_bound(next, workers, segment_bytes, verified) > max_memory) break;
                s = next;
            }
            /* and, while the table stays at that size, the lean context
             * set (ADAPT_MAX_LEAN_VERSION): 0.3-0.5 % smaller again at
             * 94-128 MiB, 0.05 % larger once the table is 2^23 */
            s.lean = (uint8_t)(s.table_log <= ADAPT_COMPACT_TABLE_LOG);
        }
    }
    /* An input the table cannot serve in full (it stays below its target)
     * and longer than WINDOW_LOG_SERVED: once the window holds that much,
     * the recall index and the table's fraction come before more window.
     * Measured on enwik9 with a 512 MiB table: the index's 32 MiB from
     * 2^23 to 2^24 entries was worth 0.30 %, the table's next 192 MiB
     * 0.76 %, and the window's 192 MiB from 2^26 to 2^28 bytes 0.17 %;
     * at 1 GiB the window took those 192 MiB first and left the index at
     * 2^21, and the file came out larger than at 674 MiB. A budget that
     * ends before the window is served, a table at its target, a shorter
     * input and an input of unknown length keep the order below. */
    served = length_known && s.table_log < target && cap > WINDOW_LOG_SERVED;
    while (s.window_log < (served ? WINDOW_LOG_SERVED : cap)) {
        next = s;
        next.window_log++;
        if (context_allocation_bound(next, workers, segment_bytes, verified) > max_memory) break;
        s = next;
    }
    served = served && s.window_log == WINDOW_LOG_SERVED;
    if (served) {
        uint8_t recall = clamp_u8(bits(length > 0 ? length - 1 : 0), MATCH_LOG_MIN, s.max ? RECALL_LOG_SPARE : RECALL_LOG_SPARE_NORMAL);
        while (s.match_log < recall) {
            next = s;
            next.match_log++;
            if (context_allocation_bound(next, workers, segment_bytes, verified) > max_memory) break;
            s = next;
        }
    }
    /* What the budget still holds goes to the table as a fraction of its
     * next doubling, an eighth at a time (ADAPT_MAX_SIZED_VERSION): the
     * window keeps what it has — measured on enwik8 at 256 MiB, the
     * table's next 32 MiB was worth 0.62 % and a window halved for it was
     * not — and a table at its target takes none. */
    if (s.max && !s.adaptive && !s.bmp && s.table_log < target) {
        while (s.table_frac < ADAPT_SIZING_FRAC_MAX) {
            next = s;
            next.table_frac++;
            if (context_allocation_bound(next, workers, segment_bytes, verified) > max_memory) break;
            s = next;
        }
    }
    /* a served window takes what the index and the fraction left */
    if (served) {
        while (s.window_log < cap) {
            next = s;
            next.window_log++;
            if (context_allocation_bound(next, workers, segment_bytes, verified) > max_memory) break;
            s = next;
        }
    }
    /* the recall index last, from what the table and the window left */
    if (length_known) {
        uint8_t recall = clamp_u8(bits(length > 0 ? length - 1 : 0), MATCH_LOG_MIN, s.max ? RECALL_LOG_SPARE : RECALL_LOG_SPARE_NORMAL);
        while (s.match_log < recall) {
            next = s;
            next.match_log++;
            if (context_allocation_bound(next, workers, segment_bytes, verified) > max_memory) break;
            s = next;
        }
    }
    *sizes = s;
    return fail(error, ADAPT_OK, 0, 0);
}

static adapt_status sizes_for_threads_profile(uint64_t length, uint64_t max_memory, uint64_t threads,
                                              uint64_t segment_bytes, int max, unsigned adaptive, adapt_sizes *sizes, adapt_error *error) {
    adapt_sizes floor = {0}, s = {0};
    uint64_t least, share;
    adapt_status status;
    if (sizes == NULL) {
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    }
    if (threads == 0 || !adapt_segment_bytes_valid(segment_bytes)) {
        return fail(error, ADAPT_ERROR_BAD_HEADER, 0, 0);
    }
    floor.table_log = TABLE_LOG_MIN;
    floor.match_log = MATCH_LOG_MIN;
    floor.window_log = WINDOW_LOG_MIN;
    floor.class_code = 0;
    floor.set_code = 0;
    floor.fast = 0;
    floor.period = 0;
    floor.segmented = 1;
    floor.max = (uint8_t)max;
    floor.x86 = 0;
    floor.archive = 0;
    floor.adaptive = (uint8_t)adaptive;
    least = adapt_threads_encode_memory_bound(floor, threads, segment_bytes);
    status = check_memory(least, max_memory, error);
    if (status != ADAPT_OK) {
        return status;
    }
    share = (max_memory - HEADROOM) / threads - adapt_segment_out_bound(segment_bytes);
    status = sizes_for_input_profile(1, length < segment_bytes ? length : segment_bytes, share + HEADROOM, max, adaptive, &s, error);
    if (status != ADAPT_OK) {
        return status;
    }
    s.segmented = 1;
    /* the transform runs over the whole file, so its rule takes the whole length */
    s.text = (uint8_t)(length >= ADAPT_TEXT_MIN_BYTES ? ADAPT_TEXT_AUTO : ADAPT_TEXT_OFF);
    status = check_memory(adapt_threads_encode_memory_bound(s, threads, segment_bytes), max_memory, error);
    if (status != ADAPT_OK) {
        return status;
    }
    *sizes = s;
    return fail(error, ADAPT_OK, 0, 0);
}

adapt_status adapt_sizes_for_threads(uint64_t length, uint64_t max_memory, uint64_t threads, uint64_t segment_bytes,
                                     adapt_sizes *sizes, adapt_error *error) {
    return sizes_for_threads_profile(length, max_memory, threads, segment_bytes, 0, 0, sizes, error);
}

adapt_status adapt_sizes_for_threads_adaptive(uint64_t length, uint64_t max_memory, uint64_t threads,
                                             uint64_t segment_bytes, unsigned mode, adapt_sizes *sizes, adapt_error *error) {
    if (mode > 3) return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, mode, 3);
    return sizes_for_threads_profile(length, max_memory, threads, segment_bytes, 0, mode, sizes, error);
}

adapt_status adapt_sizes_for_threads_max_adaptive(uint64_t length, uint64_t max_memory, uint64_t threads,
                                             uint64_t segment_bytes, unsigned mode, adapt_sizes *sizes, adapt_error *error) {
    if (mode > 3) return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, mode, 3);
    return sizes_for_threads_profile(length, max_memory, threads, segment_bytes, 1, mode, sizes, error);
}

adapt_status adapt_sizes_for_threads_max(uint64_t length, uint64_t max_memory, uint64_t threads, uint64_t segment_bytes,
                                         adapt_sizes *sizes, adapt_error *error) {
    return sizes_for_threads_profile(length, max_memory, threads, segment_bytes, 1, 0, sizes, error);
}

/* ------------------------------------------------------------------------
 * The block decisions
 * --------------------------------------------------------------------- */

/* Sum of -log2(p) * count over the histogram, in 1/256 bits per byte,
 * using an integer log table so the decision is platform-independent. */
static uint64_t log2_256(uint64_t x) {
    /* log2(1 + f/128) * 256 for f in 0..128, generated as integers */
    static const uint16_t FRAC[128] = {
        0,   3,   6,   9,   11,  14,  17,  20,  22,  25,  28,  30,  33,  36,  38,  41,  44,  46,  49,  51,  54,  56,
        59,  61,  63,  66,  68,  71,  73,  75,  78,  80,  82,  85,  87,  89,  92,  94,  96,  98,  100, 103, 105, 107,
        109, 111, 113, 116, 118, 120, 122, 124, 126, 128, 130, 132, 134, 136, 138, 140, 142, 144, 146, 148, 150, 152,
        154, 155, 157, 159, 161, 163, 165, 167, 169, 170, 172, 174, 176, 178, 179, 181, 183, 185, 186, 188, 190, 192,
        193, 195, 197, 198, 200, 202, 203, 205, 207, 208, 210, 212, 213, 215, 216, 218, 220, 221, 223, 224, 226, 228,
        229, 231, 232, 234, 235, 237, 238, 240, 241, 243, 244, 246, 247, 249, 250, 252, 253, 255,
    };
    uint64_t msb, frac;
    if (x == 0) {
        return 0;
    }
    msb = 63;
    while (((x >> msb) & 1) == 0) {
        msb--;
    }
    frac = msb >= 7 ? (x >> (msb - 7)) & 127 : (x << (7 - msb)) & 127;
    return msb * 256 + FRAC[frac];
}

static uint64_t entropy_256(const uint8_t *block, size_t n) {
    uint32_t hist[256];
    uint64_t total = 0;
    size_t i;
    memset(hist, 0, sizeof(hist));
    for (i = 0; i < n; i++) {
        hist[block[i]]++;
    }
    for (i = 0; i < 256; i++) {
        if (hist[i] > 0) {
            total += (uint64_t)hist[i] * (log2_256(n) - log2_256(hist[i]));
        }
    }
    return total / (n > 0 ? n : 1);
}

/* Isolated motifs do not justify eight model updates for every byte. */
static size_t repeat_threshold(size_t n) {
    size_t needed = (n + 127) / 128;
    return needed > 32 ? needed : 32;
}

/* Whether repeated sequences cover enough of `block` to justify modeling: the part of
 * model_has_repeat that needs no model, for the choice made before the
 * model exists. `scan` is the caller's 2^16-slot scratch. */
static int repeats_within(const uint8_t *block, size_t n, uint32_t *scan) {
    uint64_t c8 = 0;
    size_t i;
    size_t covered = 0, end = 0, needed = repeat_threshold(n);
    for (i = 0; i < SCAN_SLOTS; i++) {
        scan[i] = UINT32_MAX;
    }
    for (i = 0; i < n; i++) {
        size_t slot;
        uint32_t earlier;
        c8 = (c8 << 8) | block[i];
        if (i + 1 < SCAN) {
            continue;
        }
        slot = (size_t)(mix64(c8) >> 48);
        earlier = scan[slot];
        scan[slot] = (uint32_t)i;
        if (earlier != UINT32_MAX && memcmp(block + earlier + 1 - SCAN, block + i + 1 - SCAN, SCAN) == 0) {
            size_t fresh = i + 1 - end;
            covered += fresh < SCAN ? fresh : SCAN;
            end = i + 1;
            if (covered >= needed) {
                return 1;
            }
        }
    }
    return 0;
}

/* Whether repeated byte coverage justifies modeling: at least 1/128 of
 * the block and at least 32 bytes, with overlaps counted once. Matches
 * can be local or in the recall window. The model is not trained here. */
static int model_has_repeat(const model *m, const uint8_t *block, size_t n, uint32_t *local) {
    uint64_t start = m->n;
    uint64_t c8 = m->c8;
    uint64_t window = (uint64_t)m->hmask + 1;
    size_t i;
    size_t covered = 0, end = 0, needed = repeat_threshold(n);
    for (i = 0; i < SCAN_SLOTS; i++) {
        local[i] = UINT32_MAX;
    }
    for (i = 0; i < n; i++) {
        const uint8_t *here;
        size_t slot;
        uint32_t earlier, cand;
        uint64_t pos, age, in_block;
        int repeated;
        c8 = (c8 << 8) | block[i];
        if (i + 1 < SCAN) {
            continue;
        }
        here = block + i + 1 - SCAN;
        /* within the block */
        slot = (size_t)(mix64(c8) >> 48);
        earlier = local[slot];
        local[slot] = (uint32_t)i;
        repeated = earlier != UINT32_MAX && memcmp(block + earlier + 1 - SCAN, here, SCAN) == 0;
        /* against the window, where the recall table would find it */
        pos = start + i + 1;
        cand = m->mtab[recall_key(c8, m->mmask)];
        age = (uint32_t)((uint32_t)pos - cand);
        /* The candidate ends at pos - age; its sequence must lie before
         * this block (the ring holds nothing newer) and inside the window. */
        in_block = pos - start;
        if (!repeated && age >= in_block && age + SCAN <= in_block + window && pos - age >= SCAN) {
            uint64_t from = pos - age - SCAN;
            size_t k;
            for (k = 0; k < SCAN; k++) {
                if (m->hist[(size_t)(from + k) & m->hmask] != here[k]) {
                    break;
                }
            }
            repeated = k == SCAN;
        }
        if (repeated) {
            size_t fresh = i + 1 - end;
            covered += fresh < SCAN ? fresh : SCAN;
            end = i + 1;
            if (covered >= needed) {
                return 1;
            }
        }
    }
    return 0;
}

/* Model and code one complete block into `coded` (at least n + CODED_SLACK
 * bytes). An unprofitable prefix can precede long repeats, so the decision
 * to store is made only after measuring all of it; once the coded prefix
 * alone exceeds the raw size it cannot shrink, so the rest is observed
 * without retaining unusable output. Returns the payload length, or 0
 * when the raw block wins — both sides still observe every byte then.
 *
 * Under the precise coder (ADAPT_MAX_PRECISE_VERSION) the block is coded
 * twice from the one pass of the model — by the twelve-bit probabilities
 * into `coded` and by the sixteen-bit ones into `wide`, `wide_cap` bytes
 * of scratch, at least n — and the shorter payload is the block's, the
 * twelve-bit one on a tie: `*precise` says which, and the payload is in
 * `coded` either way. A block is therefore never longer than the
 * twelve-bit coder alone writes it. `wide` may be NULL elsewhere. A
 * coding that reaches n bytes has lost to the raw block, so n bytes of
 * scratch are enough: past them the coder counts and writes nothing. */
static size_t code_block(model *m, const uint8_t *block, size_t n, uint8_t *coded, size_t coded_cap, uint8_t *wide,
                         size_t wide_cap, int *precise) {
    arith_enc e, e16;
    const int dual = m->precise && wide != NULL;
    size_t i, payload, payload16;
    int ok, ok16;
    arith_enc_init(&e, coded, coded_cap);
    arith_enc_init(&e16, wide, dual ? wide_cap : 0);
    *precise = 0;
    for (i = 0; i < n; i++) {
        if (e.len >= n && (!dual || e16.len >= n)) {
            observe_bytes(m, block + i, 1);
            continue;
        }
        encode_byte(m, &e, dual ? &e16 : NULL, block[i]);
    }
    payload = arith_enc_finish(&e);
    ok = !e.overflow && payload < n;
    if (!dual) {
        return ok ? payload : 0;
    }
    payload16 = arith_enc_finish(&e16);
    ok16 = !e16.overflow && payload16 < n;
    if (ok16 && (!ok || payload16 < payload)) {
        memcpy(coded, wide, payload16);
        *precise = 1;
        return payload16;
    }
    return ok ? payload : 0;
}

/* Fixed-width counters and Unix timestamps in the same CSV/TSV column,
 * canonical UUIDs and long exact matches. A hit is checked byte for byte
 * and never overlaps the destination. */
static size_t fields_encode(model *m, const uint8_t *block, size_t n, uint32_t *scan, uint8_t *payload) {
    enum { FIELD_SLOTS = 4096 };
    uint8_t *tokens = (uint8_t *)(scan + FIELD_SLOTS), *side = payload + SPLIT_HEADER;
    const size_t cap = (SCAN_SLOTS - FIELD_SLOTS) * sizeof(*scan);
    size_t i = 0, len = 0, used = 0, column = 0, last[32] = {0}, covered = 0, coded;
    int precise;
    if (n < 1024) return 0;
    /* A short exact period already costs the predictor very little.
     * Avoid spending tags on constant timestamps and repeated lines. */
    for (size_t d = 1; d <= 64; d++)
        if (block[0] == block[d] && !memcmp(block, block + d, n - d)) return 0;
    memset(scan, 0, FIELD_SLOTS * sizeof(*scan));
    while (i < n) {
        size_t width = 0;
        if (len + 6 > cap) return 0;
        if (n - i >= 36 && block[i + 8] == '-' && block[i + 13] == '-' &&
            (!i || split_hex(block[i - 1]) < 0) && (n - i == 36 || split_hex(block[i + 36]) < 0)) {
            uint8_t value[16];
            size_t j = 0, at = 0;
            while (j < 36) {
                if (field_dash(j)) {
                    if (block[i + j++] != '-') break;
                } else {
                    int a = split_hex(block[i + j]), b = split_hex(block[i + j + 1]);
                    if (a < 0 || b < 0) break;
                    value[at++] = (uint8_t)(a * 16 + b);
                    j += 2;
                }
            }
            if (at == 16) {
                tokens[len++] = 0;
                tokens[len++] = FIELD_UUID;
                memcpy(side + used, value, 16);
                used += 16;
                i += 36;
                continue;
            }
        }
        if (column < 32 && (!i || block[i - 1] == ',' || block[i - 1] == '\t' || block[i - 1] == '\n')) {
            size_t prev = last[column];
            while (width < 19 && width < n - i && block[i + width] >= '0' && block[i + width] <= '9') width++;
            if (width >= 6 && width <= 18) {
                last[column] = i + 1;
                if (prev && i - (prev - 1) <= 65535 && i - (prev - 1) >= width) {
                    size_t d = i - (prev - 1);
                    uint64_t a, b;
                    if (field_number(block + i - d, width, &a) && field_number(block + i, width, &b) &&
                        a <= b + 128 && b < a + 128) {
                        tokens[len++] = 0;
                        tokens[len++] = (uint8_t)width;
                        tokens[len++] = (uint8_t)d;
                        tokens[len++] = (uint8_t)(d >> 8);
                        tokens[len++] = (uint8_t)(b + 128 - a);
                        i += width;
                        covered += width;
                        continue;
                    }
                }
            }
        }
        if (n - i >= 64) {
            size_t slot = (size_t)(mix64(le64(block + i)) >> 52);
            size_t prev = scan[slot];
            scan[slot] = (uint32_t)i + 1;
            if (prev && i - (prev - 1) >= 64 && i - (prev - 1) <= 65535 &&
                !memcmp(block + i, block + prev - 1, 64)) {
                size_t d = i - (prev - 1);
                width = 64;
                while (width < d && width < n - i && block[i + width] == block[i - d + width]) width++;
                tokens[len++] = 0;
                tokens[len++] = FIELD_COPY;
                tokens[len++] = (uint8_t)d;
                tokens[len++] = (uint8_t)(d >> 8);
                tokens[len++] = (uint8_t)width;
                tokens[len++] = (uint8_t)(width >> 8);
                for (size_t k = 0; k < width; k++) {
                    if (block[i + k] == '\n') column = 0;
                    else if (block[i + k] == ',' || block[i + k] == '\t') column++;
                }
                i += width;
                covered += width;
                continue;
            }
        }
        if (block[i] == '\n') column = 0;
        else if (block[i] == ',' || block[i] == '\t') column++;
        if (!block[i]) tokens[len++] = 0;
        tokens[len++] = block[i++];
    }
    if (used + covered < n / 5 || SPLIT_HEADER + len + used >= n ||
        (used && (used < 256 || entropy_256(side, used) < 7 * 256))) return 0;
    bmp_store32(payload, (uint32_t)used);
    bmp_store32(payload + 4, (uint32_t)len);
    coded = code_block(m, tokens, len, side + used, len, NULL, 0, &precise);
    if (!coded) {
        memcpy(side + used, tokens, len);
        coded = len;
    }
    return SPLIT_HEADER + used + coded;
}

/* The 256-name RECORD history is a ring, and each bucket is newest
 * first. A lookup proves the complete stem bytes, so hash collisions
 * cannot change the chosen alias or its backward distance. */
typedef struct record_alias_index {
    uint16_t head[256], next[256], prev[256];
    uint8_t bucket[256];
    uint32_t starts[256];
    uint8_t lengths[256];
    size_t names;
} record_alias_index;

static unsigned record_alias_bucket(const uint8_t *stem, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ stem[i]) * 16777619u;
    return (h ^ (h >> 16)) & 255u;
}

static void record_alias_add(record_alias_index *a, const uint8_t *block, size_t start, size_t width) {
    size_t slot = a->names++ & 255, id = slot + 1;
    unsigned b;
    if (a->lengths[slot]) {
        size_t prev = a->prev[slot], next = a->next[slot];
        if (prev) a->next[prev - 1] = (uint16_t)next;
        else a->head[a->bucket[slot]] = (uint16_t)next;
        if (next) a->prev[next - 1] = (uint16_t)prev;
    }
    a->lengths[slot] = width >= 3 && width <= 255 ? (uint8_t)width : 0;
    if (!a->lengths[slot]) return;
    a->starts[slot] = (uint32_t)start;
    b = record_alias_bucket(block + start, width);
    a->bucket[slot] = (uint8_t)b;
    a->prev[slot] = 0;
    a->next[slot] = a->head[b];
    if (a->head[b]) a->prev[a->head[b] - 1] = (uint16_t)id;
    a->head[b] = (uint16_t)id;
}

static int record_alias_find(const record_alias_index *a, const uint8_t *block, size_t start, size_t width) {
    size_t id;
    if (width < 3 || width > 255) return -1;
    for (id = a->head[record_alias_bucket(block + start, width)]; id; id = a->next[id - 1]) {
        size_t slot = id - 1;
        if (a->lengths[slot] == width && !memcmp(block + a->starts[slot], block + start, width))
            return (int)((a->names - 1 - slot) & 255);
    }
    return -1;
}

/* Sorted path,sha256=...,size records. Reuse scan for the digest index,
 * number stream and path tokens. Declining a block never trains the model. */
static size_t record_encode(model *m, const uint8_t *block, size_t n, uint32_t *scan, uint8_t *payload, uint8_t *method, int numbers_only, int warm) {
    enum { RECORD_SLOTS = 8192, NUMBER_BYTES = 32768 };
    record_tree tree = {{0}};
    record_numbers number_state;
    arith_enc nums, alternative;
    uint8_t alt_numbers[NUMBER_BYTES];
    uint32_t deferred[ADAPT_BLOCK_BYTES / 55];
    size_t deferred_count = 0;
    int defer = warm == 2;
    uint8_t *numbers = (uint8_t *)(scan + RECORD_SLOTS), *tokens = numbers + NUMBER_BYTES;
    const size_t cap = (SCAN_SLOTS - RECORD_SLOTS) * sizeof(*scan) - NUMBER_BYTES;
    uint8_t *side = payload + RECORD_HEADER;
    record_alias_index aliases = {0};
    size_t i = 0, used = 0, len = 0, prefix = 0, dir = 0, sizes, coded;
    size_t extension = 0, extlen = 0, previous = 0, previous_width = 0;
    int precise;
    if (n < 4096 || !memchr(block, '\n', 1024)) return 0;
    record_numbers_init(&number_state);
    memset(scan, 0, RECORD_SLOTS * sizeof(*scan));
    arith_enc_init(&nums, numbers, NUMBER_BYTES);
    arith_enc_init(&alternative, alt_numbers, NUMBER_BYTES);
    while (i < n) {
        const uint8_t *nl = memchr(block + i, '\n', n - i);
        size_t end = nl ? (size_t)(nl - block) + 1 : n;
        size_t start = i, comma = i, stop, stem, width, ref = 0;
        unsigned type = 0, suffix = 0;
        uint32_t size = 0;
        if (end - i > 1024 || len + (end - i) + 6 > cap) return 0;
        while (comma < end && block[comma] >= 32 && block[comma] != ',') {
            if (block[comma] == '/') start = comma + 1;
            comma++;
        }
        if (comma == start || end - comma < 4 || block[comma] != ',' ||
            block[end - 2] != '\r' || block[end - 1] != '\n') goto fragment;
        if (end - comma != 4 || block[comma + 1] != ',') {
            uint8_t value[32];
            unsigned kind;
            size_t slot;
            if (end - comma < 55 || block[comma + 51] != ',' ||
                split_field(block + comma + 1, 50, value, &kind) != 50 ||
                (block[comma + 52] == '0' && end - comma > 55)) goto fragment;
            for (size_t j = comma + 52; j < end - 2; j++) {
                unsigned d = (unsigned)block[j] - '0';
                if (d > 9 || size > (UINT32_MAX - d) / 10) goto fragment;
                size = size * 10 + d;
            }
            if (!numbers_only) {
                if (defer) {
                    if (deferred_count == sizeof(deferred) / sizeof(*deferred)) return 0;
                    deferred[deferred_count++] = size;
                } else record_number(&tree, &nums, size);
            }
            slot = (le32(value) * 2654435761u) >> 19;
            for (unsigned j = 0; j < 8 && scan[slot]; j++) {
                ref = scan[slot] - 1;
                if (!memcmp(side + ref, value, 32)) {
                    type = 2;
                    break;
                }
                slot = (slot + 1) % RECORD_SLOTS;
            }
            if (!type) {
                if (RECORD_HEADER + used + 32 >= n) return 0;
                scan[slot] = (uint32_t)used + 1;
                memcpy(side + used, value, 32);
                used += 32;
                type = 1;
            }
        }
        if (warm == 2) {
            size_t width_path = comma - i;
            if (previous_width) {
                size_t compared = previous_width < width_path ? previous_width : width_path;
                int order = memcmp(block + previous, block + i, compared);
                if (order > 0 || (!order && previous_width >= width_path)) warm = 0;
            }
            previous = i;
            previous_width = width_path;
        }
        if (start - i != prefix || memcmp(block + i, block + dir, prefix)) {
            size_t shared = 0;
            while (shared < prefix && shared < start - i && shared < 255 &&
                   block[dir + shared] == block[i + shared]) shared++;
            prefix = start - i;
            dir = i;
            tokens[len++] = RECORD_DIR;
            tokens[len++] = (uint8_t)shared;
            memcpy(tokens + len, block + dir + shared, prefix - shared);
            len += prefix - shared;
            tokens[len++] = RECORD_DIR;
        }
        for (stem = start; stem < comma && block[stem] != '.'; stem++) {}
        width = stem - start;
        stop = comma;
        for (unsigned j = 1; j < RECORD_SUFFIXES - 1; j++) {
            size_t k = strlen(record_suffix[j]);
            if (comma - start >= k && !memcmp(block + comma - k, record_suffix[j], k)) {
                suffix = j;
                stop -= k;
                break;
            }
        }
        if (!type) {
            if (extlen && comma - stem == extlen && !memcmp(block + stem, block + extension, extlen)) {
                suffix = RECORD_SUFFIXES - 1;
                stop = stem;
            }
            extension = stem;
            extlen = comma - stem;
            record_alias_add(&aliases, block, start, width);
        } else {
            int back = record_alias_find(&aliases, block, start, width);
            if (back >= 0) {
                tokens[len++] = RECORD_ALIAS;
                tokens[len++] = (uint8_t)back;
                start = stem;
            }
        }
        memcpy(tokens + len, block + start, stop - start);
        len += stop - start;
        tokens[len++] = (uint8_t)(RECORD_END + 3 * suffix + type);
        if (type) record_numbers_put(&number_state, &alternative, suffix, type, (type == 2 ? ref : used - 32) / 32, size);
        if (type == 2) {
            tokens[len++] = (uint8_t)(ref / 32);
            tokens[len++] = (uint8_t)(ref / 8192);
        }
        i = end;
        continue;
fragment:
        /* A fixed block boundary can bisect the first and last row. */
        if (i && end != n) return 0;
        tokens[len++] = RECORD_FRAGMENT;
        tokens[len++] = (uint8_t)(end - i);
        tokens[len++] = (uint8_t)((end - i) >> 8);
        memcpy(tokens + len, block + i, end - i);
        len += end - i;
        i = end;
    }
    if (warm == 2 && len < 8192) warm = 0;
    if (warm == 2) numbers_only = 1;
    if (!numbers_only && defer) {
        for (size_t j = 0; j < deferred_count; j++) record_number(&tree, &nums, deferred[j]);
    }
    if (numbers_only) {
        sizes = arith_enc_finish(&alternative);
        if (alternative.overflow) return 0;
        numbers = alt_numbers;
        *method = METHOD_RECORD_NUMBERS;
    } else {
        sizes = arith_enc_finish(&nums);
        if (nums.overflow) return 0;
        *method = METHOD_RECORD;
    }
    /* A declined layout must not train the path predictor. For ordinary
     * RECORD blocks preserve the method-8 eligibility check exactly. */
    if (used < 512 || used < n / 16 || RECORD_HEADER + used + sizes + len + (warm == 2) >= n ||
        entropy_256(side, used) < 7 * 256) return 0;
    if (!numbers_only) {
        size_t alt_sizes = arith_enc_finish(&alternative);
        if (!alternative.overflow && alt_sizes < sizes) {
            numbers = alt_numbers;
            sizes = alt_sizes;
            *method = METHOD_RECORD_NUMBERS;
        }
    }
    bmp_store32(payload, (uint32_t)used);
    bmp_store32(payload + 4, (uint32_t)sizes);
    bmp_store32(payload + 8, (uint32_t)len);
    memcpy(side + used, numbers, sizes);
    if (warm) record_cold_prior(m);
    coded = code_block(m, tokens, len, side + used + sizes, len, NULL, 0, &precise);
    if (!coded) {
        memcpy(side + used + sizes, tokens, len);
        coded = len;
    }
    if (warm == 2) {
        size_t bytes = RECORD_HEADER + used + sizes + coded;
        memmove(payload + 1, payload, bytes);
        payload[0] = *method;
        *method = METHOD_RECORD_WARM;
        return bytes + 1;
    }
    return RECORD_HEADER + used + sizes + coded;
}

/* Build the regular RECORD layout over a compact sorted list. A binary
 * search in the original list proves every omitted row is exactly the
 * derived empty cache row; no model training on a declined transform. */
static size_t record_pairs_encode(model *m, const uint8_t *block, size_t n, uint32_t *scan,
                                  uint8_t *payload) {
    record_pair_row *rows = m->pair_workspace->rows;
    uint8_t *mark = m->pair_workspace->mark, *compact = m->pair_workspace->compact;
    uint8_t tag[RECORD_PAIR_TAG_MAX], trial[1024], mask[RECORD_PAIR_ROWS / 8] = {0};
    size_t count = 0, pos = 0, taglen = 0, paired = 0, sources = 0, len = 0, coded, masks;
    uint8_t inner;
    int warm = n >= 32768 && !m->n;
    if (n < 4096) return 0;
    /* Every omitted row requires a literal cache-directory marker.
     * Fewer than the minimum markers cannot yield a viable pair block. */
    {
        const uint8_t *p = block, *end = block + n;
        size_t hits = 0;
        while ((p = memchr(p, '_', (size_t)(end - p))) != NULL) {
            if (end - p >= 12 && !memcmp(p, "__pycache__/", 12) && ++hits >= RECORD_PAIR_MIN) break;
            p++;
        }
        if (!p) return 0;
    }
    memset(mark, 0, RECORD_PAIR_ROWS);
    while (pos < n) {
        if (count == RECORD_PAIR_ROWS || !record_pair_read(rows + count, block + pos, n - pos) ||
            (count && record_pair_cmp(rows + count - 1, rows + count) >= 0)) return 0;
        pos += rows[count++].len;
    }
    for (size_t i = 0; i < count; i++) {
        const record_pair_row *r = rows + i;
        const uint8_t *p = r->p;
        size_t end, digits, dot, dir, lo, hi, source_len;
        record_pair_row key;
        if (r->len != r->path + 4 || r->path < 26 || memcmp(p + r->path - 4, ".pyc", 4)) continue;
        end = r->path - 4;
        digits = end;
        while (digits && p[digits - 1] >= '0' && p[digits - 1] <= '9') digits--;
        if (digits < 9 || digits == end || end - digits > RECORD_PAIR_TAG_MAX ||
            memcmp(p + digits - 9, ".cpython-", 9)) continue;
        if (taglen && (taglen != end - digits || memcmp(tag, p + digits, taglen))) continue;
        dot = digits - 9;
        dir = dot;
        while (dir && p[dir - 1] != '/') dir--;
        if (dir < 12 || !memcmp(p + dir, "/", 1) || memcmp(p + dir - 12, "__pycache__/", 12) ||
            (dir > 12 && p[dir - 13] != '/')) continue;
        if (dot == dir) continue;
        memcpy(trial, p, dir - 12);
        memcpy(trial + dir - 12, p + dir, dot - dir);
        source_len = dot - 12 + 3;
        memcpy(trial + source_len - 3, ".py", 3);
        key.p = trial;
        key.path = (uint16_t)source_len;
        key.len = 0;
        lo = 0; hi = count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (record_pair_cmp(rows + mid, &key) < 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo == count || record_pair_cmp(rows + lo, &key) || !record_pair_source(rows + lo) || mark[lo]) continue;
        if (!taglen) {
            taglen = end - digits;
            memcpy(tag, p + digits, taglen);
        }
        mark[i] = 1; /* omitted cache */
        mark[lo] = 2; /* source has an omitted cache */
        paired++;
    }
    if (paired < RECORD_PAIR_MIN) return 0;
    for (size_t i = 0; i < count; i++) {
        const record_pair_row *r = rows + i;
        if (mark[i] == 1) continue;
        if (record_pair_source(r)) {
            if (mark[i] == 2) mask[sources / 8] |= (uint8_t)(1u << (sources & 7));
            sources++;
        }
        memcpy(compact + len, r->p, r->len);
        len += r->len;
    }
    if (paired == sources) sources = 0; /* all sources paired, no mask */
    masks = (sources + 7) / 8;
    coded = record_encode(m, compact, len, scan, payload + RECORD_PAIR_HEADER + taglen + masks, &inner, 1, warm);
    if (!coded) return 0;
    bmp_store32(payload, (uint32_t)len);
    payload[4] = (uint8_t)sources;
    payload[5] = (uint8_t)(sources >> 8);
    payload[6] = (uint8_t)taglen;
    payload[7] = (uint8_t)(inner | (warm ? 128u : 0u));
    memcpy(payload + RECORD_PAIR_HEADER, tag, taglen);
    memcpy(payload + RECORD_PAIR_HEADER + taglen, mask, masks);
    return RECORD_PAIR_HEADER + taglen + masks + coded;
}

/* Reuse the repeat scan for the structure and a direct-mapped dictionary.
 * A collision can cost a reference, never change the reconstructed bytes.
 * No model update until the layout fits inside the original block. */
static size_t split_encode(model *m, const uint8_t *block, size_t n, uint32_t *scan, uint8_t *payload) {
    enum { SPLIT_SLOTS = 4096 };
    uint8_t *structure = (uint8_t *)(scan + SPLIT_SLOTS), *side = payload + SPLIT_HEADER;
    const size_t cap = (SCAN_SLOTS - SPLIT_SLOTS) * sizeof(*scan);
    size_t i = 0, len = 0, used = 0, fields = 0, coded;
    int precise;
    if (n < 512) return 0;
    memset(scan, 0, SPLIT_SLOTS * sizeof(*scan));
    while (i < n) {
        uint8_t value[32];
        unsigned kind = 0;
        size_t width = 0;
        if (len + 4 > cap) return 0;
        if (block[i] == 's' || (split_hex(block[i]) >= 0 && (!i || split_hex(block[i - 1]) < 0)))
            width = split_field(block + i, n - i, value, &kind);
        if (!width) {
            if (!block[i]) structure[len++] = 0;
            structure[len++] = block[i++];
        } else {
            size_t bytes = kind == SPLIT_HEX16 ? 16 : 32;
            unsigned slot = (le32(value) * 2654435761u) >> 20;
            size_t prev = scan[slot];
            structure[len++] = 0;
            if (prev && prev - 1 <= used && bytes <= used - (prev - 1) && !memcmp(side + prev - 1, value, bytes)) {
                unsigned index = (unsigned)(prev - 1) / 16;
                structure[len++] = (uint8_t)(kind | SPLIT_REF);
                structure[len++] = (uint8_t)index;
                structure[len++] = (uint8_t)(index >> 8);
            } else {
                if (SPLIT_HEADER + used + bytes >= n) return 0;
                scan[slot] = (uint32_t)used + 1;
                structure[len++] = (uint8_t)kind;
                memcpy(side + used, value, bytes);
                used += bytes;
            }
            fields++;
            i += width;
        }
    }
    /* Reject sparse fields and predictable identifiers. Require the
     * literal layout to beat raw before training, even if coding loses. */
    if (fields < 8 || used < n / 12 || used < 256 || SPLIT_HEADER + used + len >= n ||
        entropy_256(side, used) < 7 * 256) return 0;
    bmp_store32(payload, (uint32_t)used);
    bmp_store32(payload + 4, (uint32_t)len);
    coded = code_block(m, structure, len, side + used, len, NULL, 0, &precise);
    if (!coded) {
        memcpy(side + used, structure, len);
        coded = len;
    }
    return SPLIT_HEADER + used + coded;
}

/* Code one block of `n` bytes that begins `position` bytes into the
 * input, under m, into `framed`: the transform the file has, in place;
 * then stored and skipped when the block is incompressible and repeats
 * nothing the model knows, modeled when the coder beats the raw bytes,
 * stored and observed otherwise; and the block header before the payload.
 * Returns the framed length. */
static size_t frame_block(model *m, adapt_sizes sizes, uint8_t *block, size_t n, uint64_t position, uint32_t *scan,
                          uint8_t *framed, size_t framed_cap) {
    uint8_t method;
    size_t payload_len;
    if (sizes.bmp) {
        bmp_transform(block, n, position, sizes, 0);
    } else if (sizes.x86) {
        x86_forward(block, n);
    }
    if (sizes.split && (payload_len = record_pairs_encode(m, block, n, scan, framed + ADAPT_BLOCK_HEADER_BYTES)) != 0) {
        method = METHOD_RECORD_PAIRS;
    } else if (sizes.split && (payload_len = record_encode(m, block, n, scan, framed + ADAPT_BLOCK_HEADER_BYTES, &method, 0,
                                                    n >= 32768 && !m->n ? 2 : 0)) != 0) {
        /* record_encode selected the shorter number lane. */
    } else if (sizes.split && (payload_len = split_encode(m, block, n, scan, framed + ADAPT_BLOCK_HEADER_BYTES)) != 0) {
        method = METHOD_SPLIT;
    } else if (sizes.split && (payload_len = fields_encode(m, block, n, scan, framed + ADAPT_BLOCK_HEADER_BYTES)) != 0) {
        method = METHOD_FIELDS;
    } else if (entropy_256(block, n) >= SKIP_ENTROPY_256 && !model_has_repeat(m, block, n, scan)) {
        skip_bytes(m, block, n);
        memcpy(framed + ADAPT_BLOCK_HEADER_BYTES, block, n);
        payload_len = n;
        method = METHOD_STORED_SKIPPED;
    } else {
        /* the repeat scan's slots are free once the scan is done: they
         * are the second coding's scratch, a block's length of bytes */
        int precise;
        payload_len = code_block(m, block, n, framed + ADAPT_BLOCK_HEADER_BYTES, framed_cap - ADAPT_BLOCK_HEADER_BYTES,
                                 (uint8_t *)scan, SCAN_SLOTS * sizeof(uint32_t), &precise);
        if (payload_len != 0) {
            method = precise ? METHOD_MODELED_PRECISE : METHOD_MODELED;
        } else {
            memcpy(framed + ADAPT_BLOCK_HEADER_BYTES, block, n);
            payload_len = n;
            method = METHOD_STORED_OBSERVED;
        }
    }
    framed[0] = method;
    framed[1] = (uint8_t)n;
    framed[2] = (uint8_t)(n >> 8);
    framed[3] = (uint8_t)(n >> 16);
    framed[4] = (uint8_t)(n >> 24);
    framed[5] = (uint8_t)payload_len;
    framed[6] = (uint8_t)(payload_len >> 8);
    framed[7] = (uint8_t)(payload_len >> 16);
    framed[8] = (uint8_t)(payload_len >> 24);
    return ADAPT_BLOCK_HEADER_BYTES + payload_len;
}

static unsigned popcount16(uint32_t x) {
    unsigned n = 0;
    while (x != 0) {
        n += x & 1;
        x >>= 1;
    }
    return n;
}

typedef struct model_choice {
    /* the class-history width, the context set and the arbiters' key
     * policy, as header codes; the record period */
    uint8_t class_code, set_code, keys;
    uint16_t period;
    /* the sample's size under class_code and set_code with the classic
     * keys, which choose_keys reuses; 0 only where no trial coded exactly
     * that */
    size_t sample;
    /* the trials that decided it: sample codings, and the bytes they coded */
    uint32_t trials;
    uint64_t trial_bytes;
    /* trials that may run at once: 1, or the workers of a threaded encode */
    uint64_t workers;
} model_choice;

/* One trial: code the first `n` bytes of the first block under a fresh
 * model of `sizes` and report the coded length, or `n` when the raw bytes
 * win. A plain value, so a batch of them can run at once. */
typedef struct trial_job {
    adapt_sizes sizes;
    const uint8_t *sample;
    size_t n;
    size_t limit; /* exclusive, including the four termination bytes */
    /* the result: the size, or `failed` when no model could be made */
    size_t size;
    int failed;
#ifdef ADAPT_THREADS
    pthread_t thread;
    int threaded;
#endif
} trial_job;

static void trial_run(trial_job *j) {
    model *m = model_new(j->sizes);
    arith_enc e;
    size_t i;
    if (m == NULL) {
        j->failed = 1;
        return;
    }
    /* A trial measures the twelve-bit coding alone, under the precise
     * coder too: the model chosen for a file is then the one versions 72,
     * 80 and 81 were given, and since no block is longer under the
     * precise coder than under theirs, neither is the file. */
    /* Trials need a count only. With zero capacity the coder counts
     * settled bytes without touching an output buffer. The four final
     * bytes are mandatory. Once a candidate cannot win, no subsequent
     * byte can lower this bound and the model will be discarded. */
    arith_enc_init(&e, NULL, 0);
    for (i = 0; i < j->n && e.len + 4 < j->limit; i++) {
        encode_byte(m, &e, NULL, j->sample[i]);
    }
    j->size = e.len + 4 < j->limit ? e.len + 4 : j->n;
    model_free(m);
}

#ifdef ADAPT_THREADS
static void *trial_thread(void *arg) {
    trial_run(arg);
    return NULL;
}
#endif

/* The most trials one batch holds: the two families' later sets. */
#define TRIAL_BATCH 8

/* A worker owns one temporary model. Keep reductions in submission
 * order even if thread creation fails and we run a job inline. */
static adapt_status trials_run(trial_job *jobs, size_t count, const uint8_t *block,
                               model_choice *choice, adapt_error *error) {
    size_t i, at, wave = choice->workers < 1 ? 1 : (size_t)choice->workers;
    for (at = 0; at < count; at += wave) {
        size_t end = at + wave < count ? at + wave : count;
        int failed = 0;
        for (i = at; i < end; i++) {
            jobs[i].sample = block;
            choice->trials++;
            choice->trial_bytes += jobs[i].n; /* nominal sample length */
#ifdef ADAPT_THREADS
            if (i + 1 < end && pthread_create(&jobs[i].thread, NULL, trial_thread, &jobs[i]) == 0) {
                jobs[i].threaded = 1;
                continue;
            }
#endif
            trial_run(&jobs[i]);
        }
        for (i = at; i < end; i++) {
#ifdef ADAPT_THREADS
            if (jobs[i].threaded) pthread_join(jobs[i].thread, NULL);
#endif
            failed |= jobs[i].failed;
        }
        if (failed) return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
    }
    return ADAPT_OK;
}

/* A job for the codes: `sizes` with this width and set, on `n` bytes. */
static trial_job trial_of(adapt_sizes sizes, uint8_t class_code, uint8_t set_code, size_t n) {
    trial_job j;
    memset(&j, 0, sizeof(j));
    sizes.class_code = class_code;
    sizes.set_code = set_code;
    j.sizes = sizes;
    j.n = j.limit = n;
    return j;
}

/* One trial alone. */
static adapt_status trial(adapt_sizes sizes, uint8_t class_code, uint8_t set_code, const uint8_t *sample, size_t n,
                          size_t *size_out, model_choice *choice, adapt_error *error) {
    trial_job j = trial_of(sizes, class_code, set_code, n);
    adapt_status status = trials_run(&j, 1, sample, choice, error);
    if (status == ADAPT_OK) {
        *size_out = j.size;
    }
    return status;
}

/* The class-history width and the context set for a file, as header
 * codes, selected from the first block. The width first,
 * from the block's first CLASS_SAMPLE bytes, each width on the full set, a
 * tie to the narrower; a first sample too compressible to rank anything
 * declines the class context and keeps every other. Class history needs
 * repeated observations to train, so a short sample can understate its value.
 * On a long input (CLASS_PROOF_TABLE_LOG) whose sample puts a width within
 * CLASS_BAND of none, that width — the sample's favorite, or the narrower
 * of the two when it favored none — is proved against none on the whole
 * block and taken only where it codes the block smaller; a sample that
 * separates them by more decides. Then the context sets on the sample,
 * family by family — the text family (sets 1, 2, 6) drops record and
 * field first, the binary family (3, 4, 5, 7) word and field first, and a
 * family whose head cannot beat the full set by SET_MARGIN of the sample
 * is not pursued; a block no longer than two samples tries the two heads
 * only. The set that codes the sample smallest wins, ties to fewer
 * contexts then the lower code; a lean choice on a long block is proved
 * on the whole block against the full set (the width's proof already
 * coded it) and reverts unless it wins there by PROOF_MARGIN. The margins
 * reject marginal sample gains that may not survive a longer input. */

/* The whole-block proof of a chosen set against the full one, shared by
 * the fast and normal set choices: the set stays only where it codes the
 * block within PROOF_MARGIN of the full set's coding, which the width's
 * proof may already have made (`whole`, `have_whole`). */
static adapt_status prove_set(adapt_sizes sizes, uint8_t class_code, uint8_t *set_code, const uint8_t *block, size_t n,
                              size_t *whole, int *have_whole, model_choice *choice,
                              adapt_error *error) {
    size_t lean;
    adapt_status status;
    trial_job jobs[2];
    if (*set_code == 0) {
        return ADAPT_OK;
    }
    /* the lean set on the block, and the full set where no proof coded it */
    jobs[0] = trial_of(sizes, class_code, *set_code, n);
    jobs[1] = trial_of(sizes, class_code, 0, n);
    status = trials_run(jobs, *have_whole ? 1 : 2, block, choice, error);
    if (status != ADAPT_OK) {
        return status;
    }
    lean = jobs[0].size;
    if (!*have_whole) {
        *whole = jobs[1].size;
        *have_whole = 1;
    }
    if (lean > PROOF_MARGIN(*whole)) {
        *set_code = 0;
    }
    return ADAPT_OK;
}

/* The arbiters' key policy (adapt.h, ADAPT_MAX_KEYS_VERSION) for a file
 * whose width and set are chosen: the two keyed policies on the sample
 * against the classic keys' size there (`choice->sample` when a trial
 * coded exactly the chosen width and set, else coded here), the smallest
 * taken when it beats the classic keys — by SET_MARGIN on a block longer
 * than two samples, outright when the sample is the block. The classic
 * keys stay the fallback, so no file is written larger than version 72
 * or 19 wrote it, and a sample that is the whole file decides exactly. A
 * proof on the whole block, as the width and the set have, changed no
 * decision on any row of the mixed corpus and cost small files a third
 * of their time, so the sample decides. The second max model and the
 * normal profile choose (ADAPT_MAX_KEYS_VERSION, ADAPT_NORMAL_KEYS_VERSION);
 * the fast and mid profiles, whose one arbiter has no such key, and the
 * adaptive and BMP variants keep the classic keys. */
static adapt_status choose_keys(adapt_sizes sizes, const uint8_t *block, size_t n,
                                model_choice *choice, adapt_error *error) {
    size_t head = n < CLASS_SAMPLE ? n : CLASS_SAMPLE;
    int deep = n > 2 * head;
    size_t classic = choice->sample, best_size, count = 0, first_keyed;
    uint8_t k, best = ADAPT_KEYS_CLASSIC;
    adapt_status status;
    trial_job jobs[3];
    choice->keys = ADAPT_KEYS_CLASSIC;
    if ((sizes.max ? !sizes.model2 : sizes.fast || sizes.mid) || sizes.adaptive || sizes.bmp) {
        return ADAPT_OK;
    }
    sizes.period = choice->period;
    /* the classic keys where no trial coded them, then the two keyed
     * policies: none depends on another's size */
    if (classic == 0) {
        sizes.keys = ADAPT_KEYS_CLASSIC;
        jobs[count++] = trial_of(sizes, choice->class_code, choice->set_code, head);
    }
    first_keyed = count;
    for (k = ADAPT_KEYS_TEXT; k <= ADAPT_KEYS_BINARY; k++) {
        sizes.keys = k;
        jobs[count++] = trial_of(sizes, choice->class_code, choice->set_code, head);
        if (classic) jobs[count - 1].limit = deep ? SET_MARGIN(classic) : classic;
    }
    status = trials_run(jobs, count, block, choice, error);
    if (status != ADAPT_OK) {
        return status;
    }
    if (first_keyed != 0) {
        classic = jobs[0].size;
    }
    best_size = deep ? SET_MARGIN(classic) : classic;
    for (k = ADAPT_KEYS_TEXT; k <= ADAPT_KEYS_BINARY; k++) {
        size_t size = jobs[first_keyed + (size_t)(k - ADAPT_KEYS_TEXT)].size;
        if (size < best_size) {
            best_size = size;
            best = k;
        }
    }
    choice->keys = best;
    return ADAPT_OK;
}

/* The model of a file from its first block: the period, the width, the
 * set and the keys, in that order, each chosen on what the earlier
 * choices fixed (the comment above choose_keys says how the keys are). */
static adapt_status choose_model(adapt_sizes sizes, const uint8_t *block, size_t n,
                                 uint64_t workers, model_choice *choice, adapt_error *error) {
    /* ADAPT_CONTEXTS_LEAN: the set is given (set 3, and `lean` under the
     * max profile, both already in `sizes`); the width is still chosen.
     * The mid profile's set is the profile's (set 0 with MID_DROPPED). */
    const int set_given = sizes.contexts == ADAPT_CONTEXTS_LEAN || sizes.mid;
    size_t head = n < CLASS_SAMPLE ? n : CLASS_SAMPLE;
    int deep = n > 2 * head;
    size_t coded_len[3];
    size_t none, best_size, full;
    /* the whole block under the chosen width and the full set, once proved */
    size_t whole = 0;
    int have_whole = 0;
    uint8_t code, class_code = 0, set_code = 0;
    adapt_status status;
    choice->keys = ADAPT_KEYS_CLASSIC;
    choice->sample = 0;
    choice->trials = 0;
    choice->trial_bytes = 0;
    choice->workers = workers < 1 ? 1 : (workers > TRIAL_BATCH ? TRIAL_BATCH : workers);
    /* The period first: the contexts every trial runs depend on it. */
    sizes.period = sizes.fast ? 0 : adapt_detect_period(block, head);
    choice->period = sizes.period;
    /* the width without a class history first: a sample it codes below
     * CLASS_EVIDENCE declines the class context whatever the other two
     * widths would say, so they are not tried (a 4 KB input's encode is
     * mostly its trials) */
    /* the width trials run on the set the file will run: the given one,
     * else the full set the set trials start from */
    const uint8_t width_set = set_given ? sizes.set_code : 0;
    status = trial(sizes, 0, width_set, block, head, &coded_len[0], choice, error);
    if (status != ADAPT_OK) {
        return status;
    }
    none = coded_len[0];
    if (none < CLASS_EVIDENCE) {
        set_code = width_set;
        /* width none on that set: the trial just run */
        choice->sample = none;
        goto chosen;
    }
    {
        /* the two widths: neither depends on the other */
        trial_job jobs[2];
        jobs[0] = trial_of(sizes, 1, width_set, head);
        jobs[1] = trial_of(sizes, 2, width_set, head);
        status = trials_run(jobs, 2, block, choice, error);
        if (status != ADAPT_OK) {
            return status;
        }
        coded_len[1] = jobs[0].size;
        coded_len[2] = jobs[1].size;
    }
    best_size = none - none / 1024;
    for (code = 1; code < 3; code++) {
        if (coded_len[code] < best_size) {
            best_size = coded_len[code];
            class_code = code;
        }
    }
    /* the width's proof: the whole block without a class history and with
     * the sample's favorite, the winner's coding kept for the set proof */
    if (deep && sizes.table_log >= CLASS_PROOF_TABLE_LOG) {
        uint8_t candidate = class_code != 0 ? class_code : (coded_len[1] <= coded_len[2] ? 1 : 2);
        size_t favorite = coded_len[candidate], band = none / CLASS_BAND;
        if (favorite <= none + band && favorite + band >= none) {
            size_t without, with;
            trial_job jobs[2];
            jobs[0] = trial_of(sizes, 0, width_set, n);
            jobs[1] = trial_of(sizes, candidate, width_set, n);
            status = trials_run(jobs, 2, block, choice, error);
            if (status != ADAPT_OK) {
                return status;
            }
            without = jobs[0].size;
            with = jobs[1].size;
            class_code = with < without ? candidate : 0;
            whole = with < without ? with : without;
            have_whole = 1;
        }
    }
#ifdef ADAPT_SIZES_OVERRIDE
    {
        /* development builds: ADAPT_CLASS_CODE pins the width, so a model
         * experiment is not confounded by the sample's verdict moving */
        const char *o = getenv("ADAPT_CLASS_CODE");
        if (o != NULL && o[0] >= '0' && o[0] <= '2') class_code = (uint8_t)(o[0] - '0');
    }
#endif
    full = coded_len[class_code];
    choice->sample = full;
    if (set_given) {
        set_code = sizes.set_code;
        goto chosen;
    }
    if (sizes.fast) {
        /* The fast profile's sets all cost the decoder the same, so every
         * one is tried and the smallest taken, on the terms below: it must
         * beat the first set by SET_MARGIN of the sample, and a choice on a
         * block longer than two samples is proved on the block. */
        size_t choice_size = SET_MARGIN(full);
        trial_job jobs[ADAPT_FAST_SETS];
        for (code = 1; code < ADAPT_FAST_SETS; code++) {
            jobs[code - 1] = trial_of(sizes, class_code, code, head);
            jobs[code - 1].limit = choice_size;
        }
        status = trials_run(jobs, ADAPT_FAST_SETS - 1, block, choice, error);
        if (status != ADAPT_OK) {
            return status;
        }
        for (code = 1; code < ADAPT_FAST_SETS; code++) {
            size_t size = jobs[code - 1].size;
            if (size < choice_size) {
                choice_size = size;
                set_code = code;
            }
        }
        if (deep) {
            status = prove_set(sizes, class_code, &set_code, block, n, &whole, &have_whole, choice, error);
            if (status != ADAPT_OK) {
                return status;
            }
        }
        if (set_code != 0) choice->sample = choice_size;
    } else {
        /* choice: smallest sample, then fewest contexts, then lower code;
         * consider(code): the trial and the ranking; whether the set beat
         * the full one decides whether its family goes on */
        static const uint8_t families[2][4] = {{1, 2, 6, 0}, {3, 4, 5, 7}};
        size_t choice_size = SET_MARGIN(full);
        unsigned choice_contexts = HASHED + 1;
        size_t f, k;
        /* the sample's size under each set tried, by code */
        size_t set_size[ADAPT_CONTEXT_SETS];
        int tried[ADAPT_CONTEXT_SETS];
        trial_job jobs[TRIAL_BATCH];
        size_t count;
        memset(tried, 0, sizeof(tried));
        /* The trials: both families' heads, which nothing decides, then
         * the later sets of each family whose head beat the full set, on
         * a block longer than two samples. A family's pursuit depends on
         * its own head alone, so the trials run are the ones the ranking
         * below asks for, whatever their order. */
        jobs[0] = trial_of(sizes, class_code, families[0][0], head);
        jobs[1] = trial_of(sizes, class_code, families[1][0], head);
        /* Unlike fast and keyed comparisons, an equal size can win. */
        if (choice_size < head) jobs[0].limit = jobs[1].limit = choice_size + 1;
        status = trials_run(jobs, 2, block, choice, error);
        if (status != ADAPT_OK) {
            return status;
        }
        for (f = 0; f < 2; f++) {
            set_size[families[f][0]] = jobs[f].size;
            tried[families[f][0]] = 1;
        }
        count = 0;
        for (f = 0; f < 2; f++) {
            if (!deep || set_size[families[f][0]] > SET_MARGIN(full)) {
                continue;
            }
            for (k = 1; k < 4 && families[f][k] != 0; k++) {
                jobs[count++] = trial_of(sizes, class_code, families[f][k], head);
                if (choice_size < head) jobs[count - 1].limit = choice_size + 1;
            }
        }
        if (count != 0) {
            status = trials_run(jobs, count, block, choice, error);
            if (status != ADAPT_OK) {
                return status;
            }
            for (k = 0; k < count; k++) {
                set_size[jobs[k].sizes.set_code] = jobs[k].size;
                tried[jobs[k].sizes.set_code] = 1;
            }
        }
        for (f = 0; f < 2; f++) {
            for (k = 0; k < 4; k++) {
                size_t size;
                unsigned contexts;
                int beats, better;
                code = families[f][k];
                if (code == 0 || !tried[code]) {
                    break;
                }
                size = set_size[code];
                contexts = HASHED + 1 - popcount16(CONTEXT_SETS[code]);
                beats = size <= SET_MARGIN(full);
                better = size < choice_size ||
                         (size == choice_size && (contexts < choice_contexts || (contexts == choice_contexts && code < set_code)));
                if (better) {
                    choice_size = size;
                    choice_contexts = contexts;
                    set_code = code;
                }
                if (k == 0 && !beats) {
                    break;
                }
            }
        }
        if (deep) {
            status = prove_set(sizes, class_code, &set_code, block, n, &whole, &have_whole, choice, error);
            if (status != ADAPT_OK) {
                return status;
            }
        }
        if (set_code != 0) choice->sample = choice_size;
    }
chosen:
    choice->class_code = class_code;
    choice->set_code = set_code;
    return choose_keys(sizes, block, n, choice, error);
}

/* ------------------------------------------------------------------------
 * The verifier: a second model that decodes every framed block as the
 * encoder finishes it and compares the bytes with the source.
 * --------------------------------------------------------------------- */

/* A block handed to the verifier: its source bytes and its framed form,
 * copied so the encoder may reuse its own buffers at once. */
typedef struct verify_slot {
    uint8_t *source;
    uint8_t *framed;
    size_t n;
    size_t framed_len;
    size_t framed_cap;
} verify_slot;

typedef struct verifier {
    block_decoder decoder;
    adapt_sizes sizes;
    segment_counter segments;
    uint8_t *scratch;
    crc32_table crc_table;
    uint64_t seen;
    uint32_t crc;
    int ended;
    /* Under the text transform the recovered blocks are undone here, and
     * `seen` and `crc` — the trailer's — count the original bytes. */
    text_inverse inv;
    uint8_t *undone; /* TEXT_INVERSE_SLACK * VERIFY_UNDO_CHUNK */
    int has_inv;
#ifdef ADAPT_THREADS
    /* The proof on its own thread: a ring of VERIFY_QUEUE slots the
     * encoder fills and the thread drains in order; the encoder waits
     * when the ring is full, the thread when it is empty. The first fault
     * is kept and returned to the encoder at its next submission or at
     * the finish. Every field below is read and written under `lock`
     * except the decoder's own state, which only the thread touches
     * until the join. */
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    verify_slot slots[VERIFY_QUEUE];
    size_t head;
    size_t queued;
    int running;
    /* 0 nothing, 1 the mutex, 2 the mutex and the condition: what to destroy. */
    int synchronised;
    int closing;
    int failed;
    adapt_status status;
    adapt_error error;
#endif
} verifier;

static adapt_status verifier_block(verifier *v, const uint8_t *source, size_t n, const uint8_t *framed, size_t framed_len,
                                   adapt_error *error);

#ifdef ADAPT_THREADS
static void *verifier_thread(void *arg) {
    verifier *v = arg;
    pthread_mutex_lock(&v->lock);
    for (;;) {
        verify_slot *s;
        adapt_status status = ADAPT_OK;
        adapt_error cause;
        while (v->queued == 0 && !v->closing) {
            pthread_cond_wait(&v->changed, &v->lock);
        }
        if (v->queued == 0) {
            break;
        }
        s = &v->slots[v->head];
        if (!v->failed) {
            pthread_mutex_unlock(&v->lock);
            status = verifier_block(v, s->source, s->n, s->framed, s->framed_len, &cause);
            pthread_mutex_lock(&v->lock);
            if (status != ADAPT_OK) {
                v->failed = 1;
                v->status = status;
                v->error = cause;
            }
        }
        v->head = (v->head + 1) % VERIFY_QUEUE;
        v->queued -= 1;
        pthread_cond_broadcast(&v->changed);
    }
    pthread_mutex_unlock(&v->lock);
    return NULL;
}

/* Stop the thread and wait for it; the decoder's state is then this
 * thread's to read. */
static void verifier_join(verifier *v) {
    if (!v->running) {
        return;
    }
    pthread_mutex_lock(&v->lock);
    v->closing = 1;
    pthread_cond_broadcast(&v->changed);
    pthread_mutex_unlock(&v->lock);
    pthread_join(v->thread, NULL);
    v->running = 0;
}
#endif

#define VERIFY_UNDO_CHUNK ((size_t)4096)

static adapt_status verifier_init(verifier *v, adapt_sizes sizes, adapt_error *error) {
    v->decoder.m = model_new(sizes);
    v->sizes = sizes;
    counter_init(&v->segments, sizes.segmented);
    v->scratch = malloc(ADAPT_BLOCK_BYTES);
    crc32_table_init(&v->crc_table);
    v->seen = 0;
    v->crc = CRC32_INIT;
    v->ended = 0;
    if (v->decoder.m == NULL || v->scratch == NULL) {
        return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
    }
    if (sizes.text == ADAPT_TEXT_ON) {
        v->undone = malloc(TEXT_INVERSE_SLACK * VERIFY_UNDO_CHUNK);
        if (v->undone == NULL || !text_inverse_init(&v->inv)) {
            return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        }
        v->has_inv = 1;
    }
#ifdef ADAPT_THREADS
    {
        size_t i;
        v->head = 0;
        v->queued = 0;
        v->closing = 0;
        v->failed = 0;
        v->status = ADAPT_OK;
        for (i = 0; i < VERIFY_QUEUE; i++) {
            v->slots[i].source = malloc(ADAPT_BLOCK_BYTES);
            v->slots[i].framed_cap = ADAPT_BLOCK_HEADER_BYTES + ADAPT_BLOCK_BYTES + CODED_SLACK;
            v->slots[i].framed = malloc(v->slots[i].framed_cap);
            if (v->slots[i].source == NULL || v->slots[i].framed == NULL) {
                return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
            }
        }
        if (pthread_mutex_init(&v->lock, NULL) != 0) {
            return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        }
        v->synchronised = 1;
        if (pthread_cond_init(&v->changed, NULL) != 0) {
            return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        }
        v->synchronised = 2;
        if (pthread_create(&v->thread, NULL, verifier_thread, v) != 0) {
            return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        }
        v->running = 1;
    }
#endif
    return ADAPT_OK;
}

/* The zero state verifier_free accepts before verifier_init ran. */
static void verifier_clear(verifier *v) {
    v->decoder.m = NULL;
    v->scratch = NULL;
    v->undone = NULL;
    v->has_inv = 0;
    counter_init(&v->segments, 0);
#ifdef ADAPT_THREADS
    {
        size_t i;
        for (i = 0; i < VERIFY_QUEUE; i++) {
            v->slots[i].source = NULL;
            v->slots[i].framed = NULL;
        }
        v->running = 0;
        v->synchronised = 0;
    }
#endif
}

static void verifier_free(verifier *v) {
#ifdef ADAPT_THREADS
    {
        size_t i;
        verifier_join(v);
        if (v->synchronised >= 2) {
            pthread_cond_destroy(&v->changed);
        }
        if (v->synchronised >= 1) {
            pthread_mutex_destroy(&v->lock);
        }
        v->synchronised = 0;
        for (i = 0; i < VERIFY_QUEUE; i++) {
            free(v->slots[i].source);
            free(v->slots[i].framed);
            v->slots[i].source = NULL;
            v->slots[i].framed = NULL;
        }
    }
#endif
    model_free(v->decoder.m);
    counter_free(&v->segments);
    free(v->scratch);
    if (v->has_inv) text_inverse_free(&v->inv);
    free(v->undone);
    v->undone = NULL;
    v->has_inv = 0;
    v->decoder.m = NULL;
    v->scratch = NULL;
}

/* Hand one framed block and its source to the proof. With a thread it is
 * queued, and a fault the thread found earlier is returned instead; the
 * encoder then stops, up to VERIFY_QUEUE blocks after the fault, and the
 * bytes written meanwhile are not to be trusted.
 * Without a thread the block is proven here. */
static adapt_status verifier_submit(verifier *v, const uint8_t *source, size_t n, const uint8_t *framed, size_t framed_len,
                                    adapt_error *error) {
#ifdef ADAPT_THREADS
    verify_slot *s;
    pthread_mutex_lock(&v->lock);
    while (v->queued == VERIFY_QUEUE && !v->failed) {
        pthread_cond_wait(&v->changed, &v->lock);
    }
    if (v->failed) {
        adapt_status status = v->status;
        if (error != NULL) {
            *error = v->error;
        }
        pthread_mutex_unlock(&v->lock);
        return status;
    }
    s = &v->slots[(v->head + v->queued) % VERIFY_QUEUE];
    if (framed_len > s->framed_cap) {
        /* the table of a file of many segments outgrows a block's slot */
        uint8_t *grown = realloc(s->framed, framed_len);
        if (grown == NULL) {
            pthread_mutex_unlock(&v->lock);
            return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        }
        s->framed = grown;
        s->framed_cap = framed_len;
    }
    memcpy(s->source, source, n);
    s->n = n;
    memcpy(s->framed, framed, framed_len);
    s->framed_len = framed_len;
    v->queued += 1;
    pthread_cond_broadcast(&v->changed);
    pthread_mutex_unlock(&v->lock);
    return ADAPT_OK;
#else
    return verifier_block(v, source, n, framed, framed_len, error);
#endif
}

/* One framed block — its header and payload exactly as written, or the
 * trailer with an empty source — against its source bytes. Every fault is
 * ADAPT_ERROR_VERIFICATION. */
static adapt_status verifier_block(verifier *v, const uint8_t *source, size_t n, const uint8_t *framed, size_t framed_len,
                                   adapt_error *error) {
    adapt_error cause;
    size_t pos = 0, raw, payload_len;
    const uint8_t *payload;
    uint8_t method;
    if (v->ended) {
        fail(&cause, ADAPT_ERROR_TRAILING_BYTES, framed_len, 0);
        return fail_verification(error, &cause);
    }
    if (read_block(framed, framed_len, &pos, &method, &raw, &payload, &payload_len, &cause) != ADAPT_OK) {
        return fail_verification(error, &cause);
    }
    if (method == METHOD_SEGMENT) {
        if (counter_marker(&v->segments, &cause) != ADAPT_OK) {
            return fail_verification(error, &cause);
        }
        model_free(v->decoder.m);
        v->decoder.m = model_new(v->sizes);
        if (v->decoder.m == NULL) {
            return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        }
    } else if (method == METHOD_TABLE) {
        size_t len;
        if (counter_table_len(&v->segments, &len, &cause) != ADAPT_OK) {
            return fail_verification(error, &cause);
        }
        if (framed_len - pos != len) {
            fail(&cause, ADAPT_ERROR_BAD_BLOCK, 0, 0);
            return fail_verification(error, &cause);
        }
        if (counter_table(&v->segments, framed + pos, &cause) != ADAPT_OK) {
            return fail_verification(error, &cause);
        }
        pos = framed_len;
    }
    if (pos != framed_len) {
        fail(&cause, ADAPT_ERROR_TRAILING_BYTES, framed_len - pos, 0);
        return fail_verification(error, &cause);
    }
    if (method == METHOD_SEGMENT || method == METHOD_TABLE) {
        return ADAPT_OK;
    }
    if (method == METHOD_END) {
        uint64_t len;
        uint32_t sum;
        if (counter_end(&v->segments, &cause) != ADAPT_OK) {
            return fail_verification(error, &cause);
        }
        read_trailer_payload(payload, &len, &sum);
        if (v->has_inv && !text_inverse_complete(&v->inv)) {
            fail(&cause, ADAPT_ERROR_BAD_TEXT, 0, 0);
            return fail_verification(error, &cause);
        }
        if (len != v->seen || sum != ~v->crc) {
            fail(&cause, ADAPT_ERROR_CHECKSUM, 0, 0);
            return fail_verification(error, &cause);
        }
        v->ended = 1;
        return ADAPT_OK;
    }
    if (counter_block(&v->segments, raw, framed_len, &cause) != ADAPT_OK) {
        return fail_verification(error, &cause);
    }
    if (decode_block(&v->decoder, method, raw, payload, payload_len, v->scratch, &cause) != ADAPT_OK) {
        return fail_verification(error, &cause);
    }
    if (v->sizes.x86) {
        x86_inverse(v->scratch, raw);
    }
    if (v->sizes.bmp) bmp_transform(v->scratch, raw, v->seen, v->sizes, 1);
    if (raw != n || memcmp(v->scratch, source, n) != 0) {
        return fail_verification(error, NULL);
    }
    if (v->has_inv) {
        /* what a decoder would write: the block undone, counted and summed */
        size_t at;
        for (at = 0; at < raw; at += VERIFY_UNDO_CHUNK) {
            size_t take = raw - at < VERIFY_UNDO_CHUNK ? raw - at : VERIFY_UNDO_CHUNK;
            size_t w = text_inverse_feed(&v->inv, v->scratch + at, take, v->undone);
            if (w == (size_t)-1) {
                fail(&cause, ADAPT_ERROR_BAD_TEXT, 0, 0);
                return fail_verification(error, &cause);
            }
            v->seen += w;
            v->crc = crc32_update(&v->crc_table, v->crc, v->undone, w);
        }
        return ADAPT_OK;
    }
    v->seen += raw;
    v->crc = crc32_update(&v->crc_table, v->crc, v->scratch, raw);
    return ADAPT_OK;
}

/* After the last submission: every queued block proven, and the trailer
 * seen. */
static adapt_status verifier_finish(verifier *v, adapt_error *error) {
    adapt_error cause;
#ifdef ADAPT_THREADS
    verifier_join(v);
    if (v->failed) {
        if (error != NULL) {
            *error = v->error;
        }
        return v->status;
    }
#endif
    if (!v->ended) {
        fail(&cause, ADAPT_ERROR_TRUNCATED, 0, 0);
        return fail_verification(error, &cause);
    }
    return ADAPT_OK;
}

/* ------------------------------------------------------------------------
 * Segments on threads
 * --------------------------------------------------------------------- */

/* Bytes the parallel encoder needs for `workers` segments in flight: each
 * worker holds a model, its segment's input and coded form, and a block's
 * workspace (the block it transforms and codes, the one its proof decodes
 * into, the scan table); the coder itself holds a block's workspace and
 * the headroom, as the in-order encoder does. */
uint64_t adapt_parallel_encode_memory_bound(adapt_sizes sizes, uint64_t workers, uint64_t segment_bytes) {
    uint64_t each = adapt_model_bytes(sizes) + segment_bytes + adapt_segment_out_bound(segment_bytes) + CODED_SLACK +
                    block_workspace();
    return saturating_add(saturating_mul(each, workers), block_workspace() + HEADROOM);
}

uint64_t adapt_encode_workers(adapt_sizes sizes, uint64_t max_memory, uint64_t segment_bytes, uint64_t threads) {
#ifdef ADAPT_THREADS
    uint64_t w = threads > ADAPT_WORKERS_MAX ? ADAPT_WORKERS_MAX : threads;
    if (!sizes.segmented || !adapt_segment_bytes_valid(segment_bytes)) {
        return 1;
    }
    while (w >= 2 && adapt_parallel_encode_memory_bound(sizes, w, segment_bytes) > max_memory) {
        w--;
    }
    return w < 1 ? 1 : w;
#else
    (void)sizes;
    (void)max_memory;
    (void)segment_bytes;
    (void)threads;
    return 1;
#endif
}

#ifdef ADAPT_THREADS
/* One segment's coding, on a worker: its input, whole blocks, is coded
 * under a fresh model into `framed`, block after block as the in-order
 * encoder frames them; then, when asked, proven — the framed blocks
 * decoded under another fresh model and compared with the input — before
 * the coder writes them. One model is live per worker at a time. */
typedef struct segment_job {
    adapt_sizes sizes;
    int verify;
    /* the segment's index, and its first byte's offset in the input */
    uint64_t index;
    uint64_t position;
    uint8_t *input;
    size_t n;
    uint8_t *framed;
    size_t framed_cap;
    size_t framed_len;
    /* the block being coded (a transformed copy), the proof's block, the
     * repeat scan */
    uint8_t *work;
    uint8_t *scratch;
    uint32_t *scan;
    adapt_status status;
    adapt_error error;
    pthread_t thread;
    int busy;
} segment_job;

static void verify_segment(segment_job *j) {
    block_decoder d;
    adapt_error cause;
    size_t pos = 0, seen = 0;
    d.m = model_new(j->sizes);
    if (d.m == NULL) {
        j->status = fail(&j->error, ADAPT_ERROR_ALLOCATION, 0, 0);
        return;
    }
    while (pos < j->framed_len) {
        uint8_t method;
        size_t raw, payload_len;
        const uint8_t *payload;
        if (read_block(j->framed, j->framed_len, &pos, &method, &raw, &payload, &payload_len, &cause) != ADAPT_OK) {
            j->status = fail_verification(&j->error, &cause);
            break;
        }
        if (!method_is_block(method) || raw > j->n - seen) {
            fail(&cause, ADAPT_ERROR_BAD_BLOCK, 0, 0);
            j->status = fail_verification(&j->error, &cause);
            break;
        }
        if (decode_block(&d, method, raw, payload, payload_len, j->scratch, &cause) != ADAPT_OK) {
            j->status = fail_verification(&j->error, &cause);
            break;
        }
        if (j->sizes.x86) {
            x86_inverse(j->scratch, raw);
        }
        if (j->sizes.bmp) {
            bmp_transform(j->scratch, raw, j->position + seen, j->sizes, 1);
        }
        if (memcmp(j->scratch, j->input + seen, raw) != 0) {
            j->status = fail_verification(&j->error, NULL);
            break;
        }
        seen += raw;
    }
    if (j->status == ADAPT_OK && seen != j->n) {
        fail(&cause, ADAPT_ERROR_TRUNCATED, 0, 0);
        j->status = fail_verification(&j->error, &cause);
    }
    model_free(d.m);
}

static void *segment_thread(void *arg) {
    segment_job *j = arg;
    model *m = model_new(j->sizes);
    size_t at = 0;
    j->framed_len = 0;
    j->status = ADAPT_OK;
    if (m == NULL) {
        j->status = fail(&j->error, ADAPT_ERROR_ALLOCATION, 0, 0);
        return NULL;
    }
    while (at < j->n) {
        size_t n = j->n - at < ADAPT_BLOCK_BYTES ? j->n - at : ADAPT_BLOCK_BYTES;
        memcpy(j->work, j->input + at, n);
        j->framed_len += frame_block(m, j->sizes, j->work, n, j->position + at, j->scan, j->framed + j->framed_len,
                                     j->framed_cap - j->framed_len);
        at += n;
    }
    model_free(m);
    if (j->verify) {
        verify_segment(j);
    }
    return NULL;
}

static void segment_job_free(segment_job *j) {
    free(j->input);
    free(j->framed);
    free(j->work);
    free(j->scratch);
    free(j->scan);
}

static int segment_job_alloc(segment_job *j, adapt_sizes sizes, uint64_t segment_bytes, int verify) {
    memset(j, 0, sizeof(*j));
    j->sizes = sizes;
    j->verify = verify;
    j->framed_cap = (size_t)adapt_segment_out_bound(segment_bytes) + CODED_SLACK;
    j->input = malloc((size_t)segment_bytes);
    j->framed = malloc(j->framed_cap);
    j->work = malloc(ADAPT_BLOCK_BYTES);
    j->scratch = verify ? malloc(ADAPT_BLOCK_BYTES) : NULL;
    j->scan = malloc(SCAN_SLOTS * sizeof(uint32_t));
    return j->input != NULL && j->framed != NULL && j->work != NULL && (!verify || j->scratch != NULL) && j->scan != NULL;
}

/* Start job j on a thread, or run it here when no thread can be made. */
static void segment_job_start(segment_job *j) {
    j->busy = 1;
    if (pthread_create(&j->thread, NULL, segment_thread, j) != 0) {
        segment_thread(j);
        j->busy = 2;
    }
}

static void segment_job_wait(segment_job *j) {
    if (j->busy == 1) {
        pthread_join(j->thread, NULL);
    }
    j->busy = 0;
}

/* The finished segment j, in order: the marker before every segment after
 * the first, then its framed blocks, into the coder's counter and output. */
static adapt_status segment_job_emit(segment_job *j, adapt_write_fn write, void *write_context, segment_counter *segments,
                                     uint64_t *output_bytes, adapt_error *error) {
    int rc;
    adapt_status status;
    if (j->status != ADAPT_OK) {
        if (error != NULL) {
            *error = j->error;
        }
        return j->status;
    }
    if (j->index > 0) {
        uint8_t marker = METHOD_SEGMENT;
        status = counter_close(segments, error);
        if (status != ADAPT_OK) {
            return status;
        }
        rc = write(write_context, &marker, 1);
        if (rc != 0) {
            return fail(error, ADAPT_ERROR_IO, (uint64_t)(rc < 0 ? -(int64_t)rc : rc), 0);
        }
        *output_bytes += 1;
        segments->coded += 1;
    }
    rc = write(write_context, j->framed, j->framed_len);
    if (rc != 0) {
        return fail(error, ADAPT_ERROR_IO, (uint64_t)(rc < 0 ? -(int64_t)rc : rc), 0);
    }
    *output_bytes += j->framed_len;
    segments->raw += j->n;
    segments->coded += j->framed_len;
    return ADAPT_OK;
}

/* The segments of the input after its first block, `first_n` bytes
 * already in `first`, coded `workers` at a time and written in order:
 * segment k on slot k mod workers, each slot's previous segment written
 * as the slot is reused, the last ones after the input ends. The bytes
 * are the in-order encoder's, which codes each segment under a fresh
 * model too. */
static adapt_status encode_segments_parallel(adapt_read_fn read, void *read_context, adapt_write_fn write,
                                             void *write_context, adapt_sizes sizes, uint64_t segment_bytes,
                                             uint64_t workers, int verify, const uint8_t *first, size_t first_n,
                                             segment_counter *segments, const crc32_table *crc_table, uint32_t *crc,
                                             uint64_t *input_bytes, uint64_t *output_bytes, adapt_error *error) {
    segment_job *jobs;
    size_t slots = (size_t)workers, i;
    uint64_t index = 0, position = 0;
    adapt_status status = ADAPT_OK;
    jobs = calloc(slots, sizeof(*jobs));
    if (jobs == NULL) {
        return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
    }
    for (i = 0; i < slots; i++) {
        if (!segment_job_alloc(&jobs[i], sizes, segment_bytes, verify)) {
            status = fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        }
    }
    while (status == ADAPT_OK) {
        segment_job *j = &jobs[index % slots];
        size_t n = 0, got = 0;
        if (j->busy) {
            segment_job_wait(j);
            status = segment_job_emit(j, write, write_context, segments, output_bytes, error);
            if (status != ADAPT_OK) {
                break;
            }
        }
        if (index == 0) {
            memcpy(j->input, first, first_n);
            n = first_n;
        }
        if (index > 0 || first_n == ADAPT_BLOCK_BYTES) {
            status = fill(read, read_context, j->input + n, (size_t)segment_bytes - n, &got, error);
            if (status != ADAPT_OK) {
                break;
            }
            n += got;
        }
        if (n == 0) {
            break;
        }
        *input_bytes += n;
        *crc = crc32_update(crc_table, *crc, j->input, n);
        j->index = index;
        j->position = position;
        j->n = n;
        position += n;
        index += 1;
        segment_job_start(j);
    }
    /* the segments still in flight, in order; after a failure they are
     * waited for and dropped */
    for (i = 0; i < slots; i++) {
        segment_job *j = &jobs[(index + i) % slots];
        if (!j->busy) {
            continue;
        }
        segment_job_wait(j);
        if (status == ADAPT_OK) {
            status = segment_job_emit(j, write, write_context, segments, output_bytes, error);
        }
    }
    for (i = 0; i < slots; i++) {
        segment_job_free(&jobs[i]);
    }
    free(jobs);
    return status;
}
#else
static adapt_status encode_segments_parallel(adapt_read_fn read, void *read_context, adapt_write_fn write,
                                             void *write_context, adapt_sizes sizes, uint64_t segment_bytes,
                                             uint64_t workers, int verify, const uint8_t *first, size_t first_n,
                                             segment_counter *segments, const crc32_table *crc_table, uint32_t *crc,
                                             uint64_t *input_bytes, uint64_t *output_bytes, adapt_error *error) {
    (void)read;
    (void)read_context;
    (void)write;
    (void)write_context;
    (void)sizes;
    (void)segment_bytes;
    (void)workers;
    (void)verify;
    (void)first;
    (void)first_n;
    (void)segments;
    (void)crc_table;
    (void)crc;
    (void)input_bytes;
    (void)output_bytes;
    return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
}
#endif

/* ------------------------------------------------------------------------
 * The encoder
 * --------------------------------------------------------------------- */

/* Encode `read` into `write`; when `v` is given, every finished block —
 * its source bytes, and its header and payload exactly as written — is
 * proven before the next one is coded, and finally the trailer. */
/* The segment table as the file carries it: the method byte, the entries,
 * the count; malloc'd into *out. */
static adapt_status segment_table_bytes(const segment_counter *c, uint8_t **out, size_t *out_len, adapt_error *error) {
    size_t len = adapt_segment_table_len((uint64_t)c->count), i;
    uint8_t *table = malloc(len);
    if (table == NULL) {
        return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
    }
    table[0] = METHOD_TABLE;
    for (i = 0; i < 2 * c->count; i++) {
        uint32_t v = c->entries[i];
        table[1 + 4 * i] = (uint8_t)v;
        table[2 + 4 * i] = (uint8_t)(v >> 8);
        table[3 + 4 * i] = (uint8_t)(v >> 16);
        table[4 + 4 * i] = (uint8_t)(v >> 24);
    }
    table[len - 4] = (uint8_t)c->count;
    table[len - 3] = (uint8_t)(c->count >> 8);
    table[len - 2] = (uint8_t)(c->count >> 16);
    table[len - 1] = (uint8_t)(c->count >> 24);
    *out = table;
    *out_len = len;
    return ADAPT_OK;
}

/* ------------------------------------------------------------------------
 * The text transform as a reader: what the coder reads is the transform
 * of what the caller's reader gives, primed with the first block the
 * encoder already took to choose its model. The original bytes' count
 * and checksum, the trailer's, are kept here; with `verify` the inverse
 * runs over every byte produced and is held against the original.
 * --------------------------------------------------------------------- */

#define TEXT_CHUNK ((size_t)1 << 16)

typedef struct text_source {
    adapt_read_fn read;
    void *read_context;
    text_forward fwd;
    uint8_t *in;      /* TEXT_CHUNK original bytes */
    uint8_t *out;     /* their transform: 2 * TEXT_CHUNK + TEXT_FORWARD_SLACK */
    size_t out_len, out_pos;
    int eof;
    const crc32_table *crc_table;
    uint32_t crc;
    uint64_t bytes, produced;
    /* the proof: the inverse of what is produced, against the original */
    int verify;
    text_inverse inv;
    uint8_t *back;    /* TEXT_INVERSE_SLACK * TEXT_PROOF_CHUNK */
    uint8_t *ring;    /* original bytes not yet reproduced */
    size_t ring_len;
    int mismatch;
} text_source;

#define TEXT_PROOF_CHUNK ((size_t)4096)
#define TEXT_RING_BYTES (TEXT_CHUNK + ADAPT_BLOCK_BYTES + TEXT_WORD_MAX + 8)

static void text_source_free(text_source *t) {
    if (t == NULL) return;
    text_forward_free(&t->fwd);
    text_inverse_free(&t->inv);
    free(t->in);
    free(t->out);
    free(t->back);
    free(t->ring);
    free(t);
}

/* The proof over `n` produced bytes: their inverse must be the next `n'`
 * original bytes waiting in the ring. */
static void text_source_prove(text_source *t, const uint8_t *p, size_t n) {
    size_t i;
    if (!t->verify || t->mismatch) return;
    for (i = 0; i < n && !t->mismatch; i += TEXT_PROOF_CHUNK) {
        size_t take = n - i < TEXT_PROOF_CHUNK ? n - i : TEXT_PROOF_CHUNK;
        size_t w = text_inverse_feed(&t->inv, p + i, take, t->back);
        if (w == (size_t)-1 || w > t->ring_len || memcmp(t->back, t->ring, w) != 0) {
            t->mismatch = 1;
            return;
        }
        memmove(t->ring, t->ring + w, t->ring_len - w);
        t->ring_len -= w;
    }
}

/* Original bytes the coder will read transformed: counted, summed, and
 * with `verify` kept until their inverse has been checked. */
static int text_source_take(text_source *t, const uint8_t *p, size_t n) {
    t->crc = crc32_update(t->crc_table, t->crc, p, n);
    t->bytes += n;
    if (t->verify) {
        if (t->ring_len + n > TEXT_RING_BYTES) return 0;
        memcpy(t->ring + t->ring_len, p, n);
        t->ring_len += n;
    }
    return 1;
}

static text_source *text_source_new(adapt_read_fn read, void *read_context, const crc32_table *crc_table, int verify,
                                    const uint8_t *first, size_t first_len) {
    text_source *t = calloc(1, sizeof(*t));
    if (t == NULL) return NULL;
    t->read = read;
    t->read_context = read_context;
    t->crc_table = crc_table;
    t->crc = CRC32_INIT;
    t->verify = verify;
    t->in = malloc(TEXT_CHUNK);
    /* the first block's transform is produced at once, so `out` holds a block's worth */
    t->out = malloc(2 * (ADAPT_BLOCK_BYTES > TEXT_CHUNK ? ADAPT_BLOCK_BYTES : TEXT_CHUNK) + TEXT_FORWARD_SLACK);
    if (verify) {
        t->back = malloc(TEXT_INVERSE_SLACK * TEXT_PROOF_CHUNK);
        t->ring = malloc(TEXT_RING_BYTES);
    }
    if (t->in == NULL || t->out == NULL || (verify && (t->back == NULL || t->ring == NULL)) || !text_forward_init(&t->fwd) ||
        (verify && !text_inverse_init(&t->inv))) {
        text_source_free(t);
        return NULL;
    }
    if (!text_source_take(t, first, first_len)) {
        text_source_free(t);
        return NULL;
    }
    t->out_len = text_forward_feed(&t->fwd, first, first_len, t->out);
    if (first_len == 0) {
        t->out_len += text_forward_end(&t->fwd, t->out + t->out_len);
        t->eof = 1;
    }
    text_source_prove(t, t->out, t->out_len);
    t->produced = t->out_len;
    return t;
}

static int text_source_read(void *context, uint8_t *buf, size_t len, size_t *got) {
    text_source *t = context;
    size_t w = 0;
    while (w < len) {
        size_t take;
        if (t->out_pos == t->out_len) {
            size_t n = 0;
            int rc;
            if (t->eof) break;
            rc = t->read(t->read_context, t->in, TEXT_CHUNK, &n);
            if (rc != 0) return rc;
            if (n > TEXT_CHUNK) return -1;
            t->out_pos = 0;
            if (n == 0) {
                t->eof = 1;
                t->out_len = text_forward_end(&t->fwd, t->out);
            } else {
                if (!text_source_take(t, t->in, n)) return -1;
                t->out_len = text_forward_feed(&t->fwd, t->in, n, t->out);
            }
            text_source_prove(t, t->out, t->out_len);
            t->produced += t->out_len;
            continue;
        }
        take = t->out_len - t->out_pos;
        if (take > len - w) take = len - w;
        memcpy(buf + w, t->out + t->out_pos, take);
        t->out_pos += take;
        w += take;
    }
    *got = w;
    return 0;
}

/* Whether the proof held to the end: every original byte reproduced. */
static int text_source_proven(const text_source *t) {
    return !t->verify || (!t->mismatch && t->ring_len == 0 && text_inverse_complete(&t->inv));
}

static adapt_status encode_blocks(adapt_read_fn read, void *read_context, adapt_write_fn write, void *write_context,
                                  adapt_sizes sizes, uint64_t max_memory, uint64_t segment_bytes, verifier *v,
                                  uint64_t workers, int verify, adapt_stats *stats, adapt_error *error) {
    adapt_status status;
    model *m = NULL;
    uint32_t *scan = NULL;
    uint8_t *block = NULL;
    uint8_t *framed = NULL;
    uint8_t *table = NULL;
    /* The block as read, kept for the proof when `block` is transformed. */
    uint8_t *orig = NULL;
    text_source *text = NULL;
    segment_counter segments;
    crc32_table crc_table;
    uint32_t crc = CRC32_INIT;
    uint64_t input_bytes = 0;
    uint64_t output_bytes = ADAPT_HEADER_BYTES;
    /* the first block's trials, for the stats */
    uint32_t trials = 0;
    uint64_t trial_bytes = 0;
    size_t n, framed_cap = ADAPT_BLOCK_HEADER_BYTES + ADAPT_BLOCK_BYTES + CODED_SLACK;
    uint8_t header[ADAPT_HEADER_MAX_BYTES];
    size_t header_len;
    uint8_t trailer[ADAPT_TRAILER_BYTES];
    int first = 1;
    /* every max encode writes the second max model (ADAPT_SIZING_MODEL2);
     * the older max versions decode as written and are no longer written.
     * The adaptive and BMP variants of the max profile have no sizing byte
     * and keep the first model, whatever the caller's sizes say. */
    sizes.model2 = (uint8_t)(sizes.max && !sizes.adaptive && !sizes.bmp);
    /* and with it the precise coder (ADAPT_MAX_PRECISE_VERSION) */
    sizes.precise = sizes.model2;
    if (!sizes_valid(sizes)) {
        return fail(error, ADAPT_ERROR_BAD_HEADER, 0, 0);
    }
    if (sizes.segmented && !adapt_segment_bytes_valid(segment_bytes)) {
        return fail(error, ADAPT_ERROR_BAD_HEADER, 0, 0);
    }
    status = check_memory(adapt_encode_memory_bound(sizes), max_memory, error);
    if (status != ADAPT_OK) {
        return status;
    }
    counter_init(&segments, sizes.segmented);
    scan = malloc(SCAN_SLOTS * sizeof(uint32_t));
    block = malloc(ADAPT_BLOCK_BYTES);
    framed = malloc(framed_cap);
    if (scan == NULL || block == NULL || framed == NULL) {
        status = fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
        goto done;
    }
    crc32_table_init(&crc_table);
    /* The first block is read before the header is written: the file's
     * class-history width and its context set are chosen from it. A block
     * the model would not run on declines the class context and keeps
     * every other. */
    status = fill(read, read_context, block, ADAPT_BLOCK_BYTES, &n, error);
    if (status != ADAPT_OK) {
        goto done;
    }
    /* The text transform: asked for, or the first block looks like text.
     * From here on the coder reads the transform, its first block first,
     * and chooses its model from that. */
    if (sizes.text == ADAPT_TEXT_ON ||
        (sizes.text == ADAPT_TEXT_AUTO && !sizes.split && !sizes.adaptive && !sizes.bmp && text_detect(block, n))) {
        sizes.text = ADAPT_TEXT_ON;
        /* the max profile is written sized under the transform, its
         * arbiters starting at 1/32 (ADAPT_SIZING_LOW_START) */
        if (sizes.max) sizes.low_start = 1;
        text = text_source_new(read, read_context, &crc_table, v != NULL || verify, block, n);
        if (text == NULL) {
            status = fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
            goto done;
        }
        read = text_source_read;
        read_context = text;
        status = fill(read, read_context, block, ADAPT_BLOCK_BYTES, &n, error);
        if (status != ADAPT_OK) {
            goto done;
        }
    } else {
        sizes.text = 0;
    }
    /* the lean set when asked for: set 3, and the lean bit under the max
     * profile (the fast profile has its own menu and refuses it) */
    if (sizes.contexts == ADAPT_CONTEXTS_LEAN) {
        sizes.set_code = 3;
        sizes.lean = (uint8_t)(sizes.max && !sizes.adaptive && !sizes.bmp);
    }
    sizes.keys = ADAPT_KEYS_CLASSIC;
    trials = 0;
    trial_bytes = 0;
    /* A split stream uses the fixed mid set. Sampling raw hashes would
     * select a class history for bytes the predictor will never see. */
    if (sizes.split || n == 0 || (entropy_256(block, n) >= SKIP_ENTROPY_256 && !repeats_within(block, n, scan))) {
        sizes.class_code = 0;
        sizes.set_code = sizes.contexts == ADAPT_CONTEXTS_LEAN ? 3 : 0;
        sizes.period = 0;
    } else {
        model_choice choice;
        /* a threaded encode holds the memory of `workers` models; no
         * segment is in flight yet, so its trials may use it */
        status = choose_model(sizes, block, n, workers >= 2 && sizes.segmented ? workers : 1, &choice,
                              error);
        if (status != ADAPT_OK) {
            goto done;
        }
        sizes.class_code = choice.class_code;
        sizes.set_code = choice.set_code;
        sizes.period = choice.period;
        sizes.keys = choice.keys;
        trials = choice.trials;
        trial_bytes = choice.trial_bytes;
    }
    /* Machine code goes through the branch transform, when the budget
     * holds the extra block the proof needs; otherwise it is declined. */
    if (sizes.bmp && !bmp_probe(block, n, &sizes)) {
        status = fail(error, ADAPT_ERROR_BAD_HEADER, 0, 0);
        goto done;
    }
    sizes.x86 = !sizes.split && !sizes.bmp && !text && x86_detect(block, n);
    if (sizes.x86 || sizes.bmp) {
        if (adapt_encode_memory_bound(sizes) > max_memory) {
            sizes.x86 = 0;
        } else {
            orig = malloc(ADAPT_BLOCK_BYTES);
            if (orig == NULL) {
                status = fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
                goto done;
            }
        }
    }
    /* The verifier's model must share the width just chosen. */
    if (v != NULL) {
        status = verifier_init(v, sizes, error);
        if (status != ADAPT_OK) {
            goto done;
        }
    }
    header[0] = 'A';
    header[1] = 'D';
    header[2] = 'P';
    header[3] = 'T';
    header[4] = encode_header_version(sizes);
    header[5] = (uint8_t)(sizes.table_log | sizes.class_code << 5 | (sizes.archive ? ADAPT_ARCHIVE_FLAG : 0));
    header[6] = (uint8_t)(sizes.match_log | sizes.set_code << 5);
    header[7] = (uint8_t)(sizes.window_log | (sizes.period != 0 ? ADAPT_PERIOD_FLAG : 0) |
                          (sizes.segmented ? ADAPT_SEGMENT_FLAG : 0) | (sizes.x86 ? ADAPT_X86_FLAG : 0));
    header_len = ADAPT_HEADER_BYTES;
    if (sizes.period != 0) {
        header[8] = (uint8_t)sizes.period;
        header[9] = (uint8_t)(sizes.period >> 8);
        header_len += ADAPT_PERIOD_BYTES;
    }
    if (adapt_version_lookup(header[4])->trailing == ADAPT_TRAILING_SIZING) {
        header[header_len] = (uint8_t)((sizes.compact ? ADAPT_SIZING_COMPACT : 0) | (sizes.lean ? ADAPT_SIZING_LEAN : 0) |
                                       (text ? ADAPT_SIZING_TEXT : 0) | (unsigned)sizes.table_frac << ADAPT_SIZING_FRAC_SHIFT |
                                       (sizes.low_start ? ADAPT_SIZING_LOW_START : 0) |
                                       (sizes.model2 ? ADAPT_SIZING_MODEL2 : 0));
        header_len += ADAPT_SIZING_BYTES;
    }
    if (header[4] == ADAPT_NORMAL_KEYS_VERSION) {
        header[header_len] = (uint8_t)(sizes.keys | (text ? ADAPT_POLICY_TEXT : 0));
        header_len += ADAPT_POLICY_BYTES;
    }
    if (sizes.bmp) {
        bmp_store32(header + header_len, sizes.bmp_offset);
        bmp_store32(header + header_len + 4, sizes.bmp_width);
        bmp_store32(header + header_len + 8, sizes.bmp_rows);
        header_len += ADAPT_BMP_BYTES;
    }
    output_bytes = header_len;
    {
        int rc = write(write_context, header, header_len);
        if (rc != 0) {
            status = fail(error, ADAPT_ERROR_IO, (uint64_t)(rc < 0 ? -(int64_t)rc : rc), 0);
            goto done;
        }
    }
    if (workers >= 2 && sizes.segmented) {
        status = encode_segments_parallel(read, read_context, write, write_context, sizes, segment_bytes, workers, verify,
                                          block, n, &segments, &crc_table, &crc, &input_bytes, &output_bytes, error);
        if (status != ADAPT_OK) {
            goto done;
        }
        n = 0;
        first = 0;
    }
    for (;;) {
        size_t framed_len;
        int rc;
        if (!first) {
            status = fill(read, read_context, block, ADAPT_BLOCK_BYTES, &n, error);
            if (status != ADAPT_OK) {
                goto done;
            }
        }
        first = 0;
        if (n == 0) {
            break;
        }
        if (sizes.segmented && segments.raw == segment_bytes) {
            /* The segment is full and input follows: a marker, a fresh model. */
            uint8_t marker = METHOD_SEGMENT;
            status = counter_close(&segments, error);
            if (status != ADAPT_OK) {
                goto done;
            }
            model_free(m);
            m = NULL;
            rc = write(write_context, &marker, 1);
            if (rc != 0) {
                status = fail(error, ADAPT_ERROR_IO, (uint64_t)(rc < 0 ? -(int64_t)rc : rc), 0);
                goto done;
            }
            output_bytes += 1;
            segments.coded += 1;
            if (v != NULL) {
                status = verifier_submit(v, block, 0, &marker, 1, error);
                if (status != ADAPT_OK) {
                    goto done;
                }
            }
        }
        input_bytes += n;
        crc = crc32_update(&crc_table, crc, block, n);
        if (sizes.x86 || sizes.bmp) {
            memcpy(orig, block, n);
        }
        if (m == NULL) {
            m = model_new(sizes);
            if (m == NULL) {
                status = fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
                goto done;
            }
        }
        framed_len = frame_block(m, sizes, block, n, input_bytes - n, scan, framed, framed_cap);
        rc = write(write_context, framed, framed_len);
        if (rc != 0) {
            status = fail(error, ADAPT_ERROR_IO, (uint64_t)(rc < 0 ? -(int64_t)rc : rc), 0);
            goto done;
        }
        output_bytes += framed_len;
        segments.raw += n;
        segments.coded += framed_len;
        if (v != NULL) {
            status = verifier_submit(v, (sizes.x86 || sizes.bmp) ? orig : block, n, framed, framed_len, error);
            if (status != ADAPT_OK) {
                goto done;
            }
        }
    }
    if (sizes.segmented) {
        size_t table_len;
        int rc;
        status = counter_close(&segments, error);
        if (status != ADAPT_OK) {
            goto done;
        }
        status = segment_table_bytes(&segments, &table, &table_len, error);
        if (status != ADAPT_OK) {
            goto done;
        }
        rc = write(write_context, table, table_len);
        if (rc != 0) {
            status = fail(error, ADAPT_ERROR_IO, (uint64_t)(rc < 0 ? -(int64_t)rc : rc), 0);
            goto done;
        }
        output_bytes += table_len;
        if (v != NULL) {
            status = verifier_submit(v, block, 0, table, table_len, error);
            if (status != ADAPT_OK) {
                goto done;
            }
        }
    }
    if (text) {
        if (!text_source_proven(text)) {
            status = fail(error, ADAPT_ERROR_VERIFICATION, 0, 0);
            goto done;
        }
        if (stats != NULL) {
            stats->text_bytes = input_bytes;
            stats->text_words = text->fwd.book.words;
        }
        input_bytes = text->bytes;
        crc = text->crc;
    } else if (stats != NULL) {
        stats->text_bytes = 0;
        stats->text_words = 0;
    }
    crc = ~crc;
    trailer[0] = METHOD_END;
    {
        int i;
        for (i = 0; i < 8; i++) {
            trailer[1 + i] = (uint8_t)(input_bytes >> (8 * i));
        }
        for (i = 0; i < 4; i++) {
            trailer[9 + i] = (uint8_t)(crc >> (8 * i));
        }
    }
    {
        int rc = write(write_context, trailer, ADAPT_TRAILER_BYTES);
        if (rc != 0) {
            status = fail(error, ADAPT_ERROR_IO, (uint64_t)(rc < 0 ? -(int64_t)rc : rc), 0);
            goto done;
        }
    }
    output_bytes += ADAPT_TRAILER_BYTES;
    if (v != NULL) {
        status = verifier_submit(v, block, 0, trailer, ADAPT_TRAILER_BYTES, error);
        if (status != ADAPT_OK) {
            goto done;
        }
        status = verifier_finish(v, error);
        if (status != ADAPT_OK) {
            goto done;
        }
    }
    if (stats != NULL) {
        stats->input_bytes = input_bytes;
        stats->output_bytes = output_bytes;
        stats->crc32 = crc;
        stats->segments = sizes.segmented ? (uint32_t)segments.count : 1;
        /* the workers that coded: never more than there were segments */
        stats->workers = workers >= 2 && sizes.segmented ? (uint32_t)(workers < segments.count ? workers : segments.count) : 1;
        stats->class_code = sizes.class_code;
        stats->set_code = sizes.set_code;
        stats->keys = sizes.keys;
        stats->lean = sizes.lean;
        stats->period = sizes.period;
        stats->trials = trials;
        stats->trial_bytes = trial_bytes;
    }
    status = fail(error, ADAPT_OK, 0, 0);
done:
    model_free(m);
    counter_free(&segments);
    text_source_free(text);
    free(table);
    free(scan);
    free(block);
    free(orig);
    free(framed);
    return status;
}

adapt_status adapt_encode_stream_segments(adapt_read_fn read, void *read_context, adapt_write_fn write,
                                          void *write_context, adapt_sizes sizes, uint64_t max_memory,
                                          uint64_t segment_bytes, adapt_stats *stats, adapt_error *error) {
    if (read == NULL || write == NULL) {
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    }
    return encode_blocks(read, read_context, write, write_context, sizes, max_memory, segment_bytes, NULL, 1, 0, stats, error);
}

adapt_status adapt_encode_stream_threads(adapt_read_fn read, void *read_context, adapt_write_fn write, void *write_context,
                                         adapt_sizes sizes, uint64_t max_memory, uint64_t segment_bytes, uint64_t threads,
                                         int verify, adapt_stats *stats, adapt_error *error) {
    uint64_t workers;
    if (read == NULL || write == NULL || threads == 0) {
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    }
    if (!sizes_valid(sizes)) {
        return fail(error, ADAPT_ERROR_BAD_HEADER, 0, 0);
    }
    workers = adapt_encode_workers(sizes, max_memory, segment_bytes, threads);
    if (workers >= 2) {
        return encode_blocks(read, read_context, write, write_context, sizes, max_memory, segment_bytes, NULL, workers,
                             verify, stats, error);
    }
    if (verify) {
        return adapt_encode_stream_verified_segments(read, read_context, write, write_context, sizes, max_memory,
                                                     segment_bytes, stats, error);
    }
    return adapt_encode_stream_segments(read, read_context, write, write_context, sizes, max_memory, segment_bytes, stats,
                                        error);
}

adapt_status adapt_encode_stream(adapt_read_fn read, void *read_context, adapt_write_fn write, void *write_context,
                                 adapt_sizes sizes, uint64_t max_memory, adapt_stats *stats, adapt_error *error) {
    return adapt_encode_stream_segments(read, read_context, write, write_context, sizes, max_memory, ADAPT_SEGMENT_BYTES,
                                        stats, error);
}

adapt_status adapt_encode_stream_verified_segments(adapt_read_fn read, void *read_context, adapt_write_fn write,
                                                   void *write_context, adapt_sizes sizes, uint64_t max_memory,
                                                   uint64_t segment_bytes, adapt_stats *stats, adapt_error *error) {
    verifier v;
    adapt_status status;
    if (read == NULL || write == NULL) {
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    }
    if (!sizes_valid(sizes)) {
        return fail(error, ADAPT_ERROR_BAD_HEADER, 0, 0);
    }
    status = check_memory(adapt_verified_memory_bound(sizes), max_memory, error);
    if (status != ADAPT_OK) {
        return status;
    }
    verifier_clear(&v);
    status = encode_blocks(read, read_context, write, write_context, sizes, max_memory, segment_bytes, &v, 1, 0, stats, error);
    verifier_free(&v);
    return status;
}

adapt_status adapt_encode_stream_verified(adapt_read_fn read, void *read_context, adapt_write_fn write,
                                          void *write_context, adapt_sizes sizes, uint64_t max_memory,
                                          adapt_stats *stats, adapt_error *error) {
    return adapt_encode_stream_verified_segments(read, read_context, write, write_context, sizes, max_memory,
                                                 ADAPT_SEGMENT_BYTES, stats, error);
}

/* ------------------------------------------------------------------------
 * The proof after the fact, with one model
 * --------------------------------------------------------------------- */

typedef struct compare_sink {
    adapt_read_fn source;
    void *source_context;
    uint8_t *expected;
    int mismatch;
    adapt_error read_error;
} compare_sink;

/* The decoder's writer: each recovered block is read from the source and
 * compared. A difference, or a source that ends early, is a mismatch; a
 * failing source read is kept as the cause. */
static int compare_write(void *context, const uint8_t *decoded, size_t len) {
    compare_sink *c = context;
    size_t got = 0;
    if (fill(c->source, c->source_context, c->expected, len, &got, &c->read_error) != ADAPT_OK) {
        return 2;
    }
    if (got != len || memcmp(c->expected, decoded, len) != 0) {
        c->mismatch = 1;
        return 1;
    }
    return 0;
}

adapt_status adapt_verify_stream(adapt_read_fn source, void *source_context, adapt_read_fn encoded,
                                 void *encoded_context, uint64_t max_memory, adapt_stats *stats, adapt_error *error) {
    compare_sink c;
    adapt_limits limits;
    adapt_error cause;
    adapt_stats local;
    adapt_status status;
    size_t got = 0;
    if (source == NULL || encoded == NULL) {
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    }
    c.source = source;
    c.source_context = source_context;
    c.expected = malloc(ADAPT_BLOCK_BYTES);
    c.mismatch = 0;
    fail(&c.read_error, ADAPT_OK, 0, 0);
    if (c.expected == NULL) {
        return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
    }
    limits.max_output = UINT64_MAX;
    limits.max_memory = max_memory;
    status = adapt_decode_stream(encoded, encoded_context, compare_write, &c, limits, &local, &cause);
    if (status == ADAPT_OK) {
        /* The source must end where the container says it does. */
        if (fill(source, source_context, c.expected, 1, &got, &cause) != ADAPT_OK) {
            status = fail_verification(error, &cause);
        } else if (got != 0) {
            status = fail_verification(error, NULL);
        } else {
            if (stats != NULL) {
                *stats = local;
            }
            status = fail(error, ADAPT_OK, 0, 0);
        }
    } else if (c.mismatch) {
        status = fail_verification(error, NULL);
    } else if (c.read_error.status != ADAPT_OK) {
        status = fail_verification(error, &c.read_error);
    } else {
        status = fail_verification(error, &cause);
    }
    free(c.expected);
    return status;
}

/* ------------------------------------------------------------------------
 * In memory
 * --------------------------------------------------------------------- */

typedef struct memory_source {
    const uint8_t *src;
    size_t len;
    size_t pos;
} memory_source;

static int memory_source_read(void *context, uint8_t *buf, size_t len, size_t *got) {
    memory_source *r = context;
    size_t n = r->len - r->pos < len ? r->len - r->pos : len;
    /* An empty source may be NULL, which may not be offset or handed to
     * memcpy even for zero bytes. */
    if (n != 0) {
        memcpy(buf, r->src + r->pos, n);
    }
    r->pos += n;
    *got = n;
    return 0;
}

typedef struct growing_sink {
    uint8_t *out;
    size_t len;
    size_t cap;
} growing_sink;

static int growing_write(void *context, const uint8_t *buf, size_t len) {
    growing_sink *s = context;
    if (len > s->cap - s->len) {
        size_t cap = s->cap;
        uint8_t *grown;
        while (cap - s->len < len) {
            if (cap > ((size_t)-1) / 2) {
                return 1;
            }
            cap = cap == 0 ? 64 : cap * 2;
        }
        grown = realloc(s->out, cap);
        if (grown == NULL) {
            return 1;
        }
        s->out = grown;
        s->cap = cap;
    }
    memcpy(s->out + s->len, buf, len);
    s->len += len;
    return 0;
}

static adapt_status encode_in_memory(const uint8_t *data, size_t data_len, adapt_limits limits, int verified, uint8_t **out,
                                     size_t *out_len, adapt_error *error) {
    adapt_sizes sizes;
    adapt_status status;
    memory_source reader;
    growing_sink sink;
    adapt_sizes floor = {.table_log = TABLE_LOG_MIN, .match_log = MATCH_LOG_MIN, .window_log = WINDOW_LOG_MIN};
    uint64_t budget, minimum = adapt_encode_memory_bound(floor);
    if ((data == NULL && data_len != 0) || out == NULL || out_len == NULL) {
        return fail(error, ADAPT_ERROR_INVALID_ARGUMENT, 0, 0);
    }
    *out = NULL;
    *out_len = 0;
    /* Reserve the matching decoder's result when it fits. A larger buffer
     * uses the smallest model and needs a larger decode limit or a sink. */
    budget = limits.max_memory > data_len ? limits.max_memory - data_len : 0;
    if (budget < minimum) {
        budget = minimum;
    }
    if (budget > limits.max_memory) {
        budget = limits.max_memory;
    }
    status = adapt_sizes_for_input(1, data_len, budget, &sizes, error);
    if (status != ADAPT_OK) {
        return status;
    }
    reader.src = data;
    reader.len = data_len;
    reader.pos = 0;
    sink.cap = data_len / 2 + ADAPT_HEADER_BYTES + ADAPT_TRAILER_BYTES;
    sink.len = 0;
    sink.out = malloc(sink.cap);
    if (sink.out == NULL) {
        return fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
    }
    if (verified && adapt_verified_memory_bound(sizes) <= limits.max_memory) {
        status = adapt_encode_stream_verified(memory_source_read, &reader, growing_write, &sink, sizes, limits.max_memory,
                                              NULL, error);
    } else {
        status = adapt_encode_stream(memory_source_read, &reader, growing_write, &sink, sizes, limits.max_memory, NULL,
                                     error);
        if (status == ADAPT_OK && verified) {
            /* The budget holds one model at a time: the same proof, after
             * the fact, with the encoder's memory released. */
            memory_source source, encoded;
            source.src = data;
            source.len = data_len;
            source.pos = 0;
            encoded.src = sink.out;
            encoded.len = sink.len;
            encoded.pos = 0;
            status = adapt_verify_stream(memory_source_read, &source, memory_source_read, &encoded, limits.max_memory,
                                         NULL, error);
        }
    }
    if (status == ADAPT_ERROR_IO) {
        /* The only writer here is the growing buffer: its failure is an
         * allocation's. */
        status = fail(error, ADAPT_ERROR_ALLOCATION, 0, 0);
    }
    if (status != ADAPT_OK) {
        free(sink.out);
        return status;
    }
    *out = sink.out;
    *out_len = sink.len;
    return ADAPT_OK;
}

adapt_status adapt_encode(const uint8_t *data, size_t data_len, adapt_limits limits, uint8_t **out, size_t *out_len,
                          adapt_error *error) {
    return encode_in_memory(data, data_len, limits, 0, out, out_len, error);
}

adapt_status adapt_encode_verified(const uint8_t *data, size_t data_len, adapt_limits limits, uint8_t **out,
                                   size_t *out_len, adapt_error *error) {
    return encode_in_memory(data, data_len, limits, 1, out, out_len, error);
}
