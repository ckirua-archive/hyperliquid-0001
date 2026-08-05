#pragma once

#include <boost/multiprecision/cpp_int.hpp>

#include <cstdint>
#include <expected>
#include <string_view>

namespace hyperliquid::risk {

using DecimalUnits = boost::multiprecision::uint128_t;
using NotionalUnits = boost::multiprecision::uint256_t;

enum class DecimalError : std::uint8_t {
  decimal_out_of_range,
  arithmetic_overflow,
};

[[nodiscard]] constexpr std::string_view decimal_error_code(
    DecimalError error) noexcept {
  switch (error) {
    case DecimalError::decimal_out_of_range:
      return "risk_decimal_out_of_range";
    case DecimalError::arithmetic_overflow:
      return "risk_arithmetic_overflow";
  }
  return "risk_arithmetic_overflow";
}

struct Decimal18 {
  DecimalUnits units{};
  static constexpr std::uint8_t scale = 18;

  friend bool operator==(const Decimal18&, const Decimal18&) = default;
  friend bool operator<(const Decimal18& left, const Decimal18& right) noexcept {
    return left.units < right.units;
  }
  friend bool operator<=(const Decimal18& left,
                         const Decimal18& right) noexcept {
    return left.units <= right.units;
  }
  friend bool operator>(const Decimal18& left, const Decimal18& right) noexcept {
    return left.units > right.units;
  }
  friend bool operator>=(const Decimal18& left,
                          const Decimal18& right) noexcept {
    return left.units >= right.units;
  }
};

enum class DecimalSign : std::uint8_t {
  negative,
  zero,
  positive,
};

class SignedDecimal18 {
 public:
  [[nodiscard]] static SignedDecimal18 zero() noexcept;
  [[nodiscard]] static std::expected<SignedDecimal18, DecimalError>
  from_sign_and_magnitude(DecimalSign sign, Decimal18 magnitude) noexcept;

  [[nodiscard]] DecimalSign sign() const noexcept { return sign_; }
  [[nodiscard]] Decimal18 magnitude() const noexcept { return magnitude_; }
  [[nodiscard]] bool is_zero() const noexcept {
    return sign_ == DecimalSign::zero;
  }

  friend bool operator==(const SignedDecimal18&, const SignedDecimal18&) =
      default;

 private:
  SignedDecimal18(DecimalSign sign, Decimal18 magnitude) noexcept
      : sign_(sign), magnitude_(magnitude) {}

  DecimalSign sign_;
  Decimal18 magnitude_;
};

[[nodiscard]] std::expected<Decimal18, DecimalError>
parse_positive_decimal18(std::string_view canonical) noexcept;

[[nodiscard]] std::expected<Decimal18, DecimalError>
parse_nonnegative_decimal18(std::string_view canonical) noexcept;

[[nodiscard]] std::expected<Decimal18, DecimalError> checked_add(
    Decimal18 left, Decimal18 right) noexcept;

[[nodiscard]] std::expected<Decimal18, DecimalError> checked_subtract(
    Decimal18 left, Decimal18 right) noexcept;

[[nodiscard]] std::expected<SignedDecimal18, DecimalError> checked_add(
    SignedDecimal18 left, SignedDecimal18 right) noexcept;

[[nodiscard]] std::expected<SignedDecimal18, DecimalError> checked_subtract(
    SignedDecimal18 left, SignedDecimal18 right) noexcept;

[[nodiscard]] SignedDecimal18 negate(SignedDecimal18 value) noexcept;

[[nodiscard]] inline Decimal18 absolute(SignedDecimal18 value) noexcept {
  return value.magnitude();
}

// A Decimal18 product has scale 36. Two 128-bit coefficients always fit in
// the 256-bit result, so this operation is exact and cannot overflow.
[[nodiscard]] NotionalUnits multiply(Decimal18 left,
                                     Decimal18 right) noexcept;

// Converts a scale-18 cap to scale 36 for direct comparison with multiply().
// The 10^18 scale factor and every DecimalUnits value fit exactly in 256 bits.
[[nodiscard]] NotionalUnits as_notional(Decimal18 cap) noexcept;

[[nodiscard]] std::expected<NotionalUnits, DecimalError>
checked_add_notional(NotionalUnits left, NotionalUnits right) noexcept;

[[nodiscard]] std::expected<NotionalUnits, DecimalError>
checked_subtract_notional(NotionalUnits left, NotionalUnits right) noexcept;

[[nodiscard]] std::expected<NotionalUnits, DecimalError>
checked_multiply_notional(NotionalUnits left, NotionalUnits right) noexcept;

// Inclusive comparisons: exact equality is permitted.
[[nodiscard]] bool notional_at_most(Decimal18 left, Decimal18 right,
                                    NotionalUnits cap) noexcept;

[[nodiscard]] std::expected<bool, DecimalError> within_basis_points(
    Decimal18 value, Decimal18 reference,
    std::uint32_t maximum_basis_points) noexcept;

}  // namespace hyperliquid::risk
