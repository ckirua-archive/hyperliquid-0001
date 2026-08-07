#include "hip3_feed/normalize.hpp"

namespace hip3_feed {

std::string normalized_event(std::string_view kind,
                             const nlohmann::json& payload) {
  nlohmann::json envelope = {
      {"v", 1},
      {"kind", std::string(kind)},
      {"payload", payload},
  };
  return envelope.dump();
}

}  // namespace hip3_feed
