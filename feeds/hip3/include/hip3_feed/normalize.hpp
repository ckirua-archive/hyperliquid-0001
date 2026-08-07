#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>

namespace hip3_feed {

/// Stable local event envelope strategies can parse.
[[nodiscard]] std::string normalized_event(std::string_view kind,
                                           const nlohmann::json& payload);

}  // namespace hip3_feed
