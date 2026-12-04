// fiskta_api_contract_runner.c
//
// Small helper binary for fuzzing library build contracts.
// It exercises fiskta_program_requirements() and fiskta_build_program()
// on the same token stream and reports whether the exact-sized arena
// returned by requirements is sufficient for build_program().

#include "fiskta.h"
#include "fiskta_types.h"
#include "regex_vm.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char* prog)
{
    fprintf(stderr, "Usage: %s [--regex-budget-bytes N] [--regex-work-budget N] -- <operations...>\n", prog);
}

static bool parse_u64(const char* s, u64* out)
{
    char* end = NULL;
    unsigned long long v;

    if (!s || !out || s[0] == '\0') {
        return false;
    }

    v = strtoull(s, &end, 10);
    if (!end || *end != '\0') {
        return false;
    }

    *out = (u64)v;
    return true;
}

static void snapshot_error(enum FisktaErr* code_out, char* msg_out, size_t msg_cap)
{
    const char* msg = fiskta_error_message();
    size_t j = 0;

    if (code_out) {
        *code_out = fiskta_error_code();
    }

    if (!msg_out || msg_cap == 0) {
        return;
    }

    msg_out[0] = '\0';
    if (!msg) {
        return;
    }

    while (*msg && j + 1 < msg_cap) {
        char ch = *msg++;
        if (ch == '\n' || ch == '\r') {
            ch = ' ';
        }
        msg_out[j++] = ch;
    }
    msg_out[j] = '\0';
}

static bool token_eq(FisktaString tok, const char* lit)
{
    size_t lit_len = strlen(lit);
    return tok.len == lit_len && memcmp(tok.bytes, lit, lit_len) == 0;
}

static bool has_regex_ops(i32 token_count, const FisktaString* tokens)
{
    i32 i;
    for (i = 0; i < token_count; ++i) {
        if (token_eq(tokens[i], "find:re") || token_eq(tokens[i], "until:re")) {
            return true;
        }
    }
    return false;
}

int main(int argc, char** argv)
{
    i32 argi = 1;
    u64 regex_budget_bytes = 0;
    u64 regex_work_budget = 0;
    FisktaString* tokens = NULL;
    i32 token_count;
    FisktaBuildOptions opts = { 0 };
    FisktaRuntimeRequirements req = { 0 };
    int req_rc;
    int build_rc = -1;
    enum FisktaErr req_err = FISKTA_E_OK;
    enum FisktaErr build_err = FISKTA_E_OK;
    char req_msg[256];
    char build_msg[256];
    bool regex_present;

    while (argi < argc) {
        const char* arg = argv[argi];
        if (strcmp(arg, "--") == 0) {
            argi++;
            break;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (strcmp(arg, "--regex-budget-bytes") == 0) {
            if (argi + 1 >= argc || !parse_u64(argv[argi + 1], &regex_budget_bytes)) {
                usage(argv[0]);
                return 7;
            }
            argi += 2;
            continue;
        }
        if (strcmp(arg, "--regex-work-budget") == 0) {
            if (argi + 1 >= argc || !parse_u64(argv[argi + 1], &regex_work_budget)) {
                usage(argv[0]);
                return 7;
            }
            argi += 2;
            continue;
        }
        fprintf(stderr, "unknown option: %s\n", arg);
        return 7;
    }

    if (argi >= argc) {
        usage(argv[0]);
        return 7;
    }

    token_count = (i32)(argc - argi);
    tokens = calloc((size_t)token_count, sizeof(*tokens));
    if (!tokens) {
        fprintf(stderr, "runner: calloc failed\n");
        return 11;
    }

    for (i32 i = 0; i < token_count; ++i) {
        tokens[i].bytes = argv[argi + i];
        tokens[i].len = strlen(argv[argi + i]);
    }

    opts.regex_budget_bytes = (size_t)regex_budget_bytes;
    opts.regex_work_budget = regex_work_budget;
    regex_present = has_regex_ops(token_count, tokens);

    req_rc = fiskta_program_requirements(token_count, tokens, &opts, &req);
    snapshot_error(&req_err, req_msg, sizeof(req_msg));

    int misaligned_failures = 0;
    if (req_rc == FISKTA_EXIT_OK) {
        // The arena size must suffice for a block of ANY alignment, so build
        // at every byte offset within a max_align_t-sized window.
        const size_t max_shift = 16;
        size_t alloc_size = req.arena_bytes + max_shift;
        unsigned char* block = malloc(alloc_size);
        if (!block) {
            fprintf(stderr, "runner: malloc failed\n");
            free(tokens);
            return 11;
        }

        for (size_t shift = 0; shift < max_shift; ++shift) {
            FisktaProgram prog = { 0 };
            FisktaRuntimeBuffers buffers = { 0 };
            int rc = fiskta_build_program(token_count, tokens, &opts, &prog, block + shift, req.arena_bytes, &buffers);
            if (shift == 0) {
                build_rc = rc;
                snapshot_error(&build_err, build_msg, sizeof(build_msg));
            }
            if (rc != FISKTA_EXIT_OK) {
                misaligned_failures++;
                continue;
            }
            // Slices with alignment requirements must actually be aligned.
            if (((uintptr_t)prog.clauses % _Alignof(FisktaClause)) != 0
                || (buffers.regex.curr && ((uintptr_t)buffers.regex.curr % _Alignof(ReThread)) != 0)
                || (buffers.clause_ranges && ((uintptr_t)buffers.clause_ranges % _Alignof(FisktaRange)) != 0)) {
                misaligned_failures++;
            }
        }
        free(block);
    } else {
        build_msg[0] = '\0';
    }

    printf("token_count=%d\n", token_count);
    printf("has_regex=%d\n", regex_present ? 1 : 0);
    printf("regex_budget_bytes=%llu\n", (unsigned long long)regex_budget_bytes);
    printf("regex_work_budget=%llu\n", (unsigned long long)regex_work_budget);
    printf("req_rc=%d\n", req_rc);
    printf("req_err_code=%d\n", (int)req_err);
    printf("req_err_msg=%s\n", req_msg);
    printf("arena_bytes=%zu\n", req.arena_bytes);
    printf("build_rc=%d\n", build_rc);
    printf("build_err_code=%d\n", (int)build_err);
    printf("build_err_msg=%s\n", build_msg);
    printf("misaligned_failures=%d\n", misaligned_failures);
    printf("contract_violation=%d\n", (req_rc == FISKTA_EXIT_OK && (build_rc != FISKTA_EXIT_OK || misaligned_failures > 0)) ? 1 : 0);

    free(tokens);
    return 0;
}
