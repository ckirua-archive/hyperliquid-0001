#include "audit.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace hyperliquid::runtime {
namespace {

constexpr std::array<std::uint32_t, 64> sha256_constants{
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
    0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
    0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
    0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
    0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
    0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
    0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
    0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
    0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

class Sha256 final {
 public:
  void update(std::string_view value) noexcept {
    for (const unsigned char byte : value) append_byte(byte);
  }

  Sha256Digest finish() noexcept {
    const std::uint64_t message_bits = total_bytes_ * 8U;
    append_byte(0x80U);
    while (buffer_size_ != 56) append_byte(0U);
    for (int shift = 56; shift >= 0; shift -= 8) {
      append_byte(static_cast<std::uint8_t>(message_bits >> shift));
    }

    Sha256Digest::Bytes digest{};
    for (std::size_t word = 0; word < state_.size(); ++word) {
      for (std::size_t byte = 0; byte < 4; ++byte) {
        digest[word * 4 + byte] = static_cast<std::byte>(
            state_[word] >> (24U - static_cast<unsigned>(byte * 8U)));
      }
    }
    return Sha256Digest{digest};
  }

 private:
  void append_byte(std::uint8_t byte) noexcept {
    buffer_[buffer_size_++] = byte;
    ++total_bytes_;
    if (buffer_size_ == buffer_.size()) {
      transform();
      buffer_size_ = 0;
    }
  }

  void transform() noexcept {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16; ++index) {
      const std::size_t offset = index * 4;
      words[index] = (static_cast<std::uint32_t>(buffer_[offset]) << 24U) |
                     (static_cast<std::uint32_t>(buffer_[offset + 1]) << 16U) |
                     (static_cast<std::uint32_t>(buffer_[offset + 2]) << 8U) |
                     static_cast<std::uint32_t>(buffer_[offset + 3]);
    }
    for (std::size_t index = 16; index < words.size(); ++index) {
      const std::uint32_t s0 =
          std::rotr(words[index - 15], 7) ^
          std::rotr(words[index - 15], 18) ^ (words[index - 15] >> 3U);
      const std::uint32_t s1 =
          std::rotr(words[index - 2], 17) ^
          std::rotr(words[index - 2], 19) ^ (words[index - 2] >> 10U);
      words[index] = words[index - 16] + s0 + words[index - 7] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];
    for (std::size_t index = 0; index < words.size(); ++index) {
      const std::uint32_t sum1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^
                                 std::rotr(e, 25);
      const std::uint32_t choose = (e & f) ^ (~e & g);
      const std::uint32_t temporary1 =
          h + sum1 + choose + sha256_constants[index] + words[index];
      const std::uint32_t sum0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^
                                 std::rotr(a, 22);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temporary2 = sum0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temporary1;
      d = c;
      c = b;
      b = a;
      a = temporary1 + temporary2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::array<std::uint32_t, 8> state_{0x6a09e667U, 0xbb67ae85U,
                                      0x3c6ef372U, 0xa54ff53aU,
                                      0x510e527fU, 0x9b05688cU,
                                      0x1f83d9abU, 0x5be0cd19U};
  std::array<std::uint8_t, 64> buffer_{};
  std::size_t buffer_size_{};
  std::uint64_t total_bytes_{};
};

char ascii_lower(char value) noexcept {
  return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A'))
                                      : value;
}

bool contains_case_insensitive(std::string_view value,
                               std::string_view needle) noexcept {
  if (needle.size() > value.size()) return false;
  for (std::size_t start = 0; start + needle.size() <= value.size(); ++start) {
    bool matches = true;
    for (std::size_t index = 0; index < needle.size(); ++index) {
      if (ascii_lower(value[start + index]) != needle[index]) {
        matches = false;
        break;
      }
    }
    if (matches) return true;
  }
  return false;
}

bool forbidden(std::string_view value) noexcept {
  constexpr std::array forbidden_markers{
      std::string_view{"private_key"}, std::string_view{"private key"},
      std::string_view{"seed phrase"}, std::string_view{"secret"},
      std::string_view{"token"}, std::string_view{"authorization"},
      std::string_view{"bearer "},
      std::string_view{"signature"}, std::string_view{"signed_action"},
      std::string_view{"signed action"}, std::string_view{"signed_json"},
      std::string_view{"signed payload"}, std::string_view{"raw_header"},
      std::string_view{"raw header"}, std::string_view{"request body"},
      std::string_view{"http body"}, std::string_view{"websocket body"},
      std::string_view{"environment dump"}};
  return std::ranges::any_of(forbidden_markers, [&](std::string_view marker) {
    return contains_case_insensitive(value, marker);
  });
}

std::expected<void, AuditFailureCode> validate_text(std::string_view value,
                                                    std::size_t maximum,
                                                    bool allow_empty = false) {
  if ((!allow_empty && value.empty()) || value.size() > maximum) {
    return std::unexpected(value.size() > maximum
                               ? AuditFailureCode::field_too_long
                               : AuditFailureCode::invalid_field);
  }
  if (forbidden(value)) {
    return std::unexpected(AuditFailureCode::forbidden_content);
  }
  for (std::size_t offset = 0; offset < value.size();) {
    const auto first = static_cast<unsigned char>(value[offset]);
    std::uint32_t code_point{};
    std::size_t width{};
    if (first <= 0x7fU) {
      code_point = first;
      width = 1;
    } else if (first >= 0xc2U && first <= 0xdfU) {
      code_point = first & 0x1fU;
      width = 2;
    } else if (first >= 0xe0U && first <= 0xefU) {
      code_point = first & 0x0fU;
      width = 3;
    } else if (first >= 0xf0U && first <= 0xf4U) {
      code_point = first & 0x07U;
      width = 4;
    } else {
      return std::unexpected(AuditFailureCode::invalid_utf8);
    }
    if (offset + width > value.size()) {
      return std::unexpected(AuditFailureCode::invalid_utf8);
    }
    for (std::size_t continuation = 1; continuation < width; ++continuation) {
      const auto byte = static_cast<unsigned char>(value[offset + continuation]);
      if ((byte & 0xc0U) != 0x80U) {
        return std::unexpected(AuditFailureCode::invalid_utf8);
      }
      code_point = (code_point << 6U) | (byte & 0x3fU);
    }
    if ((width == 2 && code_point < 0x80U) ||
        (width == 3 && code_point < 0x800U) ||
        (width == 4 && code_point < 0x10000U) || code_point > 0x10ffffU ||
        (code_point >= 0xd800U && code_point <= 0xdfffU)) {
      return std::unexpected(AuditFailureCode::invalid_utf8);
    }
    if (code_point <= 0x1fU || (code_point >= 0x7fU && code_point <= 0x9fU)) {
      return std::unexpected(AuditFailureCode::invalid_utf8);
    }
    offset += width;
  }
  return {};
}

template <typename Enum>
bool known(Enum value) noexcept;

template <>
bool known(AuditEventType value) noexcept {
  switch (value) {
    case AuditEventType::authentication_decision:
    case AuditEventType::durable_reservation:
    case AuditEventType::deduplication_hit:
    case AuditEventType::risk_decision:
    case AuditEventType::risk_reservation_transition:
    case AuditEventType::lease_acquired:
    case AuditEventType::lease_renewal_lost:
    case AuditEventType::lease_released:
    case AuditEventType::fenced_write_rejected:
    case AuditEventType::signing_decision:
    case AuditEventType::submission_emitted:
    case AuditEventType::canonical_outcome_committed:
    case AuditEventType::response_made_durable:
    case AuditEventType::reconciliation_correction:
    case AuditEventType::reconciliation_ambiguity:
    case AuditEventType::configuration_validation:
    case AuditEventType::signer_loaded:
    case AuditEventType::signer_rotation:
    case AuditEventType::backup_completed:
    case AuditEventType::restore_completed:
    case AuditEventType::readiness_transition:
    case AuditEventType::recovery_transition:
    case AuditEventType::operator_break_glass:
      return true;
  }
  return false;
}

template <>
bool known(AuditDecision value) noexcept {
  switch (value) {
    case AuditDecision::accepted:
    case AuditDecision::risk_rejected:
    case AuditDecision::duplicate:
    case AuditDecision::fenced:
    case AuditDecision::failed:
    case AuditDecision::completed:
      return true;
  }
  return false;
}

template <>
bool known(AuditAction value) noexcept {
  switch (value) {
    case AuditAction::place:
    case AuditAction::cancel:
    case AuditAction::modify:
    case AuditAction::query:
    case AuditAction::admin:
      return true;
  }
  return false;
}

template <>
bool known(DurableRequestStatus value) noexcept {
  switch (value) {
    case DurableRequestStatus::reserved:
    case DurableRequestStatus::risk_approved:
    case DurableRequestStatus::retryable_pre_submit:
    case DurableRequestStatus::submit_armed:
    case DurableRequestStatus::uncertain:
    case DurableRequestStatus::accepted:
    case DurableRequestStatus::upstream_rejected:
    case DurableRequestStatus::risk_rejected:
    case DurableRequestStatus::invalid_rejected:
      return true;
  }
  return false;
}

template <>
bool known(DurableClientOrderStatus value) noexcept {
  switch (value) {
    case DurableClientOrderStatus::reserved:
    case DurableClientOrderStatus::risk_approved:
    case DurableClientOrderStatus::submit_armed:
    case DurableClientOrderStatus::uncertain:
    case DurableClientOrderStatus::open:
    case DurableClientOrderStatus::rejected:
    case DurableClientOrderStatus::canceled:
    case DurableClientOrderStatus::filled:
      return true;
  }
  return false;
}

template <>
bool known(RiskDisposition value) noexcept {
  switch (value) {
    case RiskDisposition::reserved:
    case RiskDisposition::submission_unknown:
    case RiskDisposition::open:
    case RiskDisposition::released:
      return true;
  }
  return false;
}

template <>
bool known(LeaseReleaseReason value) noexcept {
  switch (value) {
    case LeaseReleaseReason::graceful_shutdown:
    case LeaseReleaseReason::startup_failed:
    case LeaseReleaseReason::dependency_lost:
      return true;
  }
  return false;
}

template <>
bool known(risk::RiskCode value) noexcept {
  return std::to_underlying(value) <=
         std::to_underlying(risk::RiskCode::internal_failure);
}

template <>
bool known(CanonicalOrderOutcome value) noexcept {
  return std::to_underlying(value) <=
         std::to_underlying(CanonicalOrderOutcome::indeterminate);
}

template <>
bool known(OutcomeSource value) noexcept {
  return std::to_underlying(value) <=
         std::to_underlying(OutcomeSource::reconciliation);
}

template <>
bool known(OutcomeFailureCategory value) noexcept {
  return std::to_underlying(value) <=
         std::to_underlying(OutcomeFailureCategory::internal);
}

template <>
bool known(OutcomeReason value) noexcept {
  return std::to_underlying(value) <=
         std::to_underlying(OutcomeReason::internal_error);
}

template <>
bool known(SubmissionPhase value) noexcept {
  return std::to_underlying(value) <=
         std::to_underlying(SubmissionPhase::awaiting_reply);
}

template <typename Enum>
bool known_optional(const std::optional<Enum>& value) noexcept {
  return !value || known(*value);
}

bool nonzero(std::span<const std::byte> bytes) noexcept {
  return std::ranges::any_of(bytes,
                             [](std::byte value) { return value != std::byte{}; });
}

std::string hex(std::span<const std::byte> bytes) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result(bytes.size() * 2, '0');
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    const auto value = std::to_integer<unsigned char>(bytes[index]);
    result[index * 2] = digits[value >> 4U];
    result[index * 2 + 1] = digits[value & 0x0fU];
  }
  return result;
}

void append_json_string(std::string& output, std::string_view value) {
  output.push_back('"');
  for (const char character : value) {
    switch (character) {
      case '"':
        output.append("\\\"");
        break;
      case '\\':
        output.append("\\\\");
        break;
      default:
        output.push_back(character);
        break;
    }
  }
  output.push_back('"');
}

void append_unsigned(std::string& output, std::uint64_t value) {
  std::array<char, 20> buffer{};
  const auto [end, error] =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (error == std::errc{}) output.append(buffer.data(), end);
}

void append_signed(std::string& output, std::int64_t value) {
  std::array<char, 21> buffer{};
  const auto [end, error] =
      std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
  if (error == std::errc{}) output.append(buffer.data(), end);
}

std::string_view event_name(AuditEventType value) noexcept {
  switch (value) {
    case AuditEventType::authentication_decision: return "authentication_decision";
    case AuditEventType::durable_reservation: return "durable_reservation";
    case AuditEventType::deduplication_hit: return "deduplication_hit";
    case AuditEventType::risk_decision: return "risk_decision";
    case AuditEventType::risk_reservation_transition: return "risk_reservation_transition";
    case AuditEventType::lease_acquired: return "lease_acquired";
    case AuditEventType::lease_renewal_lost: return "lease_renewal_lost";
    case AuditEventType::lease_released: return "lease_released";
    case AuditEventType::fenced_write_rejected: return "fenced_write_rejected";
    case AuditEventType::signing_decision: return "signing_decision";
    case AuditEventType::submission_emitted: return "submission_emitted";
    case AuditEventType::canonical_outcome_committed: return "canonical_outcome_committed";
    case AuditEventType::response_made_durable: return "response_made_durable";
    case AuditEventType::reconciliation_correction: return "reconciliation_correction";
    case AuditEventType::reconciliation_ambiguity: return "reconciliation_ambiguity";
    case AuditEventType::configuration_validation: return "configuration_validation";
    case AuditEventType::signer_loaded: return "signer_loaded";
    case AuditEventType::signer_rotation: return "signer_rotation";
    case AuditEventType::backup_completed: return "backup_completed";
    case AuditEventType::restore_completed: return "restore_completed";
    case AuditEventType::readiness_transition: return "readiness_transition";
    case AuditEventType::recovery_transition: return "recovery_transition";
    case AuditEventType::operator_break_glass: return "operator_break_glass";
  }
  return {};
}

std::string_view action_name(AuditAction value) noexcept {
  switch (value) {
    case AuditAction::place: return "place";
    case AuditAction::cancel: return "cancel";
    case AuditAction::modify: return "modify";
    case AuditAction::query: return "query";
    case AuditAction::admin: return "admin";
  }
  return {};
}

std::string_view decision_name(AuditDecision value) noexcept {
  switch (value) {
    case AuditDecision::accepted: return "accepted";
    case AuditDecision::risk_rejected: return "risk_rejected";
    case AuditDecision::duplicate: return "duplicate";
    case AuditDecision::fenced: return "fenced";
    case AuditDecision::failed: return "failed";
    case AuditDecision::completed: return "completed";
  }
  return {};
}

std::string_view detail_name(AuditDetailKey value) noexcept {
  switch (value) {
    case AuditDetailKey::backup_id: return "backup_id";
    case AuditDetailKey::configuration_component: return "configuration_component";
    case AuditDetailKey::correlation_hash: return "correlation_hash";
    case AuditDetailKey::operator_reason: return "operator_reason";
    case AuditDetailKey::readiness_reason: return "readiness_reason";
    case AuditDetailKey::reconciliation_result: return "reconciliation_result";
    case AuditDetailKey::recovery_source: return "recovery_source";
    case AuditDetailKey::restore_id: return "restore_id";
    case AuditDetailKey::signer_address: return "signer_address";
  }
  return {};
}

std::string_view request_status_name(DurableRequestStatus value) noexcept {
  switch (value) {
    case DurableRequestStatus::reserved: return "reserved";
    case DurableRequestStatus::risk_approved: return "risk_approved";
    case DurableRequestStatus::retryable_pre_submit: return "retryable_pre_submit";
    case DurableRequestStatus::submit_armed: return "submit_armed";
    case DurableRequestStatus::uncertain: return "uncertain";
    case DurableRequestStatus::accepted: return "accepted";
    case DurableRequestStatus::upstream_rejected: return "upstream_rejected";
    case DurableRequestStatus::risk_rejected: return "risk_rejected";
    case DurableRequestStatus::invalid_rejected: return "invalid_rejected";
  }
  return {};
}
std::string_view lease_release_name(LeaseReleaseReason value) noexcept {
  switch (value) {
    case LeaseReleaseReason::graceful_shutdown: return "graceful_shutdown";
    case LeaseReleaseReason::startup_failed: return "startup_failed";
    case LeaseReleaseReason::dependency_lost: return "dependency_lost";
  }
  return {};
}


std::string_view client_status_name(DurableClientOrderStatus value) noexcept {
  switch (value) {
    case DurableClientOrderStatus::reserved: return "reserved";
    case DurableClientOrderStatus::risk_approved: return "risk_approved";
    case DurableClientOrderStatus::submit_armed: return "submit_armed";
    case DurableClientOrderStatus::uncertain: return "uncertain";
    case DurableClientOrderStatus::open: return "open";
    case DurableClientOrderStatus::rejected: return "rejected";
    case DurableClientOrderStatus::canceled: return "canceled";
    case DurableClientOrderStatus::filled: return "filled";
  }
  return {};
}

std::string_view risk_state_name(RiskDisposition value) noexcept {
  switch (value) {
    case RiskDisposition::reserved: return "reserved";
    case RiskDisposition::submission_unknown: return "submission_unknown";
    case RiskDisposition::open: return "open";
    case RiskDisposition::released: return "released";
  }
  return {};
}

void append_optional_string(std::string& output,
                            const std::optional<std::string_view>& value) {
  if (value) append_json_string(output, *value);
  else output.append("null");
}

void append_optional_unsigned(std::string& output,
                              const std::optional<std::uint64_t>& value) {
  if (value) append_unsigned(output, *value);
  else output.append("null");
}

bool successful_outcome(CanonicalOrderOutcome outcome) noexcept {
  switch (outcome) {
    case CanonicalOrderOutcome::accepted:
    case CanonicalOrderOutcome::open:
    case CanonicalOrderOutcome::partially_filled:
    case CanonicalOrderOutcome::filled:
    case CanonicalOrderOutcome::canceled: return true;
    case CanonicalOrderOutcome::rejected:
    case CanonicalOrderOutcome::indeterminate: return false;
  }
  return false;
}

bool valid_success_reason(CanonicalOrderOutcome outcome,
                          OutcomeReason reason) noexcept {
  switch (outcome) {
    case CanonicalOrderOutcome::accepted:
      return reason == OutcomeReason::acknowledged;
    case CanonicalOrderOutcome::open:
      return reason == OutcomeReason::resting;
    case CanonicalOrderOutcome::partially_filled:
      return reason == OutcomeReason::partial_fill;
    case CanonicalOrderOutcome::filled:
      return reason == OutcomeReason::full_fill;
    case CanonicalOrderOutcome::canceled:
      return reason == OutcomeReason::canceled_by_exchange;
    case CanonicalOrderOutcome::rejected:
    case CanonicalOrderOutcome::indeterminate: return false;
  }
  return false;
}

bool valid_local_pair(OutcomeFailureCategory category,
                      OutcomeReason reason) noexcept {
  switch (category) {
    case OutcomeFailureCategory::validation:
      return reason == OutcomeReason::invalid_request;
    case OutcomeFailureCategory::identity:
      return reason == OutcomeReason::unauthorized_principal;
    case OutcomeFailureCategory::reservation:
      return reason == OutcomeReason::duplicate_request ||
             reason == OutcomeReason::ownership_conflict;
    case OutcomeFailureCategory::risk:
      return reason == OutcomeReason::risk_rejected;
    case OutcomeFailureCategory::signing:
      return reason == OutcomeReason::signer_unavailable ||
             reason == OutcomeReason::signing_failed;
    case OutcomeFailureCategory::capacity:
      return reason == OutcomeReason::gateway_capacity;
    case OutcomeFailureCategory::shutdown:
      return reason == OutcomeReason::gateway_shutdown;
    case OutcomeFailureCategory::internal:
      return reason == OutcomeReason::internal_error;
    default: return false;
  }
}

bool valid_transport_pair(OutcomeFailureCategory category,
                          OutcomeReason reason) noexcept {
  switch (category) {
    case OutcomeFailureCategory::capacity:
      return reason == OutcomeReason::gateway_capacity;
    case OutcomeFailureCategory::dns:
      return reason == OutcomeReason::dns_failure;
    case OutcomeFailureCategory::tcp:
      return reason == OutcomeReason::tcp_failure;
    case OutcomeFailureCategory::tls:
      return reason == OutcomeReason::tls_failure;
    case OutcomeFailureCategory::websocket:
      return reason == OutcomeReason::websocket_failure;
    case OutcomeFailureCategory::shutdown:
      return reason == OutcomeReason::gateway_shutdown;
    case OutcomeFailureCategory::internal:
      return reason == OutcomeReason::internal_error;
    default: return false;
  }
}

bool valid_exchange_ambiguity_pair(OutcomeFailureCategory category,
                                   OutcomeReason reason) noexcept {
  switch (category) {
    case OutcomeFailureCategory::malformed_response:
      return reason == OutcomeReason::malformed_json ||
             reason == OutcomeReason::unsupported_status ||
             reason == OutcomeReason::invalid_identifier ||
             reason == OutcomeReason::invalid_quantity ||
             reason == OutcomeReason::quantity_status_conflict ||
             reason == OutcomeReason::invalid_sequence ||
             reason == OutcomeReason::stale_sequence;
    case OutcomeFailureCategory::correlation:
      return reason == OutcomeReason::missing_transport_id ||
             reason == OutcomeReason::unknown_transport_id ||
             reason == OutcomeReason::correlation_mismatch;
    case OutcomeFailureCategory::internal:
      return reason == OutcomeReason::internal_error;
    default: return false;
  }
}

bool valid_reconciliation_ambiguity_pair(OutcomeFailureCategory category,
                                         OutcomeReason reason) noexcept {
  if (category == OutcomeFailureCategory::correlation) {
    return reason == OutcomeReason::correlation_mismatch;
  }
  if (category == OutcomeFailureCategory::internal) {
    return reason == OutcomeReason::internal_error;
  }
  return category == OutcomeFailureCategory::reconciliation &&
         (reason == OutcomeReason::reconciliation_unresolved ||
          reason == OutcomeReason::invalid_sequence ||
          reason == OutcomeReason::stale_sequence ||
          reason == OutcomeReason::conflicting_terminal_state);
}

bool valid_outcome_tuple(const NormalizedOrderOutcome& outcome) noexcept {
  const bool simulation_source = outcome.source == OutcomeSource::simulation;
  if (simulation_source != outcome.simulated) return false;

  if (successful_outcome(outcome.outcome)) {
    if (outcome.failure_category != OutcomeFailureCategory::none ||
        !valid_success_reason(outcome.outcome, outcome.reason)) {
      return false;
    }
    if (simulation_source) {
      return outcome.outcome == CanonicalOrderOutcome::accepted &&
             !outcome.reconciliation_required;
    }
    if (outcome.source != OutcomeSource::exchange_response &&
        outcome.source != OutcomeSource::reconciliation) {
      return false;
    }
    return outcome.reconciliation_required ==
           (outcome.outcome == CanonicalOrderOutcome::accepted);
  }

  if (outcome.outcome == CanonicalOrderOutcome::rejected) {
    if (outcome.reconciliation_required ||
        outcome.failure_category == OutcomeFailureCategory::none) {
      return false;
    }
    switch (outcome.source) {
      case OutcomeSource::local_pre_submit:
        return valid_local_pair(outcome.failure_category, outcome.reason);
      case OutcomeSource::transport_failure:
        return valid_transport_pair(outcome.failure_category, outcome.reason);
      case OutcomeSource::timeout:
        return outcome.failure_category == OutcomeFailureCategory::timeout &&
               outcome.reason == OutcomeReason::response_timeout;
      case OutcomeSource::exchange_response:
      case OutcomeSource::reconciliation:
        return outcome.failure_category ==
                   OutcomeFailureCategory::exchange_rejection &&
               outcome.reason == OutcomeReason::exchange_rejected;
      case OutcomeSource::simulation: return false;
    }
    return false;
  }

  if (outcome.outcome != CanonicalOrderOutcome::indeterminate ||
      outcome.retryable || !outcome.reconciliation_required ||
      outcome.failure_category == OutcomeFailureCategory::none) {
    return false;
  }
  switch (outcome.source) {
    case OutcomeSource::exchange_response:
      return valid_exchange_ambiguity_pair(outcome.failure_category,
                                           outcome.reason);
    case OutcomeSource::local_pre_submit:
      return outcome.failure_category == OutcomeFailureCategory::internal &&
             outcome.reason == OutcomeReason::internal_error;
    case OutcomeSource::transport_failure:
      return valid_transport_pair(outcome.failure_category, outcome.reason);
    case OutcomeSource::timeout:
      return outcome.failure_category == OutcomeFailureCategory::timeout &&
             outcome.reason == OutcomeReason::response_timeout;
    case OutcomeSource::reconciliation:
      return valid_reconciliation_ambiguity_pair(outcome.failure_category,
                                                 outcome.reason);
    case OutcomeSource::simulation: return false;
  }
  return false;
}

std::expected<void, AuditFailureCode> validate_outcome(
    const AuditEvent& event) {
  if (!event.canonical_outcome) return {};
  const auto& outcome = *event.canonical_outcome;
  if (!known(outcome.outcome) || !known(outcome.source) ||
      !known(outcome.failure_category) || !known(outcome.reason) ||
      !known(outcome.submission_phase)) {
    return std::unexpected(AuditFailureCode::invalid_outcome);
  }
  if (!valid_outcome_tuple(outcome)) {
    return std::unexpected(AuditFailureCode::invalid_outcome);
  }
  if (!event.principal_id || !event.request_id || !event.client_order_id ||
      outcome.correlation.principal_id != *event.principal_id ||
      outcome.correlation.request_id != event.request_id->value() ||
      outcome.correlation.client_order_id != event.client_order_id->value()) {
    return std::unexpected(AuditFailureCode::invalid_outcome);
  }
  if (event.transport_generation &&
      outcome.correlation.transport_id != *event.transport_generation) {
    return std::unexpected(AuditFailureCode::invalid_outcome);
  }
  if (auto result = validate_text(outcome.correlation.request_id,
                                  durable_identifier_max_size);
      !result) return result;
  if (auto result = validate_text(outcome.correlation.client_order_id,
                                  durable_identifier_max_size);
      !result) return result;
  if (outcome.correlation.exchange_order_id) {
    if (auto result = validate_text(*outcome.correlation.exchange_order_id,
                                    durable_identifier_max_size);
        !result) return result;
  }
  const auto validate_quantity = [](const std::optional<DecimalQuantity>& value)
      -> std::expected<void, AuditFailureCode> {
    if (!value) return {};
    const auto parsed = parse_decimal_quantity(value->value);
    if (!parsed || parsed->value != value->value) {
      return std::unexpected(AuditFailureCode::invalid_outcome);
    }
    return {};
  };
  if (auto result = validate_quantity(outcome.quantities.quantity); !result)
    return result;
  if (auto result = validate_quantity(outcome.quantities.filled); !result)
    return result;
  return validate_quantity(outcome.quantities.remaining);
}

bool has_request_identity(const AuditEvent& event) noexcept {
  return event.principal_id && event.request_id && event.client_order_id;
}

std::expected<void, AuditFailureCode> require_event_fields(
    const AuditEvent& event) {
  const auto missing = [] {
    return std::expected<void, AuditFailureCode>{
        std::unexpected(AuditFailureCode::missing_required_field)};
  };
  switch (event.event_type) {
    case AuditEventType::authentication_decision:
      if (!event.principal_id) return missing();
      break;
    case AuditEventType::durable_reservation:
      if (!has_request_identity(event) || !event.action || !event.fence ||
          !event.request_state_after) return missing();
      break;
    case AuditEventType::deduplication_hit:
      if (!has_request_identity(event) || !event.action ||
          event.decision != AuditDecision::duplicate) return missing();
      break;
    case AuditEventType::risk_decision:
      if (!has_request_identity(event) || !event.action ||
          !event.policy_generation || !event.snapshot_generation) return missing();
      if (event.decision == AuditDecision::accepted && !event.reservation_id)
        return missing();
      if (event.decision == AuditDecision::risk_rejected && !event.risk_code)
        return missing();
      if (event.decision != AuditDecision::accepted &&
          event.decision != AuditDecision::risk_rejected) return missing();
      break;
    case AuditEventType::risk_reservation_transition:
      if (!event.principal_id || !event.client_order_id || !event.reservation_id ||
          !event.fence || !event.policy_generation || !event.risk_state_before ||
          !event.risk_state_after) return missing();
      break;
    case AuditEventType::lease_acquired:
      if (!event.fence || !event.lease_holder || !event.host_boot ||
          !event.lease_generation ||
          event.decision != AuditDecision::accepted) return missing();
      break;
    case AuditEventType::lease_renewal_lost:
      if (!event.fence || !event.lease_holder || !event.lease_generation ||
          !event.lifecycle_generation || event.decision != AuditDecision::failed)
        return missing();
      break;
    case AuditEventType::lease_released:
      if (!event.fence || !event.lease_holder || !event.lease_generation ||
          !event.lease_release_reason ||
          event.decision != AuditDecision::completed) return missing();
      break;
    case AuditEventType::fenced_write_rejected:
      if (!event.fence || event.decision != AuditDecision::fenced) return missing();
      break;
    case AuditEventType::signing_decision:
      if (!has_request_identity(event) || !event.reservation_id || !event.fence ||
          !event.action || !event.lifecycle_generation) return missing();
      break;
    case AuditEventType::submission_emitted:
      if (!has_request_identity(event) || !event.reservation_id || !event.fence ||
          !event.action || !event.lifecycle_generation ||
          event.request_state_after != DurableRequestStatus::submit_armed ||
          event.decision != AuditDecision::accepted) return missing();
      break;
    case AuditEventType::canonical_outcome_committed:
      if (!has_request_identity(event) || !event.fence || !event.action ||
          !event.canonical_outcome || !event.request_state_after ||
          event.decision != AuditDecision::completed) return missing();
      break;
    case AuditEventType::response_made_durable:
      if (!has_request_identity(event) || !event.canonical_outcome ||
          event.decision != AuditDecision::completed) return missing();
      break;
    case AuditEventType::reconciliation_correction:
      if (!has_request_identity(event) || !event.fence ||
          !event.canonical_outcome || !event.request_state_before ||
          !event.request_state_after || event.decision != AuditDecision::completed)
        return missing();
      break;
    case AuditEventType::reconciliation_ambiguity:
      if (!has_request_identity(event) || !event.fence ||
          !event.canonical_outcome ||
          event.canonical_outcome->outcome != CanonicalOrderOutcome::indeterminate)
        return missing();
      break;
    case AuditEventType::configuration_validation:
    case AuditEventType::signer_loaded:
    case AuditEventType::signer_rotation:
    case AuditEventType::backup_completed:
    case AuditEventType::restore_completed:
      break;
    case AuditEventType::readiness_transition:
      if (!event.lifecycle_generation) return missing();
      break;
    case AuditEventType::recovery_transition:
      if (!has_request_identity(event) || !event.fence ||
          !event.request_state_before || !event.request_state_after)
        return missing();
      break;
    case AuditEventType::operator_break_glass:
      if (!event.principal_id || event.action != AuditAction::admin ||
          !event.lifecycle_generation) return missing();
      break;
  }
  return {};
}

void append_outcome(std::string& output, const NormalizedOrderOutcome& outcome) {
  output.append("{\"outcome\":");
  append_json_string(output, to_string(outcome.outcome));
  output.append(",\"source\":");
  append_json_string(output, to_string(outcome.source));
  output.append(",\"failure_category\":");
  append_json_string(output, to_string(outcome.failure_category));
  output.append(",\"reason\":");
  append_json_string(output, to_string(outcome.reason));
  output.append(",\"correlation\":{\"principal_id\":");
  append_json_string(output, outcome.correlation.principal_id.value());
  output.append(",\"request_id\":");
  append_json_string(output, outcome.correlation.request_id);
  output.append(",\"client_order_id\":");
  append_json_string(output, outcome.correlation.client_order_id);
  output.append(",\"exchange_order_id\":");
  append_optional_string(output, outcome.correlation.exchange_order_id
                                     ? std::optional<std::string_view>{
                                           *outcome.correlation.exchange_order_id}
                                     : std::nullopt);
  output.append(",\"transport_id\":");
  append_unsigned(output, outcome.correlation.transport_id);
  output.append("},\"quantities\":{\"quantity\":");
  append_optional_string(output, outcome.quantities.quantity
                                     ? std::optional<std::string_view>{
                                           outcome.quantities.quantity->value}
                                     : std::nullopt);
  output.append(",\"filled\":");
  append_optional_string(output, outcome.quantities.filled
                                     ? std::optional<std::string_view>{
                                           outcome.quantities.filled->value}
                                     : std::nullopt);
  output.append(",\"remaining\":");
  append_optional_string(output, outcome.quantities.remaining
                                     ? std::optional<std::string_view>{
                                           outcome.quantities.remaining->value}
                                     : std::nullopt);
  output.append("},\"exchange_sequence\":");
  append_optional_unsigned(output, outcome.exchange_sequence);
  output.append(",\"submission_phase\":");
  append_json_string(output, to_string(outcome.submission_phase));
  output.append(",\"retryable\":");
  output.append(outcome.retryable ? "true" : "false");
  output.append(",\"reconciliation_required\":");
  output.append(outcome.reconciliation_required ? "true" : "false");
  output.append(",\"simulated\":");
  output.append(outcome.simulated ? "true" : "false");
  output.push_back('}');
}

std::string encode_valid_event(const AuditEvent& event,
                               std::int64_t occurred_at_unix_ms) {
  std::string output;
  output.reserve(1536);
  output.append("{\"schema_version\":1,\"audit_id\":");
  append_json_string(output, hex(event.audit_id.bytes));
  output.append(",\"occurred_at_unix_ms\":");
  append_signed(output, occurred_at_unix_ms);
  output.append(",\"event_type\":");
  append_json_string(output, event_name(event.event_type));
  output.append(",\"account\":{\"network\":");
  append_json_string(output, event.account.network.value());
  output.append(",\"signer_account_fingerprint\":");
  append_json_string(output, hex(event.account.signer_account_fingerprint.bytes()));
  output.append("},\"principal_id\":");
  append_optional_string(output, event.principal_id
                                     ? std::optional<std::string_view>{
                                           event.principal_id->value()}
                                     : std::nullopt);
  output.append(",\"request_id\":");
  append_optional_string(output, event.request_id
                                     ? std::optional<std::string_view>{
                                           event.request_id->value()}
                                     : std::nullopt);
  output.append(",\"client_order_id\":");
  append_optional_string(output, event.client_order_id
                                     ? std::optional<std::string_view>{
                                           event.client_order_id->value()}
                                     : std::nullopt);
  output.append(",\"reservation_id\":");
  append_optional_string(output, event.reservation_id
                                     ? std::optional<std::string_view>{
                                           event.reservation_id->value()}
                                     : std::nullopt);
  output.append(",\"fence\":");
  if (event.fence) {
    output.append("{\"epoch\":");
    append_unsigned(output, event.fence->fence_epoch);
    output.append(",\"counter\":");
    append_unsigned(output, event.fence->fence_counter);
    output.push_back('}');
  } else {
    output.append("null");
  }
  output.append(",\"lease_holder_id\":");
  if (event.lease_holder) append_json_string(output, hex(event.lease_holder->bytes));
  else output.append("null");
  output.append(",\"host_boot_id\":");
  if (event.host_boot) append_json_string(output, hex(event.host_boot->bytes));
  else output.append("null");
  output.append(",\"lease_release_reason\":");
  append_optional_string(output, event.lease_release_reason
                                     ? std::optional<std::string_view>{
                                           lease_release_name(
                                               *event.lease_release_reason)}
                                     : std::nullopt);
  output.append(",\"action\":");
  append_optional_string(output, event.action
                                     ? std::optional<std::string_view>{
                                           action_name(*event.action)}
                                     : std::nullopt);
  output.append(",\"decision\":");
  append_json_string(output, decision_name(event.decision));
  output.append(",\"risk_code\":");
  append_optional_string(output, event.risk_code
                                     ? std::optional<std::string_view>{
                                           risk::risk_code(*event.risk_code)}
                                     : std::nullopt);
  output.append(",\"policy_generation\":");
  append_optional_unsigned(output, event.policy_generation);
  output.append(",\"lifecycle_generation\":");
  append_optional_unsigned(output, event.lifecycle_generation);
  output.append(",\"lease_generation\":");
  append_optional_unsigned(output, event.lease_generation);
  output.append(",\"transport_generation\":");
  append_optional_unsigned(output, event.transport_generation);
  output.append(",\"snapshot_generation\":");
  append_optional_unsigned(output, event.snapshot_generation);
  output.append(",\"request_state_before\":");
  append_optional_string(output, event.request_state_before
                                     ? std::optional<std::string_view>{
                                           request_status_name(*event.request_state_before)}
                                     : std::nullopt);
  output.append(",\"request_state_after\":");
  append_optional_string(output, event.request_state_after
                                     ? std::optional<std::string_view>{
                                           request_status_name(*event.request_state_after)}
                                     : std::nullopt);
  output.append(",\"client_order_state_before\":");
  append_optional_string(output, event.client_order_state_before
                                     ? std::optional<std::string_view>{
                                           client_status_name(*event.client_order_state_before)}
                                     : std::nullopt);
  output.append(",\"client_order_state_after\":");
  append_optional_string(output, event.client_order_state_after
                                     ? std::optional<std::string_view>{
                                           client_status_name(*event.client_order_state_after)}
                                     : std::nullopt);
  output.append(",\"risk_state_before\":");
  append_optional_string(output, event.risk_state_before
                                     ? std::optional<std::string_view>{
                                           risk_state_name(*event.risk_state_before)}
                                     : std::nullopt);
  output.append(",\"risk_state_after\":");
  append_optional_string(output, event.risk_state_after
                                     ? std::optional<std::string_view>{
                                           risk_state_name(*event.risk_state_after)}
                                     : std::nullopt);
  output.append(",\"canonical_outcome\":");
  if (event.canonical_outcome) append_outcome(output, *event.canonical_outcome);
  else output.append("null");
  output.append(",\"service_version\":");
  append_json_string(output, hex(event.service_version.bytes()));
  output.append(",\"deployment_id\":");
  append_json_string(output, event.deployment_id);
  output.append(",\"details\":{");
  bool first = true;
  for (const auto& [key, value] : event.details) {
    if (!first) output.push_back(',');
    first = false;
    append_json_string(output, detail_name(key));
    output.push_back(':');
    append_json_string(output, value);
  }
  output.append("}}");
  return output;
}

}  // namespace

std::expected<void, AuditFailureCode> validate_audit_event(
    const AuditEvent& event) {
  if (!known(event.event_type)) {
    return std::unexpected(AuditFailureCode::invalid_event_type);
  }
  if (!known(event.decision)) {
    return std::unexpected(AuditFailureCode::invalid_decision);
  }
  if (!nonzero(event.audit_id.bytes) || !nonzero(event.service_version.bytes())) {
    return std::unexpected(AuditFailureCode::invalid_field);
  }
  if (auto result = validate_text(event.account.network.value(),
                                  durable_identifier_max_size);
      !result) return result;
  if (auto result = validate_text(event.deployment_id,
                                  audit_deployment_id_max_size);
      !result) return result;
  if (event.principal_id) {
    if (auto result = validate_text(event.principal_id->value(),
                                    central::PrincipalId::max_size);
        !result) return result;
  }
  if (event.request_id) {
    if (auto result = validate_text(event.request_id->value(),
                                    durable_identifier_max_size);
        !result) return result;
  }
  if (event.client_order_id) {
    if (auto result = validate_text(event.client_order_id->value(),
                                    durable_identifier_max_size);
        !result) return result;
  }
  if (event.reservation_id) {
    if (auto result = validate_text(event.reservation_id->value(),
                                    durable_identifier_max_size);
        !result) return result;
  }
  if (event.fence &&
      (event.fence->fence_epoch == 0 || event.fence->fence_counter == 0)) {
    return std::unexpected(AuditFailureCode::invalid_field);
  }
  if ((event.lease_holder && !nonzero(event.lease_holder->bytes)) ||
      (event.host_boot && !nonzero(event.host_boot->bytes)) ||
      (event.lease_release_reason && !known(*event.lease_release_reason))) {
    return std::unexpected(AuditFailureCode::invalid_field);
  }
  const auto invalid_generation = [](const auto& generation) {
    return generation && *generation == 0;
  };
  if (invalid_generation(event.policy_generation) ||
      invalid_generation(event.lifecycle_generation) ||
      invalid_generation(event.lease_generation) ||
      invalid_generation(event.transport_generation) ||
      invalid_generation(event.snapshot_generation) ||
      (event.risk_code && !known(*event.risk_code))) {
    return std::unexpected(AuditFailureCode::invalid_field);
  }
  if ((event.action && !known(*event.action)) ||
      !known_optional(event.request_state_before) ||
      !known_optional(event.request_state_after) ||
      !known_optional(event.client_order_state_before) ||
      !known_optional(event.client_order_state_after) ||
      !known_optional(event.risk_state_before) ||
      !known_optional(event.risk_state_after)) {
    return std::unexpected(AuditFailureCode::invalid_field);
  }
  if (event.details.size() > audit_detail_max_count) {
    return std::unexpected(AuditFailureCode::too_many_details);
  }
  for (const auto& [key, value] : event.details) {
    if (detail_name(key).empty()) {
      return std::unexpected(AuditFailureCode::invalid_field);
    }
    if (auto result = validate_text(value, audit_detail_max_size); !result)
      return result;
  }
  if (auto result = validate_outcome(event); !result) return result;
  return require_event_fields(event);
}

std::expected<std::string, AuditFailureCode> encode_audit_event(
    const AuditEvent& event, std::int64_t occurred_at_unix_ms) {
  if (occurred_at_unix_ms < 0) {
    return std::unexpected(AuditFailureCode::invalid_field);
  }
  if (auto valid = validate_audit_event(event); !valid)
    return std::unexpected(valid.error());
  return encode_valid_event(event, occurred_at_unix_ms);
}

std::expected<Sha256Digest, AuditFailureCode> compute_audit_record_hash(
    std::uint64_t sequence, std::int64_t occurred_at_unix_ms,
    const Sha256Digest& previous_record_hash, const AuditEvent& event) {
  auto encoded = encode_audit_event(event, occurred_at_unix_ms);
  if (!encoded) return std::unexpected(encoded.error());
  std::string sequence_text;
  append_unsigned(sequence_text, sequence);
  Sha256 hasher;
  hasher.update("central-audit-v1\n");
  hasher.update(sequence_text);
  hasher.update("\n");
  hasher.update(hex(previous_record_hash.bytes()));
  hasher.update("\n");
  hasher.update(*encoded);
  return hasher.finish();
}

std::expected<std::string, AuditFailureCode> encode_audit_record(
    const AuditRecord& record) {
  auto encoded_event =
      encode_audit_event(record.event, record.occurred_at_unix_ms);
  if (!encoded_event) return std::unexpected(encoded_event.error());
  auto expected_hash = compute_audit_record_hash(
      record.audit_sequence, record.occurred_at_unix_ms,
      record.previous_record_hash, record.event);
  if (!expected_hash || *expected_hash != record.record_hash) {
    return std::unexpected(AuditFailureCode::invalid_field);
  }
  std::string output;
  output.reserve(encoded_event->size() + 256);
  output.append("{\"audit_sequence\":");
  append_unsigned(output, record.audit_sequence);
  output.append(",\"previous_record_hash\":");
  append_json_string(output, hex(record.previous_record_hash.bytes()));
  output.append(",\"event\":");
  output.append(*encoded_event);
  output.append(",\"record_hash\":");
  append_json_string(output, hex(record.record_hash.bytes()));
  output.push_back('}');
  return output;
}

bool verify_audit_chain(std::span<const AuditRecord> records,
                        const AuditChainHead& expected_terminal,
                        const AuditChainHead& preceding) {
  AuditChainHead head = preceding;
  for (const auto& record : records) {
    if (head.sequence == std::numeric_limits<std::uint64_t>::max() ||
        record.audit_sequence != head.sequence + 1 ||
        record.previous_record_hash != head.record_hash) {
      return false;
    }
    auto expected = compute_audit_record_hash(
        record.audit_sequence, record.occurred_at_unix_ms,
        record.previous_record_hash, record.event);
    if (!expected || *expected != record.record_hash) return false;
    head = AuditChainHead{record.audit_sequence, record.record_hash};
  }
  return head == expected_terminal;
}

AuditAppender::AuditAppender(DurableAuditSink& sink,
                             AuditChainHead initial) noexcept
    : sink_(sink), head_(std::move(initial)) {}

std::expected<AuditDurableReceipt, AuditFailure> AuditAppender::append(
    const AuditEvent& event, AuditStateMutation& mutation,
    AuditFailureSemantics semantics) {
  if (auto valid = validate_audit_event(event); !valid) {
    return std::unexpected(AuditFailure{valid.error(), semantics});
  }
  std::scoped_lock lock(mutex_);
  if (head_.sequence == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(
        AuditFailure{AuditFailureCode::invalid_field, semantics});
  }
  auto receipt = sink_.transact(event, mutation);
  if (!receipt) {
    const AuditFailureCode code =
        receipt.error() == AuditSinkError::unavailable
            ? AuditFailureCode::sink_unavailable
            : AuditFailureCode::sink_rejected;
    return std::unexpected(AuditFailure{code, semantics});
  }
  auto expected_hash = compute_audit_record_hash(
      receipt->audit_sequence, receipt->occurred_at_unix_ms,
      receipt->previous_record_hash, event);
  if (receipt->audit_sequence != head_.sequence + 1 ||
      receipt->previous_record_hash != head_.record_hash || !expected_hash ||
      *expected_hash != receipt->record_hash) {
    return std::unexpected(
        AuditFailure{AuditFailureCode::receipt_mismatch, semantics});
  }
  head_ = AuditChainHead{receipt->audit_sequence, receipt->record_hash};
  return *receipt;
}

AuditChainHead AuditAppender::chain_head() const noexcept {
  std::scoped_lock lock(mutex_);
  return head_;
}

}  // namespace hyperliquid::runtime
