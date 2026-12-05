#include "common/sgf_codec.hpp"

#include <cctype>
#include <cstddef>
#include <string>
#include <utility>

#include "common/zobrist.hpp"

namespace tsumego::v1 {
namespace {

inline constexpr uint8_t kMaxSgfBoardSize = 52U;
inline constexpr std::size_t kMaxVariationDepth = 512U;
inline constexpr std::string_view kGtpColumns = "ABCDEFGHJKLMNOPQRST";

SgfError MakeSgfError(
    SgfErrorCode code,
    std::string field,
    std::string reason) {
    return SgfError{
        .code = code,
        .detail = ErrorDetail{
            .field = std::move(field),
            .reason = std::move(reason),
            .query_id = std::nullopt,
            .actual_rules = std::nullopt,
        },
    };
}

bool IsValidSgfBoardSize(uint8_t board_size) noexcept {
    return board_size >= 1U && board_size <= kMaxSgfBoardSize;
}

std::optional<uint8_t> DecodeSgfAxis(char ch) noexcept {
    if (ch >= 'a' && ch <= 'z') {
        return static_cast<uint8_t>(ch - 'a');
    }
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<uint8_t>(26 + (ch - 'A'));
    }
    return std::nullopt;
}

std::optional<char> EncodeSgfAxis(uint8_t v) noexcept {
    if (v < 26U) {
        return static_cast<char>('a' + v);
    }
    if (v < 52U) {
        return static_cast<char>('A' + (v - 26U));
    }
    return std::nullopt;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

std::optional<int> ParseStrictPositiveInt(std::string_view text, int max_val) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    int value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10 + (ch - '0');
        if (value > max_val) {
            return std::nullopt;
        }
    }
    return value;
}

bool ConsumeSgfLinebreak(std::string_view text, std::size_t& i) noexcept {
    if (i >= text.size()) {
        return false;
    }
    if (text[i] == '\r') {
        ++i;
        if (i < text.size() && text[i] == '\n') {
            ++i;
        }
        return true;
    }
    if (text[i] == '\n') {
        ++i;
        if (i < text.size() && text[i] == '\r') {
            ++i;
        }
        return true;
    }
    return false;
}

bool IsSgfNonLinebreakWs(char ch) noexcept {
    return ch == '\t' || ch == '\v' || ch == '\f';
}

std::string DecodeSgfString(std::string_view raw, bool keep_hard_newlines) {
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0U;
    while (i < raw.size()) {
        const char ch = raw[i];
        if (ch == '\\' && i + 1U < raw.size()) {
            std::size_t after_escape = i + 1U;
            if (ConsumeSgfLinebreak(raw, after_escape)) {
                i = after_escape;
                continue;
            }
            const char next = raw[i + 1U];
            out.push_back(IsSgfNonLinebreakWs(next) ? ' ' : next);
            i += 2U;
            continue;
        }
        if (ConsumeSgfLinebreak(raw, i)) {
            out.push_back(keep_hard_newlines ? '\n' : ' ');
            continue;
        }
        out.push_back(IsSgfNonLinebreakWs(ch) ? ' ' : ch);
        ++i;
    }
    return out;
}

std::string DecodeSgfText(std::string_view raw) {
    return DecodeSgfString(raw, true);
}

std::string DecodeSgfSimpleText(std::string_view raw) {
    return DecodeSgfString(raw, false);
}

std::string EncodeSgfString(std::string_view text, bool preserve_newlines, bool escape_colon) {
    std::string out;
    out.reserve(text.size() + 8U);
    std::size_t i = 0U;
    while (i < text.size()) {
        if (ConsumeSgfLinebreak(text, i)) {
            out.push_back(preserve_newlines ? '\n' : ' ');
            continue;
        }
        const char ch = text[i++];
        if (IsSgfNonLinebreakWs(ch)) {
            out.push_back(' ');
            continue;
        }
        if (ch == '\\' || ch == ']' || (escape_colon && ch == ':')) {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

std::string EncodeSgfText(std::string_view text) {
    return EncodeSgfString(text, true, false);
}

std::string EncodeSgfSimpleText(std::string_view text, bool escape_colon) {
    return EncodeSgfString(text, false, escape_colon);
}

bool IsUtf8Continuation(unsigned char b) noexcept {
    return (b & 0xC0U) == 0x80U;
}

bool IsValidUtf8(std::string_view s) noexcept {
    std::size_t i = 0U;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 <= 0x7FU) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2U && b0 <= 0xDFU) {
            if (i + 1U >= s.size() || !IsUtf8Continuation(static_cast<unsigned char>(s[i + 1U]))) {
                return false;
            }
            i += 2U;
            continue;
        }
        if (b0 == 0xE0U) {
            if (i + 2U >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
            if (b1 < 0xA0U || b1 > 0xBFU || !IsUtf8Continuation(b2)) {
                return false;
            }
            i += 3U;
            continue;
        }
        if ((b0 >= 0xE1U && b0 <= 0xECU) || (b0 >= 0xEEU && b0 <= 0xEFU)) {
            if (i + 2U >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
            if (!IsUtf8Continuation(b1) || !IsUtf8Continuation(b2)) {
                return false;
            }
            i += 3U;
            continue;
        }
        if (b0 == 0xEDU) {
            if (i + 2U >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
            if (b1 < 0x80U || b1 > 0x9FU || !IsUtf8Continuation(b2)) {
                return false;
            }
            i += 3U;
            continue;
        }
        if (b0 == 0xF0U) {
            if (i + 3U >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3U]);
            if (b1 < 0x90U || b1 > 0xBFU || !IsUtf8Continuation(b2) || !IsUtf8Continuation(b3)) {
                return false;
            }
            i += 4U;
            continue;
        }
        if (b0 >= 0xF1U && b0 <= 0xF3U) {
            if (i + 3U >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3U]);
            if (!IsUtf8Continuation(b1) || !IsUtf8Continuation(b2) || !IsUtf8Continuation(b3)) {
                return false;
            }
            i += 4U;
            continue;
        }
        if (b0 == 0xF4U) {
            if (i + 3U >= s.size()) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1U]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2U]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3U]);
            if (b1 < 0x80U || b1 > 0x8FU || !IsUtf8Continuation(b2) || !IsUtf8Continuation(b3)) {
                return false;
            }
            i += 4U;
            continue;
        }
        return false;
    }
    return true;
}

bool IsPureAscii(std::string_view s) noexcept {
    for (const char ch : s) {
        if (static_cast<unsigned char>(ch) >= 0x80U) {
            return false;
        }
    }
    return true;
}

std::string Latin1ToUtf8(std::string_view s) {
    if (IsPureAscii(s)) {
        return std::string(s);
    }
    std::string out;
    out.reserve(s.size() * 2U);
    for (const char ch : s) {
        const unsigned char b = static_cast<unsigned char>(ch);
        if (b < 0x80U) {
            out.push_back(static_cast<char>(b));
        } else {
            out.push_back(static_cast<char>(0xC0U | (b >> 6U)));
            out.push_back(static_cast<char>(0x80U | (b & 0x3FU)));
        }
    }
    return out;
}

enum class SgfCharsetMode : uint8_t {
    kLatin1 = 0,
    kUtf8 = 1,
    kAscii = 2,
};

Expected<std::string, SgfError> NormalizeDecodedCharset(
    std::string decoded,
    SgfCharsetMode mode) {
    switch (mode) {
    case SgfCharsetMode::kUtf8:
        if (!IsValidUtf8(decoded)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kUnsupportedFormatOrGame,
                "CA",
                "Text contains invalid UTF-8 bytes under CA[UTF-8]."));
        }
        return decoded;
    case SgfCharsetMode::kAscii:
        if (!IsPureAscii(decoded)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kUnsupportedFormatOrGame,
                "CA",
                "Text contains non-ASCII bytes under CA[US-ASCII]."));
        }
        return decoded;
    case SgfCharsetMode::kLatin1:
        return Latin1ToUtf8(decoded);
    }
    return decoded;
}

Expected<std::optional<MoveOrPass>, SgfError> ParseSgfMovePropertyValue(
    std::string_view text,
    uint8_t board_size,
    const char* field_name) {
    if (text.empty() || (board_size <= kDefaultBoardSize && text == "tt")) {
        if (board_size != kDefaultBoardSize) {
            return std::optional<MoveOrPass>{std::nullopt};
        }
        return std::optional<MoveOrPass>{MoveOrPass::pass()};
    }
    auto coord = ParseSgfCoord(text, board_size);
    if (!coord) {
        coord.error().detail.field = field_name;
        return tl::unexpected(std::move(coord.error()));
    }
    if (board_size != kDefaultBoardSize) {
        return std::optional<MoveOrPass>{std::nullopt};
    }
    return std::optional<MoveOrPass>{MoveOrPass::from_coord(*coord)};
}

bool ContainsCoord(const std::vector<Coord>& coords, Coord target) noexcept {
    for (const Coord c : coords) {
        if (c == target) {
            return true;
        }
    }
    return false;
}

Expected<void, SgfError> CheckNoDuplicateCoord(
    const char* prop_name,
    const std::vector<Coord>& coords) {
    for (std::size_t i = 0; i < coords.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            if (coords[i] == coords[j]) {
                return tl::unexpected(MakeSgfError(
                    SgfErrorCode::kConflictingSetupStones,
                    prop_name,
                    std::string(prop_name) + " contains duplicate coordinate."));
            }
        }
    }
    return {};
}

Expected<void, SgfError> ValidateSetupStoneConflicts(
    const std::vector<Coord>& add_black,
    const std::vector<Coord>& add_white,
    const std::vector<Coord>& add_empty) {
    for (const Coord c : add_black) {
        if (ContainsCoord(add_white, c) || ContainsCoord(add_empty, c)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kConflictingSetupStones,
                "AB",
                "Conflicting coordinates between AB, AW, and AE in the same node."));
        }
    }
    for (const Coord c : add_white) {
        if (ContainsCoord(add_empty, c)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kConflictingSetupStones,
                "AW",
                "Conflicting coordinates between AW and AE in the same node."));
        }
    }
    return {};
}

Expected<void, SgfError> AppendPointOrRectangle(
    std::string_view value,
    uint8_t board_size,
    const char* prop_name,
    std::vector<Coord>& dest) {
    if (value.empty()) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidCoord,
            prop_name,
            std::string(prop_name) + " contains an empty coordinate value."));
    }
    const std::size_t colon = value.find(':');
    if (colon == std::string_view::npos) {
        auto c = ParseSgfCoord(value, board_size);
        if (!c) {
            c.error().detail.field = prop_name;
            return tl::unexpected(std::move(c.error()));
        }
        if (ContainsCoord(dest, *c)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kConflictingSetupStones,
                prop_name,
                std::string(prop_name) + " contains duplicate coordinate."));
        }
        dest.push_back(*c);
        return {};
    }

    const std::string_view left = value.substr(0, colon);
    const std::string_view right = value.substr(colon + 1U);
    auto c1 = ParseSgfCoord(left, board_size);
    if (!c1) {
        c1.error().detail.field = prop_name;
        return tl::unexpected(std::move(c1.error()));
    }
    auto c2 = ParseSgfCoord(right, board_size);
    if (!c2) {
        c2.error().detail.field = prop_name;
        return tl::unexpected(std::move(c2.error()));
    }
    if (c1->col > c2->col || c1->row > c2->row) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidCoord,
            prop_name,
            std::string(prop_name) + " compressed rectangle must have top-left <= bottom-right."));
    }
    for (uint8_t r = c1->row; r <= c2->row; ++r) {
        for (uint8_t c = c1->col; c <= c2->col; ++c) {
            const Coord pt{r, c};
            if (ContainsCoord(dest, pt)) {
                return tl::unexpected(MakeSgfError(
                    SgfErrorCode::kConflictingSetupStones,
                    prop_name,
                    std::string(prop_name) + " contains duplicate coordinate in rectangle."));
            }
            dest.push_back(pt);
        }
    }
    return {};
}

Expected<uint8_t, SgfError> ParseSzValue(std::string_view raw) {
    const std::size_t colon = raw.find(':');
    if (colon == std::string_view::npos) {
        const auto sz = ParseStrictPositiveInt(raw, kMaxSgfBoardSize);
        if (!sz.has_value() || *sz < 1) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kInvalidBoardSize,
                "board_size",
                "Invalid SZ property value '" + std::string(raw) + "'."));
        }
        return static_cast<uint8_t>(*sz);
    }

    const std::string_view cols_str = raw.substr(0, colon);
    const std::string_view rows_str = raw.substr(colon + 1U);
    const auto cols = ParseStrictPositiveInt(cols_str, kMaxSgfBoardSize);
    const auto rows = ParseStrictPositiveInt(rows_str, kMaxSgfBoardSize);
    if (!cols.has_value() || !rows.has_value() || *cols < 1 || *rows < 1 || *cols != *rows) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidBoardSize,
            "board_size",
            "Unsupported or rectangular SZ property '" + std::string(raw) + "'."));
    }
    return static_cast<uint8_t>(*cols);
}

struct RawProperty {
    std::string_view ident;
    std::vector<std::string_view> values;
};

class ZeroCopySgfParser {
public:
    explicit ZeroCopySgfParser(std::string_view src) noexcept : src_(src) {}

    [[nodiscard]] Expected<SgfTree, SgfError> parse_single_tree() {
        skip_ws();
        if (at_eof()) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kSyntaxError,
                "sgf",
                "Empty SGF input."));
        }
        auto tree = parse_game_tree();
        if (!tree) {
            return tree;
        }
        skip_ws();
        if (!at_eof()) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kSyntaxError,
                "sgf",
                "Unexpected trailing content after root game tree."));
        }
        return tree;
    }

    [[nodiscard]] Expected<std::vector<SgfTree>, SgfError> parse_collection() {
        std::vector<SgfTree> trees;
        skip_ws();
        if (at_eof()) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kSyntaxError,
                "sgf",
                "Empty SGF collection input."));
        }
        while (!at_eof()) {
            auto tree = parse_game_tree();
            if (!tree) {
                return tl::unexpected(std::move(tree.error()));
            }
            trees.push_back(std::move(*tree));
            skip_ws();
        }
        return trees;
    }

private:
    bool at_eof() const noexcept { return pos_ >= src_.size(); }

    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            const char ch = src_[pos_];
            if (ch == ' ' || ch == '\t' || ch == '\n' ||
                ch == '\r' || ch == '\v' || ch == '\f') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    Expected<std::vector<RawProperty>, SgfError> scan_raw_node() {
        // Consumes leading ';'
        ++pos_;
        std::vector<RawProperty> props;
        skip_ws();
        while (pos_ < src_.size() && src_[pos_] >= 'A' && src_[pos_] <= 'Z') {
            const std::size_t id_start = pos_;
            while (pos_ < src_.size() && src_[pos_] >= 'A' && src_[pos_] <= 'Z') {
                ++pos_;
            }
            const std::string_view ident = src_.substr(id_start, pos_ - id_start);

            for (const RawProperty& prev : props) {
                if (prev.ident == ident) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kDuplicateProperty,
                        std::string(ident),
                        "Duplicate property '" + std::string(ident) + "' in the same SGF node."));
                }
            }

            RawProperty prop;
            prop.ident = ident;
            skip_ws();
            while (pos_ < src_.size() && src_[pos_] == '[') {
                ++pos_;
                const std::size_t val_start = pos_;
                bool closed = false;
                while (pos_ < src_.size()) {
                    const char ch = src_[pos_];
                    if (ch == '\\') {
                        if (pos_ + 1U >= src_.size()) {
                            return tl::unexpected(MakeSgfError(
                                SgfErrorCode::kSyntaxError,
                                std::string(ident),
                                "Unterminated escape sequence inside property value."));
                        }
                        pos_ += 2U;
                        continue;
                    }
                    if (ch == ']') {
                        prop.values.push_back(src_.substr(val_start, pos_ - val_start));
                        ++pos_;
                        closed = true;
                        break;
                    }
                    ++pos_;
                }
                if (!closed) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kSyntaxError,
                        std::string(ident),
                        "Unterminated '[' property value."));
                }
                skip_ws();
            }
            if (prop.values.empty()) {
                return tl::unexpected(MakeSgfError(
                    SgfErrorCode::kSyntaxError,
                    std::string(ident),
                    "Property '" + std::string(ident) + "' has no '[...]' value."));
            }
            props.push_back(std::move(prop));
            skip_ws();
        }
        return props;
    }

    Expected<SgfNode, SgfError> decode_node(
        const std::vector<RawProperty>& props,
        bool is_root,
        SgfTree& tree) {
        SgfNode node;
        bool has_move = false;
        bool has_setup = false;

        if (is_root) {
            for (const RawProperty& prop : props) {
                if (prop.ident == "FF") {
                    if (prop.values.size() != 1U) {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kUnsupportedFormatOrGame,
                            "FF",
                            "FF must have exactly one value."));
                    }
                    const auto ff = ParseStrictPositiveInt(prop.values[0], 4);
                    if (!ff.has_value() || *ff < 1 || *ff > 4) {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kUnsupportedFormatOrGame,
                            "FF",
                            "Unsupported SGF FF version '" + std::string(prop.values[0]) + "'."));
                    }
                } else if (prop.ident == "GM") {
                    if (prop.values.size() != 1U || prop.values[0] != "1") {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kUnsupportedFormatOrGame,
                            "GM",
                            "Only Go (GM[1]) is supported."));
                    }
                } else if (prop.ident == "SZ") {
                    if (prop.values.size() != 1U) {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kInvalidBoardSize,
                            "board_size",
                            "SZ must have exactly one value."));
                    }
                    auto sz = ParseSzValue(prop.values[0]);
                    if (!sz) {
                        return tl::unexpected(std::move(sz.error()));
                    }
                    tree.board_size = *sz;
                } else if (prop.ident == "CA") {
                    if (prop.values.size() != 1U) {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kUnsupportedFormatOrGame,
                            "CA",
                            "CA must have exactly one value."));
                    }
                    const std::string ca = DecodeSgfSimpleText(prop.values[0]);
                    if (EqualsIgnoreCaseAscii(ca, "UTF-8") ||
                        EqualsIgnoreCaseAscii(ca, "UTF8")) {
                        charset_mode_ = SgfCharsetMode::kUtf8;
                    } else if (EqualsIgnoreCaseAscii(ca, "US-ASCII") ||
                               EqualsIgnoreCaseAscii(ca, "ASCII")) {
                        charset_mode_ = SgfCharsetMode::kAscii;
                    } else if (EqualsIgnoreCaseAscii(ca, "ISO-8859-1") ||
                               EqualsIgnoreCaseAscii(ca, "ISO_8859-1") ||
                               EqualsIgnoreCaseAscii(ca, "LATIN1") ||
                               EqualsIgnoreCaseAscii(ca, "LATIN-1")) {
                        charset_mode_ = SgfCharsetMode::kLatin1;
                    } else {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kUnsupportedFormatOrGame,
                            "CA",
                            "Unsupported CA charset '" + ca + "'."));
                    }
                }
            }
        }

        const uint8_t bsize = tree.board_size;

        for (const RawProperty& prop : props) {
            const std::string_view id = prop.ident;
            if (id == "FF" || id == "GM" || id == "SZ" || id == "CA") {
                if (!is_root) {
                    if (id == "SZ") {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kInvalidBoardSize,
                            "board_size",
                            "SZ property is only permitted on the root node."));
                    }
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kUnsupportedFormatOrGame,
                        std::string(id),
                        std::string(id) + " property is only permitted on the root node."));
                }
                continue;
            }
            if (id == "GC") {
                if (!is_root || prop.values.size() != 1U) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kSyntaxError,
                        "GC",
                        "GC property must appear on the root node with a single value."));
                }
                auto gc = NormalizeDecodedCharset(DecodeSgfText(prop.values[0]), charset_mode_);
                if (!gc) {
                    return tl::unexpected(std::move(gc.error()));
                }
                tree.game_comment = std::move(*gc);
                continue;
            }
            if (id == "C") {
                if (prop.values.size() != 1U) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kSyntaxError,
                        "C",
                        "C property must have a single value."));
                }
                auto comment = NormalizeDecodedCharset(DecodeSgfText(prop.values[0]), charset_mode_);
                if (!comment) {
                    return tl::unexpected(std::move(comment.error()));
                }
                node.comment = std::move(*comment);
                continue;
            }
            if (id == "PL") {
                has_setup = true;
                if (prop.values.size() != 1U) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kInvalidPlayer,
                        "PL",
                        "PL property must have a single value."));
                }
                if (prop.values[0] == "B") {
                    node.player_to_move = Color::kBlack;
                } else if (prop.values[0] == "W") {
                    node.player_to_move = Color::kWhite;
                } else {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kInvalidPlayer,
                        "PL",
                        "PL must be 'B' or 'W'."));
                }
                continue;
            }
            if (id == "B" || id == "W") {
                if (has_move) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kMixedMoveAndSetup,
                        std::string(id),
                        "Node cannot contain both B and W move properties."));
                }
                has_move = true;
                if (prop.values.size() != 1U) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kInvalidMove,
                        std::string(id),
                        "Move property must have exactly one value."));
                }
                auto move = ParseSgfMovePropertyValue(
                    prop.values[0], bsize, (id == "B") ? "B" : "W");
                if (!move) {
                    return tl::unexpected(std::move(move.error()));
                }
                if (move->has_value()) {
                    node.move = ColoredMove{
                        .color = (id == "B") ? Color::kBlack : Color::kWhite,
                        .move = **move,
                    };
                }
                continue;
            }
            if (id == "AB" || id == "AW" || id == "AE") {
                has_setup = true;
                std::vector<Coord>& target =
                    (id == "AB") ? node.add_black
                                 : (id == "AW" ? node.add_white : node.add_empty);
                const char* pname = (id == "AB") ? "AB" : (id == "AW" ? "AW" : "AE");
                for (const std::string_view val : prop.values) {
                    if (auto res = AppendPointOrRectangle(val, bsize, pname, target); !res) {
                        return tl::unexpected(std::move(res.error()));
                    }
                }
                continue;
            }
            if (id == "SQ" || id == "TR" || id == "MA") {
                std::vector<Coord>& target =
                    (id == "SQ") ? node.squares
                                 : (id == "TR" ? node.triangles : node.marks);
                const char* pname = (id == "SQ") ? "SQ" : (id == "TR" ? "TR" : "MA");
                for (const std::string_view val : prop.values) {
                    if (auto res = AppendPointOrRectangle(val, bsize, pname, target); !res) {
                        return tl::unexpected(std::move(res.error()));
                    }
                }
                continue;
            }
            if (id == "LB") {
                for (const std::string_view val : prop.values) {
                    std::size_t colon = std::string_view::npos;
                    for (std::size_t k = 0; k < val.size(); ++k) {
                        if (val[k] == '\\' && k + 1U < val.size()) {
                            ++k;
                            continue;
                        }
                        if (val[k] == ':') {
                            colon = k;
                            break;
                        }
                    }
                    if (colon == std::string_view::npos) {
                        return tl::unexpected(MakeSgfError(
                            SgfErrorCode::kInvalidLabel,
                            "LB",
                            "LB value must have '<coord>:<text>' format."));
                    }
                    auto coord = ParseSgfCoord(val.substr(0, colon), bsize);
                    if (!coord) {
                        coord.error().detail.field = "LB";
                        return tl::unexpected(std::move(coord.error()));
                    }
                    for (const SgfLabel& existing : node.labels) {
                        if (existing.coord == *coord) {
                            return tl::unexpected(MakeSgfError(
                                SgfErrorCode::kInvalidLabel,
                                "LB",
                                "Duplicate LB coordinate in the same node."));
                        }
                    }
                    auto label_text = NormalizeDecodedCharset(
                        DecodeSgfSimpleText(val.substr(colon + 1U)),
                        charset_mode_);
                    if (!label_text) {
                        return tl::unexpected(std::move(label_text.error()));
                    }
                    node.labels.push_back(SgfLabel{
                        .coord = *coord,
                        .text = std::move(*label_text),
                    });
                }
                continue;
            }
            // Unknown FF[4] property: already syntactically validated above; ignore.
        }

        if (has_move && has_setup) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kMixedMoveAndSetup,
                "sgf",
                "Node cannot mix B/W move properties with AB/AW/AE/PL setup properties."));
        }

        if (auto conflicts = ValidateSetupStoneConflicts(
                node.add_black, node.add_white, node.add_empty);
            !conflicts) {
            return tl::unexpected(std::move(conflicts.error()));
        }

        return node;
    }

    Expected<SgfTree, SgfError> parse_game_tree() {
        SgfTree tree;
        charset_mode_ = SgfCharsetMode::kLatin1;
        skip_ws();
        if (pos_ >= src_.size() || src_[pos_] != '(') {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kSyntaxError,
                "sgf",
                "Expected '(' at start of SGF game tree."));
        }
        auto root_node = parse_branch(true, tree, 0U);
        if (!root_node) {
            return tl::unexpected(std::move(root_node.error()));
        }
        tree.root = std::move(*root_node);
        return tree;
    }

    Expected<SgfNode, SgfError> parse_branch(
        bool is_tree_root,
        SgfTree& tree,
        std::size_t depth) {
        if (depth > kMaxVariationDepth) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kVariationDepthExceeded,
                "sgf",
                "SGF variation nesting depth exceeds maximum limit."));
        }
        // Consumes '('
        ++pos_;
        skip_ws();
        if (pos_ >= src_.size() || src_[pos_] != ';') {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kSyntaxError,
                "sgf",
                "Expected ';' node inside SGF game tree."));
        }

        auto first_raw = scan_raw_node();
        if (!first_raw) {
            return tl::unexpected(std::move(first_raw.error()));
        }
        auto first_node = decode_node(*first_raw, is_tree_root, tree);
        if (!first_node) {
            return tl::unexpected(std::move(first_node.error()));
        }

        std::vector<SgfNode> chain;
        chain.push_back(std::move(*first_node));

        skip_ws();
        while (pos_ < src_.size() && src_[pos_] == ';') {
            auto next_raw = scan_raw_node();
            if (!next_raw) {
                return tl::unexpected(std::move(next_raw.error()));
            }
            auto next_node = decode_node(*next_raw, false, tree);
            if (!next_node) {
                return tl::unexpected(std::move(next_node.error()));
            }
            chain.push_back(std::move(*next_node));
            skip_ws();
        }

        std::vector<SgfNode> child_variations;
        while (pos_ < src_.size() && src_[pos_] == '(') {
            auto sub = parse_branch(false, tree, depth + 1U);
            if (!sub) {
                return tl::unexpected(std::move(sub.error()));
            }
            child_variations.push_back(std::move(*sub));
            skip_ws();
        }

        if (pos_ >= src_.size() || src_[pos_] != ')') {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kSyntaxError,
                "sgf",
                "Expected ')' to close SGF game tree."));
        }
        ++pos_;

        chain.back().children = std::move(child_variations);
        for (std::size_t i = chain.size() - 1U; i > 0U; --i) {
            chain[i - 1U].children.push_back(std::move(chain[i]));
        }
        return std::move(chain[0]);
    }

    std::string_view src_;
    std::size_t pos_ = 0U;
    SgfCharsetMode charset_mode_ = SgfCharsetMode::kLatin1;
};

Expected<void, SgfError> AppendCoordList(
    const char* prop_name,
    const std::vector<Coord>& coords,
    uint8_t board_size,
    std::string& out) {
    if (coords.empty()) {
        return {};
    }
    if (auto dup = CheckNoDuplicateCoord(prop_name, coords); !dup) {
        return dup;
    }
    out.append(prop_name);
    for (const Coord c : coords) {
        auto s = FormatSgfCoord(c, board_size);
        if (!s) {
            s.error().detail.field = prop_name;
            return tl::unexpected(std::move(s.error()));
        }
        out.push_back('[');
        out.append(*s);
        out.push_back(']');
    }
    return {};
}

Expected<void, SgfError> SerializeNodeAndSubtree(
    const SgfNode& node,
    bool is_root,
    const SgfTree& tree,
    std::size_t variation_depth,
    std::string& out) {
    if (variation_depth > kMaxVariationDepth) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kVariationDepthExceeded,
            "sgf",
            "SGF variation nesting depth exceeds maximum limit."));
    }
    out.push_back(';');
    if (is_root) {
        out.append("FF[4]GM[1]SZ[");
        out.append(std::to_string(tree.board_size));
        out.append("]CA[UTF-8]");
        if (!tree.game_comment.empty()) {
            if (!IsValidUtf8(tree.game_comment)) {
                return tl::unexpected(MakeSgfError(
                    SgfErrorCode::kUnsupportedFormatOrGame,
                    "CA",
                    "Cannot serialize invalid UTF-8 game_comment as CA[UTF-8]."));
            }
            out.append("GC[");
            out.append(EncodeSgfText(tree.game_comment));
            out.push_back(']');
        }
    }

    const bool has_setup = node.player_to_move.has_value() ||
                           !node.add_black.empty() ||
                           !node.add_white.empty() ||
                           !node.add_empty.empty();
    if (node.move.has_value() && has_setup) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kMixedMoveAndSetup,
            "sgf",
            "Cannot serialize node with both move and setup properties."));
    }

    if (node.player_to_move.has_value()) {
        if (*node.player_to_move == Color::kBlack) {
            out.append("PL[B]");
        } else if (*node.player_to_move == Color::kWhite) {
            out.append("PL[W]");
        } else {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kInvalidPlayer,
                "PL",
                "Cannot serialize PL with Color::kEmpty."));
        }
    }

    const uint8_t bsize = tree.board_size;
    if (auto res = AppendCoordList("AB", node.add_black, bsize, out); !res) {
        return res;
    }
    if (auto res = AppendCoordList("AW", node.add_white, bsize, out); !res) {
        return res;
    }
    if (auto res = AppendCoordList("AE", node.add_empty, bsize, out); !res) {
        return res;
    }
    if (auto conflicts = ValidateSetupStoneConflicts(
            node.add_black, node.add_white, node.add_empty);
        !conflicts) {
        return conflicts;
    }

    if (node.move.has_value()) {
        if (node.move->color == Color::kBlack) {
            out.append("B[");
        } else if (node.move->color == Color::kWhite) {
            out.append("W[");
        } else {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kInvalidPlayer,
                "move",
                "Cannot serialize move with Color::kEmpty."));
        }
        if (node.move->move.is_pass()) {
            out.push_back(']');
        } else if (!node.move->move.is_valid()) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kInvalidMove,
                "move",
                "Cannot serialize invalid MoveOrPass."));
        } else {
            auto s = FormatSgfCoord(node.move->move.to_coord(), bsize);
            if (!s) {
                return tl::unexpected(std::move(s.error()));
            }
            out.append(*s);
            out.push_back(']');
        }
    }

    if (auto res = AppendCoordList("SQ", node.squares, bsize, out); !res) {
        return res;
    }
    if (auto res = AppendCoordList("TR", node.triangles, bsize, out); !res) {
        return res;
    }
    if (auto res = AppendCoordList("MA", node.marks, bsize, out); !res) {
        return res;
    }

    if (!node.labels.empty()) {
        out.append("LB");
        for (std::size_t i = 0; i < node.labels.size(); ++i) {
            const SgfLabel& lbl = node.labels[i];
            for (std::size_t j = 0; j < i; ++j) {
                if (node.labels[j].coord == lbl.coord) {
                    return tl::unexpected(MakeSgfError(
                        SgfErrorCode::kInvalidLabel,
                        "LB",
                        "Duplicate LB coordinate in the same node."));
                }
            }
            if (!IsValidUtf8(lbl.text)) {
                return tl::unexpected(MakeSgfError(
                    SgfErrorCode::kUnsupportedFormatOrGame,
                    "CA",
                    "Cannot serialize invalid UTF-8 label text as CA[UTF-8]."));
            }
            auto s = FormatSgfCoord(lbl.coord, bsize);
            if (!s) {
                s.error().detail.field = "LB";
                return tl::unexpected(std::move(s.error()));
            }
            out.push_back('[');
            out.append(*s);
            out.push_back(':');
            out.append(EncodeSgfSimpleText(lbl.text, true));
            out.push_back(']');
        }
    }

    if (!node.comment.empty()) {
        if (!IsValidUtf8(node.comment)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kUnsupportedFormatOrGame,
                "CA",
                "Cannot serialize invalid UTF-8 comment as CA[UTF-8]."));
        }
        out.append("C[");
        out.append(EncodeSgfText(node.comment));
        out.push_back(']');
    }

    if (node.children.size() == 1U) {
        return SerializeNodeAndSubtree(node.children[0], false, tree, variation_depth, out);
    }
    for (const SgfNode& child : node.children) {
        out.push_back('(');
        if (auto res = SerializeNodeAndSubtree(child, false, tree, variation_depth + 1U, out); !res) {
            return res;
        }
        out.push_back(')');
    }
    return {};
}

} // namespace

Expected<Coord, SgfError> ParseSgfCoord(std::string_view text, uint8_t board_size) {
    if (!IsValidSgfBoardSize(board_size)) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidBoardSize,
            "board_size",
            "Board size must be in [1, 52]."));
    }
    if (text.size() != 2U) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidCoord,
            "coord",
            "SGF coordinate must have exactly 2 characters."));
    }
    const std::optional<uint8_t> col = DecodeSgfAxis(text[0]);
    const std::optional<uint8_t> row = DecodeSgfAxis(text[1]);
    if (!col.has_value() || !row.has_value()) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidCoord,
            "coord",
            "Invalid SGF coordinate characters in '" + std::string(text) + "'."));
    }
    if (*row >= board_size || *col >= board_size) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kCoordOutOfRange,
            "coord",
            "SGF coordinate '" + std::string(text) + "' is out of board_size=" +
                std::to_string(board_size) + " bounds."));
    }
    return Coord{.row = *row, .col = *col};
}

Expected<std::string, SgfError> FormatSgfCoord(Coord coord, uint8_t board_size) {
    if (!IsValidSgfBoardSize(board_size)) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidBoardSize,
            "board_size",
            "Board size must be in [1, 52]."));
    }
    if (!coord.is_valid(board_size)) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kCoordOutOfRange,
            "coord",
            "Coordinate (" + std::to_string(coord.row) + "," + std::to_string(coord.col) +
                ") is out of board_size=" + std::to_string(board_size) + " bounds."));
    }
    const std::optional<char> c0 = EncodeSgfAxis(coord.col);
    const std::optional<char> c1 = EncodeSgfAxis(coord.row);
    if (!c0.has_value() || !c1.has_value()) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kCoordOutOfRange,
            "coord",
            "Coordinate axis out of SGF encoding range."));
    }
    return std::string{*c0, *c1};
}

Expected<MoveOrPass, SgfError> ParseSgfMove(std::string_view text, uint8_t board_size) {
    if (!IsValidSgfBoardSize(board_size)) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidBoardSize,
            "board_size",
            "Board size must be in [1, 52]."));
    }
    if (board_size != kDefaultBoardSize) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidBoardSize,
            "board_size",
            "MoveOrPass only supports 19x19 board_size."));
    }
    if (text.empty() || text == "pass" || text == "tt") {
        return MoveOrPass::pass();
    }
    auto coord = ParseSgfCoord(text, board_size);
    if (!coord) {
        return tl::unexpected(std::move(coord.error()));
    }
    return MoveOrPass::from_coord(*coord);
}

Expected<std::string, SgfError> FormatSgfMove(MoveOrPass move) {
    if (!move.is_valid()) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidMove,
            "move",
            "MoveOrPass index is out of valid range [0, 361]."));
    }
    if (move.is_pass()) {
        return std::string{};
    }
    return FormatSgfCoord(move.to_coord(), kDefaultBoardSize);
}

Expected<Coord, SgfError> ParseGtpCoord(std::string_view text) {
    if (text.size() < 2U || text.size() > 3U) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidGtpCoord,
            "coord",
            "GTP coordinate must be 2 or 3 characters."));
    }
    const char upper_col = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    const std::size_t col_idx = kGtpColumns.find(upper_col);
    if (col_idx == std::string_view::npos) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidGtpCoord,
            "coord",
            "Invalid GTP column letter in '" + std::string(text) + "'."));
    }
    const std::string_view row_part = text.substr(1U);
    if (row_part[0] < '1' || row_part[0] > '9') {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidGtpCoord,
            "coord",
            "Invalid GTP row number in '" + std::string(text) + "'."));
    }
    const auto gtp_row = ParseStrictPositiveInt(row_part, kDefaultBoardSize);
    if (!gtp_row.has_value() || *gtp_row < 1 || *gtp_row > kDefaultBoardSize) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidGtpCoord,
            "coord",
            "GTP row number out of 1..19 range in '" + std::string(text) + "'."));
    }
    return Coord{
        .row = static_cast<uint8_t>(kDefaultBoardSize - *gtp_row),
        .col = static_cast<uint8_t>(col_idx),
    };
}

Expected<std::string, SgfError> FormatGtpCoord(Coord coord) {
    if (!coord.is_valid(kDefaultBoardSize)) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kCoordOutOfRange,
            "coord",
            "GTP formatting only supports 19x19 coordinates."));
    }
    std::string out;
    out.push_back(kGtpColumns[coord.col]);
    out.append(std::to_string(kDefaultBoardSize - coord.row));
    return out;
}

Expected<MoveOrPass, SgfError> ParseGtpMove(std::string_view text) {
    if (EqualsIgnoreCaseAscii(text, "pass")) {
        return MoveOrPass::pass();
    }
    auto coord = ParseGtpCoord(text);
    if (!coord) {
        return tl::unexpected(std::move(coord.error()));
    }
    return MoveOrPass::from_coord(*coord);
}

Expected<std::string, SgfError> FormatGtpMove(MoveOrPass move) {
    if (!move.is_valid()) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidMove,
            "move",
            "MoveOrPass index is out of valid range [0, 361]."));
    }
    if (move.is_pass()) {
        return std::string{"pass"};
    }
    return FormatGtpCoord(move.to_coord());
}

Expected<SgfTree, SgfError> ParseSgf(std::string_view sgf_text) {
    ZeroCopySgfParser parser(sgf_text);
    return parser.parse_single_tree();
}

Expected<std::vector<SgfTree>, SgfError> ParseSgfCollection(std::string_view sgf_text) {
    ZeroCopySgfParser parser(sgf_text);
    return parser.parse_collection();
}

Expected<SgfRootSetup, SgfError> ExtractSgfRootSetup(const SgfTree& tree) {
    if (auto dup = CheckNoDuplicateCoord("AB", tree.root.add_black); !dup) {
        return tl::unexpected(std::move(dup.error()));
    }
    if (auto dup = CheckNoDuplicateCoord("AW", tree.root.add_white); !dup) {
        return tl::unexpected(std::move(dup.error()));
    }
    if (auto dup = CheckNoDuplicateCoord("AE", tree.root.add_empty); !dup) {
        return tl::unexpected(std::move(dup.error()));
    }
    if (auto conflicts = ValidateSetupStoneConflicts(
            tree.root.add_black, tree.root.add_white, tree.root.add_empty);
        !conflicts) {
        return tl::unexpected(std::move(conflicts.error()));
    }

    SgfRootSetup setup;
    setup.board.board_size = tree.board_size;
    setup.player_to_move = tree.root.player_to_move;

    if (tree.board_size != kDefaultBoardSize) {
        return setup;
    }

    for (const Coord c : tree.root.add_black) {
        if (!c.is_valid(kDefaultBoardSize)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kCoordOutOfRange,
                "AB",
                "Root AB coordinate out of 19x19 bounds."));
        }
        setup.board.black_stones.set(c);
    }
    for (const Coord c : tree.root.add_white) {
        if (!c.is_valid(kDefaultBoardSize)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kCoordOutOfRange,
                "AW",
                "Root AW coordinate out of 19x19 bounds."));
        }
        setup.board.white_stones.set(c);
    }
    for (const Coord c : tree.root.add_empty) {
        if (!c.is_valid(kDefaultBoardSize)) {
            return tl::unexpected(MakeSgfError(
                SgfErrorCode::kCoordOutOfRange,
                "AE",
                "Root AE coordinate out of 19x19 bounds."));
        }
        setup.board.black_stones.reset(c);
        setup.board.white_stones.reset(c);
    }

    SyncPositionHash(setup.board);
    return setup;
}

Expected<std::string, SgfError> SerializeSgf(const SgfTree& tree) {
    if (tree.board_size != kDefaultBoardSize) {
        return tl::unexpected(MakeSgfError(
            SgfErrorCode::kInvalidBoardSize,
            "board_size",
            "SerializeSgf only supports 19x19 SgfTree (board_size == 19)."));
    }
    std::string out;
    out.reserve(256U);
    out.push_back('(');
    if (auto res = SerializeNodeAndSubtree(tree.root, true, tree, 0U, out); !res) {
        return tl::unexpected(std::move(res.error()));
    }
    out.push_back(')');
    return out;
}

} // namespace tsumego::v1
