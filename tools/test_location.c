//
// test_location.c - Focused tests for resolve_location()
//
// Tests location resolution directly against in-memory inputs, covering:
//   - All base location types (cursor, BOF, EOF, labels, match, line boundaries)
//   - Offset application in bytes, lines, and chars (UTF-8)
//   - View boundaries and shortened movements
//   - Staged vs committed label precedence
//   - Error conditions (unset labels, invalid match)
//
// Build: cc -std=c11 -Isrc tools/test_location.c src/location.c src/fileio.c
//        src/util.c -o test_location
// Run:   ./test_location

#include "location.h"
#include "fileio.h"
#include "fiskta_types.h"
#include "util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEARCH_BUF_CAP (FW_WIN > (BK_BLK + OVERLAP_MAX) ? FW_WIN : (BK_BLK + OVERLAP_MAX))

static int g_pass, g_fail;
static int g_quiet;

static void check_ok(const char* name, enum FisktaErr err, i64 got, i64 want)
{
    if (err != FISKTA_E_OK) {
        printf("[FAIL] %s — unexpected error %d\n", name, err);
        g_fail++;
    } else if (got != want) {
        printf("[FAIL] %s — want %ld, got %ld\n", name, (long)want, (long)got);
        g_fail++;
    } else {
        if (!g_quiet) {
            printf("[PASS] %s\n", name);
        }
        g_pass++;
    }
}

static void check_err(const char* name, enum FisktaErr err, enum FisktaErr want)
{
    if (err != want) {
        printf("[FAIL] %s — want error %d, got %d\n", name, want, err);
        g_fail++;
    } else {
        if (!g_quiet) {
            printf("[PASS] %s\n", name);
        }
        g_pass++;
    }
}

// Helper: create a File backed by a string
static int open_buf(File* io, unsigned char* sbuf, const char* data)
{
    enum FisktaErr e = io_open_buffer(io, (const unsigned char*)data,
        strlen(data), sbuf, SEARCH_BUF_CAP);
    if (e != FISKTA_E_OK) {
        fprintf(stderr, "io_open_buffer failed: %d\n", e);
        return -1;
    }
    return 0;
}

// Helper: init VM with all labels cleared
static FisktaVM make_vm(i64 cursor)
{
    FisktaVM vm;
    memset(&vm, 0, sizeof(vm));
    vm.cursor = cursor;
    vm.last_match.valid = false;
    vm.view.active = false;
    for (i32 i = 0; i < FISKTA_MAX_LABELS; i++)
        vm.label_pos[i] = -1;
    return vm;
}

// Helper: make a location expression
static FisktaLocExpr loc(FisktaLocBase base, i64 offset, FisktaUnit unit, i32 name_idx)
{
    FisktaLocExpr l;
    l.base = base;
    l.offset = offset;
    l.unit = unit;
    l.name_idx = name_idx;
    return l;
}

static enum FisktaErr resolve_location_state(
    const FisktaLocExpr* loc_expr,
    File* io,
    const FisktaVM* vm,
    const FisktaMatch* staged_match,
    i64 staged_cursor,
    const LabelWrite* staged_labels,
    i32 staged_label_count,
    const FisktaView* view,
    i64* out)
{
    LocationContext ctx = {
        .vm = vm,
        .staged_match = staged_match,
        .staged_cursor = staged_cursor,
        .staged_labels = staged_labels,
        .staged_label_count = staged_label_count,
        .view = view,
    };
    IoStep step = { 0 };
    enum FisktaErr err = resolve_location(loc_expr, io, &ctx, &step);
    *out = step.pos;
    return err;
}

// ---- Test groups ----

static void test_cursor(File* io)
{
    FisktaVM vm = make_vm(10);
    FisktaMatch m = { .valid = false };
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;

    // cursor with no offset
    l = loc(FISKTA_LOC_CURSOR, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 10, NULL, 0, NULL, &out);
    check_ok("cursor-bare", e, out, 10);

    // cursor +5 bytes
    l = loc(FISKTA_LOC_CURSOR, 5, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 10, NULL, 0, NULL, &out);
    check_ok("cursor+5b", e, out, 15);

    // cursor -3 bytes
    l = loc(FISKTA_LOC_CURSOR, -3, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 10, NULL, 0, NULL, &out);
    check_ok("cursor-3b", e, out, 7);

    // cursor clamped to 0
    l = loc(FISKTA_LOC_CURSOR, -100, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, NULL, &out);
    check_ok("cursor-clamp-lo", e, out, 0);

    // cursor clamped to file size
    l = loc(FISKTA_LOC_CURSOR, 10000, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, NULL, &out);
    check_ok("cursor-clamp-hi", e, out, io_size(io));
}

static void test_bof_eof(File* io)
{
    FisktaVM vm = make_vm(5);
    FisktaMatch m = { .valid = false };
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;

    // BOF with no view
    l = loc(FISKTA_LOC_BOF, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, NULL, &out);
    check_ok("bof-no-view", e, out, 0);

    // EOF with no view
    l = loc(FISKTA_LOC_EOF, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, NULL, &out);
    check_ok("eof-no-view", e, out, io_size(io));

    // BOF with active view
    FisktaView v = { .lo = 10, .hi = 16, .active = true };
    l = loc(FISKTA_LOC_BOF, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, &v, &out);
    check_ok("bof-view", e, out, 10);

    // EOF with active view
    l = loc(FISKTA_LOC_EOF, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, &v, &out);
    check_ok("eof-view", e, out, 16);

    // BOF +3 bytes
    l = loc(FISKTA_LOC_BOF, 3, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, NULL, &out);
    check_ok("bof+3b", e, out, 3);

    // EOF -2 bytes
    l = loc(FISKTA_LOC_EOF, -2, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, NULL, &out);
    check_ok("eof-2b", e, out, io_size(io) - 2);
}

static void test_match(File* io)
{
    FisktaVM vm = make_vm(0);
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;

    // Valid match
    FisktaMatch m = { .start = 3, .end = 7, .valid = true };

    l = loc(FISKTA_LOC_MATCH_START, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("match-start", e, out, 3);

    l = loc(FISKTA_LOC_MATCH_END, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("match-end", e, out, 7);

    l = loc(FISKTA_LOC_MATCH_START, 2, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("match-start+2b", e, out, 5);

    FisktaView view = { .active = true, .lo = 5, .hi = 10 };
    l = loc(FISKTA_LOC_MATCH_END, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 5, NULL, 0, &view, &out);
    check_err("match-end-inside-straddling-match", e, FISKTA_E_LOC_RESOLVE);

    // Invalid match → error
    FisktaMatch mi = { .valid = false };
    l = loc(FISKTA_LOC_MATCH_START, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &mi, 0, NULL, 0, NULL, &out);
    check_err("match-invalid", e, FISKTA_E_LOC_RESOLVE);
}

static void test_labels(File* io)
{
    FisktaVM vm = make_vm(0);
    FisktaMatch m = { .valid = false };
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;

    // Committed label
    vm.label_pos[0] = 4;
    l = loc(FISKTA_LOC_NAME, 0, FISKTA_UNIT_BYTES, 0);
    e = resolve_location_state(&l, io, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("label-committed", e, out, 4);

    // Staged label overrides committed
    LabelWrite staged[2];
    staged[0] = (LabelWrite){ .pos = 9, .name_idx = 0 };
    l = loc(FISKTA_LOC_NAME, 0, FISKTA_UNIT_BYTES, 0);
    e = resolve_location_state(&l, io, &vm, &m, 0, staged, 1, NULL, &out);
    check_ok("label-staged-override", e, out, 9);

    // Staged label: most recent write wins
    staged[0] = (LabelWrite){ .pos = 10, .name_idx = 0 };
    staged[1] = (LabelWrite){ .pos = 16, .name_idx = 0 };
    l = loc(FISKTA_LOC_NAME, 0, FISKTA_UNIT_BYTES, 0);
    e = resolve_location_state(&l, io, &vm, &m, 0, staged, 2, NULL, &out);
    check_ok("label-staged-last-wins", e, out, 16);

    // Staged clear (pos < 0) → error
    staged[0] = (LabelWrite){ .pos = -1, .name_idx = 0 };
    l = loc(FISKTA_LOC_NAME, 0, FISKTA_UNIT_BYTES, 0);
    e = resolve_location_state(&l, io, &vm, &m, 0, staged, 1, NULL, &out);
    check_err("label-staged-cleared", e, FISKTA_E_LOC_RESOLVE);

    // Unset label → error
    FisktaVM vm2 = make_vm(0);
    l = loc(FISKTA_LOC_NAME, 0, FISKTA_UNIT_BYTES, 5);
    e = resolve_location_state(&l, io, &vm2, &m, 0, NULL, 0, NULL, &out);
    check_err("label-unset", e, FISKTA_E_LOC_RESOLVE);

    // Out-of-bounds label index → parse error
    l = loc(FISKTA_LOC_NAME, 0, FISKTA_UNIT_BYTES, FISKTA_MAX_LABELS);
    e = resolve_location_state(&l, io, &vm, &m, 0, NULL, 0, NULL, &out);
    check_err("label-oob", e, FISKTA_E_PARSE);
}

static void test_lines(File* io)
{
    // io data is "Hello\nWorld\nTest\n" (see main)
    FisktaVM vm = make_vm(0);
    FisktaMatch m = { .valid = false };
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;

    // LINE_START at cursor in middle of "World" (offset 8)
    l = loc(FISKTA_LOC_LINE_START, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 8, NULL, 0, NULL, &out);
    check_ok("line-start-mid", e, out, 6); // "World" starts at byte 6

    // LINE_END at cursor in middle of "World" (offset 8)
    l = loc(FISKTA_LOC_LINE_END, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 8, NULL, 0, NULL, &out);
    check_ok("line-end-mid", e, out, 12); // "World\n" ends at byte 12

    // LINE_START at byte 0 → stays at 0
    l = loc(FISKTA_LOC_LINE_START, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("line-start-first", e, out, 0);

    // LINE_START clamped by view
    FisktaView v = { .lo = 8, .hi = 16, .active = true };
    l = loc(FISKTA_LOC_LINE_START, 0, FISKTA_UNIT_BYTES, -1);
    // cursor at 9 ("orld\n"), line starts at 6 but view.lo=8
    e = resolve_location_state(&l, io, &vm, &m, 9, NULL, 0, &v, &out);
    check_ok("line-start-view-clamp", e, out, 8);
}

static void test_line_offset(File* io)
{
    // io data is "Hello\nWorld\nTest\n" (see main)
    FisktaVM vm = make_vm(0);
    FisktaMatch m = { .valid = false };
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;

    // cursor at 0, +1 line → line start of "World" = 6
    l = loc(FISKTA_LOC_CURSOR, 1, FISKTA_UNIT_LINES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("cursor+1line", e, out, 6);

    // cursor at 6 ("World"), +1 line → line start of "Test" = 12
    l = loc(FISKTA_LOC_CURSOR, 1, FISKTA_UNIT_LINES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 6, NULL, 0, NULL, &out);
    check_ok("cursor+1line-from6", e, out, 12);

    // cursor at 12 ("Test"), -1 line → line start of "World" = 6
    l = loc(FISKTA_LOC_CURSOR, -1, FISKTA_UNIT_LINES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 12, NULL, 0, NULL, &out);
    check_ok("cursor-1line", e, out, 6);
}

static void test_utf8_chars(File* io_utf8)
{
    // io data is "aé日b" = 61 c3a9 e697a5 62 (8 bytes, 4 codepoints)
    FisktaVM vm = make_vm(0);
    FisktaMatch m = { .valid = false };
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;

    // cursor at 0, +1 char → byte 1 (past 'a')
    l = loc(FISKTA_LOC_CURSOR, 1, FISKTA_UNIT_CHARS, -1);
    e = resolve_location_state(&l, io_utf8, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("utf8+1char", e, out, 1);

    // cursor at 0, +2 chars → byte 3 (past 'a' + 'é')
    l = loc(FISKTA_LOC_CURSOR, 2, FISKTA_UNIT_CHARS, -1);
    e = resolve_location_state(&l, io_utf8, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("utf8+2chars", e, out, 3);

    // cursor at 0, +3 chars → byte 6 (past 'a' + 'é' + '日')
    l = loc(FISKTA_LOC_CURSOR, 3, FISKTA_UNIT_CHARS, -1);
    e = resolve_location_state(&l, io_utf8, &vm, &m, 0, NULL, 0, NULL, &out);
    check_ok("utf8+3chars", e, out, 6);

    // cursor at 6 ('b'), -1 char → byte 3 ('日' start)
    l = loc(FISKTA_LOC_CURSOR, -1, FISKTA_UNIT_CHARS, -1);
    e = resolve_location_state(&l, io_utf8, &vm, &m, 6, NULL, 0, NULL, &out);
    check_ok("utf8-1char", e, out, 3);
}

static void test_view_clamping(File* io)
{
    FisktaVM vm = make_vm(0);
    FisktaMatch m = { .valid = false };
    i64 out;
    enum FisktaErr e;
    FisktaLocExpr l;
    FisktaView v = { .lo = 5, .hi = 12, .active = true };

    // cursor at 3, clamped to view → 5
    l = loc(FISKTA_LOC_CURSOR, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 3, NULL, 0, &v, &out);
    check_ok("view-clamp-lo", e, out, 5);

    // cursor at 15, clamped to view → 12
    l = loc(FISKTA_LOC_CURSOR, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 15, NULL, 0, &v, &out);
    check_ok("view-clamp-hi", e, out, 12);

    // cursor at 8, within view → 8
    l = loc(FISKTA_LOC_CURSOR, 0, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 8, NULL, 0, &v, &out);
    check_ok("view-within", e, out, 8);

    // cursor +100 bytes, clamped to view hi
    l = loc(FISKTA_LOC_CURSOR, 100, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 8, NULL, 0, &v, &out);
    check_ok("view-offset-clamp-hi", e, out, 12);

    // cursor -100 bytes, clamped to view lo
    l = loc(FISKTA_LOC_CURSOR, -100, FISKTA_UNIT_BYTES, -1);
    e = resolve_location_state(&l, io, &vm, &m, 8, NULL, 0, &v, &out);
    check_ok("view-offset-clamp-lo", e, out, 5);
}

static void check_step(File* io, const FisktaView* view, const char* name, i64 cursor,
    FisktaLocBase base, FisktaUnit unit, i64 delta, i64 want, bool shortened)
{
    LocationContext ctx = { .staged_cursor = cursor, .view = view };
    FisktaLocExpr expr = loc(base, delta, unit, -1);
    IoStep step = { 0 };
    enum FisktaErr err = resolve_location(&expr, io, &ctx, &step);
    if (err == FISKTA_E_OK && step.shortened != shortened) {
        printf("[FAIL] %s — want shortened=%d, got %d\n", name, shortened, step.shortened);
        g_fail++;
    } else {
        check_ok(name, err, step.pos, want);
    }
}

static void test_boundaries(File* io)
{
    // "Hello\nWorld\nTest\n", sliced to "o\nW".
    FisktaView view = { .lo = 4, .hi = 7, .active = true };
    check_step(io, &view, "byte-exact-hi", 4, FISKTA_LOC_CURSOR, FISKTA_UNIT_BYTES, 3, 7, false);
    check_step(io, &view, "byte-over-hi", 4, FISKTA_LOC_CURSOR, FISKTA_UNIT_BYTES, INT64_MAX, 7, true);
    check_step(io, &view, "byte-over-lo", 7, FISKTA_LOC_CURSOR, FISKTA_UNIT_BYTES, INT64_MIN, 4, true);
    check_step(io, &view, "line-exact-hi", 4, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, 2, 7, false);
    check_step(io, &view, "line-over-hi", 4, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, 3, 7, true);
    check_step(io, &view, "line-exact-lo", 7, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, -2, 4, false);
    check_step(io, &view, "line-over-lo", 7, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, -3, 4, true);
    check_step(io, &view, "line-start-at-view-edge", 5, FISKTA_LOC_LINE_START, FISKTA_UNIT_LINES, 0, 4, false);
    check_step(io, &view, "line-end-at-view-edge", 6, FISKTA_LOC_LINE_END, FISKTA_UNIT_LINES, 0, 7, false);
    check_step(io, NULL, "line-exact-physical-eof", 0, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, 3, 17, false);
    check_step(io, NULL, "line-over-physical-eof", 0, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, 4, 17, true);
    view.lo = view.hi;
    check_step(io, &view, "empty-view-zero", 7, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, 0, 7, false);
    check_step(io, &view, "empty-view-forward", 7, FISKTA_LOC_CURSOR, FISKTA_UNIT_LINES, 1, 7, true);
}

static void test_split_chars(File* io)
{
    // Slice "aé日b" through both multibyte characters, leaving A9 E6 97.
    FisktaView view = { .lo = 2, .hi = 5, .active = true };
    check_step(io, &view, "split-char-forward", 2, FISKTA_LOC_CURSOR, FISKTA_UNIT_CHARS, 2, 4, false);
    check_step(io, &view, "split-char-backward", 5, FISKTA_LOC_CURSOR, FISKTA_UNIT_CHARS, -1, 4, false);
    check_step(io, &view, "char-exact-hi", 2, FISKTA_LOC_CURSOR, FISKTA_UNIT_CHARS, 3, 5, false);
    check_step(io, &view, "char-over-hi", 2, FISKTA_LOC_CURSOR, FISKTA_UNIT_CHARS, 4, 5, true);
    check_step(io, &view, "char-exact-lo", 5, FISKTA_LOC_CURSOR, FISKTA_UNIT_CHARS, -3, 2, false);
    check_step(io, &view, "char-over-lo", 5, FISKTA_LOC_CURSOR, FISKTA_UNIT_CHARS, -4, 2, true);
}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0) {
            g_quiet = 1;
        }
    }
    unsigned char* sbuf = malloc(SEARCH_BUF_CAP);
    if (!sbuf) {
        fprintf(stderr, "malloc failed\n");
        return 1;
    }

    // Main test data: "Hello\nWorld\nTest\n"
    File io;
    if (open_buf(&io, sbuf, "Hello\nWorld\nTest\n") < 0)
        return 1;

    test_boundaries(&io);
    test_cursor(&io);
    test_bof_eof(&io);
    test_match(&io);
    test_labels(&io);
    test_lines(&io);
    test_line_offset(&io);
    test_view_clamping(&io);
    io_close(&io);

    // UTF-8 test data: "aé日b" = 61 c3a9 e697a5 62
    const unsigned char utf8_data[] = { 0x61, 0xc3, 0xa9, 0xe6, 0x97, 0xa5, 0x62, 0x00 };
    File io_utf8;
    if (io_open_buffer(&io_utf8, utf8_data, 7, sbuf, SEARCH_BUF_CAP) != FISKTA_E_OK)
        return 1;
    test_utf8_chars(&io_utf8);
    test_split_chars(&io_utf8);
    io_close(&io_utf8);

    free(sbuf);

    printf("\nLocation tests: %d/%d passed, %d failed\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
