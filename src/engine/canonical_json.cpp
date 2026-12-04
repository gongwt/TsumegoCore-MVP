#include "engine/canonical_json.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace tsumego::v1 {
namespace {

bool IsDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}

// Expands the digits of `text` (a std::to_chars product: [-]digits[.digits][e[+-]digits]) to plain
// decimal notation. `point` is the number of digits in front of the decimal point after applying the
// exponent; `negative` is kept so that -0.0 stays distinguishable from 0.0.
std::string Expand(std::string_view digits, long point, bool negative) {
    // Leading zeros of the integer part carry no information; trailing zeros of a fraction neither.
    std::string_view significant = digits;
    while (significant.size() > 1 && significant.front() == '0' && point > 0) {
        significant.remove_prefix(1);
        --point;
    }
    while (!significant.empty() && significant.back() == '0' && point < static_cast<long>(significant.size())) {
        significant.remove_suffix(1);
    }
    std::string out;
    out.reserve(digits.size() + static_cast<std::size_t>(std::abs(point)) + 4);
    if (negative) {
        out.push_back('-');
    }
    if (point <= 0) {
        out += "0.";
        out.append(static_cast<std::size_t>(-point), '0');
        out.append(significant);
        if (out.back() == '.') {
            out.push_back('0');  // a zero value has no significant digit left to print
        }
        return out;
    }
    if (point >= static_cast<long>(significant.size())) {
        out.append(significant);
        out.append(static_cast<std::size_t>(point) - significant.size(), '0');
        out += ".0";
        return out;
    }
    const auto split = static_cast<std::size_t>(point);
    out.append(significant.substr(0, split));
    out.push_back('.');
    out.append(significant.substr(split));
    return out;
}

} // namespace

bool CanonicalNumberText(const double value, std::string& out) {
    if (!std::isfinite(value)) {
        return false;
    }
    char buffer[64] = {};
    const auto converted = std::to_chars(buffer, buffer + sizeof(buffer), value);  // shortest round trip
    if (converted.ec != std::errc()) {
        return false;
    }
    const std::string_view text(buffer, converted.ptr);
    std::string digits;
    digits.reserve(text.size());
    bool negative = false;
    std::size_t i = 0;
    if (!text.empty() && text.front() == '-') {
        negative = true;
        i = 1;
    }
    long point = 0;
    for (; i < text.size() && IsDigit(text[i]); ++i) {
        digits.push_back(text[i]);
    }
    point = static_cast<long>(digits.size());
    if (i < text.size() && text[i] == '.') {
        for (++i; i < text.size() && IsDigit(text[i]); ++i) {
            digits.push_back(text[i]);
        }
    }
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        std::string_view exponent_text = text.substr(i + 1);  // to_chars writes e+16 / e-324
        bool negative_exponent = !exponent_text.empty() && exponent_text.front() == '-';
        if (!exponent_text.empty() && (exponent_text.front() == '+' || exponent_text.front() == '-')) {
            exponent_text.remove_prefix(1);  // from_chars accepts a minus sign only
        }
        long exponent = 0;
        const auto parsed = std::from_chars(exponent_text.data(), exponent_text.data() + exponent_text.size(), exponent);
        if (exponent_text.empty() || parsed.ec != std::errc() || parsed.ptr != exponent_text.data() + exponent_text.size()) {
            return false;
        }
        point += negative_exponent ? -exponent : exponent;
    }
    if (digits.empty()) {
        return false;
    }
    out += Expand(digits, point, negative);
    return true;
}

bool CanonicalJsonText(const nlohmann::json& value, std::string& out) {
    switch (value.type()) {
    case nlohmann::json::value_t::null:
        out += "null";
        return true;
    case nlohmann::json::value_t::boolean:
        out += value.get<bool>() ? "true" : "false";
        return true;
    case nlohmann::json::value_t::string:
        out += value.dump();  // ensure_ascii = false: the same escapes as Python's json.dumps
        return true;
    case nlohmann::json::value_t::number_integer:
        out += std::to_string(value.get<std::int64_t>());
        return true;
    case nlohmann::json::value_t::number_unsigned:
        out += std::to_string(value.get<std::uint64_t>());
        return true;
    case nlohmann::json::value_t::number_float:
        return CanonicalNumberText(value.get<double>(), out);
    case nlohmann::json::value_t::array:
        out.push_back('[');
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (it != value.begin()) {
                out.push_back(',');
            }
            if (!CanonicalJsonText(*it, out)) {
                return false;
            }
        }
        out.push_back(']');
        return true;
    case nlohmann::json::value_t::object: {  // nlohmann::json keeps keys in std::string order = UTF-8 code point order
        out.push_back('{');
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (it != value.begin()) {
                out.push_back(',');
            }
            out += nlohmann::json(it.key()).dump();
            out.push_back(':');
            if (!CanonicalJsonText(it.value(), out)) {
                return false;
            }
        }
        out.push_back('}');
        return true;
    }
    default:
        return false;
    }
}

} // namespace tsumego::v1
