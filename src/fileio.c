#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "fileio.h"
#include <stdlib.h>
#include <string.h>
#include <sys/types.h> // for off_t

#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
#define fseeko _fseeki64
#define ftello _ftelli64
#endif

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#ifndef FISKTA_STDIN_SPOOL
#define FISKTA_STDIN_SPOOL (256 * 1024)
#endif

/***********************
 * FILE I/O OPERATIONS *
 ***********************/

enum FisktaErr io_open(File* io, const char* path,
    unsigned char* search_buf, size_t search_buf_cap)
{
    memset(io, 0, sizeof(*io));
    io->mode = FILE_MODE_DISK;

    if (strcmp(path, "-") == 0) {
        // Spool stdin to temp file
        io->disk.f = tmpfile();
        if (!io->disk.f) {
            return FISKTA_E_IO;
        }

#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
#endif

        // Copy stdin to temp file in chunks. The arena-backed search buffer is
        // not in use yet, so borrow it instead of putting a large buffer on
        // the stack (embedders may run us on small thread stacks).
        unsigned char* buf = search_buf;
        size_t buf_cap = search_buf_cap < FISKTA_STDIN_SPOOL ? search_buf_cap : FISKTA_STDIN_SPOOL;
        if (!buf || buf_cap == 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }

        while (1) {
            size_t n = fread(buf, 1, buf_cap, stdin);
            if (n == 0) {
                if (ferror(stdin)) {
                    fclose(io->disk.f);
                    return FISKTA_E_IO;
                }
                break;
            }

            size_t written = fwrite(buf, 1, n, io->disk.f);
            if (written != n) {
                fclose(io->disk.f);
                return FISKTA_E_IO;
            }
        }

        if (fflush(io->disk.f) != 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }
        if (fseeko(io->disk.f, 0, SEEK_END) != 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }
        off_t sz = ftello(io->disk.f);
        if (sz < 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }
        io->size = (i64)sz;
        if (fseek(io->disk.f, 0, SEEK_SET) != 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }
    } else {
        io->disk.f = fopen(path, "rb");
        if (!io->disk.f) {
            return FISKTA_E_IO;
        }

        if (fseeko(io->disk.f, 0, SEEK_END) != 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }
        off_t sz = ftello(io->disk.f);
        if (sz < 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }
        io->size = (i64)sz;
        if (fseek(io->disk.f, 0, SEEK_SET) != 0) {
            fclose(io->disk.f);
            return FISKTA_E_IO;
        }
    }

    // Wire arena-backed buffers
    io->buf = search_buf;
    io->buf_cap = search_buf_cap;

    // Initialize LRU line index cache (counts are embedded)
    io->line_idx_gen = 0;
    for (i32 i = 0; i < IDX_MAX_BLOCKS; ++i) {
        io->line_idx[i].in_use = false;
        io->line_idx[i].gen = 0;
        io->line_idx[i].sub_count = 0;
    }

    return FISKTA_E_OK;
}

enum FisktaErr io_open_buffer(File* io, const unsigned char* data, size_t len,
    unsigned char* search_buf, size_t search_buf_cap)
{
    memset(io, 0, sizeof(*io));
    io->mode = FILE_MODE_MEMORY;

    io->mem.data = data;
    io->mem.len = len;
    io->mem.pos = 0;
    io->size = (i64)len;

    io->buf = search_buf;
    io->buf_cap = search_buf_cap;

    io->line_idx_gen = 0;
    for (i32 i = 0; i < IDX_MAX_BLOCKS; ++i) {
        io->line_idx[i].in_use = false;
        io->line_idx[i].gen = 0;
        io->line_idx[i].sub_count = 0;
    }

    return FISKTA_E_OK;
}

void io_close(File* io)
{
    if (io->mode == FILE_MODE_DISK && io->disk.f) {
        fclose(io->disk.f);
        io->disk.f = NULL;
    }

    io->size = 0;
    io->buf_cap = 0;
}

// Full reset of File state for clause execution
void io_reset_full(File* io)
{
    if (!io) {
        return;
    }
    if (io->mode == FILE_MODE_DISK && io->disk.f) {
        // 64-bit safe seek to BOF
        if (fseeko(io->disk.f, 0, SEEK_SET) != 0) {
            // Best effort: clear any error state
            clearerr(io->disk.f);
        }
    } else if (io->mode == FILE_MODE_MEMORY) {
        io->mem.pos = 0;
    }

    // Reset all line index cache but preserve arena-owned slabs
    io->line_idx_gen = 0;
    for (int i = 0; i < IDX_MAX_BLOCKS; i++) {
        io->line_idx[i].in_use = false;
        io->line_idx[i].gen = 0;
        io->line_idx[i].block_lo = 0;
        io->line_idx[i].block_hi = 0;
        io->line_idx[i].sub_count = 0;
        // Don't reset lf_counts array - it's embedded in the struct
    }
}

// Helper to read from a specific offset into a buffer
// Returns FISKTA_E_OK on success, FISKTA_E_IO on error
// Sets *actual_out to the number of bytes actually read
enum FisktaErr io_read_at(File* io, i64 offset, unsigned char* dest, size_t requested, size_t* actual_out)
{
    if (offset < 0 || offset > io->size) {
        *actual_out = 0;
        return FISKTA_E_IO;
    }

    if (io->mode == FILE_MODE_DISK) {
        if (fseeko(io->disk.f, offset, SEEK_SET) != 0) {
            *actual_out = 0;
            return FISKTA_E_IO;
        }
        size_t n = fread(dest, 1, requested, io->disk.f);
        if (n == 0 && ferror(io->disk.f)) {
            *actual_out = 0;
            return FISKTA_E_IO;
        }
        *actual_out = n;
        return FISKTA_E_OK;
    } else {
        // FILE_MODE_MEMORY
        i64 available = io->size - offset;
        if (available <= 0) {
            *actual_out = 0;
            return FISKTA_E_OK;
        }
        size_t to_copy = (size_t)available < requested ? (size_t)available : requested;
        memcpy(dest, io->mem.data + offset, to_copy);
        *actual_out = to_copy;
        return FISKTA_E_OK;
    }
}

/*******************
 * LINE NAVIGATION *
 *******************/

// UTF-8 helper functions
static inline i32 utf8_is_cont_byte(unsigned char b) { return (b & 0xC0) == 0x80; }
static inline i32 utf8_len_from_lead_byte(unsigned char b)
{
    if ((b & 0x80) == 0x00) {
        return 1;
    }
    if ((b & 0xE0) == 0xC0) {
        return 2;
    }
    if ((b & 0xF0) == 0xE0) {
        return 3;
    }
    if ((b & 0xF8) == 0xF0) {
        return 4;
    }
    return 0; // invalid lead
}

// Forward declaration for internal helper
static enum FisktaErr get_line_block(File* io, i64 pos, LineBlockIdx** out);

// Find the n-th LF (n >= 1) at index >= from, scanning forward.
// Uses the per-subchunk LF counts to skip subchunks without reading them.
static enum FisktaErr find_nth_lf_forward(File* io, i64 from, u64 n, bool* found, i64* lf_pos)
{
    *found = false;
    i64 pos = from < 0 ? 0 : from;
    while (pos < io->size) {
        LineBlockIdx* block;
        enum FisktaErr err = get_line_block(io, pos, &block);
        if (err != FISKTA_E_OK) {
            return err;
        }
        if (pos >= block->block_hi) {
            pos = block->block_hi;
            continue;
        }

        i32 sub_idx = (i32)((pos - block->block_lo) / IDX_SUB);
        i64 sub_start = block->block_lo + (i64)sub_idx * IDX_SUB;
        i64 sub_end = sub_start + IDX_SUB;
        if (sub_end > block->block_hi) {
            sub_end = block->block_hi;
        }
        u64 cnt = block->lf_counts[sub_idx];

        // Whole subchunk (or no LFs at all) that cannot contain the target: skip.
        if (cnt == 0 || (pos == sub_start && cnt < n)) {
            n -= (pos == sub_start) ? cnt : 0;
            pos = sub_end;
            continue;
        }

        size_t got;
        err = io_read_at(io, pos, io->buf, (size_t)(sub_end - pos), &got);
        if (err != FISKTA_E_OK) {
            return err;
        }
        if (got == 0) {
            break;
        }
        const unsigned char* p = io->buf;
        const unsigned char* end = io->buf + got;
        while (p < end && (p = memchr(p, '\n', (size_t)(end - p))) != NULL) {
            if (--n == 0) {
                *found = true;
                *lf_pos = pos + (i64)(p - io->buf);
                return FISKTA_E_OK;
            }
            p++;
        }
        pos += (i64)got;
    }
    return FISKTA_E_OK;
}

// Find the n-th LF (n >= 1) at index <= upto, scanning backward.
static enum FisktaErr find_nth_lf_backward(File* io, i64 upto, u64 n, bool* found, i64* lf_pos)
{
    *found = false;
    if (upto >= io->size) {
        upto = io->size - 1;
    }
    i64 pos = upto; // inclusive
    while (pos >= 0) {
        LineBlockIdx* block;
        enum FisktaErr err = get_line_block(io, pos, &block);
        if (err != FISKTA_E_OK) {
            return err;
        }
        if (pos < block->block_lo) {
            pos = block->block_lo - 1;
            continue;
        }

        i32 sub_idx = (i32)((pos - block->block_lo) / IDX_SUB);
        i64 sub_start = block->block_lo + (i64)sub_idx * IDX_SUB;
        i64 sub_end = sub_start + IDX_SUB;
        if (sub_end > block->block_hi) {
            sub_end = block->block_hi;
        }
        u64 cnt = block->lf_counts[sub_idx];

        if (cnt == 0 || (pos == sub_end - 1 && cnt < n)) {
            n -= (pos == sub_end - 1) ? cnt : 0;
            pos = sub_start - 1;
            continue;
        }

        size_t got;
        err = io_read_at(io, sub_start, io->buf, (size_t)(pos + 1 - sub_start), &got);
        if (err != FISKTA_E_OK) {
            return err;
        }
        for (size_t i = got; i > 0; --i) {
            if (io->buf[i - 1] == '\n') {
                if (--n == 0) {
                    *found = true;
                    *lf_pos = sub_start + (i64)(i - 1);
                    return FISKTA_E_OK;
                }
            }
        }
        pos = sub_start - 1;
    }
    return FISKTA_E_OK;
}

enum FisktaErr io_line_start(File* io, i64 pos, i64* out)
{
    // Start of the line containing byte pos-1: just past the last LF before pos.
    if (pos <= 0) {
        *out = 0;
        return FISKTA_E_OK;
    }
    bool found;
    i64 lf;
    enum FisktaErr err = find_nth_lf_backward(io, pos - 1, 1, &found, &lf);
    if (err != FISKTA_E_OK) {
        return err;
    }
    *out = found ? lf + 1 : 0;
    return FISKTA_E_OK;
}

enum FisktaErr io_line_end(File* io, i64 pos, i64* out)
{
    // Just past the first LF at or after pos, or EOF.
    if (pos < 0) {
        *out = 0;
        return FISKTA_E_OK;
    }
    if (pos >= io->size) {
        *out = io->size;
        return FISKTA_E_OK;
    }
    bool found;
    i64 lf;
    enum FisktaErr err = find_nth_lf_forward(io, pos, 1, &found, &lf);
    if (err != FISKTA_E_OK) {
        return err;
    }
    *out = found ? lf + 1 : io->size;
    return FISKTA_E_OK;
}

enum FisktaErr io_step_lines(File* io, i64 start_line_start, i64 delta, i64* out_line_start)
{
    if (start_line_start < 0 || start_line_start > io->size) {
        return FISKTA_E_LOC_RESOLVE;
    }

    if (delta == 0) {
        *out_line_start = start_line_start;
        return FISKTA_E_OK;
    }

    bool found = false;
    i64 lf = 0;

    if (delta > 0) {
        // Each forward step moves just past the next LF at or after the
        // current position, so delta steps land after the delta-th such LF
        // (or at EOF if there are fewer).
        enum FisktaErr err = find_nth_lf_forward(io, start_line_start, (u64)delta, &found, &lf);
        if (err != FISKTA_E_OK) {
            return err;
        }
        *out_line_start = found ? lf + 1 : io->size;
        return FISKTA_E_OK;
    }

    // Each backward step moves to the start of the line containing pos-1,
    // i.e. just past the LF preceding it. |delta| steps land after the
    // |delta|-th LF at index <= start-2 (or at BOF if there are fewer).
    // Magnitude computed without negating INT64_MIN.
    u64 n = (u64)(-(delta + 1)) + 1;
    if (start_line_start < 2) {
        *out_line_start = 0;
        return FISKTA_E_OK;
    }
    enum FisktaErr err = find_nth_lf_backward(io, start_line_start - 2, n, &found, &lf);
    if (err != FISKTA_E_OK) {
        return err;
    }
    *out_line_start = found ? lf + 1 : 0;
    return FISKTA_E_OK;
}

/******************************
 * UTF-8 CHARACTER NAVIGATION *
 ******************************/

// Window size for buffered character stepping.
#define CHAR_STEP_CHUNK ((size_t)64 * 1024)

// Core of io_prev_char_start(). `before` points just past the bytes
// [lo, pos), with lo = max(pos - 4, 0); `avail` is how many of those bytes are
// present (normally pos - lo). Requires 0 < pos < size.
static i64 prev_char_start_core(const unsigned char* before, i64 avail, i64 lo, i64 pos, i64 size)
{
    if (avail <= 0) {
        return pos;
    }
    // Scan backward from pos-1 toward lo to find a non-continuation byte
    for (i64 k = 1; k <= avail; ++k) {
        unsigned char b = before[-k];
        if (!utf8_is_cont_byte(b)) {
            // Validate forward length; if malformed, treat that byte as a single-char
            i32 len = utf8_len_from_lead_byte(b);
            i64 start = pos - k;
            if (len == 0 || start + len > size) {
                return start;
            }
            // If the character we found ends exactly at 'pos' and there's more data,
            // the cursor is already on a character boundary; keep it there.
            if (start + len == pos && pos < size) {
                return pos;
            }
            return start;
        }
    }
    // All were continuation bytes; treat lo as boundary (permissive)
    return lo ? lo : pos;
}

// Length in bytes of the character starting at b[0], given `avail` bytes
// (1..4, fewer only at EOF). Malformed or truncated sequences count as 1.
static i64 char_len_core(const unsigned char* b, i64 avail)
{
    i32 len = utf8_len_from_lead_byte(b[0]);
    if (len == 0 || (i64)len > avail) {
        return 1;
    }
    for (i32 j = 1; j < len; j++) {
        if (!utf8_is_cont_byte(b[j])) {
            return 1;
        }
    }
    return len;
}

enum FisktaErr io_prev_char_start(File* io, i64 pos, i64* out)
{
    if (pos <= 0) {
        *out = 0;
        return FISKTA_E_OK;
    }
    if (pos >= io->size) {
        *out = io->size;
        return FISKTA_E_OK;
    }

    // Read up to 4 bytes before pos to find a non-continuation byte
    i64 lo = pos - 4;
    if (lo < 0) {
        lo = 0;
    }
    size_t n;
    enum FisktaErr err = io_read_at(io, lo, io->buf, (size_t)(pos - lo), &n);
    if (err != FISKTA_E_OK) {
        return err;
    }
    *out = prev_char_start_core(io->buf + n, (i64)n, lo, pos, io->size);
    return FISKTA_E_OK;
}

enum FisktaErr io_step_chars(File* io, i64 start, i64 delta, i64* out)
{
    if (start < 0) {
        start = 0;
    }
    if (start > io->size) {
        start = io->size;
    }

    // Bytes [win_lo, win_hi) of the file are held in io->buf.
    size_t chunk = io->buf_cap < CHAR_STEP_CHUNK ? io->buf_cap : CHAR_STEP_CHUNK;
    i64 win_lo = 0;
    i64 win_hi = 0;
    i64 cur = start;

    if (delta >= 0) {
        for (i64 i = 0; i < delta; ++i) {
            if (cur >= io->size) {
                *out = io->size;
                return FISKTA_E_OK;
            }
            i64 need_hi = cur + 4 < io->size ? cur + 4 : io->size;
            if (cur < win_lo || need_hi > win_hi) {
                i64 len = io->size - cur;
                if (len > (i64)chunk) {
                    len = (i64)chunk;
                }
                size_t n;
                enum FisktaErr err = io_read_at(io, cur, io->buf, (size_t)len, &n);
                if (err != FISKTA_E_OK) {
                    return err;
                }
                if (n == 0) {
                    *out = cur;
                    return FISKTA_E_OK;
                }
                win_lo = cur;
                win_hi = cur + (i64)n;
            }
            i64 avail = (need_hi < win_hi ? need_hi : win_hi) - cur;
            cur += char_len_core(io->buf + (cur - win_lo), avail);
        }
        *out = cur;
        return FISKTA_E_OK;
    }

    // backward — count up from delta to avoid negating INT64_MIN
    for (i64 i = delta; i < 0; ++i) {
        if (cur <= 0) {
            *out = 0;
            return FISKTA_E_OK;
        }
        // Snap to the start of the char immediately before cur, i.e.
        // io_prev_char_start(cur - 1), served from the window.
        i64 pos = cur - 1;
        if (pos <= 0) {
            cur = 0;
            continue;
        }
        i64 lo = pos - 4 < 0 ? 0 : pos - 4;
        if (lo < win_lo || pos > win_hi) {
            i64 rd_lo = pos - (i64)chunk;
            if (rd_lo < 0) {
                rd_lo = 0;
            }
            size_t n;
            enum FisktaErr err = io_read_at(io, rd_lo, io->buf, (size_t)(pos - rd_lo), &n);
            if (err != FISKTA_E_OK) {
                return err;
            }
            if (rd_lo + (i64)n < pos) {
                return FISKTA_E_IO; // file shrank underneath us
            }
            win_lo = rd_lo;
            win_hi = rd_lo + (i64)n;
        }
        cur = prev_char_start_core(io->buf + (pos - win_lo), pos - lo, lo, pos, io->size);
    }
    *out = cur;
    return FISKTA_E_OK;
}

/*****************
 * LINE INDEXING *
 *****************/

static enum FisktaErr get_line_block(File* io, i64 pos, LineBlockIdx** out)
{
    if (pos < 0) {
        pos = 0;
    }
    if (pos > io->size) {
        pos = io->size;
    }

    i64 block_lo = (pos / IDX_BLOCK) * (i64)IDX_BLOCK;
    i64 block_hi = block_lo + IDX_BLOCK;
    if (block_hi > io->size) {
        block_hi = io->size;
    }

    // 1) hit?
    i32 free_slot = -1;
    i32 lru_slot = 0;
    for (i32 i = 0; i < IDX_MAX_BLOCKS; ++i) {
        LineBlockIdx* e = &io->line_idx[i];
        if (!e->in_use) {
            if (free_slot < 0) {
                free_slot = i;
            }
            continue;
        }
        if (e->block_lo == block_lo && e->block_hi == block_hi) {
            e->gen = ++io->line_idx_gen;
            *out = e;
            return FISKTA_E_OK;
        }
        if (io->line_idx[i].gen < io->line_idx[lru_slot].gen) {
            lru_slot = i;
        }
    }

    i32 slot = (free_slot >= 0) ? free_slot : lru_slot;

    // 2) (Re)build index in slot. Invalidate first so a failed read cannot
    //    leave new counts under the old block key.
    LineBlockIdx* e = &io->line_idx[slot];
    e->in_use = false;

    i32 sub_count = (i32)((block_hi - block_lo + IDX_SUB - 1) / IDX_SUB);
    if (sub_count <= 0) {
        sub_count = 1;
    }
    if (sub_count > IDX_SUB_MAX) {
        sub_count = IDX_SUB_MAX; // defensive
    }
    e->sub_count = sub_count;

    // Read the whole block (IDX_BLOCK <= buf_cap) once, then count LFs per subchunk.
    for (i32 sc = 0; sc < sub_count; ++sc) {
        e->lf_counts[sc] = 0;
    }
    size_t want = (size_t)(block_hi - block_lo);
    if (want > io->buf_cap) {
        want = io->buf_cap; // defensive; layout guarantees buf_cap >= IDX_BLOCK
    }
    size_t n = 0;
    if (want > 0) {
        enum FisktaErr err = io_read_at(io, block_lo, io->buf, want, &n);
        if (err != FISKTA_E_OK) {
            return err;
        }
    }
    const unsigned char* p = io->buf;
    const unsigned char* end = io->buf + n;
    while (p < end && (p = memchr(p, '\n', (size_t)(end - p))) != NULL) {
        size_t sc = (size_t)(p - io->buf) / IDX_SUB;
        if (sc < (size_t)sub_count) {
            e->lf_counts[sc]++;
        }
        p++;
    }

    e->block_lo = block_lo;
    e->block_hi = block_hi;
    e->gen = ++io->line_idx_gen;
    e->in_use = true;

    *out = e;
    return FISKTA_E_OK;
}
