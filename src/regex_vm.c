#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "regex_vm.h"
#include "error.h"
#include "fiskta.h"
#include "search_literal.h"
#include "util.h"
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define RE_INITIAL_CHUNK ((size_t)64 * 1024)

/********************
 * REGEX NFA ENGINE *
 ********************/

typedef struct {
    ReThread* v;
    int n, cap;
} ReList;

static inline int cls_has(const ReClass* c, unsigned char ch)
{
    return (c->bits[ch >> 3] >> (ch & 7)) & 1;
}

static inline int bitmap_has(const unsigned char bits[32], unsigned char ch)
{
    return (bits[ch >> 3] >> (ch & 7)) & 1;
}

static const unsigned char* scan_two_bytes(const unsigned char* p, const unsigned char* end,
    unsigned char b0, unsigned char b1)
{
    u64 m0 = (u64)b0 * 0x0101010101010101ULL;
    u64 m1 = (u64)b1 * 0x0101010101010101ULL;
    while (end - p >= 8) {
        u64 w;
        memcpy(&w, p, 8);
        u64 x0 = w ^ m0;
        u64 x1 = w ^ m1;
        u64 h0 = (x0 - 0x0101010101010101ULL) & ~x0;
        u64 h1 = (x1 - 0x0101010101010101ULL) & ~x1;
        if (((h0 | h1) & 0x8080808080808080ULL) != 0) {
            break;
        }
        p += 8;
    }
    while (p < end) {
        if (*p == b0 || *p == b1) {
            return p;
        }
        p++;
    }
    return NULL;
}

static const unsigned char* scan_three_bytes(const unsigned char* p, const unsigned char* end,
    unsigned char b0, unsigned char b1, unsigned char b2)
{
    u64 m0 = (u64)b0 * 0x0101010101010101ULL;
    u64 m1 = (u64)b1 * 0x0101010101010101ULL;
    u64 m2 = (u64)b2 * 0x0101010101010101ULL;
    while (end - p >= 8) {
        u64 w;
        memcpy(&w, p, 8);
        u64 x0 = w ^ m0;
        u64 x1 = w ^ m1;
        u64 x2 = w ^ m2;
        u64 h0 = (x0 - 0x0101010101010101ULL) & ~x0;
        u64 h1 = (x1 - 0x0101010101010101ULL) & ~x1;
        u64 h2 = (x2 - 0x0101010101010101ULL) & ~x2;
        if (((h0 | h1 | h2) & 0x8080808080808080ULL) != 0) {
            break;
        }
        p += 8;
    }
    while (p < end) {
        if (*p == b0 || *p == b1 || *p == b2) {
            return p;
        }
        p++;
    }
    return NULL;
}

static void rlist_init(ReList* l, ReThread* buf, int cap)
{
    l->v = buf;
    l->n = 0;
    l->cap = cap;
}
static inline void rlist_clear(ReList* l) { l->n = 0; }
static inline void seen_clear_bytes(unsigned char* seen, size_t bytes) { memset(seen, 0, bytes); }

static int match_candidate_beats(enum Dir dir, i64 cand_ms, i64 cand_me, u64 cand_priority,
    i64 best_ms, i64 best_me, u64 best_priority)
{
    if (best_ms < 0) {
        return 1;
    }
    if (cand_ms != best_ms) {
        return (dir == DIR_FWD) ? (cand_ms < best_ms) : (cand_ms > best_ms);
    }
    if (cand_priority != best_priority) {
        return cand_priority < best_priority;
    }
    return cand_me > best_me;
}

static void prune_threads_for_best(ReList* l, i64 best_ms, u64 best_priority, unsigned char has_lazy)
{
    int write_idx = 0;

    for (int i = 0; i < l->n; i++) {
        if (l->v[i].start > best_ms) {
            continue;
        }
        if (has_lazy && l->v[i].start == best_ms && l->v[i].priority > best_priority) {
            continue;
        }
        if (write_idx != i) {
            l->v[write_idx] = l->v[i];
        }
        write_idx++;
    }

    l->n = write_idx;
}

static void prune_threads_for_best_fast(ReList* l, i64 best_ms)
{
    int write_idx = 0;

    for (int i = 0; i < l->n; i++) {
        if (l->v[i].start > best_ms) {
            continue;
        }
        if (write_idx != i) {
            l->v[write_idx].pc = l->v[i].pc;
            l->v[write_idx].start = l->v[i].start;
        }
        write_idx++;
    }

    l->n = write_idx;
}

// Number of 32-bit signature slots per pc in the seen table.
// 8 slots (32 bytes per pc) for robustness with nested quantifiers.
#ifndef RE_SEEN_SLOTS
#define RE_SEEN_SLOTS 8
#endif

#define RE_SEEN_STRIDE ((size_t)RE_SEEN_SLOTS * sizeof(u32))
#define RE_SEEN_SLOTS_64 (RE_SEEN_SLOTS / 2)

// Exact dominance record for counter-free lazy patterns (24 bytes <= 32-byte stride).
typedef struct {
    i64 start;
    u64 prio;
    u32 gen;
} ReLazySeen;

// Exact dominance dedup for counter-free lazy patterns:
// At a given (pc, pos), an earlier start strictly dominates a later start, and
// for equal starts a lower-or-equal lazy priority strictly dominates a higher one.
static inline int re_lazy_seen_hit_or_set(unsigned char* seen, int pc, u32 gen, i64 start, u64 prio)
{
    unsigned char* slot = seen + ((size_t)pc * RE_SEEN_STRIDE);
    ReLazySeen cur;
    memcpy(&cur, slot, sizeof(cur));
    if (cur.gen == gen) {
        if (start > cur.start) {
            return 1;
        }
        if (start == cur.start && prio >= cur.prio) {
            return 1;
        }
    }
    cur.start = start;
    cur.prio = prio;
    cur.gen = gen;
    memcpy(slot, &cur, sizeof(cur));
    return 0;
}

// 64-bit signature over counter state (and optional lazy priority). Guarantees non-zero.
// - When !has_lazy and <= 4 counters all fit in 15 bits (0..32767), packs counters
//   EXACTLY with bit 63 set (zero hash collisions).
// - Otherwise computes a 64-bit FNV-1a + splitmix64 hash with bit 63 cleared
//   (disjoint from exact-packed tags).
static inline u64 re_state_sig64(const int* cnt, int n, u64 priority, unsigned char has_lazy)
{
    int active_n = 0;
    for (int i = n - 1; i >= 0; i--) {
        if (cnt[i] != 0) {
            active_n = i + 1;
            break;
        }
    }

    if (!has_lazy && active_n <= 4) {
        bool fits = true;
        for (int i = 0; i < active_n; i++) {
            if (cnt[i] < 0 || cnt[i] > 32767) {
                fits = false;
                break;
            }
        }
        if (fits) {
            u64 packed = (1ULL << 63);
            for (int i = 0; i < active_n; i++) {
                packed |= ((u64)(u32)cnt[i]) << (i * 15);
            }
            return packed;
        }
    }

    // 64-bit FNV-1a + splitmix64 finalizer
    u64 h = 14695981039346656037ULL;
    for (int i = 0; i < active_n; i++) {
        h ^= (u64)(u32)cnt[i];
        h *= 1099511628211ULL;
    }
    if (has_lazy) {
        h ^= priority;
        h *= 1099511628211ULL;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    h &= ~(1ULL << 63); // disjoint from exact-packed tags
    if (h == 0) {
        h = 1; // reserve 0 for empty slot
    }
    return h;
}

// Probe up to RE_SEEN_SLOTS_64 64-bit entries for this pc (alignment-safe via memcpy).
static inline int re_seen_hit_or_set64(unsigned char* seen, int pc, u64 sig)
{
    unsigned char* base = seen + ((size_t)pc * RE_SEEN_STRIDE);
    const int nslots = RE_SEEN_SLOTS_64 > 0 ? RE_SEEN_SLOTS_64 : 1;

    for (int i = 0; i < nslots; i++) {
        u64 v;
        memcpy(&v, base + ((size_t)i * sizeof(u64)), sizeof(v));
        if (v == sig) {
            return 1; // already visited
        }
        if (v == 0) {
            memcpy(base + ((size_t)i * sizeof(u64)), &sig, sizeof(sig));
            return 0; // new
        }
    }

    int idx = (int)(sig % (u64)nslots);
    memcpy(base + ((size_t)idx * sizeof(u64)), &sig, sizeof(sig));
    return 0;
}

// Maximum recursion depth to prevent stack overflow with pathological patterns
#define MAX_EPSILON_RECURSION_DEPTH 500

// Fast epsilon-closure push for patterns without bounded counters or lazy quantifiers.
// Uses a generation-stamped 1-slot-per-PC seen table (no hashing, no counter copies,
// no per-byte memset).
static enum FisktaErr add_thread_fast(const FisktaReProg* p, ReList* l, int pc, i64 start,
    i64 pos, u32* seen, u32 gen,
    i64* best_ms, i64* best_me,
    int at_bol, int at_eol, int depth,
    u64* work_count, u64 work_budget)
{
    if (++(*work_count) > work_budget) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: work budget exceeded (pattern too complex or adversarial)");
        return FISKTA_E_CAPACITY;
    }

    if (depth > MAX_EPSILON_RECURSION_DEPTH) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: recursion depth exceeded (pattern too deeply nested)");
        return FISKTA_E_CAPACITY;
    }

    while (1) {
        if (pc < 0 || pc >= p->nins) {
            return FISKTA_E_OK;
        }
        if (*best_ms >= 0 && start > *best_ms) {
            return FISKTA_E_OK;
        }
        if (seen[pc] == gen) {
            return FISKTA_E_OK;
        }
        seen[pc] = gen;

        const ReInst* i = &p->ins[pc];
        switch (i->op) {
        case RI_SPLIT: {
            enum FisktaErr err = add_thread_fast(p, l, i->x, start, pos, seen, gen,
                best_ms, best_me, at_bol, at_eol, depth + 1, work_count, work_budget);
            if (err != FISKTA_E_OK) {
                return err;
            }
            pc = i->y;
            continue;
        }
        case RI_JMP:
            pc = i->x;
            continue;
        case RI_BOL:
            if (at_bol) {
                pc++;
                continue;
            }
            return FISKTA_E_OK;
        case RI_EOL:
            if (at_eol) {
                pc++;
                continue;
            }
            return FISKTA_E_OK;
        case RI_MATCH:
            if (*best_ms < 0 || start < *best_ms || (start == *best_ms && pos > *best_me)) {
                *best_ms = start;
                *best_me = pos;
            }
            return FISKTA_E_OK;
        case RI_CHAR:
        case RI_ANY:
        case RI_CLASS:
            if (l->n >= l->cap) {
                error_set(FISKTA_E_CAPACITY, -1,
                    "regex: exceeded internal NFA thread limit (%d threads)", l->cap);
                return FISKTA_E_CAPACITY;
            }
            l->v[l->n].pc = pc;
            l->v[l->n].start = start;
            l->n++;
            return FISKTA_E_OK;
        default:
            return FISKTA_E_OK;
        }
    }
}

// Ordered epsilon-closure push. Updates best match directly when RI_MATCH is reached.
// Only consuming instructions (RI_CHAR/RI_ANY/RI_CLASS) are pushed onto l.
static enum FisktaErr add_thread_ordered(const FisktaReProg* p, ReList* l, int pc, i64 start,
    i64 pos, unsigned char* seen, u32 lazy_gen,
    i64* best_ms, i64* best_me, u64* best_priority,
    int at_bol, int at_eol, const int* counters, u64 priority, int depth,
    u64* work_count, u64 work_budget)
{
    // Guard against work budget exhaustion (step-count explosion from nested quantifiers)
    if (++(*work_count) > work_budget) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: work budget exceeded (pattern too complex or adversarial)");
        return FISKTA_E_CAPACITY;
    }

    // Guard against stack overflow from pathological patterns like ((x*){0}){999,}
    if (depth > MAX_EPSILON_RECURSION_DEPTH) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: recursion depth exceeded (pattern too deeply nested)");
        return FISKTA_E_CAPACITY;
    }

    // Local counter state for this thread
    int local_counters[MAX_RE_COUNTERS];
    int counter_count = p->counter_count;
    if (counter_count > 0) {
        memcpy(local_counters, counters, (size_t)counter_count * sizeof(int));
    }

    while (1) {
        if (pc < 0 || pc >= p->nins) {
            return FISKTA_E_OK;
        }
        // Prune threads that can no longer beat the best match found so far
        if (*best_ms >= 0) {
            if (start > *best_ms) {
                return FISKTA_E_OK;
            }
            if (p->has_lazy && start == *best_ms && priority > *best_priority) {
                return FISKTA_E_OK;
            }
        }
        // Exact dominance dedup for counter-free lazy patterns; exact/64-bit dedup for counters.
        if (lazy_gen != 0) {
            if (re_lazy_seen_hit_or_set(seen, pc, lazy_gen, start, priority)) {
                return FISKTA_E_OK;
            }
        } else {
            u64 sig = re_state_sig64(local_counters, counter_count, priority, p->has_lazy);
            if (re_seen_hit_or_set64(seen, pc, sig)) {
                return FISKTA_E_OK; // Already visited this (pc, state) combination
            }
        }

        ReInst* i = &p->ins[pc];
        switch (i->op) {
        case RI_SPLIT: {
            // Snapshot counter state so both branches see the same starting values
            int saved_counters[MAX_RE_COUNTERS];
            if (counter_count > 0) {
                memcpy(saved_counters, local_counters, (size_t)counter_count * sizeof(int));
            }

            // Lazy-only penalty scheme:
            // - Extract flags: bit0=repeat, bit1=lazy
            // - Only apply +1 penalty to y-branch when BOTH repeat AND lazy are set
            // - Greedy quantifiers and alternation get no penalty (priorities tie, longer match wins)
            int repeat = (i->ch & 0x01) != 0;
            int lazy = (i->ch & 0x02) != 0;

            u64 prio_x, prio_y;
            if (repeat && lazy) {
                // Lazy quantifier SPLIT: x=exit (preferred), y=loop (penalized)
                prio_x = priority; // X-branch: no penalty (lazy exit)
                prio_y = priority + 1; // Y-branch: +1 penalty (lazy loop)
            } else {
                // Greedy quantifier or alternation: no penalty
                prio_x = priority;
                prio_y = priority;
            }

            // Explore X-branch first (always preferred by compiler's x/y assignment)
            enum FisktaErr err = add_thread_ordered(p, l, i->x, start, pos, seen, lazy_gen,
                best_ms, best_me, best_priority,
                at_bol, at_eol, local_counters, prio_x, depth + 1, work_count, work_budget);
            if (err != FISKTA_E_OK) {
                return err;
            }

            // Restore counters before exploring the alternate branch
            if (counter_count > 0) {
                memcpy(local_counters, saved_counters, (size_t)counter_count * sizeof(int));
            }

            // Continue with Y-branch
            priority = prio_y;
            pc = i->y;
            continue;
        }
        case RI_JMP:
            pc = i->x;
            continue;
        case RI_COUNTER_RESET:
            // Reset counter to 0 and continue
            if (i->x >= 0 && i->x < MAX_RE_COUNTERS) {
                local_counters[i->x] = 0;
            }
            pc++;
            continue;
        case RI_COUNTER_INC:
            // Increment counter and continue to next instruction
            if (i->x >= 0 && i->x < MAX_RE_COUNTERS) {
                local_counters[i->x]++;
            }
            pc++;
            continue;
        case RI_COUNTER_CHECK:
            // If counter[x] >= y, fail this thread; else continue
            if (i->x >= 0 && i->x < MAX_RE_COUNTERS) {
                if (local_counters[i->x] >= i->y) {
                    // Counter limit reached, fail this thread
                    return FISKTA_E_OK;
                }
            }
            pc++;
            continue;
        case RI_COUNTER_CHECK_MIN:
            // If counter[x] < y, fail this thread; else continue
            if (i->x >= 0 && i->x < MAX_RE_COUNTERS) {
                if (local_counters[i->x] < i->y) {
                    // Minimum not met, fail this thread
                    return FISKTA_E_OK;
                }
            }
            pc++;
            continue;
        case RI_BOL:
            if (at_bol) {
                pc++;
                continue;
            }
            return FISKTA_E_OK;
        case RI_EOL:
            if (at_eol) {
                pc++;
                continue;
            }
            return FISKTA_E_OK;
        case RI_MATCH:
            if (match_candidate_beats(DIR_FWD, start, pos, priority, *best_ms, *best_me, *best_priority)) {
                *best_ms = start;
                *best_me = pos;
                *best_priority = priority;
            }
            return FISKTA_E_OK;
        case RI_CHAR:
        case RI_ANY:
        case RI_CLASS:
            // consuming; add once
            if (l->n >= l->cap) {
                error_set(FISKTA_E_CAPACITY, -1,
                    "regex: exceeded internal NFA thread limit (%d threads)", l->cap);
                return FISKTA_E_CAPACITY; // Thread list is full
            }
            l->v[l->n].pc = pc;
            l->v[l->n].start = start;
            if (counter_count > 0) {
                memcpy(l->v[l->n].counters, local_counters, (size_t)counter_count * sizeof(int));
            }
            l->v[l->n].priority = priority;
            l->n++;
            return FISKTA_E_OK;
        default:
            return FISKTA_E_OK;
        }
    }
}

static inline u32 next_seen_gen(u32* gen_counter, unsigned char* seen_a, unsigned char* seen_b, size_t clear_bytes)
{
    u32 g = ++(*gen_counter);
    if (g == 0) {
        memset(seen_a, 0, clear_bytes);
        memset(seen_b, 0, clear_bytes);
        *gen_counter = 1;
        return 1;
    }
    return g;
}

static enum FisktaErr load_prev_byte(File* io, i64 pos, const unsigned char* block_ptr,
    i64 block_lo, i64 block_hi, unsigned char* prev_c, int* have_prev)
{
    if (pos <= 0) {
        *prev_c = 0;
        *have_prev = 0;
        return FISKTA_E_OK;
    }
    if (block_ptr && pos - 1 >= block_lo && pos - 1 < block_hi) {
        *prev_c = block_ptr[pos - 1 - block_lo];
        *have_prev = 1;
        return FISKTA_E_OK;
    }
    unsigned char b = 0;
    size_t got = 0;
    enum FisktaErr err = io_read_at(io, pos - 1, &b, 1, &got);
    if (err != FISKTA_E_OK) {
        return err;
    }
    if (got == 1) {
        *prev_c = b;
        *have_prev = 1;
    } else {
        *prev_c = 0;
        *have_prev = 0;
    }
    return FISKTA_E_OK;
}

static enum FisktaErr validate_regex_args(const FisktaReProg* re, const RegexScratch* scratch)
{
    if (!re || re->nins <= 0) {
        return FISKTA_E_PARSE;
    }
    if (!scratch || scratch->cap <= 0 || !scratch->curr || !scratch->next
        || !scratch->seen_curr || !scratch->seen_next) {
        return FISKTA_E_OOM;
    }
    const size_t need_seen = (size_t)re->nins * RE_SEEN_SLOTS * sizeof(u32);
    if (need_seen > scratch->seen_bytes) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: seen buffer too small (need %zu bytes, have %zu); increase re_ins_estimate",
            need_seen, scratch->seen_bytes);
        return FISKTA_E_CAPACITY;
    }
    return FISKTA_E_OK;
}

static enum FisktaErr regex_search_window_forward_from(File* io, RegexScratch* scratch,
    i64 search_lo, i64 anchor_lo, i64 win_hi,
    const FisktaReProg* re, u64* work_count, i64* ms, i64* me)
{
    enum FisktaErr val_err = validate_regex_args(re, scratch);
    if (val_err != FISKTA_E_OK) {
        return val_err;
    }
    if (anchor_lo < 0) {
        anchor_lo = 0;
    }
    if (win_hi > io->size) {
        win_hi = io->size;
    }
    if (search_lo < anchor_lo) {
        search_lo = anchor_lo;
    }
    if (search_lo >= win_hi) {
        return FISKTA_E_NO_MATCH;
    }

    // Multiline pattern with a mandatory inner literal: reject window immediately
    // if the literal never occurs in [search_lo, win_hi).
    if (re->req_lit_len > 0 && !re->req_lit_is_prefix && !re->no_newline) {
        i64 dummy_s = 0;
        i64 dummy_e = 0;
        enum FisktaErr lit_err = literal_search_window(io, search_lo, win_hi,
            re->req_lit, re->req_lit_len, DIR_FWD, &dummy_s, &dummy_e);
        if (lit_err != FISKTA_E_OK) {
            return lit_err;
        }
    }

    const int nins = re->nins;
    const size_t need_seen = (size_t)nins * RE_SEEN_STRIDE;
    const bool fast_mode = (re->counter_count == 0 && !re->has_lazy);
    const bool lazy_exact_mode = (re->counter_count == 0 && re->has_lazy && sizeof(ReLazySeen) <= RE_SEEN_STRIDE);
    const size_t gen_clear_bytes = fast_mode ? ((size_t)nins * sizeof(u32)) : need_seen;

    ReList curr;
    ReList next;
    rlist_init(&curr, scratch->curr, scratch->cap);
    rlist_init(&next, scratch->next, scratch->cap);

    unsigned char* seen_curr = scratch->seen_curr;
    unsigned char* seen_next = scratch->seen_next;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-align"
    u32* seen_curr_u32 = (u32*)seen_curr;
    u32* seen_next_u32 = (u32*)seen_next;
#pragma GCC diagnostic pop

    u32 gen_counter = 1;
    u32 gen_curr = 1;
    bool seen_curr_dirty = false;

    if (fast_mode) {
        memset(seen_curr_u32, 0, gen_clear_bytes);
        memset(seen_next_u32, 0, gen_clear_bytes);
    } else {
        seen_clear_bytes(seen_curr, need_seen);
        seen_clear_bytes(seen_next, need_seen);
    }

    i64 best_ms = -1;
    i64 best_me = -1;
    u64 best_priority = UINT64_MAX;
    u64 work_budget = scratch->work_budget;

    const unsigned char* block_ptr = NULL;
    i64 block_lo = search_lo;
    i64 block_hi = search_lo;
    size_t chunk_size = RE_INITIAL_CHUNK;
    unsigned char tail1 = 0;
    unsigned char tail2 = 0;
    int tails = 0;

    unsigned char prev_c = 0;
    int have_prev = 0;
    enum FisktaErr prev_err = load_prev_byte(io, search_lo, NULL, 0, 0, &prev_c, &have_prev);
    if (prev_err != FISKTA_E_OK) {
        return prev_err;
    }

    const int zero_counters[MAX_RE_COUNTERS] = { 0 };

    // Prefilter state for single-line inner literal skipping
    const bool use_prefix_lit = (re->req_lit_len > 0 && re->req_lit_is_prefix);
    const bool use_inner_line_lit = (re->req_lit_len > 0 && !re->req_lit_is_prefix && re->no_newline);
    i64 next_lit_pos = -1;

    i64 pos = search_lo;
    while (pos < win_hi) {
        // Fast prefiltering whenever no NFA threads are active and no match is found yet.
        if (curr.n == 0 && best_ms < 0) {
            if (use_prefix_lit) {
                i64 hit_s = 0;
                i64 hit_e = 0;
                enum FisktaErr lit_err = literal_search_window(io, pos, win_hi,
                    re->req_lit, re->req_lit_len, DIR_FWD, &hit_s, &hit_e);
                if (lit_err != FISKTA_E_OK) {
                    return lit_err;
                }
                if (io->mode == FILE_MODE_DISK) {
                    block_ptr = NULL;
                    block_lo = block_hi = hit_s;
                }
                pos = hit_s;
                prev_err = load_prev_byte(io, pos, block_ptr, block_lo, block_hi, &prev_c, &have_prev);
                if (prev_err != FISKTA_E_OK) {
                    return prev_err;
                }
                if (re->anchored_bol && !(pos == anchor_lo || (have_prev && prev_c == '\n'))) {
                    pos = hit_s + 1;
                    continue;
                }
            } else if (use_inner_line_lit && pos > next_lit_pos) {
                i64 hit_s = 0;
                i64 hit_e = 0;
                enum FisktaErr lit_err = literal_search_window(io, pos, win_hi,
                    re->req_lit, re->req_lit_len, DIR_FWD, &hit_s, &hit_e);
                if (lit_err != FISKTA_E_OK) {
                    return lit_err;
                }
                next_lit_pos = hit_s;
                i64 line_lo = pos;
                if (hit_s > pos) {
                    FisktaView line_view = { .lo = pos, .hi = hit_s, .active = true };
                    enum FisktaErr ln_err = io_unit_start(io, &line_view, hit_s, FISKTA_UNIT_LINES, &line_lo);
                    if (ln_err != FISKTA_E_OK) {
                        return ln_err;
                    }
                }
                if (io->mode == FILE_MODE_DISK) {
                    block_ptr = NULL;
                    block_lo = block_hi = line_lo;
                }
                pos = line_lo;
                prev_err = load_prev_byte(io, pos, block_ptr, block_lo, block_hi, &prev_c, &have_prev);
                if (prev_err != FISKTA_E_OK) {
                    return prev_err;
                }
            }
        }

        // Refill block view if needed
        if (!block_ptr || pos < block_lo || pos >= block_hi) {
            i64 rem = win_hi - pos;
            size_t want = (io->mode == FILE_MODE_MEMORY)
                ? (size_t)rem
                : (rem < (i64)chunk_size ? (size_t)rem : chunk_size);
            size_t n = 0;
            enum FisktaErr read_err = io_view_at(io, pos, 1, want, &block_ptr, &n);
            if (read_err != FISKTA_E_OK) {
                return read_err;
            }
            block_lo = pos;
            block_hi = pos + (i64)n;
            if (pos >= block_hi) {
                break;
            }
            if (io->mode == FILE_MODE_DISK && chunk_size < io->buf_cap) {
                chunk_size = chunk_size <= io->buf_cap / 4 ? chunk_size * 4 : io->buf_cap;
            }

            // Prefetch up to two "tail" bytes beyond the block for cheap lookahead
            tail1 = tail2 = 0;
            tails = 0;
            if (block_hi < win_hi) {
                unsigned char t[2];
                size_t bytes_to_read = (win_hi - block_hi) >= 2 ? 2 : (size_t)(win_hi - block_hi);
                size_t m = 0;
                enum FisktaErr tail_err = io_read_at(io, block_hi, t, bytes_to_read, &m);
                if (tail_err != FISKTA_E_OK) {
                    return tail_err;
                }
                if (m >= 1) {
                    tail1 = t[0];
                    tails = 1;
                }
                if (m >= 2) {
                    tail2 = t[1];
                    tails = 2;
                }
            }
        }

        // In-block anchor / start-byte prefiltering when no NFA threads are active
        if (curr.n == 0 && best_ms < 0) {
            if (re->anchored_bol && !(pos == anchor_lo || (have_prev && prev_c == '\n'))) {
                const unsigned char* p = block_ptr + (pos - block_lo);
                size_t avail = (size_t)(block_hi - pos);
                const unsigned char* nl = memchr(p, '\n', avail);
                if (!nl) {
                    prev_c = p[avail - 1];
                    have_prev = 1;
                    pos = block_hi;
                    continue;
                }
                prev_c = '\n';
                have_prev = 1;
                pos = block_lo + (i64)(nl - block_ptr) + 1;
                if (pos >= block_hi) {
                    continue;
                }
            }
            if (re->has_start_set && !use_prefix_lit) {
                const unsigned char* p = block_ptr + (pos - block_lo);
                const unsigned char* end = block_ptr + (block_hi - block_lo);
                const unsigned char* hit = NULL;
                if (re->start_byte_count == 1) {
                    hit = memchr(p, re->start_byte_list[0], (size_t)(end - p));
                } else if (re->start_byte_count == 2) {
                    hit = scan_two_bytes(p, end, re->start_byte_list[0], re->start_byte_list[1]);
                } else if (re->start_byte_count == 3) {
                    hit = scan_three_bytes(p, end, re->start_byte_list[0], re->start_byte_list[1], re->start_byte_list[2]);
                } else {
                    const unsigned char* sb = re->start_bytes;
                    const unsigned char* q = p;
                    while (q < end && !bitmap_has(sb, *q)) {
                        q++;
                    }
                    hit = (q < end) ? q : NULL;
                }
                if (!hit) {
                    prev_c = end[-1];
                    have_prev = 1;
                    pos = block_hi;
                    continue;
                }
                if (hit > p) {
                    prev_c = hit[-1];
                    have_prev = 1;
                    pos = block_lo + (i64)(hit - block_ptr);
                    if (re->anchored_bol && !(pos == anchor_lo || prev_c == '\n')) {
                        prev_c = *hit;
                        pos++;
                        continue;
                    }
                }
            }
        }

        unsigned char curr_c = block_ptr[pos - block_lo];

        // Compute next1 (at pos+1) and next2 (at pos+2) using tail bytes for cheap lookahead
        unsigned char next1 = 0;
        unsigned char next2 = 0;
        if (pos + 1 < block_hi) {
            next1 = block_ptr[pos + 1 - block_lo];
        } else if (pos + 1 == block_hi && tails >= 1) {
            next1 = tail1;
        }

        if (pos + 2 < block_hi) {
            next2 = block_ptr[pos + 2 - block_lo];
        } else if (pos + 2 == block_hi && tails >= 1) {
            next2 = tail1;
        } else if (pos + 2 == block_hi + 1 && tails >= 2) {
            next2 = tail2;
        }

        // Anchors at current position `pos` (for spawning a new match starting at `pos`)
        int at_bol_cur = (pos == anchor_lo) || (have_prev && prev_c == '\n');
        int at_eol_cur = (curr_c == '\n') || (curr_c == '\r' && pos + 1 < win_hi && next1 == '\n');

        // Spawn a new match attempt at `pos` as long as no match has been found yet.
        // seen_curr retains entries from surviving threads (which all have start < pos),
        // so any state already reached by an earlier start is deduplicated automatically.
        if (best_ms < 0) {
            enum FisktaErr err;
            if (fast_mode) {
                if (curr.n == 0) {
                    gen_curr = next_seen_gen(&gen_counter, seen_curr, seen_next, gen_clear_bytes);
                }
                err = add_thread_fast(re, &curr, 0, pos, pos, seen_curr_u32, gen_curr,
                    &best_ms, &best_me, at_bol_cur, at_eol_cur, 0,
                    work_count, work_budget);
            } else if (lazy_exact_mode) {
                if (curr.n == 0) {
                    gen_curr = next_seen_gen(&gen_counter, seen_curr, seen_next, gen_clear_bytes);
                }
                err = add_thread_ordered(re, &curr, 0, pos, pos, seen_curr, gen_curr,
                    &best_ms, &best_me, &best_priority,
                    at_bol_cur, at_eol_cur, zero_counters, 0ULL, 0,
                    work_count, work_budget);
            } else {
                seen_curr_dirty = true;
                err = add_thread_ordered(re, &curr, 0, pos, pos, seen_curr, 0,
                    &best_ms, &best_me, &best_priority,
                    at_bol_cur, at_eol_cur, zero_counters, 0ULL, 0,
                    work_count, work_budget);
            }
            if (err != FISKTA_E_OK) {
                return err;
            }
            if (best_ms >= 0) {
                if (fast_mode) {
                    prune_threads_for_best_fast(&curr, best_ms);
                } else {
                    prune_threads_for_best(&curr, best_ms, best_priority, re->has_lazy);
                }
                if (curr.n == 0) {
                    *ms = best_ms;
                    *me = best_me;
                    return FISKTA_E_OK;
                }
            }
        }

        if (curr.n == 0) {
            // No active threads to consume curr_c; advance to next byte
            if (!fast_mode && !lazy_exact_mode && seen_curr_dirty) {
                seen_clear_bytes(seen_curr, need_seen);
                seen_curr_dirty = false;
            }
            prev_c = curr_c;
            have_prev = 1;
            pos++;
            continue;
        }

        // Anchors at `pos + 1` (after consuming curr_c)
        int at_bol_next = (curr_c == '\n');
        int at_eol_next = (pos + 1 == win_hi)
            || (next1 == '\n')
            || (next1 == '\r' && pos + 2 < win_hi && next2 == '\n');

        // Build `next` from `curr` by consuming curr_c
        rlist_clear(&next);
        u32 gen_next = 0;
        if (fast_mode || lazy_exact_mode) {
            gen_next = next_seen_gen(&gen_counter, seen_curr, seen_next, gen_clear_bytes);
        } else {
            seen_clear_bytes(seen_next, need_seen);
        }

        for (int i = 0; i < curr.n; i++) {
            int pc = curr.v[i].pc;
            i64 st = curr.v[i].start;
            if (best_ms >= 0) {
                if (st > best_ms) {
                    continue;
                }
                if (!fast_mode && re->has_lazy && st == best_ms && curr.v[i].priority > best_priority) {
                    continue;
                }
            }

            const ReInst* inst = &re->ins[pc];
            int matched = 0;
            switch (inst->op) {
            case RI_CHAR:
                matched = (curr_c == inst->ch);
                break;
            case RI_ANY:
                matched = (curr_c != '\n'); // dot != newline
                break;
            case RI_CLASS:
                matched = (inst->cls_idx >= 0 && inst->cls_idx < re->nclasses
                    && cls_has(&re->classes[inst->cls_idx], curr_c));
                break;
            default:
                break;
            }
            if (matched) {
                enum FisktaErr err;
                if (fast_mode) {
                    err = add_thread_fast(re, &next, pc + 1, st, pos + 1, seen_next_u32, gen_next,
                        &best_ms, &best_me, at_bol_next, at_eol_next, 0,
                        work_count, work_budget);
                } else {
                    err = add_thread_ordered(re, &next, pc + 1, st, pos + 1, seen_next,
                        lazy_exact_mode ? gen_next : 0,
                        &best_ms, &best_me, &best_priority,
                        at_bol_next, at_eol_next, curr.v[i].counters, curr.v[i].priority, 0,
                        work_count, work_budget);
                }
                if (err != FISKTA_E_OK) {
                    return err;
                }
            }
        }

        if (best_ms >= 0) {
            if (fast_mode) {
                prune_threads_for_best_fast(&next, best_ms);
            } else {
                prune_threads_for_best(&next, best_ms, best_priority, re->has_lazy);
            }
            if (next.n == 0) {
                *ms = best_ms;
                *me = best_me;
                return FISKTA_E_OK;
            }
        }

        // Advance: swap lists and seen tables (seen_curr preserves states for next pos)
        ReList tmp_l = curr;
        curr = next;
        next = tmp_l;
        if (fast_mode) {
            u32* tmpu = seen_curr_u32;
            seen_curr_u32 = seen_next_u32;
            seen_next_u32 = tmpu;
            unsigned char* tmpb = seen_curr;
            seen_curr = seen_next;
            seen_next = tmpb;
            gen_curr = gen_next;
        } else if (lazy_exact_mode) {
            unsigned char* tmpb = seen_curr;
            seen_curr = seen_next;
            seen_next = tmpb;
            gen_curr = gen_next;
        } else {
            unsigned char* tmpb = seen_curr;
            seen_curr = seen_next;
            seen_next = tmpb;
            seen_curr_dirty = (curr.n > 0);
        }
        prev_c = curr_c;
        have_prev = 1;
        pos++;
    }

    if (best_ms >= 0) {
        *ms = best_ms;
        *me = best_me;
        return FISKTA_E_OK;
    }
    return FISKTA_E_NO_MATCH;
}

enum FisktaErr regex_search_window(File* io, RegexScratch* scratch,
    i64 win_lo, i64 win_hi,
    const FisktaReProg* re, enum Dir dir, i64* ms, i64* me)
{
    enum FisktaErr val_err = validate_regex_args(re, scratch);
    if (val_err != FISKTA_E_OK) {
        return val_err;
    }

    if (win_lo < 0) {
        win_lo = 0;
    }
    if (win_hi > io->size) {
        win_hi = io->size;
    }
    if (win_lo >= win_hi) {
        return FISKTA_E_NO_MATCH;
    }

    // Pure-literal regex fast path
    if (re->is_literal) {
        if (dir == DIR_FWD || !re->lit_can_overlap) {
            return literal_search_window(io, win_lo, win_hi,
                re->req_lit, re->req_lit_len, dir, ms, me);
        }
        // Self-overlapping literal in backward mode: match oracle non-overlapping
        // forward replay semantics in a single cached linear scan.
        i64 scan_lo = win_lo;
        i64 last_ms = -1;
        i64 last_me = -1;
        while (scan_lo < win_hi) {
            i64 cand_ms = -1;
            i64 cand_me = -1;
            enum FisktaErr err = literal_search_window(io, scan_lo, win_hi,
                re->req_lit, re->req_lit_len, DIR_FWD, &cand_ms, &cand_me);
            if (err == FISKTA_E_NO_MATCH) {
                break;
            }
            if (err != FISKTA_E_OK) {
                return err;
            }
            last_ms = cand_ms;
            last_me = cand_me;
            scan_lo = cand_me;
        }
        if (last_ms >= 0) {
            *ms = last_ms;
            *me = last_me;
            return FISKTA_E_OK;
        }
        return FISKTA_E_NO_MATCH;
    }

    u64 work_count = 0;

    if (dir == DIR_BWD) {
        i64 scan_lo = win_lo;
        i64 last_ms = -1;
        i64 last_me = -1;

        for (;;) {
            i64 cand_ms = -1;
            i64 cand_me = -1;
            enum FisktaErr err = regex_search_window_forward_from(io, scratch, scan_lo, win_lo, win_hi, re, &work_count, &cand_ms, &cand_me);
            if (err == FISKTA_E_NO_MATCH) {
                break;
            }
            if (err != FISKTA_E_OK) {
                return err;
            }

            last_ms = cand_ms;
            last_me = cand_me;
            if (cand_me == INT64_MAX) {
                break;
            }
            scan_lo = cand_me;
            if (scan_lo <= cand_ms) {
                if (cand_ms == INT64_MAX) {
                    break;
                }
                scan_lo = cand_ms + 1;
            }
        }

        if (last_ms >= 0) {
            *ms = last_ms;
            *me = last_me;
            return FISKTA_E_OK;
        }
        return FISKTA_E_NO_MATCH;
    }

    return regex_search_window_forward_from(io, scratch, win_lo, win_lo, win_hi, re, &work_count, ms, me);
}
