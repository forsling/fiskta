#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "search_literal.h"
#include "util.h"
#include <string.h>
#include <sys/types.h>

// Adaptive chunking starts small so near-cursor matches avoid faulting
// multi-megabyte buffers, then ramps up for long scans.
#define LIT_INITIAL_CHUNK ((size_t)64 * 1024)
#define LIT_FAST_FALSE_HIT_LIMIT 64

/*******************************
 * BOYER-MOORE-HORSPOOL SEARCH *
 *******************************/

// Bad-character shift table for a forward scan (keyed by the window's last byte).
static void bmh_build_forward(const unsigned char* needle, size_t nlen, size_t shift[256])
{
    for (size_t i = 0; i < 256; ++i) {
        shift[i] = nlen;
    }
    for (size_t i = 0; i + 1 < nlen; ++i) {
        shift[needle[i]] = nlen - 1 - i;
    }
}

// Mirror table for a backward scan (keyed by the window's first byte).
static void bmh_build_backward(const unsigned char* needle, size_t nlen, size_t shift[256])
{
    for (size_t i = 0; i < 256; ++i) {
        shift[i] = nlen;
    }
    for (size_t i = nlen - 1; i > 0; --i) {
        shift[needle[i]] = i;
    }
}

// Leftmost occurrence of needle in text.
// Uses SIMD-accelerated memchr on the needle's last byte (zero setup cost),
// falling back to BMH if the anchor byte is overly frequent.
static bool find_first_bytes(const unsigned char* text, size_t text_len,
    const unsigned char* needle, size_t nlen,
    size_t shift[256], bool* shift_ready, size_t* pos_out)
{
    if (nlen == 0 || nlen > text_len) {
        return false;
    }
    if (nlen == 1) {
        const unsigned char* hit = memchr(text, needle[0], text_len);
        if (!hit) {
            return false;
        }
        *pos_out = (size_t)(hit - text);
        return true;
    }

    unsigned char first = needle[0];
    unsigned char last = needle[nlen - 1];
    size_t pos = 0;

    if (!*shift_ready) {
        const unsigned char* p = text + (nlen - 1);
        const unsigned char* end = text + text_len;
        int false_hits = 0;
        while (p < end) {
            const unsigned char* hit = memchr(p, last, (size_t)(end - p));
            if (!hit) {
                return false;
            }
            const unsigned char* cand = hit - (nlen - 1);
            if (cand[0] == first && (nlen == 2 || memcmp(cand + 1, needle + 1, nlen - 2) == 0)) {
                *pos_out = (size_t)(cand - text);
                return true;
            }
            p = hit + 1;
            if (++false_hits >= LIT_FAST_FALSE_HIT_LIMIT && nlen >= 4) {
                bmh_build_forward(needle, nlen, shift);
                *shift_ready = true;
                pos = (size_t)(p - text) - (nlen - 1);
                break;
            }
        }
        if (!*shift_ready) {
            return false;
        }
    }

    while (pos <= text_len - nlen) {
        unsigned char c = text[pos + nlen - 1];
        if (c == last && text[pos] == first && (nlen == 2 || memcmp(text + pos + 1, needle + 1, nlen - 2) == 0)) {
            *pos_out = pos;
            return true;
        }
        pos += shift[c];
    }
    return false;
}

// Rightmost occurrence of needle in text.
// Uses fiskta_memrchr on the needle's first byte, falling back to backward BMH
// if the anchor byte is overly frequent.
static bool find_last_bytes(const unsigned char* text, size_t text_len,
    const unsigned char* needle, size_t nlen,
    size_t shift[256], bool* shift_ready, size_t* pos_out)
{
    if (nlen == 0 || nlen > text_len) {
        return false;
    }
    if (nlen == 1) {
        const unsigned char* hit = fiskta_memrchr(text, needle[0], text_len);
        if (!hit) {
            return false;
        }
        *pos_out = (size_t)(hit - text);
        return true;
    }

    unsigned char first = needle[0];
    unsigned char last = needle[nlen - 1];
    size_t pos = text_len - nlen;

    if (!*shift_ready) {
        size_t search_len = text_len - nlen + 1;
        int false_hits = 0;
        while (search_len > 0) {
            const unsigned char* hit = fiskta_memrchr(text, first, search_len);
            if (!hit) {
                return false;
            }
            if (hit[nlen - 1] == last && (nlen == 2 || memcmp(hit + 1, needle + 1, nlen - 2) == 0)) {
                *pos_out = (size_t)(hit - text);
                return true;
            }
            search_len = (size_t)(hit - text);
            if (++false_hits >= LIT_FAST_FALSE_HIT_LIMIT && nlen >= 4) {
                if (search_len == 0) {
                    return false;
                }
                bmh_build_backward(needle, nlen, shift);
                *shift_ready = true;
                pos = search_len - 1;
                break;
            }
        }
        if (!*shift_ready) {
            return false;
        }
    }

    for (;;) {
        unsigned char c = text[pos];
        if (c == first && text[pos + nlen - 1] == last && (nlen == 2 || memcmp(text + pos + 1, needle + 1, nlen - 2) == 0)) {
            *pos_out = pos;
            return true;
        }
        size_t step = shift[c];
        if (pos < step) {
            return false;
        }
        pos -= step;
    }
}

/*****************
 * STRING SEARCH *
 *****************/

enum FisktaErr literal_search_window(File* io, i64 win_lo, i64 win_hi,
    const unsigned char* needle, size_t nlen,
    enum Dir dir, i64* ms, i64* me)
{
    if (nlen == 0) {
        return FISKTA_E_BAD_NEEDLE;
    }

    // Clamp window to file bounds (be permissive; callers may pass slightly OOB)
    win_lo = clamp64(win_lo, 0, io->size);
    win_hi = clamp64(win_hi, 0, io->size);

    if (win_lo >= win_hi || (i64)nlen > win_hi - win_lo) {
        return FISKTA_E_NO_MATCH;
    }

    size_t shift[256];
    bool shift_ready = false;

    // Fast path for in-memory buffers (including in-RAM stdin): zero-copy single scan.
    if (io->mode == FILE_MODE_MEMORY) {
        const unsigned char* data = io->mem.data + win_lo;
        size_t span = (size_t)(win_hi - win_lo);
        size_t local = 0;
        bool found = (dir == DIR_FWD)
            ? find_first_bytes(data, span, needle, nlen, shift, &shift_ready, &local)
            : find_last_bytes(data, span, needle, nlen, shift, &shift_ready, &local);
        if (!found) {
            return FISKTA_E_NO_MATCH;
        }
        *ms = win_lo + (i64)local;
        *me = *ms + (i64)nlen;
        return FISKTA_E_OK;
    }

    if (io->buf_cap == 0) {
        return FISKTA_E_IO;
    }

    // Overlap between consecutive blocks so boundary-spanning matches are seen
    size_t overlap = nlen - 1;
    if (overlap >= io->buf_cap) {
        overlap = io->buf_cap - 1;
    }

    if (dir == DIR_FWD) {
        size_t chunk = LIT_INITIAL_CHUNK;
        if (chunk < nlen * 2) {
            chunk = nlen * 2;
        }
        if (chunk > io->buf_cap) {
            chunk = io->buf_cap;
        }

        i64 pos = win_lo;
        while (pos < win_hi) {
            i64 rem = win_hi - pos;
            size_t want = rem < (i64)chunk ? (size_t)rem : chunk;
            size_t min_need = rem < (i64)nlen ? (size_t)rem : nlen;
            if (min_need > want) {
                min_need = want;
            }

            const unsigned char* data = NULL;
            size_t n = 0;
            enum FisktaErr read_err = io_view_at(io, pos, min_need, want, &data, &n);
            if (read_err != FISKTA_E_OK) {
                return read_err;
            }
            if (n < nlen) {
                break;
            }

            size_t local = 0;
            if (find_first_bytes(data, n, needle, nlen, shift, &shift_ready, &local)) {
                *ms = pos + (i64)local;
                *me = *ms + (i64)nlen;
                return FISKTA_E_OK;
            }

            i64 block_hi = pos + (i64)n;
            if (block_hi >= win_hi) {
                break;
            }
            i64 next_pos = block_hi - (i64)overlap;
            if (next_pos <= pos) {
                next_pos = block_hi; // guard
            }
            pos = next_pos;

            // Ramp up read chunk size on sustained scans
            if (chunk < io->buf_cap) {
                size_t grown = chunk <= io->buf_cap / 4 ? chunk * 4 : io->buf_cap;
                chunk = grown;
            }
        }
        return FISKTA_E_NO_MATCH;
    }

    // Backward: scan blocks from the right. Every match in a block starts after
    // every match seen only in blocks further left, so the first block with a
    // match holds the rightmost match and we can stop there.
    size_t max_blk = (size_t)BK_BLK;
    if (max_blk > io->buf_cap) {
        max_blk = io->buf_cap;
    }
    size_t chunk = LIT_INITIAL_CHUNK;
    if (chunk < nlen * 2) {
        chunk = nlen * 2;
    }
    if (chunk > max_blk) {
        chunk = max_blk;
    }

    i64 pos = win_hi;
    while (pos > win_lo) {
        i64 block_hi = pos;
        i64 block_lo = block_hi - (i64)chunk;
        if (block_lo < win_lo) {
            block_lo = win_lo;
        }
        size_t want = (size_t)(block_hi - block_lo);
        const unsigned char* data = NULL;
        size_t n = 0;
        enum FisktaErr read_err = io_view_at(io, block_lo, want, want, &data, &n);
        if (read_err != FISKTA_E_OK) {
            return read_err;
        }
        if (n < nlen) {
            break;
        }

        size_t local = 0;
        if (find_last_bytes(data, n, needle, nlen, shift, &shift_ready, &local)) {
            *ms = block_lo + (i64)local;
            *me = *ms + (i64)nlen;
            return FISKTA_E_OK;
        }

        if (block_lo <= win_lo) {
            break;
        }
        i64 next_hi = block_lo + (i64)overlap;
        if (next_hi >= pos) {
            next_hi = block_lo; // guard
        }
        pos = next_hi;

        // Ramp up read chunk size on sustained backward scans
        if (chunk < max_blk) {
            size_t grown = chunk <= max_blk / 4 ? chunk * 4 : max_blk;
            chunk = grown;
        }
    }

    return FISKTA_E_NO_MATCH;
}
