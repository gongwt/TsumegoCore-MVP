"""CLI-level tests for run_eval_batch.py using a fake tsumego-eval (Python script driven via --eval-pre-arg)."""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402
import run_eval_batch as reb  # noqa: E402
import trace_factory as tf  # noqa: E402

RUNNER = SCRIPTS / "run_eval_batch.py"

FAKE_CLI = r'''
import json, os, sys, time
args = sys.argv[1:]
mode = os.environ.get("FAKE_EVAL_MODE", "ok")
def arg(name):
    return args[args.index(name) + 1]
if mode == "exit2":
    sys.stderr.write("usage problem\n"); sys.exit(2)
if mode == "exit1":
    sys.exit(1)
if mode == "crash":
    os._exit(7)
out = sys.stdout.buffer
if mode == "garbage":
    out.write(b"loading engine...\n"); out.flush(); sys.exit(0)
manifest = arg("--manifest")
traces = arg("--out-traces") if "--out-traces" in args else None
seen = []
for raw in sys.stdin.buffer:  # respond line by line, like the real per-problem CLI
    obj = json.loads(raw.decode("utf-8"))
    if mode == "slow":
        time.sleep(0.6)
    summary = {"problem_id": obj["problem_id"], "best_status": "kDead", "evidence_level": "kEngineEstimated",
               "best_moves": ["pp"], "goal_proving_move": None, "status_goal_achieved": False,
               "tiebreak_optimization_completed": False, "all_candidates_evaluated": True,
               "root_optimality_confirmed": False, "history_assumption": "kFreshSetup", "stop_reason": "kSearchConverged"}
    payload = (json.dumps(summary) + "\n").encode("utf-8")
    out.write(payload); out.flush()
    seen.append(obj["problem_id"])
    if mode == "dup" and len(seen) == 1:
        out.write(payload); out.flush()
if mode == "extra":
    out.write(b'{"problem_id": "ghost"}\n'); out.flush()
if traces:
    with open(traces, "wb") as fh:
        for pid in seen:
            fh.write((json.dumps({"problem_id": pid}) + "\n").encode("utf-8"))
sys.stderr.write("engine ready\n")
sys.exit(0)
'''


def problem(pid: str, i: int, **extra) -> dict:
    rec = {"problem_id": pid, "sgf": f"(;FF[4]GM[1]SZ[19]PL[B]AB[{bc.coord_to_sgf(i // 19, i % 19)}])",
           "history_origin": "kSetupPosition"}
    rec.update(extra)
    return rec


class RunEvalBatchTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = pathlib.Path(self._tmp.name)
        self.fake = self.tmp / "fake_eval_cli.py"
        self.fake.write_text(FAKE_CLI, encoding="utf-8")
        self.manifest = self.tmp / "engine_manifest.windows.json"
        self.manifest.write_text(json.dumps(tf.sample_manifest()), encoding="utf-8")
        self.input = self.tmp / "problems.jsonl"
        self.records = [problem(f"p{i}", i, budget={"total_query_budget": 32}) for i in range(3)]
        self.input.write_bytes(b"".join(bc.dump_json_line(r) for r in self.records).replace(b"\n", b"\r\n"))

    def tearDown(self):
        self._tmp.cleanup()

    def run_cli(self, mode: str = "ok", *extra: str, pre_arg: str | None = None) -> subprocess.CompletedProcess:
        env = dict(os.environ, FAKE_EVAL_MODE=mode)
        pre = ["--eval-pre-arg", pre_arg] if pre_arg else []
        return subprocess.run([sys.executable, str(RUNNER), "--eval-bin", sys.executable, *pre,
                               "--eval-pre-arg", str(self.fake), "--manifest", str(self.manifest),
                               "--input", str(self.input), *extra],
                              capture_output=True, text=True, encoding="utf-8", env=env)

    def test_sequential_run_writes_summary_traces_and_metrics(self):
        summary, traces, meta = self.tmp / "s.jsonl", self.tmp / "t.jsonl", self.tmp / "m.json"
        started = time.time()
        result = self.run_cli("ok", "--out-summary", str(summary), "--out-traces", str(traces), "--out-meta", str(meta))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(summary.read_bytes().count(b"\r"), 0, "summary output must be LF only")
        ids = [json.loads(line)["problem_id"] for line in summary.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(ids, ["p0", "p1", "p2"])
        self.assertEqual([json.loads(l)["problem_id"] for l in traces.read_text(encoding="utf-8").splitlines()], ids)
        metrics = json.loads(meta.read_text(encoding="utf-8"))
        self.assertEqual(jl.Validator.from_file(bc.SCHEMA_DIR / "run_metrics.schema.json").validate(metrics), [])
        self.assertEqual(metrics["submit_mode"], "sequential")
        self.assertEqual([p["problem_id"] for p in metrics["problems"]], ids)
        self.assertTrue(all(p["wall_ms"] >= 0 for p in metrics["problems"]))
        self.assertEqual(metrics["manifest"]["manifest_sha256"], tf.sample_manifest()["manifest_sha256"])
        self.assertEqual(metrics["dataset"]["input_sha256"], bc.sha256_file(self.input))
        self.assertEqual(metrics["eval_bin"]["sha256"], bc.sha256_file(sys.executable))
        self.assertEqual(metrics["os"], reb.detect_os())

    def test_stderr_file_and_alias_guard(self):
        log = self.tmp / "engine.log"
        result = self.run_cli("ok", "--stderr-out", str(log))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"engine ready", log.read_bytes())
        before = self.input.read_bytes()
        self.assertNotEqual(self.run_cli("ok", "--out-traces", str(self.input)).returncode, 0)
        self.assertEqual(before, self.input.read_bytes())
        linked = self.tmp / "linked-summary.jsonl"
        try:
            os.link(self.input, linked)
        except OSError as exc:
            self.skipTest(f"hard links unavailable: {exc}")
        result = self.run_cli("ok", "--out-summary", str(linked))
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.input.read_bytes(), before)
        self.assertTrue(os.path.samefile(self.input, linked))

    def test_detected_os_tag_covers_every_supported_platform(self):
        for host, tag in (("win32", "windows"), ("darwin", "macos"), ("linux", "linux")):
            with self.subTest(host), mock.patch.object(reb.sys, "platform", host):
                self.assertEqual(reb.detect_os(), tag)

    def test_pipelined_mode_uses_the_job_window(self):
        meta = self.tmp / "m.json"
        result = self.run_cli("ok", "--out-meta", str(meta), "--jobs", "3", "--os", "linux")
        self.assertEqual(result.returncode, 0, result.stderr)
        metrics = json.loads(meta.read_text(encoding="utf-8"))
        self.assertEqual((metrics["submit_mode"], metrics["jobs"], metrics["os"]), ("pipelined", 3, "linux"))

    def test_cli_exit_codes_are_propagated(self):
        self.assertEqual(self.run_cli("exit2").returncode, 2)
        self.assertEqual(self.run_cli("exit1").returncode, 1)

    def test_protocol_violations_yield_runner_error(self):
        for mode in ("crash", "garbage", "dup", "extra"):
            with self.subTest(mode):
                result = self.run_cli(mode, "--out-meta", str(self.tmp / f"{mode}.json"))
                self.assertEqual(result.returncode, 3, result.stderr)
                metrics = json.loads((self.tmp / f"{mode}.json").read_text(encoding="utf-8"))
                self.assertEqual(metrics["exit_code"], 3)

    def test_timeout_kills_the_engine(self):
        started = time.time()
        result = self.run_cli("slow", "--timeout-ms", "200")
        self.assertEqual(result.returncode, 3)
        self.assertIn("timed out", result.stderr)
        self.assertLess(time.time() - started, 5.0)

    def test_invalid_manifest_is_rejected_before_launch(self):
        manifest = tf.sample_manifest()
        manifest["created_by"] = "tampered"
        self.manifest.write_text(json.dumps(manifest), encoding="utf-8")
        result = self.run_cli("ok")
        self.assertEqual(result.returncode, 3)
        self.assertIn("invalid manifest", result.stderr)

    def entry(self, pid: str, group: str) -> dict:
        return {"problem_id": pid, "group": group, "rank": "1d", "source": {"name": "unit"},
                "classification_reason": "unit", "history_origin_review": "unit",
                "accepted_first_moves": [{"move": "pp", "defender_status": "kDead"}]}

    def write_catalog(self, entries: list[dict]) -> pathlib.Path:
        catalog = self.tmp / "catalog.json"
        catalog.write_text(json.dumps({"schema_version": 1, "dataset": "problems", "dataset_version": "v1",
                                       "usage_scope": "unit", "problems": entries}), encoding="utf-8")
        return catalog

    def test_budget_tier_check_uses_the_catalog(self):
        catalog = self.write_catalog([self.entry("p0", "basic_life_kill"), self.entry("p1", "basic_life_kill"),
                                      self.entry("p2", "advanced")])
        meta = self.tmp / "m.json"
        result = self.run_cli("ok", "--catalog", str(catalog), "--out-meta", str(meta))
        self.assertEqual(result.returncode, 3)
        self.assertIn("budget tier check failed", result.stderr)
        self.records[2]["budget"] = {"total_query_budget": 64}
        self.input.write_bytes(b"".join(bc.dump_json_line(r) for r in self.records))
        result = self.run_cli("ok", "--catalog", str(catalog), "--out-meta", str(meta))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(meta.read_text(encoding="utf-8"))["dataset"]["dataset_version"], "v1")

    def test_sha256sums_verification(self):
        self.records = self.records[:1]
        self.input.write_bytes(b"".join(bc.dump_json_line(r) for r in self.records))
        catalog = self.write_catalog([self.entry("p0", "basic_life_kill")])
        sums = self.tmp / "SHA256SUMS"
        sums.write_text(f"{bc.sha256_file(self.input)}  {self.input.name}\n", encoding="utf-8")
        meta = self.tmp / "m.json"
        result = self.run_cli("ok", "--sha256sums", str(sums), "--out-meta", str(meta))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(json.loads(meta.read_text(encoding="utf-8"))["dataset"]["sha256sums_ok"])
        # Tampered input fails the frozen hash.
        self.input.write_bytes(self.input.read_bytes() + bc.dump_json_line(problem("p9", 9)))
        result = self.run_cli("ok", "--sha256sums", str(sums))
        self.assertEqual(result.returncode, 3)
        self.assertIn("SHA256SUMS verification failed", result.stderr)
        # A catalog passed to the run must itself be listed in the freeze manifest.
        self.input.write_bytes(b"".join(bc.dump_json_line(r) for r in self.records))
        result = self.run_cli("ok", "--sha256sums", str(sums), "--catalog", str(catalog))
        self.assertEqual(result.returncode, 3)
        self.assertIn("is not listed in the freeze manifest", result.stderr)
        with sums.open("a", encoding="utf-8") as fh:
            fh.write(f"{bc.sha256_file(catalog)}  {catalog.name}\n")
        result = self.run_cli("ok", "--sha256sums", str(sums), "--catalog", str(catalog))
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
