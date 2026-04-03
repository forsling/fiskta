// location.h - Location resolution for the fiskta engine
//
// Resolves symbolic location expressions (cursor, BOF, EOF, labels,
// match boundaries, line start/end) to concrete byte offsets, with
// optional offset application and bounds clamping.

#pragma once

#include "fiskta_types.h"
#include "fileio.h"
#include "util.h"

typedef struct LabelWrite {
    i64 pos;
    i32 name_idx;
} LabelWrite;

typedef struct {
    const FisktaVM* vm;
    const FisktaMatch* staged_match;
    i64 staged_cursor;
    const LabelWrite* staged_labels;
    i32 staged_label_count;
    const FisktaView* view;
} LocationContext;

// Clamping policy for location resolution
typedef enum {
    CLAMP_NONE,
    CLAMP_FILE,
    CLAMP_VIEW
} ClampPolicy;

// View helpers — used by both location resolution and engine operations.
static inline i64 view_bof(const FisktaView* v) { return (v && v->active) ? v->lo : 0; }
static inline i64 view_eof(const FisktaView* v, const File* io) { return (v && v->active) ? v->hi : io_size(io); }
static inline i64 view_clamp(const FisktaView* v, const File* io, i64 x) { return clamp64(x, view_bof(v), view_eof(v, io)); }

// Apply delta with clamping to prevent overflow past clamp edges
static inline void apply_delta_with_clamp(i64* base, i64 delta, const FisktaView* v, const File* io, ClampPolicy cp)
{
    i64 lo = (cp == CLAMP_VIEW) ? view_bof(v) : 0;
    i64 hi = (cp == CLAMP_VIEW) ? view_eof(v, io) : io_size(io);
    i64 tgt;
    if ((delta > 0) && (*base > INT64_MAX - delta)) {
        tgt = INT64_MAX;
    } else if ((delta < 0) && (*base < INT64_MIN - delta)) {
        tgt = INT64_MIN;
    } else {
        tgt = *base + delta;
    }
    if (tgt < lo)
        tgt = lo;
    if (tgt > hi)
        tgt = hi;
    *base = tgt;
}

// Resolve a location expression to a byte offset.
enum FisktaErr resolve_location(
    const FisktaLocExpr* loc, File* io, const LocationContext* ctx,
    ClampPolicy clamp, i64* out);
