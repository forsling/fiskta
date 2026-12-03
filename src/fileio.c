#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "fileio.h"
#include "util.h"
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

// Search [lo, hi) for the n-th LF. Whole subchunks use the cached count.
// On exhaustion, remaining tells the caller how many steps are still needed.
static enum FisktaErr find_nth_lf(File* io, i64 lo, i64 hi, enum Dir dir, u64* remaining, i64* out)
{
    while (lo < hi) {
        i64 pos = dir == DIR_FWD ? lo : hi - 1;
        LineBlockIdx* block;
        enum FisktaErr err = get_line_block(io, pos, &block);
        if (err != FISKTA_E_OK) {
            return err;
        }
        i32 idx = (i32)((pos - block->block_lo) / IDX_SUB);
        i64 sub_lo = block->block_lo + (i64)idx * IDX_SUB;
        i64 sub_hi = block->block_hi - sub_lo < IDX_SUB ? block->block_hi : sub_lo + IDX_SUB;
        i64 begin = lo > sub_lo ? lo : sub_lo;
        i64 end = hi < sub_hi ? hi : sub_hi;
        u64 count = block->lf_counts[idx];
        if (count && begin == sub_lo && end == sub_hi && count < *remaining) {
            *remaining -= count;
        } else if (count) {
            size_t len = (size_t)(end - begin);
            size_t got;
            err = io_read_at(io, begin, io->buf, len, &got);
            if (err != FISKTA_E_OK || got != len) {
                return FISKTA_E_IO;
            }
            if (dir == DIR_FWD) {
                const unsigned char* p = io->buf;
                const unsigned char* limit = p + len;
                while (p < limit && (p = memchr(p, '\n', (size_t)(limit - p))) != NULL) {
                    if (--(*remaining) == 0) {
                        *out = begin + (i64)(p - io->buf) + 1;
                        return FISKTA_E_OK;
                    }
                    ++p;
                }
            } else {
                for (size_t i = len; i > 0; --i) {
                    if (io->buf[i - 1] == '\n' && --(*remaining) == 0) {
                        *out = begin + (i64)i;
                        return FISKTA_E_OK;
                    }
                }
            }
        }
        if (dir == DIR_FWD) {
            lo = end;
        } else {
            hi = begin;
        }
    }
    return FISKTA_E_OK;
}

static enum FisktaErr step_lines(File* io, i64 lo, i64 hi, i64 start, i64 delta, IoStep* out)
{
    // Count interior line boundaries first. In either direction, a nonempty
    // remainder has one final step to the edge, including an unterminated line.
    bool forward = delta > 0;
    u64 remaining = forward ? (u64)delta : (u64)(-(delta + 1)) + 1;
    out->pos = forward ? hi : lo;
    if (start == out->pos) {
        out->shortened = true;
        return FISKTA_E_OK;
    }
    enum FisktaErr err = forward
        ? find_nth_lf(io, start, hi - 1, DIR_FWD, &remaining, &out->pos)
        : find_nth_lf(io, lo, start - 1, DIR_BWD, &remaining, &out->pos);
    out->shortened = remaining > 1;
    return err;
}

/******************************
 * UTF-8 CHARACTER NAVIGATION *
 ******************************/

#define CHAR_STEP_CHUNK ((size_t)64 * 1024)

// Length in bytes of the character starting at b[0], given `avail` bytes
// in the view. Malformed or truncated sequences count as 1.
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

// Return the start of the character containing index. An orphan continuation
// or a truncated sequence occupies one byte, just as in forward stepping.
static size_t char_start(const unsigned char* data, size_t len, size_t index)
{
    size_t lead = index;
    while (lead > 0 && index - lead < 3 && utf8_is_cont_byte(data[lead])) {
        --lead;
    }
    size_t width = (size_t)char_len_core(data + lead, (i64)(len - lead));
    return index - lead < width ? lead : index;
}

enum FisktaErr io_unit_start(File* io, const FisktaView* view, i64 pos, FisktaUnit unit, i64* out)
{
    i64 lo = view_bof(view);
    i64 hi = view_eof(view, io);
    if (lo < 0 || pos < lo || pos > hi || hi > io_size(io)) {
        return FISKTA_E_LOC_RESOLVE;
    }
    *out = pos;
    if (unit == FISKTA_UNIT_LINES) {
        u64 remaining = 1;
        *out = lo;
        return find_nth_lf(io, lo, pos, DIR_BWD, &remaining, out);
    }
    if (unit == FISKTA_UNIT_CHARS && pos > lo && pos < hi) {
        // At most three preceding bytes and four bytes from the cursor.
        unsigned char data[7];
        i64 begin = pos - lo < 3 ? lo : pos - 3;
        i64 end = hi - pos < 4 ? hi : pos + 4;
        size_t len = (size_t)(end - begin);
        size_t got;
        enum FisktaErr err = io_read_at(io, begin, data, len, &got);
        if (err != FISKTA_E_OK || got != len) {
            return FISKTA_E_IO;
        }
        *out = begin + (i64)char_start(data, len, (size_t)(pos - begin));
    }
    return FISKTA_E_OK;
}

static enum FisktaErr step_chars(File* io, i64 lo, i64 hi, i64 cur, i64 delta, IoStep* out)
{
    size_t chunk = io->buf_cap < CHAR_STEP_CHUNK ? io->buf_cap : CHAR_STEP_CHUNK;
    i64 win_lo = 0;
    i64 win_hi = 0;
    bool forward = delta > 0;
    while (delta && (forward ? cur < hi : cur > lo)) {
        // Forward decoding needs up to four bytes. Backward decoding finds
        // the character containing cur-1, with up to three bytes of lookbehind.
        i64 pos = forward ? cur : cur - 1;
        i64 begin = forward ? pos : (pos - lo < 3 ? lo : pos - 3);
        i64 end = hi - pos < 4 ? hi : pos + 4;
        if (begin < win_lo || end > win_hi) {
            if (forward) {
                win_lo = begin;
                win_hi = hi - begin < (i64)chunk ? hi : begin + (i64)chunk;
            } else {
                win_hi = end;
                win_lo = end - lo < (i64)chunk ? lo : end - (i64)chunk;
            }
            if (win_lo > begin || win_hi < end) {
                return FISKTA_E_CAPACITY;
            }
            size_t len = (size_t)(win_hi - win_lo);
            size_t got;
            enum FisktaErr err = io_read_at(io, win_lo, io->buf, len, &got);
            if (err != FISKTA_E_OK || got != len) {
                return FISKTA_E_IO;
            }
        }
        size_t index = (size_t)(pos - win_lo);
        if (forward) {
            cur += char_len_core(io->buf + index, win_hi - pos);
            --delta;
        } else {
            cur = win_lo + (i64)char_start(io->buf, (size_t)(win_hi - win_lo), index);
            ++delta;
        }
    }
    *out = (IoStep){ .pos = cur, .shortened = delta != 0 };
    return FISKTA_E_OK;
}

enum FisktaErr io_step(File* io, const FisktaView* view, i64 start, FisktaUnit unit, i64 delta, IoStep* out)
{
    i64 lo = view_bof(view);
    i64 hi = view_eof(view, io);
    if (lo < 0 || start < lo || start > hi || hi > io_size(io)) {
        return FISKTA_E_LOC_RESOLVE;
    }
    *out = (IoStep){ .pos = start };
    if (delta == 0) {
        return FISKTA_E_OK;
    }
    if (unit == FISKTA_UNIT_LINES) {
        return step_lines(io, lo, hi, start, delta, out);
    }
    if (unit == FISKTA_UNIT_CHARS) {
        return step_chars(io, lo, hi, start, delta, out);
    }
    // Compare distances before adding, including when delta is INT64_MIN.
    if (delta < lo - start || delta > hi - start) {
        out->pos = delta < 0 ? lo : hi;
        out->shortened = true;
    } else {
        out->pos = start + delta;
    }
    return FISKTA_E_OK;
}

// Full-file navigation entry points.
enum FisktaErr io_line_start(File* io, i64 pos, i64* out)
{
    pos = clamp64(pos, 0, io->size);
    return io_unit_start(io, NULL, pos, FISKTA_UNIT_LINES, out);
}

enum FisktaErr io_line_end(File* io, i64 pos, i64* out)
{
    if (pos < 0 || pos >= io->size) {
        *out = pos < 0 ? 0 : io->size;
        return FISKTA_E_OK;
    }
    return io_step_lines(io, pos, 1, out);
}

enum FisktaErr io_step_lines(File* io, i64 start, i64 delta, i64* out)
{
    IoStep step;
    enum FisktaErr err = io_step(io, NULL, start, FISKTA_UNIT_LINES, delta, &step);
    if (err == FISKTA_E_OK) {
        *out = step.pos;
    }
    return err;
}

enum FisktaErr io_prev_char_start(File* io, i64 pos, i64* out)
{
    pos = clamp64(pos, 0, io->size);
    return io_unit_start(io, NULL, pos, FISKTA_UNIT_CHARS, out);
}

enum FisktaErr io_step_chars(File* io, i64 start, i64 delta, i64* out)
{
    start = clamp64(start, 0, io->size);
    IoStep step;
    enum FisktaErr err = io_step(io, NULL, start, FISKTA_UNIT_CHARS, delta, &step);
    if (err == FISKTA_E_OK) {
        *out = step.pos;
    }
    return err;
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
    i64 block_hi = io->size - block_lo < IDX_BLOCK ? io->size : block_lo + IDX_BLOCK;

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
