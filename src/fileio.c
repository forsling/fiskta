#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "fileio.h"
#include "util.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h> // for off_t

#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
#define fseeko _fseeki64
#define ftello _ftelli64
#endif

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#ifndef FISKTA_STDIN_SPOOL
#define FISKTA_STDIN_SPOOL (256 * 1024)
#endif

#define IO_VIEW_PREFETCH ((size_t)64 * 1024)
#define LF_LOCAL_SCAN_MAX ((size_t)16 * 1024)

static enum FisktaErr disk_read_raw(File* io, i64 offset, unsigned char* dest, size_t requested, size_t* actual_out)
{
    if (requested == 0) {
        *actual_out = 0;
        return FISKTA_E_OK;
    }

#ifndef _WIN32
    if (io->disk.fd >= 0) {
        size_t total = 0;
        while (total < requested) {
            ssize_t r = pread(io->disk.fd, dest + total, requested - total, (off_t)(offset + (i64)total));
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                *actual_out = 0;
                return FISKTA_E_IO;
            }
            if (r == 0) {
                break;
            }
            total += (size_t)r;
        }
        *actual_out = total;
        return FISKTA_E_OK;
    }
#endif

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
}

/***********************
 * FILE I/O OPERATIONS *
 ***********************/

enum FisktaErr io_open(File* io, const char* path,
    unsigned char* search_buf, size_t search_buf_cap)
{
    memset(io, 0, sizeof(*io));
    io->mode = FILE_MODE_DISK;
    io->disk.fd = -1;

    if (strcmp(path, "-") == 0) {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
#endif

        // Read stdin into the arena-backed search buffer first. If it fits in
        // RAM we avoid creating/writing a temp file altogether (FILE_MODE_MEMORY);
        // only spill to tmpfile() when stdin exceeds search_buf_cap.
        unsigned char* buf = search_buf;
        if (!buf || search_buf_cap == 0) {
            return FISKTA_E_IO;
        }

        size_t in_ram = 0;
        while (in_ram < search_buf_cap) {
            size_t want = search_buf_cap - in_ram;
            if (want > FISKTA_STDIN_SPOOL) {
                want = FISKTA_STDIN_SPOOL;
            }
            size_t n = fread(buf + in_ram, 1, want, stdin);
            in_ram += n;
            if (n < want) {
                if (ferror(stdin)) {
                    return FISKTA_E_IO;
                }
                break;
            }
        }

        int extra = EOF;
        if (in_ram == search_buf_cap) {
            extra = fgetc(stdin);
            if (extra == EOF && ferror(stdin)) {
                return FISKTA_E_IO;
            }
        }

        if (extra == EOF) {
            // Entire stdin fits in search_buf: serve directly from RAM (zero-copy).
            io->mode = FILE_MODE_MEMORY;
            io->mem.data = buf;
            io->mem.len = in_ram;
            io->mem.pos = 0;
            io->size = (i64)in_ram;
            io->buf = search_buf;
            io->buf_cap = search_buf_cap;
            return FISKTA_E_OK;
        }

        // Spill to temp file for large stdin streams
        io->disk.f = tmpfile();
        if (!io->disk.f) {
            return FISKTA_E_IO;
        }

        if (fwrite(buf, 1, in_ram, io->disk.f) != in_ram) {
            fclose(io->disk.f);
            io->disk.f = NULL;
            return FISKTA_E_IO;
        }
        unsigned char extra_byte = (unsigned char)extra;
        if (fwrite(&extra_byte, 1, 1, io->disk.f) != 1) {
            fclose(io->disk.f);
            io->disk.f = NULL;
            return FISKTA_E_IO;
        }

        size_t spool_cap = search_buf_cap < FISKTA_STDIN_SPOOL ? search_buf_cap : FISKTA_STDIN_SPOOL;
        while (1) {
            size_t n = fread(buf, 1, spool_cap, stdin);
            if (n == 0) {
                if (ferror(stdin)) {
                    fclose(io->disk.f);
                    io->disk.f = NULL;
                    return FISKTA_E_IO;
                }
                break;
            }

            size_t written = fwrite(buf, 1, n, io->disk.f);
            if (written != n) {
                fclose(io->disk.f);
                io->disk.f = NULL;
                return FISKTA_E_IO;
            }
        }

        if (fflush(io->disk.f) != 0) {
            fclose(io->disk.f);
            io->disk.f = NULL;
            return FISKTA_E_IO;
        }
        if (fseeko(io->disk.f, 0, SEEK_END) != 0) {
            fclose(io->disk.f);
            io->disk.f = NULL;
            return FISKTA_E_IO;
        }
        off_t sz = ftello(io->disk.f);
        if (sz < 0) {
            fclose(io->disk.f);
            io->disk.f = NULL;
            return FISKTA_E_IO;
        }
        io->size = (i64)sz;
        if (fseek(io->disk.f, 0, SEEK_SET) != 0) {
            fclose(io->disk.f);
            io->disk.f = NULL;
            return FISKTA_E_IO;
        }
#ifndef _WIN32
        io->disk.fd = fileno(io->disk.f);
#endif
    } else {
        io->disk.f = fopen(path, "rb");
        if (!io->disk.f) {
            return FISKTA_E_IO;
        }

        bool got_size = false;
#ifndef _WIN32
        int fd = fileno(io->disk.f);
        struct stat st;
        if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
            io->disk.fd = fd;
            io->size = (i64)st.st_size;
            got_size = true;
        }
#endif
        if (!got_size) {
            if (fseeko(io->disk.f, 0, SEEK_END) != 0) {
                fclose(io->disk.f);
                io->disk.f = NULL;
                return FISKTA_E_IO;
            }
            off_t sz = ftello(io->disk.f);
            if (sz < 0) {
                fclose(io->disk.f);
                io->disk.f = NULL;
                return FISKTA_E_IO;
            }
            io->size = (i64)sz;
            if (fseek(io->disk.f, 0, SEEK_SET) != 0) {
                fclose(io->disk.f);
                io->disk.f = NULL;
                return FISKTA_E_IO;
            }
        }
    }

    // Wire arena-backed buffers
    io->buf = search_buf;
    io->buf_cap = search_buf_cap;
    io->buf_lo = 0;
    io->buf_hi = 0;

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

    return FISKTA_E_OK;
}

void io_close(File* io)
{
    if (io->mode == FILE_MODE_DISK && io->disk.f) {
        fclose(io->disk.f);
        io->disk.f = NULL;
        io->disk.fd = -1;
    }

    io->size = 0;
    io->buf_cap = 0;
    io->buf_lo = 0;
    io->buf_hi = 0;
}

void io_invalidate_cache(File* io)
{
    if (!io) {
        return;
    }
    io->buf_lo = 0;
    io->buf_hi = 0;
    io->line_idx_gen = 0;
    for (int i = 0; i < IDX_MAX_BLOCKS; i++) {
        io->line_idx[i].in_use = false;
        io->line_idx[i].gen = 0;
        io->line_idx[i].block_lo = 0;
        io->line_idx[i].block_hi = 0;
        io->line_idx[i].sub_count = 0;
    }
}

void io_set_size(File* io, i64 new_size)
{
    if (!io || new_size < 0 || new_size == io->size) {
        return;
    }
    i64 old_size = io->size;
    io->size = new_size;
    if (new_size < old_size) {
        // Truncated: discard cached bytes and line index blocks.
        io_invalidate_cache(io);
        return;
    }
    // Appended: keep already-complete cached regions, invalidate any tail line
    // block whose end reached the previous EOF.
    if (io->buf_hi > old_size) {
        io->buf_lo = 0;
        io->buf_hi = 0;
    }
    for (int i = 0; i < IDX_MAX_BLOCKS; i++) {
        if (io->line_idx[i].in_use && io->line_idx[i].block_hi >= old_size) {
            io->line_idx[i].in_use = false;
            io->line_idx[i].gen = 0;
        }
    }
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

    io_invalidate_cache(io);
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

    i64 available = io->size - offset;
    if (available <= 0 || requested == 0) {
        *actual_out = 0;
        return FISKTA_E_OK;
    }
    size_t want = (size_t)available < requested ? (size_t)available : requested;

    if (io->mode == FILE_MODE_MEMORY) {
        memmove(dest, io->mem.data + offset, want);
        *actual_out = want;
        return FISKTA_E_OK;
    }

    // Serve from cached window if fully covered
    if (offset >= io->buf_lo && offset < io->buf_hi && (size_t)(io->buf_hi - offset) >= want) {
        memmove(dest, io->buf + (offset - io->buf_lo), want);
        *actual_out = want;
        return FISKTA_E_OK;
    }

    // If caller writes directly into io->buf, invalidate cache metadata first
    if (dest == io->buf) {
        io->buf_lo = 0;
        io->buf_hi = 0;
    }

    return disk_read_raw(io, offset, dest, want, actual_out);
}

enum FisktaErr io_view_at(File* io, i64 offset, size_t min_len, size_t max_len,
    const unsigned char** ptr_out, size_t* avail_out)
{
    if (offset < 0 || offset > io->size) {
        *ptr_out = NULL;
        *avail_out = 0;
        return FISKTA_E_IO;
    }

    i64 available = io->size - offset;
    if (available <= 0 || max_len == 0) {
        *ptr_out = NULL;
        *avail_out = 0;
        return FISKTA_E_OK;
    }

    size_t rem = (size_t)available;
    size_t want_max = max_len < rem ? max_len : rem;

    if (io->mode == FILE_MODE_MEMORY) {
        *ptr_out = io->mem.data + offset;
        *avail_out = want_max;
        return FISKTA_E_OK;
    }

    if (!io->buf || io->buf_cap == 0) {
        *ptr_out = NULL;
        *avail_out = 0;
        return FISKTA_E_IO;
    }

    if (want_max > io->buf_cap) {
        want_max = io->buf_cap;
    }
    size_t want_min = min_len < want_max ? min_len : want_max;
    if (want_min == 0) {
        want_min = 1;
    }

    // Cache hit?
    if (offset >= io->buf_lo && offset < io->buf_hi) {
        size_t cached = (size_t)(io->buf_hi - offset);
        if (cached >= want_min) {
            *ptr_out = io->buf + (offset - io->buf_lo);
            *avail_out = cached < want_max ? cached : want_max;
            return FISKTA_E_OK;
        }
    }

    // Cache miss: refill starting at offset, prefetching at least IO_VIEW_PREFETCH
    // (clamped to remaining file bytes and buf_cap) so adjacent ops hit RAM.
    size_t fill = want_max;
    if (fill < IO_VIEW_PREFETCH) {
        fill = IO_VIEW_PREFETCH;
    }
    if (fill > io->buf_cap) {
        fill = io->buf_cap;
    }
    if (fill > rem) {
        fill = rem;
    }

    io->buf_lo = 0;
    io->buf_hi = 0;
    size_t got = 0;
    enum FisktaErr err = disk_read_raw(io, offset, io->buf, fill, &got);
    if (err != FISKTA_E_OK) {
        *ptr_out = NULL;
        *avail_out = 0;
        return err;
    }
    io->buf_lo = offset;
    io->buf_hi = offset + (i64)got;
    *ptr_out = io->buf;
    *avail_out = got < want_max ? got : want_max;
    return FISKTA_E_OK;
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

// Search [lo, hi) for the n-th LF. Small steps scan a local window directly
// without building a 512 KiB line index; larger jumps use cached subchunk counts.
// On exhaustion, remaining tells the caller how many steps are still needed.
static enum FisktaErr find_nth_lf(File* io, i64 lo, i64 hi, enum Dir dir, u64* remaining, i64* out)
{
    if (*remaining <= 8 && lo < hi) {
        size_t max_scan = LF_LOCAL_SCAN_MAX;
        if (io->mode == FILE_MODE_DISK && io->buf_cap > 0 && io->buf_cap < max_scan) {
            max_scan = io->buf_cap;
        }
        i64 span = hi - lo;
        size_t want = span < (i64)max_scan ? (size_t)span : max_scan;
        if (want > 0) {
            i64 scan_lo = (dir == DIR_FWD) ? lo : (hi - (i64)want);
            const unsigned char* data = NULL;
            size_t got = 0;
            enum FisktaErr err = io_view_at(io, scan_lo, want, want, &data, &got);
            if (err != FISKTA_E_OK) {
                return err;
            }
            if (got > 0) {
                if (dir == DIR_FWD) {
                    const unsigned char* p = data;
                    const unsigned char* limit = data + got;
                    while (p < limit && (p = memchr(p, '\n', (size_t)(limit - p))) != NULL) {
                        if (--(*remaining) == 0) {
                            *out = scan_lo + (i64)(p - data) + 1;
                            return FISKTA_E_OK;
                        }
                        ++p;
                    }
                    lo = scan_lo + (i64)got;
                } else {
                    size_t cur_len = got;
                    while (cur_len > 0) {
                        const unsigned char* hit = fiskta_memrchr(data, '\n', cur_len);
                        if (!hit) {
                            break;
                        }
                        if (--(*remaining) == 0) {
                            *out = scan_lo + (i64)(hit - data) + 1;
                            return FISKTA_E_OK;
                        }
                        cur_len = (size_t)(hit - data);
                    }
                    hi = scan_lo;
                }
            }
        }
    }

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
            const unsigned char* data = NULL;
            size_t got = 0;
            err = io_view_at(io, begin, len, len, &data, &got);
            if (err != FISKTA_E_OK || got != len) {
                return FISKTA_E_IO;
            }
            if (dir == DIR_FWD) {
                const unsigned char* p = data;
                const unsigned char* limit = data + len;
                while (p < limit && (p = memchr(p, '\n', (size_t)(limit - p))) != NULL) {
                    if (--(*remaining) == 0) {
                        *out = begin + (i64)(p - data) + 1;
                        return FISKTA_E_OK;
                    }
                    ++p;
                }
            } else {
                size_t cur_len = len;
                while (cur_len > 0) {
                    const unsigned char* hit = fiskta_memrchr(data, '\n', cur_len);
                    if (!hit) {
                        break;
                    }
                    if (--(*remaining) == 0) {
                        *out = begin + (i64)(hit - data) + 1;
                        return FISKTA_E_OK;
                    }
                    cur_len = (size_t)(hit - data);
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
        i64 begin = pos - lo < 3 ? lo : pos - 3;
        i64 end = hi - pos < 4 ? hi : pos + 4;
        size_t len = (size_t)(end - begin);
        const unsigned char* data = NULL;
        size_t got = 0;
        enum FisktaErr err = io_view_at(io, begin, len, len, &data, &got);
        if (err != FISKTA_E_OK || got < len) {
            return FISKTA_E_IO;
        }
        *out = begin + (i64)char_start(data, len, (size_t)(pos - begin));
    }
    return FISKTA_E_OK;
}

static enum FisktaErr step_chars(File* io, i64 lo, i64 hi, i64 cur, i64 delta, IoStep* out)
{
    size_t chunk = (io->mode == FILE_MODE_MEMORY)
        ? (size_t)(hi - lo)
        : (io->buf_cap < CHAR_STEP_CHUNK ? io->buf_cap : CHAR_STEP_CHUNK);
    const unsigned char* win_ptr = NULL;
    i64 win_lo = 0;
    i64 win_hi = 0;
    bool forward = delta > 0;
    while (delta && (forward ? cur < hi : cur > lo)) {
        // Forward decoding needs up to four bytes. Backward decoding finds
        // the character containing cur-1, with up to three bytes of lookbehind.
        i64 pos = forward ? cur : cur - 1;
        i64 begin = forward ? pos : (pos - lo < 3 ? lo : pos - 3);
        i64 end = hi - pos < 4 ? hi : pos + 4;
        if (!win_ptr || begin < win_lo || end > win_hi) {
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
            size_t got = 0;
            enum FisktaErr err = io_view_at(io, win_lo, len, len, &win_ptr, &got);
            if (err != FISKTA_E_OK || got < len) {
                return FISKTA_E_IO;
            }
        }
        if (forward) {
            // Fast 8-byte ASCII SWAR run: every byte < 0x80 is a 1-byte char.
            while (delta >= 8 && cur + 8 <= win_hi) {
                u64 w;
                memcpy(&w, win_ptr + (cur - win_lo), 8);
                if ((w & 0x8080808080808080ULL) != 0) {
                    break;
                }
                cur += 8;
                delta -= 8;
            }
            if (delta == 0 || cur >= hi) {
                break;
            }
            if (cur + 4 > win_hi && win_hi < hi) {
                continue;
            }
            size_t index = (size_t)(cur - win_lo);
            cur += char_len_core(win_ptr + index, win_hi - cur);
            --delta;
        } else {
            // Fast 8-byte ASCII SWAR run backward: ASCII bytes never continue multi-byte UTF-8.
            while (delta <= -8 && cur - 8 >= win_lo) {
                u64 w;
                memcpy(&w, win_ptr + (cur - 8 - win_lo), 8);
                if ((w & 0x8080808080808080ULL) != 0) {
                    break;
                }
                cur -= 8;
                delta += 8;
            }
            if (delta == 0 || cur <= lo) {
                break;
            }
            if (cur - 4 < win_lo && win_lo > lo) {
                continue;
            }
            size_t index = (size_t)(cur - 1 - win_lo);
            cur = win_lo + (i64)char_start(win_ptr, (size_t)(win_hi - win_lo), index);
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

    // Read the block once (using io_view_at for zero-copy in memory mode and
    // populating the read cache in disk mode), then count LFs per subchunk.
    for (i32 sc = 0; sc < sub_count; ++sc) {
        e->lf_counts[sc] = 0;
    }
    i64 scan_pos = block_lo;
    while (scan_pos < block_hi) {
        size_t want = (size_t)(block_hi - scan_pos);
        const unsigned char* data = NULL;
        size_t n = 0;
        enum FisktaErr err = io_view_at(io, scan_pos, want, want, &data, &n);
        if (err != FISKTA_E_OK) {
            return err;
        }
        if (n == 0) {
            break;
        }
        const unsigned char* p = data;
        const unsigned char* end = data + n;
        while (p < end && (p = memchr(p, '\n', (size_t)(end - p))) != NULL) {
            size_t rel = (size_t)((scan_pos - block_lo) + (i64)(p - data));
            size_t sc = rel / IDX_SUB;
            if (sc < (size_t)sub_count) {
                e->lf_counts[sc]++;
            }
            p++;
        }
        scan_pos += (i64)n;
    }

    e->block_lo = block_lo;
    e->block_hi = block_hi;
    e->gen = ++io->line_idx_gen;
    e->in_use = true;

    *out = e;
    return FISKTA_E_OK;
}
