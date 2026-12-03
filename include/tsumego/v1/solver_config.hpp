#pragma once

#include <cstdint>

#include "tsumego/v1/problem_report.hpp"

namespace tsumego::v1 {

enum class RoiTiebreakConflictPolicy : uint8_t {
    kUseMean                  = 0, // 采用严苛/宽松两探针 ROI 局部目差算术均值
    kSkipScoreKeyOnConflict   = 1  // 若同并列组在严苛/宽松探针目差次序相反，则跳过目差键沿用后续破平键
};

// 只读求解器配置结构体；初始阈值为默认参考值，正式盲测前须经 200 题调参集标定并随 engine_manifest.json 冻结
struct SolverConfig {
    double theta_unconditional_alive = 0.65;
    double theta_unconditional_dead  = -0.65;
    double theta_ko_alive            = 0.60;
    double theta_ko_dead             = -0.60;
    double theta_dame_neutral        = 0.35;
    double probe_stability_max_diff  = 0.10;
    double suboptimal_score_gap      = 0.60;
    double ko_swing_alpha            = 2.0;

    uint8_t closed_roi_margin        = 2;
    uint8_t semi_open_roi_margin_min = 3;
    uint8_t semi_open_roi_margin_max = 4;

    bool enable_neutral_sente_dame_test = true;
    RoiTiebreakConflictPolicy roi_tiebreak_conflict_policy = RoiTiebreakConflictPolicy::kUseMean;

    uint32_t default_max_visits = 800;
    uint32_t allow_until_depth  = 1000000000U;
    QueryBudgetConfig default_budget;
};

} // namespace tsumego::v1
