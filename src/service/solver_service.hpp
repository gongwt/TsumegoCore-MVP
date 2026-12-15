#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "engine/katago_client.hpp"
#include "engine/manifest_loader.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/katago_framed_solver.hpp"
#include "solver/tree_distiller.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

// ---------------- T5.1: the service under the JSONL evaluation CLI ------------------------------------------
//
// Three things are offered to a caller: reading one line of the problem exchange format into a
// `TsumegoProblem`, the summary line `tsumego-eval` prints for a solve, and a service that runs the real
// `KataGoFramedSolver` on an engine opened from a manifest, owning the coroutine and its wall-clock guard.

// What is wrong with one input line. `field` names the field of the problem record ("sgf",
// "budget.total_query_budget"); it is "line" when the text itself is not JSON or not a record.
struct ProblemImportError {
    std::string field;
    std::string reason;
};

struct ImportedProblem {
    std::string problem_id;
    TsumegoProblem problem; // `budget` holds the effective values
};

// Reads one line of the problem exchange format (bench/schemas/problem_jsonl.schema.json) into a
// `TsumegoProblem`. The line carries no line break.
//
// Refused, as a record that cannot stand for one problem: text that is blank, begins with a byte-order
// mark, holds a NUL byte, is not JSON, or is not a JSON object; a field that the schema does not know,
// lacks, or gets with the wrong type, name or range; a budget outside the
// schema's bounds (the trajectory could not carry it); an `sgf` or `history_base_board` that is not one
// node of setup properties with PL, or whose board is not 19x19 (the solver answers kInvalidProblemConfig
// for such a board, but it has no canonical input text, so no trajectory could be written for it); a base
// board whose PL differs from the colour of `pre_moves[0]` (a `TsumegoProblem` has no other place for it);
// a key that appears twice in one object. Integers must be written as integers. `purpose` and `expected`
// are checked for shape and then left alone: they annotate a record and take no part in a solve.
//
// Not judged here, because the solver reports each one as the problem's own stop reason: every other
// content of a record that does read, such as a ko point on a stone, a target that is not a stone, or a
// history that does not replay.
//
// `frozen_defaults.default_budget` is where the budget fields the record leaves out come from; a field
// the record states replaces it one by one.
[[nodiscard]] Expected<ImportedProblem, ProblemImportError> ImportProblemJsonLine(
    std::string_view line,
    const SolverConfig& frozen_defaults = {});

// The summary `tsumego-eval` prints for one solve, as `bench/schemas/eval_summary.schema.json` has it:
// the eleven fields in the schema's order, no line break, UTF-8. Candidates, budget and SGF travel with
// the trajectory instead.
[[nodiscard]] std::string FormatEvalSummaryJson(const SolveReport& report, std::string_view problem_id);

// What one solve takes from the engine manifest.
struct SolverServiceConfig {
    SolverConfig solver_config;                 // frozen defaults; default_budget backs omitted budget fields
    FramingConfig framing_config;
    KataGoOverrideSettings override_settings;
    std::string manifest_sha256 = std::string(64U, '0');

    // The manifest's solver_config when it froze one, the SolverConfig defaults otherwise.
    [[nodiscard]] static SolverServiceConfig FromManifest(const EngineManifest& manifest);
};

// The wall-clock guard of one solve. The solver keeps the problem's own deadline, `budget.timeout_ms`:
// it stops the queries in flight when the deadline passes and answers within moments after. The guard is
// for a solve that does not: it is stopped `stop_grace` after its deadline, and when it has still not
// returned `abandon_grace` after that, the caller gets kSolveHung instead of a result.
struct SolverServiceOptions {
    std::chrono::milliseconds stop_grace{60000};
    std::chrono::milliseconds abandon_grace{60000};
};

enum class SolverServiceErrorCode : std::uint8_t {
    kConfiguration = 1, // the manifest does not describe an engine that can be started
    kEngine = 2,        // the engine could not be started
    kSolveHung = 3,     // stopped, and still not returned
    kSolveFailed = 4,   // the solve ended in an exception
    kClosed = 5,        // asked of a service that is shutting down
};

struct SolverServiceError {
    SolverServiceErrorCode code = SolverServiceErrorCode::kEngine;
    std::string message;
};

// Runs the real `KataGoFramedSolver` on one engine for as many problems as it is asked.
//
// `Solve` blocks its caller and may be called from several threads at once; every solve is a coroutine
// on an executor the service owns, on a thread of its own. The report is the solver's, unshortened,
// bound to the export context of the same run: the caller serializes it with `SerializeTrajectoryRecordJson`.
//
// A solve is also ended by the caller: a stop on the token given to `Solve` reaches the solver, which
// answers with its cancelled report. `sink` is read on the service's thread; it has to stay valid until
// `Solve` returns, as the solver's own contract asks, and nothing reaches it after that.
class TsumegoSolverService {
public:
    // Starts the engines the manifest describes. `manifest` is the one the caller loaded and verified
    // (LoadEngineManifest, kCore for an engine that will be started).
    [[nodiscard]] static Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> Open(
        const EngineManifest& manifest,
        SolverServiceOptions options = {});

    // The service around an engine the caller already holds, and goes on holding with it: a client of its
    // own making, a scripted one.
    [[nodiscard]] static Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> Create(
        std::shared_ptr<IKataGoClient> engine,
        SolverServiceConfig config,
        SolverServiceOptions options = {});

    ~TsumegoSolverService();

    TsumegoSolverService(const TsumegoSolverService&) = delete;
    TsumegoSolverService& operator=(const TsumegoSolverService&) = delete;

    [[nodiscard]] const SolverServiceConfig& config() const noexcept;

    // The client as a KataGoClient: its statistics are the client's. nullptr around an injected engine.
    [[nodiscard]] const KataGoClient* engine() const noexcept;

    [[nodiscard]] Expected<SolveWithExportResult, SolverServiceError> Solve(
        const TsumegoProblem& problem,
        std::string_view problem_id,
        std::stop_token stop = {},
        ISolveProgressSink* sink = nullptr) const;

private:
    struct Core;
    explicit TsumegoSolverService(std::shared_ptr<Core> core) noexcept;
    static Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> Launch(std::shared_ptr<Core> core);

    std::shared_ptr<Core> core_;
};

} // namespace tsumego::v1
