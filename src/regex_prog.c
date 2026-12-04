#include "regex_prog.h"
#include "error.h"
#include "fiskta.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*****************************
 * CHARACTER CLASS UTILITIES *
 *****************************/

static inline void cls_clear(ReClass* c) { memset(c->bits, 0, sizeof c->bits); }
static inline void cls_set(ReClass* c, unsigned char ch) { c->bits[ch >> 3] |= (unsigned char)(1U << (ch & 7)); }
static inline void cls_set_range(ReClass* c, unsigned char a, unsigned char b)
{
    if (a > b) {
        unsigned char t = a;
        a = b;
        b = t;
    }
    for (unsigned v = a;; ++v) {
        cls_set(c, (unsigned char)v);
        if (v == b) {
            break;
        }
    }
}
static inline void cls_set_ws(ReClass* c)
{
    cls_set(c, ' ');
    cls_set(c, '\t');
    cls_set(c, '\n');
    cls_set(c, '\r');
    cls_set(c, '\v');
    cls_set(c, '\f');
}
static inline void cls_set_digit(ReClass* c) { cls_set_range(c, '0', '9'); }
static inline void cls_set_word(ReClass* c)
{
    cls_set_range(c, '0', '9');
    cls_set_range(c, 'A', 'Z');
    cls_set_range(c, 'a', 'z');
    cls_set(c, '_');
}

/***********************
 * INSTRUCTION BUILDER *
 ***********************/

typedef struct {
    FisktaReProg* out;
    ReInst* ins;
    int nins, ins_cap;
    ReClass* cls;
    int ncls, cls_cap;
    int next_counter_id; // For allocating counter IDs to quantified groups
    unsigned char has_lazy; // 1 if any lazy quantifier seen
    FisktaString pattern; // Pattern being compiled (for error messages)
    ReInst sink_ins; // Write target in count-only mode (ins == NULL)
} ReB;

// Instruction slot for writing/patching. In count-only mode (no instruction
// storage) all writes land in a throwaway sink; the compiler never reads
// instructions back, so counts and errors are identical in both modes.
static inline ReInst* ins_at(ReB* b, int pc)
{
    return b->ins ? &b->ins[pc] : &b->sink_ins;
}

static enum FisktaErr emit_inst(ReB* b, ReOp op, int x, int y, unsigned char ch, int cls_idx, int* out_idx)
{
    if (b->nins >= b->ins_cap) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: pattern too complex (needs %d+ instructions, max %d); reduce alternations/quantifiers",
            b->nins + 1, b->ins_cap);
        return FISKTA_E_CAPACITY;
    }
    int idx = b->nins++;
    ReInst* in = ins_at(b, idx);
    in->op = op;
    in->x = x;
    in->y = y;
    in->ch = ch;
    in->cls_idx = cls_idx;
    if (out_idx) {
        *out_idx = idx;
    }
    return FISKTA_E_OK;
}

static enum FisktaErr emit_class(ReB* b, const ReClass* src, int* idx_out)
{
    if (b->ncls >= b->cls_cap) {
        error_set(FISKTA_E_CAPACITY, -1,
            "regex: too many character classes (needs %d+, max %d); simplify pattern",
            b->ncls + 1, b->cls_cap);
        return FISKTA_E_CAPACITY;
    }
    if (b->cls) {
        b->cls[b->ncls] = *src;
    }
    *idx_out = b->ncls++;
    return FISKTA_E_OK;
}

/**************************
 * CHARACTER CLASS PARSER *
 **************************/

#define MAX_RE_COMPILE_DEPTH 100

static int re_hex_digit(char c)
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

// Decode a single-byte escape sequence where *i_inout points to the char after '\'.
// Advances *i_inout past the escape sequence.
static enum FisktaErr parse_re_escape_byte(FisktaString pat, size_t* i_inout, unsigned char* out_ch)
{
    size_t i = *i_inout;
    if (i >= pat.len) {
        return FISKTA_E_PARSE;
    }
    switch (pat.bytes[i]) {
    case 'n':
        *out_ch = '\n';
        *i_inout = i + 1;
        return FISKTA_E_OK;
    case 't':
        *out_ch = '\t';
        *i_inout = i + 1;
        return FISKTA_E_OK;
    case 'r':
        *out_ch = '\r';
        *i_inout = i + 1;
        return FISKTA_E_OK;
    case 'f':
        *out_ch = '\f';
        *i_inout = i + 1;
        return FISKTA_E_OK;
    case 'v':
        *out_ch = '\v';
        *i_inout = i + 1;
        return FISKTA_E_OK;
    case '0':
        *out_ch = '\0';
        *i_inout = i + 1;
        return FISKTA_E_OK;
    case 'x': {
        if (i + 2 >= pat.len) {
            error_set(FISKTA_E_PARSE, -1, "regex: incomplete \\xHH escape");
            return FISKTA_E_PARSE;
        }
        int hi = re_hex_digit(pat.bytes[i + 1]);
        int lo = re_hex_digit(pat.bytes[i + 2]);
        if (hi < 0 || lo < 0) {
            error_set(FISKTA_E_PARSE, -1, "regex: invalid \\xHH escape");
            return FISKTA_E_PARSE;
        }
        *out_ch = (unsigned char)((hi << 4) | lo);
        *i_inout = i + 3;
        return FISKTA_E_OK;
    }
    default:
        *out_ch = (unsigned char)pat.bytes[i];
        *i_inout = i + 1;
        return FISKTA_E_OK;
    }
}

// Advance past a [...] character class starting at open_bracket.
// Returns index of the closing ']', or len if unclosed.
static size_t skip_char_class(const char* bytes, size_t len, size_t open_bracket)
{
    size_t j = open_bracket + 1;
    if (j < len && bytes[j] == '^') {
        j++;
    }
    while (j < len && bytes[j] != ']') {
        if (bytes[j] == '\\' && j + 1 < len) {
            j += 2;
            continue;
        }
        j++;
    }
    return j;
}

// Parse a character class: pattern points at first char AFTER '['; returns index AFTER ']'
static enum FisktaErr parse_char_class(ReB* b, FisktaString pat, size_t* i_inout, int* out_cls_idx)
{
    size_t i = *i_inout;
    ReClass cls;
    cls_clear(&cls);
    int negated = 0;

    if (i >= pat.len) {
        return FISKTA_E_PARSE;
    }

    if (pat.bytes[i] == ']') {
        return FISKTA_E_PARSE; // empty
    }

    // Check for negation
    if (pat.bytes[i] == '^') {
        negated = 1;
        i++;
        if (i >= pat.len) {
            return FISKTA_E_PARSE;
        }
    }

    while (i < pat.len && pat.bytes[i] != ']') {
        unsigned char a = 0;
        bool is_single_char = false;

        if (pat.bytes[i] == '\\') {
            ++i;
            if (i >= pat.len) {
                return FISKTA_E_PARSE;
            }
            switch (pat.bytes[i]) {
            case 'd':
                cls_set_digit(&cls);
                ++i;
                break;
            case 'D': { // non-digits: set all then clear digits
                ReClass d;
                cls_clear(&d);
                cls_set_digit(&d);
                for (int bit = 0; bit < 32; ++bit) {
                    cls.bits[bit] |= (unsigned char)~d.bits[bit];
                }
                ++i;
            } break;
            case 'w':
                cls_set_word(&cls);
                ++i;
                break;
            case 'W': {
                ReClass w;
                cls_clear(&w);
                cls_set_word(&w);
                for (int bit = 0; bit < 32; ++bit) {
                    cls.bits[bit] |= (unsigned char)~w.bits[bit];
                }
                ++i;
            } break;
            case 's':
                cls_set_ws(&cls);
                ++i;
                break;
            case 'S': {
                ReClass ws;
                cls_clear(&ws);
                cls_set_ws(&ws);
                for (int bit = 0; bit < 32; ++bit) {
                    cls.bits[bit] |= (unsigned char)~ws.bits[bit];
                }
                ++i;
            } break;
            default: {
                enum FisktaErr esc_err = parse_re_escape_byte(pat, &i, &a);
                if (esc_err != FISKTA_E_OK) {
                    return esc_err;
                }
                is_single_char = true;
            } break;
            }
        } else {
            a = (unsigned char)pat.bytes[i++];
            is_single_char = true;
        }

        if (is_single_char) {
            if (i < pat.len && pat.bytes[i] == '-' && i + 1 < pat.len && pat.bytes[i + 1] != ']') {
                unsigned char bch;
                ++i;
                if (pat.bytes[i] == '\\') {
                    ++i;
                    enum FisktaErr esc_err = parse_re_escape_byte(pat, &i, &bch);
                    if (esc_err != FISKTA_E_OK) {
                        return esc_err;
                    }
                } else {
                    bch = (unsigned char)pat.bytes[i++];
                }
                cls_set_range(&cls, a, bch);
            } else {
                cls_set(&cls, a);
            }
        }
    }
    if (i >= pat.len || pat.bytes[i] != ']') {
        return FISKTA_E_PARSE;
    }
    ++i;

    // Apply negation if needed
    if (negated) {
        for (int bit = 0; bit < 32; ++bit) {
            cls.bits[bit] = (unsigned char)~cls.bits[bit];
        }
    }

    int cls_idx;
    enum FisktaErr e = emit_class(b, &cls, &cls_idx);
    if (e != FISKTA_E_OK) {
        return e;
    }
    *i_inout = i;
    *out_cls_idx = cls_idx;
    return FISKTA_E_OK;
}

/***********************
 * PATTERN COMPILATION *
 ***********************/

static enum FisktaErr compile_atom(ReB* b, FisktaString pat, size_t* i_inout, bool* out_nullable, int depth);

// Syntactic nullability analysis - determines if pattern can match empty string
// without actually compiling it. Returns true if pattern is nullable.
// This is used to reject pathological patterns like (a*)* before compilation.
static bool is_pattern_nullable(FisktaString pat, size_t len);

// Syntactic nullability check implementation
// Add recursion depth guard to prevent stack overflow
static bool is_pattern_nullable_impl(FisktaString pat, size_t len, int depth)
{
    // Guard against stack overflow from deeply nested patterns
    if (depth > 100) {
        return false; // Treat as non-nullable to avoid crash
    }

    if (len == 0) {
        return true; // Empty pattern is nullable
    }

    // Check for alternation at top level - pattern is nullable if ANY branch is nullable
    int paren_depth = 0;
    bool has_alt = false;
    size_t alt_start = 0;
    for (size_t j = 0; j < len; ++j) {
        if (pat.bytes[j] == '\\') {
            ++j; // Skip escaped char
            continue;
        }
        if (pat.bytes[j] == '[') {
            j = skip_char_class(pat.bytes, len, j);
            continue;
        }
        if (pat.bytes[j] == '(') {
            ++paren_depth;
        } else if (pat.bytes[j] == ')') {
            --paren_depth;
        } else if (pat.bytes[j] == '|' && paren_depth == 0) {
            has_alt = true;
            // Check this alternative
            FisktaString alt = (FisktaString) { pat.bytes + alt_start, j - alt_start };
            if (is_pattern_nullable_impl(alt, j - alt_start, depth + 1)) {
                return true; // At least one alt is nullable
            }
            alt_start = j + 1;
        }
    }

    // If we found alternation, check final alternative and return
    if (has_alt) {
        FisktaString alt = (FisktaString) { pat.bytes + alt_start, len - alt_start };
        return is_pattern_nullable_impl(alt, len - alt_start, depth + 1);
    }

    // No alternation at top level - check concatenation
    // ALL atoms must be nullable for concat to be nullable
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)pat.bytes[i];

        // Anchors are nullable
        if (c == '^' || c == '$') {
            ++i;
            continue;
        }

        // Escaped characters
        if (c == '\\') {
            ++i;
            if (i >= len) {
                return false; // Malformed, treat as non-nullable
            }
            // unsigned char ec = (unsigned char)pat.bytes[i];  // unused
            ++i;
            // Character classes like \d, \w, \s are NOT nullable (they match chars)
            // Check for quantifier
            if (i < len) {
                c = (unsigned char)pat.bytes[i];
                if (c == '*' || c == '?' || c == '{') {
                    // Quantifier - could be nullable
                    if (c == '*' || c == '?') {
                        ++i; // These make the atom nullable, continue
                        continue;
                    }
                    // Parse {min,max}
                    if (c == '{') {
                        ++i;
                        int min_count = 0;
                        while (i < len && pat.bytes[i] >= '0' && pat.bytes[i] <= '9') {
                            min_count = min_count * 10 + (pat.bytes[i] - '0');
                            ++i;
                        }
                        if (i < len && pat.bytes[i] == ',') {
                            ++i;
                            while (i < len && pat.bytes[i] >= '0' && pat.bytes[i] <= '9') {
                                ++i;
                            }
                        }
                        if (i < len && pat.bytes[i] == '}') {
                            ++i;
                        }
                        // If min_count is 0, this is nullable
                        if (min_count == 0) {
                            continue;
                        }
                    }
                }
            }
            // No quantifier or non-nullable quantifier - this atom is not nullable
            return false;
        }

        // Character classes [...]
        if (c == '[') {
            size_t j = i + 1;
            if (j < len && pat.bytes[j] == '^') {
                ++j;
            }
            while (j < len && pat.bytes[j] != ']') {
                if (pat.bytes[j] == '\\') {
                    ++j;
                }
                ++j;
            }
            if (j < len) {
                ++j; // Skip ]
            }
            // Character class is not nullable unless followed by *, ?, or {0...}
            if (j < len) {
                c = (unsigned char)pat.bytes[j];
                if (c == '*' || c == '?') {
                    i = j + 1;
                    continue; // Nullable
                }
                if (c == '{') {
                    // Parse quantifier
                    ++j;
                    int min_count = 0;
                    while (j < len && pat.bytes[j] >= '0' && pat.bytes[j] <= '9') {
                        min_count = min_count * 10 + (pat.bytes[j] - '0');
                        ++j;
                    }
                    if (j < len && pat.bytes[j] == ',') {
                        ++j;
                        while (j < len && pat.bytes[j] >= '0' && pat.bytes[j] <= '9') {
                            ++j;
                        }
                    }
                    if (j < len && pat.bytes[j] == '}') {
                        ++j;
                    }
                    if (min_count == 0) {
                        i = j;
                        continue; // Nullable
                    }
                }
            }
            return false; // Character class without nullable quantifier
        }

        // Groups (...)
        if (c == '(') {
            // Find matching )
            int group_depth = 1;
            size_t j = i + 1;
            while (j < len && group_depth > 0) {
                if (pat.bytes[j] == '\\') {
                    ++j;
                } else if (pat.bytes[j] == '[') {
                    j = skip_char_class(pat.bytes, len, j);
                } else if (pat.bytes[j] == '(') {
                    ++group_depth;
                } else if (pat.bytes[j] == ')') {
                    --group_depth;
                }
                ++j;
            }
            // Group content is pat[i+1 .. j-1)
            size_t inner_len = j - i - 2;
            bool group_nullable = false;
            if (j > i + 2) {
                FisktaString inner = (FisktaString) { pat.bytes + i + 1, inner_len };
                group_nullable = is_pattern_nullable_impl(inner, inner_len, depth + 1);
            }

            // Check for quantifier after group
            if (j < len) {
                c = (unsigned char)pat.bytes[j];
                if (c == '*' || c == '?') {
                    i = j + 1;
                    continue; // Nullable regardless of group content
                }
                if (c == '{') {
                    // Parse quantifier
                    ++j;
                    int min_count = 0;
                    while (j < len && pat.bytes[j] >= '0' && pat.bytes[j] <= '9') {
                        min_count = min_count * 10 + (pat.bytes[j] - '0');
                        ++j;
                    }
                    if (j < len && pat.bytes[j] == ',') {
                        ++j;
                        while (j < len && pat.bytes[j] >= '0' && pat.bytes[j] <= '9') {
                            ++j;
                        }
                    }
                    if (j < len && pat.bytes[j] == '}') {
                        ++j;
                    }
                    if (min_count == 0) {
                        i = j;
                        continue; // Nullable
                    }
                    // min_count >= 1: nullable only if group itself is nullable
                    if (!group_nullable) {
                        return false;
                    }
                    i = j;
                    continue;
                }
            }

            // No quantifier - check if group itself is nullable
            if (!group_nullable) {
                return false;
            }
            i = j;
            continue;
        }

        // Literal character
        // Check for quantifier
        if (i + 1 < len) {
            c = (unsigned char)pat.bytes[i + 1];
            if (c == '*' || c == '?') {
                i += 2;
                continue; // Nullable
            }
            if (c == '{') {
                size_t j = i + 2;
                int min_count = 0;
                while (j < len && pat.bytes[j] >= '0' && pat.bytes[j] <= '9') {
                    min_count = min_count * 10 + (pat.bytes[j] - '0');
                    ++j;
                }
                if (j < len && pat.bytes[j] == ',') {
                    ++j;
                    while (j < len && pat.bytes[j] >= '0' && pat.bytes[j] <= '9') {
                        ++j;
                    }
                }
                if (j < len && pat.bytes[j] == '}') {
                    ++j;
                }
                if (min_count == 0) {
                    i = j;
                    continue; // Nullable
                }
            }
        }
        // Literal without nullable quantifier
        return false;
    }

    // All atoms in concatenation were nullable
    return true;
}

// Wrapper for is_pattern_nullable_impl with initial depth=0
static bool is_pattern_nullable(FisktaString pat, size_t len)
{
    return is_pattern_nullable_impl(pat, len, 0);
}

// Compiles pat[0..len) into `b` without emitting RI_MATCH.
// Uses N-1 splits so there is no epsilon path that skips all alts.
// If out_nullable is non-NULL, sets *out_nullable to true if pattern can match empty string.
static enum FisktaErr compile_alt_sequence(ReB* b, FisktaString pat, size_t len, bool* out_nullable, int rec_depth)
{
    if (rec_depth > MAX_RE_COMPILE_DEPTH) {
        error_set(FISKTA_E_CAPACITY, -1, "regex: grouping nesting too deep (max %d)", MAX_RE_COMPILE_DEPTH);
        return FISKTA_E_CAPACITY;
    }

    // 1) Collect top-level alternatives (respect escapes/brackets/parentheses)
    int depth = 0;
    int nalt = 1;
    for (size_t j = 0; j < len; ++j) {
        if (pat.bytes[j] == '\\') {
            if (j + 1 < len) {
                ++j;
            }
            continue;
        }
        if (pat.bytes[j] == '[') {
            j = skip_char_class(pat.bytes, len, j);
            continue;
        }
        if (pat.bytes[j] == '(') {
            ++depth;
        } else if (pat.bytes[j] == ')') {
            --depth;
        } else if (pat.bytes[j] == '|' && depth == 0) {
            ++nalt;
        }
    }

    // Single alt: compile linearly and return
    if (nalt == 1) {
        size_t i = 0;
        FisktaString tmp_bytes = { pat.bytes, len };
        // Concatenation is nullable only if ALL atoms are nullable
        bool sequence_nullable = true;
        while (i < len) {
            bool atom_nullable = false;
            enum FisktaErr e = compile_atom(b, tmp_bytes, &i, &atom_nullable, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                return e;
            }
            if (!atom_nullable) {
                sequence_nullable = false;
            }
        }
        if (out_nullable) {
            *out_nullable = sequence_nullable;
        }
        return FISKTA_E_OK;
    }

    // Prevent stack overflow with too many alternatives
    if (nalt > FISKTA_MAX_ALTS) {
        return FISKTA_E_CAPACITY; // Too many alternations
    }

    // 2) Record (lo,len) for each alt using fixed-size arrays
    size_t lo_arr[FISKTA_MAX_ALTS];
    size_t alen_arr[FISKTA_MAX_ALTS];
    int split_pc_arr[FISKTA_MAX_ALTS];
    int alt_start_pc_arr[FISKTA_MAX_ALTS];
    int jmp_pc_arr[FISKTA_MAX_ALTS];

    size_t* lo = lo_arr;
    size_t* alen = alen_arr;
    int* split_pc = split_pc_arr;
    int* alt_start_pc = alt_start_pc_arr;
    int* jmp_pc = jmp_pc_arr;
    enum FisktaErr err = FISKTA_E_OK;

    int k = 0;
    size_t start = 0;
    depth = 0;
    for (size_t j = 0; j < len; ++j) {
        if (pat.bytes[j] == '\\') {
            if (j + 1 < len) {
                ++j;
            }
            continue;
        }
        if (pat.bytes[j] == '[') {
            j = skip_char_class(pat.bytes, len, j);
            continue;
        }
        if (pat.bytes[j] == '(') {
            ++depth;
        } else if (pat.bytes[j] == ')') {
            --depth;
        } else if (pat.bytes[j] == '|' && depth == 0) {
            lo[k] = start;
            alen[k] = j - start;
            ++k;
            start = j + 1;
        }
    }
    lo[k] = start;
    alen[k] = len - start; /* k == nalt-1 */

    // 3) Emit N-1 splits + all alt bodies
    enum FisktaErr e;
    // Track if any alternative is nullable (alternation is nullable if ANY alt is nullable)
    bool any_alt_nullable = false;

    // Emit a split before each of the first N-1 alts, then their bodies
    for (int i = 0; i < nalt - 1; ++i) {
        e = emit_inst(b, RI_SPLIT, -1, -1, 0, -1, &split_pc[i]);
        if (e != FISKTA_E_OK) {
            err = e;
            goto cleanup;
        }

        alt_start_pc[i] = b->nins;
        // compile alt i - each alt is a sequence, nullable only if all atoms nullable
        size_t pi = 0;
        FisktaString frag_bytes = { pat.bytes + lo[i], alen[i] };
        bool this_alt_nullable = true;
        while (pi < alen[i]) {
            bool atom_nullable = false;
            e = compile_atom(b, frag_bytes, &pi, &atom_nullable, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                err = e;
                goto cleanup;
            }
            if (!atom_nullable) {
                this_alt_nullable = false;
            }
        }
        if (this_alt_nullable) {
            any_alt_nullable = true;
        }

        e = emit_inst(b, RI_JMP, -1, 0, 0, -1, &jmp_pc[i]);
        if (e != FISKTA_E_OK) {
            err = e;
            goto cleanup;
        }
    }

    // Last alternative (no leading split)
    alt_start_pc[nalt - 1] = b->nins;
    size_t pi = 0;
    FisktaString last_bytes = { pat.bytes + lo[nalt - 1], alen[nalt - 1] };
    bool last_alt_nullable = true;
    while (pi < alen[nalt - 1]) {
        bool atom_nullable = false;
        e = compile_atom(b, last_bytes, &pi, &atom_nullable, rec_depth + 1);
        if (e != FISKTA_E_OK) {
            err = e;
            goto cleanup;
        }
        if (!atom_nullable) {
            last_alt_nullable = false;
        }
    }
    if (last_alt_nullable) {
        any_alt_nullable = true;
    }
    e = emit_inst(b, RI_JMP, -1, 0, 0, -1, &jmp_pc[nalt - 1]);
    if (e != FISKTA_E_OK) {
        err = e;
        goto cleanup;
    }

    // 4) Continuation point and patching
    int cont = b->nins;
    for (int i = 0; i < nalt; ++i) {
        ins_at(b, jmp_pc[i])->x = cont;
    }

    for (int i = 0; i < nalt - 1; ++i) {
        ins_at(b, split_pc[i])->x = alt_start_pc[i];
        ins_at(b, split_pc[i])->y = (i + 1 < nalt - 1) ? split_pc[i + 1] : alt_start_pc[nalt - 1];
    }

    // Set nullable output if caller requested it
    if (out_nullable) {
        *out_nullable = any_alt_nullable;
    }

    err = FISKTA_E_OK;

cleanup:
    return err;
}

// Parse quantifier at position i, updating i_inout to position after quantifier
// Returns parsed min/max counts, whether a quantifier was found, and if it's lazy
static enum FisktaErr parse_quantifier(FisktaString pat, size_t* i_inout, int* min_count, int* max_count, bool* is_quantified, bool* is_lazy)
{
    size_t i = *i_inout;
    *is_quantified = false;
    *is_lazy = false;
    *min_count = 1;
    *max_count = 1;

    if (i >= pat.len) {
        return FISKTA_E_OK;
    }

    char q = pat.bytes[i];

    if (q == '?') {
        *min_count = 0;
        *max_count = 1;
        *is_quantified = true;
        i++;
    } else if (q == '*') {
        *min_count = 0;
        *max_count = -1;
        *is_quantified = true;
        i++;
    } else if (q == '+') {
        *min_count = 1;
        *max_count = -1;
        *is_quantified = true;
        i++;
    } else if (q == '{') {
        // Parse {n,m} quantifier
        i++; // skip '{'
        if (i >= pat.len || !isdigit((unsigned char)pat.bytes[i])) {
            error_set(FISKTA_E_PARSE, -1, "invalid quantifier syntax");
            return FISKTA_E_PARSE;
        }

        // Parse minimum count
        *min_count = 0;
        while (i < pat.len && isdigit((unsigned char)pat.bytes[i])) {
            // Check for overflow before multiplication
            // Safe limit: (INT_MAX - 9) / 10 to ensure count * 10 + digit fits in int
            if (*min_count > (INT_MAX - 9) / 10) {
                error_set(FISKTA_E_PARSE, -1, "quantifier value too large");
                return FISKTA_E_PARSE;
            }
            *min_count = *min_count * 10 + (pat.bytes[i] - '0');
            i++;
        }

        if (i >= pat.len) {
            error_set(FISKTA_E_PARSE, -1, "missing closing brace in quantifier");
            return FISKTA_E_PARSE;
        }
        if (pat.bytes[i] == '}') {
            // {n} - exactly n times
            *max_count = *min_count;
            i++;
        } else if (pat.bytes[i] == ',') {
            i++; // skip ','
            if (i >= pat.len) {
                error_set(FISKTA_E_PARSE, -1, "missing closing brace after comma in quantifier");
                return FISKTA_E_PARSE;
            }
            if (pat.bytes[i] == '}') {
                // {n,} - n or more times
                *max_count = -1; // unlimited
                i++;
            } else if (isdigit((unsigned char)pat.bytes[i])) {
                // {n,m} - between n and m times
                *max_count = 0;
                while (i < pat.len && isdigit((unsigned char)pat.bytes[i])) {
                    // Check for overflow before multiplication
                    if (*max_count > (INT_MAX - 9) / 10) {
                        error_set(FISKTA_E_PARSE, -1, "quantifier value too large");
                        return FISKTA_E_PARSE;
                    }
                    *max_count = *max_count * 10 + (pat.bytes[i] - '0');
                    i++;
                }
                if (i >= pat.len || pat.bytes[i] != '}') {
                    error_set(FISKTA_E_PARSE, -1, "missing closing brace in quantifier");
                    return FISKTA_E_PARSE;
                }
                i++;
            } else {
                error_set(FISKTA_E_PARSE, -1, "invalid quantifier syntax");
                return FISKTA_E_PARSE;
            }
        } else {
            error_set(FISKTA_E_PARSE, -1, "invalid quantifier syntax");
            return FISKTA_E_PARSE;
        }
        *is_quantified = true;
    }

    // Validate quantifier bounds
    if (*is_quantified) {
        if (*max_count >= 0 && *min_count > *max_count) {
            error_set(FISKTA_E_PARSE, -1, "quantifier bounds inverted {%d,%d}", *min_count, *max_count);
            return FISKTA_E_PARSE;
        }
        // Check for lazy suffix '?'
        if (i < pat.len && pat.bytes[i] == '?') {
            *is_lazy = true;
            i++;
        }
    }

    *i_inout = i;
    return FISKTA_E_OK;
}

// Emit counter-loop epilogue (INC + SPLIT + optional CHECK/JMP + CHECK_MIN) and patch optional entry skip.
static enum FisktaErr emit_counter_loop_tail(ReB* b, int counter_id, int loop_start,
    int entry_split_pc, int min_count, int max_count, bool is_lazy)
{
    enum FisktaErr e = emit_inst(b, RI_COUNTER_INC, counter_id, 0, 0, -1, NULL);
    if (e != FISKTA_E_OK) {
        return e;
    }

    int split_pc;
    unsigned char flags = (unsigned char)(0x01 | (is_lazy ? 0x02 : 0x00));
    e = emit_inst(b, RI_SPLIT, -1, -1, flags, -1, &split_pc);
    if (e != FISKTA_E_OK) {
        return e;
    }

    int loop_branch = b->nins;
    if (max_count >= 0) {
        e = emit_inst(b, RI_COUNTER_CHECK, counter_id, max_count, 0, -1, NULL);
        if (e != FISKTA_E_OK) {
            return e;
        }
    }
    e = emit_inst(b, RI_JMP, loop_start, 0, 0, -1, NULL);
    if (e != FISKTA_E_OK) {
        return e;
    }

    int exit_branch = b->nins;
    e = emit_inst(b, RI_COUNTER_CHECK_MIN, counter_id, min_count, 0, -1, NULL);
    if (e != FISKTA_E_OK) {
        return e;
    }

    if (is_lazy) {
        ins_at(b, split_pc)->x = exit_branch;
        ins_at(b, split_pc)->y = loop_branch;
    } else {
        ins_at(b, split_pc)->x = loop_branch;
        ins_at(b, split_pc)->y = exit_branch;
    }

    if (entry_split_pc >= 0) {
        int after_loop = b->nins;
        if (is_lazy) {
            ins_at(b, entry_split_pc)->x = after_loop;
            ins_at(b, entry_split_pc)->y = loop_start;
        } else {
            ins_at(b, entry_split_pc)->x = loop_start;
            ins_at(b, entry_split_pc)->y = after_loop;
        }
    }

    return FISKTA_E_OK;
}

// Compile a single regex atom (+ optional quantifier)
// If out_nullable is non-NULL, sets *out_nullable to true if atom can match empty string.
static enum FisktaErr compile_atom(ReB* b, FisktaString pat, size_t* i_inout, bool* out_nullable, int rec_depth)
{
    if (rec_depth > MAX_RE_COMPILE_DEPTH) {
        error_set(FISKTA_E_CAPACITY, -1, "regex: grouping nesting too deep (max %d)", MAX_RE_COMPILE_DEPTH);
        return FISKTA_E_CAPACITY;
    }

    size_t i = *i_inout;
    if (i >= pat.len) {
        return FISKTA_E_PARSE;
    }

    // Initialize nullable to false by default (most atoms consume input)
    bool nullable = false;

    // Identify atom without emitting yet if quantifier needs ordering
    enum { A_CHAR,
        A_ANY,
        A_CLASS,
        A_BOL,
        A_EOL } ak;
    unsigned char ch = 0;
    int cls_idx = -1;

    // --- Unescaped grouping '(' ... ')' (handles nested alternation) ---
    if (pat.bytes[i] == '(') {
        size_t j = i + 1;
        int depth = 1;
        while (j < pat.len) {
            if (pat.bytes[j] == '\\') {
                if (j + 1 < pat.len) {
                    j += 2;
                    continue;
                }
                return FISKTA_E_PARSE;
            }
            if (pat.bytes[j] == '[') {
                j = skip_char_class(pat.bytes, pat.len, j);
                if (j < pat.len) {
                    j++; // skip closing ']'
                }
                continue;
            }
            if (pat.bytes[j] == '(') {
                depth++;
            } else if (pat.bytes[j] == ')') {
                depth--;
                if (depth == 0) {
                    break;
                }
            }
            j++;
        }
        if (j >= pat.len || pat.bytes[j] != ')') {
            return FISKTA_E_PARSE; // unmatched '('
        }

        size_t inner_lo = i + 1;
        size_t inner_len = j - inner_lo;

        if (inner_len == 0) {
            // Empty group - skip past ) and any quantifier
            size_t k = j + 1;
            int min_count, max_count;
            bool is_quantified, is_lazy;
            enum FisktaErr e = parse_quantifier(pat, &k, &min_count, &max_count, &is_quantified, &is_lazy);
            if (e != FISKTA_E_OK) {
                return e;
            }
            *i_inout = k;
            // Empty group is always nullable
            if (out_nullable) {
                *out_nullable = true;
            }
            return FISKTA_E_OK; // epsilon group
        }

        // Parse quantifier after the closing )
        size_t k = j + 1;
        int min_count, max_count;
        bool is_quantified, is_lazy;
        enum FisktaErr e = parse_quantifier(pat, &k, &min_count, &max_count, &is_quantified, &is_lazy);
        if (e != FISKTA_E_OK) {
            return e;
        }
        if (is_lazy) {
            b->has_lazy = 1;
        }

        FisktaString inner = (FisktaString) { pat.bytes + inner_lo, inner_len };

        if (!is_quantified) {
            // No quantifier - just compile the group and propagate its nullability
            bool group_nullable = false;
            e = compile_alt_sequence(b, inner, inner_len, &group_nullable, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                return e;
            }
            *i_inout = k;
            if (out_nullable) {
                *out_nullable = group_nullable;
            }
            return FISKTA_E_OK;
        }

        // For quantified groups, check if the result would be nullable
        bool quantifier_makes_nullable = (min_count == 0);
        bool inner_nullable = is_pattern_nullable(inner, inner_len);

        // Reject unbounded or very large quantifiers on nullable patterns
        if (inner_nullable && (max_count == -1 || max_count > 1000)) {
            error_set(FISKTA_E_PARSE, -1,
                "regex: unbounded or very large quantifier on nullable pattern (can match empty string repeatedly)");
            return FISKTA_E_PARSE;
        }

        // Special case: {0} - emit nothing (no counter needed)
        if (max_count == 0) {
            *i_inout = k;
            if (out_nullable) {
                *out_nullable = true;
            }
            return FISKTA_E_OK;
        }

        // Special case: {1} - compile group once (no counter needed)
        if (min_count == 1 && max_count == 1) {
            bool group_nullable = false;
            e = compile_alt_sequence(b, inner, inner_len, &group_nullable, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                return e;
            }
            *i_inout = k;
            if (out_nullable) {
                *out_nullable = group_nullable;
            }
            return FISKTA_E_OK;
        }

        if (min_count == 0 && max_count == 1) {
            // ? quantifier - split(take, skip) for greedy; split(skip, take) for lazy
            int split_pc;
            e = emit_inst(b, RI_SPLIT, -1, -1, (unsigned char)(0x01 | (is_lazy ? 0x02 : 0x00)), -1, &split_pc);
            if (e != FISKTA_E_OK) {
                return e;
            }
            int group_start = b->nins;
            e = compile_alt_sequence(b, inner, inner_len, NULL, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                return e;
            }
            if (is_lazy) {
                ins_at(b, split_pc)->x = b->nins; // skip first -> lazy
                ins_at(b, split_pc)->y = group_start; // take second
            } else {
                ins_at(b, split_pc)->x = group_start; // take first -> greedy
                ins_at(b, split_pc)->y = b->nins; // skip second
            }
            if (out_nullable) {
                *out_nullable = true;
            }
        } else if (max_count == -1 && min_count == 0) {
            // * quantifier - split(loop, stop) for greedy; split(stop, loop) for lazy
            int split_pc;
            e = emit_inst(b, RI_SPLIT, -1, -1, (unsigned char)(0x01 | (is_lazy ? 0x02 : 0x00)), -1, &split_pc);
            if (e != FISKTA_E_OK) {
                return e;
            }
            int group_start = b->nins;
            e = compile_alt_sequence(b, inner, inner_len, NULL, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                return e;
            }
            e = emit_inst(b, RI_JMP, split_pc, 0, 0, -1, NULL);
            if (e != FISKTA_E_OK) {
                return e;
            }
            if (is_lazy) {
                ins_at(b, split_pc)->x = b->nins; // stop first -> lazy
                ins_at(b, split_pc)->y = group_start; // loop second
            } else {
                ins_at(b, split_pc)->x = group_start; // loop first -> greedy
                ins_at(b, split_pc)->y = b->nins; // stop second
            }
            if (out_nullable) {
                *out_nullable = true;
            }
        } else if (max_count == -1 && min_count == 1) {
            // + quantifier - compile body once, then split(loop, stop) / split(stop, loop)
            int group_start = b->nins;
            e = compile_alt_sequence(b, inner, inner_len, NULL, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                return e;
            }
            int split_pc;
            e = emit_inst(b, RI_SPLIT, -1, -1, (unsigned char)(0x01 | (is_lazy ? 0x02 : 0x00)), -1, &split_pc);
            if (e != FISKTA_E_OK) {
                return e;
            }
            if (is_lazy) {
                ins_at(b, split_pc)->x = b->nins; // stop first -> lazy
                ins_at(b, split_pc)->y = group_start; // loop second
            } else {
                ins_at(b, split_pc)->x = group_start; // loop first -> greedy
                ins_at(b, split_pc)->y = b->nins; // stop second
            }
            if (out_nullable) {
                *out_nullable = inner_nullable;
            }
        } else {
            // {n,} (n >= 2), {n} (n >= 2), or {n,m} (m >= 2) - counter-based loop
            int counter_id = b->next_counter_id++;
            if (counter_id >= MAX_RE_COUNTERS) {
                error_set(FISKTA_E_CAPACITY, -1,
                    "regex: too many quantified groups in pattern (max %d); reduce nesting or use simpler quantifiers",
                    MAX_RE_COUNTERS);
                return FISKTA_E_CAPACITY;
            }

            e = emit_inst(b, RI_COUNTER_RESET, counter_id, 0, 0, -1, NULL);
            if (e != FISKTA_E_OK) {
                return e;
            }

            int entry_split_pc = -1;
            if (min_count == 0) {
                e = emit_inst(b, RI_SPLIT, -1, -1, (unsigned char)(0x01 | (is_lazy ? 0x02 : 0x00)), -1, &entry_split_pc);
                if (e != FISKTA_E_OK) {
                    return e;
                }
            }

            int loop_start = b->nins;
            e = compile_alt_sequence(b, inner, inner_len, NULL, rec_depth + 1);
            if (e != FISKTA_E_OK) {
                return e;
            }

            e = emit_counter_loop_tail(b, counter_id, loop_start, entry_split_pc, min_count, max_count, is_lazy);
            if (e != FISKTA_E_OK) {
                return e;
            }

            if (out_nullable) {
                *out_nullable = quantifier_makes_nullable || inner_nullable;
            }
        }

        *i_inout = k;
        return FISKTA_E_OK;
    } else if (pat.bytes[i] == '^') {
        ak = A_BOL;
        nullable = true; // BOL is nullable (doesn't consume input)
        i++;
    } else if (pat.bytes[i] == '$') {
        ak = A_EOL;
        nullable = true; // EOL is nullable (doesn't consume input)
        i++;
    } else if (pat.bytes[i] == '.') {
        ak = A_ANY;
        // A_ANY is not nullable (consumes exactly one char)
        i++;
    } else if (pat.bytes[i] == '[') {
        i++;
        enum FisktaErr e = parse_char_class(b, pat, &i, &cls_idx);
        if (e != FISKTA_E_OK) {
            return e;
        }
        ak = A_CLASS;
    } else if (pat.bytes[i] == '\\') {
        i++;
        if (i >= pat.len) {
            return FISKTA_E_PARSE;
        }
        switch (pat.bytes[i]) {
        case 'd': {
            ReClass c;
            cls_clear(&c);
            cls_set_digit(&c);
            enum FisktaErr e = emit_class(b, &c, &cls_idx);
            if (e != FISKTA_E_OK) {
                return e;
            }
            ak = A_CLASS;
        } break;
        case 'D': {
            ReClass c;
            cls_clear(&c);
            for (int v = 0; v < 256; ++v) {
                cls_set(&c, (unsigned char)v);
            }
            ReClass d;
            cls_clear(&d);
            cls_set_digit(&d);
            for (int b2 = 0; b2 < 32; ++b2) {
                c.bits[b2] &= (unsigned char)~d.bits[b2];
            }
            enum FisktaErr e = emit_class(b, &c, &cls_idx);
            if (e != FISKTA_E_OK) {
                return e;
            }
            ak = A_CLASS;
        } break;
        case 'w': {
            ReClass c;
            cls_clear(&c);
            cls_set_word(&c);
            enum FisktaErr e = emit_class(b, &c, &cls_idx);
            if (e != FISKTA_E_OK) {
                return e;
            }
            ak = A_CLASS;
        } break;
        case 'W': {
            ReClass c;
            cls_clear(&c);
            for (int v = 0; v < 256; ++v) {
                cls_set(&c, (unsigned char)v);
            }
            ReClass w;
            cls_clear(&w);
            cls_set_word(&w);
            for (int b2 = 0; b2 < 32; ++b2) {
                c.bits[b2] &= (unsigned char)~w.bits[b2];
            }
            enum FisktaErr e = emit_class(b, &c, &cls_idx);
            if (e != FISKTA_E_OK) {
                return e;
            }
            ak = A_CLASS;
        } break;
        case 's': {
            ReClass c;
            cls_clear(&c);
            cls_set_ws(&c);
            enum FisktaErr e = emit_class(b, &c, &cls_idx);
            if (e != FISKTA_E_OK) {
                return e;
            }
            ak = A_CLASS;
        } break;
        case 'S': {
            ReClass c;
            cls_clear(&c);
            for (int v = 0; v < 256; ++v) {
                cls_set(&c, (unsigned char)v);
            }
            ReClass ws;
            cls_clear(&ws);
            cls_set_ws(&ws);
            for (int b2 = 0; b2 < 32; ++b2) {
                c.bits[b2] &= (unsigned char)~ws.bits[b2];
            }
            enum FisktaErr e = emit_class(b, &c, &cls_idx);
            if (e != FISKTA_E_OK) {
                return e;
            }
            ak = A_CLASS;
        } break;
        default: {
            enum FisktaErr esc_err = parse_re_escape_byte(pat, &i, &ch);
            if (esc_err != FISKTA_E_OK) {
                return esc_err;
            }
            ak = A_CHAR;
            goto escape_done;
        }
        }
        i++;
    escape_done:;
    } else {
        ch = (unsigned char)pat.bytes[i];
        // Check for bare quantifiers at pattern start
        if (ch == '+' || ch == '*' || ch == '?') {
            return FISKTA_E_PARSE; // quantifiers require an atom to quantify
        }
        i++;
        ak = A_CHAR;
    }

    // Parse quantifier using shared helper
    int min_count, max_count;
    bool is_quantified, is_lazy;
    enum FisktaErr e = parse_quantifier(pat, &i, &min_count, &max_count, &is_quantified, &is_lazy);
    if (e != FISKTA_E_OK) {
        return e;
    }
    if (is_lazy) {
        b->has_lazy = 1;
    }

    // Emit sequence based on (ak, q)
    if (!is_quantified) {
        // No quantifier - emit single atom
        switch (ak) {
        case A_CHAR:
            e = emit_inst(b, RI_CHAR, 0, 0, ch, -1, NULL);
            break;
        case A_ANY:
            e = emit_inst(b, RI_ANY, 0, 0, 0, -1, NULL);
            break;
        case A_CLASS:
            e = emit_inst(b, RI_CLASS, 0, 0, 0, cls_idx, NULL);
            break;
        case A_BOL:
            e = emit_inst(b, RI_BOL, 0, 0, 0, -1, NULL);
            break;
        case A_EOL:
            e = emit_inst(b, RI_EOL, 0, 0, 0, -1, NULL);
            break;
        }
        if (e != FISKTA_E_OK) {
            return e;
        }
        // nullable already set correctly above
    } else {
        // Handle quantified patterns
        if (ak == A_BOL || ak == A_EOL) {
            return FISKTA_E_PARSE; // 4 anchors can't be quantified
        }

        if (min_count == 0 && max_count == 1) {
            // ? quantifier - split(take, cont) for greedy; split(cont, take) for lazy
            int idx_split;
            int idx_atom;
            // ch: bit0=repeat(1), bit1=lazy(if is_lazy)
            e = emit_inst(b, RI_SPLIT, -1, -1, 0x01 | (is_lazy ? 0x02 : 0x00), -1, &idx_split);
            if (e != FISKTA_E_OK) {
                return e;
            }
            switch (ak) {
            case A_CHAR:
                e = emit_inst(b, RI_CHAR, 0, 0, ch, -1, &idx_atom);
                break;
            case A_ANY:
                e = emit_inst(b, RI_ANY, 0, 0, 0, -1, &idx_atom);
                break;
            case A_CLASS:
                e = emit_inst(b, RI_CLASS, 0, 0, 0, cls_idx, &idx_atom);
                break;
            default:
                return FISKTA_E_PARSE;
            }
            if (e != FISKTA_E_OK) {
                return e;
            }
            if (is_lazy) {
                ins_at(b, idx_split)->x = b->nins; // skip first -> lazy
                ins_at(b, idx_split)->y = idx_atom; // take second
            } else {
                ins_at(b, idx_split)->x = idx_atom; // take first -> greedy
                ins_at(b, idx_split)->y = b->nins; // skip second
            }
            // ? makes result nullable
            nullable = true;
        } else if (min_count == 0 && max_count == -1) {
            // * quantifier - split(loop, stop) for greedy; split(stop, loop) for lazy
            int idx_split;
            int idx_atom;
            int idx_jmp;
            // ch: bit0=repeat(1), bit1=lazy(if is_lazy)
            e = emit_inst(b, RI_SPLIT, -1, -1, 0x01 | (is_lazy ? 0x02 : 0x00), -1, &idx_split);
            if (e != FISKTA_E_OK) {
                return e;
            }
            switch (ak) {
            case A_CHAR:
                e = emit_inst(b, RI_CHAR, 0, 0, ch, -1, &idx_atom);
                break;
            case A_ANY:
                e = emit_inst(b, RI_ANY, 0, 0, 0, -1, &idx_atom);
                break;
            case A_CLASS:
                e = emit_inst(b, RI_CLASS, 0, 0, 0, cls_idx, &idx_atom);
                break;
            default:
                return FISKTA_E_PARSE;
            }
            if (e != FISKTA_E_OK) {
                return e;
            }
            e = emit_inst(b, RI_JMP, idx_split, 0, 0, -1, &idx_jmp);
            if (e != FISKTA_E_OK) {
                return e;
            }
            if (is_lazy) {
                ins_at(b, idx_split)->x = b->nins; // stop first -> lazy
                ins_at(b, idx_split)->y = idx_atom; // loop second
            } else {
                ins_at(b, idx_split)->x = idx_atom; // loop first -> greedy
                ins_at(b, idx_split)->y = b->nins; // stop second
            }
            // * makes result nullable
            nullable = true;
        } else if (min_count == 1 && max_count == -1) {
            // + quantifier - split(loop, stop) for greedy; split(stop, loop) for lazy
            int idx_atom;
            int idx_split;
            switch (ak) {
            case A_CHAR:
                e = emit_inst(b, RI_CHAR, 0, 0, ch, -1, &idx_atom);
                break;
            case A_ANY:
                e = emit_inst(b, RI_ANY, 0, 0, 0, -1, &idx_atom);
                break;
            case A_CLASS:
                e = emit_inst(b, RI_CLASS, 0, 0, 0, cls_idx, &idx_atom);
                break;
            default:
                return FISKTA_E_PARSE;
            }
            if (e != FISKTA_E_OK) {
                return e;
            }
            // ch: bit0=repeat(1), bit1=lazy(if is_lazy)
            e = emit_inst(b, RI_SPLIT, -1, -1, 0x01 | (is_lazy ? 0x02 : 0x00), -1, &idx_split);
            if (e != FISKTA_E_OK) {
                return e;
            }
            if (is_lazy) {
                ins_at(b, idx_split)->x = b->nins; // stop first -> lazy
                ins_at(b, idx_split)->y = idx_atom; // loop second
            } else {
                ins_at(b, idx_split)->x = idx_atom; // loop first -> greedy
                ins_at(b, idx_split)->y = b->nins; // stop second
            }
            // + doesn't make result nullable (requires at least one match)
            nullable = false;
        } else {
            // {n,m} quantifier - use counter-based loop to avoid expansion
            // This handles patterns like \d{100} or [a-z]{50,100} without
            // emitting hundreds of instructions

            // Special case: {0} - emit nothing (correctness fix)
            if (max_count == 0) {
                // Pattern matches zero occurrences, so skip atom entirely
                *i_inout = i;
                // {0} makes result nullable
                if (out_nullable) {
                    *out_nullable = true;
                }
                return FISKTA_E_OK;
            }

            // Special case: {1} - emit once without loop or counter
            if (min_count == 1 && max_count == 1) {
                switch (ak) {
                case A_CHAR:
                    e = emit_inst(b, RI_CHAR, 0, 0, ch, -1, NULL);
                    break;
                case A_ANY:
                    e = emit_inst(b, RI_ANY, 0, 0, 0, -1, NULL);
                    break;
                case A_CLASS:
                    e = emit_inst(b, RI_CLASS, 0, 0, 0, cls_idx, NULL);
                    break;
                default:
                    return FISKTA_E_PARSE;
                }
                if (e != FISKTA_E_OK) {
                    return e;
                }
                *i_inout = i;
                // {1} doesn't make result nullable
                nullable = false;
                if (out_nullable) {
                    *out_nullable = nullable;
                }
                return FISKTA_E_OK;
            }
            // Bounded quantifiers: nullable if min_count == 0
            nullable = (min_count == 0);

            // All other cases use counter-based loops
            int counter_id = b->next_counter_id++;
            if (counter_id >= MAX_RE_COUNTERS) {
                error_set(FISKTA_E_CAPACITY, -1,
                    "regex: too many quantified groups in pattern (max %d); reduce nesting or use simpler quantifiers",
                    MAX_RE_COUNTERS);
                return FISKTA_E_CAPACITY;
            }

            // COUNTER_RESET: initialize counter to 0
            e = emit_inst(b, RI_COUNTER_RESET, counter_id, 0, 0, -1, NULL);
            if (e != FISKTA_E_OK) {
                return e;
            }

            int entry_split_pc = -1;
            if (min_count == 0) {
                e = emit_inst(b, RI_SPLIT, -1, -1, (unsigned char)(0x01 | (is_lazy ? 0x02 : 0x00)), -1, &entry_split_pc);
                if (e != FISKTA_E_OK) {
                    return e;
                }
            }

            // Loop: atom, INC, SPLIT->(CHECK+JMP | continue)
            int loop_start = b->nins;

            // Emit the atom once
            switch (ak) {
            case A_CHAR:
                e = emit_inst(b, RI_CHAR, 0, 0, ch, -1, NULL);
                break;
            case A_ANY:
                e = emit_inst(b, RI_ANY, 0, 0, 0, -1, NULL);
                break;
            case A_CLASS:
                e = emit_inst(b, RI_CLASS, 0, 0, 0, cls_idx, NULL);
                break;
            default:
                return FISKTA_E_PARSE;
            }
            if (e != FISKTA_E_OK) {
                return e;
            }

            e = emit_counter_loop_tail(b, counter_id, loop_start, entry_split_pc, min_count, max_count, is_lazy);
            if (e != FISKTA_E_OK) {
                return e;
            }
        }
    }

    *i_inout = i;
    // Set nullable output if caller requested it
    if (out_nullable) {
        *out_nullable = nullable;
    }
    return FISKTA_E_OK;
}

/**************************
 * PREFILTER ANALYSIS     *
 **************************/

static void analyze_prog(FisktaReProg* prog)
{
    prog->is_literal = 0;
    prog->anchored_bol = 0;
    prog->no_newline = 0;
    prog->has_start_set = 0;
    prog->start_byte_count = 0;
    memset(prog->start_byte_list, 0, sizeof(prog->start_byte_list));
    memset(prog->start_bytes, 0, sizeof(prog->start_bytes));
    prog->req_lit_len = 0;
    prog->req_lit_is_prefix = 0;

    if (!prog->ins || prog->nins <= 0) {
        return;
    }

    const ReInst* ins = prog->ins;
    const int nins = prog->nins;

    prog->anchored_bol = (ins[0].op == RI_BOL) ? 1 : 0;

    // 1. Check no_newline and is_literal
    unsigned char no_nl = 1;
    unsigned char all_char = (nins >= 2 && ins[nins - 1].op == RI_MATCH) ? 1 : 0;
    for (int pc = 0; pc < nins; ++pc) {
        if (pc < nins - 1 && ins[pc].op != RI_CHAR) {
            all_char = 0;
        }
        if (ins[pc].op == RI_CHAR && ins[pc].ch == '\n') {
            no_nl = 0;
        } else if (ins[pc].op == RI_CLASS) {
            int ci = ins[pc].cls_idx;
            if (ci < 0 || ci >= prog->nclasses
                || ((prog->classes[ci].bits['\n' >> 3] >> ('\n' & 7)) & 1)) {
                no_nl = 0;
            }
        }
    }
    prog->no_newline = no_nl;

    // 2. Extract mandatory contiguous literal runs (vertex-cut dominator sweep)
    int max_fwd = 0;
    bool at_prefix = true;
    int best_pre_pc = -1;
    int best_pre_len = 0;
    int best_in_pc = -1;
    int best_in_len = 0;

    for (int pc = 0; pc < nins; ++pc) {
        if (ins[pc].op == RI_MATCH) {
            break;
        }
        if (max_fwd <= pc && ins[pc].op == RI_CHAR) {
            int run_start = pc;
            while (pc < nins && ins[pc].op == RI_CHAR) {
                pc++;
            }
            int run_len = pc - run_start;
            if (at_prefix) {
                best_pre_pc = run_start;
                best_pre_len = run_len;
            } else if (run_len > best_in_len) {
                best_in_pc = run_start;
                best_in_len = run_len;
            }
            at_prefix = false;
            pc--;
            continue;
        }
        if (ins[pc].op != RI_BOL) {
            at_prefix = false;
        }
        if (ins[pc].op == RI_SPLIT) {
            if (ins[pc].x > max_fwd) {
                max_fwd = ins[pc].x;
            }
            if (ins[pc].y > max_fwd) {
                max_fwd = ins[pc].y;
            }
        } else if (ins[pc].op == RI_JMP) {
            if (ins[pc].x > max_fwd) {
                max_fwd = ins[pc].x;
            }
        }
    }

    int chosen_pc = -1;
    int chosen_len = 0;
    unsigned char chosen_is_prefix = 0;
    if (prog->no_newline) {
        if (best_in_len > best_pre_len) {
            chosen_pc = best_in_pc;
            chosen_len = best_in_len;
            chosen_is_prefix = 0;
        } else if (best_pre_len > 0) {
            chosen_pc = best_pre_pc;
            chosen_len = best_pre_len;
            chosen_is_prefix = 1;
        }
    } else {
        if (best_pre_len > 0) {
            chosen_pc = best_pre_pc;
            chosen_len = best_pre_len;
            chosen_is_prefix = 1;
        } else if (best_in_len > 0) {
            chosen_pc = best_in_pc;
            chosen_len = best_in_len;
            chosen_is_prefix = 0;
        }
    }

    if (chosen_len > 0) {
        int store_len = chosen_len > RE_PREFILTER_LIT_MAX ? RE_PREFILTER_LIT_MAX : chosen_len;
        for (int k = 0; k < store_len; ++k) {
            prog->req_lit[k] = ins[chosen_pc + k].ch;
        }
        prog->req_lit_len = (unsigned char)store_len;
        prog->req_lit_is_prefix = chosen_is_prefix;
        unsigned char overlap = 0;
        for (int k = 1; k < store_len; ++k) {
            if (memcmp(prog->req_lit, prog->req_lit + k, (size_t)(store_len - k)) == 0) {
                overlap = 1;
                break;
            }
        }
        prog->lit_can_overlap = overlap;
    }

    if (all_char && nins - 1 <= RE_PREFILTER_LIT_MAX) {
        prog->is_literal = 1;
    }

    // 3. Compute exact first-byte bitmap from epsilon closure of pc = 0
    if (nins <= 2048) {
        unsigned char visited[256];
        memset(visited, 0, sizeof(visited));
        int stack[256];
        int sp = 0;
        stack[sp++] = 0;
        bool ok = true;

        while (sp > 0 && ok) {
            int pc = stack[--sp];
            if (pc < 0 || pc >= nins) {
                continue;
            }
            if ((visited[pc >> 3] >> (pc & 7)) & 1) {
                continue;
            }
            visited[pc >> 3] |= (unsigned char)(1U << (pc & 7));

            switch (ins[pc].op) {
            case RI_CHAR:
                prog->start_bytes[ins[pc].ch >> 3] |= (unsigned char)(1U << (ins[pc].ch & 7));
                break;
            case RI_CLASS: {
                int ci = ins[pc].cls_idx;
                if (ci < 0 || ci >= prog->nclasses) {
                    ok = false;
                } else {
                    for (int k = 0; k < 32; ++k) {
                        prog->start_bytes[k] |= prog->classes[ci].bits[k];
                    }
                }
                break;
            }
            case RI_ANY:
            case RI_MATCH:
                // RI_ANY matches 255 bytes (not worth skipping); RI_MATCH means nullable.
                ok = false;
                break;
            case RI_SPLIT:
                if (sp + 2 > 256) {
                    ok = false;
                } else {
                    stack[sp++] = ins[pc].y;
                    stack[sp++] = ins[pc].x;
                }
                break;
            case RI_JMP:
                if (sp + 1 > 256) {
                    ok = false;
                } else {
                    stack[sp++] = ins[pc].x;
                }
                break;
            case RI_BOL:
            case RI_EOL:
            case RI_COUNTER_RESET:
            case RI_COUNTER_INC:
            case RI_COUNTER_CHECK:
            case RI_COUNTER_CHECK_MIN:
                if (sp + 1 > 256) {
                    ok = false;
                } else {
                    stack[sp++] = pc + 1;
                }
                break;
            default:
                ok = false;
                break;
            }
        }

        if (ok) {
            int count = 0;
            for (int b = 0; b < 256; ++b) {
                if ((prog->start_bytes[b >> 3] >> (b & 7)) & 1) {
                    if (count < 4) {
                        prog->start_byte_list[count] = (unsigned char)b;
                    }
                    count++;
                }
            }
            if (count > 0 && count < 256) {
                prog->has_start_set = 1;
                prog->start_byte_count = (unsigned char)(count > 255 ? 255 : count);
            }
        }
    }
}

/**************
 * PUBLIC API *
 **************/

enum FisktaErr re_compile_into(FisktaString pattern,
    FisktaReProg* out,
    ReInst* ins_base, int ins_cap, int* ins_used,
    ReClass* cls_base, int cls_cap, int* cls_used)
{
    ReB b = { 0 };
    b.out = out;
    b.pattern = pattern;
    // Start writing at current pool offsets
    int ins_start = (ins_used && *ins_used >= 0) ? *ins_used : 0;
    int cls_start = (cls_used && *cls_used >= 0) ? *cls_used : 0;
    if (ins_start > ins_cap || cls_start > cls_cap) {
        return FISKTA_E_CAPACITY;
    }
    b.ins = ins_base ? ins_base + ins_start : NULL;
    b.ins_cap = ins_cap - ins_start;
    b.cls = cls_base ? cls_base + cls_start : NULL;
    b.cls_cap = cls_cap - cls_start;
    b.nins = 0;
    b.ncls = 0;

    if (!pattern.bytes || pattern.len == 0) {
        return FISKTA_E_BAD_NEEDLE;
    }

    // Always use the proven single-pass emitter (with nested alternation via compile_alt_sequence)
    // First, check top-level alternation (skipping escapes and [...] character classes)
    int depth = 0;
    int has_bar = 0;
    for (size_t j = 0; j < pattern.len; ++j) {
        if (pattern.bytes[j] == '\\') {
            if (j + 1 < pattern.len) {
                j++;
            }
            continue;
        }
        if (pattern.bytes[j] == '[') {
            j = skip_char_class(pattern.bytes, pattern.len, j);
            continue;
        }
        if (pattern.bytes[j] == '(') {
            depth++;
        } else if (pattern.bytes[j] == ')') {
            depth--;
        } else if (pattern.bytes[j] == '|' && depth == 0) {
            has_bar = 1;
            break;
        }
    }

    if (!has_bar) {
        size_t i = 0;
        while (i < pattern.len) {
            enum FisktaErr e = compile_atom(&b, pattern, &i, NULL, 0);
            if (e != FISKTA_E_OK) {
                return e;
            }
        }
    } else {
        enum FisktaErr e2 = compile_alt_sequence(&b, pattern, pattern.len, NULL, 0);
        if (e2 != FISKTA_E_OK) {
            return e2;
        }
    }

    // Emit final match instruction
    enum FisktaErr e = emit_inst(&b, RI_MATCH, 0, 0, 0, -1, NULL);
    if (e != FISKTA_E_OK) {
        return e;
    }

    memset(out, 0, sizeof(*out));
    out->ins = b.ins;
    out->nins = b.nins;
    out->classes = b.cls;
    out->nclasses = b.ncls;
    out->counter_count = b.next_counter_id;
    out->has_lazy = b.has_lazy;
    if (out->ins) {
        analyze_prog(out);
    }

    if (ins_used) {
        *ins_used = ins_start + b.nins;
    }
    if (cls_used) {
        *cls_used = cls_start + b.ncls;
    }
    return FISKTA_E_OK;
}

/*****************************
 * RESOURCE REQUIREMENTS API *
 *****************************/
void regex_prog_requirements(const FisktaReProg* prog, ReProgRequirements* out)
{
    if (!prog || !out) {
        return;
    }

    out->nins = (size_t)prog->nins;

    // Seen table: nins × RE_SEEN_SLOTS × sizeof(u32), aligned to 4-byte boundary
    size_t raw = (size_t)prog->nins * RE_SEEN_SLOTS * sizeof(u32);
    out->seen_bytes = (raw + 3) & ~(size_t)3; // align up to 4 bytes

    out->counter_count = prog->counter_count;
    out->has_lazy = prog->has_lazy != 0;
}
