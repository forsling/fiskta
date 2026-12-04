#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 199309L
#endif
#include "util.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdalign.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

void arena_init(Arena* a, void* mem, size_t cap)
{
    if (!a) {
        return;
    }
    a->base = (unsigned char*)mem;
    a->cap = cap;
    a->off = 0;
}

bool arena_reserve(Arena* a, size_t n, size_t align, size_t* off_out)
{
    if (!a) {
        return false;
    }

    size_t a0 = align ? align : alignof(max_align_t);
    if ((a0 & (a0 - 1)) != 0) {
        return false;
    }

    // Align the absolute address, not just the offset: callers may hand us a
    // block that is not max-aligned. A NULL base (measuring arena) behaves as
    // an address-0 block, i.e. offset alignment.
    size_t p = a->off;
    size_t mis = (size_t)(((uintptr_t)a->base + p) & (uintptr_t)(a0 - 1));
    if (mis) {
        size_t add = a0 - mis;
        if (SIZE_MAX - p < add) {
            return false;
        }
        p += add;
    }

    if (p > a->cap || n > a->cap - p) {
        return false;
    }

    a->off = p + n;
    if (off_out) {
        *off_out = p;
    }
    return true;
}

void* arena_alloc(Arena* a, size_t n, size_t align)
{
    size_t off;
    if (!a || !a->base || !arena_reserve(a, n, align, &off)) {
        return NULL;
    }
    return a->base + off;
}

size_t safe_align(size_t x, size_t align)
{
    if (align <= 1) {
        return x;
    }
    size_t rem = x % align;
    if (rem == 0) {
        return x;
    }
    size_t add = align - rem;
    if (SIZE_MAX - x < add) {
        return SIZE_MAX;
    }
    return x + add;
}

int add_overflow(size_t a, size_t b, size_t* out)
{
    if (SIZE_MAX - a < b) {
        return 1;
    }
    if (out) {
        *out = a + b;
    }
    return 0;
}

int mul_overflow(size_t a, size_t b, size_t* out)
{
    if (b != 0 && a > SIZE_MAX / b) {
        return 1;
    }
    if (out) {
        *out = a * b;
    }
    return 0;
}

void sleep_msec(int msec)
{
    if (msec <= 0) {
        return;
    }

#ifdef _WIN32
    Sleep((DWORD)msec);
#else
    struct timespec req;
    req.tv_sec = msec / 1000;
    req.tv_nsec = (long)(msec % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {
    }
#endif
}

const unsigned char* fiskta_memrchr(const unsigned char* buf, unsigned char ch, size_t len)
{
    if (!buf || len == 0) {
        return NULL;
    }
#if defined(__GLIBC__) || defined(__linux__)
    return (const unsigned char*)memrchr(buf, (int)ch, len);
#else
    u64 mask = (u64)ch * 0x0101010101010101ULL;
    while (len >= 8) {
        len -= 8;
        u64 w;
        memcpy(&w, buf + len, 8);
        u64 x = w ^ mask;
        if (((x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL) != 0) {
            for (size_t i = 8; i > 0; --i) {
                if (buf[len + i - 1] == ch) {
                    return buf + len + i - 1;
                }
            }
        }
    }
    while (len > 0) {
        --len;
        if (buf[len] == ch) {
            return buf + len;
        }
    }
    return NULL;
#endif
}

bool string_eq(FisktaString a, FisktaString b)
{
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    if (!a.bytes || !b.bytes) {
        return false;
    }
    return memcmp(a.bytes, b.bytes, (size_t)a.len) == 0;
}

bool string_eq_cstr(FisktaString s, const char* literal)
{
    if (!literal) {
        return s.len == 0;
    }
    return string_eq(s, string_from_cstr(literal));
}

char string_first(FisktaString s)
{
    if (!s.bytes || s.len <= 0) {
        return '\0';
    }
    return s.bytes[0];
}

FisktaString string_from_cstr(const char* s)
{
    if (!s) {
        return (FisktaString) { NULL, 0 };
    }
    return (FisktaString) { s, strlen(s) };
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

FisktaString parse_hex_to_bytes(FisktaString hex_str, char* str_pool, size_t* str_pool_off, size_t str_pool_cap, enum FisktaErr* err_out)
{
    FisktaString out = { 0 };
    if (err_out) {
        *err_out = FISKTA_E_OK;
    }

    size_t hex_digit_count = 0;
    for (size_t i = 0; i < hex_str.len; ++i) {
        unsigned char c = (unsigned char)hex_str.bytes[i];
        if (isspace(c)) {
            continue;
        }
        if (hex_value((char)c) < 0) {
            goto bad_hex;
        }
        hex_digit_count++;
    }

    if (hex_digit_count == 0 || (hex_digit_count % 2) != 0) {
        goto bad_hex;
    }

    size_t byte_count = hex_digit_count / 2;
    size_t new_off;
    if (add_overflow(*str_pool_off, byte_count, &new_off) || new_off > str_pool_cap) {
        if (err_out) {
            *err_out = FISKTA_E_CAPACITY;
        }
        return out;
    }

    char* dst = str_pool ? str_pool + *str_pool_off : NULL; // NULL: count-only
    size_t dst_pos = 0;
    int pending_nibble = -1;

    for (size_t i = 0; i < hex_str.len; ++i) {
        unsigned char c = (unsigned char)hex_str.bytes[i];
        if (isspace(c)) {
            continue;
        }

        int nibble = hex_value((char)c);
        if (nibble < 0) {
            goto bad_hex;
        }

        if (pending_nibble < 0) {
            pending_nibble = nibble;
        } else {
            if (dst) {
                dst[dst_pos] = (char)((pending_nibble << 4) | nibble);
            }
            dst_pos++;
            pending_nibble = -1;
        }
    }

    *str_pool_off = new_off;
    out.bytes = dst;
    out.len = byte_count;
    return out;

bad_hex:
    if (err_out) {
        *err_out = FISKTA_E_BAD_HEX;
    }
    return out;
}

// Calculate the length of a string after escape sequence processing
// without actually allocating or processing it
size_t calculate_escaped_string_length(FisktaString str)
{
    size_t src_len = str.len;
    size_t dst_len = 0;

    for (size_t i = 0; i < src_len; i++) {
        if (str.bytes[i] == '\\' && i + 1 < src_len) {
            char esc = str.bytes[i + 1];
            if (esc == 'n' || esc == 't' || esc == 'r' || esc == '0' || esc == '\\') {
                dst_len++;
                i++;
                continue;
            }
            if (esc == 'c' || esc == 'C') {
                // Cursor marks do not emit bytes; keep sizing aligned with parse_string_to_bytes().
                i++;
                continue;
            }
            if (esc == 'x') {
                // Check if there are enough characters for \xHH
                if (i + 3 < src_len) {
                    int hi = hex_value(str.bytes[i + 2]);
                    int lo = hex_value(str.bytes[i + 3]);
                    if (hi >= 0 && lo >= 0) {
                        dst_len++;
                        i += 3;
                        continue;
                    }
                }
            }
            // Backslash followed by something else - count as single character
            dst_len++;
            continue;
        }
        dst_len++;
    }

    return dst_len;
}

FisktaString parse_string_to_bytes(FisktaString str, char* str_pool, size_t* str_pool_off, size_t str_pool_cap, enum FisktaErr* err_out, i32* cursor_marks_out, i32* cursor_offsets_out)
{
    FisktaString out = { 0 };
    if (err_out) {
        *err_out = FISKTA_E_OK;
    }
    if (cursor_marks_out) {
        *cursor_marks_out = 0;
    }

    size_t src_len = str.len;
    size_t dst_len = 0;

    for (size_t i = 0; i < src_len; i++) {
        if (str.bytes[i] == '\\' && i + 1 < src_len) {
            char esc = str.bytes[i + 1];
            if (esc == 'n' || esc == 't' || esc == 'r' || esc == '0' || esc == '\\') {
                dst_len++;
                i++;
                continue;
            }
            if (esc == 'c' || esc == 'C') {
                // Cursor marks don't add bytes to output, just track positions.
                // They only have meaning where the caller collects them
                // (print/echo); elsewhere they are rejected, not dropped.
                if (!cursor_marks_out) {
                    goto parse_err;
                }
                i++;
                continue;
            }
            if (esc == 'x') {
                if (i + 3 >= src_len) {
                    goto parse_err;
                }
                int hi = hex_value(str.bytes[i + 2]);
                int lo = hex_value(str.bytes[i + 3]);
                if (hi < 0 || lo < 0) {
                    goto parse_err;
                }
                dst_len++;
                i += 3;
                continue;
            }
            dst_len++;
            continue;
        }
        dst_len++;
    }

    size_t new_off;
    if (add_overflow(*str_pool_off, dst_len, &new_off) || new_off > str_pool_cap) {
        if (err_out) {
            *err_out = FISKTA_E_CAPACITY;
        }
        return out;
    }

    // str_pool == NULL: count-only (validate and reserve, store nothing)
    char* dst = str_pool ? str_pool + *str_pool_off : NULL;
    size_t dst_pos = 0;
#define PUT_BYTE(c)                     \
    do {                                \
        if (dst) {                      \
            dst[dst_pos] = (char)(c);   \
        }                               \
        dst_pos++;                      \
    } while (0)

    for (size_t i = 0; i < src_len; i++) {
        if (str.bytes[i] == '\\' && i + 1 < src_len) {
            char esc = str.bytes[i + 1];
            if (esc == 'n') {
                PUT_BYTE('\n');
                i++;
                continue;
            }
            if (esc == 't') {
                PUT_BYTE('\t');
                i++;
                continue;
            }
            if (esc == 'r') {
                PUT_BYTE('\r');
                i++;
                continue;
            }
            if (esc == '0') {
                PUT_BYTE('\0');
                i++;
                continue;
            }
            if (esc == '\\') {
                PUT_BYTE('\\');
                i++;
                continue;
            }
            if (esc == 'c' || esc == 'C') {
                // Track offset where cursor should be inserted
                if (cursor_offsets_out) {
                    cursor_offsets_out[*cursor_marks_out] = (i32)dst_pos;
                }
                (*cursor_marks_out)++;
                i++;
                continue;
            }
            if (esc == 'x') {
                if (i + 3 >= src_len) {
                    goto parse_err;
                }
                int hi = hex_value(str.bytes[i + 2]);
                int lo = hex_value(str.bytes[i + 3]);
                if (hi < 0 || lo < 0) {
                    goto parse_err;
                }
                PUT_BYTE((char)((hi << 4) | lo));
                i += 3;
                continue;
            }
            PUT_BYTE('\\');
            continue;
        }
        PUT_BYTE(str.bytes[i]);
    }

#undef PUT_BYTE
    *str_pool_off = new_off;
    out.bytes = dst;
    out.len = dst_len;
    return out;

parse_err:
    if (err_out) {
        *err_out = FISKTA_E_PARSE;
    }
    return (FisktaString) { 0 };
}

// Parser-specific string helpers

bool string_char_in_set(char c, const char* set)
{
    if (!set) {
        return false;
    }
    for (const char* p = set; *p; p++) {
        if (*p == c) {
            return true;
        }
    }
    return false;
}

bool string_is_valid_label(FisktaString s)
{
    if (s.len <= 0 || s.len > FISKTA_MAX_LABEL_LEN || !s.bytes) {
        return false;
    }

    // First character must be A-Z
    if (s.bytes[0] < 'A' || s.bytes[0] > 'Z') {
        return false;
    }

    // Remaining characters must be A-Z, 0-9, _, or -
    for (size_t i = 1; i < s.len; i++) {
        char c = s.bytes[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }

    return true;
}

bool string_copy_to_buffer(FisktaString src, char* dst, size_t dst_cap)
{
    if (!dst || dst_cap == 0 || !src.bytes) {
        return false;
    }

    size_t copy_len = src.len;
    if (copy_len >= dst_cap) {
        return false; // Would truncate
    }

    memcpy(dst, src.bytes, copy_len);
    dst[copy_len] = '\0';
    return true;
}

static bool parse_unit_suffix(FisktaString s, size_t* unit_start, FisktaUnit* unit)
{
    if (s.len == 0) {
        return false;
    }

    char last = s.bytes[s.len - 1];
    switch (last) {
    case 'b':
        *unit = FISKTA_UNIT_BYTES;
        break;
    case 'l':
        *unit = FISKTA_UNIT_LINES;
        break;
    case 'c':
        *unit = FISKTA_UNIT_CHARS;
        break;
    default:
        return false;
    }

    *unit_start = s.len - 1;
    return true;
}

static bool parse_number_part(FisktaString s, size_t unit_start, u64* out)
{
    if (unit_start == 0) {
        return false;
    }

    u64 result = 0;
    for (size_t i = 0; i < unit_start; i++) {
        char c = s.bytes[i];
        if (c < '0' || c > '9') {
            return false;
        }

        u64 digit = (u64)(c - '0');
        if (result > (UINT64_MAX - digit) / 10) {
            return false; // Overflow
        }

        result = result * 10 + digit;
    }

    *out = result;
    return true;
}

bool string_try_parse_unsigned(FisktaString s, u64* out, FisktaUnit* unit)
{
    if (!s.bytes || s.len <= 0 || !out || !unit) {
        return false;
    }

    size_t unit_start;
    if (!parse_unit_suffix(s, &unit_start, unit)) {
        return false;
    }

    return parse_number_part(s, unit_start, out);
}

bool string_try_parse_signed(FisktaString s, i64* out, FisktaUnit* unit)
{
    if (!s.bytes || s.len == 0 || !out || !unit) {
        return false;
    }

    size_t start = 0;
    bool negative = false;

    // Check for sign
    if (s.bytes[0] == '+') {
        start = 1;
    } else if (s.bytes[0] == '-') {
        start = 1;
        negative = true;
    }

    if (start >= s.len) {
        return false;
    }

    // Create substring without sign
    FisktaString unsigned_part = { s.bytes + start, s.len - start };

    u64 unsigned_val;
    if (!string_try_parse_unsigned(unsigned_part, &unsigned_val, unit)) {
        return false;
    }

    if (negative) {
        u64 limit = (u64)INT64_MAX + 1;
        if (unsigned_val > limit) {
            return false; // Would overflow
        }
        if (unsigned_val == limit) {
            *out = INT64_MIN;
        } else {
            *out = -(i64)unsigned_val;
        }
    } else {
        if (unsigned_val > (u64)INT64_MAX) {
            return false; // Would overflow
        }
        *out = (i64)unsigned_val;
    }

    return true;
}

void convert_tokens_to_strings(char** tokens, i32 token_count, FisktaString* out)
{
    for (i32 i = 0; i < token_count; i++) {
        out[i] = string_from_cstr(tokens[i]);
    }
}

i32 tokenize_ops_string(const char* s, FisktaString* out, i32 max_tokens, char* scratch_buf, size_t scratch_cap)
{
    size_t boff = 0;
    i32 ntok = 0;
    size_t token_start = 0;

    enum { S_WS,
        S_TOKEN,
        S_SQ,
        S_DQ } st
        = S_WS;
    const char* p = s;

    while (*p && ntok < max_tokens) {
        unsigned char c = (unsigned char)*p;

        if (st == S_WS) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                p++;
                continue;
            }
            if (c == '\'' || c == '"') {
                if (boff >= scratch_cap - 1) {
                    return TOKENIZE_ERR_TOO_LONG;
                }
                token_start = (size_t)boff;
                st = (c == '\'') ? S_SQ : S_DQ;
                p++;
                continue;
            }
            // Start token
            if (boff >= scratch_cap - 1) {
                return TOKENIZE_ERR_TOO_LONG;
            }
            token_start = (size_t)boff;
            st = S_TOKEN;
            continue;
        }
        if (st == S_TOKEN) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                // End token
                out[ntok].bytes = scratch_buf + token_start;
                out[ntok].len = boff - token_start;
                ntok++;
                st = S_WS;
                p++;
                continue;
            }
            if (c == '\'') {
                st = S_SQ;
                p++;
                continue;
            }
            if (c == '"') {
                st = S_DQ;
                p++;
                continue;
            }
            // Regular character
            if (boff >= scratch_cap - 1) {
                return TOKENIZE_ERR_TOO_LONG;
            }
            scratch_buf[boff++] = (char)c;
            p++;
            continue;
        }
        if (st == S_SQ) {
            if (c == '\'') {
                st = S_TOKEN;
                p++;
                continue;
            }
            if (boff >= scratch_cap - 1) {
                return TOKENIZE_ERR_TOO_LONG;
            }
            scratch_buf[boff++] = (char)c;
            p++;
            continue;
        }
        if (st == S_DQ) {
            if (c == '"') {
                st = S_TOKEN;
                p++;
                continue;
            }
            if (c == '\\' && p[1]) {
                unsigned char esc = (unsigned char)p[1];
                if (esc == '"' || esc == '\\') {
                    if (boff >= scratch_cap - 1) {
                        return TOKENIZE_ERR_TOO_LONG;
                    }
                    scratch_buf[boff++] = (char)esc;
                    p += 2;
                    continue;
                }
            }
            if (boff >= scratch_cap - 1) {
                return TOKENIZE_ERR_TOO_LONG;
            }
            scratch_buf[boff++] = (char)c;
            p++;
            continue;
        }
    }

    // Reject unterminated quotes (only meaningful if we consumed all input)
    if ((st == S_SQ || st == S_DQ) && *p == '\0') {
        return TOKENIZE_ERR_UNTERMINATED_QUOTE;
    }

    // Handle final token
    if (st == S_TOKEN) {
        if (ntok >= max_tokens) {
            return TOKENIZE_ERR_TOO_MANY_TOKENS;
        }
        out[ntok].bytes = scratch_buf + token_start;
        out[ntok].len = (size_t)boff - token_start;
        ntok++;
    }

    // If we stopped the loop because ntok hit max_tokens, check for remaining input
    if (ntok == max_tokens) {
        while (*p) {
            unsigned char c = (unsigned char)*p;
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                return TOKENIZE_ERR_TOO_MANY_TOKENS; // More tokens remain
            }
            p++;
        }
    }

    return ntok;
}
