#include "location.h"
#include "fileio.h"
#include "fiskta_types.h"
#include "util.h"
#include <limits.h>

enum FisktaErr resolve_location(
    const FisktaLocExpr* loc, File* io, const LocationContext* ctx,
    ClampPolicy clamp, i64* out)
{
    const FisktaVM* vm = ctx->vm;
    const FisktaMatch* staged_match = ctx->staged_match;
    const i64 staged_cursor = ctx->staged_cursor;
    const LabelWrite* staged_labels = ctx->staged_labels;
    const i32 staged_label_count = ctx->staged_label_count;
    const FisktaView* c_view = ctx->view;
    i64 base = 0;

    /*************************
     * RESOLVE BASE LOCATION *
     *************************/
    switch (loc->base) {
    case FISKTA_LOC_CURSOR:
        base = staged_cursor;
        break;
    case FISKTA_LOC_BOF:
        base = view_bof(c_view);
        break;
    case FISKTA_LOC_EOF:
        base = view_eof(c_view, io);
        break;
    case FISKTA_LOC_NAME: {
        // Validate label index bounds
        if (loc->name_idx < 0 || loc->name_idx >= FISKTA_MAX_LABELS) {
            return FISKTA_E_PARSE;
        }
        // Check staged labels first (overrides committed)
        // Search backwards to find most recent operation on this label
        bool found = false;
        for (i32 i = staged_label_count - 1; i >= 0; i--) {
            if (staged_labels[i].name_idx == loc->name_idx) {
                if (staged_labels[i].pos < 0) {
                    return FISKTA_E_LOC_RESOLVE;
                }
                base = staged_labels[i].pos;
                found = true;
                break;
            }
        }
        // If not found in staged, check committed labels
        if (!found) {
            i64 committed_pos = vm->label_pos[loc->name_idx];
            // pos < 0 means cleared - treat as not resolvable
            if (committed_pos >= 0) {
                base = committed_pos;
                found = true;
            }
        }
        if (!found) {
            return FISKTA_E_LOC_RESOLVE;
        }
        break;
    }
    case FISKTA_LOC_MATCH_START:
        if (!staged_match->valid) {
            return FISKTA_E_LOC_RESOLVE;
        }
        base = staged_match->start;
        break;
    case FISKTA_LOC_MATCH_END:
        if (!staged_match->valid) {
            return FISKTA_E_LOC_RESOLVE;
        }
        base = staged_match->end;
        break;
    case FISKTA_LOC_LINE_START: {
        i64 anchor = staged_cursor;
        enum FisktaErr e = io_line_start(io, anchor, &base);
        if (e != FISKTA_E_OK) {
            return e;
        }
        if (base < view_bof(c_view)) {
            base = view_bof(c_view);
        }
        break;
    }
    case FISKTA_LOC_LINE_END: {
        i64 anchor = staged_cursor;
        enum FisktaErr e = io_line_end(io, anchor, &base);
        if (e != FISKTA_E_OK) {
            return e;
        }
        if (base > view_eof(c_view, io)) {
            base = view_eof(c_view, io);
        }
        break;
    }
    default:
        return FISKTA_E_PARSE;
    }

    /*************************
     * APPLY OFFSET (IF ANY) *
     *************************/
    if (loc->offset != 0) {
        if (loc->unit == FISKTA_UNIT_BYTES) {
            apply_delta_with_clamp(&base, loc->offset, c_view, io, clamp == CLAMP_FILE ? CLAMP_FILE : clamp);
        } else if (loc->unit == FISKTA_UNIT_LINES) {
            enum FisktaErr e = io_step_lines(io, base, loc->offset, &base);
            if (e != FISKTA_E_OK) {
                return e;
            }
        } else { // FISKTA_UNIT_CHARS
            i64 cs;
            enum FisktaErr e = io_prev_char_start(io, base, &cs);
            if (e != FISKTA_E_OK) {
                return e;
            }
            e = io_step_chars(io, cs, loc->offset, &cs);
            if (e != FISKTA_E_OK) {
                return e;
            }
            base = cs;
        }
    }

    /*******************
     * CLAMP TO BOUNDS *
     *******************/
    if (clamp == CLAMP_VIEW) {
        *out = view_clamp(c_view, io, base);
    } else if (clamp == CLAMP_FILE) {
        *out = clamp64(base, 0, io_size(io));
    } else {
        *out = base;
    }
    return FISKTA_E_OK;
}
