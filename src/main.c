#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cli_help.h"
#include "fiskta.h"
#include "fiskta_types.h"
#include "util.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef FISKTA_VERSION
#define FISKTA_VERSION "dev"
#endif

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

// Error printing for CLI
static void print_err(enum FisktaErr e)
{
    i32 position = fiskta_error_position();
    const char* message = fiskta_error_message();

    fprintf(stderr, "fiskta: %s", fiskta_err_str(e));

    if (message && fiskta_error_code() == e) {
        if (position >= 0) {
            fprintf(stderr, ": %s (token %d)", message, position + 1);
        } else {
            fprintf(stderr, ": %s", message);
        }
    }

    fputc('\n', stderr);
}

typedef struct {
    FisktaString* tokens;
    i32 token_count;
} Operations;

// Forward declarations
static int parse_time_option(const char* value, const char* opt_name, i32* out);
static int load_ops_from_cli_options(const char* ops_arg, const char* ops_file, int ops_index, int argc, char** argv,
    FisktaString* tokens_view, char* file_content_buf, char* tokenize_scratch,
    Operations* out);
static int parse_until_idle_option(const char* value, i32* out);

static bool parse_cli_args(int argc, char** argv,
    FisktaRuntimeConfig* config_out,
    const char** input_path_out,
    const char** ops_arg_out,
    const char** ops_file_out,
    int* ops_index,
    int* exit_code_out)
{
    if (!config_out || !input_path_out || !ops_arg_out || !ops_file_out || !ops_index || !exit_code_out) {
        return false;
    }

    FisktaRuntimeConfig cfg = { 0 };
    const char* input_path = "-";
    const char* ops_arg = NULL;
    const char* ops_file = NULL;

    *exit_code_out = -1;

    int argi = 1;
    while (argi < argc) {
        const char* arg = argv[argi];
        if (strcmp(arg, "--") == 0) {
            argi++;
            break;
        }
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage();
            *exit_code_out = FISKTA_EXIT_OK;
            return false;
        }
        if (strcmp(arg, "-v") == 0 || strcmp(arg, "--version") == 0) {
            printf("fiskta - (fi)nd (sk)ip (ta)ke v%s\n", FISKTA_VERSION);
            *exit_code_out = FISKTA_EXIT_OK;
            return false;
        }
        if (strcmp(arg, "-i") == 0 || strcmp(arg, "--input") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "fiskta: --input requires a path\n");
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            input_path = argv[argi + 1];
            argi += 2;
            continue;
        }
        if (strncmp(arg, "--input=", 8) == 0) {
            if (arg[8] == '\0') {
                fprintf(stderr, "fiskta: --input requires a path\n");
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            input_path = arg + 8;
            argi++;
            continue;
        }
        if (strcmp(arg, "-u") == 0 || strcmp(arg, "--until-idle") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "fiskta: -u/--until-idle requires a value\n");
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            if (parse_until_idle_option(argv[argi + 1], &cfg.idle_timeout_ms) != 0) {
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            cfg.has_idle_timeout = (cfg.idle_timeout_ms >= 0);
            argi += 2;
            continue;
        }
        if (strncmp(arg, "--until-idle=", 13) == 0) {
            if (parse_until_idle_option(arg + 13, &cfg.idle_timeout_ms) != 0) {
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            cfg.has_idle_timeout = (cfg.idle_timeout_ms >= 0);
            argi++;
            continue;
        }
        if (strncmp(arg, "-u", 2) == 0 && arg[2] != '\0') {
            const char* value = arg + 2;
            if (value[0] == '=') {
                value++;
            }
            if (value[0] == '\0') {
                fprintf(stderr, "fiskta: -u/--until-idle requires a value\n");
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            if (parse_until_idle_option(value, &cfg.idle_timeout_ms) != 0) {
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            cfg.has_idle_timeout = (cfg.idle_timeout_ms >= 0);
            argi++;
            continue;
        }
        if (strcmp(arg, "--for") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "fiskta: --for requires a value\n");
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            if (parse_time_option(argv[argi + 1], "--for", &cfg.exec_timeout_ms) != 0) {
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            cfg.has_exec_timeout = true;
            argi += 2;
            continue;
        }
        if (strncmp(arg, "--for=", 6) == 0) {
            if (parse_time_option(arg + 6, "--for", &cfg.exec_timeout_ms) != 0) {
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            cfg.has_exec_timeout = true;
            argi++;
            continue;
        }
        if (strcmp(arg, "-c") == 0 || strcmp(arg, "--continue") == 0
            || strcmp(arg, "-C") == 0 || strcmp(arg, "--continue-on-fail") == 0) {
            cfg.loop_enabled = true;
            if (arg[1] == 'C' || strstr(arg, "-on-fail")) {
                cfg.ignore_loop_failures = true;
            }
            // Optional time value follows. Only consume if it looks like a time token.
            if (argi + 1 < argc) {
                const char* val = argv[argi + 1];
                // Quick lookahead without emitting parse errors
                bool ok = false;
                if (val && *val) {
                    const unsigned char* p = (const unsigned char*)val;
                    bool all_zero = true;
                    while (*p >= '0' && *p <= '9') {
                        all_zero = all_zero && *p == '0';
                        p++;
                    }
                    if (p != (const unsigned char*)val) {
                        const char* suf = (const char*)p;
                        if (*suf == '\0') {
                            ok = all_zero;
                        } else if (strcmp(suf, "ms") == 0 || strcmp(suf, "s") == 0 || strcmp(suf, "m") == 0 || strcmp(suf, "h") == 0) {
                            ok = true;
                        }
                    }
                }
                if (ok) {
                    if (parse_time_option(val, arg, &cfg.loop_ms) != 0) {
                        *exit_code_out = FISKTA_EXIT_USAGE;
                        return false;
                    }
                    argi += 2;
                    continue;
                }
            }
            // No interval provided: default tight loop
            cfg.loop_ms = 0;
            argi++;
            continue;
        }
        if (strcmp(arg, "--ops") == 0) {
            if (ops_arg || ops_file) {
                fprintf(stderr, "fiskta: --ops specified multiple times\n");
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            if (argi + 1 >= argc) {
                fprintf(stderr, "fiskta: --ops requires a string\n");
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            ops_arg = argv[argi + 1];
            argi += 2;
            continue;
        }
        if (strcmp(arg, "--ops-file") == 0 || strcmp(arg, "-f") == 0) {
            if (ops_arg || ops_file) {
                fprintf(stderr, "fiskta: %s conflicts with previous --ops/--ops-file/-f\n", arg);
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            if (argi + 1 >= argc) {
                fprintf(stderr, "fiskta: %s requires a path\n", arg);
                *exit_code_out = FISKTA_EXIT_USAGE;
                return false;
            }
            ops_file = argv[argi + 1];
            argi += 2;
            continue;
        }
        if (arg[0] == '-') {
            if (arg[1] == '\0' || isdigit((unsigned char)arg[1])) {
                break;
            }
            fprintf(stderr, "fiskta: unknown option %s\n", arg);
            *exit_code_out = FISKTA_EXIT_USAGE;
            return false;
        }
        break;
    }

    *config_out = cfg;
    *input_path_out = input_path;
    *ops_arg_out = ops_arg;
    *ops_file_out = ops_file;
    *ops_index = argi;
    return true;
}

enum {
    MAX_TOKENS = 1024,
    MAX_NEEDLE_BYTES = 16384
};

static int parse_time_option(const char* value, const char* opt_name, i32* out)
{
    if (!value || !opt_name || !out) {
        return 1;
    }

    const unsigned char* p = (const unsigned char*)value;
    if (*p == '\0') {
        fprintf(stderr, "fiskta: %s expects a non-negative integer with suffix (ms|s|m|h)\n", opt_name);
        return 1;
    }

    i32 base = 0;
    while (*p >= '0' && *p <= '9') {
        int digit = (int)(*p - '0');
        if (base > INT32_MAX / 10 || (base == INT32_MAX / 10 && digit > (INT32_MAX % 10))) {
            fprintf(stderr, "fiskta: %s value too large\n", opt_name);
            return 1;
        }
        base = base * 10 + digit;
        p++;
    }

    if (p == (const unsigned char*)value) {
        fprintf(stderr, "fiskta: %s expects a non-negative integer with suffix (ms|s|m|h)\n", opt_name);
        return 1;
    }

    const char* suffix = (const char*)p;
    if (*suffix != '\0' && strcmp(suffix, "ms") != 0 && strcmp(suffix, "s") != 0 && strcmp(suffix, "m") != 0 && strcmp(suffix, "h") != 0) {
        fprintf(stderr, "fiskta: %s invalid suffix '%s' (valid: ms, s, m, h)\n", opt_name, suffix);
        return 1;
    }

    if (base == 0) {
        if (*suffix == '\0' || strcmp(suffix, "ms") == 0 || strcmp(suffix, "s") == 0
            || strcmp(suffix, "m") == 0 || strcmp(suffix, "h") == 0) {
            *out = 0;
            return 0;
        }
        return 1;
    }

    if (*suffix == '\0') {
        fprintf(stderr, "fiskta: %s requires a suffix (ms|s|m|h) for non-zero values\n", opt_name);
        return 1;
    }

    i32 multiplier = 1;
    if (strcmp(suffix, "ms") == 0) {
        multiplier = 1;
    } else if (strcmp(suffix, "s") == 0) {
        multiplier = 1000;
    } else if (strcmp(suffix, "m") == 0) {
        multiplier = 60000;
    } else if (strcmp(suffix, "h") == 0) {
        multiplier = 3600000;
    }

    if (base > 0 && base > INT32_MAX / multiplier) {
        fprintf(stderr, "fiskta: %s value too large\n", opt_name);
        return 1;
    }

    *out = base * multiplier;
    return 0;
}

static int parse_until_idle_option(const char* value, i32* out)
{
    if (!value || !out) {
        return 1;
    }
    if (strcmp(value, "none") == 0 || strcmp(value, "off") == 0 || strcmp(value, "-1") == 0) {
        *out = -1;
        return 0;
    }
    return parse_time_option(value, "--until-idle", out);
}

// Report a tokenize_ops_string() failure (n < 0) or empty result (n == 0).
// Returns the exit code to use.
static int report_tokenize_result(i32 n, const char* what)
{
    switch (n) {
    case TOKENIZE_ERR_UNTERMINATED_QUOTE:
        fprintf(stderr, "fiskta: unterminated quote in %s\n", what);
        return FISKTA_EXIT_PARSE;
    case TOKENIZE_ERR_TOO_MANY_TOKENS:
        fprintf(stderr, "fiskta: too many operation tokens (max %d)\n", MAX_TOKENS);
        return FISKTA_EXIT_CAPACITY;
    case TOKENIZE_ERR_TOO_LONG:
        fprintf(stderr, "fiskta: operations string too long (max %d bytes)\n", MAX_NEEDLE_BYTES - 1);
        return FISKTA_EXIT_CAPACITY;
    default:
        fprintf(stderr, "fiskta: empty %s\n", what);
        return FISKTA_EXIT_USAGE;
    }
}

// Load operations from CLI options (--ops string, --ops-file, or positional args)
// Returns exit code on error, 0 on success
static int load_ops_from_cli_options(const char* ops_arg, const char* ops_file, int ops_index, int argc, char** argv,
    FisktaString* tokens_view, char* file_content_buf, char* tokenize_scratch,
    Operations* out)
{
    if (!tokens_view || !file_content_buf || !tokenize_scratch || !out) {
        return FISKTA_EXIT_PARSE;
    }

    if (ops_file) {
        // Load operations from file
        if (ops_index < argc) {
            fprintf(stderr, "fiskta: --ops-file/-f cannot be combined with positional operations\n");
            return FISKTA_EXIT_USAGE;
        }

        FILE* cf = fopen(ops_file, "rb");
        if (!cf) {
            fprintf(stderr, "fiskta: unable to open ops file %s\n", ops_file);
            return FISKTA_EXIT_IO;
        }

        size_t total = fread(file_content_buf, 1, MAX_NEEDLE_BYTES - 1, cf);
        // A full read does not set EOF; probe one more byte to tell "exactly
        // at the limit" apart from "too long".
        bool too_long = (total == MAX_NEEDLE_BYTES - 1) && fgetc(cf) != EOF;
        if (ferror(cf)) {
            fclose(cf);
            fprintf(stderr, "fiskta: error reading ops file %s\n", ops_file);
            return FISKTA_EXIT_IO;
        }
        fclose(cf);
        if (too_long) {
            fprintf(stderr, "fiskta: operations file too long (max %d bytes)\n", MAX_NEEDLE_BYTES - 1);
            return FISKTA_EXIT_CAPACITY;
        }

        file_content_buf[total] = '\0';
        if (total == 0) {
            fprintf(stderr, "fiskta: empty ops file\n");
            return FISKTA_EXIT_USAGE;
        }
        if (memchr(file_content_buf, '\0', total)) {
            fprintf(stderr, "fiskta: ops file %s contains a NUL byte\n", ops_file);
            return FISKTA_EXIT_PARSE;
        }

        i32 n = tokenize_ops_string(file_content_buf, tokens_view, MAX_TOKENS, tokenize_scratch, MAX_NEEDLE_BYTES);
        if (n <= 0) {
            return report_tokenize_result(n, "ops string");
        }

        out->tokens = tokens_view;
        out->token_count = n;
        /* no-op */

    } else if (ops_arg) {
        // Load operations from --ops string
        if (ops_index < argc) {
            fprintf(stderr, "fiskta: --ops cannot be combined with positional operations\n");
            return FISKTA_EXIT_USAGE;
        }

        i32 n = tokenize_ops_string(ops_arg, tokens_view, MAX_TOKENS, tokenize_scratch, MAX_NEEDLE_BYTES);
        if (n <= 0) {
            return report_tokenize_result(n, "ops string");
        }

        out->tokens = tokens_view;
        out->token_count = n;
        /* no-op */

    } else {
        // Load operations from positional arguments
        i32 token_count = (i32)(argc - ops_index);
        if (token_count <= 0) {
            fprintf(stderr, "fiskta: missing operations\n");
            fprintf(stderr, "Try 'fiskta --help' for more information.\n");
            return FISKTA_EXIT_USAGE;
        }

        char** tokens = argv + ops_index;
        if (token_count == 1 && strchr(tokens[0], ' ')) {
            // Single token with spaces - use optimized tokenizer
            i32 n = tokenize_ops_string(tokens[0], tokens_view, MAX_TOKENS, tokenize_scratch, MAX_NEEDLE_BYTES);
            if (n <= 0) {
                return report_tokenize_result(n, "operations string");
            }
            out->tokens = tokens_view;
            out->token_count = n;
            /* no-op */
        } else {
            // Multiple tokens or single token without spaces
            if (token_count > MAX_TOKENS) {
                fprintf(stderr, "fiskta: too many operation tokens (max %d)\n", MAX_TOKENS);
                return FISKTA_EXIT_CAPACITY;
            }
            out->tokens = tokens_view;
            out->token_count = token_count;
            convert_tokens_to_strings(tokens, token_count, tokens_view);
        }
    }

    return FISKTA_EXIT_OK; // Success
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    /************************
     * CLI ARGUMENT PARSING *
     ************************/
    FisktaRuntimeConfig config;
    const char* input_path = NULL;
    const char* ops_arg = NULL;
    const char* ops_file = NULL;
    int ops_index = 0;
    int parse_exit = -1;
    if (!parse_cli_args(argc, argv, &config, &input_path, &ops_arg, &ops_file, &ops_index, &parse_exit)) {
        return (parse_exit >= 0) ? parse_exit : FISKTA_EXIT_OK;
    }

    /***************************
     * OPERATION TOKEN PARSING *
     ***************************/
    FisktaString tokens_view[MAX_TOKENS];
    char file_content_buf[MAX_NEEDLE_BYTES];
    char tokenize_scratch[MAX_NEEDLE_BYTES];
    Operations ops = { 0 };
    int ops_result = load_ops_from_cli_options(ops_arg, ops_file, ops_index, argc, argv,
        tokens_view, file_content_buf, tokenize_scratch, &ops);
    if (ops_result != FISKTA_EXIT_OK) {
        return ops_result;
    }

    /*******************************
     * PROGRAM MEMORY REQUIREMENTS *
     *******************************/
    FisktaBuildOptions build_opts = { 0 }; // Use defaults
    FisktaRuntimeRequirements req;
    int ret = fiskta_program_requirements(ops.token_count, ops.tokens, &build_opts, &req);
    if (ret != FISKTA_EXIT_OK) {
        if (fiskta_error_code() != FISKTA_E_OK) {
            print_err(fiskta_error_code());
        }
        return ret;
    }

    /********************
     * ARENA ALLOCATION *
     ********************/
    void* arena = malloc(req.arena_bytes);
    if (!arena) {
        fprintf(stderr, "fiskta: failed to allocate %zu bytes\n", req.arena_bytes);
        return FISKTA_EXIT_RESOURCE;
    }

    /***************************
     * BUILD PROGRAM (COMPILE) *
     ***************************/
    FisktaProgram prog;
    FisktaRuntimeBuffers buffers;
    ret = fiskta_build_program(ops.token_count, ops.tokens, &build_opts, &prog, arena, req.arena_bytes, &buffers);
    if (ret != FISKTA_EXIT_OK) {
        if (fiskta_error_code() != FISKTA_E_OK) {
            print_err(fiskta_error_code());
        }
        free(arena);
        return ret;
    }

    /*******************
     * EXECUTE PROGRAM *
     *******************/
    ret = fiskta_runtime_execute(&prog, input_path, &buffers, &config);
    if (ret != FISKTA_EXIT_OK && ret != FISKTA_EXIT_PROGRAM_FAIL) {
        if (fiskta_error_code() != FISKTA_E_OK) {
            print_err(fiskta_error_code());
        }
    }

    // Buffered stdout write errors (EPIPE, ENOSPC, ...) only surface on flush.
    // Report them instead of exiting 0 with truncated output.
    if ((fflush(stdout) != 0 || ferror(stdout)) && ret != FISKTA_EXIT_IO) {
        fprintf(stderr, "fiskta: write error on stdout\n");
        ret = FISKTA_EXIT_IO;
    }

    /**************
     * CLEANUP    *
     **************/
    free(arena);

    return ret;
}
