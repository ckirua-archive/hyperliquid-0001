#include "risk_decimal.hpp"

#include <limits>

namespace hyperliquid::risk {
namespace {

constexpr DecimalError out_of_range = DecimalError::decimal_out_of_range;
constexpr DecimalError overflow = DecimalError::arithmetic_overflow;

[[nodiscard]] const DecimalUnits& max_decimal_units() noexcept {
  static const DecimalUnits value =
      (std::numeric_limits<DecimalUnits>::max)();
  return value;
}

[[nodiscard]] const NotionalUnits& max_notional_units() noexcept {
  static const NotionalUnits value =
      (std::numeric_limits<NotionalUnits>::max)();
  return value;
}

[[nodiscard]] const NotionalUnits& decimal_scale_factor() noexcept {
  static const NotionalUnits value{1'000'000'000'000'000'000ULL};
  return value;
}

[[nodiscard]] bool append_decimal_digit(DecimalUnits& coefficient,
                                        unsigned digit) noexcept {
  const DecimalUnits& maximum = max_decimal_units();
  if (coefficient > (maximum - digit) / 10U) {
    return false;
  }
  coefficient *= 10U;
  coefficient += digit;
  return true;
}

[[nodiscard]] std::expected<Decimal18, DecimalError> parse_decimal18(
    std::string_view canonical, bool require_positive) noexcept {
  if (canonical.empty()) {
    return std::unexpected(out_of_range);
  }

  std::size_t decimal_point = std::string_view::npos;
  std::size_t fractional_digits = 0;
  for (std::size_t index = 0; index < canonical.size(); ++index) {
    const char character = canonical[index];
    if (character >= '0' && character <= '9') {
      if (decimal_point != std::string_view::npos) {
        ++fractional_digits;
        if (fractional_digits > Decimal18::scale) {
          return std::unexpected(out_of_range);
        }
      }
      continue;
    }
    if (character == '.' && decimal_point == std::string_view::npos &&
        index != 0) {
      decimal_point = index;
      continue;
    }
    return std::unexpected(out_of_range);
  }

  if (decimal_point != std::string_view::npos && fractional_digits == 0) {
    return std::unexpected(out_of_range);
  }

  DecimalUnits coefficient{0};
  bool significant_digit_seen = false;
  for (const char character : canonical) {
    if (character == '.') {
      continue;
    }
    const unsigned digit = static_cast<unsigned>(character - '0');
    if (!significant_digit_seen && digit == 0U) {
      continue;
    }
    significant_digit_seen = true;
    if (!append_decimal_digit(coefficient, digit)) {
      return std::unexpected(out_of_range);
    }
  }

  for (std::size_t index = fractional_digits; index < Decimal18::scale;
       ++index) {
    if (!append_decimal_digit(coefficient, 0U)) {
      return std::unexpected(out_of_range);
    }
  }

  if (require_positive && coefficient == 0) {
    return std::unexpected(out_of_range);
  }
  return Decimal18{coefficient};
}

}  // namespace

SignedDecimal18 SignedDecimal18::zero() noexcept {
  return SignedDecimal18(DecimalSign::zero, Decimal18{});
}

std::expected<SignedDecimal18, DecimalError>
SignedDecimal18::from_sign_and_magnitude(DecimalSign sign,
                                         Decimal18 magnitude) noexcept {
  switch (sign) {
    case DecimalSign::zero:
      if (magnitude.units == 0) {
        return zero();
      }
      break;
    case DecimalSign::negative:
    case DecimalSign::positive:
      if (magnitude.units != 0) {
        return SignedDecimal18(sign, magnitude);
      }
      break;
  }
  return std::unexpected(out_of_range);
}

std::expected<Decimal18, DecimalError> parse_positive_decimal18(
    std::string_view canonical) noexcept {
  return parse_decimal18(canonical, true);
}

std::expected<Decimal18, DecimalError> parse_nonnegative_decimal18(
    std::string_view canonical) noexcept {
  return parse_decimal18(canonical, false);
}

std::expected<Decimal18, DecimalError> checked_add(Decimal18 left,
                                                   Decimal18 right) noexcept {
  const DecimalUnits& maximum = max_decimal_units();
  if (right.units > maximum - left.units) {
    return std::unexpected(overflow);
  }
  return Decimal18{left.units + right.units};
}

std::expected<Decimal18, DecimalError> checked_subtract(
    Decimal18 left, Decimal18 right) noexcept {
  if (right.units > left.units) {
    return std::unexpected(overflow);
  }
  return Decimal18{left.units - right.units};
}

std::expected<SignedDecimal18, DecimalError> checked_add(
    SignedDecimal18 left, SignedDecimal18 right) noexcept {
  if (left.is_zero()) {
    return right;
  }
  if (right.is_zero()) {
    return left;
  }

  if (left.sign() == right.sign()) {
    const auto sum = checked_add(left.magnitude(), right.magnitude());
    if (!sum) {
      return std::unexpected(sum.error());
    }
    return SignedDecimal18::from_sign_and_magnitude(left.sign(), *sum);
  }

  if (left.magnitude() == right.magnitude()) {
    return SignedDecimal18::zero();
  }
  if (left.magnitude() > right.magnitude()) {
    return SignedDecimal18::from_sign_and_magnitude(
        left.sign(), Decimal18{left.magnitude().units - right.magnitude().units});
  }
  return SignedDecimal18::from_sign_and_magnitude(
      right.sign(), Decimal18{right.magnitude().units - left.magnitude().units});
}

SignedDecimal18 negate(SignedDecimal18 value) noexcept {
  switch (value.sign()) {
    case DecimalSign::negative:
      return *SignedDecimal18::from_sign_and_magnitude(DecimalSign::positive,
                                                       value.magnitude());
    case DecimalSign::positive:
      return *SignedDecimal18::from_sign_and_magnitude(DecimalSign::negative,
                                                       value.magnitude());
    case DecimalSign::zero:
      return SignedDecimal18::zero();
  }
  return SignedDecimal18::zero();
}

std::expected<SignedDecimal18, DecimalError> checked_subtract(
    SignedDecimal18 left, SignedDecimal18 right) noexcept {
  return checked_add(left, negate(right));
}

NotionalUnits multiply(Decimal18 left, Decimal18 right) noexcept {
  return NotionalUnits{left.units} * NotionalUnits{right.units};
}

NotionalUnits as_notional(Decimal18 cap) noexcept {
  return NotionalUnits{cap.units} * decimal_scale_factor();
}

std::expected<NotionalUnits, DecimalError> checked_add_notional(
    NotionalUnits left, NotionalUnits right) noexcept {
  const NotionalUnits& maximum = max_notional_units();
  if (right > maximum - left) {
    return std::unexpected(overflow);
  }
  return left + right;
}

std::expected<NotionalUnits, DecimalError> checked_subtract_notional(
    NotionalUnits left, NotionalUnits right) noexcept {
  if (right > left) {
    return std::unexpected(overflow);
  }
  return left - right;
}

std::expected<NotionalUnits, DecimalError> checked_multiply_notional(
    NotionalUnits left, NotionalUnits right) noexcept {
  const NotionalUnits& maximum = max_notional_units();
  if (left != 0 && right > maximum / left) {
    return std::unexpected(overflow);
  }
  return left * right;
}

bool notional_at_most(Decimal18 left, Decimal18 right,
                      NotionalUnits cap) noexcept {
  return multiply(left, right) <= cap;
}

std::expected<bool, DecimalError> within_basis_points(
    Decimal18 value, Decimal18 reference,
    std::uint32_t maximum_basis_points) noexcept {
  const DecimalUnits difference = value.units >= reference.units
                                      ? value.units - reference.units
                                      : reference.units - value.units;
  const auto scaled_difference = checked_multiply_notional(
      NotionalUnits{difference}, NotionalUnits{10'000U});
  if (!scaled_difference) {
    return std::unexpected(scaled_difference.error());
  }
  const auto allowed_difference = checked_multiply_notional(
      NotionalUnits{reference.units}, NotionalUnits{maximum_basis_points});
  if (!allowed_difference) {
    return std::unexpected(allowed_difference.error());
  }
  return *scaled_difference <= *allowed_difference;
}

}  // namespace hyperliquid::risk
