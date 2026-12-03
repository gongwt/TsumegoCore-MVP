// Independent translation unit verifying domain contract headers compile cleanly
// without any KataGo engine DTO headers (`engine_client.hpp`).
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"

namespace tsumego::v1::detail {

[[maybe_unused]] bool DomainTypesCompileStandalone() {
    TsumegoProblem problem;
    SolveReport report;
    SolverConfig config;
    return problem.initial_board.board_size == 19 &&
           report.stop_reason == StopReason::kBudgetExhausted &&
           config.default_max_visits == 800U;
}

} // namespace tsumego::v1::detail
