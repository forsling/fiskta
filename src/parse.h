#pragma once
#include "fiskta_types.h"

// Parse planning: determine memory requirements before allocation
typedef struct ParsePlan {
    i32 clause_count;
    i32 total_ops;
    i32 sum_take_ops;
    i32 sum_label_ops;
    i32 needle_count;
    size_t needle_bytes;
    i32 sum_findr_ops;
    i32 re_ins_estimate;
    i32 re_classes_estimate;
    i32 re_ins_estimate_max;
    i32 re_ins_actual;
    i32 re_classes_actual;
    size_t re_seen_bytes_max;
    i32 sum_inline_lits;
} ParsePlan;

// Two-phase parsing: preflight to measure, build to construct
enum FisktaErr parse_preflight(i32 token_count, const FisktaString* tokens, const char* in_path, ParsePlan* plan, const char** in_path_out);
enum FisktaErr parse_build(i32 token_count, const FisktaString* tokens, const char* in_path, FisktaProgram* prg, const char** in_path_out,
    FisktaClause* clauses_buf, size_t clauses_cap,
    FisktaOp* ops_buf, size_t ops_cap,
    char* str_pool, size_t str_pool_cap,
    i32* offset_pool, size_t offset_pool_cap);
