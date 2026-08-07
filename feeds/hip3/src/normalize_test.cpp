#include "hip3_feed/normalize.hpp"

#include <cstdlib>
#include <iostream>

int main() {
  const auto line = hip3_feed::normalized_event(
      "book", nlohmann::json{{"coin", "BTC"}, {"bids", nlohmann::json::array()}});
  const auto value = nlohmann::json::parse(line);
  if (value.at("v") != 1 || value.at("kind") != "book") {
    std::cerr << "normalize envelope mismatch: " << line << '\n';
    return 1;
  }
  return 0;
}
