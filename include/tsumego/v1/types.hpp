#pragma once

#include <array>
#include <bit>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>

#include <tl/expected.hpp>

namespace tsumego::v1 {

inline constexpr uint8_t kDefaultBoardSize = 19;
inline constexpr uint16_t kBoardIntersections = 361;
inline constexpr uint16_t kPassMoveIndex = 361;

template <typename T, typename E>
using Expected = tl::expected<T, E>; // 锁定 vcpkg tl-expected，零异常跨层传错

enum class Color : uint8_t {
    kEmpty = 0,
    kBlack = 1,
    kWhite = 2,
};

constexpr Color OppositeColor(Color color) noexcept {
    if (color == Color::kBlack) {
        return Color::kWhite;
    }
    if (color == Color::kWhite) {
        return Color::kBlack;
    }
    return Color::kEmpty;
}

struct Coord {
    uint8_t row = 0; // 0..18，从左上角 (0,0) 起，全仓统一固定映射至 SGF aa..ss
    uint8_t col = 0;

    auto operator<=>(const Coord&) const = default;

    [[nodiscard]] constexpr bool is_valid(uint8_t board_size = kDefaultBoardSize) const noexcept {
        return row < board_size && col < board_size;
    }
};

struct MoveOrPass {
    uint16_t index = kPassMoveIndex; // 0..360 为 row * 19 + col；361 表示 pass；固定坐标序即 index 升序

    [[nodiscard]] constexpr bool is_pass() const noexcept {
        return index == kPassMoveIndex;
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return index <= kPassMoveIndex;
    }

    [[nodiscard]] constexpr Coord to_coord() const noexcept {
        return Coord{
            static_cast<uint8_t>(index / kDefaultBoardSize),
            static_cast<uint8_t>(index % kDefaultBoardSize),
        };
    }

    [[nodiscard]] static constexpr MoveOrPass from_coord(Coord coord) noexcept {
        return MoveOrPass{
            static_cast<uint16_t>(
                static_cast<uint16_t>(coord.row) * kDefaultBoardSize + coord.col),
        };
    }

    [[nodiscard]] static constexpr MoveOrPass pass() noexcept {
        return MoveOrPass{kPassMoveIndex};
    }

    auto operator<=>(const MoveOrPass&) const = default;
};

struct ColoredMove {
    Color color = Color::kBlack;
    MoveOrPass move;

    auto operator<=>(const ColoredMove&) const = default;
};

struct BitMask361 {
    static constexpr uint64_t kLastWordMask = (uint64_t{1} << 41U) - 1U; // 361 - 320 = 41 valid bits

    std::array<uint64_t, 6> words{}; // 覆盖 361 个交叉点（<bit> std::popcount / std::countr_zero）

    auto operator<=>(const BitMask361&) const = default;

    [[nodiscard]] constexpr bool test(uint16_t idx) const noexcept {
        if (idx >= kBoardIntersections) {
            return false;
        }
        return ((words[idx >> 6U] >> (idx & 63U)) & uint64_t{1}) != 0U;
    }

    [[nodiscard]] constexpr bool test(Coord coord) const noexcept {
        return coord.is_valid() && test(MoveOrPass::from_coord(coord).index);
    }

    constexpr void set(uint16_t idx) noexcept {
        if (idx < kBoardIntersections) {
            words[idx >> 6U] |= (uint64_t{1} << (idx & 63U));
        }
    }

    constexpr void set(Coord coord) noexcept {
        if (coord.is_valid()) {
            set(MoveOrPass::from_coord(coord).index);
        }
    }

    constexpr void reset(uint16_t idx) noexcept {
        if (idx < kBoardIntersections) {
            words[idx >> 6U] &= ~(uint64_t{1} << (idx & 63U));
        }
    }

    constexpr void reset(Coord coord) noexcept {
        if (coord.is_valid()) {
            reset(MoveOrPass::from_coord(coord).index);
        }
    }

    [[nodiscard]] constexpr uint32_t count() const noexcept {
        uint32_t total = 0;
        for (std::size_t i = 0; i < 5; ++i) {
            total += static_cast<uint32_t>(std::popcount(words[i]));
        }
        total += static_cast<uint32_t>(std::popcount(words[5] & kLastWordMask));
        return total;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return count() == 0U;
    }

    [[nodiscard]] constexpr BitMask361 operator|(const BitMask361& rhs) const noexcept {
        BitMask361 out;
        for (std::size_t i = 0; i < 6; ++i) {
            out.words[i] = words[i] | rhs.words[i];
        }
        out.words[5] &= kLastWordMask;
        return out;
    }

    [[nodiscard]] constexpr BitMask361 operator&(const BitMask361& rhs) const noexcept {
        BitMask361 out;
        for (std::size_t i = 0; i < 6; ++i) {
            out.words[i] = words[i] & rhs.words[i];
        }
        out.words[5] &= kLastWordMask;
        return out;
    }

    [[nodiscard]] constexpr BitMask361 operator^(const BitMask361& rhs) const noexcept {
        BitMask361 out;
        for (std::size_t i = 0; i < 6; ++i) {
            out.words[i] = words[i] ^ rhs.words[i];
        }
        out.words[5] &= kLastWordMask;
        return out;
    }

    [[nodiscard]] constexpr BitMask361 operator~() const noexcept {
        BitMask361 out;
        for (std::size_t i = 0; i < 5; ++i) {
            out.words[i] = ~words[i];
        }
        out.words[5] = (~words[5]) & kLastWordMask;
        return out;
    }
};

struct BoardState {
    uint8_t board_size = kDefaultBoardSize; // 默认且一期仅支持 19；非 19 触发 StopReason::kInvalidProblemConfig
    BitMask361 black_stones;
    BitMask361 white_stones;
    std::optional<Coord> simple_ko_point;
    uint64_t position_hash = 0; // 纯黑白棋子布局 Zobrist 键（不含行棋方/劫点）；PSK 历史与搜索 TT 键由 BoardHistory 组合维护
};

struct ErrorDetail {
    std::string field;                        // 触发问题的字段或阶段（如 "board_size" / "acceptable_statuses" / "rules"）
    std::string reason;                       // 结构化可读错误说明
    std::optional<std::string> query_id;      // 引擎报错时关联的 KataGo query_id
    std::optional<std::string> actual_rules;  // KataGo 替换规则警告返回时的实际 rules 字符串
};

} // namespace tsumego::v1
