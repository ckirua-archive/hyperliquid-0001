#include "runtime_wiring.hpp"

namespace hyperliquid::runtime_wiring {

central::BackpressureConfig make_backpressure_config(
    const runtime::Config& config) noexcept {
  return {
      .global_rate = config.rate_limit,
      .global_burst = config.rate_burst,
      .account_rate = config.rate_limit,
      .account_burst = config.rate_burst,
      .max_pending = config.max_queue_depth,
  };
}

central::EngineConfig make_engine_admission_config(
    const runtime::Config& config) {
  central::EngineConfig engine_config;
  engine_config.messages_per_second = config.rate_limit;
  engine_config.burst = config.rate_burst;
  return engine_config;
}

HttpConfig make_http_config(const runtime::Config& config) {
  HttpConfig http_config;
  http_config.network = config.network == runtime::Network::mainnet
                            ? Network::mainnet
                            : Network::testnet;
  http_config.timeout = config.request_timeout;
  return http_config;
}

WebSocketConfig make_websocket_config(const runtime::Config& config) {
  WebSocketConfig websocket_config;
  websocket_config.endpoint = {
      config.endpoint_host,
      config.endpoint_port,
      config.endpoint_target,
  };
  websocket_config.max_pending_requests = config.max_queue_depth;
  websocket_config.automatic_reconnect = true;
  websocket_config.max_reconnect_attempts = config.max_reconnect_attempts;
  websocket_config.reconnect_initial_backoff = config.reconnect_initial_backoff;
  websocket_config.reconnect_max_backoff = config.reconnect_max_backoff;
  websocket_config.request_timeout = config.request_timeout;
  return websocket_config;
}

}  // namespace hyperliquid::runtime_wiring
