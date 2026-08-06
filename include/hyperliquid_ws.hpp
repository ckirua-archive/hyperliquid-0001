#pragma once

#include "account_lease.hpp"
#include "durable_order_store.hpp"
#include "hyperliquid.hpp"
#include "order_gateway_adapter.hpp"
#include "startup_lifecycle.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl/context.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hyperliquid {

// The two first-party websocket endpoints.  Callers can provide a custom
// endpoint when routing through a proxy or a private deployment.
enum class HyperliquidNetwork { mainnet, testnet };

struct WebSocketEndpoint {
  std::string host{"api.hyperliquid.xyz"};
  std::string port{"443"};
  std::string target{"/ws"};
};

[[nodiscard]] WebSocketEndpoint websocket_endpoint(HyperliquidNetwork network);

struct ReconnectPendingRequest {
  std::uint64_t id{0};
  std::string account;
  std::string client_order_id;
  std::string exchange_order_id;
};

using ReconnectReconciler =
    std::function<std::vector<std::uint64_t>(
        std::span<const ReconnectPendingRequest>)>;

using WebSocketWriteObserver =
    std::function<void(std::uint64_t, std::string_view)>;
using ReconciliationOutcomeObserver =
    std::function<void(NormalizedOrderOutcome)>;

struct WebSocketConfig {
  WebSocketEndpoint endpoint{};
  // A zero value is normalized to one by the gateway.  This keeps the bound
  // meaningful even when configuration originates from an unchecked source.
  std::size_t max_pending_requests{128};
  std::uint64_t first_request_id{1};
  // Reconnect is opt-in to preserve the historical fail-fast behavior.
  bool automatic_reconnect{false};
  std::size_t max_reconnect_attempts{3};
  std::chrono::milliseconds reconnect_initial_backoff{100};
  std::chrono::milliseconds reconnect_max_backoff{5000};
  ReconnectReconciler reconnect_reconciler{};
  // Each accepted request receives an independent deadline.
  std::chrono::milliseconds request_timeout{std::chrono::seconds{30}};
  // DNS, TCP, TLS, and WebSocket upgrade phases are bounded independently.
  std::chrono::milliseconds connection_phase_timeout{std::chrono::seconds{5}};
  std::size_t max_response_bytes{64U * 1024U};
  // Normalized to [1, 65,536] so retained correlation state is always bounded.
  std::size_t max_tombstones{65'536U};
  std::chrono::milliseconds tombstone_retention{std::chrono::minutes{15}};
  // Late matched responses are reconciliation evidence, not a second request
  // completion. The observer is invoked only after canonical normalization.
  ReconciliationOutcomeObserver reconciliation_observer{};
  // Optional deterministic transport seam. When present, connection setup
  // bypasses DNS/TCP/TLS and each production-built envelope is posted to the
  // io_context before this observer is invoked. The view is callback-scoped.
  WebSocketWriteObserver write_observer{};
};

// Builds the documented Hyperliquid post envelope.  payload is injected raw
// JSON (the caller owns its validation and signing); signature is carried as
// an opaque, escaped string.  No acceptance is inferred from this function.
[[nodiscard]] std::string make_post_envelope(std::uint64_t id,
                                             std::string_view payload,
                                             std::string_view signature);

enum class WebSocketResponseStatus {
  delivered,
  late_reconciliation,
  unknown_id,
  duplicate_id,
  malformed,
};

struct WebSocketResponseHandling {
  WebSocketResponseStatus status{WebSocketResponseStatus::malformed};
  std::uint64_t id{0};
  SubmitResult result{};
  std::optional<NormalizedOrderOutcome> normalized;
};

struct WebSocketTlsPolicySnapshot {
  bool verify_peer{true};
  bool sni{true};
  bool hostname_verification{true};
  std::string hostname;
};

enum class WebSocketLifecycle {
  idle,
  open,
  reconnecting,
  closing,
};

struct WebSocketLifecycleSnapshot {
  WebSocketLifecycle status{WebSocketLifecycle::idle};
  std::size_t reconnect_attempts{0};
  bool retry_scheduled{false};
};

// SSL websocket gateway for asynchronous Hyperliquid post requests.  The
// io_context must outlive this object.  The default constructor owns a TLS
// context; the overload taking a context lets an application inject trust and
// certificate policy.  submit() only queues a request: acceptance is reported
// through its callback after a correlated response is received.
class HyperliquidWebSocketGateway final : public ExchangeGateway {
 public:
  explicit HyperliquidWebSocketGateway(boost::asio::io_context& io,
                                       WebSocketConfig config = {});
  HyperliquidWebSocketGateway(boost::asio::io_context& io,
                              boost::asio::ssl::context& tls_context,
                              WebSocketConfig config = {});
  HyperliquidWebSocketGateway(boost::asio::io_context& io,
                              central::LifecycleWriteGate& lifecycle_gate,
                              runtime::SubmissionFence& submission_fence,
                              WebSocketConfig config = {});
  HyperliquidWebSocketGateway(boost::asio::io_context& io,
                              boost::asio::ssl::context& tls_context,
                              central::LifecycleWriteGate& lifecycle_gate,
                              runtime::SubmissionFence& submission_fence,
                              WebSocketConfig config = {});
  ~HyperliquidWebSocketGateway() override;

  HyperliquidWebSocketGateway(const HyperliquidWebSocketGateway&) = delete;
  HyperliquidWebSocketGateway& operator=(const HyperliquidWebSocketGateway&) = delete;

  void submit(std::string payload, std::string signature,
              SubmitCallback callback) override;
  void submit(std::string payload, std::string signature,
              ReconnectPendingRequest metadata, SubmitCallback callback);
  // Consolidated production entry point. Proofs are bound and validated before
  // transport-id allocation or payload queueing. Capacity rejection leaves all
  // proofs unconsumed; any attempted proof validation consumes the one-use
  // fenced permit and submission token only after all static bindings pass.
  void submit(std::string payload, std::string signature,
              SubmissionContext context,
              central::LifecycleWritePermit lifecycle_permit,
              runtime::FencedSubmissionPermit fenced_permit,
              SubmissionToken submission_token,
              NormalizedOutcomeCallback callback);

  // Starts connection establishment if it is not already open or in flight.
  void connect();
  void close();

  // Exposed for deterministic tests and adapters that own their read loop.
  // A response is definitive only when its id is pending; unknown and repeated
  // ids are returned explicitly and never invoke an unrelated callback.
  // Returns a coarse transport lifecycle suitable for health and deterministic
  // tests without exposing resolver, TCP, or TLS implementation states.
  [[nodiscard]] WebSocketLifecycleSnapshot lifecycle_snapshot() const noexcept;
  [[nodiscard]] std::size_t reconnect_attempts() const noexcept;

  // Advances a pending retry immediately instead of waiting for its backoff
  // timer.  Returns true only when a retry was scheduled and is now started.
  [[nodiscard]] bool process_scheduled_retry();

  [[nodiscard]] WebSocketResponseHandling handle_response(std::string_view text);
  [[nodiscard]] std::size_t pending_size() const noexcept;
  // Includes an in-flight write as well as envelopes waiting to be dispatched.
  [[nodiscard]] std::size_t pending_write_size() const noexcept;
  [[nodiscard]] const WebSocketConfig& config() const noexcept;
  [[nodiscard]] std::optional<SubmissionPhase> submission_phase(
      std::uint64_t transport_id) const noexcept;
  [[nodiscard]] std::size_t tombstone_size() const noexcept;
  [[nodiscard]] WebSocketTlsPolicySnapshot tls_policy_snapshot() const;
  // Deterministic failure seam. It executes the same phase-sensitive path used
  // by asynchronous transport failures and never disables TLS verification.
  void simulate_transport_failure(FailureCategory category);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

using WebSocketGateway = HyperliquidWebSocketGateway;

}  // namespace hyperliquid
