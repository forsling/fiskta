#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "fiskta.h"
#include "engine.h"
#include "error.h"
#include "fileio.h"
#include "fiskta_types.h"
#include "parse.h"
#include "regex_prog.h"
#include "regex_vm.h"
#include "util.h"
#include <stdalign.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#if !defined(__MINGW32__) && !defined(__MINGW64__)
#define fseeko _fseeki64
#define ftello _ftelli64
#endif
#endif

/******************
 * ERROR HANDLING *
 ******************/
#define ERROR_MESSAGE_MAX 160

_Thread_local static enum FisktaErr tl_err = FISKTA_E_OK;
_Thread_local static i32 tl_position = -1;
_Thread_local static char tl_message[ERROR_MESSAGE_MAX] = { 0 };
_Thread_local static FisktaErrorCallback tl_callback = NULL;
_Thread_local static void* tl_userdata = NULL;

static void error_clear(void)
{
    tl_err = FISKTA_E_OK;
    tl_position = -1;
    tl_message[0] = '\0';
}

void error_set(enum FisktaErr err, i32 position, const char* fmt, ...)
{
    tl_err = err;
    tl_position = position;

    if (fmt) {
        va_list args;
        va_start(args, fmt);
        vsnprintf(tl_message, ERROR_MESSAGE_MAX, fmt, args);
        va_end(args);
    } else {
        tl_message[0] = '\0';
    }

    if (tl_callback) {
        tl_callback(err, NULL, position, tl_message[0] ? tl_message : NULL, tl_userdata);
    }
}

FISKTA_API enum FisktaErr fiskta_error_code(void)
{
    return tl_err;
}

FISKTA_API i32 fiskta_error_position(void)
{
    return tl_position;
}

FISKTA_API const char* fiskta_error_message(void)
{
    return tl_message[0] != '\0' ? tl_message : NULL;
}

FISKTA_API void fiskta_set_error_handler(FisktaErrorCallback callback, void* userdata)
{
    tl_callback = callback;
    tl_userdata = userdata;
}

// Sentinel: means "no saved FisktaVM yet"
#define VM_CURSOR_UNSET ((i64) - 1)

/****************************
 * REGEX BUDGET CALCULATION *
 ****************************/
// Default work budget: max thread enqueues per regex search
//
// This limits "step count explosion" - patterns like ((X?){50}){50} that don't
// blow out thread_cap (width) but burn massive CPU exploring state variations.
//
// 50M enqueues = room for legitimate searches over large files while catching
// adversarial nested quantifiers that would spin for seconds. Pathological patterns
// hit this limit in ~0.5-1s on modern CPU, well below the 2s global timeout.
#define REGEX_WORK_BUDGET_DEFAULT (50 * 1000 * 1000)

// Compute thread capacity from total budget and maximum seen table requirement.
// Returns 0 if budget is insufficient (caller should fail with FISKTA_E_CAPACITY).
static int compute_thread_cap_from_budget(size_t total_budget, size_t max_seen_bytes)
{
    // We need 2 seen tables (curr + next)
    size_t seen_total = max_seen_bytes * 2;

    if (seen_total >= total_budget) {
        return 0; // Budget too small for even the seen tables
    }

    size_t thread_budget = total_budget - seen_total;

    // Two thread lists (curr + next), each entry a ReThread
    size_t thread_bytes_total = sizeof(ReThread) * 2;
    int thread_cap = (int)(thread_budget / thread_bytes_total);

    if (thread_cap < MIN_THREAD_CAP) {
        return 0; // Not enough budget for minimum viable threads
    }

    return thread_cap;
}

typedef struct {
    bool has_regex;
    size_t search_buf_cap;
    size_t ops_bytes;
    size_t clauses_bytes;
    size_t str_pool_bytes;
    size_t offset_pool_bytes;
    size_t re_prog_bytes;
    size_t re_ins_bytes;
    size_t re_cls_bytes;
    size_t regex_seen_bytes_each;
    int regex_thread_cap_alloc;
    size_t regex_thread_bytes;
    size_t ranges_bytes;
    size_t labels_bytes;
    size_t inline_bytes;
} BuildLayout;

static int align_or_fail(size_t x, size_t align, size_t* out);

static enum FisktaErr compute_build_layout(const ParsePlan* plan, size_t regex_budget, BuildLayout* out)
{
    size_t raw_seen_bytes = 0;
    size_t seen_total = 0;

    if (!plan || !out) {
        return FISKTA_E_PARSE;
    }

    memset(out, 0, sizeof(*out));

    out->search_buf_cap = (FW_WIN > (BK_BLK + OVERLAP_MAX)) ? (size_t)FW_WIN : (size_t)(BK_BLK + OVERLAP_MAX);
    out->ops_bytes = (size_t)plan->total_ops * sizeof(FisktaOp);
    out->clauses_bytes = (size_t)plan->clause_count * sizeof(FisktaClause);
    out->str_pool_bytes = plan->needle_bytes;
    out->offset_pool_bytes = (plan->sum_inline_lits > 0) ? (size_t)plan->sum_inline_lits * sizeof(i32) : 0;
    out->re_prog_bytes = (size_t)plan->sum_findr_ops * sizeof(FisktaReProg);
    out->re_ins_bytes = (size_t)plan->re_ins_actual * sizeof(ReInst);
    out->re_cls_bytes = (size_t)plan->re_classes_actual * sizeof(ReClass);
    out->ranges_bytes = (plan->sum_take_ops > 0) ? (size_t)plan->sum_take_ops * sizeof(FisktaRange) : 0;
    out->labels_bytes = (plan->sum_label_ops > 0) ? (size_t)plan->sum_label_ops * sizeof(LabelWrite) : 0;
    out->inline_bytes = (plan->sum_inline_lits > 0) ? (size_t)plan->sum_inline_lits * FISKTA_MAX_INLINE_LIT : 0;
    out->has_regex = plan->sum_findr_ops > 0;

    if (!out->has_regex) {
        return FISKTA_E_OK;
    }

    raw_seen_bytes = plan->re_seen_bytes_max;
    if (raw_seen_bytes == 0) {
        error_set(FISKTA_E_OOM, -1, "regex preflight produced zero seen-table estimate");
        return FISKTA_E_OOM;
    }
    if (align_or_fail(raw_seen_bytes, alignof(u32), &out->regex_seen_bytes_each) != 0) {
        return FISKTA_E_OOM;
    }
    if (add_overflow(out->regex_seen_bytes_each, out->regex_seen_bytes_each, &seen_total)) {
        error_set(FISKTA_E_OOM, -1, "regex seen-table total overflow");
        return FISKTA_E_OOM;
    }

    out->regex_thread_cap_alloc = compute_thread_cap_from_budget(regex_budget, out->regex_seen_bytes_each);
    if (out->regex_thread_cap_alloc == 0) {
        if (seen_total >= regex_budget) {
            error_set(FISKTA_E_CAPACITY, -1,
                "regex estimate requires %zu bytes for seen tables, exceeding budget of %zu bytes",
                seen_total, regex_budget);
        } else {
            error_set(FISKTA_E_CAPACITY, -1,
                "regex budget of %zu bytes leaves fewer than %d NFA threads",
                regex_budget, MIN_THREAD_CAP);
        }
        return FISKTA_E_CAPACITY;
    }

    out->regex_thread_bytes = (size_t)out->regex_thread_cap_alloc * sizeof(ReThread);
    return FISKTA_E_OK;
}

// Pointers to every arena slice. Absent slices (e.g. regex buffers when the
// program has no regex) stay NULL.
typedef struct {
    unsigned char* search_buf;
    FisktaClause* clauses;
    FisktaOp* ops;
    char* str_pool;
    ReThread* re_curr_thr;
    ReThread* re_next_thr;
    unsigned char* seen_curr;
    unsigned char* seen_next;
    FisktaReProg* re_progs;
    ReInst* re_ins;
    ReClass* re_cls;
    i32* offset_pool;
    FisktaRange* clause_ranges;
    LabelWrite* clause_labels;
    char* clause_inline;
} ArenaSlices;

// Single source of truth for the arena layout. fiskta_program_requirements()
// runs it on a measuring arena (NULL base, unbounded cap) to size the block;
// fiskta_build_program() runs it on the caller's block. Same order, same
// alignment, so the measured size is exact.
//
// The first reservation aligns the start to max_align_t, so the layout after it
// is independent of the caller's block alignment; arena_bytes_for_layout()
// adds the worst-case padding for that first step.
static bool carve_arena(Arena* a, const BuildLayout* L, ArenaSlices* out)
{
    bool ok = arena_reserve(a, 0, alignof(max_align_t), NULL);
    memset(out, 0, sizeof(*out));

#define CARVE(field, nbytes, type)                                          \
    do {                                                                    \
        size_t off_;                                                        \
        if (ok && arena_reserve(a, (nbytes), alignof(type), &off_)) {       \
            out->field = a->base ? (void*)(a->base + off_) : NULL;          \
        } else {                                                            \
            ok = false;                                                     \
        }                                                                   \
    } while (0)

    CARVE(search_buf, L->search_buf_cap, unsigned char);
    CARVE(clauses, L->clauses_bytes, FisktaClause);
    CARVE(ops, L->ops_bytes, FisktaOp);
    CARVE(str_pool, L->str_pool_bytes, char);
    if (L->has_regex) {
        CARVE(re_curr_thr, L->regex_thread_bytes, ReThread);
        CARVE(re_next_thr, L->regex_thread_bytes, ReThread);
        CARVE(seen_curr, L->regex_seen_bytes_each, u32);
        CARVE(seen_next, L->regex_seen_bytes_each, u32);
        CARVE(re_progs, L->re_prog_bytes, FisktaReProg);
        CARVE(re_ins, L->re_ins_bytes, ReInst);
        CARVE(re_cls, L->re_cls_bytes, ReClass);
    }
    if (L->offset_pool_bytes > 0) {
        CARVE(offset_pool, L->offset_pool_bytes, i32);
    }
    if (L->ranges_bytes > 0) {
        CARVE(clause_ranges, L->ranges_bytes, FisktaRange);
    }
    if (L->labels_bytes > 0) {
        CARVE(clause_labels, L->labels_bytes, LabelWrite);
    }
    if (L->inline_bytes > 0) {
        CARVE(clause_inline, L->inline_bytes, char);
    }
#undef CARVE
    return ok;
}

// Exact arena size for a layout, valid for a block of any alignment.
static bool arena_bytes_for_layout(const BuildLayout* L, size_t* out)
{
    Arena measure;
    ArenaSlices unused;
    arena_init(&measure, NULL, SIZE_MAX);
    if (!carve_arena(&measure, L, &unused)) {
        return false;
    }
    return add_overflow(measure.off, alignof(max_align_t) - 1, out) == 0;
}

// Iteration result status
typedef enum {
    ITER_OK,
    ITER_PROGRAM_FAIL,
    ITER_IO_ERROR,
    ITER_RESOURCE_ERROR,
    ITER_CAPACITY_ERROR
} IterStatus;

typedef struct {
    IterStatus status;
    enum FisktaErr last_err;
    i32 emitted_ranges;
} IterResult;

// Loop state (internal to runtime)
typedef struct {
    bool enabled;
    i32 loop_ms, idle_timeout_ms, exec_timeout_ms;
    u64 t0_ms, last_activity_ms;
    i64 last_size; // last observed file size
    FisktaVM vm; // Continue loop state (vm.cursor == VM_CURSOR_UNSET => none)
    IterResult last_result;
    int exit_code;
    int exit_reason; // 0 normal, 2 exec timeout
} LoopState;

/****************************************
 * ERROR HANDLING AND EXIT CODE MAPPING *
 ****************************************/
// Map internal errors to CLI exit codes
static int err_to_exit_code(enum FisktaErr e)
{
    switch (e) {
    case FISKTA_E_OK:
        return FISKTA_EXIT_OK;
    case FISKTA_E_PARSE:
    case FISKTA_E_BAD_NEEDLE:
    case FISKTA_E_BAD_HEX:
    case FISKTA_E_LABEL_FMT:
        return FISKTA_EXIT_PARSE;
    case FISKTA_E_IO:
        return FISKTA_EXIT_IO;
    case FISKTA_E_CAPACITY:
        return FISKTA_EXIT_CAPACITY;
    case FISKTA_E_OOM:
        return FISKTA_EXIT_RESOURCE;
    case FISKTA_E_LOC_RESOLVE:
    case FISKTA_E_NO_MATCH:
    case FISKTA_E_FAIL_OP:
    case FISKTA_E_LABEL_EXISTS:
        return FISKTA_EXIT_PROGRAM_FAIL;
    default:
        return FISKTA_EXIT_PROGRAM_FAIL;
    }
}

FISKTA_API const char* fiskta_err_str(enum FisktaErr e)
{
    switch (e) {
    case FISKTA_E_OK:
        return "ok";
    case FISKTA_E_PARSE:
        return "parse error";
    case FISKTA_E_BAD_NEEDLE:
        return "empty needle";
    case FISKTA_E_BAD_HEX:
        return "invalid hex string";
    case FISKTA_E_LOC_RESOLVE:
        return "location not resolvable";
    case FISKTA_E_NO_MATCH:
        return "no match in window";
    case FISKTA_E_FAIL_OP:
        return "fail operation";
    case FISKTA_E_LABEL_FMT:
        return "bad label (A-Z0-9_-; first A-Z; max 15)";
    case FISKTA_E_LABEL_EXISTS:
        return "label already set";
    case FISKTA_E_IO:
        return "I/O error";
    case FISKTA_E_CAPACITY:
        return "buffer capacity exceeded";
    case FISKTA_E_OOM:
        return "out of memory";
    default:
        return "unknown error";
    }
}

FISKTA_API const char* fiskta_version(void)
{
    return FISKTA_VERSION;
}

FISKTA_API void fiskta_abi_version(int* major, int* minor)
{
    if (major) {
        *major = FISKTA_ABI_MAJOR;
    }
    if (minor) {
        *minor = FISKTA_ABI_MINOR;
    }
}

static enum FisktaErr emit_output(const void* data, size_t len, const FisktaRuntimeConfig* cfg)
{
    if (cfg && cfg->output_callback) {
        cfg->output_callback(data, len, cfg->output_userdata);
        return FISKTA_E_OK;
    }

    if (fwrite(data, 1, len, stdout) != len) {
        return FISKTA_E_IO;
    }
    return FISKTA_E_OK;
}

// Align a size value, returning non-zero on failure without exiting.
static int align_or_fail(size_t x, size_t align, size_t* out)
{
    size_t aligned = safe_align(x, align);
    if (aligned == SIZE_MAX) {
        error_set(FISKTA_E_OOM, -1, "arena alignment overflow");
        return -1;
    }
    *out = aligned;
    return 0;
}

/********************
 * PLATFORM HELPERS *
 ********************/
static u64 now_millis(void)
{
#ifdef _WIN32
    return (u64)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000ULL + (u64)ts.tv_nsec / 1000000ULL;
#endif
}

static void refresh_file_size(File* io)
{
    if (!io) {
        return;
    }

    if (io->mode == FILE_MODE_MEMORY) {
        // Memory buffers have fixed size
        return;
    }

    if (!io->disk.f) {
        return;
    }

    int fd = fileno(io->disk.f);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        // Regular file: update size and invalidate only affected cache entries
        io_set_size(io, (i64)st.st_size);
    }
}

/******************************
 * LOOP ORCHESTRATION HELPERS *
 ******************************/
static void loop_init(LoopState* state, const FisktaRuntimeConfig* config)
{
    if (!state || !config) {
        return;
    }

    memset(state, 0, sizeof *state);
    state->enabled = config->loop_enabled;
    state->loop_ms = config->loop_ms;
    if (config->idle_timeout_ms < 0) {
        state->idle_timeout_ms = -1;
    } else if (config->idle_timeout_ms > 0 || config->has_idle_timeout) {
        state->idle_timeout_ms = config->idle_timeout_ms;
    } else {
        state->idle_timeout_ms = -1;
    }
    if (config->exec_timeout_ms < 0) {
        state->exec_timeout_ms = -1;
    } else if (config->exec_timeout_ms > 0 || config->has_exec_timeout) {
        state->exec_timeout_ms = config->exec_timeout_ms;
    } else {
        state->exec_timeout_ms = -1;
    }
    state->t0_ms = state->last_activity_ms = now_millis();
    state->exit_code = FISKTA_EXIT_OK;
    state->exit_reason = 0;
    state->last_result = (IterResult) {
        .status = ITER_OK,
        .last_err = FISKTA_E_OK,
        .emitted_ranges = 0
    };

    // Initialize last_size to -1 so first iteration sees file as "changed"
    state->last_size = -1;

    state->vm.cursor = VM_CURSOR_UNSET;
    for (i32 i = 0; i < FISKTA_MAX_LABELS; i++) {
        state->vm.label_pos[i] = -1;
    }
}

static void loop_compute_window(LoopState* state, File* io, i64* lo, i64* hi, bool* out_size_changed)
{
    (void)out_size_changed; // unused in continue-only mode
    refresh_file_size(io);
    i64 size = io_size(io);
    if (size != state->last_size) {
        state->last_size = size;
        state->last_activity_ms = now_millis(); // data arrived/truncated
    }
    *hi = size;

    // Continue mode: resume from cursor (or 0 if unset)
    if (state->vm.cursor != VM_CURSOR_UNSET) {
        *lo = clamp64(state->vm.cursor, 0, size);
    } else {
        *lo = 0;
    }
    if (*lo > *hi) {
        *lo = *hi; // truncation safety
    }
}

static int cap_sleep_for_deadlines(const LoopState* state, int requested_ms, bool include_idle)
{
    if (requested_ms <= 0) {
        return 0;
    }
    u64 now = now_millis();
    u64 cap = (u64)requested_ms;
    if (state->exec_timeout_ms >= 0) {
        u64 elapsed = now - state->t0_ms;
        if (elapsed >= (u64)state->exec_timeout_ms) {
            return 0;
        }
        u64 rem = (u64)state->exec_timeout_ms - elapsed;
        if (rem < cap) {
            cap = rem;
        }
    }
    if (include_idle && state->idle_timeout_ms >= 0) {
        u64 elapsed = now - state->last_activity_ms;
        if (elapsed >= (u64)state->idle_timeout_ms) {
            return 0;
        }
        u64 rem = (u64)state->idle_timeout_ms - elapsed;
        if (rem < cap) {
            cap = rem;
        }
    }
    return (int)cap;
}

static bool loop_should_wait_or_stop(LoopState* state, bool no_new_data, int* out_exit_reason)
{
    if (out_exit_reason) {
        *out_exit_reason = 0; // default: normal stop
    }
    u64 now = now_millis();
    if (state->exec_timeout_ms >= 0 && now - state->t0_ms >= (u64)state->exec_timeout_ms) {
        if (out_exit_reason) {
            *out_exit_reason = FISKTA_EXIT_TIMEOUT;
        }
        return false; // stop
    }
    if (!state->enabled) {
        return false; // one-shot
    }

    if (no_new_data) {
        if (state->idle_timeout_ms >= 0 && now - state->last_activity_ms >= (u64)state->idle_timeout_ms) {
            if (out_exit_reason) {
                *out_exit_reason = 0; // normal (idle)
            }
            return false; // stop
        }
        // Avoid 100% CPU busy-spin when loop_ms == 0, and never sleep past
        // remaining idle or execution deadlines.
        int base_ms = state->loop_ms > 0 ? state->loop_ms : 10;
        int wait_ms = cap_sleep_for_deadlines(state, base_ms, /*include_idle=*/true);
        if (wait_ms > 0) {
            sleep_msec(wait_ms);
        }
        return true; // wait & continue
    }
    return false; // have work, go execute
}

static void loop_commit(LoopState* state, i64 data_hi, IterResult result, bool ignore_fail)
{
    (void)data_hi; // unused in continue-only mode
    state->last_result = result;

    switch (result.status) {
    case ITER_OK:
        // success: mark activity
        state->last_activity_ms = now_millis();
        state->exit_code = FISKTA_EXIT_OK;
        break;
    case ITER_PROGRAM_FAIL:
        if (ignore_fail && state->enabled) {
            // treat as success to keep looping
            state->last_result.status = ITER_OK;
            state->last_result.last_err = FISKTA_E_OK;
            state->last_result.emitted_ranges = 0;
            state->exit_code = FISKTA_EXIT_OK;
        } else {
            state->exit_code = FISKTA_EXIT_PROGRAM_FAIL; // program failed (no clause succeeded)
        }
        break;
    case ITER_IO_ERROR:
        state->exit_code = FISKTA_EXIT_IO;
        break;
    case ITER_RESOURCE_ERROR:
        state->exit_code = FISKTA_EXIT_RESOURCE;
        break;
    case ITER_CAPACITY_ERROR:
        state->exit_code = FISKTA_EXIT_CAPACITY;
        break;
    }
}

/*********************
 * PROGRAM ITERATION *
 *********************/
static IterResult execute_program_iteration(const FisktaProgram* prg, File* io,
    RegexScratch* re_scratch, FisktaVM* vm,
    FisktaRange* clause_ranges, LabelWrite* clause_labels,
    char* clause_inline, i32 inline_slots_total,
    i64 data_lo, i64 data_hi, const FisktaRuntimeConfig* cfg)
{
    FisktaVM local_vm;
    FisktaVM* vm_exec = vm ? vm : &local_vm;
    if (!vm) {
        memset(vm_exec, 0, sizeof(*vm_exec));
        for (i32 i = 0; i < FISKTA_MAX_LABELS; i++) {
            vm_exec->label_pos[i] = -1;
        }
    }

    i64 lo = clamp64(data_lo, 0, io_size(io));
    i64 hi = clamp64(data_hi, 0, io_size(io));
    if (vm_exec->cursor < lo) {
        vm_exec->cursor = lo;
    }
    if (vm_exec->cursor > hi) {
        vm_exec->cursor = hi;
    }
    vm_exec->view.active = true;
    vm_exec->view.lo = lo;
    vm_exec->view.hi = hi;
    vm_exec->last_match.valid = false;

    bool any_success = false;
    enum FisktaErr last_err = FISKTA_E_OK;
    IterResult iter_result = {
        .status = ITER_OK,
        .last_err = FISKTA_E_OK,
        .emitted_ranges = 0
    };

    StagedResult result;
    char* inline_cursor = clause_inline;
    char* inline_end = NULL;
    if (clause_inline && inline_slots_total > 0) {
        inline_end = clause_inline + (size_t)inline_slots_total * FISKTA_MAX_INLINE_LIT;
    }

    for (i32 ci = 0; ci < prg->clause_count; ++ci) {
        i32 rc = 0;
        i32 lc = 0;
        i32 ic = 0;
        clause_caps(&prg->clauses[ci], &rc, &lc, &ic);
        FisktaRange* r_tmp = (rc > 0) ? clause_ranges : NULL;
        LabelWrite* lw_tmp = (lc > 0) ? clause_labels : NULL;
        char* inline_tmp = NULL;
        if (ic > 0) {
            if (!inline_cursor || !inline_end || inline_cursor + (size_t)ic * FISKTA_MAX_INLINE_LIT > inline_end) {
                iter_result.status = ITER_CAPACITY_ERROR;
                iter_result.last_err = FISKTA_E_CAPACITY;
                return iter_result;
            }
            inline_tmp = inline_cursor;
            inline_cursor += (size_t)ic * FISKTA_MAX_INLINE_LIT;
        }

        enum FisktaErr e = stage_clause(&prg->clauses[ci], io, re_scratch, vm_exec,
            r_tmp, rc, lw_tmp, lc,
            inline_tmp, ic,
            &result);
        if (e == FISKTA_E_OK) {
            // Commit staged ranges to stdout / file as appropriate
            for (i32 i = 0; i < result.range_count; i++) {
                const FisktaRange* range = &result.ranges[i];
                if (range->kind == FISKTA_RANGE_FILE) {
                    i64 start = range->file.start;
                    i64 end = range->file.end;
                    if (start < end) {
                        if (start < 0 || end > io->size) {
                            e = FISKTA_E_IO;
                            break;
                        }
                        i64 offset = start;
                        i64 remaining = end - start;
                        while (remaining > 0) {
                            size_t chunk_size = ((u64)remaining > (u64)SIZE_MAX) ? SIZE_MAX : (size_t)remaining;
                            if (io->mode == FILE_MODE_DISK && chunk_size > io->buf_cap) {
                                chunk_size = io->buf_cap;
                            }
                            const unsigned char* chunk_ptr = NULL;
                            size_t n = 0;
                            e = io_view_at(io, offset, 1, chunk_size, &chunk_ptr, &n);
                            if (e != FISKTA_E_OK) {
                                break;
                            }
                            if (n == 0) {
                                break;
                            }
                            e = emit_output(chunk_ptr, n, cfg);
                            if (e != FISKTA_E_OK) {
                                break;
                            }
                            offset += (i64)n;
                            remaining -= (i64)n;
                        }
                    }
                } else {
                    e = emit_output(range->lit.bytes, (size_t)range->lit.len, cfg);
                }
                if (e != FISKTA_E_OK) {
                    break;
                }
                iter_result.emitted_ranges++;
            }
            if (e == FISKTA_E_OK) {
                // Commit staged FisktaVM state now that I/O succeeded
                commit_labels(vm_exec, result.label_writes, result.label_count);
                vm_exec->cursor = result.staged_vm.cursor;
                vm_exec->last_match = result.staged_vm.last_match;
                vm_exec->view = result.staged_vm.view;
                any_success = true;
            }
        }

        if (e == FISKTA_E_OK) {
            if (prg->clauses[ci].link == FISKTA_LINK_OR) {
                // Skip remaining alternatives in this OR-chain once one succeeds
                while (ci + 1 < prg->clause_count && prg->clauses[ci].link == FISKTA_LINK_OR) {
                    ci++;
                }
            }
        } else {
            last_err = e;
            if (e == FISKTA_E_IO) {
                iter_result.status = ITER_IO_ERROR;
                iter_result.last_err = FISKTA_E_IO;
                break;
            }
            if (e == FISKTA_E_OOM) {
                iter_result.status = ITER_RESOURCE_ERROR;
                iter_result.last_err = e;
                break;
            }
            if (e == FISKTA_E_CAPACITY) {
                iter_result.status = ITER_CAPACITY_ERROR;
                iter_result.last_err = e;
                break;
            }
        }
    }

    if (iter_result.status == ITER_IO_ERROR || iter_result.status == ITER_RESOURCE_ERROR || iter_result.status == ITER_CAPACITY_ERROR) {
        return iter_result;
    }
    if (any_success) {
        iter_result.status = ITER_OK;
        iter_result.last_err = FISKTA_E_OK;
    } else {
        iter_result.status = ITER_PROGRAM_FAIL;
        iter_result.last_err = (last_err != FISKTA_E_OK) ? last_err : FISKTA_E_FAIL_OP;
    }
    return iter_result;
}

/***************************************************
 * RESOURCE REQUIREMENTS QUERY (PRE-FLIGHT SIZING) *
 ***************************************************/
FISKTA_API int fiskta_program_requirements(i32 token_count, const FisktaString* tokens,
    const FisktaBuildOptions* options,
    FisktaRuntimeRequirements* out)
{
    error_clear();

    if (!tokens || !out) {
        return FISKTA_EXIT_PARSE;
    }

    memset(out, 0, sizeof(*out));

    // Apply defaults if options is NULL or fields are zero
    size_t regex_budget = FISKTA_REGEX_BUDGET_DEFAULT;

    if (options && options->regex_budget_bytes > 0) {
        regex_budget = options->regex_budget_bytes;
    }

    /*******************************************************
     * PHASE 1: PREFLIGHT PARSE                            *
     * Analyze operations to determine memory requirements *
     *******************************************************/
    ParsePlan plan = (ParsePlan) { 0 };
    const char* path = NULL;
    enum FisktaErr e = parse_preflight(token_count, tokens, NULL, &plan, &path);
    if (e != FISKTA_E_OK) {
        return err_to_exit_code(e);
    }

    /*********************************************************
     * PHASE 2: COMPUTE SIZES                                *
     * Calculate total memory needed for all data structures *
     *********************************************************/
    BuildLayout layout;
    e = compute_build_layout(&plan, regex_budget, &layout);
    if (e != FISKTA_E_OK) {
        return err_to_exit_code(e);
    }

    out->search_buf_cap = layout.search_buf_cap;
    out->regex_thread_cap_max = (size_t)layout.regex_thread_cap_alloc;
    out->regex_seen_bytes_max = layout.regex_seen_bytes_each;
    out->staging_bytes = layout.ranges_bytes + layout.labels_bytes + layout.inline_bytes;
    out->ops_bytes = layout.ops_bytes;
    out->clauses_bytes = layout.clauses_bytes;
    out->regex_prog_bytes = layout.re_prog_bytes;
    out->regex_ins_bytes = layout.re_ins_bytes;
    out->regex_cls_bytes = layout.re_cls_bytes;
    out->str_pool_bytes = layout.str_pool_bytes;

    /**************************************************
     * PHASE 3: EXACT ARENA SIZE (SAME CARVE AS BUILD) *
     **************************************************/
    size_t total = 0;
    if (!arena_bytes_for_layout(&layout, &total)) {
        error_set(FISKTA_E_OOM, -1, "arena size overflow");
        return FISKTA_EXIT_RESOURCE;
    }

    out->arena_bytes = total;
    return FISKTA_EXIT_OK;
}

/**************************************
 * BUILD PROGRAM (COMPILE-TIME PHASE) *
 **************************************/
// Build program using caller-provided arena
FISKTA_API int fiskta_build_program(i32 token_count, const FisktaString* tokens,
    const FisktaBuildOptions* options,
    FisktaProgram* prog_out,
    void* arena_block, size_t arena_size,
    FisktaRuntimeBuffers* buffers_out)
{
    error_clear();

    if (!tokens || !prog_out || !buffers_out || !arena_block) {
        return FISKTA_EXIT_PARSE;
    }

    memset(prog_out, 0, sizeof(*prog_out));
    memset(buffers_out, 0, sizeof(*buffers_out));

    // Apply defaults if options is NULL or fields are zero
    size_t regex_budget = FISKTA_REGEX_BUDGET_DEFAULT;
    u64 work_budget = REGEX_WORK_BUDGET_DEFAULT;

    if (options) {
        if (options->regex_budget_bytes > 0) {
            regex_budget = options->regex_budget_bytes;
        }
        if (options->regex_work_budget > 0) {
            work_budget = options->regex_work_budget;
        }
    }

    /****************************
     * PHASE 1: PREFLIGHT PARSE *
     ****************************/
    ParsePlan plan = (ParsePlan) { 0 };
    const char* path = NULL;
    enum FisktaErr e = parse_preflight(token_count, tokens, NULL, &plan, &path);
    if (e != FISKTA_E_OK) {
        return err_to_exit_code(e);
    }

    /************************************************************
     * PHASE 2: COMPUTE SIZES (TO VERIFY ARENA IS LARGE ENOUGH) *
     ************************************************************/
    BuildLayout layout;
    e = compute_build_layout(&plan, regex_budget, &layout);
    if (e != FISKTA_E_OK) {
        return err_to_exit_code(e);
    }

    /*********************************************
     * PHASE 3: CARVE SLICES FROM PROVIDED ARENA *
     *********************************************/
    Arena arena;
    arena_init(&arena, arena_block, arena_size);
    ArenaSlices sl;
    if (!carve_arena(&arena, &layout, &sl)) {
        size_t need = 0;
        if (arena_bytes_for_layout(&layout, &need)) {
            error_set(FISKTA_E_OOM, -1, "arena too small: need %zu bytes, got %zu", need, arena_size);
        } else {
            error_set(FISKTA_E_OOM, -1, "arena size overflow");
        }
        return FISKTA_EXIT_RESOURCE;
    }
    unsigned char* search_buf = sl.search_buf;
    FisktaClause* clauses_buf = sl.clauses;
    FisktaOp* ops_buf = sl.ops;
    char* str_pool = sl.str_pool;
    ReThread* re_curr_thr = sl.re_curr_thr;
    ReThread* re_next_thr = sl.re_next_thr;
    unsigned char* seen_curr = sl.seen_curr;
    unsigned char* seen_next = sl.seen_next;
    FisktaReProg* re_progs = sl.re_progs;
    ReInst* re_ins = sl.re_ins;
    ReClass* re_cls = sl.re_cls;
    i32* offset_pool = sl.offset_pool;
    FisktaRange* clause_ranges = sl.clause_ranges;
    LabelWrite* clause_labels = sl.clause_labels;
    char* clause_inline = sl.clause_inline;

    /**************************************************
     * PHASE 4: BUILD PROGRAM                        *
     **************************************************/
    e = parse_build(token_count, tokens, NULL, prog_out, &path,
        clauses_buf, (size_t)plan.clause_count,
        ops_buf, (size_t)plan.total_ops,
        str_pool, layout.str_pool_bytes,
        offset_pool, (size_t)plan.sum_inline_lits);
    if (e != FISKTA_E_OK) {
        return err_to_exit_code(e);
    }
    if (prog_out->clause_count == 0) {
        error_set(FISKTA_E_PARSE, -1, "no operations parsed");
        return FISKTA_EXIT_PARSE;
    }

    // Compile all regex patterns upfront
    i32 re_prog_idx = 0;
    i32 re_ins_idx = 0;
    i32 re_cls_idx = 0;
    for (i32 ci = 0; ci < prog_out->clause_count; ++ci) {
        FisktaClause* clause = &prog_out->clauses[ci];
        for (i32 i = 0; i < clause->op_count; ++i) {
            FisktaOp* op = &clause->ops[i];
            if (op->kind == FISKTA_OP_FIND_RE) {
                FisktaReProg* prog = &re_progs[re_prog_idx++];
                enum FisktaErr err = re_compile_into(op->u.find_re.pattern, prog,
                    re_ins, (i32)(layout.re_ins_bytes / sizeof(ReInst)), &re_ins_idx,
                    re_cls, (i32)(layout.re_cls_bytes / sizeof(ReClass)), &re_cls_idx);
                if (err != FISKTA_E_OK) {
                    return err_to_exit_code(err);
                }
                op->u.find_re.prog = prog;
            } else if (op->kind == FISKTA_OP_TAKE_UNTIL_RE) {
                FisktaReProg* prog = &re_progs[re_prog_idx++];
                enum FisktaErr err = re_compile_into(op->u.take_until_re.pattern, prog,
                    re_ins, (i32)(layout.re_ins_bytes / sizeof(ReInst)), &re_ins_idx,
                    re_cls, (i32)(layout.re_cls_bytes / sizeof(ReClass)), &re_cls_idx);
                if (err != FISKTA_E_OK) {
                    return err_to_exit_code(err);
                }
                op->u.take_until_re.prog = prog;
            }
        }
    }

    // Compute actual regex budget split based on compiled patterns
    size_t max_seen_bytes = 0;
    for (i32 pi = 0; pi < re_prog_idx; ++pi) {
        ReProgRequirements req;
        regex_prog_requirements(&re_progs[pi], &req);
        if (req.seen_bytes > max_seen_bytes) {
            max_seen_bytes = req.seen_bytes;
        }
    }

    int actual_thread_cap = 0;
    if (re_prog_idx > 0) {
        actual_thread_cap = compute_thread_cap_from_budget(regex_budget, max_seen_bytes);
        if (actual_thread_cap == 0) {
            error_set(FISKTA_E_CAPACITY, -1,
                "regex patterns require %zu bytes for seen tables, exceeding budget of %zu bytes",
                max_seen_bytes * 2, regex_budget);
            return FISKTA_EXIT_CAPACITY;
        }
        if (actual_thread_cap > layout.regex_thread_cap_alloc) {
            actual_thread_cap = layout.regex_thread_cap_alloc;
        }
    }
    const size_t actual_seen_bytes = max_seen_bytes;

    // Fill FisktaRuntimeBuffers with buffers from PROVIDED arena
    buffers_out->search_buf = search_buf;
    buffers_out->search_buf_cap = layout.search_buf_cap;
    buffers_out->regex = (RegexScratch){
        .curr = re_curr_thr,
        .next = re_next_thr,
        .cap = actual_thread_cap,
        .work_budget = work_budget,
        .seen_curr = seen_curr,
        .seen_next = seen_next,
        .seen_bytes = actual_seen_bytes,
    };
    buffers_out->clause_ranges = clause_ranges;
    buffers_out->clause_labels = clause_labels;
    buffers_out->clause_inline = clause_inline;
    buffers_out->sum_inline_lits = plan.sum_inline_lits;
    buffers_out->arena_block = arena_block;
    buffers_out->arena_size = arena_size;

    return FISKTA_EXIT_OK;
}

/***********************************
 * EXECUTE PROGRAM (RUNTIME PHASE) *
 ***********************************/
static int run_loop(const FisktaProgram* prog, File* io,
    FisktaRuntimeBuffers* buffers,
    const FisktaRuntimeConfig* config)
{
    LoopState loop_state;
    loop_init(&loop_state, config);

    for (;;) {
        // Handle --for timeout even if no iteration has executed yet
        int reason = 0;
        (void)loop_should_wait_or_stop(&loop_state, /*no_new_data=*/false, &reason);
        if (reason == FISKTA_EXIT_TIMEOUT) {
            loop_state.exit_reason = reason;
            break;
        }

        i64 lo;
        i64 hi;
        loop_compute_window(&loop_state, io, &lo, &hi, NULL);

        // Detect idle condition: empty window [lo, hi)
        bool no_new_data = (lo >= hi);

        // Handle idle timeout if enabled and no new data
        if (loop_state.enabled && no_new_data) {
            if (loop_state.idle_timeout_ms == 0) {
                // -u 0: exit immediately on idle
                loop_state.exit_reason = 0;
                break;
            }
            if (loop_state.idle_timeout_ms > 0) {
                // Flush any buffered output before sleeping on idle
                if (!config->output_callback && fflush(stdout) != 0) {
                    error_set(FISKTA_E_IO, -1, "write error on stdout");
                    loop_state.exit_code = FISKTA_EXIT_IO;
                    break;
                }
                // -u <positive>: wait or stop based on timeout
                reason = 0;
                if (loop_should_wait_or_stop(&loop_state, /*no_new_data=*/true, &reason)) {
                    io_invalidate_cache(io);
                    continue; // just slept; try again
                }
                loop_state.exit_reason = reason; // 0 => idle stop, FISKTA_EXIT_TIMEOUT => exec timeout
                break;
            }
        }

        // Continue mode: pass saved FisktaVM to preserve cursor and labels
        IterResult iteration = execute_program_iteration(prog, io, &buffers->regex,
            &loop_state.vm,
            buffers->clause_ranges, buffers->clause_labels,
            buffers->clause_inline, buffers->sum_inline_lits,
            lo, hi, config);

        loop_commit(&loop_state, hi, iteration, config->ignore_loop_failures);

        bool will_stop = !loop_state.enabled || loop_state.exit_code != 0;
        if (!config->output_callback && (will_stop || loop_state.loop_ms > 0)) {
            if (fflush(stdout) != 0) {
                error_set(FISKTA_E_IO, -1, "write error on stdout");
                loop_state.exit_code = FISKTA_EXIT_IO;
                break;
            }
        }

        if (will_stop) {
            break;
        }

        // Throttle between iterations, capped to remaining exec/idle deadlines
        if (loop_state.loop_ms > 0) {
            bool at_eof = (loop_state.vm.cursor >= io_size(io));
            int wait_ms = cap_sleep_for_deadlines(&loop_state, loop_state.loop_ms, /*include_idle=*/at_eof);
            if (wait_ms > 0) {
                sleep_msec(wait_ms);
                io_invalidate_cache(io);
            }
        }
        // Honor --for (exec timeout)
        reason = 0;
        (void)loop_should_wait_or_stop(&loop_state, /*no_new_data=*/false, &reason);
        if ((loop_state.exit_reason = reason) != 0) {
            break;
        }
    }

    if (!config->output_callback && loop_state.exit_code == 0 && fflush(stdout) != 0) {
        error_set(FISKTA_E_IO, -1, "write error on stdout");
        loop_state.exit_code = FISKTA_EXIT_IO;
    }

    if (loop_state.exit_code) {
        return loop_state.exit_code;
    }
    if (loop_state.exit_reason == FISKTA_EXIT_TIMEOUT) {
        return FISKTA_EXIT_TIMEOUT;
    }

    // Otherwise evaluate last iteration outcome
    switch (loop_state.last_result.status) {
    case ITER_OK:
        return FISKTA_EXIT_OK;
    case ITER_IO_ERROR:
        return FISKTA_EXIT_IO;
    case ITER_RESOURCE_ERROR:
        return FISKTA_EXIT_RESOURCE;
    case ITER_CAPACITY_ERROR:
        return FISKTA_EXIT_CAPACITY;
    case ITER_PROGRAM_FAIL:
        return FISKTA_EXIT_PROGRAM_FAIL;
    default:
        return FISKTA_EXIT_IO;
    }
}

FISKTA_API int fiskta_runtime_execute(const FisktaProgram* prog,
    const char* file_path,
    FisktaRuntimeBuffers* buffers,
    const FisktaRuntimeConfig* config)
{
    error_clear();

    if (!prog || !file_path || !buffers || !config) {
        return FISKTA_EXIT_PARSE;
    }

    /*********************************************
     * PHASE 6: OPEN FILE I/O                    *
     * Initialize file handle and search buffers *
     *********************************************/
    File io = { 0 };
    enum FisktaErr e = io_open(&io, file_path, buffers->search_buf, buffers->search_buf_cap);
    if (e != FISKTA_E_OK) {
        error_set(e, -1, "failed to open file '%s'", file_path ? file_path : "stdin");
        return err_to_exit_code(e);
    }

    int ret = run_loop(prog, &io, buffers, config);

    io_close(&io);
    return ret;
}

FISKTA_API int fiskta_runtime_execute_buffer(const FisktaProgram* prog,
    const unsigned char* data, size_t len,
    FisktaRuntimeBuffers* buffers,
    const FisktaRuntimeConfig* config)
{
    error_clear();

    if (!prog || !data || !buffers || !config) {
        return FISKTA_EXIT_PARSE;
    }

    File io = { 0 };
    enum FisktaErr e = io_open_buffer(&io, data, len, buffers->search_buf, buffers->search_buf_cap);
    if (e != FISKTA_E_OK) {
        error_set(e, -1, "failed to open buffer");
        return err_to_exit_code(e);
    }

    int ret = run_loop(prog, &io, buffers, config);

    io_close(&io);
    return ret;
}
