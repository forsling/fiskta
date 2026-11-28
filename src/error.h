// error.h - Internal error reporting (not part of public API)
#pragma once

#include "fiskta_types.h"

#if defined(__GNUC__) || defined(__clang__)
#define FISKTA_PRINTF_FMT(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define FISKTA_PRINTF_FMT(fmt_idx, arg_idx)
#endif

// Internal error reporting hook used by parser, engine, and regex subsystems.
// NOT part of the public API -- do not include this header in fiskta.h.
void error_set(enum FisktaErr err, i32 position, const char* fmt, ...) FISKTA_PRINTF_FMT(3, 4);
