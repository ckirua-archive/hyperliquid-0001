#include "hyperliquid_ws.hpp"
#include "order_state.hpp"
#include "reconciliation.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <sys/socket.h>
#include <sys/time.h>

namespace {

using hyperliquid::HyperliquidWebSocketGateway;
using hyperliquid::OpenOrderRecord;
using hyperliquid::OrderEvent;
using hyperliquid::OrderStatus;
using hyperliquid::OrderStateModel;
using hyperliquid::ReconnectPendingRequest;
using hyperliquid::ReconciliationCoordinator;
using hyperliquid::SubmitResult;
using hyperliquid::WebSocketConfig;
using hyperliquid::WebSocketResponseStatus;
using hyperliquid::parse_open_orders_snapshot;

constexpr std::string_view kAccount = "0xabc";

std::string order_json(std::string_view client_id = "cloid-a",
                       std::string_view exchange_id = "1001",
                       std::string_view orig = "2.5",
                       std::string_view remaining = "1.5",
                       std::string_view filled = "1.0",
                       std::string_view status = "open") {
  return "[{\"coin\":\"BTC\",\"oid\":" + std::string(exchange_id) +
         ",\"cloid\":\"" + std::string(client_id) + "\",\"origSz\":\"" +
         std::string(orig) + "\",\"sz\":\"" + std::string(remaining) +
         "\",\"filledSz\":\"" + std::string(filled) + "\",\"status\":\"" +
         std::string(status) + "\"}]";
}

void assert_parse_rejected(std::string_view body) {
  const auto parsed = parse_open_orders_snapshot(body, kAccount);
  assert(!parsed.has_value());
}

void test_parser_accepts_hyperliquid_aliases_and_wrapper() {
  const auto parsed = parse_open_orders_snapshot(order_json(), kAccount);
  assert(parsed.has_value());
  assert(parsed->size() == 1U);
  const auto& record = parsed->front();
  assert(record.account == kAccount);
  assert(record.client_order_id == "cloid-a");
  assert(record.exchange_order_id == "1001");
  assert(record.quantity == 2.5L);
  assert(record.filled_quantity == 1.0L);
  assert(record.remaining_quantity == 1.5L);
  assert(record.status == OrderStatus::open);

  const std::string wrapper =
      "{\"ok\":true,\"open_orders\":" + order_json("wrapped", "1002") + "}";
  const auto wrapped = parse_open_orders_snapshot(wrapper, kAccount);
  assert(wrapped.has_value());
  assert(wrapped->size() == 1U);
  assert(wrapped->front().client_order_id == "wrapped");
  assert(wrapped->front().exchange_order_id == "1002");
  const std::string frontend_wrapper =
      "{\"ok\":true,\"frontendOpenOrders\":" +
      order_json("frontend", "1003") + "}";
  const auto frontend = parse_open_orders_snapshot(frontend_wrapper, kAccount);
  assert(frontend.has_value());
  assert(frontend->size() == 1U);
  assert(frontend->front().client_order_id == "frontend");
  assert(frontend->front().exchange_order_id == "1003");

}

void test_parser_accepts_typed_snake_case_and_derives_filled() {
  const auto parsed = parse_open_orders_snapshot(
      R"([{"client_order_id":"snake","exchange_order_id":"42","quantity":8,"remaining_quantity":5,"status":"partially_filled"}])",
      kAccount);
  assert(parsed.has_value());
  assert(parsed->size() == 1U);
  const auto& record = parsed->front();
  assert(record.client_order_id == "snake");
  assert(record.exchange_order_id == "42");
  assert(record.quantity == 8.0L);
  assert(record.remaining_quantity == 5.0L);
  assert(record.filled_quantity == 3.0L);
  assert(record.status == OrderStatus::partially_filled);
}

void test_parser_rejects_malformed_and_missing_identity() {
  assert_parse_rejected("not-json");
  assert_parse_rejected("{}");
  assert_parse_rejected("{\"ok\":false,\"open_orders\":[]}");
  assert_parse_rejected("[{\"oid\":1,\"origSz\":\"1\",\"sz\":\"1\",\"status\":\"open\"}]");
  assert_parse_rejected("[{\"cloid\":\"\",\"oid\":1,\"origSz\":\"1\",\"sz\":\"1\",\"status\":\"open\"}]");
  assert_parse_rejected("[{\"cloid\":\"x\",\"oid\":1,\"origSz\":\"1\",\"sz\":\"1\",\"status\":\"open\"},{\"cloid\":\"x\",\"oid\":2,\"origSz\":\"2\",\"sz\":\"2\",\"status\":\"open\"}]");
  assert_parse_rejected("[{\"cloid\":\"a\",\"oid\":7,\"origSz\":1,\"sz\":1,\"status\":\"open\"},{\"cloid\":\"b\",\"oid\":7,\"origSz\":1,\"sz\":1,\"status\":\"open\"}]");
}

void test_parser_rejects_unknown_terminal_status_and_bad_quantities() {
  assert_parse_rejected(order_json("unknown", "1", "1", "1", "0", "mystery"));
  assert_parse_rejected(order_json("filled", "2", "1", "0", "1", "filled"));
  assert_parse_rejected(order_json("cancelled", "3", "1", "1", "0", "canceled"));
  assert_parse_rejected(order_json("negative", "4", "-1", "1", "0"));
  assert_parse_rejected(order_json("negative-remaining", "5", "1", "-1", "0"));
  assert_parse_rejected(order_json("nan", "6", "NaN", "1", "0"));
  assert_parse_rejected(order_json("infinite", "7", "1", "inf", "0"));
  assert_parse_rejected(order_json("overfilled", "8", "1", "1", "2"));
  assert_parse_rejected(order_json("inconsistent", "9", "1", "0.5", "0.25"));
  assert_parse_rejected("[{\"cloid\":\"bad-oid\",\"oid\":{},\"origSz\":1,\"sz\":1,\"status\":\"open\"}]");
}

OrderEvent seed_event(std::string account, std::string client, OrderStatus status,
                      std::string exchange_id, long double quantity,
                      long double filled, long double remaining,
                      std::string event_id) {
  OrderEvent event{std::move(account), std::move(client), status,
                   std::move(event_id)};
  event.exchange_order_id = std::move(exchange_id);
  event.quantity = quantity;
  event.filled_quantity = filled;
  event.remaining_quantity = remaining;
  return event;
}

void test_coordinator_invalid_snapshot_is_atomic() {
  OrderStateModel model;
  assert(model.apply(seed_event(std::string(kAccount), "keep", OrderStatus::open,
                                "10", 2.0L, 0.0L, 2.0L, "seed")) ==
         hyperliquid::OrderEventResult::applied);
  const auto before = model.snapshot();
  ReconciliationCoordinator coordinator(
      model, [](std::string) { return std::string("[{\"cloid\":\"broken\"}]"); });
  const auto result = coordinator.reconcile_open_orders(std::string(kAccount));
  assert(!result.has_value());
  assert(model.snapshot() == before);
}

void test_coordinator_adds_updates_and_removes_valid_snapshot() {
  OrderStateModel model;
  assert(model.apply(seed_event(std::string(kAccount), "keep", OrderStatus::open,
                                "10", 2.0L, 0.0L, 2.0L, "seed-keep")) ==
         hyperliquid::OrderEventResult::applied);
  assert(model.apply(seed_event(std::string(kAccount), "remove", OrderStatus::open,
                                "11", 1.0L, 0.0L, 1.0L, "seed-remove")) ==
         hyperliquid::OrderEventResult::applied);

  const std::string body =
      "[{\"cloid\":\"keep\",\"oid\":\"10\",\"origSz\":\"2\",\"sz\":\"1\",\"filledSz\":\"1\",\"status\":\"partially_filled\"},"
      "{\"clientOrderId\":\"add\",\"oid\":12,\"origSz\":3,\"sz\":3,\"status\":\"open\"}]";
  ReconciliationCoordinator coordinator(model, [body](std::string) { return body; });
  const auto result = coordinator.reconcile(std::string(kAccount));
  assert(result.has_value());
  assert(result->added.size() == 1U);
  assert(result->added.front().client_order_id == "add");
  assert(result->updated.size() == 1U);
  assert(result->updated.front().after.client_order_id == "keep");
  assert(result->updated.front().after.filled_quantity == 1.0L);
  assert(result->removed.size() == 1U);
  assert(result->removed.front().client_order_id == "remove");
  assert(model.size() == 2U);
  assert(model.contains(kAccount, "keep"));
  assert(model.contains(kAccount, "add"));
  assert(!model.contains(kAccount, "remove"));
}

class LoopbackTlsWebSocketFixture {
  using tcp = boost::asio::ip::tcp;
  using websocket = boost::beast::websocket::stream<
      boost::asio::ssl::stream<tcp::socket>>;
  using error_code = boost::system::error_code;

  static constexpr std::string_view kCertificate =
      "-----BEGIN CERTIFICATE-----\n"
      "MIIDlTCCAn2gAwIBAgIUOLxr3q7Wd/pto1+2MsW4fdRheCIwDQYJKoZIhvcNAQEL\n"
      "BQAwWjELMAkGA1UEBhMCVVMxCzAJBgNVBAgMAkNBMRQwEgYDVQQHDAtMb3MgQW5n\n"
      "ZWxlczEOMAwGA1UECgwFQmVhc3QxGDAWBgNVBAMMD3d3dy5leGFtcGxlLmNvbTAe\n"
      "Fw0yMTA3MDYwMTQ5MjVaFw00ODExMjEwMTQ5MjVaMFoxCzAJBgNVBAYTAlVTMQsw\n"
      "CQYDVQQIDAJDQTEUMBIGA1UEBwwLTG9zIEFuZ2VsZXMxDjAMBgNVBAoMBUJlYXN0\n"
      "MRgwFgYDVQQDDA93d3cuZXhhbXBsZS5jb20wggEiMA0GCSqGSIb3DQEBAQUAA4IB\n"
      "DwAwggEKAoIBAQCz0GwgnxSBhygxBdhTHGx5LDLIJSuIDJ6nMwZFvAjdhLnB/vOT\n"
      "Lppr5MKxqQHEpYdyDYGD1noBoz4TiIRj5JapChMgx58NLq5QyXkHV/ONT7yi8x05\n"
      "P41c2F9pBEnUwUxIUG1Cb6AN0cZWF/wSMOZ0w3DoBhnl1sdQfQiS25MTK6x4tATm\n"
      "Wm9SJc2lsjWptbyIN6hFXLYPXTwnYzCLvv1EK6Ft7tMPc/FcJpd/wYHgl8shDmY7\n"
      "rV+AiGTxUU35V0AzpJlmvct5aJV/5vSRRLwT9qLZSddE9zy/0rovC5GML6S7BUC4\n"
      "lIzJ8yxzOzSStBPxvdrOobSSNlRZIlE7gnyNAgMBAAGjUzBRMB0GA1UdDgQWBBR+\n"
      "dYtY9zmFSw9GYpEXC1iJKHC0/jAfBgNVHSMEGDAWgBR+dYtY9zmFSw9GYpEXC1iJ\n"
      "KHC0/jAPBgNVHRMBAf8EBTADAQH/MA0GCSqGSIb3DQEBCwUAA4IBAQBzKrsiYywl\n"
      "RKeB2LbddgSf7ahiQMXCZpAjZeJikIoEmx+AmjQk1bam+M7WfpRAMnCKooU+Utp5\n"
      "TwtijjnJydkZHFR6UH6oCWm8RsUVxruao/B0UFRlD8q+ZxGd4fGTdLg/ztmA+9oC\n"
      "EmrcQNdz/KIxJj/fRB3j9GM4lkdaIju47V998Z619E/6pt7GWcAySm1faPB0X4fL\n"
      "FJ6iYR2r/kJLoppPqL0EE49uwyYQ1dKhXS2hk+IIfA9mBn8eAFb/0435A2fXutds\n"
      "qhvwIOmAObCzcoKkz3sChbk4ToUTqbC0TmFAXI5Upz1wnADzjpbJrpegCA3pmvhT\n"
      "7356drqnCGY9\n"
      "-----END CERTIFICATE-----\n";

  static constexpr std::string_view kPrivateKey =
      "-----BEGIN PRIVATE KEY-----\n"
      "MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQCz0GwgnxSBhygx\n"
      "BdhTHGx5LDLIJSuIDJ6nMwZFvAjdhLnB/vOTLppr5MKxqQHEpYdyDYGD1noBoz4T\n"
      "iIRj5JapChMgx58NLq5QyXkHV/ONT7yi8x05P41c2F9pBEnUwUxIUG1Cb6AN0cZW\n"
      "F/wSMOZ0w3DoBhnl1sdQfQiS25MTK6x4tATmWm9SJc2lsjWptbyIN6hFXLYPXTwn\n"
      "YzCLvv1EK6Ft7tMPc/FcJpd/wYHgl8shDmY7rV+AiGTxUU35V0AzpJlmvct5aJV/\n"
      "5vSRRLwT9qLZSddE9zy/0rovC5GML6S7BUC4lIzJ8yxzOzSStBPxvdrOobSSNlRZ\n"
      "IlE7gnyNAgMBAAECggEAY0RorQmldGx9D7M+XYOPjsWLs1px0cXFwGA20kCgVEp1\n"
      "kleBeHt93JqJsTKwOzN2tswl9/ZrnIPWPUpcbBlB40ggjzQk5k4jBY50Nk2jsxuV\n"
      "9A9qzrP7AoqhAYTQjZe42SMtbkPZhEeOyvCqxBAi6csLhcv4eB4+In0kQo7dfvLs\n"
      "Xu/3WhSsuAWqdD9EGnhD3n+hVTtgiasRe9318/3R9DzP+IokoQGOtXm+1dsfP0mV\n"
      "8XGzQHBpUtJNn0yi6SC4kGEQuKkX33zORlSnZgT5VBLofNgra0THd7x3atOx1lbr\n"
      "V0QizvCdBa6j6FwhOQwW8UwgOCnUbWXl/Xn4OaofMQKBgQDdRXSMyys7qUMe4SYM\n"
      "Mdawj+rjv0Hg98/xORuXKEISh2snJGKEwV7L0vCn468n+sM19z62Axz+lvOUH8Qr\n"
      "hLkBNqJvtIP+b0ljRjem78K4a4qIqUlpejpRLw6a/+44L76pMJXrYg3zdBfwzfwu\n"
      "b9NXdwHzWoNuj4v36teGP6xOUwKBgQDQCT52XX96NseNC6HeK5BgWYYjjxmhksHi\n"
      "stjzPJKySWXZqJpHfXI8qpOd0Sd1FHB+q1s3hand9c+Rxs762OXlqA9Q4i+4qEYZ\n"
      "qhyRkTsl+2BhgzxmoqGd5gsVT7KV8XqtuHWLmetNEi+7+mGSFf2iNFnonKlvT1JX\n"
      "4OQZC7ntnwKBgH/ORFmmaFxXkfteFLnqd5UYK5ZMvGKTALrWP4d5q2BEc7HyJC2F\n"
      "+5lDR9nRezRedS7QlppPBgpPanXeO1LfoHSA+CYJYEwwP3Vl83Mq/Y/EHgp9rXeN\n"
      "L+4AfjEtLo2pljjnZVDGHETIg6OFdunjkXDtvmSvnUbZBwG11bMnSAEdAoGBAKFw\n"
      "qwJb6FNFM3JnNoQctnuuvYPWxwM1yjRMqkOIHCczAlD4oFEeLoqZrNhpuP8Ij4wd\n"
      "GjpqBbpzyVLNP043B6FC3C/edz4Lh+resjDczVPaUZ8aosLbLiREoxE0udfWf2dU\n"
      "oBNnrMwwcs6jrRga7Kr1iVgUSwBQRAxiP2CYUv7tAoGBAKdPdekPNP/rCnHkKIkj\n"
      "o13pr+LJ8t+15vVzZNHwPHUWiYXFhG8Ivx7rqLQSPGcuPhNss3bg1RJiZAUvF6fd\n"
      "e6QS4EZM9dhhlO2FmPQCJMrRVDXaV+9TcJZXCbclQnzzBus9pwZZyw4Anxo0vmir\n"
      "nOMOU6XI4lO9Xge/QDEN4Y2R\n"
      "-----END PRIVATE KEY-----\n";

  boost::asio::io_context server_io_;
  boost::asio::ssl::context server_tls_{boost::asio::ssl::context::tls_server};
  tcp::acceptor acceptor_{server_io_, tcp::endpoint(tcp::v4(), 0)};
  std::thread thread_;
  mutable std::mutex mutex_;
  std::condition_variable condition_;
  bool snapshot_sent_{false};
  bool finished_{false};
  bool failed_{false};
  std::string snapshot_body_;
  std::vector<std::string> envelopes_;

  static std::uint64_t envelope_id(std::string_view envelope) {
    const auto marker = envelope.find("\"id\":");
    assert(marker != std::string_view::npos);
    const auto first = marker + 5U;
    const auto last = envelope.find_first_not_of("0123456789", first);
    return std::strtoull(std::string(envelope.substr(first, last - first)).c_str(),
                         nullptr, 10);
  }

  bool accept(tcp::socket& socket) {
    error_code error;
    acceptor_.non_blocking(true, error);
    if (error) return false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      acceptor_.accept(socket, error);
      if (!error) {
        timeval timeout{5, 0};
        (void)::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO,
                           &timeout, sizeof(timeout));
        (void)::setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO,
                           &timeout, sizeof(timeout));
        return true;
      }
      if (error != boost::asio::error::would_block &&
          error != boost::asio::error::try_again) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }

  void mark_failed() {
    std::lock_guard lock(mutex_);
    failed_ = true;
    condition_.notify_all();
  }

  void mark_finished() {
    std::lock_guard lock(mutex_);
    finished_ = true;
    condition_.notify_all();
  }

  void serve() noexcept {
    try {
      for (std::size_t connection = 0; connection != 2U; ++connection) {
        tcp::socket socket(server_io_);
        if (!accept(socket)) {
          mark_failed();
          return;
        }
        websocket ws(server_io_, server_tls_);
        ws.next_layer().next_layer() = std::move(socket);
        error_code error;
        ws.next_layer().handshake(boost::asio::ssl::stream_base::server, error);
        if (error) {
          mark_failed();
          return;
        }
        ws.accept(error);
        if (error) {
          mark_failed();
          return;
        }
        boost::beast::flat_buffer buffer;
        if (connection == 1U) {
          const std::string snapshot =
              R"([{"cloid":"keep","oid":"7001","origSz":"1","sz":"1","status":"open"}])";
          ws.write(boost::asio::buffer(snapshot), error);
          if (error) {
            mark_failed();
            return;
          }
          {
            std::lock_guard lock(mutex_);
            snapshot_body_ = snapshot;
            snapshot_sent_ = true;
            condition_.notify_all();
          }
        }
        ws.read(buffer, error);
        if (error) {
          mark_failed();
          return;
        }
        const std::string envelope = boost::beast::buffers_to_string(buffer.data());
        buffer.consume(buffer.size());
        {
          std::lock_guard lock(mutex_);
          envelopes_.push_back(envelope);
        }
        const std::string response =
            "{\"id\":" + std::to_string(envelope_id(envelope)) +
            ",\"status\":\"ok\"}";
        ws.write(boost::asio::buffer(response), error);
        if (error) {
          mark_failed();
          return;
        }
        if (connection == 0U) {
          ws.next_layer().next_layer().shutdown(tcp::socket::shutdown_both, error);
          ws.next_layer().next_layer().close(error);
        }
      }
      mark_finished();
    } catch (...) {
      mark_failed();
    }
  }

 public:
  LoopbackTlsWebSocketFixture() {
    server_tls_.set_options(boost::asio::ssl::context::default_workarounds |
                            boost::asio::ssl::context::no_sslv2);
    server_tls_.use_certificate_chain(
        boost::asio::buffer(kCertificate.data(), kCertificate.size()));
    server_tls_.use_private_key(
        boost::asio::buffer(kPrivateKey.data(), kPrivateKey.size()),
        boost::asio::ssl::context::file_format::pem);
  }

  void configure_client_tls(boost::asio::ssl::context& context) const {
    context.add_certificate_authority(
        boost::asio::buffer(kCertificate.data(), kCertificate.size()));
    context.set_verify_mode(boost::asio::ssl::verify_peer);
  }

  ~LoopbackTlsWebSocketFixture() {
    if (thread_.joinable()) thread_.join();
  }

  void start() { thread_ = std::thread([this] { serve(); }); }

  std::string port() const {
    return std::to_string(acceptor_.local_endpoint().port());
  }

  std::string snapshot_for_reconciliation() {
    std::unique_lock lock(mutex_);
    condition_.wait_for(lock, std::chrono::seconds(2),
                        [this] { return snapshot_sent_ || failed_; });
    return snapshot_body_;
  }

  bool wait_finished() {
    std::unique_lock lock(mutex_);
    return condition_.wait_for(lock, std::chrono::seconds(5),
                               [this] { return finished_ || failed_; }) &&
           finished_ && !failed_;
  }

  std::vector<std::string> envelopes() const {
    std::lock_guard lock(mutex_);
    return envelopes_;
  }
};

WebSocketConfig malformed_retry_config() {
  WebSocketConfig config;
  config.endpoint.host = "[";
  config.endpoint.port = "1";
  config.endpoint.target = "/contract-test";
  config.first_request_id = 41U;
  config.max_pending_requests = 8U;
  config.automatic_reconnect = true;
  config.max_reconnect_attempts = 1U;
  config.reconnect_initial_backoff = std::chrono::hours{1};
  config.reconnect_max_backoff = std::chrono::hours{1};
  return config;
}

void test_gateway_public_reconnect_descriptor_and_duplicate_seams() {
  boost::asio::io_context io;
  std::vector<ReconnectPendingRequest> observed;
  WebSocketConfig config = malformed_retry_config();
  config.reconnect_reconciler =
      [&observed](std::span<const ReconnectPendingRequest> pending) {
        observed.assign(pending.begin(), pending.end());
        std::vector<std::uint64_t> dropped;
        for (const auto& request : pending) {
          if (request.client_order_id == "drop") dropped.push_back(request.id);
        }
        return dropped;
      };
  HyperliquidWebSocketGateway gateway(io, config);
  std::vector<SubmitResult> results;
  std::vector<ReconnectPendingRequest> metadata{
      {0U, std::string(kAccount), "keep", "100"},
      {0U, std::string(kAccount), "drop", "101"},
      {0U, std::string(kAccount), "last", "102"},
  };
  for (const auto& request : metadata) {
    gateway.submit("{}", "signature", request,
                   [&results](SubmitResult result) {
                     results.push_back(std::move(result));
                   });
  }
  assert(gateway.pending_size() == metadata.size());
  assert(observed.empty());

  const auto first = gateway.handle_response(R"({"id":41,"status":"ok"})");
  assert(first.status == WebSocketResponseStatus::delivered);
  assert(results.size() == 1U);
  const auto duplicate = gateway.handle_response(R"({"id":41,"status":"ok"})");
  assert(duplicate.status == WebSocketResponseStatus::duplicate_id);
  assert(results.size() == 1U);

  gateway.close();
  assert(results.size() == metadata.size());
  assert(gateway.pending_size() == 0U);
}

void test_gateway_reconnects_over_loopback_tls_and_reconciles_pending() {
  LoopbackTlsWebSocketFixture fixture;
  fixture.start();

  boost::asio::io_context io;
  boost::asio::ssl::context client_tls(boost::asio::ssl::context::tls_client);
  fixture.configure_client_tls(client_tls);

  WebSocketConfig config;
  config.endpoint.host = "127.0.0.1";
  config.endpoint.port = fixture.port();
  config.endpoint.target = "/contract-test";
  config.first_request_id = 41U;
  config.max_pending_requests = 8U;
  config.automatic_reconnect = true;
  config.max_reconnect_attempts = 1U;
  config.reconnect_initial_backoff = std::chrono::milliseconds{1};
  config.reconnect_max_backoff = std::chrono::milliseconds{1};

  OrderStateModel model;
  std::vector<ReconnectPendingRequest> observed;
  config.reconnect_reconciler =
      [&fixture, &model, &observed](
          std::span<const ReconnectPendingRequest> pending) {
        observed.assign(pending.begin(), pending.end());
        const std::string snapshot = fixture.snapshot_for_reconciliation();
        ReconciliationCoordinator coordinator(
            model, [snapshot](std::string) { return snapshot; });
        const auto reconciliation = coordinator.reconcile(std::string(kAccount));
        assert(reconciliation.has_value());
        assert(model.contains(kAccount, "keep"));
        std::vector<std::uint64_t> suppressed;
        for (const auto& request : pending) {
          if (model.contains(request.account, request.client_order_id)) {
            suppressed.push_back(request.id);
          }
        }
        return suppressed;
      };

  HyperliquidWebSocketGateway gateway(io, client_tls, config);
  std::vector<SubmitResult> results;
  const auto callback = [&results](SubmitResult result) {
    results.push_back(std::move(result));
  };

  gateway.submit("{}", "signature",
                 ReconnectPendingRequest{0U, std::string(kAccount), "completed",
                                         "9001"},
                 callback);
  io.run_for(std::chrono::seconds(1));
  assert(results.size() == 1U);
  assert(results.front().accepted);
  io.restart();

  gateway.submit("{}", "signature",
                 ReconnectPendingRequest{0U, std::string(kAccount), "keep", "9002"},
                 callback);
  gateway.submit("{}", "signature",
                 ReconnectPendingRequest{0U, std::string(kAccount), "replay", "9003"},
                 callback);
  io.run_for(std::chrono::seconds(5));
  assert(fixture.wait_finished());
  io.restart();
  io.poll();

  const auto envelopes = fixture.envelopes();
  assert(envelopes.size() == 2U);
  assert(envelopes[0].find("\"id\":41") != std::string::npos);
  assert(envelopes[1].find("\"id\":43") != std::string::npos);
  assert(envelopes[1].find("\"id\":42") == std::string::npos);
  assert(observed.size() == 2U);
  assert(observed[0].client_order_id == "keep");
  assert(observed[1].client_order_id == "replay");
  assert(results.size() == 2U);
  assert(results[0].accepted);
  assert(results[1].accepted);
  assert(gateway.pending_size() == 1U);

  gateway.close();
  assert(results.size() == 3U);
  assert(gateway.pending_size() == 0U);
}

}  // namespace

int main() {
  test_parser_accepts_hyperliquid_aliases_and_wrapper();
  test_parser_accepts_typed_snake_case_and_derives_filled();
  test_parser_rejects_malformed_and_missing_identity();
  test_parser_rejects_unknown_terminal_status_and_bad_quantities();
  test_coordinator_invalid_snapshot_is_atomic();
  test_coordinator_adds_updates_and_removes_valid_snapshot();
  test_gateway_public_reconnect_descriptor_and_duplicate_seams();
  test_gateway_reconnects_over_loopback_tls_and_reconciles_pending();
}
