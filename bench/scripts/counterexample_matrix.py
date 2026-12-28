#!/usr/bin/env python3
"""Deterministic single-condition counterexample matrix for T8.2 tool verification (synthetic data only).

Every case starts from a valid synthetic baseline and changes ONE stated condition. Expected and actual
exit codes are recorded verbatim, together with stderr evidence and post-state checks (e.g. input files
untouched when an overwrite is refused, legal wrong answers retained in denominators). The matrix only
exercises tools with synthetic inputs; it never samples a real benchmark or opens a blind dataset.

Usage:
  python -B bench/scripts/counterexample_matrix.py --work-dir <native-dir> \
      --out-json bench/reports/t82_counterexample_matrix.json \
      --out-md bench/reports/t82_counterexample_matrix.md

Exit codes: 0 every case's actual exit code and post-check matched; 1 one or more mismatched; 2 bad args.
"""
from __future__ import annotations

import argparse
import contextlib
import copy
import io
import json
import os
import platform
import random
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Callable

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402
import run_eval_batch as reb  # noqa: E402
import score_benchmark as sb  # noqa: E402
import trace_factory as tf  # noqa: E402
from verify_eval_output import MIRRORED  # noqa: E402

TARGET_POINTS = ["aa", "ca", "ea", "ga", "ia", "ka", "ma", "oa"]
GROUPS = ("basic_life_kill", "ko_seki", "sente_score", "advanced")


def write_json(path: Path, obj: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes((json.dumps(obj, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))


def write_jsonl(path: Path, rows: list[dict[str, Any]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"".join(bc.dump_json_line(r) for r in rows))


def read_json(path: Path) -> Any:
    return json.loads(path.read_bytes().decode("utf-8"))


def read_jsonl(path: Path) -> list[dict[str, Any]]:
    return [json.loads(line) for line in path.read_bytes().decode("utf-8").splitlines() if line.strip()]


def make_manifest(os_name: str = "windows", pre_blind: bool = True) -> dict[str, Any]:
    m = tf.sample_manifest(pre_blind)
    m["platform"]["os"] = os_name
    exe = "katago.exe" if os_name == "windows" else "katago"
    m["engine"]["executable_file"] = exe
    m["platform"]["vcpkg_triplet"] = {"windows": "x64-windows", "linux": "x64-linux", "macos": "arm64-osx"}[os_name]
    m["platform"]["runtime_dlls"][0]["name"] = exe
    m["manifest_sha256"] = bc.manifest_self_hash(m)
    return m


def summary_from_trace(t: dict[str, Any]) -> dict[str, Any]:
    out = {k: copy.deepcopy(t[k]) for k in MIRRORED}
    out["best_moves"] = [c["move"] for c in t["best_moves"]]
    return out


def key_responses_sequence(view: bc.ProblemView, first_move: str, count: int) -> list[list[str]]:
    seen = set(bc.replay_history(view))
    pos = bc.replay_move(view.position, seen, view.position.to_play, first_move)
    out: list[list[str]] = []
    for _ in range(count):
        color = pos.to_play
        mv = None
        for r in range(19):
            for c in range(19):
                if (r, c) in (pos.black | pos.white):
                    continue
                cand = bc.coord_to_sgf(r, c)
                try:
                    bc.replay_move(pos, set(seen), color, cand)
                    mv = cand
                    break
                except bc.DataError:
                    continue
            if mv is not None:
                break
        if mv is None:
            mv = "pass"
        pos = bc.replay_move(pos, seen, color, mv)
        out.append([color, mv])
    return out


def build_trace(rec: dict[str, Any], manifest: dict[str, Any], *, first_move: str = "pp",
                status: str = "kDead", evidence: str = "kEngineEstimated", stop_reason: str = "kSearchConverged",
                entered: bool = True, is_sente: bool = True, best_status: str | None = None,
                best_evidence: str | None = None, solution_sgf: str | None = None,
                queries: list[dict[str, Any]] | None = None, unresolved: list[dict[str, Any]] | None = None,
                unchecked: list[dict[str, Any]] | None = None, goal_proving: bool = False,
                extra_unchecked: list[dict[str, Any]] | None = None) -> tuple[dict[str, Any], dict[str, Any]]:
    view = bc.problem_view(rec)
    best = []
    if entered and status != "kUnknown":
        best = [tf.candidate(first_move, status, evidence, satisfies_target=(status == "kDead"),
                             source="benson_original_board" if evidence == "kRuleProven" else "strict+lenient",
                             is_sente_solver=is_sente, roi_strict=1.0, roi_lenient=1.0, roi_lead=1.0)]
    if unresolved is None:
        unresolved = []
    if unchecked is None:
        used = {c["move"] for c in best + unresolved}
        u = bc.legal_root_moves(view) if entered else set()
        unchecked = [{"move": m, "reason": "not_dispatched", "detail": None}
                     for m in sorted(u - used, key=bc._move_sort_key)]
    if extra_unchecked:
        unchecked = unchecked + extra_unchecked
    if queries is None:
        prefix = [list(m) for m in rec.get("pre_moves", [])]
        queries = ([tf.query(f"{rec['problem_id']}_s", "root_probe", "strict", history_path=prefix),
                    tf.query(f"{rec['problem_id']}_l", "root_probe", "lenient", history_path=prefix)]
                   if entered else [])
    if solution_sgf is None:
        if best:
            sgf_mv = "" if first_move == "pass" else first_move
            solution_sgf = rec["sgf"][:-1] + f";{view.position.to_play}[{sgf_mv}])"
        else:
            solution_sgf = rec["sgf"]
    origin = rec["history_origin"]
    assumption = {"kSetupPosition": "kFreshSetup", "kGameHistory": "kVerifiedHistory",
                  "kKoOnlyWithoutHistory": "kIncompleteKoOnly"}[origin]
    t = tf.make_trajectory_record(
        rec, resolved_polarity="kKill", stop_reason=stop_reason, history_assumption=assumption,
        best=best, unresolved=unresolved, unchecked=unchecked, queries=queries,
        target_zone=rec.get("target_zone", ["aa"]), target_chains=rec.get("target_zone", ["aa"]),
        status_goal_achieved=goal_proving, framing_error="kRoiTooLarge" if stop_reason == "kFramingUnsupported" else None,
        entered_move_selection=entered, manifest_sha256=manifest["manifest_sha256"], solution_sgf=solution_sgf)
    if best_status is not None:
        t["best_status"] = best_status
    if best_evidence is not None:
        t["evidence_level"] = best_evidence
    if not entered and stop_reason == "kRuleTerminated":
        t["best_status"] = best_status or "kDead"
        t["evidence_level"] = best_evidence or "kRuleProven"
    return summary_from_trace(t), t


class SmallCase:
    """A complete bound 4-problem synthetic dataset whose root U is {dd, pp, pass} on every board."""

    def __init__(self, case_dir: Path, dataset: str = "tune_200", n: int = 4) -> None:
        self.dir = case_dir
        self.dir.mkdir(parents=True, exist_ok=True)
        self.manifest_obj = make_manifest("windows", True)
        self.manifest = case_dir / "manifest.json"
        write_json(self.manifest, self.manifest_obj)
        self.input = case_dir / f"{dataset}.jsonl"
        self.catalog = case_dir / "catalog.json"
        self.summary = case_dir / "summary.jsonl"
        self.traces = case_dir / "traces.jsonl"
        self.sums = case_dir / "SHA256SUMS"
        self.metrics = case_dir / "metrics.json"
        self.report_dir = case_dir / "reports"

        self.records: list[dict[str, Any]] = []
        self.entries: list[dict[str, Any]] = []
        for i in range(n):
            tc = TARGET_POINTS[i]
            group = GROUPS[i % 4]
            rec = {"problem_id": f"p{i}", "sgf": sb.SMALL_U_SGF, "history_origin": "kSetupPosition",
                   "target_coord": tc, "target_zone": [tc],
                   "budget": {"total_query_budget": 64 if group == "advanced" else 32}}
            entry = {"problem_id": f"p{i}", "group": group, "rank": "3d", "source": {"name": "t82-synthetic"},
                     "classification_reason": "synthetic baseline", "history_origin_review": "synthetic setup",
                     "accepted_first_moves": [{"move": "pp", "defender_status": "kDead", "sente": True, "score_order": 1}]}
            self.records.append(rec)
            self.entries.append(entry)
        self.catalog_obj = {"schema_version": 1, "dataset": dataset, "dataset_version": "t82-syn-v1",
                            "usage_scope": "synthetic tool tests only", "input_file": self.input.name,
                            "problems": self.entries}
        self.summaries: list[dict[str, Any]] = []
        self.trace_list: list[dict[str, Any]] = []
        for rec, entry in zip(self.records, self.entries):
            s, t = build_trace(rec, self.manifest_obj)
            self.summaries.append(s)
            self.trace_list.append(t)
        self.flush_all()

    def flush_all(self) -> None:
        write_jsonl(self.input, self.records)
        write_json(self.catalog, self.catalog_obj)
        write_jsonl(self.summary, self.summaries)
        write_jsonl(self.traces, self.trace_list)
        self.refresh_hashes()

    def refresh_hashes(self) -> None:
        self.sums.write_bytes((f"{bc.sha256_file(self.input)}  {self.input.name}\n"
                               f"{bc.sha256_file(self.catalog)}  {self.catalog.name}\n").encode("utf-8"))
        write_json(self.metrics, self.build_metrics())

    def build_metrics(self) -> dict[str, Any]:
        base = sb._parse_utc("2026-02-01T00:00:00.000Z")
        import datetime as dt
        rows = []
        cursor = 0
        for i, rec in enumerate(self.records, 1):
            wall = 100
            sub = base + dt.timedelta(milliseconds=cursor)
            comp = sub + dt.timedelta(milliseconds=wall)
            cursor += wall + 5
            rows.append({"problem_id": rec["problem_id"], "line_no": i, "wall_ms": wall,
                         "submit_utc": sb._fmt_utc(sub), "complete_utc": sb._fmt_utc(comp)})
        return {
            "schema_version": 1, "tool": "run_eval_batch.py", "os": "windows",
            "started_utc": "2026-02-01T00:00:00.000Z", "finished_utc": "2026-02-01T00:00:10.000Z",
            "eval_bin": {"path": "tsumego-eval", "sha256": "1" * 64},
            "manifest": {"path": str(self.manifest), "manifest_sha256": self.manifest_obj["manifest_sha256"],
                         "file_sha256": bc.sha256_file(self.manifest), "backend": self.manifest_obj["engine"]["backend"],
                         "engine_version": self.manifest_obj["engine"]["version"],
                         "model_sha256": self.manifest_obj["model"]["sha256"]},
            "dataset": {"input_path": str(self.input), "input_sha256": bc.sha256_file(self.input),
                        "catalog_path": str(self.catalog), "catalog_sha256": bc.sha256_file(self.catalog),
                        "dataset_version": self.catalog_obj["dataset_version"], "sha256sums_path": str(self.sums),
                        "sha256sums_ok": True},
            "submit_mode": "sequential", "jobs": 1, "problems": rows, "exit_code": 0,
            "process_returncode": 0, "stdout_lines": len(self.records),
        }

    def score_argv(self, flags: tuple[str, ...] = ()) -> list[str]:
        return ["--os", "windows", "--manifest", str(self.manifest), "--summary", str(self.summary),
                "--traces", str(self.traces), "--metrics", str(self.metrics), "--input", str(self.input),
                "--sha256sums", str(self.sums), "--catalog", str(self.catalog), *flags]


def run_py_script(script: str, argv: list[str], env: dict[str, str] | None = None, timeout: float = 60.0) -> tuple[int, str]:
    proc = subprocess.run([sys.executable, "-B", str(SCRIPT_DIR / script), *argv],
                          capture_output=True, timeout=timeout,
                          env=env)
    text = (proc.stdout + proc.stderr).decode("utf-8", errors="replace")
    return proc.returncode, text


def summary_tail(text: str, limit: int = 700) -> str:
    lines = [ln for ln in text.splitlines() if ln.strip()]
    tail = lines[-6:] if lines else []
    joined = " | ".join(tail)
    return joined[:limit]


FAKE_CLI = r'''import json, os, sys, time
args = sys.argv[1:]
def arg(name):
    return args[args.index(name) + 1]
mode = os.environ.get("FAKE_MODE", "ok")
traces = arg("--out-traces") if "--out-traces" in args else None
out = sys.stdout.buffer

def summary(pid, valid=True):
    s = {"problem_id": pid, "best_status": "kDead", "evidence_level": "kEngineEstimated",
         "best_moves": ["pp"], "goal_proving_move": None, "status_goal_achieved": False,
         "tiebreak_optimization_completed": False, "all_candidates_evaluated": True,
         "root_optimality_confirmed": False, "history_assumption": "kFreshSetup", "stop_reason": "kSearchConverged"}
    if mode == "schema_bad_summary":
        del s["stop_reason"]
    return s

if mode == "exit2":
    sys.stderr.buffer.write("配置错误：模拟清单无效\n".encode("utf-8"))
    sys.exit(2)
if mode == "exit1":
    sys.stderr.buffer.write("引擎故障：模拟退出 1\n".encode("utf-8"))
    sys.exit(1)
if mode == "crash":
    os._exit(7)
if mode == "garbage":
    out.write(b"loading engine...\n"); out.flush(); sys.exit(0)

seen = []
for raw in sys.stdin.buffer:
    obj = json.loads(raw.decode("utf-8"))
    if mode == "slow":
        time.sleep(0.8)
    seen.append(obj["problem_id"])
    if mode == "partial_summary" and len(seen) == 2:
        sys.exit(0)
    eol = "\r\n" if mode == "crlf_summary" else "\n"
    out.write((json.dumps(summary(obj["problem_id"])) + eol).encode("utf-8"))
    out.flush()
    if mode == "dup" and len(seen) == 1:
        out.write((json.dumps(summary(obj["problem_id"])) + "\n").encode("utf-8")); out.flush()
    if mode == "extra" and len(seen) == 3:
        break

if mode == "extra":
    out.write((json.dumps(summary("ghost")) + "\n").encode("utf-8")); out.flush()

if traces and mode not in ("no_traces_file", "partial_summary"):
    count = len(seen) + (1 if mode == "extra_traces" else 0)
    with open(traces, "wb") as fh:
        for i in range(count):
            pid = seen[i] if i < len(seen) else "ghost_trace"
            fh.write((json.dumps({"problem_id": pid}) + "\n").encode("utf-8"))

sys.stderr.buffer.write("engine ready\n".encode("utf-8"))
if mode == "nonutf8_stderr":
    sys.stderr.buffer.write(b"\xff\xfe raw non-utf8 bytes\n" + "中文诊断日志\n".encode("utf-8"))
sys.stderr.buffer.flush()
sys.exit(0)
'''


# ---- runner cases (real OS process exit codes) ----------------------------------------------------
def runner_base(case_dir: Path, mode: str = "ok") -> tuple[SmallCase, list[str], dict[str, str]]:
    sc = SmallCase(case_dir)
    fake = case_dir / "fake_eval.py"
    fake.write_bytes(FAKE_CLI.encode("utf-8"))
    argv = ["--eval-bin", sys.executable, "--eval-pre-arg", str(fake),
            "--manifest", str(sc.manifest), "--input", str(sc.input),
            "--out-summary", str(case_dir / "out_s.jsonl"),
            "--out-traces", str(case_dir / "out_t.jsonl"),
            "--out-meta", str(case_dir / "out_m.json"), "--stderr-out", str(case_dir / "cli.stderr.log")]
    env = dict(os.environ, FAKE_MODE=mode)
    return sc, argv, env


def runner_exec(argv: list[str], env: dict[str, str]) -> tuple[int, str]:
    proc = subprocess.run([sys.executable, "-B", str(SCRIPT_DIR / "run_eval_batch.py"), *argv],
                          capture_output=True, env=env, timeout=60)
    return proc.returncode, (proc.stdout + proc.stderr).decode("utf-8", errors="replace")


def metrics_schema_faults(metrics_path: Path) -> list[str]:
    if not metrics_path.is_file():
        return [f"runner metrics file missing: {metrics_path}"]
    obj = read_json(metrics_path)
    return [str(e) for e in jl.Validator.from_file(bc.SCHEMA_DIR / "run_metrics.schema.json").validate(obj)]


def blind_runner_parts(case_dir: Path, stage: str = "pre_blind") -> dict[str, Any]:
    case_dir.mkdir(parents=True, exist_ok=True)
    host_os = reb.detect_os()
    manifest_obj = make_manifest(host_os, True)
    manifest_obj["freeze_stage"] = stage
    manifest_obj["manifest_sha256"] = bc.manifest_self_hash(manifest_obj)
    manifest_path = case_dir / "engine_manifest.json"
    write_json(manifest_path, manifest_obj)

    sizes = [("basic_life_kill", 200, 32), ("ko_seki", 100, 32), ("sente_score", 80, 32), ("advanced", 120, 64)]
    records: list[dict[str, Any]] = []
    entries: list[dict[str, Any]] = []
    for group, count, budget in sizes:
        for i in range(count):
            pid = f"{group}_{i:03d}"
            records.append({"problem_id": pid, "sgf": sb.SMALL_U_SGF, "history_origin": "kSetupPosition",
                            "budget": {"total_query_budget": budget}})
            entries.append({"problem_id": pid, "group": group, "rank": "5d", "source": {"name": "blind-synthetic"},
                            "classification_reason": "synthetic", "history_origin_review": "synthetic setup",
                            "accepted_first_moves": [{"move": "pp", "defender_status": "kDead", "sente": True, "score_order": 1}]})
    catalog_obj = {"schema_version": 1, "dataset": "blind_500", "dataset_version": "blind-syn-v1",
                   "usage_scope": "synthetic runner preflight only", "input_file": "blind_500.jsonl", "problems": entries}
    input_path = case_dir / "blind_500.jsonl"
    catalog_path = case_dir / "blind_500_catalog.json"
    write_jsonl(input_path, records)
    write_json(catalog_path, catalog_obj)
    sums_path = case_dir / "SHA256SUMS"
    write_sums({"sums": sums_path, "input": input_path, "catalog": catalog_path})
    fake = case_dir / "fake_eval.py"
    fake.write_bytes(FAKE_CLI.encode("utf-8"))
    argv = ["--eval-bin", sys.executable, "--eval-pre-arg", str(fake), "--blind",
            "--submit-mode", "sequential", "--jobs", "1",
            "--manifest", str(manifest_path), "--input", str(input_path),
            "--catalog", str(catalog_path), "--sha256sums", str(sums_path),
            "--out-summary", str(case_dir / "out_s.jsonl"), "--out-traces", str(case_dir / "out_t.jsonl"),
            "--out-meta", str(case_dir / "out_m.json"), "--stderr-out", str(case_dir / "cli.stderr.log")]
    return {"argv": argv, "manifest": manifest_path, "manifest_obj": manifest_obj, "input": input_path,
            "catalog": catalog_path, "catalog_obj": catalog_obj, "sums": sums_path, "records": records, "entries": entries}


def write_sums(blind: dict[str, Any]) -> None:
    blind["sums"].write_bytes(
        (f"{bc.sha256_file(blind['input'])}  {blind['input'].name}\n"
         f"{bc.sha256_file(blind['catalog'])}  {blind['catalog'].name}\n").encode("utf-8"))


def build_runner_specs() -> list[dict[str, Any]]:
    specs: list[dict[str, Any]] = []

    def add(cid: str, audit: str, desc: str, expected: int, fn: Callable[[Path], tuple[int, str, list[str]]]) -> None:
        specs.append({"id": cid, "audit": audit, "group": "运行器与进程 I/O", "description": desc,
                      "expected_exit": expected, "run": fn, "harness": "subprocess"})

    def add_simple(cid: str, audit: str, desc: str, expected: int, mode: str, extra_args: list[str] | None = None) -> None:
        def fn(d: Path):
            _sc, argv, env = runner_base(d, mode)
            return (*runner_exec(argv + (extra_args or []), env), [])
        add(cid, audit, desc, expected, fn)

    def r_basic(d: Path):
        _sc, argv, env = runner_base(d)
        code, text = runner_exec(argv, env)
        extra = metrics_schema_faults(d / "out_m.json")
        m = read_json(d / "out_m.json") if not extra else {}
        if m and (m.get("exit_code") != 0 or m.get("stdout_lines") != 4 or m.get("submit_mode") != "sequential"):
            extra.append(f"unexpected metrics summary: exit={m.get('exit_code')} lines={m.get('stdout_lines')}")
        return code, text, extra
    add("R-OK", "E1/K4/T5.1", "合成输入二进制流运行器正常完成（无重定向，逐步 LF）", 0, r_basic)

    def r_crlf_ok(d: Path):
        sc, argv, env = runner_base(d)
        code, text = runner_exec(argv, env)
        raw = (d / "out_s.jsonl").read_bytes()
        extra = ["summary has CR"] if b"\r" in raw else []
        return code, text, extra
    add("R-CRLF-INPUT-OK", "T5.1", "输入 JSONL 为 CRLF 时运行器兼容读取且输出 LF 摘要", 0, r_crlf_ok)

    def r_pipelined_nonblind(d: Path):
        _sc, argv, env = runner_base(d)
        code, text = runner_exec(argv + ["--submit-mode", "pipelined", "--jobs", "2"], env)
        m = read_json(d / "out_m.json")
        extra = [] if (m.get("submit_mode") == "pipelined" and m.get("jobs") == 2) else ["pipelined metadata mismatch"]
        extra += metrics_schema_faults(d / "out_m.json")
        return code, text, extra
    add("R-PIPELINED-NONBLIND-OK", "K4", "非盲跑显式 pipelined/jobs=2 可运行并如实记录 submit_mode/jobs", 0, r_pipelined_nonblind)

    def r_blind_ok(d: Path):
        b = blind_runner_parts(d)
        code, text = runner_exec(b["argv"], dict(os.environ, FAKE_MODE="ok"))
        extra = metrics_schema_faults(d / "out_m.json")
        m = read_json(d / "out_m.json")
        if m.get("dataset", {}).get("sha256sums_ok") is not True:
            extra.append("blind metrics sha256sums_ok not true")
        return code, text, extra
    add("R-BLIND-OK", "K4/T5.4", "合法合成 500 题 --blind 预检与串行批运行通过", 0, r_blind_ok)

    def blind_case(cid: str, audit: str, desc: str, expected: int, mutate) -> None:
        def fn(d: Path):
            b = blind_runner_parts(d)
            mutate(b, d)
            code, text = runner_exec(b["argv"], dict(os.environ, FAKE_MODE="ok"))
            return code, text, []
        add(cid, audit, desc, expected, fn)

    def m_stage(b, _d):
        b["manifest_obj"]["freeze_stage"] = "engine"
        b["manifest_obj"]["manifest_sha256"] = bc.manifest_self_hash(b["manifest_obj"])
        write_json(b["manifest"], b["manifest_obj"])
    blind_case("R-BLIND-STAGE", "K4", "盲跑 Manifest freeze_stage=engine（重算自哈希）被拒", 3, m_stage)

    def m_stage_hash(b, _d):
        obj = read_json(b["manifest"])
        obj["freeze_stage"] = "engine"
        write_json(b["manifest"], obj)
    blind_case("R-MANIFEST-HASH", "K4/K19", "Manifest 改字段但不更新 manifest_sha256 被拒", 3, m_stage_hash)

    def m_pipe(b, _d):
        i = b["argv"].index("--submit-mode")
        b["argv"][i + 1] = "pipelined"
    blind_case("R-BLIND-PIPELINE", "K4", "盲跑 --submit-mode pipelined 被拒", 3, m_pipe)

    def m_jobs(b, _d):
        i = b["argv"].index("--jobs")
        b["argv"][i + 1] = "2"
        s = b["argv"].index("--submit-mode")
        b["argv"][s + 1] = "pipelined"
    blind_case("R-BLIND-JOBS2", "K4", "盲跑多任务窗口 --jobs 2 被拒", 3, m_jobs)

    def m_notraces(b, _d):
        i = b["argv"].index("--out-traces")
        del b["argv"][i:i + 2]
    blind_case("R-BLIND-NOTRACES-ARG", "K4", "盲跑未传 --out-traces 被拒", 3, m_notraces)

    def m_nometa(b, _d):
        i = b["argv"].index("--out-meta")
        del b["argv"][i:i + 2]
    blind_case("R-BLIND-NOMETA", "K4", "盲跑未传 --out-meta 被拒", 3, m_nometa)

    def m_budget64_core(b, _d):
        b["records"][0]["budget"]["total_query_budget"] = 64
        write_jsonl(b["input"], b["records"])
        write_sums(b)
    blind_case("R-CORE-BUDGET-64", "K4/T0.5", "核心 basic_life_kill 题预算改为显式 64 被拒", 3, m_budget64_core)

    def m_adv32(b, _d):
        rec = next(r for r in b["records"] if r["budget"]["total_query_budget"] == 64)
        rec["budget"]["total_query_budget"] = 32
        write_jsonl(b["input"], b["records"])
        write_sums(b)
    blind_case("R-ADV-BUDGET-32", "K4/T0.5", "扩展 advanced 题预算改为显式 32 被拒", 3, m_adv32)

    def m_budget_float(b, _d):
        b["records"][0]["budget"]["total_query_budget"] = 32.0
        write_jsonl(b["input"], b["records"])
        write_sums(b)
    blind_case("R-BUDGET-FLOAT-LITERAL", "K17", "预算写 32.0（JSON 小数字面量）被预检拒绝", 3, m_budget_float)

    def m_budget_bool(b, _d):
        b["records"][0]["budget"]["total_query_budget"] = True
        write_jsonl(b["input"], b["records"])
        write_sums(b)
    blind_case("R-BUDGET-BOOL", "K17/K19", "预算写布尔值 true 被拒绝", 3, m_budget_bool)

    def r_orphan_catalog(d: Path):
        sc, argv, env = runner_base(d)
        cat_path = d / "catalog.json"
        entries = copy.deepcopy(sc.entries[:3])
        cat = {"schema_version": 1, "dataset": "custom", "dataset_version": "v1", "usage_scope": "unit", "problems": entries}
        write_json(cat_path, cat)
        argv += ["--catalog", str(cat_path)]
        code, text = runner_exec(argv, env)
        return code, text, []
    add("R-CATALOG-OMITS-INPUT", "K4", "分组预算 catalog 漏掉一个输入 problem_id 时 tier 校验不放行", 3, r_orphan_catalog)

    def r_dup_input_preflight(d: Path):
        sc, argv, env = runner_base(d)
        recs = [dict(r) for r in sc.records]
        recs[2] = dict(recs[2], problem_id=recs[0]["problem_id"])
        write_jsonl(sc.input, recs)
        out_summary = Path(argv[argv.index("--out-summary") + 1])
        code, text = runner_exec(argv, env)
        extra = [] if not out_summary.exists() else ["summary file created despite duplicate-ID preflight failure"]
        return code, text, extra
    add("R-DUP-INPUT-ID", "E3/K4", "输入含重复 problem_id 在启动子进程前预检拒绝且不产摘要", 3, r_dup_input_preflight)

    def r_unreplayable_hist(d: Path):
        b = blind_runner_parts(d)
        b["records"][-1] = {
            "problem_id": b["records"][-1]["problem_id"],
            "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[cc])",
            "history_origin": "kGameHistory", "history_base_board": "(;FF[4]GM[1]SZ[19]PL[B])",
            "pre_moves": [["B", "pp"], ["W", "qq"]],
            "budget": {"total_query_budget": 64},
        }
        write_jsonl(b["input"], b["records"])
        write_sums(b)
        return (*runner_exec(b["argv"], dict(os.environ, FAKE_MODE="ok")), [])
    add("R-INVALID-PRE-MOVES", "K6/K17", "pre_moves 可交替但重放结果与终盘不符（非法历史）盲跑拒跑", 3, r_unreplayable_hist)

    def r_sha_traversal(d: Path):
        sc, argv, env = runner_base(d)
        sums = d / "SHA256SUMS"
        sums.write_bytes((f"{bc.sha256_file(sc.input)}  ../{sc.input.name}\n"
                          f"{bc.sha256_file(sc.input)}  {sc.input.name}\n").encode("utf-8"))
        argv += ["--sha256sums", str(sums)]
        return (*runner_exec(argv, env), [])
    add("R-SUMS-PATH-TRAVERSAL", "E2/K4", "SHA256SUMS 含 ../ 越界路径条目被拒", 3, r_sha_traversal)

    def r_sha_backslash(d: Path):
        sc, argv, env = runner_base(d)
        sums = d / "SHA256SUMS"
        sums.write_bytes((f"{bc.sha256_file(sc.input)}  sub\\{sc.input.name}\n").encode("utf-8"))
        argv += ["--sha256sums", str(sums)]
        return (*runner_exec(argv, env), [])
    add("R-SUMS-BACKSLASH", "E4", "SHA256SUMS 含反斜杠相对路径（跨平台歧义）被拒", 3, r_sha_backslash)

    def r_cli_exit2(d: Path):
        _sc, argv, env = runner_base(d, "exit2")
        code, text = runner_exec(argv, env)
        extra = metrics_schema_faults(d / "out_m.json")
        m = read_json(d / "out_m.json")
        if m.get("exit_code") != 2 or m.get("process_returncode") != 2:
            extra.append(f"metrics exit codes wrong: {m.get('exit_code')}/{m.get('process_returncode')}")
        if "模拟清单无效" not in (d / "cli.stderr.log").read_bytes().decode("utf-8"):
            extra.append("UTF-8 stderr log not readable in --stderr-out")
        return code, text, extra
    add("R-CLI-EXIT2", "E1/T5.1", "CLI 参数/配置错误退出 2 原样传递，中文 stderr 落盘可读", 2, r_cli_exit2)

    def r_cli_exit1(d: Path):
        _sc, argv, env = runner_base(d, "exit1")
        code, text = runner_exec(argv, env)
        return code, text, metrics_schema_faults(d / "out_m.json")
    add("R-CLI-EXIT1", "E1/T5.1", "CLI 引擎/IO 故障退出 1 原样传递且 metrics 有效", 1, r_cli_exit1)

    def r_cli_crash(d: Path):
        _sc, argv, env = runner_base(d, "crash")
        code, text = runner_exec(argv, env)
        extra = metrics_schema_faults(d / "out_m.json")
        m = read_json(d / "out_m.json")
        if m.get("exit_code") != 3 or m.get("process_returncode") != 7:
            extra.append(f"crash exit codes unexpected: {m.get('exit_code')}/{m.get('process_returncode')}")
        return code, text, extra
    add("R-CLI-CRASH7", "E3/PL1", "CLI 以 7 异常退出（崩溃）运行器归一判 3 且保留原始返回码 7", 3, r_cli_crash)

    for mode, cid, desc in (
        ("garbage", "R-CLI-GARBAGE", "CLI stdout 混入非 JSON 启动横幅被判协议错误"),
        ("schema_bad_summary", "R-CLI-SCHEMA-BAD", "CLI 摘要缺 stop_reason（违反 eval_summary Schema）被拒"),
        ("crlf_summary", "R-CLI-CRLF-OUT", "CLI 摘要行带 CR（CRLF）违反输出 LF 契约被拒"),
        ("dup", "R-CLI-DUP-PID", "CLI 重复回传同一 problem_id 被拒"),
        ("extra", "R-CLI-EXTRA-PID", "CLI 多报未提交 problem_id / 额外行被拒"),
        ("partial_summary", "R-CLI-EARLY-EOF", "CLI 未报完所有题即关闭 stdout 退出 0 被判未完成"),
        ("no_traces_file", "R-CLI-NO-TRACE-FILE", "CLI 退出 0 但未写 --out-traces 文件被拒"),
        ("extra_traces", "R-CLI-EXTRA-TRACE-LINE", "CLI traces 文件行数多于摘要数被拒"),
    ):
        add_simple(cid, "E3/K4", desc, 3, mode)

    def r_timeout(d: Path):
        _sc, argv, env = runner_base(d, "slow")
        t0 = time.monotonic()
        code, text = runner_exec(argv + ["--timeout-ms", "100"], env)
        dt_s = time.monotonic() - t0
        extra = [] if dt_s < 15.0 else [f"timeout cleanup took too long: {dt_s:.1f}s"]
        extra += metrics_schema_faults(d / "out_m.json")
        return code, text, extra
    add("R-TIMEOUT-KILL", "E3/PL1", "CLI 卡死超时后运行器回收子进程并退出 3", 3, r_timeout)

    def r_stderr_nonutf8(d: Path):
        _sc, argv, env = runner_base(d, "nonutf8_stderr")
        code, text = runner_exec(argv, env)
        raw = (d / "cli.stderr.log").read_bytes()
        extra = [] if b"engine ready" in raw else ["stderr log missing baseline text"]
        m = read_json(d / "out_m.json")
        if not all(isinstance(s, str) for s in m.get("stderr_tail", [])):
            extra.append("stderr_tail contains non-strings")
        return code, text, extra
    add("R-STDERR-NONUTF8", "E1", "CLI stderr 混入非 UTF-8 字节与中文日志不使运行器崩溃且日志可读", 0, r_stderr_nonutf8)

    def r_overwrite_traces_input(d: Path):
        sc, argv, env = runner_base(d)
        i = argv.index("--out-traces")
        argv[i + 1] = str(sc.input)
        before = sc.input.read_bytes()
        code, text = runner_exec(argv, env)
        extra = [] if sc.input.read_bytes() == before else ["input bytes were modified!"]
        return code, text, extra
    add("R-OVERWRITE-INPUT", "E2", "--out-traces 指向输入文件被拒且输入字节不变", 3, r_overwrite_traces_input)

    def r_overwrite_meta_case(d: Path):
        sc, argv, env = runner_base(d)
        i = argv.index("--out-meta")
        argv[i + 1] = str(sc.input)
        before = sc.input.read_bytes()
        code, text = runner_exec(argv, env)
        extra = [] if sc.input.read_bytes() == before else ["input bytes modified via --out-meta"]
        return code, text, extra
    add("R-OVERWRITE-META", "E2", "--out-meta 指向输入文件被拒且输入字节不变", 3, r_overwrite_meta_case)

    def r_overwrite_pair(d: Path):
        _sc, argv, env = runner_base(d)
        s = argv[argv.index("--out-summary") + 1]
        argv[argv.index("--out-traces") + 1] = s
        return (*runner_exec(argv, env), [])
    add("R-OVERWRITE-OUTPUTS", "E2", "--out-summary 与 --out-traces 指向同一路径被拒", 3, r_overwrite_pair)

    return specs


# ---- scorer cases ----------------------------------------------------------------------------------
def sync_small(c: SmallCase) -> None:
    write_jsonl(c.input, c.records)
    write_json(c.catalog, c.catalog_obj)
    write_jsonl(c.summary, c.summaries)
    write_jsonl(c.traces, c.trace_list)
    c.refresh_hashes()


def run_sb_report(argv: list[str], *, allow_synthetic_rule_proof: bool = False) -> tuple[int, str, dict[str, Any] | None]:
    err = io.StringIO()
    with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
        code, rep = sb.run_main_quiet(argv, allow_synthetic_rule_proof=allow_synthetic_rule_proof)
    return int(code), err.getvalue(), rep


def sgf_move_node(color: str, move: str) -> str:
    return f"{color}[{'' if move == 'pass' else move}]"


def prepare_full_template(root: Path, name: str, **kwargs: Any) -> Path:
    dst = root / name
    if dst.exists():
        return dst
    dst.mkdir(parents=True, exist_ok=True)
    sb._synthetic(dst, **kwargs)
    write_json(dst / "manifest.json", tf.sample_manifest(True))
    return dst


def prepare_ko93_template(root: Path) -> Path:
    dst = prepare_full_template(root, "blind_ko93")
    marker = dst / ".ko93-ready"
    if marker.exists():
        return dst
    traces = read_jsonl(dst / "traces.jsonl")
    summaries = read_jsonl(dst / "summary.jsonl")
    for index in range(200, 207):
        trace = traces[index]
        trace["best_moves"][0]["move"] = "dd"
        trace["unchecked_candidates"] = [{"move": "pp" if item["move"] == "dd" else item["move"],
                                          "reason": "not_dispatched", "detail": None}
                                         for item in trace["unchecked_candidates"]]
        trace["solution_sgf"] = trace["solution_sgf"].replace(";B[pp])", ";B[dd])")
        summaries[index]["best_moves"] = ["dd"]
    write_jsonl(dst / "traces.jsonl", traces)
    write_jsonl(dst / "summary.jsonl", summaries)
    marker.write_bytes(b"synthetic ko_seki=93/100; all other groups pass\n")
    return dst


def clone_full(template: Path, case_dir: Path) -> dict[str, Path]:
    if case_dir.exists():
        shutil.rmtree(case_dir)
    shutil.copytree(template, case_dir)
    return {p.stem if p.suffix != ".jsonl" else p.name.split(".")[0]: p for p in []} | {
        name: case_dir / fname for name, fname in (
            ("catalog", "catalog.json"), ("manifest", "manifest.json"), ("summary", "summary.jsonl"),
            ("traces", "traces.jsonl"), ("input", "blind_500.jsonl"), ("sums", "SHA256SUMS"), ("metrics", "metrics.json"))
    }


def full_score_argv(p: dict[str, Path], flags: tuple[str, ...] = (), os_name: str = "windows") -> list[str]:
    return ["--os", os_name, "--manifest", str(p["manifest"]), "--summary", str(p["summary"]),
            "--traces", str(p["traces"]), "--metrics", str(p["metrics"]), "--input", str(p["input"]),
            "--sha256sums", str(p["sums"]), "--catalog", str(p["catalog"]), *flags]


def build_scorer_specs(template_root: Path) -> list[dict[str, Any]]:
    specs: list[dict[str, Any]] = []

    def add(cid: str, audit: str, desc: str, expected: int, fn: Callable[[Path], tuple[int, str, list[str]]], group: str = "评分器与轨迹绑定") -> None:
        specs.append({"id": cid, "audit": audit, "group": group, "description": desc,
                      "expected_exit": expected, "run": fn, "harness": "main_or_lib"})

    def small_case(cid: str, audit: str, desc: str, expected: int,
                   mutate: Callable[[SmallCase], None], flags: tuple[str, ...] = (),
                   check: Callable[[SmallCase, dict[str, Any] | None, str], list[str]] | None = None,
                   allow_synthetic_rule_proof: bool = False) -> None:
        def fn(d: Path):
            c = SmallCase(d)
            mutate(c)
            code, text, rep = run_sb_report(c.score_argv(flags), allow_synthetic_rule_proof=allow_synthetic_rule_proof)
            extra = check(c, rep, text) if check else []
            return code, text, extra
        add(cid, audit, desc, expected, fn)

    def small_ok(cid: str, desc: str, mutate: Callable[[SmallCase], None], check_fn,
                 allow_synthetic_rule_proof: bool = False) -> None:
        def chk(c: SmallCase, rep: dict[str, Any] | None, text: str) -> list[str]:
            if rep is None:
                return ["report missing despite expected exit 0"]
            return [] if check_fn(c, rep) else [f"post-check failed; overall={rep.get('overall')}"]
        small_case(cid, "K5/T8.2", desc, 0, mutate, (), chk, allow_synthetic_rule_proof)

    small_case("S-VALID-SMALL-BOUND", "K4", "小型绑定合成基线（完整 U + SGF + 哈希）无门禁通过", 0, lambda c: None)

    small_case("S-ENFORCE-ON-NONBLIND-REFUSED", "K4", "非 blind_500 catalog 开启 --enforce-l2-gates 被拒（不冒充正式门禁）", 2,
               lambda c: None, ("--enforce-l2-gates",))

    def m_budget_tier_64_on_core(c: SmallCase):
        c.records[0]["budget"]["total_query_budget"] = 64  # p0 group is basic_life_kill -> must be 32
        s, t = build_trace(c.records[0], c.manifest_obj)
        c.summaries[0], c.trace_list[0] = s, t
        sync_small(c)
    small_case("S-CORE-TIER-64-ISOLATED", "K4", "核心 32 预算被改为 64 且所有哈希/轨迹预算同步更新后仍被档位规则拒绝", 2, m_budget_tier_64_on_core)

    def m_adv_budget_32(c: SmallCase):
        c.records[3]["budget"]["total_query_budget"] = 32  # p3 group advanced -> must be 64
        s, t = build_trace(c.records[3], c.manifest_obj)
        c.summaries[3], c.trace_list[3] = s, t
        sync_small(c)
    small_case("S-ADV-TIER-32-ISOLATED", "K4", "扩展 64 预算被改为 32 且哈希/轨迹同步更新后仍被档位规则拒绝", 2, m_adv_budget_32)

    def m_omit_budget_key(c: SmallCase):
        c.records[0]["budget"] = {"timeout_ms": 5000}  # explicit total omitted, minProperties satisfied
        s, t = build_trace(c.records[0], c.manifest_obj)
        c.summaries[0], c.trace_list[0] = s, t
        sync_small(c)
    small_case("S-BUDGET-EXPLICIT-OMITTED", "K4/T0.5", "核心题省略显式 total_query_budget 继承默认 32 仍违反显式 32 冻结要求", 2, m_omit_budget_key)

    def m_input_budget_hash_only(c: SmallCase):
        c.records[0]["budget"]["timeout_ms"] = 5001
        write_jsonl(c.input, c.records)  # SHA256SUMS and trace input_sha256 left stale on purpose
    small_case("S-INPUT-TAMPER-NO-REHASH", "E2/K4", "篡改输入预算不更新 SHA256SUMS 被哈希门禁拒绝", 2, m_input_budget_hash_only)

    def m_input_budget_trace_hash(c: SmallCase):
        c.records[0]["budget"]["timeout_ms"] = 5001
        defaults = c.manifest_obj["solver_config"]["default_budget"]
        c.trace_list[0]["effective_budget"] = bc.effective_budget(c.records[0], defaults)
        sync_small(c)  # trace input_sha256 intentionally NOT updated
    small_case("S-TRACE-INPUT-SHA-MISMATCH", "E2/K4", "输入变更并更新清单后，trace 的 input_sha256 未更新被读回拒绝", 2, m_input_budget_trace_hash)

    def m_catalog_tamper(c: SmallCase):
        c.catalog_obj["problems"][0]["classification_reason"] = "tampered gold note"
        write_json(c.catalog, c.catalog_obj)  # SHA256SUMS stale
    small_case("S-CATALOG-TAMPER-NO-REHASH", "E2/K4", "篡改评分 catalog 不更新 SHA256SUMS 被拒", 2, m_catalog_tamper)

    def m_catalog_rehash_metrics_stale(c: SmallCase):
        c.catalog_obj["problems"][0]["classification_reason"] = "tampered but rehashed in SHA256SUMS"
        write_json(c.catalog, c.catalog_obj)
        c.sums.write_bytes((f"{bc.sha256_file(c.input)}  {c.input.name}\n"
                            f"{bc.sha256_file(c.catalog)}  {c.catalog.name}\n").encode("utf-8"))
    small_case("S-CATALOG-METRICS-HASH-MISMATCH", "K4", "catalog 篡改后仅更新 SHA256SUMS 而 metrics 仍记旧哈希被拒", 2, m_catalog_rehash_metrics_stale)

    def m_trace_manifest_hash(c: SmallCase):
        c.trace_list[0]["manifest_sha256"] = "0" * 64
        write_jsonl(c.traces, c.trace_list)
    small_case("S-TRACE-MANIFEST-SHA-MISMATCH", "K4", "单条轨迹 manifest_sha256 被换为异清单哈希被拒", 2, m_trace_manifest_hash)

    def m_trace_pid_mismatch(c: SmallCase):
        c.trace_list[0]["problem_id"] = "ghost_id"
        write_jsonl(c.traces, c.trace_list)
    small_case("S-TRACE-PID-MISMATCH", "K4", "轨迹 problem_id 不在输入/catalogn 身份集内被拒", 2, m_trace_pid_mismatch)

    def m_metrics_manifest_sha(c: SmallCase):
        m = read_json(c.metrics)
        m["manifest"]["manifest_sha256"] = "0" * 64
        write_json(c.metrics, m)
    small_case("S-METRICS-MANIFEST-MISMATCH", "K4", "metrics 记录的 manifest_sha256 与评分 manifest 不一致被拒", 2, m_metrics_manifest_sha)

    def m_metrics_backend(c: SmallCase):
        m = read_json(c.metrics)
        m["manifest"]["backend"] = "tensorrt"
        write_json(c.metrics, m)
    small_case("S-METRICS-BACKEND-MISMATCH", "K4", "metrics 记录的后端与 manifest 后端不一致被拒", 2, m_metrics_backend)

    def m_metrics_engine_ver(c: SmallCase):
        m = read_json(c.metrics)
        m["manifest"]["engine_version"] = "1.18.1"
        write_json(c.metrics, m)
    small_case("S-METRICS-ENGINE-VER", "K20/T3.1", "metrics 记录的 KataGo 版本（1.18.1）与冻结 v1.18.2 不符被拒", 2, m_metrics_engine_ver)

    def m_metrics_manifest_file_sha(c: SmallCase):
        m = read_json(c.metrics)
        m["manifest"]["file_sha256"] = "f" * 64
        write_json(c.metrics, m)
    small_case("S-METRICS-MANIFEST-FILE-SHA", "K4", "metrics 记录的 manifest 文件字节哈希不符被拒", 2, m_metrics_manifest_file_sha)

    def m_metrics_tool(c: SmallCase):
        m = read_json(c.metrics)
        m["tool"] = "handcrafted_metrics"
        write_json(c.metrics, m)
    small_case("S-METRICS-TOOL-FORGED", "E2/K4", "metrics 非 run_eval_batch.py 产出（伪造指标文件）被拒", 2, m_metrics_tool)

    def m_metrics_exit1(c: SmallCase):
        m = read_json(c.metrics)
        m["exit_code"] = 1
        write_json(c.metrics, m)
    small_case("S-PARTIAL-BATCH-REJECTED", "E2/K4", "批运行未完整成功（metrics.exit_code=1）无门禁时也拒绝评分", 2, m_metrics_exit1)

    def m_metrics_proc_rc(c: SmallCase):
        m = read_json(c.metrics)
        m["process_returncode"] = 1
        write_json(c.metrics, m)
    small_case("S-METRICS-PROC-RC-NONZERO", "K4", "metrics process_returncode 非 0 被拒", 2, m_metrics_proc_rc)

    def m_metrics_sha_ok_false(c: SmallCase):
        m = read_json(c.metrics)
        m["dataset"]["sha256sums_ok"] = False
        write_json(c.metrics, m)
    small_case("S-METRICS-SHA-FLAG-FALSE", "K4", "metrics 自报 sha256sums_ok=false 被拒", 2, m_metrics_sha_ok_false)

    def f_os_mismatch_small(d: Path):
        c = SmallCase(d)
        return run_sb_report(["--os", "linux", *c.score_argv()[2:]])[:2] + ([],)
    add("S-OS-ARG-MANIFEST-MISMATCH", "K4/T5.4", "--os linux 配 Windows Manifest 被拒（Manifest OS 与评分 OS 强制一致）", 2, f_os_mismatch_small)

    def m_wall_vs_timestamp(c: SmallCase):
        m = read_json(c.metrics)
        m["problems"][0]["wall_ms"] = 5  # timestamps span 100 ms
        write_json(c.metrics, m)
    small_case("S-WALL-VS-TIMESTAMP-FORGED", "K15/L3", "wall_ms 被改小但与 submit/complete UTC 时间差不符被拒", 2, m_wall_vs_timestamp)

    def m_missing_submit_utc(c: SmallCase):
        m = read_json(c.metrics)
        del m["problems"][0]["submit_utc"]
        write_json(c.metrics, m)
    small_case("S-MISSING-SUBMIT-UTC", "K15", "metrics 样本缺 submit_utc 时间戳被拒", 2, m_missing_submit_utc)

    # Small non-blind pipelined runs are allowed to run, but metrics line_no order must still match input.
    def f_nonblind_pipelined_order_ok(d: Path):
        c = SmallCase(d)
        m = read_json(c.metrics)
        m["submit_mode"] = "pipelined"
        m["jobs"] = 4
        write_json(c.metrics, m)
        code, text, rep = run_sb_report(c.score_argv())
        extra = [] if (rep and rep["overall"]["passed"] == 4) else ["non-blind pipelined valid run should score 4/4"]
        return code, text, extra
    add("S-NONBLIND-PIPELINED-VALID", "K4", "非盲绑定数据 pipelined 记录但 ID/行号完整时工具如实评分（正式盲测另由 sequential 门禁拦截）", 0, f_nonblind_pipelined_order_ok)

    def m_summary_mirror(c: SmallCase):
        c.summaries[0]["best_status"] = "kSeki"
        write_jsonl(c.summary, c.summaries)
    small_case("S-SUMMARY-BESTSTATUS-MIRROR", "K4", "summary.best_status 被改与轨迹不一致被拒", 2, m_summary_mirror)

    def m_summary_moves_mirror(c: SmallCase):
        c.summaries[0]["best_moves"] = ["dd"]
        write_jsonl(c.summary, c.summaries)
    small_case("S-SUMMARY-MOVES-MIRROR", "K4", "summary.best_moves 被改与轨迹 best_moves 不一致被拒", 2, m_summary_moves_mirror)

    def m_dup_summary_nonblind(c: SmallCase):
        c.summaries[3] = copy.deepcopy(c.summaries[0])
        c.summaries[3]["problem_id"] = "p0"
        write_jsonl(c.summary, c.summaries)
    small_case("S-DUPLICATE-SUMMARY", "K4", "summary.jsonl 重复同一 problem_id（替换另一题）被拒", 2, m_dup_summary_nonblind)

    def m_missing_summary_nonblind(c: SmallCase):
        c.summaries = c.summaries[:3]
        write_jsonl(c.summary, c.summaries)
    small_case("S-MISSING-SUMMARY-LINE", "K4", "summary.jsonl 少一题被拒", 2, m_missing_summary_nonblind)

    def m_dup_trace_nonblind(c: SmallCase):
        c.trace_list[1] = copy.deepcopy(c.trace_list[0])
        write_jsonl(c.traces, c.trace_list)
    small_case("S-DUPLICATE-TRACE-ID", "K4", "traces.jsonl 重复同一 problem_id 被拒", 2, m_dup_trace_nonblind)

    def m_metrics_drop_problem(c: SmallCase):
        m = read_json(c.metrics)
        m["problems"] = m["problems"][:-1]
        write_json(c.metrics, m)
    small_case("S-METRICS-MISSING-SAMPLE", "K4/L3", "metrics 缺一条题目时延样本被拒", 2, m_metrics_drop_problem)

    # Single-condition duplicate/mismatch inside score() without run() order preemption:
    # ---- K5: root terminal, pass, multi-solution, key responses, sente/score ----
    def m_root_gold_ok(c: SmallCase):
        c.entries[0]["root_status"] = "kDead"
        c.entries[0]["accepted_first_moves"] = []
        c.summaries[0], c.trace_list[0] = build_trace(
            c.records[0], c.manifest_obj, status="kUnknown", stop_reason="kRuleTerminated", entered=False,
            best_status="kDead", best_evidence="kRuleProven")
        sync_small(c)
    small_ok("K5-ROOT-TERMINAL-OK", "根终局金标 root_status + 空首手：kRuleProven/kRuleTerminated/空推荐通过",
             m_root_gold_ok, lambda c, r: r["overall"]["passed"] == 4 and r["root_terminal_count"] == 1, True)

    def m_root_gold_fake_pass(c: SmallCase):
        c.entries[0]["root_status"] = "kDead"
        c.entries[0]["accepted_first_moves"] = []
        c.summaries[0], c.trace_list[0] = build_trace(c.records[0], c.manifest_obj, first_move="pass")
        sync_small(c)
    small_ok("K5-ROOT-NOT-PASS", "根终局金标不能用推荐 pass 冒充：首手 pass 判错但仍留在分母",
             m_root_gold_fake_pass,
             lambda c, r: r["overall"]["passed"] == 3 and r["overall"]["count"] == 4
             and r["failures"]["p0"]["first_move"] == "pass")

    def m_pass_gold_ok(sgf_text_move: str):
        def m(c: SmallCase):
            c.entries[0]["accepted_first_moves"] = [{"move": "pass", "defender_status": "kDead"}]
            sol = c.records[0]["sgf"][:-1] + f";B[{sgf_text_move}])"
            c.summaries[0], c.trace_list[0] = build_trace(c.records[0], c.manifest_obj, first_move="pass", solution_sgf=sol)
            sync_small(c)
        return m
    small_ok("K5-PASS-GOLD-BRACKET-OK", "首手 pass 金标：solution_sgf 用 B[] 编码 pass 正常重放通过",
             m_pass_gold_ok(""), lambda c, r: r["overall"]["passed"] == 4)
    small_ok("K5-PASS-GOLD-TT-OK", "首手 pass 金标：solution_sgf 用 B[tt]（与 C++ SgfCodec 一致）通过",
             m_pass_gold_ok("tt"), lambda c, r: r["overall"]["passed"] == 4)

    small_case("K5-SGF-BPASS-REJECTED", "K5/SGF", "solution_sgf 写非标准 B[pass] 字面量（C++ SgfCodec 不收）被拒", 2,
               lambda c: _mutate_solution(c, 0, c.records[0]["sgf"][:-1] + ";B[pass])"))

    small_ok("K5-MULTI-SOLUTION-OK", "多解金标：命中第二个可接受首手 dd 且状态一致计通过",
             lambda c: _set_multi_accept(c), lambda c, r: r["overall"]["passed"] == 4)

    def m_key_resp_missing(c: SmallCase):
        replies = _setup_key_gold(c)
        _ = replies
        sync_small(c)
    small_ok("K5-KEY-RESP-PRESENT", "金标关键应手在 solution_sgf 主线中完整出现：通过",
             lambda c: _setup_key_gold(c, include=True), lambda c, r: r["overall"]["passed"] == 4)
    small_ok("K5-KEY-RESP-MISSING", "金标关键应手缺失：判 missing_key_response 不计通过且留在分母",
             lambda c: _setup_key_gold(c, include=False),
             lambda c, r: (r["overall"]["passed"] == 3 and r["overall"]["count"] == 4
                           and r["overall"]["missing_key_response"] == 1 and r["failures"]["p0"]["outcome"] == "missing_key_response"))

    small_case("K5-GOLD-ILLEGAL-FIRST-MOVE", "K5/K6", "金标 accepted_first_moves 含棋盘上已有子的非法点被拒", 2,
               lambda c: _mutate_gold(c, 0, "aa"),)
    small_case("K5-GOLD-KEYRESP-WRONG-COLOR", "K5/K6", "金标 key_responses 首手颜色未从对手行棋方开始（颜色序列错）被拒", 2,
               lambda c: _mutate_bad_key_color(c))

    small_ok("K5-LEGAL-WRONG-MOVE-DENOM", "合法错题 wrong_move：未开启门禁时退出 0 且分母保留",
             lambda c: _rebuild_row(c, 0, first_move="dd"),
             lambda c, r: r["overall"]["passed"] == 3 and r["overall"]["count"] == 4 and r["overall"]["wrong_move"] == 1)
    small_ok("K5-LEGAL-WRONG-STATUS-DENOM", "合法错题 wrong_status：未开启门禁时退出 0 且分母保留",
             lambda c: _rebuild_row(c, 0, first_move="pp", status="kSeki"),
             lambda c, r: r["overall"]["passed"] == 3 and r["overall"]["count"] == 4 and r["overall"]["wrong_status"] == 1)
    small_ok("K5-UNRESOLVED-DENOM", "超时未决（kTimeout/kUnresolved）：计入分母并按 0 分计、未决率正确",
             lambda c: _rebuild_row(c, 0, status="kUnknown", stop_reason="kTimeout"),
             lambda c, r: r["overall"]["count"] == 4 and r["overall"]["unresolved"] == 1
             and r["overall"]["unresolved_rate"] == 0.25 and r["overall"]["defined"] == 3)
    small_ok("K5-FRAMING-FAIL-DENOM", "构框失败（kFramingUnsupported）：计入分母并单列 framing_rejected",
             lambda c: _rebuild_row(c, 0, status="kUnknown", stop_reason="kFramingUnsupported", entered=False, unchecked=[], queries=[]),
             lambda c, r: r["overall"]["count"] == 4 and r["overall"]["unresolved"] == 1 and r["coverage"]["framing_rejected"] == 1)

    def m_wrong_sente(c: SmallCase):
        c.entries[0]["group"] = "sente_score"
        c.entries[0]["accepted_first_moves"] = [
            {"move": "pp", "defender_status": "kDead", "sente": True, "score_order": 1},
            {"move": "dd", "defender_status": "kDead", "sente": False, "score_order": 2},
        ]
        _rebuild_row(c, 0, first_move="dd", is_sente=False, sync=False)
        sync_small(c)
    small_ok("K5-WRONG-SENTE", "先后手优选：同档存在先手金标却选后手（标签一致）判 wrong_sente 留分母",
             m_wrong_sente, lambda c, r: r["overall"]["wrong_sente"] == 1 and r["overall"]["count"] == 4)

    def m_wrong_score_order(c: SmallCase):
        c.entries[0]["group"] = "sente_score"
        c.entries[0]["accepted_first_moves"] = [
            {"move": "pp", "defender_status": "kDead", "sente": True, "score_order": 2},
            {"move": "dd", "defender_status": "kDead", "sente": True, "score_order": 1},
        ]
        _rebuild_row(c, 0, first_move="dd", is_sente=True, sync=False)
        sync_small(c)
    small_ok("K5-WRONG-SCORE-ORDER", "目数优选：同档同先手存在 score_order 更高金标却选低者判 wrong_score_order",
             m_wrong_score_order, lambda c, r: r["overall"]["wrong_score_order"] == 1 and r["overall"]["count"] == 4)

    def m_missing_sente_labels_wrong(c: SmallCase):
        c.entries[0]["group"] = "sente_score"
        for m in c.entries[0]["accepted_first_moves"]:
            m["sente"] = None
            m["score_order"] = None
        _rebuild_row(c, 0, first_move="dd", sync=False)
        sync_small(c)
    small_case("K5-SENTE-LABELS-REQUIRED-EVEN-ON-WRONG", "K5", "sente_score 金标缺 sente/score_order 时即使本题答错也作为非法标签拒收", 2, m_missing_sente_labels_wrong)

    def m_defect_nonterminal_proven(c: SmallCase):
        _rebuild_row(c, 0, first_move="pp", status="kSeki", evidence="kRuleProven", goal_proving=True, sync=True)
    small_ok("K5-RULEPROVEN-STATUS-DEFECT", "kRuleProven 与金标状态矛盾单列 rule_proven_defects（l2 零缺陷标志置 False）",
             m_defect_nonterminal_proven,
             lambda c, r: len(r["rule_proven_defects"]) == 1 and not r["l2"]["zero_rule_proven_defects"]["ok"], True)
    small_case("K5-GOAL-PROVING-NON-RULEPROVEN-REJECTED", "K5/K4",
               "错误规则证明：goal_proving_move 指向 kEngineEstimated 候选而非 kRuleProven 候选，严格读回拒收（退出 2）", 2,
               lambda c: _rebuild_row(c, 0, first_move="pp", status="kDead", evidence="kEngineEstimated", goal_proving=True, sync=True),
               (),
               lambda c, r, t: [] if "goal_proving_move" in t else ["rejection text lacks goal_proving_move cause"])
    small_case("K5-RULEPROVEN-SUSPECT-REPORTED", "K5",
               "非接受着上的 kRuleProven 未压过金标最高档：单列 rule_proven_suspects 交人工复核、非 defect 且错题留分母", 0,
               lambda c: _rebuild_row(c, 0, first_move="dd", status="kSeki", evidence="kRuleProven", goal_proving=False, sync=True),
               (),
               lambda c, r, t: [] if r is not None and r["overall"]["count"] == 4 and r["overall"]["wrong_move"] == 1
               and r["overall"]["passed"] == 3 and len(r["rule_proven_suspects"]) == 1
               and len(r["rule_proven_defects"]) == 0 and r["l2"]["zero_rule_proven_defects"]["ok"]
               else ["suspect/denominator accounting mismatch"], allow_synthetic_rule_proof=True)

    # ---- Trajectory budget, U, history path, query and SGF semantics ----
    small_case("T-U-COUNT-SHRUNK", "I4/K4", "少记一手未查着并同步缩小 legal_root_candidate_count（旧计数检查放过）被 U 全集拒收", 2,
               lambda c: _drop_unchecked_u(c, adjust_count=True))
    small_case("T-U-ILLEGAL-SUBSTITUTION", "I4/K4", "未查集合混入盘上已有子并去掉合法未查着（保持个数与 |U| 相同）被 U 集合差拒收", 2,
               lambda c: _drop_unchecked_u(c, adjust_count=False))

    def m_stage_cap(c: SmallCase, field: str, stage: str) -> None:
        c.records[0]["budget"][field] = 1
        qs = [tf.query(f"{c.records[0]['problem_id']}_x{i}", stage, "strict") for i in range(2)]
        _rebuild_row(c, 0, queries=qs, sync=False)
        sync_small(c)
    small_case("T-STAGE-CAP-FOCUS", "K7/F4", "focus_refill 查询数超 max_focus_queries（各计数与总额自洽）被拒", 2,
               lambda c: m_stage_cap(c, "max_focus_queries", "focus_refill"))
    small_case("T-STAGE-CAP-TIER2", "K7/F4", "tier2 查询数超 max_tier2_queries（各计数与总额自洽）被拒", 2,
               lambda c: m_stage_cap(c, "max_tier2_queries", "tier2"))
    small_case("T-STAGE-CAP-FALLBACK", "K7/F4", "fallback 查询数超 max_fallback_queries（各计数与总额自洽）被拒", 2,
               lambda c: m_stage_cap(c, "max_fallback_queries", "fallback"))

    def m_total_cap(c: SmallCase):
        c.records[0]["budget"]["total_query_budget"] = 1
        qs = [tf.query(f"{c.records[0]['problem_id']}_r{i}", "root_probe", "strict") for i in range(2)]
        _rebuild_row(c, 0, queries=qs, sync=False)
        sync_small(c)
    small_case("T-TOTAL-BUDGET-EXCEEDED", "F4", "四阶段合计查询超 total_query_budget（budget_stats 与查询列表一致）被拒", 2, m_total_cap)

    def m_qpath_colors(c: SmallCase):
        qs = [tf.query(f"{c.records[0]['problem_id']}_q", "root_probe", "strict", history_path=[["B", "aa"], ["B", "bb"]])]
        _rebuild_row(c, 0, queries=qs, sync=True)
    small_case("T-QUERY-HPATH-COLORS", "K6/K17", "query_diagnostics.history_path 带颜色手不顺次交替（违反线上 moves 规则）被拒", 2, m_qpath_colors)

    def m_qpath_start(c: SmallCase):
        qs = [tf.query(f"{c.records[0]['problem_id']}_q", "root_probe", "strict", history_path=[["W", "aa"]])]
        _rebuild_row(c, 0, queries=qs, sync=True)
    small_case("T-QUERY-HPATH-START", "K6/K17", "kSetupPosition PL[B] 的 history_path 以 W 起手被拒", 2, m_qpath_start)

    def m_komi_step(c: SmallCase):
        qs = [tf.query(f"{c.records[0]['problem_id']}_q", "root_probe", "strict", calibrated_komi=0.3)]
        _rebuild_row(c, 0, queries=qs, sync=True)
    small_case("T-KOMI-NOT-HALF-INTEGER", "K17/F2", "query calibrated_komi 非 0.5 步长（0.3）违反线上 IsHalfInteger 被拒", 2, m_komi_step)

    def m_rules_flag(c: SmallCase):
        qs = [tf.query(f"{c.records[0]['problem_id']}_q", "root_probe", "strict", completion_reason="converged")]
        qs[0]["rules_overridden"] = True
        _rebuild_row(c, 0, queries=qs, sync=True)
    small_case("T-RULES-OVERRIDDEN-FLAG-MISMATCH", "K12/I3", "rules_overridden=true 但 completion_reason 非 rules_overridden 被拒", 2, m_rules_flag)

    small_case("T-SGF-MAINLINE-NOT-TOP", "K3/K5", "solution_sgf 第一变化首手不是主推荐 best_moves[0]（第二变化才是）被拒", 2,
               lambda c: _mutate_solution(c, 0, c.records[0]["sgf"][:-1] + "(;B[dd])(;B[pp])"))
    small_case("T-SGF-SECOND-VARIATION-ILLEGAL", "K5/SGF", "主变化合法但第二变化含占点非法手（所有变化均须重放）被拒", 2,
               lambda c: _mutate_solution(c, 0, c.records[0]["sgf"][:-1] + "(;B[pp])(;B[dd];W[aa])"))
    small_case("T-SGF-SETUP-IN-VARIATION", "K5/SGF", "solution_sgf 变化内部出现 AB 摆子属性被拒", 2,
               lambda c: _mutate_solution(c, 0, c.records[0]["sgf"][:-1] + ";B[pp];AB[ee])"))
    small_case("T-SGF-AFTER-TWO-PASS", "K5/规则", "solution_sgf 连续两手 pass 终局后继续落子被拒", 2,
               lambda c: _mutate_solution(c, 0, c.records[0]["sgf"][:-1] + ";B[];W[];B[dd])"))
    small_case("T-SGF-BAD-LB-MARK", "S4/Schema", "solution_sgf 的 LB 标记格式非法（非 <coord>:<text>）被拒", 2,
               lambda c: _mutate_solution(c, 0, c.records[0]["sgf"][:-1] + ";B[pp]LB[zz:1])"))
    small_case("T-TIER2-BRANCH-NOT-LEDGER", "K2/T4.3", "tier2_branches.root_candidate 不在根候选账本内被拒", 2,
               lambda c: _mutate_tier2_branch(c))

    # ---- verify_eval_output strict read-back (in-process CLI main -> exit 0/1) ----
    add("VO-VALID-OK", "T5.1", "verify_eval_output 对合法轨迹与输入读回退出 0", 0, _vo_case("ok"), group="轨迹读回工具")
    add("VO-SGF-MAINLINE-BAD", "K3/T5.1", "verify_eval_output 拦截主变化首手与推荐不符", 1, _vo_case("mainline"), group="轨迹读回工具")
    add("VO-U-INCOMPLETE", "I4/T5.1", "verify_eval_output 拦截少记未查着并缩小 |U| 的轨迹", 1, _vo_case("u_missing"), group="轨迹读回工具")
    add("VO-UNREPLAYABLE-HIST-NOT-STRICT", "K6/T5.1", "不可重放 pre_moves 输入在未开 --require-problem-readback 时按不可读题单列且退出 0", 0,
        _vo_case("bad_hist_lenient"), group="轨迹读回工具")
    add("VO-UNREPLAYABLE-HIST-STRICT", "K6/T5.1", "同一不可重放 pre_moves 输入开 --require-problem-readback 后退出 1", 1,
        _vo_case("bad_hist_strict"), group="轨迹读回工具")
    add("VO-CRLF-OUTPUT-REFUSED", "T5.1", "verify_eval_output 拒绝带 CR 的 summary 输出文件", 1, _vo_case("crlf_out"), group="轨迹读回工具")

    # ---- Full 500 synthetic baseline binding and gate cases ----
    full_specs = _build_full500_specs(template_root)
    specs.extend(full_specs)
    specs.extend(_build_second_handoff_specs())
    specs.extend(_build_third_limited_specs())
    return specs


def _rebuild_row(c: SmallCase, idx: int, *, sync: bool = True, **kw: Any) -> None:
    s, t = build_trace(c.records[idx], c.manifest_obj, **kw)
    c.summaries[idx], c.trace_list[idx] = s, t
    if sync:
        sync_small(c)


def _mutate_solution(c: SmallCase, idx: int, sgf: str) -> None:
    _rebuild_row(c, idx, solution_sgf=sgf, sync=False)
    sync_small(c)


def _mutate_gold(c: SmallCase, idx: int, move: str) -> None:
    c.entries[idx]["accepted_first_moves"] = [{"move": move, "defender_status": "kDead"}]
    sync_small(c)


def _mutate_bad_key_color(c: SmallCase) -> None:
    c.entries[0]["accepted_first_moves"][0]["key_responses"] = [["B", "ee"]]
    sync_small(c)


def _set_multi_accept(c: SmallCase) -> None:
    c.entries[0]["accepted_first_moves"] = [
        {"move": "pp", "defender_status": "kDead"},
        {"move": "dd", "defender_status": "kDead"},
    ]
    _rebuild_row(c, 0, first_move="dd", sync=False)
    sync_small(c)


def _setup_key_gold(c: SmallCase, include: bool) -> list[list[str]]:
    view = bc.problem_view(c.records[0])
    replies = key_responses_sequence(view, "dd", 2)
    c.entries[0]["accepted_first_moves"] = [
        {"move": "pp", "defender_status": "kDead"},
        {"move": "dd", "defender_status": "kDead", "key_responses": replies},
    ]
    if include:
        nodes = [sgf_move_node("B", "dd")] + [sgf_move_node(col, mv) for col, mv in replies]
        sol = c.records[0]["sgf"][:-1] + ";" + ";".join(nodes) + ")"
    else:
        sol = c.records[0]["sgf"][:-1] + ";B[dd])"
    _rebuild_row(c, 0, first_move="dd", solution_sgf=sol, sync=False)
    sync_small(c)
    return replies


def _drop_unchecked_u(c: SmallCase, adjust_count: bool) -> None:
    t = c.trace_list[0]
    t["unchecked_candidates"] = [u for u in t["unchecked_candidates"] if u["move"] != "pass"]
    if adjust_count:
        t["legal_root_candidate_count"] = (len(t["best_moves"]) + len(t["unresolved_moves"])
                                          + len(t["unchecked_candidates"]))
    else:
        t["unchecked_candidates"].append({"move": "aa", "reason": "not_dispatched", "detail": None})
    write_jsonl(c.traces, c.trace_list)


def _mutate_tier2_branch(c: SmallCase) -> None:
    t = c.trace_list[0]
    t["tier2_branches"] = [{"root_candidate": "aa", "reached_plies": 1, "branch_stop_reason": "kSettled",
                            "line": [["B", "aa"]]}]
    write_jsonl(c.traces, c.trace_list)


def _vo_case(mode: str):
    def fn(d: Path):
        c = SmallCase(d)
        rec = c.records[0]
        summ = c.summaries[0]
        trace = copy.deepcopy(c.trace_list[0])
        problems_path = d / "in.jsonl"
        summary_path = d / "s.jsonl"
        traces_path = d / "t.jsonl"
        if mode in ("bad_hist_lenient", "bad_hist_strict"):
            rec = {
                "problem_id": "badhist", "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[cc])",
                "history_origin": "kGameHistory", "history_base_board": "(;FF[4]GM[1]SZ[19]PL[B])",
                "pre_moves": [["B", "pp"], ["W", "qq"]], "target_zone": ["cc"],
            }
            t = tf.make_trajectory_record(
                rec, resolved_polarity=None, stop_reason="kInvalidHistory", history_assumption="kFreshSetup",
                best=[], unresolved=[], unchecked=[], queries=[], entered_move_selection=False,
                target_zone=["cc"], target_chains=["cc"], manifest_sha256=c.manifest_obj["manifest_sha256"],
                error_detail={"field": "pre_moves", "reason": "replay mismatch", "query_id": None, "actual_rules": None})
            t["best_status"] = "kUnknown"
            t["evidence_level"] = "kUnresolved"
            trace = t
            summ = summary_from_trace(t)
        if mode == "mainline":
            trace["solution_sgf"] = rec["sgf"][:-1] + ";B[dd])"
        if mode == "u_missing":
            trace["unchecked_candidates"] = [u for u in trace["unchecked_candidates"] if u["move"] != "pass"]
            trace["legal_root_candidate_count"] = len(trace["best_moves"]) + len(trace["unchecked_candidates"])
        write_jsonl(problems_path, [rec])
        write_jsonl(summary_path, [summ])
        write_jsonl(traces_path, [trace])
        import verify_eval_output as vo
        argv = ["--problems", str(problems_path), "--summary", str(summary_path),
                "--traces", str(traces_path), "--manifest", str(c.manifest)]
        if mode == "crlf_out":
            summary_path.write_bytes(summary_path.read_bytes().replace(b"\n", b"\r\n"))
        strict = mode != "bad_hist_lenient"
        if strict:
            argv.append("--require-problem-readback")
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = vo.main(argv)
        return int(code), out.getvalue(), []
    return fn


def _small_handoff(c: SmallCase) -> dict[str, Any]:
    trace = c.trace_list[0]
    candidates = []
    for section in ("best_moves", "unresolved_moves", "unchecked_candidates"):
        for candidate in trace[section]:
            raw = {"section": section, "move": candidate["move"], "evaluated": section != "unchecked_candidates",
                   "status": candidate.get("status"), "evidence_level": candidate.get("evidence_level"),
                   "visits_strict": candidate.get("visits_strict"), "visits_lenient": candidate.get("visits_lenient"),
                   "visits_equal": candidate.get("visits_equal"), "approach_extra_plies": None,
                   "artificial_dependency_disposition": "none", "adopted_probes": {}}
            if section != "unchecked_candidates":
                for probe in ("strict", "lenient"):
                    query = next(q for q in trace["query_diagnostics"] if q["probe_id"] == probe)
                    raw["adopted_probes"][probe] = {
                        "query_id": query["query_id"], "visits": candidate[f"visits_{probe}"],
                        "visits_source": "root_move_info", "response_location": f"move_infos[move={candidate['move']}]",
                        "raw_first_reply": None, "effective_first_reply": None, "effective_pv": [candidate["move"]],
                        "effective_top_reply_is_artificial": False, "first_reply_source": "none",
                        "inherited_from_query_id": None, "inherited_from_response_location": None,
                        "pv_inherited": False, "secondary_artificial_ignored": False, "top_reply_is_artificial": False,
                    }
            candidates.append(raw)
    exchanges = []
    for query in trace["query_diagnostics"]:
        infos = [{"move": c["move"], "pv": [c["move"]], "raw_first_reply": None,
                  "visits": c[f"visits_{query['probe_id']}"], "is_artificial_reply": False}
                 for c in trace["best_moves"] + trace["unresolved_moves"]]
        exchanges.append({"query_id": query["query_id"], "probe_id": query["probe_id"],
                          "budget_stage": query["stage"], "exec_stage": "tier1_probes",
                          "continuation_depth": 0, "root_pre_moves_len": 0, "moves": [],
                          "root_visits": query["visits"], "move_infos": infos})
    return {"problem_id": trace["problem_id"], "run_id": "t82-second-limited-synthetic",
            "input_sha256": trace["input_sha256"], "manifest_sha256": trace["manifest_sha256"],
            "best_status": trace["best_status"], "evidence_level": trace["evidence_level"],
            "stop_reason": trace["stop_reason"], "raw_exchanges": exchanges, "candidates": candidates}


def _build_second_handoff_specs() -> list[dict[str, Any]]:
    specs: list[dict[str, Any]] = []

    def add(cid, desc, expected, mutate=None, post=None):
        def fn(d: Path):
            c = SmallCase(d)
            raw = _small_handoff(c)
            records = [raw]
            if mutate:
                mutate(c, raw, records)
            paths = {"problems": d / "one.jsonl", "summary": d / "one-summary.jsonl", "traces": d / "one-trace.jsonl"}
            write_jsonl(paths["problems"], [c.records[0]])
            write_jsonl(paths["summary"], [c.summaries[0]])
            write_jsonl(paths["traces"], [c.trace_list[0]])
            handoff = d / "handoff.jsonl"
            write_jsonl(handoff, records)
            import verify_eval_output as vo
            argv = ["--problems", str(paths["problems"]), "--summary", str(paths["summary"]),
                    "--traces", str(paths["traces"]), "--manifest", str(c.manifest),
                    "--handoff-evidence", str(handoff), "--require-problem-readback"]
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                code = vo.main(argv)
            text = out.getvalue()
            return code, text, post(c, raw, text) if post else []
        specs.append({"id": cid, "audit": "P0-2/handoff", "group": "二次限定交接完整性",
                      "description": desc, "expected_exit": expected, "run": fn, "harness": "main_or_lib"})

    add("P0-HANDOFF-VALID-OK", "普通题显式交接的完整合法正向对照", 0)
    add("P0-HANDOFF-MISSING-ORDINARY", "普通题缺少交接同样退出 1", 1, lambda c, raw, records: records.clear())
    add("P0-HANDOFF-UNRELATED-EXTRA", "本批次之外的其他题交接不得混入", 1,
        lambda c, raw, records: records.append(dict(copy.deepcopy(raw), problem_id="unrelated-other")))
    add("P0-HANDOFF-RAW-NULL-NO-TRACEBACK", "raw_exchanges=[null] 正常报错退出 1 且无 Python Traceback", 1,
        lambda c, raw, records: raw.update(raw_exchanges=[None]),
        lambda c, raw, text: [] if "Traceback" not in text and "must be an object" in text else ["invalid raw error handling"])
    add("P0-HANDOFF-WRONG-VISITS-SOURCE", "伪造 visits_source 与实际查询阶段不符", 1,
        lambda c, raw, records: raw["candidates"][0]["adopted_probes"]["strict"].update(visits_source="fallback_single_step"))
    add("P0-HANDOFF-MISSING-EXCHANGE", "删除一条原始交换造成轨迹/交接主键不完整", 1,
        lambda c, raw, records: raw["raw_exchanges"].pop())
    add("P0-HANDOFF-UNCHECKED-FABRICATED", "未查候选写入定性状态即伪造证据", 1,
        lambda c, raw, records: next(x for x in raw["candidates"] if x["section"] == "unchecked_candidates").update(
            status="kUnconditionalAlive"))

    def auxiliary(c, raw, _records):
        trace = c.trace_list[0]
        candidate = trace["best_moves"][0]
        query = tf.query("aux-strict", "tier2", "strict", history_path=[["B", "pp"]], visits=400)
        trace["query_diagnostics"].append(query)
        trace["budget_stats"]["tier2_queries"] += 1
        candidate["visits_strict"] = 400
        raw_candidate = raw["candidates"][0]
        raw_candidate["visits_strict"] = 400
        raw_candidate["adopted_probes"]["strict"].update(query_id="aux-strict", visits=400,
            response_location="root_visits", visits_source="stability_deepening")
        raw["raw_exchanges"].append({"query_id": "aux-strict", "probe_id": "strict", "budget_stage": "tier2",
            "exec_stage": "classification_and_ko_sente", "continuation_depth": 1, "root_pre_moves_len": 0,
            "moves": ["B:pp"], "root_visits": 400, "move_infos": []})
    add("P0-HANDOFF-AUXILIARY-SUBSTITUTION-400", "辅助劫查询总访问 400 不得冒充候选根采样", 1, auxiliary)

    def distinct_root_candidate(c, raw, _records):
        for probe in ("strict", "lenient"):
            query = next(q for q in c.trace_list[0]["query_diagnostics"] if q["probe_id"] == probe)
            query["visits"] = 400
            exchange = next(q for q in raw["raw_exchanges"] if q["probe_id"] == probe)
            exchange["root_visits"] = 400
            exchange["move_infos"][0]["visits"] = 400
            c.trace_list[0]["best_moves"][0][f"visits_{probe}"] = 400
            raw["candidates"][0][f"visits_{probe}"] = 400
            raw["candidates"][0]["adopted_probes"][probe]["visits"] = 400
    add("P0-HANDOFF-ROOT-CANDIDATE-400-OK", "根查询总访问与候选 move_info 均为 400 的合法正向对照", 0, distinct_root_candidate)

    def external_pass(c, raw, _records):
        trace = c.trace_list[0]
        candidate = trace["best_moves"][0]
        candidate["pv"] = ["pp", "pass"]
        raw_candidate = raw["candidates"][0]
        for probe in ("strict", "lenient"):
            query = next(q for q in trace["query_diagnostics"] if q["probe_id"] == probe)
            query["visits"] = 400
            exchange = next(q for q in raw["raw_exchanges"] if q["probe_id"] == probe)
            exchange["root_visits"] = 400
            exchange["move_infos"][0].update(pv=["pp", "pass"], raw_first_reply="pass", visits=200)
            candidate[f"visits_{probe}"] = 200
            raw_candidate[f"visits_{probe}"] = 200
            adopted = raw_candidate["adopted_probes"][probe]
            adopted.update(visits=200, first_reply_source="raw_response", raw_first_reply="pass",
                           effective_first_reply="pass", effective_pv=["pp", "pass"])
            qid = f"external-t2-{probe}"
            trace["query_diagnostics"].append(tf.query(qid, "tier2", probe,
                history_path=[["B", "pp"], ["W", "pass"]], visits=400))
            trace["budget_stats"]["tier2_queries"] += 1
            raw["raw_exchanges"].append({"query_id": qid, "probe_id": probe, "budget_stage": "tier2",
                "exec_stage": "tier2_verification", "continuation_depth": 2, "root_pre_moves_len": 0,
                "moves": ["B:pp", "W:pass"], "root_visits": 400, "move_infos": []})
    add("P0-HANDOFF-EXTERNAL-PASS-ROOT-200-SUCCESSOR-400-OK",
        "根候选实际采纳 200、PV=pp/pass，后继查询 400 不得否定根采样", 0, external_pass)

    def production_id_case(cid, desc, expected, kind):
        def fn(d: Path):
            c = SmallCase(d)
            trace = c.trace_list[0]
            query = trace["query_diagnostics"][0]
            query["stage"] = "tier2"
            trace["budget_stats"]["root_probe_queries"] -= 1
            trace["budget_stats"]["tier2_queries"] += 1
            move = "dd" if kind == "wrong" else "pp"
            query["history_path"] = [["B", move]]
            query["query_id"] = ("external-custom-id" if kind == "custom" else
                                 "g2_stab_strict_m300_r3_1" + bc._expected_query_binding_suffix(
                                     query["max_visits_requested"], query["history_path"]))
            problems = d / "id-input.jsonl"
            summary = d / "id-summary.jsonl"
            traces = d / "id-traces.jsonl"
            write_jsonl(problems, [c.records[0]])
            write_jsonl(summary, [c.summaries[0]])
            write_jsonl(traces, [trace])
            import verify_eval_output as vo
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                code = vo.main(["--problems", str(problems), "--summary", str(summary), "--traces", str(traces),
                                "--manifest", str(c.manifest), "--require-problem-readback"])
            return code, out.getvalue(), []
        specs.append({"id": cid, "audit": "P0-2/production-id", "group": "二次限定交接完整性",
                      "description": desc, "expected_exit": expected, "run": fn, "harness": "main_or_lib"})
    production_id_case("P0-PRODUCTION-ID-PATH-MISMATCH", "无交接时生产 _m300_ ID 的续路首手改为 dd（序号 66）必须拒绝", 1, "wrong")
    production_id_case("P0-PRODUCTION-ID-PATH-OK", "生产 _m300_ ID 与实际 pp（序号 300）一致时通过", 0, "correct")
    production_id_case("P0-EXTERNAL-ID-COMPATIBILITY-OK", "自定义外部 ID 不套用生产序号规则，合法路径读回通过", 0, "custom")
    return specs


def _build_third_limited_specs() -> list[dict[str, Any]]:
    specs: list[dict[str, Any]] = []

    def add(cid, desc, expected, mutate):
        def fn(d: Path):
            c = SmallCase(d)
            mutate(c)
            trace = c.trace_list[0]
            errors = bc.verify_trajectory_record(trace, c.records[0], dict(trace["effective_budget"]), c.manifest_obj,
                                                 require_complete_root_u=True, check_solution_sgf=True)
            return int(bool(errors)), "\n".join(errors), []
        specs.append({"id": cid, "audit": "T8.2-R3", "group": "第三轮请求与证明绑定",
                      "description": desc, "expected_exit": expected, "run": fn, "harness": "main_or_lib"})

    def add_t2(c, generation=2, ordinal=300):
        query = tf.query("placeholder", "tier2", "strict", history_path=[["B", "pp"], ["W", "pass"]])
        query["query_id"] = (f"g{generation}_t2_strict_c{ordinal}_p1_s1_r5" +
                             bc._expected_query_binding_suffix(query["max_visits_requested"], query["history_path"]))
        c.trace_list[0]["query_diagnostics"].append(query)
        c.trace_list[0]["budget_stats"]["tier2_queries"] += 1
        return query

    add("P0-D1-FNV-CORRECT-OK", "完整路径、颜色、点位和访问上限均匹配的 FNV 生产 ID 通过", 0, lambda c: add_t2(c))

    def wrong_second(c):
        add_t2(c)["history_path"][1][1] = "dd"
    add("P0-D1-WRONG-SECOND", "保持原 FNV 尾缀而篡改第二手，必须拒绝", 1, wrong_second)

    def wrong_visits(c):
        add_t2(c)["max_visits_requested"] = 799
    add("P0-D1-WRONG-MAX-VISITS", "max_visits_requested=799 与原 _v800 尾缀不符", 1, wrong_visits)

    def wrong_suffix(c):
        query = add_t2(c)
        query["query_id"] = query["query_id"][:-8] + "00000000"
    add("P0-D1-WRONG-SUFFIX", "完整路径不变但 FNV 尾缀错误，必须拒绝", 1, wrong_suffix)

    def equal_query(c, kind):
        trace = c.trace_list[0]
        candidate = trace["best_moves"][0]
        candidate["status"] = "kDefenderUnfavorableKo"
        candidate["visits_equal"] = 200
        trace["best_status"] = candidate["status"]
        history = [] if kind == "root" else [["B", "pp"]]
        base = "g2_root_equal_r3" if kind == "root" else "g2_stab_equal_m300_r3_1"
        query = tf.query("placeholder", "root_probe" if kind == "root" else "tier2", "equal",
                         history_path=history, visits=200)
        query["query_id"] = base + bc._expected_query_binding_suffix(query["max_visits_requested"], history)
        trace["query_diagnostics"].append(query)
        trace["budget_stats"]["root_probe_queries" if kind == "root" else "tier2_queries"] += 1
    add("P0-D3-ROOT-EQUAL-OK", "根 equal 探针和正确 FNV 绑定保持合法", 0, lambda c: equal_query(c, "root"))
    add("P0-D3-STAB-EQUAL-REJECT", "稳定度加深使用 equal，即使 FNV 正确也拒绝", 1, lambda c: equal_query(c, "stab"))

    for generation in (1, 12):
        add(f"P0-D5-G{generation}-WRONG-CANDIDATE", f"g{generation} 的 c301 与实际首手 pp（300）不符", 1,
            lambda c, generation=generation: add_t2(c, generation=generation, ordinal=301))

    def d4_without_handoff(c):
        trace = c.trace_list[0]
        candidate = trace["best_moves"][0]
        candidate.update(pv=["pp", "pass"], visits_strict=200, visits_lenient=200)
        for query in trace["query_diagnostics"]:
            query["visits"] = 400
        for probe in ("strict", "lenient"):
            query = tf.query(f"external-t2-{probe}", "tier2", probe,
                             history_path=[["B", "pp"], ["W", "pass"]], visits=400)
            trace["query_diagnostics"].append(query)
            trace["budget_stats"]["tier2_queries"] += 1
    add("P0-D4-PASS-WITHOUT-HANDOFF-OK", "无交接时根候选 200 不被 Tier-2 后继 400 误拒", 0, d4_without_handoff)

    def root_proof(c, status, semantics=None):
        if semantics is not None:
            c.records[0]["survival_semantics"] = semantics
        c.summaries[0], c.trace_list[0] = build_trace(
            c.records[0], c.manifest_obj, status="kUnknown", stop_reason="kRuleTerminated", entered=False,
            best_status=status, best_evidence="kRuleProven")
    add("P0-D2-ROOT-SEKI-REJECT", "根盘规则证明不得宣称双活", 1, lambda c: root_proof(c, "kSeki"))
    add("P0-D2-ROOT-DEAD-LIVE-ZONE-REJECT", "kLiveInZone 下不得使用静态规则证明判死", 1,
        lambda c: root_proof(c, "kDead"))
    add("P0-D2-ROOT-KEEP-ORIGINAL-DEAD-OK", "kKeepOriginalChain 根盘提空判死保持合法", 0,
        lambda c: root_proof(c, "kDead", "kKeepOriginalChain"))
    return specs


def _build_full500_specs(template_root: Path) -> list[dict[str, Any]]:
    specs: list[dict[str, Any]] = []
    t_ok = prepare_full_template(template_root, "blind_ok")
    t_gate196 = prepare_full_template(template_root, "blind_gate196", break_basic=4)
    t_ko93 = prepare_ko93_template(template_root)
    t_wrong = prepare_full_template(template_root, "blind_wrong", break_basic=5)
    t_slow = prepare_full_template(template_root, "blind_slow", slow_core=30)
    t_defect = prepare_full_template(template_root, "blind_defect", add_defect=True)

    def add(cid: str, audit: str, desc: str, expected: int, fn) -> None:
        specs.append({"id": cid, "audit": audit, "group": "全量 500 绑定与 L2/L3 门禁", "description": desc,
                      "expected_exit": expected, "run": fn, "harness": "main_or_lib"})

    def tmpl_case(cid: str, audit: str, desc: str, expected: int, template: Path, flags: tuple[str, ...],
                  mutate: Callable[[dict[str, Path]], None] | None = None,
                  check: Callable[[dict[str, Path], dict[str, Any] | None, str], list[str]] | None = None,
                  allow_synthetic_rule_proof: bool = False) -> None:
        def fn(d: Path):
            p = clone_full(template, d)
            if mutate:
                mutate(p)
            code, text, rep = run_sb_report(full_score_argv(p, flags),
                                            allow_synthetic_rule_proof=allow_synthetic_rule_proof)
            extra = check(p, rep, text) if check else []
            return code, text, extra
        add(cid, audit, desc, expected, fn)

    tmpl_case("F-PASS-L2-L3", "T5.4", "全量 500 合成合法基线 L2+L3 门禁全开通过且 input_bound=True", 0, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"),
              check=lambda p, r, t: [] if r and r["overall"]["passed"] == 500 and r["input_bound"] else ["500 baseline did not pass"])
    tmpl_case("GATE-L2-L3-196-POSITIVE", "P0-3/T5.4", "基础组恰好 196/200 且 L3 合法的独立正向对照通过", 0, t_gate196,
              ("--enforce-l2-gates", "--enforce-l3-gates"),
              check=lambda p, r, t: [] if r and r["by_group"]["basic_life_kill"]["passed"] == 196 else ["196 positive control failed"])

    def m_stage_rehashed(p: dict[str, Path]):
        m = read_json(p["manifest"])
        m["freeze_stage"] = "engine"
        m["manifest_sha256"] = bc.manifest_self_hash(m)
        write_json(p["manifest"], m)
        traces = read_jsonl(p["traces"])
        for t in traces:
            t["manifest_sha256"] = m["manifest_sha256"]
        write_jsonl(p["traces"], traces)
        met = read_json(p["metrics"])
        met["manifest"]["manifest_sha256"] = m["manifest_sha256"]
        met["manifest"]["backend"] = m["engine"]["backend"]
        write_json(p["metrics"], met)
    tmpl_case("F-MANIFEST-STAGE-ENGINE", "K4", "pre_blind 被改为 engine（自哈希、轨迹与 metrics 哈希同步更新）仍拒收", 2, t_ok,
              (), m_stage_rehashed)

    def m_manifest_self_hash(p: dict[str, Path]):
        m = read_json(p["manifest"])
        m["created_by"] = "tampered_after_freeze"
        write_json(p["manifest"], m)
    tmpl_case("F-MANIFEST-SELF-HASH", "K4", "Manifest 改字段不更新自哈希被拒", 2, t_ok, (), m_manifest_self_hash)

    def m_manifest_drop_solver(p: dict[str, Path]):
        m = read_json(p["manifest"])
        del m["solver_config"]
        m["manifest_sha256"] = bc.manifest_self_hash(m)
        write_json(p["manifest"], m)
    tmpl_case("F-MANIFEST-NO-SOLVER-CONFIG", "K4", "pre_blind Manifest 删除 solver_config（重算自哈希）被拒", 2, t_ok, (), m_manifest_drop_solver)

    def m_backend_swap(p: dict[str, Path]):
        m = read_json(p["manifest"])
        m["engine"]["backend"] = "opencl-eigen"
        m["engine"]["source"] = {"kind": "source_build", "url": "https://github.com/lightvector/KataGo/archive/refs/tags/v1.18.2.tar.gz",
                                 "archive_sha256": "a" * 64, "git_commit": "b" * 40, "git_tag": "v1.18.2",
                                 "build_options": ["synthetic-opencl"]}
        m["manifest_sha256"] = bc.manifest_self_hash(m)
        write_json(p["manifest"], m)
        traces = read_jsonl(p["traces"])
        for t in traces:
            t["manifest_sha256"] = m["manifest_sha256"]
        write_jsonl(p["traces"], traces)
        met = read_json(p["metrics"])
        met["manifest"]["manifest_sha256"] = m["manifest_sha256"]
        write_json(p["metrics"], met)  # metrics backend stays cuda-cudnn -> mismatch isolated
    tmpl_case("F-MANIFEST-BACKEND-SWAP", "K4/K20", "Manifest 后端换为另一合法后端并同步 trace/metrics 自哈希后，因 metrics.backend 未同改被拒", 2,
              t_ok, (), m_backend_swap)

    def f_os_mismatch(d: Path):
        p = clone_full(t_ok, d)
        code, text, _ = run_sb_report(full_score_argv(p, os_name="linux"))
        return code, text, []
    add("F-OS-LINUX-ON-WINDOWS-MANIFEST", "K4", "--os linux 配 Windows Manifest/metrics 被拒", 2, f_os_mismatch)

    def m_pipelined(p: dict[str, Path]):
        m = read_json(p["metrics"])
        m["submit_mode"] = "pipelined"
        m["jobs"] = 4
        write_json(p["metrics"], m)
    tmpl_case("F-METRICS-PIPELINED", "K4", "metrics 记录流水线提交模式被拒", 2, t_ok, (), m_pipelined)

    def m_jobs2(p: dict[str, Path]):
        m = read_json(p["metrics"])
        m["jobs"] = 2
        write_json(p["metrics"], m)
    tmpl_case("F-METRICS-JOBS2", "K4", "metrics jobs=2（非单任务）被拒", 2, t_ok, (), m_jobs2)

    def m_extra_trace(p: dict[str, Path]):
        lines = p["traces"].read_bytes().splitlines(keepends=True)
        p["traces"].write_bytes(b"".join(lines) + lines[0])
    tmpl_case("F-EXTRA-TRACE-LINE", "K4", "traces.jsonl 多一条重复轨迹（501 行）被拒", 2, t_ok, (), m_extra_trace)

    def m_missing_trace(p: dict[str, Path]):
        lines = p["traces"].read_bytes().splitlines(keepends=True)
        p["traces"].write_bytes(b"".join(lines[:-1]))
    tmpl_case("F-MISSING-TRACE-LINE", "K4", "traces.jsonl 缺一条轨迹（499 行）被拒", 2, t_ok, (), m_missing_trace)

    def m_shuffle_summary(p: dict[str, Path]):
        lines = p["summary"].read_bytes().splitlines(keepends=True)
        lines[0], lines[1] = lines[1], lines[0]
        p["summary"].write_bytes(b"".join(lines))
    tmpl_case("F-SHUFFLED-SUMMARY", "K4", "summary.jsonl 两行交换乱序被拒", 2, t_ok, (), m_shuffle_summary)

    def m_shuffle_traces(p: dict[str, Path]):
        lines = p["traces"].read_bytes().splitlines(keepends=True)
        lines[0], lines[1] = lines[1], lines[0]
        p["traces"].write_bytes(b"".join(lines))
    tmpl_case("F-SHUFFLED-TRACES", "K4", "traces.jsonl 两行交换乱序被拒", 2, t_ok, (), m_shuffle_traces)

    def m_dup_input_id(p: dict[str, Path]):
        rows = read_jsonl(p["input"])
        rows[1]["problem_id"] = rows[0]["problem_id"]
        write_jsonl(p["input"], rows)
        # Leave SHA256SUMS updated so duplicate-ID check itself is exercised:
        s = p["sums"].read_text(encoding="utf-8").splitlines()
        s[0] = f"{bc.sha256_file(p['input'])}  {p['input'].name}"
        p["sums"].write_bytes(("\n".join(s) + "\n").encode("utf-8"))
    tmpl_case("F-DUPLICATE-INPUT-ID", "K4", "输入两条记录改成同一 problem_id（同步更新 SHA256SUMS）被拒", 2, t_ok, (), m_dup_input_id)

    def m_unbound_blind_no_input(d: Path):
        p = clone_full(t_ok, d)
        argv = ["--os", "windows", "--manifest", str(p["manifest"]), "--summary", str(p["summary"]),
                "--traces", str(p["traces"]), "--catalog", str(p["catalog"])]  # no --input/metrics/sha256sums
        code, text, _ = run_sb_report(argv)
        return code, text, []
    add("F-BLIND-SCORING-UNBOUND-REFUSED", "K4/E2", "blind_500 评分未绑定 --input/--sha256sums/--metrics（不开门禁）同样拒收", 2, m_unbound_blind_no_input)

    tmpl_case("GATE-L2-THRESHOLD-FAIL", "T5.4", "合法错题 5 道导致基础组 195/200：返回门槛失败退出码 1（非输入错误 2）", 1, t_wrong,
              ("--enforce-l2-gates",),
              check=lambda p, r, t: [] if r and r["overall"]["passed"] == 495 and r["overall"]["count"] == 500 and not r["gates"]["ok"] else ["L2 fail accounting wrong"])
    tmpl_case("GATE-L3-LATENCY-FAIL", "T5.4/K15", "L2 全过但核心常规题 P95 超 2200ms：返回 L3 门槛失败退出码 1", 1, t_slow,
              ("--enforce-l2-gates", "--enforce-l3-gates"),
              check=lambda p, r, t: [] if r and r["l2"]["total"]["ok"] and not r["l3"]["regular_p95_ms_ok"] else ["L3 fail check wrong"])
    tmpl_case("GATE-RULE-PROVEN-DEFECT-FAIL", "K5/L2", "出现 1 道 kRuleProven 矛盾缺陷：开启 L2 门禁返回非零 1", 1, t_defect,
              ("--enforce-l2-gates",),
              check=lambda p, r, t: [] if r and len(r["rule_proven_defects"]) == 1 else ["defect count wrong"],
              allow_synthetic_rule_proof=True)
    tmpl_case("GATE-L2-ENFORCED-ON-SLOW-PASS", "T5.4", "仅开 L2 门禁时慢题不触发 L3 失败（门禁开关各自独立）", 0, t_slow,
              ("--enforce-l2-gates",))

    def m_natural_only_l3(d: Path):
        # K15 evidence: natural trace cancel samples do not populate controlled_cancel block.
        p = clone_full(t_ok, d)
        code, text, r = run_sb_report(full_score_argv(p, ("--enforce-l2-gates", "--enforce-l3-gates")))
        extra = []
        if not r or r["l3"]["controlled_cancel"]["provided"] or not r["l3"]["cancel_latency_basis"].startswith("trace_observed"):
            extra.append("controlled/natural cancel separation missing in report")
        return code, text, extra
    add("K15-NATURAL-VS-CONTROLLED-SEPARATE", "K15", "评分报告将轨迹自然取消延迟与受控在途取消证据分字段呈现且不冒充受控证据", 0, m_natural_only_l3)

    def m_controlled_ok(p: dict[str, Path]):
        m = read_json(p["metrics"])
        m["controlled_cancel"] = {"source": "synthetic-controlled-harness",
                                  "samples": [{"cancel_dispatch_ms": 1.0, "stop_confirm_ms": 12.0} for _ in range(100)]}
        write_json(p["metrics"], m)
    tmpl_case("K15-CONTROLLED-CANCEL-100-RECORDED", "K15", "metrics 携带 ≥100 次受控在途取消原始样本时 Schema 接受并在报告中统计", 0, t_ok,
              (), m_controlled_ok,
              check=lambda p, r, t: [] if r and r["l3"]["controlled_cancel"]["samples"] == 100 and r["l3"]["controlled_cancel"]["dispatch_under_5ms"] else ["controlled block stats wrong"])

    def m_controlled_bad(p: dict[str, Path]):
        m = read_json(p["metrics"])
        m["controlled_cancel"] = {"source": "bad", "samples": [{"cancel_dispatch_ms": -1.0, "stop_confirm_ms": 10.0}]}
        write_json(p["metrics"], m)
    tmpl_case("K15-CONTROLLED-NEG-REJECTED", "K15/K19", "受控取消样本含负数延迟被 Schema minimum=0 拒绝", 2, t_ok, (), m_controlled_bad)

    def m_overflow_literal(d: Path):
        p = clone_full(t_ok, d)
        raw = p["metrics"].read_bytes().decode("utf-8")
        p["metrics"].write_bytes(raw.replace('"wall_ms": 100', '"wall_ms": 1e999', 1).encode("utf-8"))
        code, text, _ = run_sb_report(full_score_argv(p))
        return code, text, []
    add("K19-OVERFLOW-1E999-METRICS", "K19", "metrics 写 1e999 溢出为无穷大的字面量在加载层被拒（退出 2）", 2, m_overflow_literal)

    def m_nan_literal(d: Path):
        p = clone_full(t_ok, d)
        raw = p["metrics"].read_bytes().decode("utf-8")
        p["metrics"].write_bytes(raw.replace('"wall_ms": 100', '"wall_ms": NaN', 1).encode("utf-8"))
        code, text, _ = run_sb_report(full_score_argv(p))
        return code, text, []
    add("K19-NAN-IN-METRICS", "K19", "metrics 写 NaN 常量被 JSON 加载器拒绝（退出 2）", 2, m_nan_literal)

    def m_report_overwrite(d: Path):
        p = clone_full(t_ok, d)
        before = p["catalog"].read_bytes()
        flags = ("--report-dir", str(d), "--report-name", "catalog")
        code, text, _ = run_sb_report(full_score_argv(p, flags))
        extra = [] if p["catalog"].read_bytes() == before else ["catalog.json overwritten by report!"]
        return code, text, extra
    add("SCORE-REPORT-OVERWRITE-CATALOG", "E2", "--report-name catalog 且 --report-dir 指向 catalog 所在目录时拒绝覆盖金标文件", 2, m_report_overwrite)

    def m_report_name_traversal(d: Path):
        p = clone_full(t_ok, d)
        code, text, _ = run_sb_report(full_score_argv(p, ("--report-dir", str(d / "rep"), "--report-name", "../escape")))
        escaped = (d.parent / "escape.json").exists() or (d / "escape.json").exists()
        return code, text, (["path traversal wrote outside report dir"] if escaped else [])
    add("SCORE-REPORT-NAME-TRAVERSAL", "E2", "--report-name 含 ../ 路径穿越被拒", 2, m_report_name_traversal)

    def mutate_first_trace(p: dict[str, Path], mutate: Callable[[dict[str, Any]], None]) -> None:
        lines = p["traces"].read_bytes().splitlines(keepends=True)
        first = json.loads(lines[0])
        mutate(first)
        lines[0] = bc.dump_json_line(first)
        p["traces"].write_bytes(b"".join(lines))

    def visits_strict_zero(p: dict[str, Path]):
        mutate_first_trace(p, lambda t: t["best_moves"][0].update(visits_strict=0))
    tmpl_case("P0-GATE-VISITS-STRICT-ZERO", "P0-3/K10", "196/200 通过线上 visits_strict=0 不得继续评分", 2, t_gate196,
              ("--enforce-l2-gates", "--enforce-l3-gates"), visits_strict_zero)

    def visits_lenient_one(p: dict[str, Path]):
        mutate_first_trace(p, lambda t: t["best_moves"][0].update(visits_lenient=1))
    tmpl_case("P0-GATE-VISITS-LENIENT-ONE", "P0-3/K10", "196/200 通过线上 visits_lenient=1 不得继续评分", 2, t_gate196,
              ("--enforce-l2-gates", "--enforce-l3-gates"), visits_lenient_one)

    def add_branch(p: dict[str, Path], branch: dict[str, Any]):
        mutate_first_trace(p, lambda t: t["tier2_branches"].append(branch))

    def branch_root_mismatch(p: dict[str, Path]):
        add_branch(p, {"root_candidate": "dd", "reached_plies": 0,
                       "branch_stop_reason": "kSettled", "line": [["B", "pp"]]})
    tmpl_case("P0-GATE-TIER2-ROOT-MISMATCH", "P0-3/K6", "Tier-2 分支根候选与实际首手不符被拒", 2, t_gate196,
              ("--enforce-l2-gates", "--enforce-l3-gates"), branch_root_mismatch)

    def branch_over_budget(p: dict[str, Path]):
        add_branch(p, {"root_candidate": "pp", "reached_plies": 5,
                       "branch_stop_reason": "kDepthLimit", "line": [["B", "pp"]]})
    tmpl_case("P0-GATE-TIER2-DEPTH-OVER-BUDGET", "P0-3/K10", "Tier-2 reached_plies 超过冻结深度预算被拒", 2, t_gate196,
              ("--enforce-l2-gates", "--enforce-l3-gates"), branch_over_budget)

    def branch_repeat_occupied(p: dict[str, Path]):
        add_branch(p, {"root_candidate": "pp", "reached_plies": 2, "branch_stop_reason": "kSettled",
                       "line": [["B", "pp"], ["W", "dd"], ["B", "pp"]]})
    tmpl_case("P0-GATE-TIER2-REPEAT-OCCUPIED", "P0-3/K6", "Tier-2 分支重复落子在原盘重放下被拒", 2, t_gate196,
              ("--enforce-l2-gates", "--enforce-l3-gates"), branch_repeat_occupied)

    def report_catalog_hardlink(d: Path):
        p = clone_full(t_ok, d)
        reports = d / "reports"
        reports.mkdir()
        linked = reports / "linked.json"
        try:
            os.link(p["catalog"], linked)
        except OSError as exc:
            return 2, f"hard link unavailable: {exc}", []
        other = reports / "linked.md"
        other.write_bytes(b"unchanged\n")
        before = (p["catalog"].read_bytes(), other.read_bytes())
        code, text, _ = run_sb_report(full_score_argv(p, ("--enforce-l2-gates", "--enforce-l3-gates",
                                                         "--report-dir", str(reports), "--report-name", "linked")))
        after = (p["catalog"].read_bytes(), other.read_bytes())
        return code, text, [] if after == before else ["hard-link conflict changed catalog or other output"]
    add("P0-SCORE-REPORT-CATALOG-HARDLINK", "P0-2/E2", "报告 JSON 与 catalog.json 为硬链接时退出 2 且全部字节不变", 2,
        report_catalog_hardlink)

    def batch_finished_before_started(p: dict[str, Path]):
        metrics = read_json(p["metrics"])
        metrics["finished_utc"] = "2025-12-31T23:59:59.000Z"
        write_json(p["metrics"], metrics)
    tmpl_case("F-METRICS-FINISHED-BEFORE-STARTED", "K4/L3", "批次 finished_utc 早于 started_utc 被拒", 2, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), batch_finished_before_started)

    def controlled_cancel_failed(p: dict[str, Path]):
        metrics = read_json(p["metrics"])
        metrics["controlled_cancel"] = {"source": "synthetic-failed-controlled-harness", "samples": [
            {"cancel_dispatch_ms": 6.0, "stop_confirm_ms": 60.0} for _ in range(100)]}
        write_json(p["metrics"], metrics)
    tmpl_case("K15-CONTROLLED-CANCEL-FAIL-INDEPENDENT", "K15/L3", "受控取消超阈独立 FAIL；不得借评分器总退出码签收取消 SLA", 0, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), controlled_cancel_failed,
              check=lambda p, r, t: [] if r and r["gates"]["ok"] and r["l3"]["controlled_cancel"]["ok"] is False
              and len(r["l3"]["controlled_cancel"]["failures"]) == 2 else ["independent controlled-cancel verdict missing"])

    def necessary_equal(p: dict[str, Path], value):
        def mutate(t):
            t["ko_diagnostic"]["involved"] = True
            t["best_moves"][0]["proof_or_probe_source"] = "single_ko_equal_probe_unfavorable"
            t["best_moves"][0]["visits_equal"] = value
        lines = p["traces"].read_bytes().splitlines(keepends=True)
        trace = json.loads(lines[200])
        mutate(trace)
        lines[200] = bc.dump_json_line(trace)
        p["traces"].write_bytes(b"".join(lines))
    tmpl_case("P0-NECESSARY-EQUAL-30-OK", "P0-1/K10", "必要 equal=30 达到最低访问数，允许通过", 0, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), lambda p: necessary_equal(p, 30))
    tmpl_case("P0-NECESSARY-EQUAL-29-REJECT", "P0-1/K10", "必要 equal=29 低于最低访问数 30，退出 2", 2, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), lambda p: necessary_equal(p, 29))
    tmpl_case("P0-NECESSARY-EQUAL-0-REJECT", "P0-1/K10", "必要 equal=0 不得贡献门禁分数，退出 2", 2, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), lambda p: necessary_equal(p, 0))

    def equal_source_gate(p: dict[str, Path], source: str, value) -> None:
        traces = read_jsonl(p["traces"])
        summaries = read_jsonl(p["summary"])
        catalog = read_json(p["catalog"])
        index = 207
        trace = traces[index]
        candidate = trace["best_moves"][0]
        candidate["status"] = "kDefenderUnfavorableKo"
        candidate["proof_or_probe_source"] = source
        candidate["visits_equal"] = value
        trace["best_status"] = "kDefenderUnfavorableKo"
        trace["ko_diagnostic"]["involved"] = True
        summaries[index]["best_status"] = "kDefenderUnfavorableKo"
        catalog["problems"][index]["accepted_first_moves"][0]["defender_status"] = "kDefenderUnfavorableKo"
        write_jsonl(p["traces"], traces)
        write_jsonl(p["summary"], summaries)
        write_json(p["catalog"], catalog)
        sums = p["sums"].read_text(encoding="utf-8").splitlines()
        sums[1] = f"{bc.sha256_file(p['catalog'])}  {p['catalog'].name}"
        p["sums"].write_bytes(("\n".join(sums) + "\n").encode("utf-8"))
        metrics = read_json(p["metrics"])
        metrics["dataset"]["catalog_sha256"] = bc.sha256_file(p["catalog"])
        write_json(p["metrics"], metrics)

    def equal93_check(p, report, _text):
        return [] if report and report["by_group"]["ko_seki"]["passed"] == 93 and report["gates"]["ok"] else [
            "ko_seki=93/100 gate control failed"]

    equal_flags = ("--enforce-l2-gates", "--enforce-l3-gates")
    tmpl_case("P0-EQUAL-GATE93-RESTORE-200", "P0-1/L2", "93/100 劫争门槛完整 equal=200 恢复对照通过", 0, t_ko93,
              equal_flags, lambda p: equal_source_gate(p, "single_ko_equal_probe_unfavorable", 200), equal93_check)
    tmpl_case("P0-EQUAL-GATE93-NULL-ORIGINAL", "P0-1/L2", "原来源下必要 equal=null 不得贡献第 93 分，退出 2", 2, t_ko93,
              equal_flags, lambda p: equal_source_gate(p, "single_ko_equal_probe_unfavorable", None))
    tmpl_case("P0-EQUAL-GATE93-SOURCE-NULL", "P0-1/L2", "来源改为 strict+lenient 后必要 equal=null 仍退出 2", 2, t_ko93,
              equal_flags, lambda p: equal_source_gate(p, "strict+lenient", None))
    tmpl_case("P0-EQUAL-GATE93-SOURCE-ZERO", "P0-1/L2", "来源改名且 equal=0 仍退出 2", 2, t_ko93,
              equal_flags, lambda p: equal_source_gate(p, "strict+lenient", 0))
    tmpl_case("P0-EQUAL-GATE93-SOURCE-29", "P0-1/L2", "来源改名且 equal=29 低于最低访问数仍退出 2", 2, t_ko93,
              equal_flags, lambda p: equal_source_gate(p, "renamed-legal-source", 29))
    tmpl_case("P0-EQUAL-GATE93-SOURCE-30-OK", "P0-1/L2", "来源改名不影响完整 equal=30 的阈值边界通过", 0, t_ko93,
              equal_flags, lambda p: equal_source_gate(p, "renamed-legal-source", 30), equal93_check)
    tmpl_case("P0-EQUAL-GATE93-RENAMED-200-OK", "P0-1/L2", "伪造其他合法来源字符串不影响完整 equal=200 通过", 0, t_ko93,
              equal_flags, lambda p: equal_source_gate(p, "strict+lenient", 200), equal93_check)

    def production_proof_score(p: dict[str, Path], status: str) -> None:
        traces = read_jsonl(p["traces"])
        summaries = read_jsonl(p["summary"])
        catalog = read_json(p["catalog"])
        index = 207
        candidate = traces[index]["best_moves"][0]
        candidate.update(status=status, evidence_level="kRuleProven", visits_equal=None)
        traces[index].update(best_status=status, evidence_level="kRuleProven")
        summaries[index].update(best_status=status, evidence_level="kRuleProven")
        catalog["problems"][index]["accepted_first_moves"][0]["defender_status"] = status
        write_jsonl(p["traces"], traces)
        write_jsonl(p["summary"], summaries)
        write_json(p["catalog"], catalog)
        sums = p["sums"].read_text(encoding="utf-8").splitlines()
        sums[1] = f"{bc.sha256_file(p['catalog'])}  {p['catalog'].name}"
        p["sums"].write_bytes(("\n".join(sums) + "\n").encode("utf-8"))
        metrics = read_json(p["metrics"])
        metrics["dataset"]["catalog_sha256"] = bc.sha256_file(p["catalog"])
        write_json(p["metrics"], metrics)
    tmpl_case("P0-D2-RULE-PROVEN-KO-REJECT", "P0-D2/L2", "伪造 kRuleProven 劫定性不得绕过 equal 并贡献 93/100", 2,
              t_ko93, equal_flags, lambda p: production_proof_score(p, "kDefenderUnfavorableKo"))
    tmpl_case("P0-D2-RULE-PROVEN-ALIVE-OK", "P0-D2/L2", "生产可证的 kUnconditionalAlive 保持免 equal 正向对照", 0,
              t_ko93, equal_flags, lambda p: production_proof_score(p, "kUnconditionalAlive"), equal93_check)

    def insufficient_with_estimated_best(p: dict[str, Path]):
        add_branch(p, {"root_candidate": "pp", "reached_plies": 0,
                       "branch_stop_reason": "kInsufficientEvidence", "line": [["B", "pp"]]})
    tmpl_case("P0-INSUFFICIENT-BRANCH-WITH-ESTIMATED-RESULT", "P0-3/K6", "证据不足分支不得支撑已定性估计主推荐", 2, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), insufficient_with_estimated_best)

    def insufficient_with_rule_proof(p: dict[str, Path]):
        add_branch(p, {"root_candidate": "pp", "reached_plies": 0,
                       "branch_stop_reason": "kInsufficientEvidence", "line": [["B", "pp"]]})
        mutate_first_trace(p, lambda t: t.update(evidence_level="kRuleProven"))
        lines = p["traces"].read_bytes().splitlines(keepends=True)
        trace = json.loads(lines[0])
        trace["best_moves"][0]["evidence_level"] = "kRuleProven"
        trace["best_moves"][0]["proof_or_probe_source"] = "benson_original_board"
        lines[0] = bc.dump_json_line(trace)
        p["traces"].write_bytes(b"".join(lines))
        summaries = p["summary"].read_bytes().splitlines(keepends=True)
        summary = json.loads(summaries[0])
        summary["evidence_level"] = "kRuleProven"
        summaries[0] = bc.dump_json_line(summary)
        p["summary"].write_bytes(b"".join(summaries))
    tmpl_case("P0-INSUFFICIENT-BRANCH-INDEPENDENT-RULE-PROOF-OK", "P0-3/K5", "证据不足不妨碍另有独立规则证明的正向对照", 0, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), insufficient_with_rule_proof,
              allow_synthetic_rule_proof=True)

    def batch_equal_start_with_positive_samples(p: dict[str, Path]):
        metrics = read_json(p["metrics"])
        metrics["finished_utc"] = metrics["started_utc"]
        write_json(p["metrics"], metrics)
    tmpl_case("F-METRICS-EQUAL-START-POSITIVE-SAMPLES", "K4/L3", "批次起止相同但含后续正耗时样本，退出 2", 2, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), batch_equal_start_with_positive_samples)

    def batch_sample_after_finish(p: dict[str, Path]):
        metrics = read_json(p["metrics"])
        metrics["finished_utc"] = "2026-01-01T00:00:00.050Z"
        write_json(p["metrics"], metrics)
    tmpl_case("F-METRICS-SAMPLE-AFTER-FINISH", "K4/L3", "逐题 complete_utc 晚于批次 finished_utc，退出 2", 2, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), batch_sample_after_finish)

    def batch_sample_before_start(p: dict[str, Path]):
        metrics = read_json(p["metrics"])
        metrics["started_utc"] = "2026-01-01T00:00:01.000Z"
        write_json(p["metrics"], metrics)
    tmpl_case("F-METRICS-SAMPLE-BEFORE-START", "K4/L3", "逐题 submit_utc 早于批次 started_utc，退出 2", 2, t_ok,
              ("--enforce-l2-gates", "--enforce-l3-gates"), batch_sample_before_start)

    def batch_zero_duration_valid(p: dict[str, Path]):
        metrics = read_json(p["metrics"])
        instant = "2026-01-01T00:00:00.000Z"
        metrics["started_utc"] = instant
        metrics["finished_utc"] = instant
        for sample in metrics["problems"]:
            sample["wall_ms"] = 0
            sample["submit_utc"] = instant
            sample["complete_utc"] = instant
        write_json(p["metrics"], metrics)
    tmpl_case("F-METRICS-ZERO-DURATION-VALID", "K4/L3", "全部样本与批次均为零耗时的合法正向对照", 0, t_ok,
              ("--enforce-l2-gates",), batch_zero_duration_valid)

    return specs


# ---- T0.4/T0.5/T0.6 synthetic dataset assets and CLI cases -----------------------------------------
def fast_legal_move(pos: bc.Position) -> str:
    for r in range(19):
        for c in range(19):
            if (r, c) in (pos.black | pos.white):
                continue
            mv = bc.coord_to_sgf(r, c)
            try:
                bc.replay_move(pos, {(frozenset(pos.black), frozenset(pos.white))}, pos.to_play, mv)
                return mv
            except bc.DataError:
                continue
    return "pass"


def build_t06_assets(root: Path) -> dict[str, Any]:
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)
    rng = random.Random(20261226)
    used_iso: set[str] = set()
    all_points = [(r, c) for r in range(19) for c in range(19)]

    def make_records(count: int, prefix: str) -> list[dict[str, Any]]:
        out: list[dict[str, Any]] = []
        attempts = 0
        while len(out) < count:
            attempts += 1
            if attempts > count * 200:
                raise RuntimeError("failed to generate enough distinct isomorphism classes")
            k_b = rng.choice((2, 3, 4, 5))
            k_w = rng.choice((1, 2, 3))
            pts = rng.sample(all_points, k_b + k_w)
            b, w = set(pts[:k_b]), set(pts[k_b:])
            to_play = "B" if rng.random() < 0.5 else "W"
            sgf = (f"(;FF[4]GM[1]SZ[19]PL[{to_play}]"
                   f"AB{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in sorted(b))}"
                   f"AW{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in sorted(w))})")
            pid = f"{prefix}_{len(out):03d}"
            rec = {"problem_id": pid, "sgf": sgf, "history_origin": "kSetupPosition",
                   "target_coord": bc.coord_to_sgf(*sorted(b)[0])}
            view = bc.problem_view(rec)
            iso_k, _layout = bc.problem_keys(view)
            if iso_k in used_iso:
                continue
            used_iso.add(iso_k)
            out.append(rec)
        return out

    tune = make_records(200, "tune")
    blind = make_records(500, "blind")
    tune_budgets = [32] * 200
    for i, rec in enumerate(tune):
        rec["budget"] = {"total_query_budget": tune_budgets[i]}

    blind_specs = [("basic_life_kill", 200, 32), ("ko_seki", 100, 32), ("sente_score", 80, 32), ("advanced", 120, 64)]
    blind_entries: list[dict[str, Any]] = []
    bi = 0
    for group, count, budget in blind_specs:
        for j in range(count):
            rec = blind[bi]
            bi += 1
            rec["budget"] = {"total_query_budget": budget}
            mv = fast_legal_move(bc.problem_view(rec).position)
            blind_entries.append({
                "problem_id": rec["problem_id"], "group": group, "rank": "3d", "source": {"name": "t06-synthetic"},
                "classification_reason": "synthetic", "history_origin_review": "synthetic setup",
                "accepted_first_moves": [{"move": mv, "defender_status": "kDead", "sente": True, "score_order": 1}],
            })
    tune_entries = []
    for rec in tune:
        mv = fast_legal_move(bc.problem_view(rec).position)
        tune_entries.append({
            "problem_id": rec["problem_id"], "group": "basic_life_kill", "rank": "5d", "source": {"name": "t06-synthetic"},
            "classification_reason": "synthetic", "history_origin_review": "synthetic setup",
            "accepted_first_moves": [{"move": mv, "defender_status": "kDead"}],
        })
    extra = make_records(4, "wp4case")
    for i, rec in enumerate(extra):
        ok = i < 3
        rec["purpose"] = "synthetic rehearsal"
        rec["expected"] = ({"framing_supported": True} if ok else
                           {"framing_supported": False, "framing_error": "kRoiTooLarge"})

    version = "t06-synthetic-v1"
    paths = {
        "tune": root / "tune_200.jsonl",
        "blind": root / "blind_500.jsonl",
        "extra": root / "wp4_standalone_cases.jsonl",
        "tune_catalog": root / "tune_200_catalog.json",
        "blind_catalog": root / "blind_500_catalog.json",
    }
    write_jsonl(paths["tune"], tune)
    write_jsonl(paths["blind"], blind)
    write_jsonl(paths["extra"], extra)
    write_json(paths["tune_catalog"], {"schema_version": 1, "dataset": "tune_200", "dataset_version": version,
                                     "usage_scope": "synthetic tool rehearsal only", "input_file": paths["tune"].name,
                                     "problems": tune_entries})
    write_json(paths["blind_catalog"], {"schema_version": 1, "dataset": "blind_500", "dataset_version": version,
                                      "usage_scope": "synthetic tool rehearsal only", "input_file": paths["blind"].name,
                                      "problems": blind_entries})
    return {**paths, "tune_records": tune, "blind_records": blind, "extra_records": extra,
            "tune_catalog_obj": read_json(paths["tune_catalog"]), "blind_catalog_obj": read_json(paths["blind_catalog"]),
            "version": version}


def build_dataset_iso_specs(assets: dict[str, Any]) -> tuple[list[dict[str, Any]], dict[str, Any]]:
    specs: list[dict[str, Any]] = []

    def add(cid: str, audit: str, group: str, desc: str, expected: int, fn) -> None:
        specs.append({"id": cid, "audit": audit, "group": group, "description": desc,
                      "expected_exit": expected, "run": fn, "harness": "subprocess_or_lib"})

    # ---- validate_dataset CLI subprocess cases ----
    def v_args(inp: Path, *extra: str) -> list[str]:
        return ["--input", str(inp), "--schema", str(bc.SCHEMA_DIR / "problem_jsonl.schema.json"), *extra]

    def v_simple(cid: str, desc: str, expected: int, mutate=None, extra: tuple[str, ...] = ()) -> None:
        def fn(d: Path):
            c = SmallCase(d)
            if mutate:
                mutate(c)
            code, text = run_py_script("validate_dataset.py", v_args(c.input, *extra))
            return code, text, []
        add(cid, "T0.3/T0.4", "数据集校验脚本", desc, expected, fn)

    def v_ok(d: Path):
        c = SmallCase(d)
        code, text = run_py_script("validate_dataset.py", v_args(c.input, "--expected-count", "4",
                                                                 "--catalog", str(c.catalog), "--check-intra-dedup"))
        return code, text, []
    add("VD-OK-WITH-CATALOG", "T0.3", "数据集校验脚本", "合法 4 题带 catalog 与集内同构去重通过", 0, v_ok)

    def m_dup(c: SmallCase):
        c.records[1]["problem_id"] = c.records[0]["problem_id"]
        write_jsonl(c.input, c.records)
    v_simple("VD-DUP-ID", "集内重复 problem_id 返回校验失败 1", 1, m_dup)

    def m_float_budget(c: SmallCase):
        write_jsonl(c.input, c.records)
        raw = c.input.read_bytes().decode("utf-8").replace('"total_query_budget":32', '"total_query_budget":32.0', 1)
        c.input.write_bytes(raw.encode("utf-8"))
    v_simple("VD-BUDGET-32DOT0-LITERAL", "预算写 32.0 小数字面量即使数值为整数也拒收", 1, m_float_budget)

    def m_fraction_budget(c: SmallCase):
        c.records[0]["budget"]["total_query_budget"] = 32.5
        write_jsonl(c.input, c.records)
    v_simple("VD-BUDGET-32DOT5", "预算写 32.5 小数被 Schema 拒收", 1, m_fraction_budget)

    def m_non19(c: SmallCase):
        c.records[0]["sgf"] = "(;FF[4]GM[1]SZ[9]PL[B]AB[aa][bb])"
        write_jsonl(c.input, c.records)
    v_simple("VD-NON19-SGF", "非 19 路（SZ[9]）题面在数据集校验中拒收", 1, m_non19)

    def m_bad_hist_replay(c: SmallCase):
        c.records[1] = {"problem_id": "p1", "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[cc])",
                        "history_origin": "kGameHistory", "history_base_board": "(;FF[4]GM[1]SZ[19]PL[B])",
                        "pre_moves": [["B", "pp"], ["W", "qq"]], "budget": {"total_query_budget": 32}}
        write_jsonl(c.input, c.records)
    v_simple("VD-UNREPLAYABLE-HISTORY", "kGameHistory pre_moves 重放终盘与 sgf 不一致返回校验失败 1（不抛栈）", 1, m_bad_hist_replay)

    def m_reg_pos_with_err(c: SmallCase):
        c.records[0]["purpose"] = "pos"
        c.records[0]["expected"] = {"framing_supported": True, "framing_error": "kRoiTooLarge"}
        c.records = c.records[:1]
        write_jsonl(c.input, c.records)
    v_simple("VD-REG-POS-ERROR-CODE-REJECTED", "构框正例却填非 null framing_error 被收紧后的 Schema 拒绝", 1, m_reg_pos_with_err,
             ("--expected-framing-positive-count", "1"))

    def m_reg_neg_null_err(c: SmallCase):
        c.records[0]["purpose"] = "neg"
        c.records[0]["expected"] = {"framing_supported": False, "framing_error": None}
        c.records = c.records[:1]
        write_jsonl(c.input, c.records)
    v_simple("VD-REG-NEG-NULL-ERROR-REJECTED", "构框反例 framing_error 为 null 未给具体错误码被 Schema 拒绝", 1, m_reg_neg_null_err,
             ("--expected-framing-positive-count", "1"))

    def m_pos_coverage_ok(d: Path):
        recs = []
        for i, pt in enumerate(((0, 0), (0, 8), (9, 9))):
            tc = bc.coord_to_sgf(*pt)
            recs.append({"problem_id": f"pos{i}", "sgf": sb.SMALL_U_SGF, "history_origin": "kSetupPosition",
                         "target_coord": tc, "purpose": "pos",
                         "expected": {"framing_supported": True}})
        inp = d / "wp4_standalone_cases.jsonl"
        write_jsonl(inp, recs)
        return run_py_script("validate_dataset.py", v_args(inp, "--expected-framing-positive-count", "3",
                                                           "--require-position-coverage", "--check-intra-dedup")) + ([],)
    add("VD-POS-CORNER-EDGE-CENTER-OK", "T0.4/D3", "数据集校验脚本", "构框正例角/边/中腹三类齐全时 --require-position-coverage 通过", 0, m_pos_coverage_ok)

    def m_pos_coverage_miss(d: Path):
        recs = []
        for i, pt in enumerate(((0, 0), (0, 2), (2, 0))):
            tc = bc.coord_to_sgf(*pt)
            recs.append({"problem_id": f"pos{i}", "sgf": sb.SMALL_U_SGF, "history_origin": "kSetupPosition",
                         "target_coord": tc, "purpose": "pos",
                         "expected": {"framing_supported": True}})
        inp = d / "wp4_standalone_cases.jsonl"
        write_jsonl(inp, recs)
        code, text = run_py_script("validate_dataset.py", v_args(inp, "--expected-framing-positive-count", "3",
                                                                "--require-position-coverage", "--check-intra-dedup"))
        extra = [] if "must cover corner, edge and center" in text else ["expected position coverage error message"]
        return code, text, extra
    add("VD-POS-ALL-CORNER-REFUSED", "D3/T0.4", "数据集校验脚本", "3 道构框正例全在角部时 --require-position-coverage 明确拒绝", 1, m_pos_coverage_miss)

    def m_report_overwrite(d: Path):
        c = SmallCase(d)
        before = c.input.read_bytes()
        code, text = run_py_script("validate_dataset.py", v_args(c.input, "--report", str(c.input)))
        extra = [] if c.input.read_bytes() == before else ["input overwritten by validate_dataset --report!"]
        return code, text, extra
    add("VD-REPORT-OVERWRITE-INPUT", "E2", "数据集校验脚本", "validate_dataset --report 指向输入文件被拒（退出 2）且输入不变", 2, m_report_overwrite)

    def m_split_budget_wrong(d: Path):
        c = SmallCase(d)
        recs = c.records  # groups basic, ko_seki, sente_score, advanced each once
        recs[3]["budget"]["total_query_budget"] = 32  # advanced must be 64
        write_jsonl(c.input, recs)
        cat = dict(c.catalog_obj, dataset="blind")
        cat_path = d / "blind_catalog.json"
        write_json(cat_path, cat)
        inp2 = d / "blind.jsonl"
        write_jsonl(inp2, recs)
        code, text = run_py_script("validate_dataset.py", v_args(inp2, "--catalog", str(cat_path),
                                                                "--check-split", "1,1,1,1"))
        return code, text, []
    add("VD-SPLIT-BUDGET-ADV32", "T0.5", "数据集校验脚本", "--check-split 下 advanced 组预算非显式 64 校验失败 1", 1, m_split_budget_wrong)

    def m_split_without_catalog(d: Path):
        c = SmallCase(d)
        code, text = run_py_script("validate_dataset.py", ["--input", str(c.input), "--check-split", "1,1,1,1"])
        return code, text, []
    add("VD-SPLIT-NO-CATALOG-USAGE2", "T0.5", "数据集校验脚本", "--check-split 未传 --catalog 属用法错误退出 2", 2, m_split_without_catalog)

    # Full synthetic T0.4/T0.5 file validations (shared assets, run in isolated copies).
    def copy_assets(d: Path) -> dict[str, Path]:
        d.mkdir(parents=True, exist_ok=True)
        out = {}
        for key in ("tune", "blind", "extra", "tune_catalog", "blind_catalog"):
            target = d / assets[key].name
            shutil.copyfile(assets[key], target)
            out[key] = target
        return out

    def t04_tune_ok(d: Path):
        p = copy_assets(d)
        return (*run_py_script("validate_dataset.py", [
            "--input", str(p["tune"]), "--expected-count", "200",
            "--schema", str(bc.SCHEMA_DIR / "problem_jsonl.schema.json"), "--check-intra-dedup"]), [])
    add("T04-SYNTH-TUNE-200-CMD", "T0.4", "T0.4/T0.5 合成排练", "合成 tune_200 执行 T0.4 validate_dataset 命令（200 题、集内同构 0）通过", 0, t04_tune_ok)

    def t05_blind_ok(d: Path):
        p = copy_assets(d)
        code, text = run_py_script("validate_dataset.py", [
            "--input", str(p["blind"]), "--expected-count", "500", "--catalog", str(p["blind_catalog"]),
            "--schema", str(bc.SCHEMA_DIR / "problem_jsonl.schema.json"), "--check-intra-dedup",
            "--check-split", "200,100,80,120"])
        return code, text, []
    add("T05-SYNTH-BLIND-500-CMD", "T0.5", "T0.4/T0.5 合成排练", "合成 blind_500 执行 T0.5 validate_dataset 命令（200/100/80/120、32/64 预算、集内去重）通过", 0, t05_blind_ok)

    def t05_blind_budget_tamper(d: Path):
        p = copy_assets(d)
        rows = read_jsonl(p["blind"])
        rows[0]["budget"]["total_query_budget"] = 64
        write_jsonl(p["blind"], rows)
        return (*run_py_script("validate_dataset.py", [
            "--input", str(p["blind"]), "--expected-count", "500", "--catalog", str(p["blind_catalog"]),
            "--schema", str(bc.SCHEMA_DIR / "problem_jsonl.schema.json"), "--check-split", "200,100,80,120"]), [])
    add("T05-SYNTH-CORE-BUDGET-TAMPER", "T0.5/K4", "T0.4/T0.5 合成排练", "合成 blind_500 改一道核心题为 64 预算后 T0.5 门禁退出 1", 1, t05_blind_budget_tamper)

    # ---- check_isomorphism_disjoint CLI cases ----
    def write_pair(d: Path, tune_rows: list[dict[str, Any]], blind_rows: list[dict[str, Any]], *extra: str) -> tuple[int, str]:
        t, b = d / "t.jsonl", d / "b.jsonl"
        write_jsonl(t, tune_rows)
        write_jsonl(b, blind_rows)
        return run_py_script("check_isomorphism_disjoint.py",
                             ["--tune", str(t), "--blind", str(b), "--report", str(d / "iso.json"), *extra])

    black0 = [(0, 2), (1, 2), (2, 2), (0, 3), (2, 3), (1, 3)]
    white0 = [(0, 0), (1, 0), (2, 0), (0, 1)]

    def rec_shape(pid: str, b: list[tuple[int, int]], w: list[tuple[int, int]], to_play: str = "B", **kw: Any) -> dict[str, Any]:
        sgf = (f"(;FF[4]GM[1]SZ[19]PL[{to_play}]"
               f"AB{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in b)}"
               f"AW{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in w)})")
        return {"problem_id": pid, "sgf": sgf, "history_origin": "kSetupPosition", **kw}

    def iso_rot_ok(d: Path):
        tfm = bc.d4_transforms()[2]  # rot180
        rb = [tfm(r, c) for r, c in black0]
        rw = [tfm(r, c) for r, c in white0]
        code, text = write_pair(d, [rec_shape("a", black0, white0)], [rec_shape("b", rb, rw)])
        doc = read_json(d / "iso.json")
        extra = [] if doc["cross_set_collisions"] else ["cross_set_collisions empty in report"]
        return code, text, extra
    add("ISO-ROT180-CROSS-CAUGHT", "T0.6/E4", "同构去重脚本", "跨集 rot180 变体被 D4 规范化判碰撞退出 1", 1, iso_rot_ok)

    def iso_swap_ok(d: Path):
        code, text = write_pair(d, [rec_shape("a", black0, white0, "B")], [rec_shape("b", white0, black0, "W")])
        return code, text, []
    add("ISO-COLOR-SWAP-CAUGHT", "T0.6/D10", "同构去重脚本", "黑白棋子与行棋方同时互换跨集判同构碰撞退出 1", 1, iso_swap_ok)

    def iso_same_chain_diff_zone(d: Path):
        b = [(1, 1), (1, 2), (2, 1), (2, 2)]
        w = [(5, 5)]
        a = rec_shape("a", b, w, "B", target_coord="bb")
        brec = rec_shape("b", b, w, "B", target_coord="bc")
        code, text = write_pair(d, [a], [brec])
        return code, text, []
    add("ISO-WHOLE-CHAIN-TARGET", "D10/K6", "同构去重脚本", "同棋串不同 target_coord/部分 target_zone 按整串目标归一判碰撞退出 1", 1, iso_same_chain_diff_zone)

    def iso_diff_target_near(d: Path):
        b = [(0, 0), (5, 5), (8, 8)]
        w = [(12, 12)]
        a = rec_shape("a", b, w, "B", target_coord=bc.coord_to_sgf(0, 0))
        brec = rec_shape("b", b, w, "B", target_coord=bc.coord_to_sgf(5, 5))
        code, text = write_pair(d, [a], [brec])
        doc = read_json(d / "iso.json")
        extra = [] if doc["layout_only_near_duplicates"] and not doc["cross_set_collisions"] else ["expected layout near duplicate note only"]
        return code, text, extra
    add("ISO-SAME-LAYOUT-DIFF-TARGET-NEAR", "D10", "同构去重脚本", "同布局不同目标棋串：不冒充同构碰撞（退出 0）但列入 layout_only_near_duplicates 审查", 0, iso_diff_target_near)

    def iso_trans(d: Path):
        b = [(8, 8), (9, 8), (10, 8)]
        w = [(8, 9)]
        b2 = [(r + 1, c + 2) for r, c in b]
        w2 = [(r + 1, c + 2) for r, c in w]
        code, text = write_pair(d, [rec_shape("a", b, w)], [rec_shape("b", b2, w2)])
        doc = read_json(d / "iso.json")
        extra = [] if doc["translation_near_duplicates"] and not doc["cross_set_collisions"] else ["translation near duplicate missing"]
        return code, text, extra
    add("ISO-TRANSLATION-REVIEW-CLUE", "D10", "同构去重脚本", "纯平移近重复只作审查线索记入 translation_near_duplicates（不因平移误判碰撞）", 0, iso_trans)

    def iso_intra_cross_scope(d: Path):
        f1, f2 = d / "f1.jsonl", d / "f2.jsonl"
        write_jsonl(f1, [rec_shape("a", black0, white0)])
        write_jsonl(f2, [rec_shape("b", black0, white0)])
        code, text = run_py_script("check_isomorphism_disjoint.py", ["--intra", str(f1), "--intra", str(f2)])
        return code, text, []
    add("ISO-INTRA-FILES-NO-CROSS-CHECK", "T0.4", "同构去重脚本", "两个 --intra 文件只各自查集内重复，跨文件同形不判碰撞（退出 0）", 0, iso_intra_cross_scope)

    def iso_intra_self_collision(d: Path):
        f1 = d / "f1.jsonl"
        tfm = bc.d4_transforms()[1]
        rb = [tfm(r, c) for r, c in black0]
        rw = [tfm(r, c) for r, c in white0]
        write_jsonl(f1, [rec_shape("a", black0, white0), rec_shape("b", rb, rw)])
        return (*run_py_script("check_isomorphism_disjoint.py", ["--intra", str(f1)]), [])
    add("ISO-INTRA-SELF-COLLISION", "T0.4", "同构去重脚本", "--intra 单文件内部旋转同构被判碰撞退出 1", 1, iso_intra_self_collision)

    def iso_bad_history_exit2(d: Path):
        t = d / "bad.jsonl"
        write_jsonl(t, [{"problem_id": "h", "sgf": "(;SZ[19]PL[B]AB[cc])", "history_origin": "kGameHistory",
                         "history_base_board": "(;SZ[19]PL[B])", "pre_moves": [["B", "pp"], ["W", "qq"]]}])
        return (*run_py_script("check_isomorphism_disjoint.py", ["--intra", str(t)]), [])
    add("ISO-UNREPLAYABLE-HISTORY-EXIT2", "K6/E3", "同构去重脚本", "去重输入含不可重放 pre_moves 时按输入错误退出 2（不误报同构碰撞 1）", 2, iso_bad_history_exit2)

    # ---- T0.6 freeze rehearsal with real 200/500 group catalogs ----
    def t06_freeze_ok(d: Path):
        p = copy_assets(d)
        report_path = d / "dataset_disjoint_audit.json"
        argv = ["--tune", str(p["tune"]), "--blind", str(p["blind"]), "--extra", str(p["extra"]),
                "--tune-catalog", str(p["tune_catalog"]), "--blind-catalog", str(p["blind_catalog"]),
                "--report", str(report_path)]
        code, text = run_py_script("check_isomorphism_disjoint.py", argv)
        extra: list[str] = []
        sums_path = d / "SHA256SUMS"
        if code == 0:
            names = ["tune_200.jsonl", "tune_200_catalog.json", "blind_500.jsonl", "blind_500_catalog.json",
                     "wp4_standalone_cases.jsonl"]
            sums_text = "".join(f"{bc.sha256_file(d / n)}  {n}\n" for n in names)
            sums_path.write_bytes(sums_text.encode("utf-8"))
            ok, probs = reb.verify_sha256sums(sums_path, [d / n for n in names])
            if not ok:
                extra.append(f"SHA256SUMS verify failed after clean freeze: {probs}")
        doc = read_json(report_path) if report_path.is_file() else {}
        if doc.get("dataset_version") != assets["version"]:
            extra.append("audit report missing dataset_version binding")
        if sums_path.exists() and code != 0:
            extra.append("SHA256SUMS exists on failed freeze")
        return code, text, extra
    add("T06-SYNTH-FREEZE-OK-AND-SUMS", "T0.6/E4", "T0.6 合成冻结排练", "合成三集跨集同构 0 + 双 catalog 版本/ID/金标合法性核验通过后写 SHA256SUMS 且自验通过", 0, t06_freeze_ok)

    def t06_cross_collision_blocks(d: Path):
        p = copy_assets(d)
        # Replace one blind record with a rotated clone of tune[0] while keeping its problem_id and a legal gold label.
        tune0 = read_jsonl(p["tune"])[0]
        v0 = bc.problem_view(tune0)
        tfm = bc.d4_transforms()[1]
        rb = [tfm(r, c) for r, c in sorted(v0.position.black)]
        rw = [tfm(r, c) for r, c in sorted(v0.position.white)]
        tpts = [tfm(*v0.target_coord)] if v0.target_coord else []
        sgf = (f"(;FF[4]GM[1]SZ[19]PL[{v0.position.to_play}]"
               f"AB{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in rb)}"
               f"AW{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in rw)})")
        brows = read_jsonl(p["blind"])
        victim_pid = brows[0]["problem_id"]
        brows[0] = {"problem_id": victim_pid, "sgf": sgf, "history_origin": "kSetupPosition",
                    "target_coord": bc.coord_to_sgf(*tpts[0]) if tpts else None,
                    "budget": dict(brows[0]["budget"])}
        if brows[0]["target_coord"] is None:
            del brows[0]["target_coord"]
        write_jsonl(p["blind"], brows)
        bcat = read_json(p["blind_catalog"])
        new_view = bc.problem_view(brows[0])
        legal_mv = fast_legal_move(new_view.position)
        bcat["problems"][0]["accepted_first_moves"] = [{"move": legal_mv, "defender_status": "kDead",
                                                        "sente": True, "score_order": 1}]
        write_json(p["blind_catalog"], bcat)
        report_path = d / "dataset_disjoint_audit.json"
        code, text = run_py_script("check_isomorphism_disjoint.py", [
            "--tune", str(p["tune"]), "--blind", str(p["blind"]), "--extra", str(p["extra"]),
            "--tune-catalog", str(p["tune_catalog"]), "--blind-catalog", str(p["blind_catalog"]),
            "--report", str(report_path)])
        doc = read_json(report_path) if report_path.is_file() else {}
        extra = []
        if code == 1 and not doc.get("cross_set_collisions"):
            extra.append("exit 1 but report lacks cross_set_collisions")
        if (d / "SHA256SUMS").exists():
            extra.append("SHA256SUMS must never be produced by the checker on failure")
        return code, text, extra
    add("T06-CROSS-COLLISION-BLOCKS-FREEZE", "T0.6/E4", "T0.6 合成冻结排练", "盲集替换一手为调参题旋转同构（ID/数量/金标合法）仍被跨集碰撞拦截返回 1 且不产 SHA256SUMS", 1, t06_cross_collision_blocks)

    def t06_version_mismatch(d: Path):
        p = copy_assets(d)
        bcat = read_json(p["blind_catalog"])
        bcat["dataset_version"] = "different-version"
        write_json(p["blind_catalog"], bcat)
        return (*run_py_script("check_isomorphism_disjoint.py", [
            "--tune", str(p["tune"]), "--blind", str(p["blind"]),
            "--tune-catalog", str(p["tune_catalog"]), "--blind-catalog", str(p["blind_catalog"])]), [])
    add("T06-CATALOG-VERSION-MISMATCH-EXIT2", "T0.6/E4", "T0.6 合成冻结排练", "tune 与 blind catalog 的 dataset_version 不同被拒退出 2", 2, t06_version_mismatch)

    def t06_single_catalog_exit2(d: Path):
        p = copy_assets(d)
        return (*run_py_script("check_isomorphism_disjoint.py", [
            "--tune", str(p["tune"]), "--tune-catalog", str(p["tune_catalog"])]), [])
    add("T06-SINGLE-CATALOG-INCOMPLETE-EXIT2", "T0.6", "T0.6 合成冻结排练", "只传 --tune-catalog 未组成 tune/blind 成对清单退出 2", 2, t06_single_catalog_exit2)

    def t06_catalog_gold_illegal_exit2(d: Path):
        p = copy_assets(d)
        bcat = read_json(p["blind_catalog"])
        first_rec = read_jsonl(p["blind"])[0]
        view = bc.problem_view(first_rec)
        occupied_coord = bc.coord_to_sgf(*sorted(view.position.black)[0])
        bcat["problems"][0]["accepted_first_moves"][0]["move"] = occupied_coord
        write_json(p["blind_catalog"], bcat)
        return (*run_py_script("check_isomorphism_disjoint.py", [
            "--tune", str(p["tune"]), "--blind", str(p["blind"]),
            "--tune-catalog", str(p["tune_catalog"]), "--blind-catalog", str(p["blind_catalog"])]), [])
    add("T06-CATALOG-ILLEGAL-GOLD-MOVE-EXIT2", "T0.6/K5", "T0.6 合成冻结排练", "冻结 catalog 金标首手落在原盘已有子点被读回拒绝退出 2", 2, t06_catalog_gold_illegal_exit2)

    def t06_freeze_sums_tamper_runner(d: Path):
        # Positive freeze then one byte tamper -> runner --sha256sums preflight rejects with exit 3.
        p = copy_assets(d)
        names = [p["tune"].name, p["blind"].name, p["extra"].name, p["tune_catalog"].name, p["blind_catalog"].name]
        sums = d / "SHA256SUMS"
        sums.write_bytes("".join(f"{bc.sha256_file(d / n)}  {n}\n" for n in names).encode("utf-8"))
        raw = p["tune"].read_bytes()
        p["tune"].write_bytes(raw + b"\n")  # trailing blank line also byte-tamper; hash differs regardless
        manifest_path = d / "m.json"
        write_json(manifest_path, make_manifest(reb.detect_os(), False))
        fake = d / "fake.py"
        fake.write_bytes(FAKE_CLI.encode("utf-8"))
        argv = ["--eval-bin", sys.executable, "--eval-pre-arg", str(fake), "--manifest", str(manifest_path),
                "--input", str(p["tune"]), "--sha256sums", str(sums)]
        code, text = run_py_script("run_eval_batch.py", argv)
        return code, text, []
    add("T06-SHA256SUMS-TAMPER-RUNNER-EXIT3", "T0.6/K4", "T0.6 合成冻结排练", "冻结后改动任一入列文件字节，运行器 --sha256sums 预检退出 3 拒跑", 3, t06_freeze_sums_tamper_runner)

    def iso_seen_layout_hash_blocks(d: Path):
        b = [(8, 8), (9, 8), (10, 8)]
        w = [(12, 12), (14, 14)]
        r1 = rec_shape("sa", b, w, "B", target_coord=bc.coord_to_sgf(8, 8))
        r2 = rec_shape("sb", b, w, "B", target_coord=bc.coord_to_sgf(12, 12))
        view1 = bc.problem_view(r1)
        lk_sha = bc.sha256_bytes(bc.problem_keys(view1)[1].encode("utf-8"))
        sf = d / "seen_hashes.txt"
        sf.write_bytes((lk_sha + "\n").encode("utf-8"))
        t, bl, rep = d / "t.jsonl", d / "b.jsonl", d / "audit.json"
        write_jsonl(t, [r1])
        write_jsonl(bl, [r2])
        code_no, _t = run_py_script("check_isomorphism_disjoint.py", ["--tune", str(t), "--blind", str(bl)])
        code, text = run_py_script("check_isomorphism_disjoint.py",
                                   ["--tune", str(t), "--blind", str(bl), "--seen-layout-hashes", str(sf),
                                    "--report", str(rep)])
        doc = read_json(rep)
        extra = []
        if code_no != 0:
            extra.append(f"without seen filter expected exit 0, got {code_no}")
        if doc.get("cross_set_collisions") or not doc.get("seen_layout_hits"):
            extra.append("expected empty cross_set_collisions and non-empty seen_layout_hits")
        return code, text, extra
    add("ISO-SEEN-LAYOUT-HASH-BLOCKS-DIFF-TARGET", "D10/SEEN", "同构去重脚本",
        "同布局不同目标变体平时退出 0，但命中已见 layout_key 哈希排除表时退出 1 并单列 seen_layout_hits", 1, iso_seen_layout_hash_blocks)

    def iso_bad_seen_hash_file(d: Path):
        f1 = d / "a.jsonl"
        write_jsonl(f1, [rec_shape("x", black0, white0)])
        bad = d / "bad_hashes.txt"
        bad.write_bytes(b"zz-not-sha256\n")
        return (*run_py_script("check_isomorphism_disjoint.py",
                               ["--intra", str(f1), "--seen-layout-hashes", str(bad)]), [])
    add("ISO-SEEN-HASH-FILE-MALFORMED-EXIT2", "E3/D10", "同构去重脚本",
        "已见 layout_key 哈希排除文件含非法行时按输入错误退出 2", 2, iso_bad_seen_hash_file)

    def iso_seen_report_hardlink(d: Path):
        source = d / "input.jsonl"
        write_jsonl(source, [rec_shape("x", black0, white0)])
        seen = d / "seen.txt"
        seen.write_bytes(("0" * 64 + "\n").encode("utf-8"))
        report = d / "report.json"
        try:
            os.link(seen, report)
        except OSError as exc:
            return 2, f"hard link unavailable: {exc}", []
        before = seen.read_bytes()
        code, text = run_py_script("check_isomorphism_disjoint.py", [
            "--intra", str(source), "--seen-layout-hashes", str(seen), "--report", str(report)])
        return code, text, [] if seen.read_bytes() == before else ["seen exclusion file was overwritten"]
    add("P0-ISO-REPORT-SEEN-HASH-HARDLINK-EXIT2", "P0-2/D10", "同构去重脚本",
        "--report 与 --seen-layout-hashes 为硬链接时退出 2 且排除清单字节不变", 2, iso_seen_report_hardlink)

    def iso_anchor_zone_expansion(d: Path):
        b = [(3, 3), (3, 4), (10, 10)]
        w = [(15, 15)]
        a = rec_shape("a", b, w, target_coord="dd", target_zone=["dd"])
        expanded = rec_shape("b", b, w, target_coord="dd", target_zone=["dd", "kk"])
        code, text = write_pair(d, [a], [expanded])
        return code, text, []
    add("F1-EXPLICIT-ANCHOR-ZONE-EXPANSION-COLLIDES", "F1/D10", "同构去重脚本",
        "显式锚点相同而目标区域扩大到另一棋串仍按锚点整串判同构碰撞", 1, iso_anchor_zone_expansion)

    def iso_anchor_changes_between_two_chains(d: Path):
        b = [(3, 3), (3, 4), (10, 10)]
        w = [(15, 15)]
        a = rec_shape("a", b, w, target_coord="dd", target_zone=["dd", "kk"])
        other = rec_shape("b", b, w, target_coord="kk", target_zone=["dd", "kk"])
        code, text = write_pair(d, [a], [other])
        doc = read_json(d / "iso.json")
        return code, text, [] if doc.get("layout_only_near_duplicates") else ["same-layout review clue missing"]
    add("F1-EXPLICIT-ANCHOR-TWO-CHAINS-NOT-COLLISION", "F1/D10", "同构去重脚本",
        "相同双串区域改换锚点到另一棋串不得误判同构；保留同布局审查线索", 0, iso_anchor_changes_between_two_chains)

    def iso_explicit_empty_seen_file(d: Path):
        source = d / "input.jsonl"
        write_jsonl(source, [rec_shape("x", black0, white0)])
        for name, content in (("empty.txt", ""), ("comments.txt", "# comment only\n"), ("empty.json", "[]")):
            seen = d / name
            seen.write_bytes(content.encode("utf-8"))
            code, text = run_py_script("check_isomorphism_disjoint.py", [
                "--intra", str(source), "--seen-layout-hashes", str(seen)])
            if code != 2:
                return code, text, [f"explicit empty seen file accepted: {name}"]
        code, text = run_py_script("check_isomorphism_disjoint.py", ["--intra", str(source)])
        if code != 0:
            return code, text, ["omitted seen file must remain valid"]
        return 2, text + "\nall explicit empty lists rejected; omitted list accepted", []
    add("P1-EXPLICIT-EMPTY-SEEN-FILE-REJECTED", "P1/SEEN", "同构去重脚本",
        "显式空文件、纯注释文件或 JSON 空数组的已见清单退出 2；省略清单仍有效", 2, iso_explicit_empty_seen_file)

    return specs, {}


# ---- matrix driver, Markdown and CLI ---------------------------------------------------------------
def _tool_hashes() -> dict[str, str]:
    files = [SCRIPT_DIR / name for name in (
        "bench_common.py", "score_benchmark.py", "run_eval_batch.py", "validate_dataset.py",
        "check_isomorphism_disjoint.py", "verify_eval_output.py", "jsonschema_lite.py",
        "manifest_tool.py", "trace_factory.py", "counterexample_matrix.py",
    )] + sorted((SCRIPT_DIR.parent / "schemas").glob("*.json"))
    return {str(p.relative_to(SCRIPT_DIR.parent.parent)): bc.sha256_file(p) for p in files if p.is_file()}


def _git_head() -> str:
    repo = SCRIPT_DIR.parents[1]
    try:
        proc = subprocess.run(["git", "rev-parse", "HEAD"], cwd=str(repo), capture_output=True, text=True, timeout=15)
        return proc.stdout.strip() if proc.returncode == 0 else "unknown"
    except (OSError, subprocess.TimeoutExpired):
        return "unknown"


def run_matrix(work_dir: str | Path | None = None) -> dict[str, Any]:
    import tempfile
    cleanup_root: Path | None = None
    if work_dir is None:
        root = Path(tempfile.mkdtemp(prefix="t82-matrix-"))
        cleanup_root = root
    else:
        root = Path(work_dir).resolve()
        root.mkdir(parents=True, exist_ok=True)
    try:
        templates_root = root / "_templates"
        if templates_root.exists():
            shutil.rmtree(templates_root)
        t06_assets = build_t06_assets(root / "_t06_assets")
        scorer_specs = build_scorer_specs(templates_root)
        specs = build_runner_specs() + scorer_specs + build_dataset_iso_specs(t06_assets)[0]

        results: list[dict[str, Any]] = []
        cases_root = root / "cases"
        cases_root.mkdir(exist_ok=True)
        for index, spec in enumerate(specs, 1):
            case_dir = cases_root / f"{index:03d}_{spec['id']}"
            if case_dir.exists():
                shutil.rmtree(case_dir)
            case_dir.mkdir(parents=True)
            t0 = time.monotonic()
            try:
                code, text, extra = spec["run"](case_dir)
                actual: int | str = code
            except Exception as exc:  # noqa: BLE001 - matrix records unexpected exceptions as mismatches
                import traceback
                actual = "EXCEPTION"
                text = f"{type(exc).__name__}: {exc}\n" + traceback.format_exc(limit=4)
                extra = [f"unexpected exception {type(exc).__name__}: {exc}"]
            duration_ms = round((time.monotonic() - t0) * 1000, 1)
            extra_text = ("\n[post-check failures] " + " | ".join(extra)) if extra else ""
            full_evidence = text + extra_text
            (case_dir / "case_result.log").write_bytes(full_evidence.encode("utf-8", errors="replace"))
            expected = spec["expected_exit"]
            matched = (actual == expected) and not extra
            results.append({
                "index": index, "id": spec["id"], "group": spec["group"], "audit": spec["audit"],
                "description": spec["description"], "expected_exit": expected, "actual_exit": actual,
                "matched": matched, "post_check_failures": extra, "duration_ms": duration_ms,
                "stderr_excerpt": summary_tail(text, 800), "case_dir": str(case_dir),
                "case_log_sha256": bc.sha256_file(case_dir / "case_result.log"),
            })
        matched_count = sum(1 for r in results if r["matched"])
        mismatched_ids = [r["id"] for r in results if not r["matched"]]
        report = {
            "schema_version": 1,
            "scope": "synthetic_tool_counterexamples_only_no_formal_sampling",
            "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "baseline_git_head": _git_head(),
            "python": sys.version.split()[0], "platform": platform.platform(),
            "work_dir": str(root), "work_dir_preserved": cleanup_root is None,
            "tool_and_schema_sha256": _tool_hashes(),
            "summary": {"total": len(results), "matched": matched_count,
                        "mismatched": len(results) - matched_count, "mismatched_ids": mismatched_ids},
            "groups": sorted({r["group"] for r in results}),
            "cases": results,
        }
        return report
    finally:
        if cleanup_root is not None:
            shutil.rmtree(cleanup_root, ignore_errors=True)


def matrix_markdown(report: dict[str, Any]) -> str:
    s = report["summary"]
    lines = [
        "# T8.2 单条件反例矩阵：预期/实际退出码对照（合成数据，仅检验工具）",
        "",
        f"- 生成时间（UTC）: `{report['generated_utc']}`",
        f"- 基线 Git HEAD: `{report['baseline_git_head']}`（工具与 Schema 文件哈希见同名 JSON `tool_and_schema_sha256`）",
        f"- 环境: Python `{report['python']}`，`{report['platform']}`",
        f"- 原始用例证据目录: `{report['work_dir']}`（保留={report['work_dir_preserved']}；每例含 `case_result.log` 及哈希）",
        f"- 结果: 共 **{s['total']}** 例，符合预期 **{s['matched']}** 例，不符合 **{s['mismatched']}** 例",
        "",
        "退出码约定：评分器 `0` 通过/未启用门禁且无输入错误，`1` 已启用门禁未达标，`2` 输入/身份/Schema/绑定错误；"
        "批运行器 `0` 完成，透传 CLI 的 `1`/`2`，`3` 运行器预检/协议/超时/异常退出；"
        "数据集与同构脚本 `0` 通过，`1` 校验/碰撞失败，`2` 用法或输入错误。",
        "",
        "| 编号 | 审计/任务 | 单条件改动 | 预期退出 | 实际退出 | 结果 | 证据摘要 |",
        "| --- | --- | --- | ---: | ---: | --- | --- |",
    ]
    for r in report["cases"]:
        desc = str(r["description"]).replace("|", "\\|").replace("\n", " ")
        err = str(r["stderr_excerpt"]).replace("|", "\\|").replace("\n", " ")
        if r["post_check_failures"]:
            err = ("[后检失败: " + "; ".join(r["post_check_failures"]) + "] " + err).replace("|", "\\|")
        lines.append(f"| {r['id']} | {r['audit']} | {desc} | {r['expected_exit']} | {r['actual_exit']} | "
                     f"{'符合' if r['matched'] else '不符合'} | {err[:260]} |")
    lines.append("")
    return "\n".join(lines)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Run the synthetic T8.2 single-condition counterexample matrix.")
    parser.add_argument("--work-dir", required=True, help="native directory preserving raw per-case evidence and assets")
    parser.add_argument("--out-json", required=True)
    parser.add_argument("--out-md", required=True)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    out_json = Path(args.out_json).resolve()
    out_md = Path(args.out_md).resolve()
    script_dir = SCRIPT_DIR.resolve()
    schema_dir = bc.SCHEMA_DIR.resolve()
    if out_json == out_md or out_json.is_relative_to(script_dir) or out_md.is_relative_to(script_dir) \
            or out_json.is_relative_to(schema_dir) or out_md.is_relative_to(schema_dir):
        print("counterexample_matrix: --out-json/--out-md must be distinct report paths outside script/schema dirs",
              file=sys.stderr)
        return 2
    report = run_matrix(Path(args.work_dir))
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_md.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_bytes((json.dumps(report, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))
    out_md.write_bytes(matrix_markdown(report).encode("utf-8"))
    s = report["summary"]
    print(f"counterexample_matrix: {s['matched']}/{s['total']} matched, mismatched={s['mismatched']}")
    for cid in s["mismatched_ids"]:
        row = next(r for r in report["cases"] if r["id"] == cid)
        print(f"  MISMATCH {cid}: expected={row['expected_exit']} actual={row['actual_exit']} "
              f"post={row['post_check_failures']} tail={row['stderr_excerpt'][:200]}")
    return 0 if s["mismatched"] == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
