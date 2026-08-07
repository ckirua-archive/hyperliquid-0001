#pragma once

#include "hyperliquid.hpp"

#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <variant>

namespace hyperliquid {

// A read-only handler owns account-data retrieval and any transport/authentication.
// The router only validates the command and forwards the original JSON unchanged.
using ReadOnlyHandler =
    std::function<std::string(std::string_view operation, std::string_view request)>;
using SimpleReadOnlyHandler = std::function<std::string(std::string_view request)>;

enum class CommandErrorCode {
  malformed_json,
  missing_command,
  unsupported_command,
  duplicate_field,
  missing_field,
  invalid_type,
  invalid_field,
  read_only_unavailable,
  read_only_failure,
};

struct CommandError {
  CommandErrorCode code{CommandErrorCode::malformed_json};
  std::string message;
  std::string field;
  std::string command;

  // Stable machine-readable error response.  Message text is intentionally not
  // included: callers can safely key on the error and optional field/command.
  [[nodiscard]] std::string json() const;
};

struct RoutedCommand {
  enum class Kind {
    place_order,
    cancel_order,
    amend_order,
    modify_order = amend_order,
    batch_place_orders,
    batch_place_order = batch_place_orders,
    batch_place = batch_place_orders,
    batch_cancel_orders,
    batch_cancel_order = batch_cancel_orders,
    batch_cancel = batch_cancel_orders,
    read_only
  };

  Kind kind{Kind::read_only};
  std::variant<std::monostate, OrderRequest, CancelRequest, AmendRequest,
               BatchOrderRequest, BatchCancelRequest>
      request;
  // For actions this is the deterministic local acknowledgement.  For a
  // read-only command this is the handler's response body, byte-for-byte.
  std::string response;
  // Optional caller-supplied identities for write commands.  The parser
  // validates these as bounded, printable, non-empty strings when supplied.
  std::string request_id;
  std::string client_order_id;
  std::string operation;

  [[nodiscard]] const OrderRequest* order() const noexcept;
  [[nodiscard]] const CancelRequest* cancel() const noexcept;
  [[nodiscard]] const AmendRequest* amend() const noexcept;
  [[nodiscard]] const BatchOrderRequest* batch_orders() const noexcept;
  [[nodiscard]] const BatchCancelRequest* batch_cancels() const noexcept;
  [[nodiscard]] const AmendRequest* modify() const noexcept { return amend(); }
  [[nodiscard]] const BatchOrderRequest* batch_place() const noexcept {
    return batch_orders();
  }
  [[nodiscard]] const BatchCancelRequest* batch_cancel() const noexcept {
    return batch_cancels();
  }
  [[nodiscard]] bool is_read_only() const noexcept {
    return kind == Kind::read_only;
  }
};

using Result = std::expected<RoutedCommand, CommandError>;

class CommandRouter {
 public:
  explicit CommandRouter(ReadOnlyHandler read_only = {});
  explicit CommandRouter(SimpleReadOnlyHandler read_only);

  // Pure parsing and validation.  It never invokes a callback, signs, or does
  // network I/O.  JSON must be a single strict object with an "op" member.
  [[nodiscard]] Result parse(std::string_view command) const;

  // Parses an operation and invokes the injected callback only for balances,
  // positions, and open_orders.  Place/cancel are returned as typed requests.
  [[nodiscard]] Result route(std::string_view command) const;

  [[nodiscard]] static std::string error_json(const CommandError& error);

 private:
  ReadOnlyHandler read_only_;
};

[[nodiscard]] std::string_view to_string(CommandErrorCode code) noexcept;
[[nodiscard]] std::string_view to_string(RoutedCommand::Kind kind) noexcept;

}  // namespace hyperliquid
