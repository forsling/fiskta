// fileio.h
//
// File I/O primitives and navigation for fiskta.
// Provides buffered file access, line indexing (LRU-cached), and UTF-8 navigation.
// Does NOT perform pattern matching - that's handled by search_literal and regex_vm.
//
// File ownership:
//  - owns FILE* f
//  - does NOT own search scratch; caller supplies buffer via io_open()
//  - contains line index cache
//  - valid from io_open() to io_close(), not thread-safe

#pragma once
#include "fiskta_types.h"
#include <stdio.h>

// Search direction for pattern matching (forward/backward)
enum Dir {
    DIR_FWD = +1,
    DIR_BWD = -1
};

// Search buffer size constants (needed for allocation sizing)
//
// These macros control chunked file scanning behavior in literal_search_window()
// and regex_search_window().
// They are part of the capacity model and must match the expectations in
// FisktaRuntimeRequirements.search_buf_cap.
//
// Embedders may override via -DFISKTA_FW_WIN=... etc, but must ensure
// program_requirements() is called after any changes.
#ifndef FISKTA_FW_WIN
#define FISKTA_FW_WIN (6 * 1024 * 1024)
#endif
#ifndef FISKTA_BK_BLK
#define FISKTA_BK_BLK (3 * 1024 * 1024)
#endif
#ifndef FISKTA_OVERLAP_MIN
#define FISKTA_OVERLAP_MIN (4 * 1024)
#endif
#ifndef FISKTA_OVERLAP_MAX
#define FISKTA_OVERLAP_MAX (64 * 1024)
#endif

enum {
    FW_WIN = FISKTA_FW_WIN,
    BK_BLK = FISKTA_BK_BLK,
    OVERLAP_MIN = FISKTA_OVERLAP_MIN,
    OVERLAP_MAX = FISKTA_OVERLAP_MAX
};

#ifndef FISKTA_IDX_BLOCK
#define FISKTA_IDX_BLOCK (512 * 1024) // 512 KiB index block
#endif
#ifndef FISKTA_IDX_SUB
#define FISKTA_IDX_SUB (2 * 1024) // 2 KiB subchunks
#endif
#ifndef FISKTA_IDX_MAX_BLOCKS
#define FISKTA_IDX_MAX_BLOCKS 16
#endif

// Line indexing constants
enum {
    IDX_BLOCK = FISKTA_IDX_BLOCK,
    IDX_SUB = FISKTA_IDX_SUB,
    IDX_MAX_BLOCKS = FISKTA_IDX_MAX_BLOCKS,
    IDX_SUB_MAX = IDX_BLOCK / IDX_SUB
};

// Line block index structure (internal cache; managed by fileio.c)
typedef struct {
    i64 block_lo; // file offset of block start (aligned to IDX_BLOCK)
    i64 block_hi; // file offset of block end   (<= block_lo + IDX_BLOCK, clipped at EOF)
    i32 sub_count; // number of subchunks = ceil((block_hi - block_lo)/IDX_SUB)
    // For each subchunk, how many LF bytes are in that subchunk.
    // uint16 is enough: max 4096 LFs per 4 KiB. Fixed-size to simplify ownership.
    unsigned short lf_counts[IDX_SUB_MAX];
    u64 gen; // for LRU
    bool in_use;
} LineBlockIdx;

typedef enum {
    FILE_MODE_DISK,
    FILE_MODE_MEMORY
} FileMode;

typedef struct File {
    FileMode mode;
    union {
        struct {
            FILE* f;
            int fd;
        } disk;
        struct {
            const unsigned char* data;
            size_t len;
            i64 pos;
        } mem;
    };
    i64 size;
    // one reusable buffer for searching and read caching
    unsigned char* buf;
    size_t buf_cap; // allocate once, e.g., max(FW_WIN, BK_BLK + OVERLAP_MAX)
    // Valid cached byte range [buf_lo, buf_hi) in `buf` (disk mode only)
    i64 buf_lo;
    i64 buf_hi;

    LineBlockIdx line_idx[IDX_MAX_BLOCKS];
    u64 line_idx_gen;
} File;

// Open using caller-provided search buffer. No dynamic ownership here.
enum FisktaErr io_open(File* io, const char* path,
    unsigned char* search_buf, size_t search_buf_cap);
enum FisktaErr io_open_buffer(File* io, const unsigned char* data, size_t len,
    unsigned char* search_buf, size_t search_buf_cap);
void io_close(File* io);
void io_reset_full(File* io);
void io_invalidate_cache(File* io);
void io_set_size(File* io, i64 new_size);

// Helper to read from a specific offset (abstracts disk vs memory)
enum FisktaErr io_read_at(File* io, i64 offset, unsigned char* dest, size_t requested, size_t* actual_out);

// Zero-copy view of bytes starting at `offset`.
// In memory mode, returns a direct pointer into `mem.data` (up to `max_len`).
// In disk mode, serves from the cached `[buf_lo, buf_hi)` window when at least
// `min_len` bytes are already resident; otherwise refills `buf` with up to `max_len` bytes.
enum FisktaErr io_view_at(File* io, i64 offset, size_t min_len, size_t max_len,
    const unsigned char** ptr_out, size_t* avail_out);

static inline i64 io_size(const File* io) { return io->size; }

// Navigation uses absolute cursor positions, including the upper endpoint.
static inline i64 view_bof(const FisktaView* v) { return (v && v->active) ? v->lo : 0; }
static inline i64 view_eof(const FisktaView* v, const File* io) { return (v && v->active) ? v->hi : io_size(io); }

typedef struct {
    i64 pos;
    bool shortened; // The requested offset ran out of units before it was complete.
} IoStep;

// Snap to the containing line/character, or keep the byte position.
enum FisktaErr io_unit_start(File* io, const FisktaView* view, i64 pos, FisktaUnit unit, i64* out);
// Move from start, reporting an exact hit or a shortened move at either edge.
enum FisktaErr io_step(File* io, const FisktaView* view, i64 start, FisktaUnit unit, i64 delta, IoStep* out);

// Line navigation functions
// IMPORTANT: Both functions return positions AFTER newlines:
// - io_line_start: returns position after the previous '\n' (or 0 if no previous '\n')
// - io_line_end: returns position after the next '\n' (or EOF if no next '\n')
// This means: line content with newline = [line_start, line_end)
enum FisktaErr io_line_start(File* io, i64 pos, i64* out);
enum FisktaErr io_line_end(File* io, i64 pos, i64* out);
enum FisktaErr io_step_lines(File* io, i64 start_line_start, i64 delta, i64* out_line_start);

// UTF-8 character navigation
enum FisktaErr io_prev_char_start(File* io, i64 pos, i64* out_char_start); // snap to start of the char containing/after pos
enum FisktaErr io_step_chars(File* io, i64 start_char_start, i64 delta, i64* out_char_start);
