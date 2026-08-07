#include "command_router.hpp"

#include <charconv>
#include <cstdint>
#include <exception>
#include <limits>
#include <utility>
#include <vector>

namespace hyperliquid {
namespace {

enum class JsonType { object, string, number, boolean, null_value, array };

struct JsonValue {
  JsonType type{JsonType::null_value};
  std::string string;
  std::string_view raw;
  std::vector<std::pair<std::string, JsonValue>> object;
};

struct ParseFailure {
  std::string field;
};

class JsonParser {
 public:
  explicit JsonParser(std::string_view input) : input_(input) {}

  [[nodiscard]] std::expected<JsonValue, ParseFailure> parse() {
    skip_space();
    auto value = parse_value(0);
    if (!value.has_value()) return std::unexpected(std::move(value.error()));
    skip_space();
    if (position_ != input_.size()) return std::unexpected(ParseFailure{});
    return value;
  }

 private:
  static constexpr std::size_t max_depth = 128;

  [[nodiscard]] std::expected<JsonValue, ParseFailure> parse_value(std::size_t depth) {
    if (depth > max_depth || position_ >= input_.size())
      return std::unexpected(ParseFailure{});
    switch (input_[position_]) {
      case '{': return parse_object(depth + 1);
      case '[': return parse_array(depth + 1);
      case '"': return parse_string_value();
      case 't': return parse_literal("true", JsonType::boolean);
      case 'f': return parse_literal("false", JsonType::boolean);
      case 'n': return parse_literal("null", JsonType::null_value);
      default:
        if (input_[position_] == '-' ||
            (input_[position_] >= '0' && input_[position_] <= '9'))
          return parse_number();
        return std::unexpected(ParseFailure{});
    }
  }

  [[nodiscard]] std::expected<JsonValue, ParseFailure> parse_object(std::size_t depth) {
    ++position_;
    skip_space();
    JsonValue result;
    result.type = JsonType::object;
    if (consume('}')) return result;
    for (;;) {
      if (position_ >= input_.size() || input_[position_] != '"')
        return std::unexpected(ParseFailure{});
      auto key = parse_string();
      if (!key.has_value()) return std::unexpected(ParseFailure{});
      skip_space();
      if (!consume(':')) return std::unexpected(ParseFailure{});
      skip_space();
      auto value = parse_value(depth);
      if (!value.has_value()) return std::unexpected(std::move(value.error()));
      for (const auto& entry : result.object) {
        if (entry.first == *key)
          return std::unexpected(ParseFailure{*key});
      }
      result.object.emplace_back(std::move(*key), std::move(*value));
      skip_space();
      if (consume('}')) return result;
      if (!consume(',')) return std::unexpected(ParseFailure{});
      skip_space();
    }
  }

  [[nodiscard]] std::expected<JsonValue, ParseFailure> parse_array(std::size_t depth) {
    ++position_;
    skip_space();
    JsonValue result;
    result.type = JsonType::array;
    if (consume(']')) return result;
    for (;;) {
      auto value = parse_value(depth);
      if (!value.has_value()) return std::unexpected(std::move(value.error()));
      result.object.emplace_back(std::string{}, std::move(*value));
      skip_space();
      if (consume(']')) return result;
      if (!consume(',')) return std::unexpected(ParseFailure{});
      skip_space();
    }
  }

  [[nodiscard]] std::expected<JsonValue, ParseFailure> parse_string_value() {
    auto value = parse_string();
    if (!value.has_value()) return std::unexpected(std::move(value.error()));
    JsonValue result;
    result.type = JsonType::string;
    result.string = std::move(*value);
    return result;
  }

  [[nodiscard]] std::expected<std::string, ParseFailure> parse_string() {
    if (!consume('"')) return std::unexpected(ParseFailure{});
    std::string result;
    while (position_ < input_.size()) {
      const unsigned char c = static_cast<unsigned char>(input_[position_++]);
      if (c == '"') return result;
      if (c < 0x20U) return std::unexpected(ParseFailure{});
      if (c != '\\') {
        result.push_back(static_cast<char>(c));
        continue;
      }
      if (position_ >= input_.size()) return std::unexpected(ParseFailure{});
      const char escaped = input_[position_++];
      switch (escaped) {
        case '"': result.push_back('"'); break;
        case '\\': result.push_back('\\'); break;
        case '/': result.push_back('/'); break;
        case 'b': result.push_back('\b'); break;
        case 'f': result.push_back('\f'); break;
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        case 't': result.push_back('\t'); break;
        case 'u': {
          auto codepoint = parse_hex16();
          if (!codepoint.has_value()) return std::unexpected(ParseFailure{});
          std::uint32_t point = *codepoint;
          if (point >= 0xD800U && point <= 0xDBFFU) {
            if (position_ + 6 > input_.size() || input_[position_] != '\\' ||
                input_[position_ + 1] != 'u')
              return std::unexpected(ParseFailure{});
            position_ += 2;
            auto low = parse_hex16();
            if (!low.has_value() || *low < 0xDC00U || *low > 0xDFFFU)
              return std::unexpected(ParseFailure{});
            point = 0x10000U + ((point - 0xD800U) << 10U) + (*low - 0xDC00U);
          } else if (point >= 0xDC00U && point <= 0xDFFFU) {
            return std::unexpected(ParseFailure{});
          }
          append_utf8(result, point);
          break;
        }
        default: return std::unexpected(ParseFailure{});
      }
    }
    return std::unexpected(ParseFailure{});
  }

  [[nodiscard]] std::expected<std::uint16_t, ParseFailure> parse_hex16() {
    if (position_ + 4 > input_.size()) return std::unexpected(ParseFailure{});
    std::uint16_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      const char c = input_[position_++];
      unsigned digit = 0;
      if (c >= '0' && c <= '9') digit = static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') digit = static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') digit = static_cast<unsigned>(c - 'A' + 10);
      else return std::unexpected(ParseFailure{});
      value = static_cast<std::uint16_t>((value << 4U) | digit);
    }
    return value;
  }

  [[nodiscard]] std::expected<JsonValue, ParseFailure> parse_number() {
    const std::size_t begin = position_;
    if (input_[position_] == '-') ++position_;
    if (position_ >= input_.size()) return std::unexpected(ParseFailure{});
    if (input_[position_] == '0') {
      ++position_;
      if (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9')
        return std::unexpected(ParseFailure{});
    } else {
      if (input_[position_] < '1' || input_[position_] > '9')
        return std::unexpected(ParseFailure{});
      while (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9') ++position_;
    }
    if (position_ < input_.size() && input_[position_] == '.') {
      ++position_;
      if (position_ >= input_.size() || input_[position_] < '0' || input_[position_] > '9')
        return std::unexpected(ParseFailure{});
      while (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9') ++position_;
    }
    if (position_ < input_.size() && (input_[position_] == 'e' || input_[position_] == 'E')) {
      ++position_;
      if (position_ < input_.size() && (input_[position_] == '+' || input_[position_] == '-')) ++position_;
      if (position_ >= input_.size() || input_[position_] < '0' || input_[position_] > '9')
        return std::unexpected(ParseFailure{});
      while (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9') ++position_;
    }
    JsonValue result;
    result.type = JsonType::number;
    result.raw = input_.substr(begin, position_ - begin);
    return result;
  }

  [[nodiscard]] std::expected<JsonValue, ParseFailure> parse_literal(std::string_view literal,
                                                                       JsonType type) {
    if (input_.substr(position_, literal.size()) != literal)
      return std::unexpected(ParseFailure{});
    position_ += literal.size();
    JsonValue result;
    result.type = type;
    result.raw = literal;
    return result;
  }

  static void append_utf8(std::string& output, std::uint32_t point) {
    if (point <= 0x7FU) output.push_back(static_cast<char>(point));
    else if (point <= 0x7FFU) {
      output.push_back(static_cast<char>(0xC0U | (point >> 6U)));
      output.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else if (point <= 0xFFFFU) {
      output.push_back(static_cast<char>(0xE0U | (point >> 12U)));
      output.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3FU)));
      output.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else {
      output.push_back(static_cast<char>(0xF0U | (point >> 18U)));
      output.push_back(static_cast<char>(0x80U | ((point >> 12U) & 0x3FU)));
      output.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3FU)));
      output.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    }
  }

  void skip_space() noexcept {
    while (position_ < input_.size()) {
      const char c = input_[position_];
      if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
      ++position_;
    }
  }

  bool consume(char expected) noexcept {
    if (position_ >= input_.size() || input_[position_] != expected) return false;
    ++position_;
    return true;
  }

  std::string_view input_;
  std::size_t position_{0};
};

const JsonValue* field(const JsonValue& object, std::string_view key) {
  for (const auto& entry : object.object)
    if (entry.first == key) return &entry.second;
  return nullptr;
}

CommandError error(CommandErrorCode code, std::string message, std::string field = {},
                   std::string command = {}) {
  return CommandError{code, std::move(message), std::move(field), std::move(command)};
}

CommandError invalid_validation(const hyperliquid::Error& validation) {
  std::string field;
  switch (validation.code) {
    case ErrorCode::invalid_asset: field = "asset"; break;
    case ErrorCode::missing_price: field = "price"; break;
    case ErrorCode::invalid_price: field = "price"; break;
    case ErrorCode::missing_size: field = "size"; break;
    case ErrorCode::invalid_size: field = "size"; break;
    case ErrorCode::invalid_time_in_force: field = "time_in_force"; break;
    case ErrorCode::invalid_order_id: field = "order_id"; break;
    case ErrorCode::empty_batch:
    case ErrorCode::invalid_batch: field = "orders"; break;
    default: field = ""; break;
  }
  return error(CommandErrorCode::invalid_field, validation.message, std::move(field));
}

bool is_amend(std::string_view operation) {
  return operation == "amend_order" || operation == "modify_order";
}

bool is_batch_place(std::string_view operation) {
  return operation == "batch_place_orders" || operation == "batch_place_order" ||
         operation == "batch_place";
}

bool is_batch_cancel(std::string_view operation) {
  return operation == "batch_cancel_orders" || operation == "batch_cancel_order" ||
         operation == "batch_cancel";
}

bool allowed_order_field(std::string_view key) {
  return key == "asset" || key == "is_buy" || key == "price" || key == "size" ||
         key == "reduce_only" || key == "time_in_force";
}

bool is_write_operation(std::string_view operation) {
  return operation == "place_order" || operation == "cancel_order" ||
         is_amend(operation) || is_batch_place(operation) ||
         is_batch_cancel(operation);
}

bool allowed_field(std::string_view operation, std::string_view key) {
  if (key == "op") return true;
  if (key == "request_id" || key == "client_order_id")
    return is_write_operation(operation);
  if (operation == "place_order")
    return allowed_order_field(key);
  if (operation == "cancel_order")
    return key == "asset" || key == "order_id";
  if (is_amend(operation))
    return key == "order_id" || key == "order";
  if (is_batch_place(operation)) return key == "orders";
  if (is_batch_cancel(operation)) return key == "cancels";
  return false;
}

constexpr std::size_t max_identity_length = 256;

std::expected<std::string, CommandError> parse_identity(const JsonValue* value,
                                                         std::string_view key) {
  if (value == nullptr) return std::string{};
  if (value->type != JsonType::string)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "identity must be a string", std::string(key)));
  if (value->string.empty() || value->string.size() > max_identity_length) {
    return std::unexpected(error(CommandErrorCode::invalid_field,
                                 "identity must be a bounded printable string",
                                 std::string(key)));
  }
  for (const unsigned char c : value->string) {
    if (c < 0x20U || c > 0x7eU)
      return std::unexpected(error(CommandErrorCode::invalid_field,
                                   "identity must be a bounded printable string",
                                   std::string(key)));
  }
  return value->string;
}

std::expected<std::int64_t, CommandError> parse_asset(const JsonValue& value) {
  if (value.type != JsonType::number)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "asset must be an integer", "asset"));
  std::int64_t result = 0;
  const auto [end, ec] = std::from_chars(value.raw.data(),
                                          value.raw.data() + value.raw.size(),
                                          result);
  if (ec != std::errc{} || end != value.raw.data() + value.raw.size())
    return std::unexpected(error(CommandErrorCode::invalid_field,
                                 "asset must be a valid non-negative integer",
                                 "asset"));
  return result;
}

std::expected<std::uint64_t, CommandError> parse_order_id(const JsonValue& value) {
  if (value.type != JsonType::number)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "order_id must be an integer", "order_id"));
  std::uint64_t result = 0;
  const auto [end, ec] = std::from_chars(value.raw.data(),
                                          value.raw.data() + value.raw.size(),
                                          result);
  if (ec != std::errc{} || end != value.raw.data() + value.raw.size())
    return std::unexpected(error(CommandErrorCode::invalid_field,
                                 "order_id must be a valid positive integer",
                                 "order_id"));
  return result;
}

std::expected<OrderRequest, CommandError> parse_order_value(
    const JsonValue& value, bool allow_operation = false) {
  if (value.type != JsonType::object)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "order must be an object", "order"));
  for (const auto& entry : value.object) {
    if (allow_operation &&
        (entry.first == "op" || entry.first == "request_id" ||
         entry.first == "client_order_id"))
      continue;
    if (!allowed_order_field(entry.first))
      return std::unexpected(error(CommandErrorCode::invalid_field,
                                   "field is not allowed for order",
                                   entry.first));
  }
  const JsonValue* asset = field(value, "asset");
  const JsonValue* is_buy = field(value, "is_buy");
  const JsonValue* price = field(value, "price");
  const JsonValue* size = field(value, "size");
  const JsonValue* reduce_only = field(value, "reduce_only");
  const JsonValue* tif = field(value, "time_in_force");
  if (asset == nullptr) return std::unexpected(error(
      CommandErrorCode::missing_field, "missing required field", "asset"));
  if (is_buy == nullptr) return std::unexpected(error(
      CommandErrorCode::missing_field, "missing required field", "is_buy"));
  if (price == nullptr) return std::unexpected(error(
      CommandErrorCode::missing_field, "missing required field", "price"));
  if (size == nullptr) return std::unexpected(error(
      CommandErrorCode::missing_field, "missing required field", "size"));
  auto asset_number = parse_asset(*asset);
  if (!asset_number.has_value()) return std::unexpected(std::move(asset_number.error()));
  if (is_buy->type != JsonType::boolean)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "is_buy must be a boolean", "is_buy"));
  if (price->type != JsonType::string)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "price must be a string", "price"));
  if (size->type != JsonType::string)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "size must be a string", "size"));
  bool reduce_only_value = false;
  if (reduce_only != nullptr) {
    if (reduce_only->type != JsonType::boolean)
      return std::unexpected(error(CommandErrorCode::invalid_type,
                                   "reduce_only must be a boolean", "reduce_only"));
    reduce_only_value = reduce_only->raw == "true";
  }
  std::string time_in_force_value = "Gtc";
  if (tif != nullptr) {
    if (tif->type != JsonType::string)
      return std::unexpected(error(CommandErrorCode::invalid_type,
                                   "time_in_force must be a string",
                                   "time_in_force"));
    time_in_force_value = tif->string;
  }
  OrderRequest result{*asset_number, is_buy->raw == "true", price->string,
                      size->string, reduce_only_value,
                      std::move(time_in_force_value)};
  if (const auto validation = validate(result); validation.has_value())
    return std::unexpected(invalid_validation(*validation));
  return result;
}

Result parse_document(std::string_view command) {
  auto parsed = JsonParser(command).parse();
  if (!parsed.has_value()) {
    if (!parsed.error().field.empty())
      return std::unexpected(error(CommandErrorCode::duplicate_field,
                                    "duplicate JSON field", parsed.error().field));
    return std::unexpected(error(CommandErrorCode::malformed_json, "malformed JSON"));
  }
  const JsonValue& root = *parsed;
  if (root.type != JsonType::object)
    return std::unexpected(error(CommandErrorCode::malformed_json,
                                 "command must be a JSON object"));
  const JsonValue* operation_value = field(root, "op");
  if (operation_value == nullptr)
    return std::unexpected(error(CommandErrorCode::missing_command,
                                 "missing command operation", "op"));
  if (operation_value->type != JsonType::string)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "operation must be a string", "op"));
  const std::string& operation = operation_value->string;
  const bool is_order = operation == "place_order";
  const bool is_cancel = operation == "cancel_order";
  const bool amend = is_amend(operation);
  const bool batch_place = is_batch_place(operation);
  const bool batch_cancel = is_batch_cancel(operation);
  const bool is_read_only = operation == "balances" || operation == "positions" ||
                            operation == "open_orders" ||
                            operation == "runtime_info";
  if (!is_order && !is_cancel && !amend && !batch_place && !batch_cancel &&
      !is_read_only)
    return std::unexpected(error(CommandErrorCode::unsupported_command,
                                 "unsupported command", {}, operation));
  for (const auto& entry : root.object) {
    if (!allowed_field(operation, entry.first))
      return std::unexpected(error(CommandErrorCode::invalid_field,
                                   "field is not allowed for command",
                                   entry.first, operation));
  }
  std::string request_id;
  std::string client_order_id;
  if (is_write_operation(operation)) {
    auto parsed_request_id = parse_identity(field(root, "request_id"), "request_id");
    if (!parsed_request_id.has_value())
      return std::unexpected(std::move(parsed_request_id.error()));
    auto parsed_client_order_id =
        parse_identity(field(root, "client_order_id"), "client_order_id");
    if (!parsed_client_order_id.has_value())
      return std::unexpected(std::move(parsed_client_order_id.error()));
    request_id = std::move(*parsed_request_id);
    client_order_id = std::move(*parsed_client_order_id);
  }

  RoutedCommand result;
  result.operation = operation;
  result.request_id = std::move(request_id);
  result.client_order_id = std::move(client_order_id);
  if (is_read_only) {
    result.kind = RoutedCommand::Kind::read_only;
    result.request = std::monostate{};
    result.response = "";
    return result;
  }
  if (is_order) {
    auto request = parse_order_value(root, true);
    if (!request.has_value()) return std::unexpected(std::move(request.error()));
    result.kind = RoutedCommand::Kind::place_order;
    result.request = std::move(*request);
    result.response = R"({"ok":true,"command":"place_order"})";
    return result;
  }
  if (is_cancel) {
    const JsonValue* asset = field(root, "asset");
    const JsonValue* order_id = field(root, "order_id");
    if (asset == nullptr) return std::unexpected(error(
        CommandErrorCode::missing_field, "missing required field", "asset"));
    if (order_id == nullptr) return std::unexpected(error(
        CommandErrorCode::missing_field, "missing required field", "order_id"));
    auto asset_number = parse_asset(*asset);
    if (!asset_number.has_value()) return std::unexpected(std::move(asset_number.error()));
    auto order_number = parse_order_id(*order_id);
    if (!order_number.has_value()) return std::unexpected(std::move(order_number.error()));
    CancelRequest request{*asset_number, *order_number};
    if (const auto validation = validate(request); validation.has_value())
      return std::unexpected(invalid_validation(*validation));
    result.kind = RoutedCommand::Kind::cancel_order;
    result.request = std::move(request);
    result.response = R"({"ok":true,"command":"cancel_order"})";
    return result;
  }
  if (amend) {
    const JsonValue* order_id = field(root, "order_id");
    const JsonValue* order = field(root, "order");
    if (order_id == nullptr) return std::unexpected(error(
        CommandErrorCode::missing_field, "missing required field", "order_id"));
    if (order == nullptr) return std::unexpected(error(
        CommandErrorCode::missing_field, "missing required field", "order"));
    auto order_number = parse_order_id(*order_id);
    if (!order_number.has_value()) return std::unexpected(std::move(order_number.error()));
    auto parsed_order = parse_order_value(*order);
    if (!parsed_order.has_value()) return std::unexpected(std::move(parsed_order.error()));
    AmendRequest request{*order_number, std::move(*parsed_order)};
    if (const auto validation = validate(request); validation.has_value())
      return std::unexpected(invalid_validation(*validation));
    result.kind = RoutedCommand::Kind::amend_order;
    result.request = std::move(request);
    result.response = R"({"ok":true,"command":"amend_order"})";
    return result;
  }
  if (batch_place) {
    const JsonValue* orders = field(root, "orders");
    if (orders == nullptr) return std::unexpected(error(
        CommandErrorCode::missing_field, "missing required field", "orders"));
    if (orders->type != JsonType::array)
      return std::unexpected(error(CommandErrorCode::invalid_type,
                                   "orders must be an array", "orders"));
    BatchOrderRequest request;
    request.orders.reserve(orders->object.size());
    for (const auto& entry : orders->object) {
      auto parsed_order = parse_order_value(entry.second);
      if (!parsed_order.has_value()) return std::unexpected(std::move(parsed_order.error()));
      request.orders.push_back(std::move(*parsed_order));
    }
    if (const auto validation = validate(request); validation.has_value()) {
      auto converted = invalid_validation(*validation);
      converted.field = "orders";
      return std::unexpected(std::move(converted));
    }
    result.kind = RoutedCommand::Kind::batch_place_orders;
    result.request = std::move(request);
    result.response = R"({"ok":true,"command":"batch_place_orders"})";
    return result;
  }
  const JsonValue* cancels = field(root, "cancels");
  if (cancels == nullptr) return std::unexpected(error(
      CommandErrorCode::missing_field, "missing required field", "cancels"));
  if (cancels->type != JsonType::array)
    return std::unexpected(error(CommandErrorCode::invalid_type,
                                 "cancels must be an array", "cancels"));
  BatchCancelRequest request;
  request.cancels.reserve(cancels->object.size());
  for (const auto& entry : cancels->object) {
    if (entry.second.type != JsonType::object)
      return std::unexpected(error(CommandErrorCode::invalid_type,
                                   "cancel must be an object", "cancels"));
    for (const auto& field_entry : entry.second.object) {
      if (field_entry.first != "asset" && field_entry.first != "order_id")
        return std::unexpected(error(CommandErrorCode::invalid_field,
                                     "field is not allowed for cancel",
                                     field_entry.first));
    }
    const JsonValue* asset = field(entry.second, "asset");
    const JsonValue* order_id = field(entry.second, "order_id");
    if (asset == nullptr) return std::unexpected(error(
        CommandErrorCode::missing_field, "missing required field", "asset"));
    if (order_id == nullptr) return std::unexpected(error(
        CommandErrorCode::missing_field, "missing required field", "order_id"));
    auto asset_number = parse_asset(*asset);
    if (!asset_number.has_value()) return std::unexpected(std::move(asset_number.error()));
    auto order_number = parse_order_id(*order_id);
    if (!order_number.has_value()) return std::unexpected(std::move(order_number.error()));
    CancelRequest cancel{*asset_number, *order_number};
    if (const auto validation = validate(cancel); validation.has_value())
      return std::unexpected(invalid_validation(*validation));
    request.cancels.push_back(cancel);
  }
  if (const auto validation = validate(request); validation.has_value()) {
    auto converted = invalid_validation(*validation);
    converted.field = "cancels";
    return std::unexpected(std::move(converted));
  }
  result.kind = RoutedCommand::Kind::batch_cancel_orders;
  result.request = std::move(request);
  result.response = R"({"ok":true,"command":"batch_cancel_orders"})";
  return result;
}

}  // namespace

std::string_view to_string(CommandErrorCode code) noexcept {
  switch (code) {
    case CommandErrorCode::malformed_json: return "malformed_json";
    case CommandErrorCode::missing_command: return "missing_command";
    case CommandErrorCode::unsupported_command: return "unsupported_command";
    case CommandErrorCode::duplicate_field: return "duplicate_field";
    case CommandErrorCode::missing_field: return "missing_field";
    case CommandErrorCode::invalid_type: return "invalid_type";
    case CommandErrorCode::invalid_field: return "invalid_field";
    case CommandErrorCode::read_only_unavailable: return "read_only_unavailable";
    case CommandErrorCode::read_only_failure: return "read_only_failure";
  }
  return "invalid_field";
}

std::string_view to_string(RoutedCommand::Kind kind) noexcept {
  switch (kind) {
    case RoutedCommand::Kind::place_order: return "place_order";
    case RoutedCommand::Kind::cancel_order: return "cancel_order";
    case RoutedCommand::Kind::amend_order: return "amend_order";
    case RoutedCommand::Kind::batch_place_orders: return "batch_place_orders";
    case RoutedCommand::Kind::batch_cancel_orders: return "batch_cancel_orders";
    case RoutedCommand::Kind::read_only: return "read_only";
  }
  return "read_only";
}

std::string CommandError::json() const { return CommandRouter::error_json(*this); }

std::string CommandRouter::error_json(const CommandError& value) {
  std::string result = R"({"ok":false,"error":")";
  result += escape_json_string(to_string(value.code));
  if (!value.field.empty()) {
    result += R"(","field":")";
    result += escape_json_string(value.field);
  }
  if (!value.command.empty() || value.code == CommandErrorCode::unsupported_command ||
      value.code == CommandErrorCode::read_only_unavailable ||
      value.code == CommandErrorCode::read_only_failure) {
    result += R"(","command":")";
    result += escape_json_string(value.command);
  }
  result += R"("})";
  return result;
}

const OrderRequest* RoutedCommand::order() const noexcept {
  return std::get_if<OrderRequest>(&request);
}


const AmendRequest* RoutedCommand::amend() const noexcept {
  return std::get_if<AmendRequest>(&request);
}

const BatchOrderRequest* RoutedCommand::batch_orders() const noexcept {
  return std::get_if<BatchOrderRequest>(&request);
}

const BatchCancelRequest* RoutedCommand::batch_cancels() const noexcept {
  return std::get_if<BatchCancelRequest>(&request);
}
const CancelRequest* RoutedCommand::cancel() const noexcept {
  return std::get_if<CancelRequest>(&request);
}

CommandRouter::CommandRouter(ReadOnlyHandler read_only) : read_only_(std::move(read_only)) {}

CommandRouter::CommandRouter(SimpleReadOnlyHandler read_only) {
  if (read_only) {
    read_only_ = [handler = std::move(read_only)](std::string_view, std::string_view request) {
      return handler(request);
    };
  }
}

Result CommandRouter::parse(std::string_view command) const { return parse_document(command); }

Result CommandRouter::route(std::string_view command) const {
  Result parsed = parse(command);
  if (!parsed.has_value()) return parsed;
  if (!parsed->is_read_only()) return parsed;
  if (!read_only_)
    return std::unexpected(error(CommandErrorCode::read_only_unavailable,
                                  "read-only handler is unavailable", {}, parsed->operation));
  try {
    parsed->response = read_only_(parsed->operation, command);
  } catch (const std::exception& exception) {
    return std::unexpected(error(CommandErrorCode::read_only_failure, exception.what(), {}, parsed->operation));
  } catch (...) {
    return std::unexpected(error(CommandErrorCode::read_only_failure, "read-only handler failed", {}, parsed->operation));
  }
  return parsed;
}

}  // namespace hyperliquid
