#!/usr/bin/env python3
"""Run stack_sampler around an executable without changing its stack settings and save verifiable evidence.

    python -B scripts/measure_stack.py --sampler build/windows-debug/stack_sampler.exe \
        --sampler-log logs/stack_sampler.raw.log --out-json logs/progress_stack.json \
        -- build/windows-debug/progress_sink_test.exe --gtest_filter=...

Checks sampler exit code, parses the STACK_SAMPLE line, independently reads PE SizeOfStackReserve/Commit
from the child exe and cross-checks them with the sampler's report, and requires child_exit_code == 0.
The recorded sampled_peak_stack_bytes is a high-frequency observation lower bound, stated as such.
"""
from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]


def pe_stack_sizes(exe_path: str | Path) -> tuple[int, int]:
    data = Path(exe_path).read_bytes()
    if len(data) < 64 or data[:2] != b"MZ":
        raise ValueError(f"{exe_path}: not an MZ executable")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 + 88 > len(data) or data[pe_off:pe_off + 4] != b"PE\0\0":
        raise ValueError(f"{exe_path}: truncated PE headers")
    magic = struct.unpack_from("<H", data, pe_off + 24)[0]
    if magic != 0x20B:
        raise ValueError(f"{exe_path}: expected PE32+ optional header, got magic {magic:#x}")
    opt = pe_off + 24
    reserve = struct.unpack_from("<Q", data, opt + 72)[0]
    commit = struct.unpack_from("<Q", data, opt + 80)[0]
    return reserve, commit


def evaluate_measurement(
    parsed: dict, py_reserve: int, py_commit: int, child_text: str
) -> tuple[bool, bool, list[str]]:
    """Pure validation of one sampling result; rejects PE mismatch, nonzero exit and vacuous samples."""
    reasons: list[str] = []
    pe_match = py_reserve == parsed.get("size_of_stack_reserve") and py_commit == parsed.get("size_of_stack_commit")
    if not pe_match:
        reasons.append("PE SizeOfStackReserve/SizeOfStackCommit cross-check mismatch")
    if parsed.get("child_exit_code") != 0:
        reasons.append(f"child_exit_code={parsed.get('child_exit_code')} != 0")
    if not isinstance(parsed.get("thread_samples"), int) or parsed["thread_samples"] <= 0:
        reasons.append("thread_samples == 0 (no stack samples captured)")
    if not isinstance(parsed.get("max_threads_sampled"), int) or parsed["max_threads_sampled"] <= 0:
        reasons.append("max_threads_sampled == 0")
    if "did not match any test" in child_text or "[==========] Running 0 tests" in child_text:
        reasons.append("child ran 0 tests (GTest filter matched nothing or empty suite)")
    return (not reasons, pe_match, reasons)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Measure default-stack sampled peak of a Windows executable.")
    parser.add_argument("--sampler", required=True)
    parser.add_argument("--sampler-log", required=True)
    parser.add_argument("--out-json", required=True)
    parser.add_argument("--interval-ms", type=int, default=1)
    parser.add_argument("--timeout-sec", type=int, default=900)
    parser.add_argument("child", nargs=argparse.REMAINDER, help="-- <child-exe> [args...]")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    child = list(args.child)
    if child and child[0] == "--":
        child = child[1:]
    if not child:
        print("measure_stack: missing child executable after --", file=sys.stderr)
        return 2

    sampler_log = Path(args.sampler_log)
    out_json = Path(args.out_json)
    child_log = out_json.with_suffix(".child.log")
    sampler_log.parent.mkdir(parents=True, exist_ok=True)
    out_json.parent.mkdir(parents=True, exist_ok=True)

    child_cwd = Path(child[0]).resolve().parent
    proc = subprocess.run(
        [str(Path(args.sampler).resolve()), str(args.interval_ms), str(child_log.resolve()), "--", *child],
        cwd=str(child_cwd), capture_output=True, timeout=args.timeout_sec)
    sampler_log.write_bytes(proc.stdout + proc.stderr)

    parsed = None
    for line in proc.stdout.decode("utf-8", errors="replace").splitlines():
        if line.startswith("STACK_SAMPLE "):
            parsed = json.loads(line[len("STACK_SAMPLE "):])
    if parsed is None or proc.returncode != 0:
        out_json.write_bytes((json.dumps({"ok": False, "sampler_exit_code": proc.returncode,
                                          "parsed": parsed}, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
        print(f"measure_stack: sampler failed (exit {proc.returncode})", file=sys.stderr)
        return 1

    py_reserve, py_commit = pe_stack_sizes(child[0])
    child_log_bytes = child_log.read_bytes() if child_log.is_file() else b""
    child_text = child_log_bytes.decode("utf-8", errors="replace")
    ok, pe_match, reasons = evaluate_measurement(parsed, py_reserve, py_commit, child_text)
    report = {
        "ok": ok, "child_argv": child, "sampler_exit_code": proc.returncode,
        "child_cwd": str(child_cwd),
        "pe_sizes_crosscheck_match": pe_match, "rejection_reasons": reasons,
        "independent_pe_reserve": py_reserve, "independent_pe_commit": py_commit,
        "child_log_path": str(child_log.resolve()), "child_log_bytes": len(child_log_bytes),
        "child_log_tail": child_text.splitlines()[-25:],
        **parsed,
    }
    out_json.write_bytes((json.dumps(report, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
    print(f"measure_stack: ok={ok} child_exit={parsed['child_exit_code']} "
          f"reserve={py_reserve} peak_sampled={parsed['sampled_peak_stack_bytes']} "
          f"max_threads={parsed['max_threads_sampled']} out={out_json}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
