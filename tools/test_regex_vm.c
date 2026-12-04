//
// test_regex_vm.c - Focused tests for regex_search_window()
//
// Tests the regex VM directly against in-memory inputs with explicit scratch,
// covering:
//   - Forward and backward search
//   - Greedy vs lazy quantifiers (priority tie-breaking)
//   - Anchors (^ and $)
//   - Character classes
//   - Work-budget and thread-capacity failures
//   - Alternation
//   - Bounded quantifiers {n,m}
//
// Build: make test_regex_vm
// Run:   ./test_regex_vm

#include "fileio.h"
#include "fiskta_types.h"
#include "regex_prog.h"
#include "regex_vm.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEARCH_BUF_CAP (FW_WIN > (BK_BLK + OVERLAP_MAX) ? FW_WIN : (BK_BLK + OVERLAP_MAX))
#define MAX_INS 256
#define MAX_CLS 32
#define THREAD_CAP 200

static int g_pass, g_fail;
static int g_quiet;

// Scratch allocation helper
typedef struct {
    ReThread threads_a[THREAD_CAP];
    ReThread threads_b[THREAD_CAP];
    unsigned char seen_a[MAX_INS * RE_SEEN_SLOTS * sizeof(u32)];
    unsigned char seen_b[MAX_INS * RE_SEEN_SLOTS * sizeof(u32)];
} ScratchMem;

static ScratchMem g_smem;

static RegexScratch make_scratch(u64 work_budget, int nins, int cap)
{
    size_t sb = (size_t)nins * RE_SEEN_SLOTS * sizeof(u32);
    if (sb > sizeof(g_smem.seen_a))
        sb = sizeof(g_smem.seen_a);
    return (RegexScratch){
        .curr = g_smem.threads_a,
        .next = g_smem.threads_b,
        .cap = cap,
        .work_budget = work_budget,
        .seen_curr = g_smem.seen_a,
        .seen_next = g_smem.seen_b,
        .seen_bytes = sb,
    };
}

// Compile a pattern, returning success
static int compile_re(const char* pattern, FisktaReProg* prog,
    ReInst* ins_pool, int ins_cap, int* ins_used,
    ReClass* cls_pool, int cls_cap, int* cls_used)
{
    FisktaString pat = { .bytes = pattern, .len = strlen(pattern) };
    enum FisktaErr e = re_compile_into(pat, prog,
        ins_pool, ins_cap, ins_used,
        cls_pool, cls_cap, cls_used);
    if (e != FISKTA_E_OK) {
        fprintf(stderr, "compile failed for /%s/: error %d\n", pattern, e);
        return -1;
    }
    return 0;
}

static void check_match(const char* name, enum FisktaErr err, i64 ms, i64 me,
    i64 want_start, i64 want_end)
{
    if (err != FISKTA_E_OK) {
        printf("[FAIL] %s — unexpected error %d\n", name, err);
        g_fail++;
    } else if (ms != want_start || me != want_end) {
        printf("[FAIL] %s — want [%ld,%ld), got [%ld,%ld)\n",
            name, (long)want_start, (long)want_end, (long)ms, (long)me);
        g_fail++;
    } else {
        if (!g_quiet) {
            printf("[PASS] %s\n", name);
        }
        g_pass++;
    }
}

static void check_err(const char* name, enum FisktaErr err, enum FisktaErr want)
{
    if (err != want) {
        printf("[FAIL] %s — want error %d, got %d\n", name, want, err);
        g_fail++;
    } else {
        if (!g_quiet) {
            printf("[PASS] %s\n", name);
        }
        g_pass++;
    }
}

// Run a single regex search test case
static void run_test(const char* name, File* io, const char* pattern,
    enum Dir dir, i64 win_lo, i64 win_hi,
    u64 work_budget,
    enum FisktaErr want_err, i64 want_ms, i64 want_me)
{
    ReInst ins_pool[MAX_INS];
    ReClass cls_pool[MAX_CLS];
    int ins_used = 0, cls_used = 0;
    FisktaReProg prog;

    if (compile_re(pattern, &prog, ins_pool, MAX_INS, &ins_used,
            cls_pool, MAX_CLS, &cls_used) < 0) {
        printf("[FAIL] %s — compile error\n", name);
        g_fail++;
        return;
    }

    RegexScratch scratch = make_scratch(work_budget, prog.nins, THREAD_CAP);
    i64 ms = -1, me = -1;
    enum FisktaErr e = regex_search_window(io, &scratch,
        win_lo, win_hi, &prog, dir, &ms, &me);

    if (want_err != FISKTA_E_OK) {
        check_err(name, e, want_err);
    } else {
        check_match(name, e, ms, me, want_ms, want_me);
    }
}

static void run_test_with_cap(const char* name, File* io, const char* pattern,
    enum Dir dir, i64 win_lo, i64 win_hi,
    u64 work_budget, int thread_cap,
    enum FisktaErr want_err, i64 want_ms, i64 want_me)
{
    ReInst ins_pool[MAX_INS];
    ReClass cls_pool[MAX_CLS];
    int ins_used = 0, cls_used = 0;
    FisktaReProg prog;

    if (compile_re(pattern, &prog, ins_pool, MAX_INS, &ins_used,
            cls_pool, MAX_CLS, &cls_used) < 0) {
        printf("[FAIL] %s — compile error\n", name);
        g_fail++;
        return;
    }

    RegexScratch scratch = make_scratch(work_budget, prog.nins, thread_cap);
    i64 ms = -1, me = -1;
    enum FisktaErr e = regex_search_window(io, &scratch,
        win_lo, win_hi, &prog, dir, &ms, &me);

    if (want_err != FISKTA_E_OK) {
        check_err(name, e, want_err);
    } else {
        check_match(name, e, ms, me, want_ms, want_me);
    }
}

// ---- Test groups ----

static void test_basic_forward(File* io)
{
    // Data: "abcdefghij" (10 bytes)
    run_test("fwd-literal", io, "def", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 3, 6);

    run_test("fwd-literal-at-start", io, "abc", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 0, 3);

    run_test("fwd-literal-at-end", io, "hij", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 7, 10);

    run_test("fwd-no-match", io, "xyz", DIR_FWD, 0, 10,
        1000000, FISKTA_E_NO_MATCH, 0, 0);

    run_test("fwd-dot", io, "b.d", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 1, 4);
}

static void test_basic_backward(File* io)
{
    // Data: "abcdefghij"
    run_test("bwd-literal", io, "def", DIR_BWD, 0, 10,
        1000000, FISKTA_E_OK, 3, 6);

    run_test("bwd-no-match", io, "xyz", DIR_BWD, 0, 10,
        1000000, FISKTA_E_NO_MATCH, 0, 0);
}

static void test_window_restriction(File* io)
{
    // Data: "abcdefghij"
    // Search only in [3,7) = "defg"
    run_test("win-restrict-match", io, "ef", DIR_FWD, 3, 7,
        1000000, FISKTA_E_OK, 4, 6);

    // "ab" exists but outside window
    run_test("win-restrict-miss", io, "ab", DIR_FWD, 3, 7,
        1000000, FISKTA_E_NO_MATCH, 0, 0);

    // "ghij" extends past window
    run_test("win-restrict-partial", io, "ghij", DIR_FWD, 3, 7,
        1000000, FISKTA_E_NO_MATCH, 0, 0);
}

static void test_greedy_vs_lazy(File* io_rep)
{
    // Data: "aXXXb" (5 bytes)
    // Greedy: "X+" matches as many as possible
    run_test("greedy-plus", io_rep, "X+", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 1, 4);

    // Lazy: "X+?" matches as few as possible
    run_test("lazy-plus", io_rep, "X+?", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 1, 2);

    // Greedy: ".*b" matches from 'a' to 'b'
    run_test("greedy-dot-star", io_rep, ".*b", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 0, 5);

    // Lazy: ".*?b" also finds leftmost, but shorter where possible
    run_test("lazy-dot-star-b", io_rep, ".*?b", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 0, 5);
}

static void test_alternation(File* io)
{
    // Data: "abcdefghij"
    // "ghi|abc" → leftmost match wins (abc at 0)
    run_test("alt-leftmost", io, "ghi|abc", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 0, 3);

    // "xyz|def" → second alternative matches
    run_test("alt-second", io, "xyz|def", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 3, 6);

    // Backward search: "abc|ghi" → rightmost start
    run_test("alt-bwd", io, "abc|ghi", DIR_BWD, 0, 10,
        1000000, FISKTA_E_OK, 6, 9);
}

static void test_anchors(File* io_lines)
{
    // Data: "foo\nbar\nbaz\n" (12 bytes)
    // "^bar" matches at line 2 (byte 4)
    run_test("anchor-bol", io_lines, "^bar", DIR_FWD, 0, 12,
        1000000, FISKTA_E_OK, 4, 7);

    // "foo$" matches at end of line 1 (before \n)
    run_test("anchor-eol", io_lines, "foo$", DIR_FWD, 0, 12,
        1000000, FISKTA_E_OK, 0, 3);

    // "^foo" matches at start of input
    run_test("anchor-bol-start", io_lines, "^foo", DIR_FWD, 0, 12,
        1000000, FISKTA_E_OK, 0, 3);

    // "baz$" matches at end
    run_test("anchor-eol-end", io_lines, "baz$", DIR_FWD, 0, 12,
        1000000, FISKTA_E_OK, 8, 11);

    // "^baz" backward search
    run_test("anchor-bol-bwd", io_lines, "^baz", DIR_BWD, 0, 12,
        1000000, FISKTA_E_OK, 8, 11);
}

static void test_char_class(File* io)
{
    // Data: "abcdefghij"
    run_test("class-range", io, "[d-f]+", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 3, 6);

    run_test("class-neg", io, "[^a-e]+", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 5, 10);

    run_test("class-single", io, "[ace]", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 0, 1);
}

static void test_quantifiers(File* io_rep)
{
    // Data: "aXXXb" (5 bytes)
    // "X{2}" matches exactly 2 X's
    run_test("quant-exact", io_rep, "X{2}", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 1, 3);

    // "X{2,3}" greedy: matches 3 X's
    run_test("quant-range-greedy", io_rep, "X{2,3}", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 1, 4);

    // "X{2,3}?" lazy: matches 2 X's
    run_test("quant-range-lazy", io_rep, "X{2,3}?", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 1, 3);

    // "X{4}" no match (only 3 X's)
    run_test("quant-no-match", io_rep, "X{4}", DIR_FWD, 0, 5,
        1000000, FISKTA_E_NO_MATCH, 0, 0);
}

static void test_work_budget(File* io_rep)
{
    // Data: "aXXXb"
    // Very low work budget → capacity error
    run_test("work-budget-exceeded", io_rep, ".*b", DIR_FWD, 0, 5,
        1, FISKTA_E_CAPACITY, 0, 0);
}

static void test_thread_capacity(File* io)
{
    // Force a real thread-capacity failure with an artificially tiny cap.
    run_test_with_cap("thread-cap-exceeded", io, "a|b|c|d|e", DIR_FWD, 0, 10,
        1000000, 4, FISKTA_E_CAPACITY, 0, 0);

    // Sanity-check that the same shape works under the normal harness cap.
    run_test("thread-cap-ok", io, "a|b|c|d|e|f|g|h|i|j", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 0, 1);
}

static void test_backward_multiple(File* io_multi)
{
    // Data: "cat dog cat dog cat" (19 bytes)
    // Backward search for "cat" should find the last one
    run_test("bwd-last-match", io_multi, "cat", DIR_BWD, 0, 19,
        1000000, FISKTA_E_OK, 16, 19);

    // Forward search for "cat" should find the first one
    run_test("fwd-first-match", io_multi, "cat", DIR_FWD, 0, 19,
        1000000, FISKTA_E_OK, 0, 3);

    // Backward "dog" — last occurrence
    run_test("bwd-dog-last", io_multi, "dog", DIR_BWD, 0, 19,
        1000000, FISKTA_E_OK, 12, 15);
}

static void test_empty_patterns(File* io)
{
    // Data: "abcdefghij"
    // "a?" can match empty string at position 0 (or 'a')
    // Greedy: matches 'a' (1 char)
    run_test("optional-greedy", io, "a?", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 0, 1);

    // "x?" → no 'x' at start, but matches empty at 0
    run_test("optional-miss", io, "x?", DIR_FWD, 0, 10,
        1000000, FISKTA_E_OK, 0, 0);
}

static void check_compile_err(const char* name, const char* pattern, enum FisktaErr want)
{
    ReInst ins_pool[MAX_INS];
    ReClass cls_pool[MAX_CLS];
    int ins_used = 0, cls_used = 0;
    FisktaReProg prog;
    FisktaString pat = { .bytes = pattern, .len = strlen(pattern) };
    enum FisktaErr e = re_compile_into(pat, &prog,
        ins_pool, MAX_INS, &ins_used,
        cls_pool, MAX_CLS, &cls_used);
    check_err(name, e, want);
}

static void test_compiler_regressions(unsigned char* sbuf)
{
    File io_b, io_meta, io_bs;
    if (io_open_buffer(&io_b, (const unsigned char*)"b", 1, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;
    if (io_open_buffer(&io_meta, (const unsigned char*)"a|b(c)", 6, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;
    if (io_open_buffer(&io_bs, (const unsigned char*)"x\\y\nz", 5, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;

    // {0,m} must match 0 occurrences (both atom and group)
    run_test("quant-0-to-3-zero-atom", &io_b, "a{0,3}b", DIR_FWD, 0, 1,
        1000000, FISKTA_E_OK, 0, 1);
    run_test("quant-0-to-3-zero-group", &io_b, "(aa){0,3}b", DIR_FWD, 0, 1,
        1000000, FISKTA_E_OK, 0, 1);
    run_test("quant-0-to-3-lazy-atom", &io_b, "a{0,3}?b", DIR_FWD, 0, 1,
        1000000, FISKTA_E_OK, 0, 1);

    // Inverted {n,0} must fail parse
    check_compile_err("quant-inverted-zero-max", "a{2,0}", FISKTA_E_PARSE);
    check_compile_err("charclass-unclosed-bare", "[", FISKTA_E_PARSE);
    check_compile_err("charclass-unclosed-negated", "[^", FISKTA_E_PARSE);

    // Character classes containing |, (, ) must not confuse alternation/group scanning
    run_test("charclass-pipe", &io_meta, "[|]", DIR_FWD, 0, 6,
        1000000, FISKTA_E_OK, 1, 2);
    run_test("charclass-parens-in-group", &io_meta, "([(]c[)])", DIR_FWD, 0, 6,
        1000000, FISKTA_E_OK, 3, 6);

    // Escapes inside regex: literal backslash and \n inside [...]
    run_test("escape-literal-backslash", &io_bs, "\\\\", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 1, 2);
    run_test("charclass-newline-escape", &io_bs, "[\\n]", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 3, 4);

    // Nested (...)+ should not blow up instruction count exponentially
    {
        ReInst ins_pool[MAX_INS];
        ReClass cls_pool[MAX_CLS];
        int ins_used = 0, cls_used = 0;
        FisktaReProg prog;
        FisktaString pat = { .bytes = "((((((((((a)+)+)+)+)+)+)+)+)+)+", .len = 31 };
        enum FisktaErr e = re_compile_into(pat, &prog,
            ins_pool, MAX_INS, &ins_used,
            cls_pool, MAX_CLS, &cls_used);
        check_err("nested-plus-no-blowup", e, FISKTA_E_OK);
    }

    io_close(&io_b);
    io_close(&io_meta);
    io_close(&io_bs);
}

static void test_vm_regressions(unsigned char* sbuf)
{
    File io_aab, io_aaab, io_ababx, io_nl_nonempty, io_nl_empty, io_nl_bol, io_budget;

    if (io_open_buffer(&io_aab, (const unsigned char*)"aab", 3, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;
    if (io_open_buffer(&io_aaab, (const unsigned char*)"aaab", 4, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;
    if (io_open_buffer(&io_ababx, (const unsigned char*)"ababx", 5, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;
    if (io_open_buffer(&io_nl_nonempty, (const unsigned char*)"a\nb", 3, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;
    if (io_open_buffer(&io_nl_empty, (const unsigned char*)"a\n\nb", 4, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;
    if (io_open_buffer(&io_nl_bol, (const unsigned char*)"x\na", 3, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;

    unsigned char xbuf[200];
    memset(xbuf, 'X', sizeof(xbuf));
    if (io_open_buffer(&io_budget, xbuf, sizeof(xbuf), sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return;

    // Overlapping partial match starts must not be skipped
    run_test("vm-overlap-ab-in-aab", &io_aab, "ab", DIR_FWD, 0, 3,
        1000000, FISKTA_E_OK, 1, 3);
    run_test("vm-overlap-aab-in-aaab", &io_aaab, "aab", DIR_FWD, 0, 4,
        1000000, FISKTA_E_OK, 1, 4);
    run_test("vm-overlap-opt-group", &io_ababx, "(ab)?x", DIR_FWD, 0, 5,
        1000000, FISKTA_E_OK, 2, 5);

    // Anchor evaluation at exact thread position (no off-by-one)
    run_test("vm-anchor-empty-line-miss", &io_nl_nonempty, "^$", DIR_FWD, 0, 3,
        1000000, FISKTA_E_NO_MATCH, 0, 0);
    run_test("vm-anchor-empty-line-hit", &io_nl_empty, "^$", DIR_FWD, 0, 4,
        1000000, FISKTA_E_OK, 2, 2);
    run_test("vm-anchor-bol-after-newline", &io_nl_bol, "\\n^a", DIR_FWD, 0, 3,
        1000000, FISKTA_E_OK, 1, 3);

    // Shared work budget across backward restarts still triggers FISKTA_E_CAPACITY
    run_test("vm-bwd-shared-work-budget", &io_budget, ".+?", DIR_BWD, 0, 200,
        200, FISKTA_E_CAPACITY, 0, 0);

    // Prefilter edge cases: overlapping literals in DIR_BWD, prefix+BOL, inner-lit multi-hit,
    // multiline inner-lit, and 2/3-byte start-set alternations.
    File io_ababa, io_prefilter, io_multi_hit, io_multiline;
    if (io_open_buffer(&io_ababa, (const unsigned char*)"ababa", 5, sbuf, SEARCH_BUF_CAP) == FISKTA_E_OK
        && io_open_buffer(&io_prefilter, (const unsigned char*)"mid 2026 line\n2026 target CRITICAL\n", 35, sbuf, SEARCH_BUF_CAP) == FISKTA_E_OK
        && io_open_buffer(&io_multi_hit, (const unsigned char*)"foo CRITICAL bar CRITICAL\n", 26, sbuf, SEARCH_BUF_CAP) == FISKTA_E_OK
        && io_open_buffer(&io_multiline, (const unsigned char*)"alpha\nbeta CRITICAL\n", 20, sbuf, SEARCH_BUF_CAP) == FISKTA_E_OK) {
        // Overlapping literal backward matches oracle non-overlapping forward replay ([0,3))
        run_test("prefilter-bwd-overlap-aba", &io_ababa, "aba", DIR_BWD, 0, 5,
            1000000, FISKTA_E_OK, 0, 3);
        // Non-overlapping literal backward matches rightmost occurrence
        run_test("prefilter-bwd-nonoverlap", &io_multi_hit, "CRITICAL", DIR_BWD, 0, 26,
            1000000, FISKTA_E_OK, 17, 25);
        // Anchored prefix skips mid-line occurrences
        run_test("prefilter-bol-prefix", &io_prefilter, "^2026", DIR_FWD, 0, 35,
            1000000, FISKTA_E_OK, 14, 18);
        // Anchored + inner literal single-line skip
        run_test("prefilter-bol-inner-lit", &io_prefilter, "^2026.*CRITICAL", DIR_FWD, 0, 35,
            1000000, FISKTA_E_OK, 14, 34);
        // Inner literal appears twice on the same line; only the second satisfies the prefix
        run_test("prefilter-inner-lit-second-hit", &io_multi_hit, "bar.*CRITICAL", DIR_FWD, 0, 26,
            1000000, FISKTA_E_OK, 13, 25);
        // Multiline pattern with inner literal
        run_test("prefilter-multiline-inner-lit", &io_multiline, "alpha\\nbeta.*CRITICAL", DIR_FWD, 0, 20,
            1000000, FISKTA_E_OK, 0, 19);
        run_test("prefilter-multiline-inner-miss", &io_multiline, "alpha\\nbeta.*MISSING", DIR_FWD, 0, 20,
            1000000, FISKTA_E_NO_MATCH, 0, 0);
        // 2-byte and 3-byte start-set SWAR scans
        run_test("prefilter-startset-2", &io_prefilter, "(CRITICAL|FATAL)", DIR_FWD, 0, 35,
            1000000, FISKTA_E_OK, 26, 34);
        run_test("prefilter-startset-3", &io_prefilter, "(PANIC|FATAL|CRITICAL)", DIR_FWD, 0, 35,
            1000000, FISKTA_E_OK, 26, 34);
        // Exact lazy dominance dedup & multi-counter 64-bit exact packing
        run_test("dedup-lazy-multi", &io_multi_hit, "foo.*?CRITICAL.*?CRITICAL", DIR_FWD, 0, 26,
            1000000, FISKTA_E_OK, 0, 25);
        run_test("dedup-lazy-shortest", &io_multi_hit, "foo.*?CRITICAL", DIR_FWD, 0, 26,
            1000000, FISKTA_E_OK, 0, 12);
        io_close(&io_ababa);
        io_close(&io_prefilter);
        io_close(&io_multi_hit);
        io_close(&io_multiline);
    }

    File io_cnt;
    if (io_open_buffer(&io_cnt, (const unsigned char*)"xxaabbbccddyy", 13, sbuf, SEARCH_BUF_CAP) == FISKTA_E_OK) {
        run_test("dedup-4counters-exact", &io_cnt, "a{2,3}b{2,3}c{2,4}d{2,3}", DIR_FWD, 0, 13,
            1000000, FISKTA_E_OK, 2, 11);
        io_close(&io_cnt);
    }

    io_close(&io_aab);
    io_close(&io_aaab);
    io_close(&io_ababx);
    io_close(&io_nl_nonempty);
    io_close(&io_nl_empty);
    io_close(&io_nl_bol);
    io_close(&io_budget);
}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0) {
            g_quiet = 1;
        }
    }
    unsigned char* sbuf = malloc(SEARCH_BUF_CAP);
    if (!sbuf) {
        fprintf(stderr, "malloc failed\n");
        return 1;
    }

    // Test data buffers
    File io_basic, io_rep, io_lines, io_multi;

    if (io_open_buffer(&io_basic, (const unsigned char*)"abcdefghij", 10,
            sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return 1;

    if (io_open_buffer(&io_rep, (const unsigned char*)"aXXXb", 5,
            sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return 1;

    if (io_open_buffer(&io_lines, (const unsigned char*)"foo\nbar\nbaz\n", 12,
            sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return 1;

    if (io_open_buffer(&io_multi, (const unsigned char*)"cat dog cat dog cat", 19,
            sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return 1;

    test_basic_forward(&io_basic);
    test_basic_backward(&io_basic);
    test_window_restriction(&io_basic);
    test_greedy_vs_lazy(&io_rep);
    test_alternation(&io_basic);
    test_anchors(&io_lines);
    test_char_class(&io_basic);
    test_quantifiers(&io_rep);
    test_work_budget(&io_rep);
    test_thread_capacity(&io_basic);
    test_backward_multiple(&io_multi);
    test_empty_patterns(&io_basic);
    test_compiler_regressions(sbuf);
    test_vm_regressions(sbuf);

    io_close(&io_basic);
    io_close(&io_rep);
    io_close(&io_lines);
    io_close(&io_multi);
    free(sbuf);

    printf("\nRegex VM tests: %d/%d passed, %d failed\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
