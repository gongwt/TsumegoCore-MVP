#!/usr/bin/env python3
"""Drive tsumego-eval over a problem JSONL file through binary pipes (no shell ``<`` redirection).

Works identically from PowerShell, Bash and cmd: the runner opens the CLI's stdin/stdout as binary
pipes, normalizes every input line to LF, submits problems, reads one UTF-8 + LF summary JSON line per
problem and records identities and per-problem wall time (submit -> summary line read).

    python run_eval_batch.py --eval-bin <tsumego-eval> --manifest <engine_manifest.json> \
        --input <problems.jsonl> --out-summary summary.jsonl --out-traces traces.jsonl \
        --out-meta metrics.json [--catalog catalog.json] [--sha256sums SHA256SUMS] [--jobs N]

The CLI contract (T5.1): problems on stdin, summary JSONL on stdout, logs on stderr, traces written
by the CLI to --out-traces; exit 0 complete / 1 engine or IO failure / 2 invocation or config error.

Runner exit codes: 0 batch complete; the CLI's own code (1, 2) when the CLI fails; 3 runner error
(invalid inputs, protocol violation, timeout, crash).
"""
from __future__ import annotations

import argparse
import collections
import datetime as dt
import json
import os
import queue
import subprocess
import sys
import threading
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402

SPLIT_BUDGETS = {"basic_life_kill": 32, "ko_seki": 32, "sente_score": 32, "advanced": 64}


def utc_now() -> tuple[str, dt.datetime]:
    now = dt.datetime.now(dt.timezone.utc)
    return now.strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z", now


def detect_os() -> str:
    if sys.platform.startswith("win"):
        return "windows"
    return "macos" if sys.platform == "darwin" else "linux"


def verify_sha256sums(path: Path, required: list[Path],
                      snapshots: dict[str, bytes] | None = None) -> tuple[bool, list[str]]:
    """Verify a freeze manifest, hashing required files from their already-parsed byte snapshots when supplied."""
    problems: list[str] = []
    listed: dict[str, str] = {}

    def read_bytes(target: Path) -> bytes:
        if snapshots is not None and bc.os_path_key(target) in snapshots:
            return snapshots[bc.os_path_key(target)]
        return target.read_bytes()

    for line in read_bytes(path).decode("utf-8").splitlines():
        if not line.strip():
            continue
        digest, _, rest = line.partition(" ")
        rest = rest.lstrip(" *")
        if not bc.SHA256_RE.fullmatch(digest):
            problems.append(f"{path.name}: malformed line {line!r}")
            continue
        relative = Path(rest)
        key_name = relative.as_posix().lower() if os.name == "nt" else relative.as_posix()
        if (not rest or "\\" in rest or relative.is_absolute() or ".." in relative.parts or key_name in listed
                or not (path.parent / relative).resolve().is_relative_to(path.parent.resolve())):
            problems.append(f"{path.name}: invalid or duplicate file {rest!r}")
            continue
        listed[key_name] = digest
    for rel, digest in listed.items():
        target = path.parent / rel
        if not target.is_file():
            problems.append(f"{path.name}: listed file missing: {rel}")
        elif bc.sha256_bytes(read_bytes(target)) != digest:
            problems.append(f"{path.name}: hash mismatch for {rel}")
    for req in required:
        try:
            rel = req.resolve().relative_to(path.parent.resolve()).as_posix()
        except ValueError:
            problems.append(f"{path.name}: {req} is not under the manifest directory")
            continue
        required_key = rel.lower() if os.name == "nt" else rel
        if required_key not in listed:
            problems.append(f"{path.name}: {rel} is not listed in the freeze manifest")
    return (not problems), problems


def check_budget_tiers(records: list[tuple[int, str, dict[str, Any]]], catalog: dict[str, Any] | None) -> list[str]:
    """With a split-group catalog, every record must be in the catalog and carry its frozen total_query_budget."""
    errors: list[str] = []
    if not catalog:
        return errors
    group_of = {e["problem_id"]: e.get("group") for e in catalog.get("problems", [])}
    if not any(group in SPLIT_BUDGETS for group in group_of.values()):
        return errors  # datasets without split groups (e.g. tune_200) have no frozen tier rule
    for _line_no, _raw, obj in records:
        pid = obj.get("problem_id")
        group = group_of.get(pid)
        if any(type(v) is not int for v in obj.get("budget", {}).values()):
            errors.append(f"{pid}: budget fields require integer literals")
        if group is None:
            errors.append(f"{pid}: problem_id is missing from the budget-tier catalog")
            continue
        explicit = (obj.get("budget") or {}).get("total_query_budget")
        if group in SPLIT_BUDGETS and explicit != SPLIT_BUDGETS[group]:
            errors.append(f"{pid}: group {group} must run with "
                          f"budget.total_query_budget={SPLIT_BUDGETS[group]}, got {explicit!r}")
    return errors


class EvalRunError(Exception):
    pass


class _StdoutLines(threading.Thread):
    """Reads stdout line by line in a thread so the main thread can apply timeouts."""

    def __init__(self, stream: Any) -> None:
        super().__init__(daemon=True)
        self.stream = stream
        self.lines: "queue.Queue[bytes | None]" = queue.Queue()

    def run(self) -> None:
        try:
            for line in iter(self.stream.readline, b""):
                self.lines.put(line)
        finally:
            self.lines.put(None)


class _StderrTail:
    def __init__(self, limit: int = 200) -> None:
        self.lines: collections.deque[str] = collections.deque(maxlen=limit)
        self.file: Any = None

    def write(self, text: str) -> None:
        self.lines.append(text)
        if self.file is not None:
            self.file.write(text.encode("utf-8"))

    def tail(self, count: int) -> list[str]:
        return list(self.lines)[-count:]


class Batch:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.eval_bin = Path(args.eval_bin)
        self.manifest_path = Path(args.manifest)
        self.input_path = Path(args.input)
        self.problems: list[dict[str, Any]] = []
        self.by_id: dict[str, dict[str, Any]] = {}
        self.submit_at: dict[str, dt.datetime] = {}
        self.done: set[str] = set()
        self.stdout_lines = 0
        self.started_text, self.started_dt = utc_now()
        self.sha256sums_ok: bool | None = None
        self.eval_bin_sha: str | None = None
        self.input_file_sha: str | None = None
        self.manifest_file_sha: str | None = None
        self.summary_validator = jl.Validator.from_file(bc.SCHEMA_DIR / "eval_summary.schema.json")

    # ---- pre-flight -------------------------------------------------------------------------
    def preflight(self) -> None:
        for required, label in ((self.eval_bin, "--eval-bin"), (self.manifest_path, "--manifest"),
                                (self.input_path, "--input")):
            if not required.is_file():
                raise EvalRunError(f"{label}: file not found: {required}")
        self.eval_bin_sha = bc.sha256_file(self.eval_bin)
        try:
            manifest_bytes = self.manifest_path.read_bytes()
            self.manifest_file_sha = bc.sha256_bytes(manifest_bytes)
            self.manifest = json.loads(manifest_bytes.decode("utf-8"),
                                       parse_constant=bc._reject_constant, parse_float=bc._finite_float)
        except (OSError, ValueError, bc.DataError) as exc:
            raise EvalRunError(f"--manifest: invalid JSON ({exc})") from exc
        if not isinstance(self.manifest, dict):
            raise EvalRunError("--manifest: top-level JSON must be an object")
        manifest_errors = jl.Validator.from_file(bc.SCHEMA_DIR / "engine_manifest.schema.json").validate(self.manifest)
        if not manifest_errors:
            manifest_errors += bc.check_manifest_semantics(self.manifest)
        if manifest_errors:
            raise EvalRunError("invalid manifest: " + "; ".join(str(e) for e in manifest_errors[:5]))
        try:
            input_bytes = self.input_path.read_bytes()
            self.input_file_sha = bc.sha256_bytes(input_bytes)
            self.records = list(bc.parse_jsonl_bytes(input_bytes, str(self.input_path)))
        except (OSError, bc.DataError) as exc:
            raise EvalRunError(str(exc)) from exc
        problem_schema = jl.Validator.from_file(bc.SCHEMA_DIR / "problem_jsonl.schema.json")
        seen_input_ids: set[str] = set()
        for line_no, _raw, obj in self.records:
            errors = problem_schema.validate(obj)
            if not errors and any(type(v) is not int for v in obj.get("budget", {}).values()):
                raise EvalRunError(f"line {line_no}: budget fields require integer literals")
            if errors:
                raise EvalRunError(f"{self.input_path.name}:{line_no}: {errors[0]}")
            pid = obj["problem_id"]
            if pid in seen_input_ids:
                raise EvalRunError(f"duplicate problem_id {pid!r} in the input (line {line_no})")
            seen_input_ids.add(pid)
        if not self.records:
            raise EvalRunError("input JSONL contains no problems")
        self.catalog: dict[str, Any] | None = None
        self.catalog_sha: str | None = None
        if self.args.catalog:
            catalog_path = Path(self.args.catalog)
            try:
                catalog_bytes = catalog_path.read_bytes()
                self.catalog = json.loads(catalog_bytes.decode("utf-8"),
                                          parse_constant=bc._reject_constant, parse_float=bc._finite_float)
            except (OSError, ValueError, bc.DataError) as exc:
                raise EvalRunError(f"--catalog: {exc}") from exc
            if not isinstance(self.catalog, dict) or jl.Validator.from_file(
                    bc.SCHEMA_DIR / "benchmark_catalog.schema.json").validate(self.catalog):
                raise EvalRunError("invalid catalog")
            self.catalog_sha = bc.sha256_bytes(catalog_bytes)
            catalog_ids = [e["problem_id"] for e in self.catalog["problems"]]
            if len(catalog_ids) != len(set(catalog_ids)):
                raise EvalRunError("catalog has duplicate problem_id entries")
            try:
                bc.check_catalog_labels(self.catalog)
            except bc.DataError as exc:
                raise EvalRunError(f"invalid catalog labels: {exc}") from exc
            tier_errors = check_budget_tiers(self.records, self.catalog)
            if tier_errors:
                raise EvalRunError("budget tier check failed: " + "; ".join(tier_errors[:5]))
        self.sha256sums_ok: bool | None = None
        if self.args.sha256sums:
            required = [self.input_path] + ([Path(self.args.catalog)] if self.args.catalog else [])
            snapshots = {bc.os_path_key(self.input_path): input_bytes,
                         bc.os_path_key(self.manifest_path): manifest_bytes}
            if self.args.catalog:
                snapshots[bc.os_path_key(Path(self.args.catalog))] = catalog_bytes
            self.sha256sums_ok, problems = verify_sha256sums(Path(self.args.sha256sums), required, snapshots)
            if not self.sha256sums_ok:
                raise EvalRunError("SHA256SUMS verification failed: " + "; ".join(problems[:5]))
        if self.args.blind:
            if not (self.catalog and self.sha256sums_ok and self.args.out_meta and self.args.out_traces
                    and self.args.out_summary and self.args.submit_mode == "sequential"
                    and self.manifest["freeze_stage"] == "pre_blind"
                    and self.manifest.get("solver_config")):
                raise EvalRunError("blind run requires pre_blind config, sequential mode, catalog, hashes, summary, traces and metrics")
            if (self.manifest["platform"]["os"] != detect_os() or
                    (self.args.os and self.args.os != detect_os())):
                raise EvalRunError("blind run must use the actual host OS and its manifest")
            ids = {obj["problem_id"] for _, _, obj in self.records}
            if (self.catalog.get("dataset") != "blind_500" or len(self.records) != 500
                    or len(ids) != 500 or len(self.catalog["problems"]) != 500
                    or ids != {e["problem_id"] for e in self.catalog["problems"]}):
                raise EvalRunError("blind catalog and input must bind the same 500 distinct problems")
            if self.catalog.get("input_file") and Path(self.catalog["input_file"]).name != self.input_path.name:
                raise EvalRunError("blind catalog input_file does not name the input file")
            try:
                for _, _, record in self.records:
                    bc.replay_history(bc.problem_view(record))
            except bc.DataError as exc:
                raise EvalRunError(f"blind input history/target semantics invalid: {exc}") from exc
        outputs = (self.args.out_summary, self.args.out_traces, self.args.out_meta, self.args.stderr_out)
        protected = {bc.os_path_key(p) for p in (self.input_path, self.manifest_path, self.eval_bin,
                                                 self.args.catalog, self.args.sha256sums) if p}
        if self.args.sha256sums and (
                bc.sha256_file(self.input_path) != self.input_file_sha
                or bc.sha256_file(self.manifest_path) != self.manifest_file_sha):
            raise EvalRunError("input or manifest changed while being read at preflight")
        for out in outputs:
            if out:
                path_key = bc.os_path_key(out)
                if self.args.blind and Path(out).exists():
                    raise EvalRunError("blind run requires fresh output paths")
                if path_key in protected:
                    raise EvalRunError("output paths must be distinct from inputs and one another")
                protected.add(path_key)
        bc.check_output_file_collisions(
            [Path(out) for out in outputs if out],
            [p for p in (self.input_path, self.manifest_path, self.eval_bin,
                         self.args.catalog, self.args.sha256sums) if p])
        for out in outputs:
            if out:
                target = Path(out)
                target.parent.mkdir(parents=True, exist_ok=True)
                if target.exists():
                    target.unlink()

    # ---- execution --------------------------------------------------------------------------
    def run(self) -> int:
        self.preflight()
        args = self.args
        traces_path = Path(args.out_traces) if args.out_traces else None
        cmd = [str(self.eval_bin), *args.eval_pre_arg, "--manifest", str(self.manifest_path)]
        if args.blind:
            cmd.append("--blind")
        if traces_path is not None:
            cmd += ["--out-traces", str(traces_path)]
        env = dict(os.environ)
        proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                bufsize=0, env=env)
        stdout_lines = _StdoutLines(proc.stdout)
        stderr = _StderrTail()
        stdout_lines.start()
        log_errors = []

        def drain_stderr():
            for line in iter(proc.stderr.readline, b""):
                try:
                    stderr.write(line.decode("utf-8", errors="replace"))
                except OSError as exc:
                    if not log_errors:
                        log_errors.append(str(exc))

        stderr_thread = threading.Thread(target=drain_stderr, daemon=True)
        stderr_thread.start()
        window = max(1, args.jobs) if args.submit_mode == "pipelined" else 1
        self.window = window
        summary_file = None
        failure: str | None = None
        killed = False
        timed_out = False
        try:
            if args.stderr_out:
                stderr.file = open(args.stderr_out, "wb")
            summary_file = open(args.out_summary, "wb") if args.out_summary else None
            index = 0
            while index < len(self.records) or len(self.done) < index:
                while index < len(self.records) and index - len(self.done) < window:
                    line_no, line, obj = self.records[index]
                    self._submit(proc, line_no, line, obj)
                    index += 1
                try:
                    raw = stdout_lines.lines.get(timeout=args.timeout_ms / 1000.0 if args.timeout_ms else None)
                except queue.Empty:
                    timed_out = True
                    raise EvalRunError(f"timed out after {args.timeout_ms} ms waiting for a summary line")
                if raw is None:
                    raise EvalRunError("CLI closed stdout before reporting every problem")
                self._complete(raw, summary_file)
            proc.stdin.close()
            extra = stdout_lines.lines.get(timeout=args.shutdown_timeout_s)
            if extra is not None:
                raise EvalRunError(f"CLI wrote unexpected extra output after the last summary: {extra[:120]!r}")
            proc.wait(timeout=args.shutdown_timeout_s)
            if traces_path is not None:
                if not traces_path.is_file():
                    raise EvalRunError("CLI exited 0 without writing --out-traces")
                raw_traces = traces_path.read_bytes()
                if b"\r" in raw_traces or (raw_traces and not raw_traces.endswith(b"\n")):
                    raise EvalRunError("traces file is not LF-terminated without CR")
                trace_lines = [ln for ln in raw_traces.split(b"\n") if ln]
                if len(trace_lines) != len(self.records):
                    raise EvalRunError(f"traces file has {len(trace_lines)} lines for {len(self.records)} problems")
        except (EvalRunError, BrokenPipeError, OSError, ValueError, subprocess.TimeoutExpired, queue.Empty) as exc:
            failure = f"{type(exc).__name__}: {exc}" if not isinstance(exc, EvalRunError) else str(exc)
            try:
                # Let a CLI that is already exiting report its own exit code (a timed-out one is killed at once).
                proc.wait(timeout=0.0 if timed_out else 1.0)
            except subprocess.TimeoutExpired:
                proc.kill()  # TerminateProcess yields exit code 1; that is not the CLI's own verdict.
                killed = True
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    pass
        except Exception as exc:
            failure = f"{type(exc).__name__}: {exc}"
            killed = True
            try:
                proc.kill()
                proc.wait(timeout=10)
            except (OSError, subprocess.TimeoutExpired):
                pass
        finally:
            if proc.poll() is None:
                try:
                    proc.kill()
                    proc.wait(timeout=10)
                except (OSError, subprocess.TimeoutExpired):
                    pass
            if summary_file is not None:
                summary_file.close()
            stderr_thread.join(timeout=args.shutdown_timeout_s)
            stdout_lines.join(timeout=2.0)
            if stderr_thread.is_alive() or log_errors:
                failure = failure or (log_errors[0] if log_errors else "stderr drain timed out")
            if stderr.file is not None:
                log = stderr.file
                stderr.file = None
                log.close()
            for stream in (proc.stdin, proc.stdout, proc.stderr):
                try:
                    if stream is not None and not stream.closed:
                        stream.close()
                except OSError:
                    pass
        return_code = proc.returncode
        exit_code = return_code if return_code in (0, 1, 2) else 3
        if failure is not None:
            exit_code = return_code if (not killed and return_code in (1, 2)) else 3
            print(f"run_eval_batch: {failure}", file=sys.stderr)
        elif len(self.done) != len(self.records):
            print("run_eval_batch: CLI exited 0 but did not report every problem", file=sys.stderr)
            exit_code = 3
        if return_code != 0:
            print(f"tsumego-eval exited with {return_code}", file=sys.stderr)
            for line in stderr.tail(15):
                sys.stderr.write(line if line.endswith("\n") else line + "\n")
        self._write_meta(exit_code, return_code, self.stdout_lines, stderr.tail(20), window)
        return exit_code

    def _submit(self, proc: subprocess.Popen, line_no: int, line: str, obj: dict[str, Any]) -> None:
        payload = (line.rstrip("\r") + "\n").encode("utf-8")
        proc.stdin.write(payload)
        proc.stdin.flush()
        text, now = utc_now()
        pid = str(obj["problem_id"])
        if pid in self.by_id:
            raise EvalRunError(f"duplicate problem_id {pid!r} in the input")
        self.submit_at[pid] = now
        meta = {"problem_id": pid, "line_no": line_no, "submit_utc": text, "wall_ms": 0}
        self.problems.append(meta)
        self.by_id[pid] = meta

    def _complete(self, raw: bytes, summary_file: Any) -> None:
        self.stdout_lines += 1
        text = raw.decode("utf-8")
        if not text.endswith("\n"):
            raise EvalRunError("CLI stdout ended with a partial line")
        if "\r" in text:
            raise EvalRunError("CLI stdout summary line contains CR; contract requires UTF-8 + LF")
        try:
            obj = json.loads(text, parse_constant=bc._reject_constant, parse_float=bc._finite_float)
        except (ValueError, bc.DataError) as exc:
            raise EvalRunError(f"CLI wrote a non-JSON line to stdout: {text[:120]!r} ({exc})")
        if not isinstance(obj, dict) or "problem_id" not in obj:
            raise EvalRunError(f"CLI summary line lacks problem_id: {text[:120]!r}")
        schema_errors = self.summary_validator.validate(obj)
        if schema_errors:
            raise EvalRunError(f"CLI summary line failed eval_summary schema: {schema_errors[0]}")
        pid = obj["problem_id"]
        if pid in self.done or pid not in self.by_id:
            raise EvalRunError(f"CLI reported unknown or duplicate problem_id {pid!r}")
        complete_text, complete_dt = utc_now()
        meta = self.by_id[pid]
        meta["complete_utc"] = complete_text
        meta["wall_ms"] = max(0, int((complete_dt - self.submit_at[pid]).total_seconds() * 1000))
        self.done.add(pid)
        if summary_file is not None:
            summary_file.write(text.encode("utf-8"))

    def _write_meta(self, exit_code: int, return_code: int, stdout_lines: int, stderr_tail: list[str], window: int) -> None:
        if not self.args.out_meta:
            return
        finished_text, _ = utc_now()
        meta = {
            "schema_version": 1,
            "tool": "run_eval_batch.py",
            "os": self.args.os or detect_os(),
            "python": sys.version.split()[0],
            "started_utc": self.started_text,
            "finished_utc": finished_text,
            "eval_bin": {"path": str(self.eval_bin), "sha256": self.eval_bin_sha or bc.sha256_file(self.eval_bin)},
            "manifest": {"path": str(self.manifest_path), "manifest_sha256": self.manifest["manifest_sha256"],
                         "file_sha256": self.manifest_file_sha or bc.sha256_file(self.manifest_path),
                         "backend": self.manifest.get("engine", {}).get("backend"),
                         "engine_version": self.manifest.get("engine", {}).get("version"),
                         "model_sha256": self.manifest.get("model", {}).get("sha256")},
            "dataset": {"input_path": str(self.input_path),
                        "input_sha256": self.input_file_sha or bc.sha256_file(self.input_path),
                        "catalog_path": str(Path(self.args.catalog)) if self.args.catalog else None,
                        "catalog_sha256": self.catalog_sha,
                        "dataset_version": self.catalog.get("dataset_version") if self.catalog else None,
                        "sha256sums_path": str(Path(self.args.sha256sums)) if self.args.sha256sums else None,
                        "sha256sums_ok": self.sha256sums_ok},
            "submit_mode": "pipelined" if window > 1 else "sequential",
            "jobs": window,
            "problems": self.problems,
            "exit_code": exit_code,
            "process_returncode": return_code,
            "stdout_lines": stdout_lines,
            "stderr_tail": stderr_tail,
            "engine_processes": None, "peak_in_flight": None, "queue_peak": None, "backpressure_ms_total": None,
        }
        Path(self.args.out_meta).write_bytes((json.dumps(meta, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="run_eval_batch.py",
                                     description="Drive tsumego-eval over a problem JSONL file via binary pipes.")
    parser.add_argument("--eval-bin", required=True)
    parser.add_argument("--eval-pre-arg", action="append", default=[], metavar="ARG",
                        help="argument inserted before the CLI's own arguments (testing: interpreter path)")
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--input", required=True)
    parser.add_argument("--out-summary")
    parser.add_argument("--out-traces")
    parser.add_argument("--out-meta")
    parser.add_argument("--catalog", help="scoring catalog; enables the frozen budget tier check")
    parser.add_argument("--blind", action="store_true", help="require frozen blind inputs and sequential submission")
    parser.add_argument("--sha256sums", help="frozen hash manifest to re-verify (must list --input and --catalog)")
    parser.add_argument("--jobs", type=int, default=1, help="in-flight window for --submit-mode pipelined")
    parser.add_argument("--submit-mode", choices=["auto", "sequential", "pipelined"], default="auto")
    parser.add_argument("--timeout-ms", type=int, default=0, help="per-problem timeout (0 = none)")
    parser.add_argument("--shutdown-timeout-s", type=float, default=120.0)
    parser.add_argument("--stderr-out", help="write the CLI's full stderr here")
    parser.add_argument("--os", choices=["windows", "linux", "macos"], help="override the detected OS tag")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.submit_mode == "auto":
        args.submit_mode = "sequential" if args.jobs <= 1 else "pipelined"
    if args.submit_mode == "sequential":
        args.jobs = 1
    try:
        return Batch(args).run()
    except (EvalRunError, bc.DataError) as exc:
        print(f"run_eval_batch: error: {exc}", file=sys.stderr)
        return 3
    except OSError as exc:
        print(f"run_eval_batch: error: {exc}", file=sys.stderr)
        return 3


if __name__ == "__main__":
    raise SystemExit(main())
