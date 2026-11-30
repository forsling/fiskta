#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "search_literal.h"
#include "util.h"
#include <string.h>
#include <sys/types.h>

#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
#define fseeko _fseeki64
#define ftello _ftelli64
#endif

// BK_BLK constant is defined in fileio.h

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
static bool bmh_find_first(const unsigned char* text, size_t text_len,
    const unsigned char* needle, size_t nlen, const size_t shift[256], size_t* pos_out)
{
    if (nlen == 0 || nlen > text_len) {
        return false;
    }
    size_t pos = 0;
    while (pos <= text_len - nlen) {
        unsigned char last = text[pos + nlen - 1];
        if (last == needle[nlen - 1] && memcmp(text + pos, needle, nlen) == 0) {
            *pos_out = pos;
            return true;
        }
        pos += shift[last];
    }
    return false;
}

// Rightmost occurrence of needle in text.
static bool bmh_find_last(const unsigned char* text, size_t text_len,
    const unsigned char* needle, size_t nlen, const size_t shift[256], size_t* pos_out)
{
    if (nlen == 0 || nlen > text_len) {
        return false;
    }
    size_t pos = text_len - nlen;
    for (;;) {
        unsigned char first = text[pos];
        if (first == needle[0] && memcmp(text + pos, needle, nlen) == 0) {
            *pos_out = pos;
            return true;
        }
        size_t step = shift[first];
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

    // Overlap between consecutive blocks so boundary-spanning matches are seen
    size_t overlap = nlen - 1;
    if (overlap >= io->buf_cap) {
        overlap = io->buf_cap - 1;
    }

    size_t shift[256];

    if (dir == DIR_FWD) {
        bmh_build_forward(needle, nlen, shift);

        i64 pos = win_lo;
        while (pos < win_hi) {
            i64 block_lo = pos;
            i64 block_hi = block_lo + (i64)io->buf_cap;
            if (block_hi > win_hi) {
                block_hi = win_hi;
            }

            size_t n;
            enum FisktaErr read_err = io_read_at(io, block_lo, io->buf, (size_t)(block_hi - block_lo), &n);
            if (read_err != FISKTA_E_OK) {
                return read_err;
            }
            if (n == 0) {
                break;
            }

            size_t local;
            if (bmh_find_first(io->buf, n, needle, nlen, shift, &local)) {
                *ms = block_lo + (i64)local;
                *me = *ms + (i64)nlen;
                return FISKTA_E_OK;
            }

            if (block_hi == win_hi) {
                break;
            }
            pos = block_hi - (i64)overlap; // retain overlap for boundary matches
            if (pos <= block_lo) {
                pos = block_hi; // guard
            }
        }
        return FISKTA_E_NO_MATCH;
    }

    // Backward: scan blocks from the right. Every match in a block starts after
    // every match seen only in blocks further left, so the first block with a
    // match holds the rightmost match and we can stop there.
    bmh_build_backward(needle, nlen, shift);

    i64 block_len = (i64)BK_BLK;
    if (block_len > (i64)io->buf_cap) {
        block_len = (i64)io->buf_cap;
    }
    for (i64 pos = win_hi; pos > win_lo; pos -= (block_len - (i64)overlap)) {
        i64 block_hi = pos;
        i64 block_lo = block_hi - block_len;
        if (block_lo < win_lo) {
            block_lo = win_lo;
        }

        size_t n;
        enum FisktaErr read_err = io_read_at(io, block_lo, io->buf, (size_t)(block_hi - block_lo), &n);
        if (read_err != FISKTA_E_OK) {
            return read_err;
        }
        if (n == 0) {
            break;
        }

        size_t local;
        if (bmh_find_last(io->buf, n, needle, nlen, shift, &local)) {
            *ms = block_lo + (i64)local;
            *me = *ms + (i64)nlen;
            return FISKTA_E_OK;
        }

        if (block_lo == win_lo) {
            break;
        }
    }

    return FISKTA_E_NO_MATCH;
}
