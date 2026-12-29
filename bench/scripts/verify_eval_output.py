#!/usr/bin/env python3
"""Read back what tsumego-eval wrote: the summaries on its stdout and the traces it was asked for (T5.1).

    python -B bench/scripts/verify_eval_output.py --problems problems.jsonl --summary summary.jsonl \\
        --traces traces.jsonl --manifest engine_manifest.<os>.json [--require-problem-readback] \\
        [--handoff-evidence original-handoff.jsonl]

Exit 0 when every line passes, 1 otherwise; every violation is printed. ``--problems`` is the very input
the CLI was given (LF or CRLF, the form bench_common.iter_jsonl reads), so that each trace is read back
against its own problem.

For each problem, in the order of the input:
  * one summary line with the same problem_id, valid against eval_summary.schema.json;
  * one trace with the same problem_id, valid against trajectory_record.schema.json and read back with
    verify_trajectory_record against the problem (identity hash, effective budget, history contract,
    proving move) and the manifest (its own validity and manifest_sha256);
  * the summary mirrors the trace: the ten identity and status fields and the moves of best_moves.
The outputs must be UTF-8 + LF: a byte-order mark or a CR is refused, and so is a last line without its LF.

A line that fails its schema, or is no JSON object, is reported and not read back: the semantic read-back
would read fields the schema guarantees. The lines after it are still checked, and the exit is 1.

A problem the bench reader cannot read at all (a ko point given on a stone, a target that is not a stone, a
history whose colours do not alternate or whose pre_moves do not replay to the stated board, ...) has no
problem to read back against. Its trace is then held to the schema and read back without the problem but
with the manifest, and it is counted and named in the report; ``--require-problem-readback`` makes it a
violation instead. Where the input replays, read-back also requires the candidate ledger to equal the legal
root set U and replays solution_sgf on the original board and history.

``--traces`` and ``--manifest`` are optional. Given, each is answered for what it names: an empty path is a
violation (exit 1), and so is a manifest that is not a JSON object, JSON null included. A strict read-back
``--require-problem-readback`` without ``--traces`` is a violation too.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402

# What the summary takes from the report, the trace also states.
MIRRORED = ("problem_id", "best_status", "evidence_level", "goal_proving_move", "status_goal_achieved",
            "tiebreak_optimization_completed", "all_candidates_evaluated", "root_optimality_confirmed",
            "history_assumption", "stop_reason")


def read_output(path: str | Path) -> list[str]:
    """The lines of one output file of the CLI, decoded; UTF-8 + LF, every line terminated."""
    data = Path(path).read_bytes()
    where = Path(path).name
    if data.startswith(b"\xef\xbb\xbf"):
        raise bc.DataError(f"{where}: UTF-8 BOM is not allowed")
    if b"\r" in data:
        raise bc.DataError(f"{where}: the output is LF only, a CR was found")
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise bc.DataError(f"{where}: not valid UTF-8 ({exc})") from exc
    if text and not text.endswith("\n"):
        raise bc.DataError(f"{where}: the last line has no LF")
    return text.split("\n")[:-1]


def parse_line(line: str, where: str, number: int) -> dict[str, Any]:
    try:
        obj = json.loads(line, parse_constant=bc._reject_constant, parse_float=bc._finite_float)
    except (json.JSONDecodeError, ValueError) as exc:
        raise bc.DataError(f"{where}:{number}: not JSON: {exc}") from exc
    if not isinstance(obj, dict):
        raise bc.DataError(f"{where}:{number}: each line must be a JSON object")
    return obj


def verify(problems: list[tuple[int, str, dict[str, Any]]], summaries: list[str], traces: list[str] | None,
           manifest: dict[str, Any] | None, require_problem_readback: bool = False,
           raw_evidence: dict[str, dict[str, Any]] | None = None) -> tuple[list[str], dict[str, Any]]:
    """Returns (violations, counts). ``traces`` is None when the CLI was asked for none.

    A line that fails its schema is reported and is not read back: the semantic read-back goes by fields the
    schema guarantees, so its answer would not stand for such a line. The lines after it are still checked.
    The manifest is checked once, and a document that fails its schema is reported while none of its fields
    goes into a read-back. Where the bench reader cannot read the problem, the read-back goes on without the
    problem and with the manifest: the manifest's identity and its frozen conflict policy are not lowered
    with the problem. ``read_back_with_problem`` counts the read-backs that were made with their problem.
    """
    summary_schema = jl.Validator.from_file(bc.SCHEMA_DIR / "eval_summary.schema.json")
    trace_schema = jl.Validator.from_file(bc.SCHEMA_DIR / "trajectory_record.schema.json")
    manifest_schema = jl.Validator.from_file(bc.SCHEMA_DIR / "engine_manifest.schema.json")
    errors: list[str] = []
    counts: dict[str, Any] = {"problems": len(problems), "summaries": len(summaries),
                              "traces": len(traces) if traces is not None else 0, "read_back_with_problem": 0,
                              "unreadable": [], "not_read_back": []}
    # The manifest as far as it can be trusted: a document that fails its schema is reported, and none of
    # its fields goes into a read-back.
    checked: dict[str, Any] | None = None
    if manifest is not None:
        if not isinstance(manifest, dict):
            errors.append("manifest: the manifest must be a JSON object")
        else:
            faults = manifest_schema.validate(manifest)
            errors += [f"manifest: {e}" for e in faults]
            if not faults:
                checked = manifest
                try:
                    errors += [f"manifest: {e}" for e in bc.check_manifest_semantics(manifest)]
                except (AttributeError, KeyError, TypeError, ValueError) as exc:
                    errors.append(f"manifest: the cross-field rules could not be checked ({exc!r})")
    defaults = ((checked or {}).get("solver_config") or {}).get("default_budget")
    if raw_evidence is not None:
        expected_handoff = {str(problem["problem_id"]) for _line_no, _raw, problem in problems}
        missing_handoff = sorted(expected_handoff - set(raw_evidence))
        unexpected_handoff = sorted(set(raw_evidence) - expected_handoff)
        if missing_handoff:
            errors.append(f"handoff evidence: no matching record for problems {missing_handoff}")
        if unexpected_handoff:
            errors.append(f"handoff evidence: records do not belong to this input batch {unexpected_handoff}")
    if len(summaries) != len(problems):
        errors.append(f"summary: {len(summaries)} lines for {len(problems)} problems")
    if traces is not None and len(traces) != len(problems):
        errors.append(f"traces: {len(traces)} lines for {len(problems)} problems")

    def read(line: str, where: str, number: int) -> dict[str, Any] | None:
        """One output line as a JSON object; None, reported (as the whole run once was), when it is none."""
        try:
            return parse_line(line, where, number)
        except bc.DataError as exc:
            errors.append(str(exc))
            return None

    for index, (line_no, _raw, problem) in enumerate(problems):
        pid = str(problem["problem_id"])
        at = f"{pid} (line {line_no})"
        summary: dict[str, Any] | None = None
        summary_faults: list[Any] = []
        if index < len(summaries):
            summary = read(summaries[index], "summary", index + 1)
            if summary is not None:
                summary_faults = summary_schema.validate(summary)
                errors += [f"summary {at}: {e}" for e in summary_faults]
                if summary.get("problem_id") != pid:
                    errors.append(f"summary line {index + 1}: problem_id {summary.get('problem_id')!r} is not {pid!r}")
        if traces is None or index >= len(traces):
            continue
        trace = read(traces[index], "traces", index + 1)
        if trace is None:
            counts["not_read_back"].append(pid)
            continue
        faults = trace_schema.validate(trace)
        errors += [f"trace {at}: {e}" for e in faults]
        if trace.get("problem_id") != pid:
            errors.append(f"trace line {index + 1}: problem_id {trace.get('problem_id')!r} is not {pid!r}")
        if faults:
            # No field of it is to be trusted by the read-back; the records after it are still checked.
            counts["not_read_back"].append(pid)
            continue
        if summary is not None and not summary_faults:
            for name in MIRRORED:
                if summary.get(name) != trace.get(name):
                    errors.append(f"summary {at}: {name}={summary.get(name)!r} does not mirror the trace's "
                                  f"{trace.get(name)!r}")
            if isinstance(summary.get("best_moves"), list) and isinstance(trace.get("best_moves"), list):
                if summary["best_moves"] != [candidate["move"] for candidate in trace["best_moves"]]:
                    errors.append(f"summary {at}: best_moves does not mirror the trace's best_moves")
        try:
            view = bc.problem_view(problem)
            bc.replay_history(view)
        except bc.DataError as exc:
            # No problem to read back against: the read-back without one, and with the manifest as before.
            counts["unreadable"].append(pid)
            errors += [f"trace {at}: {e}" for e in bc.verify_trajectory_record(
                trace, None, defaults, checked, raw_evidence=(raw_evidence or {}).get(pid))]
            if require_problem_readback:
                errors.append(f"trace {at}: the bench reader cannot read the problem ({exc})")
            continue
        errors += [f"trace {at}: {e}" for e in bc.verify_trajectory_record(
            trace, problem, defaults, checked, require_complete_root_u=True, check_solution_sgf=True,
            raw_evidence=(raw_evidence or {}).get(pid))]
        counts["read_back_with_problem"] += 1
    return errors, counts


def report(errors: list[str], counts: dict[str, Any]) -> int:
    for text in errors[:50]:
        print("verify_eval_output: " + text)
    if len(errors) > 50:
        print(f"verify_eval_output: ... {len(errors) - 50} more")
    text = (f"verify_eval_output: {counts['problems']} problems, {counts['summaries']} summaries, "
            f"{counts['traces']} traces; {counts['read_back_with_problem']} read back with their problem")
    if counts["unreadable"]:
        names = counts["unreadable"]
        text += (f"; {len(names)} held to the schema only, the bench reader cannot read their problem ("
                 + ", ".join(names[:5]) + (", ..." if len(names) > 5 else "") + ")")
    if counts["not_read_back"]:
        names = counts["not_read_back"]
        text += (f"; {len(names)} not read back, their line failed the schema or is no JSON object ("
                 + ", ".join(names[:5]) + (", ..." if len(names) > 5 else "") + ")")
    print(text)
    return 1 if errors else 0


def load_manifest(path: str | None) -> dict[str, Any] | None:
    """The manifest the option names; None only when there is no option.

    A manifest that is given must be one: an empty path, a file that cannot be read or is not JSON, or JSON
    that is no object (null included) is refused. Without this, a null or an empty word would pass for an
    omitted option, and no trace's manifest_sha256 would be compared at all.
    """
    if path is None:
        return None
    if path == "":
        raise bc.DataError("--manifest: the path is empty")
    try:
        manifest = json.loads(Path(path).read_bytes().decode("utf-8"), parse_constant=bc._reject_constant,
                              parse_float=bc._finite_float)
    except (OSError, ValueError) as exc:
        raise bc.DataError(f"{Path(path).name}: the manifest cannot be read as JSON ({exc})") from exc
    if not isinstance(manifest, dict):
        raise bc.DataError(f"{Path(path).name}: the manifest must be a JSON object, not {json.dumps(manifest)}")
    return manifest


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="verify_eval_output.py",
                                     description="Read back the summaries and traces of a tsumego-eval run.")
    parser.add_argument("--problems", required=True, help="the JSONL the CLI was given")
    parser.add_argument("--summary", required=True, help="what the CLI wrote to stdout")
    parser.add_argument("--traces", help="the CLI's --out-traces file (checked when given)")
    parser.add_argument("--manifest", help="the CLI's --manifest file (its identity is checked when given)")
    parser.add_argument("--handoff-evidence", help="optional original handoff JSONL keyed by problem_id for raw evidence binding")
    parser.add_argument("--require-problem-readback", action="store_true",
                        help="a problem the bench reader cannot read is a violation, not a note")
    args = parser.parse_args(argv)
    try:
        # The input is held to the problem schema too: a line the CLI would not have taken is not read back.
        problem_schema = jl.Validator.from_file(bc.SCHEMA_DIR / "problem_jsonl.schema.json")
        problems = list(bc.iter_jsonl(args.problems))
        for line_no, _raw, record in problems:
            faults = problem_schema.validate(record)
            if faults:
                raise bc.DataError(f"{Path(args.problems).name}:{line_no}: {faults[0]}")
        summaries = read_output(args.summary)
        # Given, an option is answered even when what it names is no path: that is a violation, not the
        # option's absence. And a strict read-back has nothing to be strict about without traces.
        if args.traces is not None and args.traces == "":
            raise bc.DataError("--traces: the path is empty")
        if args.require_problem_readback and args.traces is None:
            raise bc.DataError("--require-problem-readback needs --traces: without traces nothing is read back")
        traces = read_output(args.traces) if args.traces is not None else None
        manifest = load_manifest(args.manifest)
        if args.handoff_evidence is not None and args.handoff_evidence == "":
            raise bc.DataError("--handoff-evidence: the path is empty")
        raw_evidence = None
        if args.handoff_evidence:
            raw_evidence = {}
            for line_no, _raw, record in bc.iter_jsonl(args.handoff_evidence):
                pid = record.get("problem_id")
                if not isinstance(pid, str) or not pid or pid in raw_evidence:
                    raise bc.DataError(f"handoff evidence line {line_no}: missing or duplicate problem_id {pid!r}")
                raw_evidence[pid] = record
            if not raw_evidence:
                raise bc.DataError("--handoff-evidence must contain at least one record")
        errors, counts = verify(problems, summaries, traces, manifest, args.require_problem_readback, raw_evidence)
    except (bc.DataError, OSError, ValueError) as exc:
        print(f"verify_eval_output: {exc}")
        return 1
    return report(errors, counts)


if __name__ == "__main__":
    raise SystemExit(main())
