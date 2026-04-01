#!/usr/bin/env python3
"""API-contract fuzzing for fiskta.

Targets mismatches between:
- fiskta_program_requirements()
- fiskta_build_program()

The key invariant:
If requirements succeeds and reports arena_bytes, building with exactly that
arena should also succeed for the same token stream and build options.
"""

import argparse
import random
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

import fuzz as fuzz_common


def auto_detect_runner() -> Path | None:
    candidates = [
        Path("./fiskta_api_contract_runner"),
        Path("zig-out/bin/fiskta_api_contract_runner"),
    ]
    for path in candidates:
        if path.exists():
            return path.absolute()
    return None


def parse_args():
    runner_path = auto_detect_runner()

    parser = argparse.ArgumentParser(description="API-contract fuzzer for fiskta")
    parser.add_argument("--runner-path", type=Path, default=runner_path,
                        help=f"API contract runner binary (default: {runner_path})")
    parser.add_argument("--cases", type=int, default=1000, metavar="N",
                        help="Number of cases to run (default: 1000)")
    parser.add_argument("--timeout-ms", type=int, default=1500, metavar="N",
                        help="Per-case timeout in milliseconds (default: 1500)")
    parser.add_argument("--seed", type=int, default=int(time.time()),
                        help="RNG seed (default: current time)")
    parser.add_argument("--artifacts", type=Path, default=Path("artifacts/api_contract_fuzz"),
                        help="Output directory (default: artifacts/api_contract_fuzz)")
    parser.add_argument("--min-ops", type=int, default=1, metavar="N",
                        help="Minimum ops for generated programs (default: 1)")
    parser.add_argument("--max-ops", type=int, default=12, metavar="N",
                        help="Maximum ops for generated programs (default: 12)")
    parser.add_argument("--save-all", action="store_true",
                        help="Save all cases, not just violations")
    args = parser.parse_args()
    if args.runner_path:
        args.runner_path = args.runner_path.resolve()
    return args


def has_regex_ops(tokens: list[str]) -> bool:
    return any(tok in ["find:re", "until:re"] for tok in tokens)


def gen_nonregex_program(min_ops: int, max_ops: int) -> list[str]:
    for _ in range(20):
        ops = fuzz_common.gen_random_program(min_ops, max_ops)
        if not has_regex_ops(ops):
            return ops
    return ["take", "+1b"]


def gen_cursor_heavy_program() -> list[str]:
    marks = random.randint(18, 48)
    if random.random() < 0.5:
        return ["print", "\\c" * marks]
    return ["skip", "3b", "THEN", "print", "pos=" + ("\\c" * marks)]


def choose_budget() -> int:
    return random.choice([0, 1, 2, 4, 8, 16, 31, 32, 63, 64, 128, 256, 512, 2048, 8192])


def gen_case(min_ops: int, max_ops: int) -> tuple[str, list[str], int]:
    roll = random.random()
    if roll < 0.4:
        ops = fuzz_common.gen_random_program(min_ops, max_ops)
        budget = choose_budget()
        return "random", ops, budget
    if roll < 0.75:
        ops = gen_nonregex_program(min_ops, max_ops)
        budget = random.choice([1, 2, 4, 8, 16, 32, 64])
        return "nonregex-tiny-budget", ops, budget
    ops = gen_cursor_heavy_program()
    budget = choose_budget()
    return "cursor-heavy", ops, budget


def run_runner(runner: Path, tokens: list[str], regex_budget_bytes: int, timeout_ms: int) -> tuple[int, bool, str]:
    cmd = [
        str(runner),
        "--regex-budget-bytes", str(regex_budget_bytes),
        "--",
    ] + tokens

    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout_ms / 1000.0)
        return result.returncode, False, result.stdout + result.stderr
    except subprocess.TimeoutExpired as exc:
        text = (exc.stdout or "") + (exc.stderr or "")
        return -2, True, text


def parse_keyvals(text: str) -> dict[str, str]:
    parsed: dict[str, str] = {}
    for line in text.splitlines():
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        parsed[key.strip()] = value.strip()
    return parsed


def save_case(run_dir: Path, case_id: int, kind: str, ops: list[str], budget: int,
              timed_out: bool, output_text: str, reason: str):
    base = run_dir / f"case_{case_id}"
    base.with_suffix(".ops.txt").write_text("\n".join(ops))
    base.with_suffix(".meta.txt").write_text(
        f"kind={kind}\nregex_budget_bytes={budget}\ntimed_out={timed_out}\nreason={reason}\n"
    )
    (run_dir / f"{base.name}.runner.txt").write_text(output_text)


def main():
    args = parse_args()
    if not args.runner_path:
        print("error: no API contract runner found; build fiskta_api_contract_runner first", file=sys.stderr)
        sys.exit(2)

    random.seed(args.seed)
    run_dir = args.artifacts / f"run_{datetime.now().strftime('%Y-%m-%d_%H%M%S')}"
    run_dir.mkdir(parents=True, exist_ok=True)

    print(f"Run directory: {run_dir}")
    print(f"Seed: {args.seed}")
    print(f"Runner: {args.runner_path}")

    violations = 0
    start = time.time()

    for case_id in range(args.cases):
        kind, ops, budget = gen_case(args.min_ops, args.max_ops)
        exit_code, timed_out, text = run_runner(args.runner_path, ops, budget, args.timeout_ms)
        parsed = parse_keyvals(text)

        reason = ""
        interesting = False

        if timed_out:
            reason = "timeout"
            interesting = True
        elif exit_code != 0:
            reason = f"runner-exit-{exit_code}"
            interesting = True
        elif parsed.get("contract_violation") == "1":
            reason = "requirements-build-mismatch"
            interesting = True
        elif args.save_all:
            reason = "saved"
            interesting = True

        if interesting:
            save_case(run_dir, case_id, kind, ops, budget, timed_out, text, reason)
            if reason == "requirements-build-mismatch":
                violations += 1

        if (case_id + 1) % 100 == 0 or case_id + 1 == args.cases:
            elapsed = max(time.time() - start, 0.001)
            rate = int((case_id + 1) / elapsed)
            print(f"[{case_id + 1}/{args.cases}] violations={violations} rate={rate}/s")

    print(f"\nCompleted {args.cases} cases with {violations} requirement/build violations")
    print(f"Artifacts: {run_dir}")


if __name__ == "__main__":
    main()
