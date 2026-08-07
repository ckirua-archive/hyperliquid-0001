#pragma once
#include "authenticated_connection.hpp"
#include "backpressure.hpp"
#include "client_outcome_serializer.hpp"
#include "metrics.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <meta>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace central {
using Clock = std::chrono::steady_clock;

struct EngineConfig {
  using PrivateCompletion =
      std::function<void(hyperliquid::PersistedOrderOutcome)>;
  using AsyncPrivateHandler =
      std::function<void(const AuthenticatedConnection&, std::string_view,
                         PrivateCompletion)>;
  // Optional sync handler for read-only private commands (runtime_info,
  // balances, positions, open_orders). Return nullopt to fall through to the
  // async place/cancel path.
  using SyncPrivateHandler = std::function<std::optional<std::string>(
      const AuthenticatedConnection&, std::string_view)>;

  double messages_per_second{100.0};
  double burst{20.0};
  std::shared_ptr<BackpressureController> backpressure;
  Metrics* metrics{nullptr};
  // The request view and authenticated context are callback-scoped. Completion
  // accepts only a durably committed canonical outcome; Engine invokes the sole
  // client serializer immediately before sending, at most once per request.
  AsyncPrivateHandler private_async_handler;
  SyncPrivateHandler sync_private_handler;
};

class TokenBucket {
 public:
  TokenBucket(double rate, double capacity)
      : rate_(rate), capacity_(capacity), tokens_(capacity), last_(Clock::now()) {
    validate(rate, capacity);
  }

  [[nodiscard]] bool consume(double amount = 1.0) {
    const auto now = Clock::now();
    tokens_ = std::min(capacity_, tokens_ +
        std::chrono::duration<double>(now - last_).count() * rate_);
    last_ = now;
    if (tokens_ < amount) return false;
    tokens_ -= amount;
    return true;
  }

 private:
  static void validate(double rate, double capacity) {
    if (!std::isfinite(rate) || rate < 0.0 ||
        !std::isfinite(capacity) || capacity <= 0.0) {
      throw std::invalid_argument("invalid rate configuration");
    }
  }

  double rate_, capacity_, tokens_;
  Clock::time_point last_;
};

// Reflection metadata is generated at compile time. GCC's C++26 reflection
// implementation returns a stable display string without runtime allocation.
template <typename T> struct message_traits {
  static constexpr auto reflection = ^^T;
  static constexpr std::string_view name =
      std::meta::display_string_of(reflection);
};
template <> struct message_traits<std::string_view> {
  static constexpr auto reflection = ^^std::string_view;
  static constexpr std::string_view name = "text";
};

template <typename Send> class Engine {
 public:
  explicit Engine(EngineConfig config) : config_(std::move(config)) {
    if (!std::isfinite(config_.messages_per_second) ||
        config_.messages_per_second < 0.0 ||
        !std::isfinite(config_.burst) || config_.burst <= 0.0) {
      throw std::invalid_argument("invalid rate configuration");
    }
  }

  void attach(AuthenticatedConnection authentication, Send send) {
    const ClientId id = authentication.connection_id;
    auto sender = std::make_shared<Send>(std::move(send));
    auto immutable_authentication =
        std::make_shared<const AuthenticatedConnection>(
            std::move(authentication));
    std::scoped_lock lock(mutex_);
    clients_.try_emplace(
        id, Client{TokenBucket(config_.messages_per_second, config_.burst),
                   std::move(sender), std::move(immutable_authentication)});
  }

  void detach(ClientId id) {
    // Extracting the node keeps destruction of the sender (user-owned code)
    // outside the engine mutex. The controller has no callbacks into Engine,
    // and every Engine path takes these locks in this same order.
    typename decltype(clients_)::node_type detached;
    {
      std::scoped_lock lock(mutex_);
      detached = clients_.extract(id);
      if (config_.backpressure) config_.backpressure->forget_client(id);
    }
  }

  void receive(ClientId id, std::string_view message) {
    if (config_.metrics) config_.metrics->record_ingress_message();

    AdmissionLease admission;
    std::shared_ptr<Send> sender;
    EngineConfig::PrivateCompletion private_completion;
    EngineConfig::AsyncPrivateHandler private_async_handler;
    std::shared_ptr<const AuthenticatedConnection> authentication;
    std::string private_request;
    // Owned buffer: sync private handlers return temporary strings; a
    // string_view into those would dangle after the handler scope ends.
    std::string response;
    {
      std::scoped_lock lock(mutex_);
      const auto it = clients_.find(id);
      if (it == clients_.end()) return;
      auto& client = it->second;

      if (config_.backpressure) {
        admission.controller = config_.backpressure;
        switch (admission.controller->admit(id)) {
          case AdmissionResult::accepted:
            admission.held = true;
            break;
          case AdmissionResult::global_rate_limited:
            response = R"({"error":"global_rate_limited"})";
            if (config_.metrics) {
              config_.metrics->record_rate_limit();
              config_.metrics->record_backpressure_rejection();
            }
            break;
          case AdmissionResult::account_rate_limited:
            response = R"({"error":"account_rate_limited"})";
            if (config_.metrics) {
              config_.metrics->record_rate_limit();
              config_.metrics->record_backpressure_rejection();
            }
            break;
          case AdmissionResult::queue_full:
            response = R"({"error":"queue_full"})";
            if (config_.metrics) {
              config_.metrics->record_queue_overflow();
              config_.metrics->record_backpressure_rejection();
            }
            break;
        }
      }

      if (response.empty() && message.size() > max_message_size) {
        response = R"({"error":"message_too_large"})";
      } else if (response.empty() && !client.bucket.consume()) {
        response = R"({"error":"rate_limited"})";
        if (config_.metrics) config_.metrics->record_rate_limit();
      } else if (response.empty() && message == R"({"op":"ping"})") {
        response = R"({"ok":true,"event":"pong"})";
      } else if (response.empty()) {
        const auto parsed = JsonObjectParser(message).parse();
        if (parsed.duplicate && config_.metrics) {
          config_.metrics->record_duplicate_request();
        }
        if (parsed.error == ParseError::malformed) {
          response = R"({"error":"malformed_json"})";
          if (config_.metrics) config_.metrics->record_malformed_request();
        } else if (parsed.error == ParseError::missing_op) {
          response = R"({"error":"missing_op"})";
        } else if (*parsed.request.op == "ping") {
          response = R"({"ok":true,"event":"pong"})";
        } else if (*parsed.request.op == "private") {
          if (client.authentication->method == AuthMethod::legacy_read_only ||
              !client.authentication->can_submit_orders) {
            response = R"({"error":"forbidden"})";
            if (config_.metrics) config_.metrics->record_auth_failure();
          } else if (config_.sync_private_handler) {
            try {
              if (auto sync = config_.sync_private_handler(
                      *client.authentication, message)) {
                response = std::move(*sync);
              } else if (config_.private_async_handler) {
                private_async_handler = config_.private_async_handler;
                authentication = client.authentication;
                private_request.assign(message);
              } else {
                response = R"({"error":"upstream_unconfigured"})";
              }
            } catch (...) {
              response = R"({"error":"invalid_request"})";
            }
          } else if (!config_.private_async_handler) {
            response = R"({"error":"upstream_unconfigured"})";
          } else {
            private_async_handler = config_.private_async_handler;
            authentication = client.authentication;
            private_request.assign(message);
          }
        } else {
          response = R"({"error":"unknown_operation"})";
        }
      }
      // Keep the sender alive after unlock. In particular, this permits a
      // sender to re-enter attach, detach, or receive without deadlocking.
      sender = client.sender;
    }
    if (private_async_handler) {
      auto pending = std::make_shared<AsyncPrivateRequest>(
          id, std::move(sender), std::move(admission));
      private_completion =
          [pending](hyperliquid::PersistedOrderOutcome outcome) {
            pending->complete(std::move(outcome));
          };
      try {
        private_async_handler(*authentication, private_request,
                              private_completion);
      } catch (...) {
        // Without a persisted outcome there is no order response to send.
      }
      return;
    }
    if (sender) (*sender)(id, response);
  }

 private:
  static constexpr std::size_t max_message_size = 64 * 1024;

  struct Request {
    std::optional<std::string> op;
  };

  enum class ParseError { none, malformed, missing_op };
  struct ParseResult {
    ParseError error;
    Request request;
    bool duplicate{false};
  };

  class JsonObjectParser {
   public:
    explicit JsonObjectParser(std::string_view input) : input_(input) {}

    [[nodiscard]] ParseResult parse() {
      Request request;
      skip_whitespace();
      if (!parse_object(0, &request)) {
        return {ParseError::malformed, {}, duplicate_};
      }
      skip_whitespace();
      if (position_ != input_.size()) {
        return {ParseError::malformed, {}, duplicate_};
      }
      if (!request.op.has_value()) {
        return {ParseError::missing_op, {}, duplicate_};
      }
      return {ParseError::none, std::move(request), duplicate_};
    }

   private:
    static constexpr std::size_t max_depth = 128;

    static bool is_digit(char value) {
      return value >= '0' && value <= '9';
    }

    static bool is_whitespace(char value) {
      return value == ' ' || value == '\t' ||
             value == '\n' || value == '\r';
    }

    static int hex_value(char value) {
      if (value >= '0' && value <= '9') return value - '0';
      if (value >= 'a' && value <= 'f') return value - 'a' + 10;
      if (value >= 'A' && value <= 'F') return value - 'A' + 10;
      return -1;
    }

    bool consume(char expected) {
      if (position_ >= input_.size() || input_[position_] != expected) {
        return false;
      }
      ++position_;
      return true;
    }

    void skip_whitespace() {
      while (position_ < input_.size() && is_whitespace(input_[position_])) {
        ++position_;
      }
    }

    static void append_codepoint(std::string& output, std::uint32_t codepoint) {
      if (codepoint <= 0x7f) {
        output.push_back(static_cast<char>(codepoint));
      } else if (codepoint <= 0x7ff) {
        output.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
      } else if (codepoint <= 0xffff) {
        output.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
      } else {
        output.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
        output.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
      }
    }

    bool parse_string(std::string& output) {
      if (!consume('"')) return false;
      output.clear();
      while (position_ < input_.size()) {
        const unsigned char value = static_cast<unsigned char>(input_[position_++]);
        if (value == '"') return true;
        if (value < 0x20) return false;
        if (value != '\\') {
          output.push_back(static_cast<char>(value));
          continue;
        }
        if (position_ >= input_.size()) return false;
        switch (input_[position_++]) {
          case '"': output.push_back('"'); break;
          case '\\': output.push_back('\\'); break;
          case '/': output.push_back('/'); break;
          case 'b': output.push_back('\b'); break;
          case 'f': output.push_back('\f'); break;
          case 'n': output.push_back('\n'); break;
          case 'r': output.push_back('\r'); break;
          case 't': output.push_back('\t'); break;
          case 'u': {
            if (position_ + 4 > input_.size()) return false;
            std::uint32_t codepoint = 0;
            for (int i = 0; i != 4; ++i) {
              const int digit = hex_value(input_[position_++]);
              if (digit < 0) return false;
              codepoint = (codepoint << 4) | static_cast<unsigned>(digit);
            }
            if (codepoint >= 0xd800 && codepoint <= 0xdbff) {
              if (position_ + 6 > input_.size() ||
                  input_[position_] != '\\' || input_[position_ + 1] != 'u') {
                return false;
              }
              position_ += 2;
              std::uint32_t low = 0;
              for (int i = 0; i != 4; ++i) {
                const int digit = hex_value(input_[position_++]);
                if (digit < 0) return false;
                low = (low << 4) | static_cast<unsigned>(digit);
              }
              if (low < 0xdc00 || low > 0xdfff) return false;
              codepoint = 0x10000 + ((codepoint - 0xd800) << 10) +
                          (low - 0xdc00);
            } else if (codepoint >= 0xdc00 && codepoint <= 0xdfff) {
              return false;
            }
            append_codepoint(output, codepoint);
            break;
          }
          default: return false;
        }
      }
      return false;
    }

    bool parse_number() {
      if (position_ < input_.size() && input_[position_] == '-') ++position_;
      if (position_ >= input_.size()) return false;
      if (input_[position_] == '0') {
        ++position_;
        if (position_ < input_.size() && is_digit(input_[position_])) {
          return false;
        }
      } else {
        if (input_[position_] < '1' || input_[position_] > '9') return false;
        while (position_ < input_.size() && is_digit(input_[position_])) ++position_;
      }
      if (position_ < input_.size() && input_[position_] == '.') {
        ++position_;
        if (position_ >= input_.size() || !is_digit(input_[position_])) return false;
        while (position_ < input_.size() && is_digit(input_[position_])) ++position_;
      }
      if (position_ < input_.size() &&
          (input_[position_] == 'e' || input_[position_] == 'E')) {
        ++position_;
        if (position_ < input_.size() &&
            (input_[position_] == '+' || input_[position_] == '-')) ++position_;
        if (position_ >= input_.size() || !is_digit(input_[position_])) return false;
        while (position_ < input_.size() && is_digit(input_[position_])) ++position_;
      }
      return true;
    }

    bool parse_value(std::size_t depth) {
      if (depth > max_depth) return false;
      skip_whitespace();
      if (position_ >= input_.size()) return false;
      switch (input_[position_]) {
        case '"': {
          std::string ignored;
          return parse_string(ignored);
        }
        case '{': return parse_object(depth + 1, nullptr);
        case '[': {
          ++position_;
          skip_whitespace();
          if (consume(']')) return true;
          for (;;) {
            if (!parse_value(depth + 1)) return false;
            skip_whitespace();
            if (consume(']')) return true;
            if (!consume(',')) return false;
            skip_whitespace();
          }
        }
        case 't':
          if (input_.substr(position_, 4) != "true") return false;
          position_ += 4;
          return true;
        case 'f':
          if (input_.substr(position_, 5) != "false") return false;
          position_ += 5;
          return true;
        case 'n':
          if (input_.substr(position_, 4) != "null") return false;
          position_ += 4;
          return true;
        default: return parse_number();
      }
    }

    bool parse_object(std::size_t depth, Request* request) {
      if (depth > max_depth || !consume('{')) return false;
      std::vector<std::string> keys;
      skip_whitespace();
      if (consume('}')) return true;
      for (;;) {
        std::string key;
        if (!parse_string(key)) return false;
        for (const auto& previous : keys) {
          if (previous == key) {
            duplicate_ = true;
            return false;
          }
        }
        keys.push_back(key);
        skip_whitespace();
        if (!consume(':')) return false;
        skip_whitespace();

        std::optional<std::string>* target = nullptr;
        if (request != nullptr && key == "op") target = &request->op;
        if (target != nullptr) {
          target->emplace();
          if (!parse_string(**target)) return false;
        } else if (!parse_value(depth + 1)) {
          return false;
        }
        skip_whitespace();
        if (consume('}')) return true;
        if (!consume(',')) return false;
        skip_whitespace();
      }
    }

    std::string_view input_;
    std::size_t position_{0};
    bool duplicate_{false};
  };

  static std::string quote_json(std::string_view value) {
    std::string output;
    output.reserve(value.size() + 2);
    output.push_back('"');
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char byte : value) {
      switch (byte) {
        case '"': output += R"(\")"; break;
        case '\\': output += R"(\\)"; break;
        case '\b': output += R"(\b)"; break;
        case '\f': output += R"(\f)"; break;
        case '\n': output += R"(\n)"; break;
        case '\r': output += R"(\r)"; break;
        case '\t': output += R"(\t)"; break;
        default:
          if (byte < 0x20) {
            output += "\\u00";
            output.push_back(hex[byte >> 4]);
            output.push_back(hex[byte & 0xf]);
          } else {
            output.push_back(static_cast<char>(byte));
          }
      }
    }
    output.push_back('"');
    return output;
  }

  struct AdmissionLease {
    AdmissionLease() = default;
    AdmissionLease(const AdmissionLease&) = delete;
    AdmissionLease& operator=(const AdmissionLease&) = delete;

    AdmissionLease(AdmissionLease&& other) noexcept
        : controller(std::move(other.controller)),
          held(std::exchange(other.held, false)) {}

    AdmissionLease& operator=(AdmissionLease&& other) noexcept {
      if (this != &other) {
        release();
        controller = std::move(other.controller);
        held = std::exchange(other.held, false);
      }
      return *this;
    }

    void release() noexcept {
      if (std::exchange(held, false) && controller) {
        controller->release();
      }
    }

    ~AdmissionLease() { release(); }

    std::shared_ptr<BackpressureController> controller;
    bool held{false};
  };

  struct AsyncPrivateRequest {
    AsyncPrivateRequest(ClientId id, std::shared_ptr<Send> sender,
                        AdmissionLease admission)
        : id(id),
          sender(std::move(sender)),
          admission(std::move(admission)) {}

    void complete(hyperliquid::PersistedOrderOutcome outcome) {
      if (completed.exchange(true)) return;
      std::string owned_response = serialize_client_outcome(outcome);
      if (owned_response.empty()) {
        admission.release();
        return;
      }

      // Keep the sender and serialized committed response owned through the
      // callback. It runs without the Engine mutex and may re-enter Engine.
      auto retained_sender = sender;
      try {
        if (retained_sender) (*retained_sender)(id, owned_response);
      } catch (...) {
        admission.release();
        throw;
      }
      admission.release();
    }
  private:
    ClientId id;
    std::shared_ptr<Send> sender;
    AdmissionLease admission;
    std::atomic_bool completed{false};
  };

  struct Client {
    TokenBucket bucket;
    std::shared_ptr<Send> sender;
    std::shared_ptr<const AuthenticatedConnection> authentication;
  };

  EngineConfig config_;
  std::mutex mutex_;
  std::unordered_map<ClientId, Client> clients_;
};
} // namespace central
