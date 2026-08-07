#pragma once

#include "account_state.hpp"

#include <functional>
#include <string>
#include <string_view>

namespace hyperliquid {

// Read-only client query handlers. The callback owns transport and any
// authentication needed by the /info endpoint; this class never accepts or
// stores a private key or a signing callback.
class ClientQueryHandlers {
 public:
  using InfoPost = hyperliquid::InfoPost;

  explicit ClientQueryHandlers(InfoPost info_post);

  // Return a complete, deterministic JSON response. The callbacks are invoked
  // only for the corresponding read-only Hyperliquid info request.
  [[nodiscard]] std::string balances(std::string_view user) const;
  [[nodiscard]] std::string positions(std::string_view user) const;
  [[nodiscard]] std::string open_orders(std::string_view user) const;

  // Convenience aliases for command routers that use handler-prefixed names.
  [[nodiscard]] std::string handle_balances(std::string_view user) const {
    return balances(user);
  }
  [[nodiscard]] std::string handle_positions(std::string_view user) const {
    return positions(user);
  }
  [[nodiscard]] std::string handle_open_orders(std::string_view user) const {
    return open_orders(user);
  }

  // Dispatch a small read-only command object, for example
  // {"op":"balances","user":"0x..."}. Unknown or malformed commands are
  // rejected without invoking the info callback.
  [[nodiscard]] std::string handle(std::string_view request) const;

 private:
  InfoPost info_post_;
};

}  // namespace hyperliquid
