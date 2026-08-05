#pragma once

#include "backpressure.hpp"
#include "engine.hpp"
#include "hyperliquid_http.hpp"
#include "hyperliquid_ws.hpp"
#include "runtime.hpp"

namespace hyperliquid::runtime_wiring {

[[nodiscard]] central::BackpressureConfig make_backpressure_config(
    const runtime::Config& config) noexcept;

[[nodiscard]] central::EngineConfig make_engine_admission_config(
    const runtime::Config& config);

[[nodiscard]] HttpConfig make_http_config(
    const runtime::Config& config);

[[nodiscard]] WebSocketConfig make_websocket_config(
    const runtime::Config& config);

}  // namespace hyperliquid::runtime_wiring
