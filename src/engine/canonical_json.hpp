#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace tsumego::v1 {

/// Appends the canonical text of a JSON number to `out`, shared with `canonical_number_text` in
/// bench/scripts/bench_common.py: integers print as-is; a float prints its shortest round-trip
/// digits expanded to plain decimal notation and always with a fraction part (2.0, 0.35, 0.00001,
/// 10000000000000000.0). Exponent notation is never used because printf-style and repr-style
/// formatters disagree on when they switch to it. Returns false for non-finite values.
[[nodiscard]] bool CanonicalNumberText(double value, std::string& out);

/// Canonical JSON text of `value`: object keys in code point order, no insignificant whitespace,
/// non-ASCII characters kept raw, strings escaped exactly like `json.dumps(ensure_ascii=False)`,
/// numbers per CanonicalNumberText. This is the byte string `manifest_sha256` is taken over.
/// Returns false when `value` holds a non-finite number.
[[nodiscard]] bool CanonicalJsonText(const nlohmann::json& value, std::string& out);

} // namespace tsumego::v1
