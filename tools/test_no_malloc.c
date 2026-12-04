// test_no_malloc.c - fiskta_program_requirements() and fiskta_build_program()
// must not touch the heap (zero-malloc embedding contract, see fiskta.h).
//
// Linked with -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc (GNU ld), so every
// heap call made by the library is routed through the counters below.

#include "fiskta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(FISKTA_FW_WIN) || defined(MAX_RE_COUNTERS) || defined(RE_SEEN_SLOTS)
#error "fiskta.h must not transitively include internal fileio/regex headers"
#endif

void* __real_malloc(size_t n);
void* __real_calloc(size_t count, size_t n);
void* __real_realloc(void* p, size_t n);
void* __wrap_malloc(size_t n);
void* __wrap_calloc(size_t count, size_t n);
void* __wrap_realloc(void* p, size_t n);

static volatile int g_counting = 0;
static volatile int g_heap_calls = 0;

void* __wrap_malloc(size_t n)
{
    if (g_counting) {
        g_heap_calls++;
    }
    return __real_malloc(n);
}

void* __wrap_calloc(size_t count, size_t n)
{
    if (g_counting) {
        g_heap_calls++;
    }
    return __real_calloc(count, n);
}

void* __wrap_realloc(void* p, size_t n)
{
    if (g_counting) {
        g_heap_calls++;
    }
    return __real_realloc(p, n);
}

typedef struct {
    const char* name;
    const char* tokens[16];
    bool expect_ok;
} Case;

static const Case k_cases[] = {
    { "literal", { "find", "abc", "take", "3b" }, true },
    { "regex", { "find:re", "a(b|c)+[x-z]{2,4}", "take", "until:re", "q+?" }, true },
    { "print-cursor", { "skip", "2b", "print", "at \\c\\n", "label", "A" }, true },
    { "binary-or", { "find:bin", "41 42", "OR", "fail", "missing" }, true },
    { "parse-error", { "find:re", "a(b", "take", "1b" }, false },
};

static int run_case(const Case* c, bool quiet)
{
    FisktaString toks[16];
    i32 n = 0;
    while (n < 16 && c->tokens[n]) {
        toks[n].bytes = c->tokens[n];
        toks[n].len = strlen(c->tokens[n]);
        n++;
    }

    FisktaBuildOptions opts = { 0 };
    FisktaRuntimeRequirements req;

    g_heap_calls = 0;
    g_counting = 1;
    int rc = fiskta_program_requirements(n, toks, &opts, &req);
    g_counting = 0;
    int req_calls = g_heap_calls;

    if ((rc == FISKTA_EXIT_OK) != c->expect_ok) {
        printf("[FAIL] %s: requirements rc=%d\n", c->name, rc);
        return 1;
    }
    if (req_calls != 0) {
        printf("[FAIL] %s: fiskta_program_requirements made %d heap call(s)\n", c->name, req_calls);
        return 1;
    }
    if (rc != FISKTA_EXIT_OK) {
        if (!quiet) {
            printf("[PASS] %s\n", c->name);
        }
        return 0;
    }

    // Deliberately misaligned block: exercises address-based slice alignment.
    unsigned char* block = malloc(req.arena_bytes + 1);
    if (!block) {
        printf("[FAIL] %s: test malloc failed\n", c->name);
        return 1;
    }
    FisktaProgram prog;
    FisktaRuntimeBuffers buffers;
    g_heap_calls = 0;
    g_counting = 1;
    rc = fiskta_build_program(n, toks, &opts, &prog, block + 1, req.arena_bytes, &buffers);
    g_counting = 0;
    free(block);

    if (rc != FISKTA_EXIT_OK) {
        printf("[FAIL] %s: build rc=%d\n", c->name, rc);
        return 1;
    }
    if (g_heap_calls != 0) {
        printf("[FAIL] %s: fiskta_build_program made %d heap call(s)\n", c->name, g_heap_calls);
        return 1;
    }
    if (!quiet) {
        printf("[PASS] %s\n", c->name);
    }
    return 0;
}

typedef struct {
    char buf[64];
    size_t len;
} CaptureBuf;

static void capture_output(const void* data, size_t len, void* userdata)
{
    CaptureBuf* c = (CaptureBuf*)userdata;
    size_t avail = sizeof(c->buf) - c->len;
    size_t copy = len < avail ? len : avail;
    if (copy > 0) {
        memcpy(c->buf + c->len, data, copy);
        c->len += copy;
    }
}

static int test_zero_init_runtime_config(bool quiet)
{
    const char* raw[] = { "find", "bar", "take", "3b" };
    FisktaString toks[4];
    for (int i = 0; i < 4; ++i) {
        toks[i].bytes = raw[i];
        toks[i].len = strlen(raw[i]);
    }

    FisktaBuildOptions opts = { 0 };
    FisktaRuntimeRequirements req;
    if (fiskta_program_requirements(4, toks, &opts, &req) != FISKTA_EXIT_OK) {
        printf("[FAIL] zero-init-config: requirements failed\n");
        return 1;
    }

    void* arena = malloc(req.arena_bytes);
    if (!arena) {
        printf("[FAIL] zero-init-config: malloc failed\n");
        return 1;
    }

    FisktaProgram prog;
    FisktaRuntimeBuffers buffers;
    int rc = fiskta_build_program(4, toks, &opts, &prog, arena, req.arena_bytes, &buffers);
    if (rc != FISKTA_EXIT_OK) {
        printf("[FAIL] zero-init-config: build rc=%d\n", rc);
        free(arena);
        return 1;
    }

    // Zero-initialized FisktaRuntimeConfig must run normally (not immediately time out).
    CaptureBuf cap = { 0 };
    FisktaRuntimeConfig cfg = { 0 };
    cfg.output_callback = capture_output;
    cfg.output_userdata = &cap;

    const unsigned char input[] = "foo bar baz";
    rc = fiskta_runtime_execute_buffer(&prog, input, sizeof(input) - 1, &buffers, &cfg);
    if (rc != FISKTA_EXIT_OK || cap.len != 3 || memcmp(cap.buf, "bar", 3) != 0) {
        printf("[FAIL] zero-init-config: rc=%d len=%zu\n", rc, cap.len);
        free(arena);
        return 1;
    }

    // Explicit 0 ms exec timeout still returns FISKTA_EXIT_TIMEOUT.
    FisktaRuntimeConfig cfg_to = { 0 };
    cfg_to.has_exec_timeout = true;
    cfg_to.exec_timeout_ms = 0;
    cfg_to.output_callback = capture_output;
    cfg_to.output_userdata = &cap;
    rc = fiskta_runtime_execute_buffer(&prog, input, sizeof(input) - 1, &buffers, &cfg_to);
    free(arena);
    if (rc != FISKTA_EXIT_TIMEOUT) {
        printf("[FAIL] zero-init-config: explicit 0ms timeout rc=%d (expected %d)\n",
            rc, FISKTA_EXIT_TIMEOUT);
        return 1;
    }

    if (!quiet) {
        printf("[PASS] zero-init-config\n");
    }
    return 0;
}

int main(int argc, char** argv)
{
    bool quiet = argc > 1 && (strcmp(argv[1], "--quiet") == 0 || strcmp(argv[1], "-q") == 0);
    int failed = 0;
    int total = (int)(sizeof(k_cases) / sizeof(k_cases[0]));
    for (int i = 0; i < total; ++i) {
        failed += run_case(&k_cases[i], quiet);
    }
    total += 1;
    failed += test_zero_init_runtime_config(quiet);
    printf("\nNo-malloc tests: %d/%d passed, %d failed\n", total - failed, total, failed);
    return failed ? 1 : 0;
}
