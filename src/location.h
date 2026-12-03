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

static inline i64 view_clamp(const FisktaView* v, const File* io, i64 x) { return clamp64(x, view_bof(v), view_eof(v, io)); }

// Resolve a location expression to a byte offset.
enum FisktaErr resolve_location(
    const FisktaLocExpr* loc, File* io, const LocationContext* ctx,
    IoStep* out);
