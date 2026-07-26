#include "engine.hpp"
#include "health.hpp"
#include "order_gateway_adapter.hpp"

#include <cassert>
#include <memory>
#include <string>
#include <vector>
static_assert(central::message_traits<int>::name == "int");
static_assert(central::message_traits<std::string_view>::name == "text");

int main() {
  using Sender = std::function<void(central::ClientId, std::string_view)>;
  std::vector<std::string> responses;
  auto controller = std::make_shared<central::BackpressureController>(
      central::BackpressureConfig{0.0, 1.0, 1000.0, 1.0, 1});
  central::Engine<Sender> engine({.messages_per_second = 1000.0,
                                  .burst = 10.0,
                                  .shared_token = "token",
                                  .private_handler = {},
                                  .backpressure = controller});
  engine.attach(7, [&](central::ClientId, std::string_view response) {
    responses.emplace_back(response);
  });
  engine.receive(7, R"({"op":"auth","token":"token"})");
  assert(responses.size() == 1);
  assert(responses.front() == R"({"ok":true,"event":"authenticated"})");
  engine.receive(7, R"({"op":"ping"})");
  assert(responses.back() == R"({"error":"global_rate_limited"})");

  central::HealthState health;
  assert(health.snapshot().state == central::HealthLifecycle::starting);
  health.mark_ready();
  assert(health.ready() && health.live());
  health.mark_draining();
  assert(!health.ready() && health.live());
  health.mark_stopped();
  assert(!health.live());

  assert(hyperliquid::OrderGatewayAdapter::bounded_raw_response("safe", 16));
  assert(!hyperliquid::OrderGatewayAdapter::bounded_raw_response("signature=secret", 64));
  assert(!hyperliquid::OrderGatewayAdapter::bounded_raw_response("too-long", 3));
}
