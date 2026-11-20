#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "regex_vm.h"
#include "error.h"
#include "fiskta.h"
#include "util.h"
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
#define fseeko _fseeki64
#define ftello _ftelli64
#endif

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
        l->v[write_idx++] = l->v[i];
    }

    l->n = write_idx;
}

// Number of 32-bit signature slots per pc in the seen table.
// 8 slots for robustness with nested quantifiers
#ifndef RE_SEEN_SLOTS
#define RE_SEEN_SLOTS 8
#endif

// Fast 32-bit signature over the counter array (and optional lazy priority). Guarantees non-zero.
// Only hashes active counters (up to highest non-zero index) to reduce aliasing.
static inline u32 re_state_sig(const int* cnt, int n, u64 priority, unsigned char has_lazy)
{
    // Find highest non-zero counter
    int active_n = 0;
    for (int i = n - 1; i >= 0; i--) {
        if (cnt[i] != 0) {
            active_n = i + 1;
            break;
        }
    }

    if (active_n == 0 && !has_lazy) {
        return 1;
    }

    // FNV-1a with a tiny avalanche; counters are small ints (0..big)
    u32 h = 2166136261u;
    for (int i = 0; i < active_n; i++) {
        h ^= (u32)cnt[i];
        h *= 16777619u;
        // mix a bit to decorrelate low variance
        h ^= h >> 13;
        h *= 0x9E3779B1u;
    }
    if (has_lazy) {
        h ^= (u32)priority;
        h *= 16777619u;
        h ^= (u32)(priority >> 32);
        h *= 0x9E3779B1u;
    }
    if (h == 0)
        h = 1; // reserve 0 for "empty"
    return h;
}

// Probe up to RE_SEEN_SLOTS 32-bit entries for this pc. If found, return 1.
// If an empty slot (0), store and return 0. If full, do a deterministic replace.
static inline int re_seen_hit_or_set(unsigned char* seen, int pc, u32 sig)
{
    // Base pointer to this pc's slot array
    // Note: seen buffer is allocated with alignof(u32) in runtime.c, so this cast is safe
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-align"
    u32* slots = (u32*)(seen + ((size_t)pc * RE_SEEN_SLOTS * sizeof(u32)));
#pragma GCC diagnostic pop

    // Exact match or empty slot fast path
    for (int i = 0; i < RE_SEEN_SLOTS; i++) {
        u32 v = slots[i];
        if (v == sig) {
            return 1; // already visited
        }
        if (v == 0) {
            slots[i] = sig;
            return 0; // new
        }
    }

    // All slots full with different signatures: replace a slot deterministically
    int idx = (int)(sig % RE_SEEN_SLOTS);
    slots[idx] = sig;
    return 0;
}

// Maximum recursion depth to prevent stack overflow with pathological patterns
#define MAX_EPSILON_RECURSION_DEPTH 500

// Ordered epsilon-closure push. Updates best match directly when RI_MATCH is reached.
// Only consuming instructions (RI_CHAR/RI_ANY/RI_CLASS) are pushed onto l.
static enum FisktaErr add_thread_ordered(const FisktaReProg* p, ReList* l, int pc, i64 start,
    i64 pos, unsigned char* seen,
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
        // Dedup by (pc, counter_signature[, priority])
        u32 sig = re_state_sig(local_counters, counter_count, priority, p->has_lazy);
        if (re_seen_hit_or_set(seen, pc, sig)) {
            return FISKTA_E_OK; // Already visited this (pc, state) combination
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
            enum FisktaErr err = add_thread_ordered(p, l, i->x, start, pos, seen,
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

static enum FisktaErr regex_search_window_forward_from(File* io, RegexScratch* scratch,
    i64 search_lo, i64 anchor_lo, i64 win_hi,
    const FisktaReProg* re, u64* work_count, i64* ms, i64* me)
{
    if (!re || re->nins <= 0) {
        return FISKTA_E_PARSE;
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

    // Tail byte prefetching for cheap lookahead
    unsigned char tail1 = 0;
    unsigned char tail2 = 0;
    int tails = 0;

    // Use caller-provided scratch
    const int nins = re->nins;
    const int cap = scratch->cap;
    if (cap <= 0 || !scratch->curr || !scratch->next || !scratch->seen_curr || !scratch->seen_next) {
        return FISKTA_E_OOM;
    }
    const size_t need_seen = (size_t)nins * RE_SEEN_SLOTS * sizeof(u32);
    if (need_seen > scratch->seen_bytes) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: seen buffer too small (need %zu bytes, have %zu); increase re_ins_estimate",
            need_seen, scratch->seen_bytes);
        return FISKTA_E_CAPACITY; // Seen buffer not large enough for regex
    }

    ReThread* curr_buf = scratch->curr;
    ReThread* next_buf = scratch->next;
    unsigned char* seen_curr = scratch->seen_curr;
    unsigned char* seen_next = scratch->seen_next;
    ReList curr;
    ReList next;
    rlist_init(&curr, curr_buf, cap);
    rlist_init(&next, next_buf, cap);
    seen_clear_bytes(seen_curr, need_seen);
    seen_clear_bytes(seen_next, need_seen);

    i64 best_ms = -1;
    i64 best_me = -1;
    u64 best_priority = UINT64_MAX; // Worst priority (higher = worse)

    // Work budget: prevent step-count explosion from nested quantifiers.
    // The caller owns work_count so repeated backward-search restarts share one budget.
    u64 work_budget = scratch->work_budget;

    i64 pos = search_lo;
    i64 block_lo = search_lo;
    i64 block_hi = search_lo;
    size_t n = 0;
    // carry previous byte across block boundaries
    unsigned char prev_c = 0;
    int have_prev = 0;

    // Initialize previous character correctly for anchor semantics
    if (search_lo > 0) {
        unsigned char b;
        size_t n_read;
        enum FisktaErr read_err = io_read_at(io, search_lo - 1, &b, 1, &n_read);
        if (read_err != FISKTA_E_OK) {
            return read_err;
        }
        if (n_read == 1) {
            prev_c = b;
            have_prev = 1;
        }
    }

    const int zero_counters[MAX_RE_COUNTERS] = { 0 };

    for (; pos < win_hi; pos++) {
        // Refill buffer if needed for consumption step
        if (pos == block_hi) {
            block_lo = pos;
            block_hi = block_lo + (i64)io->buf_cap;
            if (block_hi > win_hi) {
                block_hi = win_hi;
            }
            enum FisktaErr read_err = io_read_at(io, block_lo, io->buf, (size_t)(block_hi - block_lo), &n);
            if (read_err != FISKTA_E_OK) {
                return read_err;
            }
            block_hi = block_lo + (i64)n; // clamp to bytes actually in buf
            if (pos >= block_hi) {
                break;
            }

            // Prefetch up to two "tail" bytes beyond the block for cheap lookahead
            tail1 = tail2 = 0;
            tails = 0;
            if (block_hi < win_hi) {
                unsigned char t[2];
                size_t bytes_to_read = (win_hi - block_hi) >= 2 ? 2 : (size_t)(win_hi - block_hi);
                size_t m;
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

        unsigned char curr_c = io->buf[pos - block_lo];

        // Compute next1 (at pos+1) and next2 (at pos+2) using tail bytes for cheap lookahead
        unsigned char next1 = 0;
        unsigned char next2 = 0;
        if (pos + 1 < block_hi) {
            next1 = io->buf[pos + 1 - block_lo];
        } else if (pos + 1 == block_hi && tails >= 1) {
            next1 = tail1;
        }

        if (pos + 2 < block_hi) {
            next2 = io->buf[pos + 2 - block_lo];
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
            enum FisktaErr err = add_thread_ordered(re, &curr, 0, pos, pos, seen_curr,
                &best_ms, &best_me, &best_priority,
                at_bol_cur, at_eol_cur, zero_counters, 0ULL, 0,
                work_count, work_budget);
            if (err != FISKTA_E_OK) {
                return err;
            }
            if (best_ms >= 0) {
                prune_threads_for_best(&curr, best_ms, best_priority, re->has_lazy);
                if (curr.n == 0) {
                    *ms = best_ms;
                    *me = best_me;
                    return FISKTA_E_OK;
                }
            }
        }

        if (curr.n == 0) {
            // No active threads to consume curr_c; advance to next byte
            seen_clear_bytes(seen_curr, need_seen);
            prev_c = curr_c;
            have_prev = 1;
            continue;
        }

        // Anchors at `pos + 1` (after consuming curr_c)
        int at_bol_next = (curr_c == '\n');
        int at_eol_next = (pos + 1 == win_hi)
            || (next1 == '\n')
            || (next1 == '\r' && pos + 2 < win_hi && next2 == '\n');

        // Build `next` from `curr` by consuming curr_c
        rlist_clear(&next);
        seen_clear_bytes(seen_next, need_seen);

        for (int i = 0; i < curr.n; i++) {
            int pc = curr.v[i].pc;
            i64 st = curr.v[i].start;
            if (best_ms >= 0) {
                if (st > best_ms) {
                    continue;
                }
                if (re->has_lazy && st == best_ms && curr.v[i].priority > best_priority) {
                    continue;
                }
            }

            ReInst* inst = &re->ins[pc];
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
                enum FisktaErr err = add_thread_ordered(re, &next, pc + 1, st, pos + 1, seen_next,
                    &best_ms, &best_me, &best_priority,
                    at_bol_next, at_eol_next, curr.v[i].counters, curr.v[i].priority, 0,
                    work_count, work_budget);
                if (err != FISKTA_E_OK) {
                    return err;
                }
            }
        }

        if (best_ms >= 0) {
            prune_threads_for_best(&next, best_ms, best_priority, re->has_lazy);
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
        unsigned char* tmpb = seen_curr;
        seen_curr = seen_next;
        seen_next = tmpb;
        prev_c = curr_c;
        have_prev = 1;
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
