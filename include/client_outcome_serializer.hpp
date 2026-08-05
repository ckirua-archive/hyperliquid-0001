#pragma once

#include "hyperliquid.hpp"

#include <string>

[[nodiscard]] std::string serialize_client_outcome(
    const hyperliquid::PersistedOrderOutcome& outcome);
