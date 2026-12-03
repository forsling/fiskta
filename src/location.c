#include "location.h"
#include "fileio.h"
#include "fiskta_types.h"
#include "util.h"

enum FisktaErr resolve_location(
    const FisktaLocExpr* loc, File* io, const LocationContext* ctx,
    IoStep* out)
{
    const FisktaVM* vm = ctx->vm;
    const FisktaMatch* staged_match = ctx->staged_match;
    const i64 staged_cursor = ctx->staged_cursor;
    const LabelWrite* staged_labels = ctx->staged_labels;
    const i32 staged_label_count = ctx->staged_label_count;
    const FisktaView* c_view = ctx->view;
    i64 lo = view_bof(c_view);
    i64 hi = view_eof(c_view, io);
    i64 base = 0;

    /*************************
     * RESOLVE BASE LOCATION *
     *************************/
    switch (loc->base) {
    case FISKTA_LOC_CURSOR:
        base = view_clamp(c_view, io, staged_cursor);
        break;
    case FISKTA_LOC_BOF:
        base = lo;
        break;
    case FISKTA_LOC_EOF:
        base = hi;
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
        if (!found || base < lo || base > hi) {
            return FISKTA_E_LOC_RESOLVE;
        }
        break;
    }
    case FISKTA_LOC_MATCH_START:
    case FISKTA_LOC_MATCH_END:
        if (!staged_match->valid || staged_match->start < lo || staged_match->end > hi
            || staged_match->start > staged_match->end) {
            return FISKTA_E_LOC_RESOLVE;
        }
        base = loc->base == FISKTA_LOC_MATCH_START ? staged_match->start : staged_match->end;
        break;
    case FISKTA_LOC_LINE_START: {
        enum FisktaErr err = io_unit_start(io, c_view, staged_cursor, FISKTA_UNIT_LINES, &base);
        if (err != FISKTA_E_OK) {
            return err;
        }
        break;
    }
    case FISKTA_LOC_LINE_END: {
        IoStep end;
        enum FisktaErr err = io_step(io, c_view, staged_cursor, FISKTA_UNIT_LINES, 1, &end);
        if (err != FISKTA_E_OK) {
            return err;
        }
        base = end.pos;
        break;
    }
    default:
        return FISKTA_E_PARSE;
    }

    if (loc->unit == FISKTA_UNIT_CHARS && loc->offset != 0) {
        enum FisktaErr err = io_unit_start(io, c_view, base, loc->unit, &base);
        if (err != FISKTA_E_OK) {
            return err;
        }
    }
    return io_step(io, c_view, base, loc->unit, loc->offset, out);
}
