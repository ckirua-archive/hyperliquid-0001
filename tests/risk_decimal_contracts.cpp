#include "risk_decimal.hpp"

#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <string_view>

namespace {

using hyperliquid::risk::as_notional;
using hyperliquid::risk::checked_add;
using hyperliquid::risk::checked_add_notional;
using hyperliquid::risk::checked_multiply_notional;
using hyperliquid::risk::checked_subtract;
using hyperliquid::risk::checked_subtract_notional;
using hyperliquid::risk::decimal_error_code;
using hyperliquid::risk::Decimal18;
using hyperliquid::risk::DecimalError;
using hyperliquid::risk::DecimalSign;
using hyperliquid::risk::DecimalUnits;
using hyperliquid::risk::multiply;
using hyperliquid::risk::NotionalUnits;
using hyperliquid::risk::notional_at_most;
using hyperliquid::risk::parse_nonnegative_decimal18;
using hyperliquid::risk::parse_positive_decimal18;
using hyperliquid::risk::SignedDecimal18;
using hyperliquid::risk::within_basis_points;

constexpr std::string_view out_of_range_code = "risk_decimal_out_of_range";
constexpr std::string_view overflow_code = "risk_arithmetic_overflow";

void expect_out_of_range(std::string_view text, bool positive) {
  const auto parsed = positive ? parse_positive_decimal18(text)
                               : parse_nonnegative_decimal18(text);
  assert(!parsed.has_value());
  assert(parsed.error() == DecimalError::decimal_out_of_range);
  assert(decimal_error_code(parsed.error()) == out_of_range_code);
}

Decimal18 positive(std::string_view text) {
  const auto parsed = parse_positive_decimal18(text);
  assert(parsed.has_value());
  return *parsed;
}

void test_canonical_parsing_and_scale() {
  const auto zero = parse_nonnegative_decimal18("0");
  assert(zero.has_value());
  assert(zero->units == 0);

  const auto integer = parse_positive_decimal18("12");
  assert(integer.has_value());
  assert(integer->units == DecimalUnits{12} * DecimalUnits{1'000'000'000'000'000'000ULL});

  const auto fraction = parse_positive_decimal18("00012.3400");
  assert(fraction.has_value());
  assert(fraction->units ==
         DecimalUnits{12'340'000'000'000'000'000ULL});

  const auto smallest = parse_positive_decimal18("0.000000000000000001");
  assert(smallest.has_value());
  assert(smallest->units == 1);

  const auto equivalent = parse_positive_decimal18("1.0");
  const auto canonical_integer = parse_positive_decimal18("1");
  assert(equivalent.has_value());
  assert(canonical_integer.has_value());
  assert(*equivalent == *canonical_integer);
}

void test_largest_coefficient_and_parse_overflow() {
  const auto largest = parse_positive_decimal18(
      "340282366920938463463.374607431768211455");
  assert(largest.has_value());
  assert(largest->units == (std::numeric_limits<DecimalUnits>::max)());

  expect_out_of_range("340282366920938463463.374607431768211456", true);
  expect_out_of_range("340282366920938463464", true);

  // Leading zeroes do not consume coefficient width.
  const auto padded_largest = parse_positive_decimal18(
      "000000340282366920938463463.374607431768211455");
  assert(padded_largest.has_value());
  assert(*padded_largest == *largest);
}

void test_invalid_decimal_spellings() {
  constexpr std::array<std::string_view, 22> invalid{
      "",
      ".",
      ".1",
      "1.",
      "1.2.3",
      "+1",
      "-1",
      "-0",
      "-0.000000000000000000",
      "1e1",
      "1E1",
      " 1",
      "1 ",
      "1\t",
      "1\n",
      "1,0",
      "NaN",
      "nan",
      "Infinity",
      "inf",
      "0x1",
      "1_000",
  };
  for (const std::string_view text : invalid) {
    expect_out_of_range(text, false);
  }

  // Excess precision is rejected even when the discarded digits are zero.
  expect_out_of_range("1.0000000000000000000", true);
  expect_out_of_range("0.0000000000000000001", true);
  expect_out_of_range("0", true);
  expect_out_of_range("0.000000000000000000", true);
}

void test_checked_unsigned_decimal_arithmetic() {
  const Decimal18 maximum{(std::numeric_limits<DecimalUnits>::max)()};
  const Decimal18 one_unit{DecimalUnits{1}};

  const auto exact_maximum = checked_add(
      Decimal18{maximum.units - 1U}, one_unit);
  assert(exact_maximum.has_value());
  assert(*exact_maximum == maximum);

  const auto addition_overflow = checked_add(maximum, one_unit);
  assert(!addition_overflow.has_value());
  assert(addition_overflow.error() == DecimalError::arithmetic_overflow);
  assert(decimal_error_code(addition_overflow.error()) == overflow_code);

  const auto exact_zero = checked_subtract(one_unit, one_unit);
  assert(exact_zero.has_value());
  assert(exact_zero->units == 0);

  const auto subtraction_underflow =
      checked_subtract(Decimal18{}, one_unit);
  assert(!subtraction_underflow.has_value());
  assert(subtraction_underflow.error() == DecimalError::arithmetic_overflow);
}

SignedDecimal18 signed_value(DecimalSign sign, Decimal18 magnitude) {
  const auto value = SignedDecimal18::from_sign_and_magnitude(sign, magnitude);
  assert(value.has_value());
  return *value;
}

void test_signed_decimal_invariants_and_arithmetic() {
  const Decimal18 one = positive("1");
  const Decimal18 two = positive("2");
  const Decimal18 maximum{(std::numeric_limits<DecimalUnits>::max)()};

  assert(SignedDecimal18::zero().is_zero());
  assert(SignedDecimal18::zero().magnitude().units == 0);

  const auto negative_zero = SignedDecimal18::from_sign_and_magnitude(
      DecimalSign::negative, Decimal18{});
  const auto positive_zero = SignedDecimal18::from_sign_and_magnitude(
      DecimalSign::positive, Decimal18{});
  const auto signed_nonzero_zero = SignedDecimal18::from_sign_and_magnitude(
      DecimalSign::zero, one);
  assert(!negative_zero.has_value());
  assert(!positive_zero.has_value());
  assert(!signed_nonzero_zero.has_value());
  assert(negative_zero.error() == DecimalError::decimal_out_of_range);

  const SignedDecimal18 plus_two = signed_value(DecimalSign::positive, two);
  const SignedDecimal18 minus_one = signed_value(DecimalSign::negative, one);
  const auto plus_one = checked_add(plus_two, minus_one);
  assert(plus_one.has_value());
  assert(plus_one->sign() == DecimalSign::positive);
  assert(plus_one->magnitude() == one);

  const auto minus_one_result = checked_subtract(minus_one,
                                                 SignedDecimal18::zero());
  assert(minus_one_result.has_value());
  assert(*minus_one_result == minus_one);

  const auto exact_zero = checked_add(
      signed_value(DecimalSign::positive, one), minus_one);
  assert(exact_zero.has_value());
  assert(exact_zero->is_zero());

  const auto positive_overflow = checked_add(
      signed_value(DecimalSign::positive, maximum),
      signed_value(DecimalSign::positive, Decimal18{DecimalUnits{1}}));
  const auto negative_overflow = checked_add(
      signed_value(DecimalSign::negative, maximum),
      signed_value(DecimalSign::negative, Decimal18{DecimalUnits{1}}));
  assert(!positive_overflow.has_value());
  assert(!negative_overflow.has_value());
  assert(positive_overflow.error() == DecimalError::arithmetic_overflow);
  assert(negative_overflow.error() == DecimalError::arithmetic_overflow);
}

void test_exact_products_and_notional_boundaries() {
  const Decimal18 maximum{(std::numeric_limits<DecimalUnits>::max)()};
  const NotionalUnits maximum_notional =
      (std::numeric_limits<NotionalUnits>::max)();
  const NotionalUnits expected_maximum_product =
      maximum_notional - (NotionalUnits{1} << 129U) + 2U;
  assert(multiply(maximum, maximum) == expected_maximum_product);

  const Decimal18 one = positive("1");
  assert(multiply(one, one) == as_notional(one));

  // A one-unit coefficient times one unit of value is one scale-36 unit.
  const Decimal18 one_coefficient{DecimalUnits{1}};
  const NotionalUnits cap = as_notional(one_coefficient);
  assert(notional_at_most(one_coefficient, one, cap));
  assert(!notional_at_most(
      one_coefficient, Decimal18{one.units + 1U}, cap));
}

void test_checked_notional_arithmetic() {
  const NotionalUnits maximum =
      (std::numeric_limits<NotionalUnits>::max)();

  const auto exact_maximum = checked_add_notional(maximum - 1U, 1U);
  assert(exact_maximum.has_value());
  assert(*exact_maximum == maximum);

  const auto addition_overflow = checked_add_notional(maximum, 1U);
  assert(!addition_overflow.has_value());
  assert(addition_overflow.error() == DecimalError::arithmetic_overflow);

  const auto exact_zero = checked_subtract_notional(1U, 1U);
  assert(exact_zero.has_value());
  assert(*exact_zero == 0);

  const auto subtraction_underflow = checked_subtract_notional(0U, 1U);
  assert(!subtraction_underflow.has_value());
  assert(subtraction_underflow.error() == DecimalError::arithmetic_overflow);

  const auto exact_product = checked_multiply_notional(maximum, 1U);
  assert(exact_product.has_value());
  assert(*exact_product == maximum);

  const auto multiplication_overflow =
      checked_multiply_notional(maximum, 2U);
  assert(!multiplication_overflow.has_value());
  assert(multiplication_overflow.error() == DecimalError::arithmetic_overflow);
}

void test_basis_point_equality_and_one_unit_boundaries() {
  const Decimal18 reference = positive("100");
  const Decimal18 upper_boundary = positive("101");
  const Decimal18 lower_boundary = positive("99");

  const auto upper_equal = within_basis_points(upper_boundary, reference, 100U);
  const auto lower_equal = within_basis_points(lower_boundary, reference, 100U);
  assert(upper_equal.has_value() && *upper_equal);
  assert(lower_equal.has_value() && *lower_equal);

  const auto upper_outside = within_basis_points(
      Decimal18{upper_boundary.units + 1U}, reference, 100U);
  const auto lower_outside = within_basis_points(
      Decimal18{lower_boundary.units - 1U}, reference, 100U);
  assert(upper_outside.has_value() && !*upper_outside);
  assert(lower_outside.has_value() && !*lower_outside);

  const auto no_deviation = within_basis_points(reference, reference, 0U);
  const auto one_unit_deviation = within_basis_points(
      Decimal18{reference.units + 1U}, reference, 0U);
  assert(no_deviation.has_value() && *no_deviation);
  assert(one_unit_deviation.has_value() && !*one_unit_deviation);
}

}  // namespace

int main() {
  test_canonical_parsing_and_scale();
  test_largest_coefficient_and_parse_overflow();
  test_invalid_decimal_spellings();
  test_checked_unsigned_decimal_arithmetic();
  test_signed_decimal_invariants_and_arithmetic();
  test_exact_products_and_notional_boundaries();
  test_checked_notional_arithmetic();
  test_basis_point_equality_and_one_unit_boundaries();
}
