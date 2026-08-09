// regex_vm.h
//
// Streaming ordered Thompson NFA executor for regex matching.
// Given a compiled FisktaReProg and a File (byte-accessible range),
// finds the best match in [win_lo, win_hi) using leftmost-start semantics.
//
// Match tie-breaking rules:
//  1. Smallest start offset (leftmost)
//  2. Lower priority wins (influenced by lazy quantifiers)
//  3. Longer match wins
//
// Anchor semantics (CRLF-aware):
//  - '^' (RI_BOL): matches at win_lo OR immediately after '\n' (including '\n' in CRLF)
//  - '$' (RI_EOL): matches at win_hi OR immediately before '\n' (treating CRLF as single line ending)
//
// Uses preallocated scratch space (no runtime allocation).

#pragma once
#include "fileio.h"
#include "fiskta_types.h"
#include "regex_prog.h"

// Regex VM thread state
//
// Fields:
//   pc: program counter (instruction index)
//   start: match start offset
//   counters[]: bounded quantifier state (e.g., {n,m} on groups)
//   priority: bit-path encoding of SPLIT decisions (lower = higher priority)
typedef struct ReThread {
    int pc;
    i64 start;
    int counters[MAX_RE_COUNTERS];
    u64 priority;
} ReThread;

// Preallocated scratch for regex VM execution.
// Caller owns all pointed-to memory; lifetime must cover the search call.
typedef struct RegexScratch {
    ReThread* curr;
    ReThread* next;
    int cap; // capacity in ReThread entries for curr/next each
    u64 work_budget; // max thread enqueues per search (prevents step-count explosion)
    unsigned char* seen_curr;
    unsigned char* seen_next;
    size_t seen_bytes; // bytes available in seen_* (must be >= nins * RE_SEEN_SLOTS * sizeof(u32))
} RegexScratch;

// Regex search in file window [win_lo, win_hi)
//
// Parameters:
//   io:      File handle (byte-accessible range)
//   scratch: Preallocated regex VM scratch (thread lists, seen tables)
//   win_lo:  Start of search window (inclusive)
//   win_hi:  End of search window (exclusive)
//   re:      Compiled regex program (from regex_prog.h)
//   dir:     DIR_FWD (find leftmost) or DIR_BWD (find rightmost)
//   ms, me:  Output match range [ms, me) on success
//
// Returns:
//   FISKTA_E_OK:        Match found, [ms, me) contains match position
//   FISKTA_E_NO_MATCH:  No match in window
//   FISKTA_E_CAPACITY:  Capacity exceeded (thread list, seen buffer, work budget,
//                       or epsilon recursion depth; pattern too complex or scratch
//                       undersized for the compiled program)
//   FISKTA_E_OOM:       Scratch not fully initialized (missing thread/seen buffers
//                       or non-positive thread capacity)
//   FISKTA_E_PARSE:     re is NULL or has no instructions
//   FISKTA_E_IO:        File read error
//
// Match selection (when multiple matches exist):
//   1. Smallest start offset (leftmost match)
//   2. If same start: lower priority wins (lazy quantifiers increase priority)
//   3. If same start+priority: longer match wins
//
// Guarantees:
//   - No heap allocation during search
//   - File position unchanged on return
//   - Thread/seen buffers must be sized per FisktaReProg requirements (see regex_prog.h)
enum FisktaErr regex_search_window(File* io, RegexScratch* scratch,
    i64 win_lo, i64 win_hi,
    const FisktaReProg* re, enum Dir dir, i64* ms, i64* me);
