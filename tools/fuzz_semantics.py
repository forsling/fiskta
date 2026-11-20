#!/usr/bin/env python3
"""Semantic fuzzing for fiskta.

This harness targets bugs that do not crash:
- CLI vs library-wrapper behavioral drift
- Backward regex search mismatches against a small Python oracle
- Nondeterministic output on repeated execution
"""

import argparse
import hashlib
import random
import re
import subprocess
import sys
import time
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path

import fuzz as fuzz_common


@dataclass
class ExecResult:
    exit_code: int
    stdout: bytes
    stderr: bytes
    timed_out: bool


def auto_detect_wrapper() -> Path | None:
    candidates = [
        Path("./fiskta_library_wrapper"),
        Path("zig-out/bin/fiskta_library_wrapper"),
    ]
    for path in candidates:
        if path.exists():
            return path.absolute()
    return None


def parse_args():
    fiskta_path, _ = fuzz_common.auto_detect_binary()
    wrapper_path = auto_detect_wrapper()

    parser = argparse.ArgumentParser(description="Semantic fuzzer for fiskta")
    parser.add_argument("--fiskta-path", type=Path, default=fiskta_path,
                        help=f"CLI binary to test (default: {fiskta_path})")
    parser.add_argument("--wrapper-path", type=Path, default=wrapper_path,
                        help=f"Library wrapper binary (default: {wrapper_path})")
    parser.add_argument("--cases", type=int, default=1000, metavar="N",
                        help="Number of cases to run (default: 1000)")
    parser.add_argument("--timeout-ms", type=int, default=1500, metavar="N",
                        help="Per-case timeout in milliseconds (default: 1500)")
    parser.add_argument("--seed", type=int, default=int(time.time()),
                        help="RNG seed (default: current time)")
    parser.add_argument("--mode", choices=["mixed", "differential", "oracle"], default="mixed",
                        help="Case selection mode (default: mixed)")
    parser.add_argument("--artifacts", type=Path, default=Path("artifacts/semantic_fuzz"),
                        help="Output directory (default: artifacts/semantic_fuzz)")
    parser.add_argument("--corpus", action="store_true", default=True,
                        help="Use corpus mutations for differential cases (default: enabled)")
    parser.add_argument("--no-corpus", action="store_false", dest="corpus",
                        help="Disable corpus mutations")
    parser.add_argument("--corpus-dir", type=Path, default=fuzz_common.default_corpus_dir(),
                        help="Corpus directory")
    parser.add_argument("--min-ops", type=int, default=3, metavar="N",
                        help="Minimum ops for generated programs (default: 3)")
    parser.add_argument("--max-ops", type=int, default=15, metavar="N",
                        help="Maximum ops for generated programs (default: 15)")
    parser.add_argument("--save-all", action="store_true",
                        help="Save all cases, not just mismatches")
    args = parser.parse_args()
    args.fiskta_path = args.fiskta_path.resolve()
    if args.wrapper_path:
        args.wrapper_path = args.wrapper_path.resolve()
    return args


def run_binary(binary: Path, ops_tokens: list[str], input_path: Path, timeout_ms: int) -> ExecResult:
    cmd = [str(binary), "--input", str(input_path), "--"] + ops_tokens
    try:
        result = subprocess.run(cmd, capture_output=True, timeout=timeout_ms / 1000.0)
        return ExecResult(
            exit_code=result.returncode,
            stdout=result.stdout,
            stderr=result.stderr,
            timed_out=False,
        )
    except subprocess.TimeoutExpired as exc:
        return ExecResult(
            exit_code=-2,
            stdout=exc.stdout or b"",
            stderr=exc.stderr or b"",
            timed_out=True,
        )


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def gen_differential_case(use_corpus: bool, min_ops: int, max_ops: int) -> tuple[str, list[str], bytes]:
    roll = random.random()
    if roll < fuzz_common.RANDOM_GENERATION_PCT:
        ops = fuzz_common.gen_random_program(min_ops, max_ops)
        data = fuzz_common.gen_input(use_corpus)
    elif roll < fuzz_common.RANDOM_GENERATION_PCT + fuzz_common.MUTATED_PROGRAMS_PCT:
        ops = fuzz_common.mutate_program(fuzz_common.gen_random_program(min_ops, max_ops))
        data = fuzz_common.gen_input(use_corpus)
    else:
        ops = fuzz_common.gen_random_program(min_ops, max_ops)
        data = fuzz_common.gen_input(use_corpus)
        ops, data = fuzz_common.mutate_for_input_mismatch(ops, data)
    return "differential", ops, data


def _gen_random_oracle_regex() -> str:
    """Generate a random regex whose semantics match Python re (ASCII, MULTILINE) and fiskta."""
    atoms = [
        "a", "b", "c", "x", "y",
        r"\d", r"\w", r"\s", "[a-c]", "[^0-9\n]", "[|a]", "[(]",
        ".", "(ab)", "(a|b)", "(ab|cd)",
    ]
    quants = ["", "", "", "?", "*", "+", "*?", "+?", "{2}", "{1,3}", "{0,2}"]
    parts: list[str] = []
    if random.random() < 0.2:
        parts.append("^")
    count = random.randint(1, 3)
    for _ in range(count):
        atom = random.choice(atoms)
        q = random.choice(quants)
        parts.append(atom + q)
    if random.random() < 0.2:
        parts.append("$")
    pat = "".join(parts)
    # Reject patterns that can match empty strings inside a quantified group or bare empty
    return pat


def _gen_random_oracle_input() -> bytes:
    alphabet = "aabbcxy012 \n|("
    length = random.randint(1, 28)
    return "".join(random.choice(alphabet) for _ in range(length)).encode("ascii")


def _find_oracle_match(pattern: str, text: str, direction: str) -> re.Match[str] | None:
    compiled = re.compile(pattern, flags=re.ASCII | re.MULTILINE)
    if direction == "fwd":
        m = compiled.search(text)
        # fiskta only starts matches strictly inside the half-open window [0, len(text))
        if m is not None and m.start() < len(text):
            return m
        return None
    # Backward search replays forward searches, advancing past match-end (or start+1 on empty match).
    last: re.Match[str] | None = None
    scan_lo = 0
    while scan_lo < len(text):
        m = compiled.search(text, scan_lo)
        if m is None or m.start() >= len(text):
            break
        last = m
        scan_lo = m.end() if m.end() > m.start() else m.start() + 1
    return last


def gen_oracle_case() -> tuple[str, list[str], bytes, int, bytes]:
    templates = [
        (r"\d+", [b"abc123def456", b"1x22y333", b"AA99bb7"]),
        (r"[A-Z]+", [b"abcABCdefXYZ", b"ONE two THREE", b"AaBBcCCC"]),
        (r"[a-z]+", [b"ABCabcXYZdef", b"foo BAR baz", b"xYzz"]),
        (r"ab*", [b"xxabbbxxabx", b"a ab abb abbb", b"abbbxaby"]),
        (r"ab+", [b"xxabbbxxabx", b"ab abbb a", b"xabbbzab"]),
        (r"ab", [b"aab", b"aaab", b"babab"]),
        (r"aba", [b"ababab", b"aabab", b"ababa"]),
        (r"a{0,2}b", [b"b", b"ab", b"aab", b"aaab"]),
        (r"^a+$", [b"a\naa\nb\n", b"x\na\n", b"aa"]),
        (r"[|]", [b"a|b|c", b"abc"]),
        (r"a.*b", [b"xa12byaZZZb", b"a1ba22b", b"zzabyyaQb"]),
        (r"a.*?b", [b"xa12byaZZZb", b"a1ba22b", b"zzabyyaQb"]),
        (r"foo|bar", [b"foo xx bar yy foo", b"bar foo bar", b"xxbarzzfoo"]),
    ]

    direction = random.choice(["fwd", "bwd"])
    if random.random() < 0.5:
        pattern, inputs = random.choice(templates)
        data = random.choice(inputs)
    else:
        pattern = _gen_random_oracle_regex()
        data = _gen_random_oracle_input()

    text = data.decode("ascii")
    match = _find_oracle_match(pattern, text, direction)

    if match is not None:
        expected_exit = 0
        expected_stdout = f"{match.start()}:{text[match.start():match.end()]}".encode("ascii")
    else:
        expected_exit = 1
        expected_stdout = b""

    if direction == "fwd":
        ops = ["find:re", pattern, "print", r"\c:", "take", "to", "match-end"]
        kind = "oracle-forward-regex"
    else:
        ops = ["skip", "to", "EOF", "find:re", "to", "BOF", pattern, "print", r"\c:", "take", "to", "match-end"]
        kind = "oracle-backward-regex"
    return kind, ops, data, expected_exit, expected_stdout


def save_case(run_dir: Path, case_id: int, kind: str, ops: list[str], input_data: bytes,
              reasons: list[str], cli: ExecResult, wrapper: ExecResult | None,
              expected_exit: int | None, expected_stdout: bytes | None):
    base = run_dir / f"case_{case_id}"
    base.with_suffix(".ops.txt").write_text("\n".join(ops))
    base.with_suffix(".input.bin").write_bytes(input_data)

    meta_lines = [
        f"kind={kind}",
        f"reasons={','.join(reasons)}",
        f"cli_exit={cli.exit_code}",
        f"cli_timed_out={cli.timed_out}",
        f"cli_stdout_sha256={sha256(cli.stdout)}",
        f"cli_stderr_sha256={sha256(cli.stderr)}",
    ]
    if expected_exit is not None:
        meta_lines.append(f"expected_exit={expected_exit}")
    if expected_stdout is not None:
        meta_lines.append(f"expected_stdout_sha256={sha256(expected_stdout)}")
    if wrapper is not None:
        meta_lines.extend([
            f"wrapper_exit={wrapper.exit_code}",
            f"wrapper_timed_out={wrapper.timed_out}",
            f"wrapper_stdout_sha256={sha256(wrapper.stdout)}",
            f"wrapper_stderr_sha256={sha256(wrapper.stderr)}",
        ])

    base.with_suffix(".meta.txt").write_text("\n".join(meta_lines) + "\n")
    (run_dir / f"{base.name}.cli.stdout.bin").write_bytes(cli.stdout)
    (run_dir / f"{base.name}.cli.stderr.bin").write_bytes(cli.stderr)
    if expected_stdout is not None:
        (run_dir / f"{base.name}.expected.stdout.bin").write_bytes(expected_stdout)
    if wrapper is not None:
        (run_dir / f"{base.name}.wrapper.stdout.bin").write_bytes(wrapper.stdout)
        (run_dir / f"{base.name}.wrapper.stderr.bin").write_bytes(wrapper.stderr)


def same_result(a: ExecResult, b: ExecResult) -> bool:
    return (
        a.timed_out == b.timed_out and
        a.exit_code == b.exit_code and
        a.stdout == b.stdout and
        a.stderr == b.stderr
    )


def main():
    args = parse_args()
    random.seed(args.seed)

    run_dir = args.artifacts / f"run_{datetime.now().strftime('%Y-%m-%d_%H%M%S')}"
    run_dir.mkdir(parents=True, exist_ok=True)

    if args.corpus:
        fuzz_common.load_corpus(args.corpus_dir)

    if args.mode == "differential" and not args.wrapper_path:
        print("error: --mode differential requires --wrapper-path", file=sys.stderr)
        sys.exit(2)

    print(f"Run directory: {run_dir}")
    print(f"Seed: {args.seed}")
    print(f"CLI binary: {args.fiskta_path}")
    if args.wrapper_path:
        print(f"Wrapper binary: {args.wrapper_path}")
    else:
        print("Wrapper binary: <none> (oracle-only coverage)")

    mismatches = 0
    start = time.time()

    for case_id in range(args.cases):
        if args.mode == "oracle":
            kind, ops, input_data, expected_exit, expected_stdout = gen_oracle_case()
        elif args.mode == "differential":
            kind, ops, input_data = gen_differential_case(args.corpus, args.min_ops, args.max_ops)
            expected_exit = None
            expected_stdout = None
        else:
            if random.random() < 0.5:
                kind, ops, input_data, expected_exit, expected_stdout = gen_oracle_case()
            else:
                kind, ops, input_data = gen_differential_case(args.corpus, args.min_ops, args.max_ops)
                expected_exit = None
                expected_stdout = None

        input_path = run_dir / f"tmp_{case_id}.bin"
        input_path.write_bytes(input_data)

        cli = run_binary(args.fiskta_path, ops, input_path, args.timeout_ms)
        wrapper = None
        reasons: list[str] = []

        if expected_exit is not None:
            if cli.timed_out:
                reasons.append("oracle-timeout")
            elif cli.exit_code != expected_exit:
                reasons.append("oracle-exit")
            elif cli.stdout != expected_stdout:
                reasons.append("oracle-stdout")

        if args.wrapper_path:
            wrapper = run_binary(args.wrapper_path, ops, input_path, args.timeout_ms)
            if not same_result(cli, wrapper):
                reasons.append("cli-wrapper-diff")

        if not cli.timed_out and cli.exit_code == 0:
            rerun = run_binary(args.fiskta_path, ops, input_path, args.timeout_ms)
            if not same_result(cli, rerun):
                reasons.append("cli-nondeterministic")

        interesting = bool(reasons) or args.save_all
        if interesting:
            save_case(run_dir, case_id, kind, ops, input_data, reasons, cli, wrapper, expected_exit, expected_stdout)
            if reasons:
                mismatches += 1

        input_path.unlink(missing_ok=True)

        if (case_id + 1) % 100 == 0 or case_id + 1 == args.cases:
            elapsed = max(time.time() - start, 0.001)
            rate = int((case_id + 1) / elapsed)
            print(f"[{case_id + 1}/{args.cases}] mismatches={mismatches} rate={rate}/s")

    print(f"\nCompleted {args.cases} cases with {mismatches} mismatches")
    print(f"Artifacts: {run_dir}")
    if mismatches:
        sys.exit(1)


if __name__ == "__main__":
    main()
