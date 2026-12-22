#ifndef ORVYQUANT_DOMAIN_CURRENCY_CONVERSION_HPP
#define ORVYQUANT_DOMAIN_CURRENCY_CONVERSION_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/valuation.hpp"
#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace orvyquant {

    /// Direction of a selected quote-per-base FX rate for a requested conversion.
    enum class CurrencyRateOrientation : std::uint8_t { Direct, Inverse };

    /// A normalized FX rate with explicit pair, source, scale, and replay timing.
    struct CurrencyRateMark {
        MarketTimestamp observed_at;         ///< Source time used for freshness.
        MarketTimestamp available_at;        ///< Earliest time replay can expose the rate.
        Price rate;                          ///< Quote-currency units per one base-currency unit.
        InstrumentId source_instrument_id;   ///< Selected FX instrument supplying this rate.
        CurrencyId base_currency;            ///< Currency multiplied by this quote-per-base rate.
        CurrencyId quote_currency;           ///< Currency in which the rate is expressed.
        PriceScale rate_scale;               ///< Decimal scale of the rate.
    };

    static_assert(sizeof(CurrencyRateMark) <= 40);
    static_assert(std::is_trivially_copyable_v<CurrencyRateMark>);

    /// One explicitly selected rate source for a currency conversion route.
    struct CurrencyConversionRoute {
        CurrencyId input_currency{};             ///< Currency of the amount to convert.
        CurrencyId base_currency{};              ///< Configured base side of the selected FX pair.
        CurrencyId quote_currency{};              ///< Configured quote side of the selected FX pair.
        CurrencyRateOrientation orientation{};    ///< Direct base-to-quote or inverse quote-to-base use.
        InstrumentId source_instrument_id{};      ///< Explicitly selected source instrument.
        std::optional<CurrencyRateMark> rate;    ///< Missing means the configured source has no eligible rate.
        MarkFreshness freshness;                 ///< Age and availability rule for this source.
    };

    /// Errors reported when converting one monetary contribution.
    enum class CurrencyConversionError : std::uint8_t {
        MissingRate,          ///< No rate is available from the selected source.
        DuplicateRoute,       ///< More than one route is configured for the input currency.
        RateSourceMismatch,   ///< The rate did not come from the explicitly selected source.
        RatePairMismatch,     ///< The rate currencies do not match the configured pair.
        InvalidOrientation,   ///< The route contains an invalid orientation enum.
        InvalidRate,          ///< The selected rate is not positive.
        NotYetAvailable,      ///< Replay has not reached the rate's availability time.
        FutureRate,           ///< The rate source timestamp is later than valuation time.
        StaleRate,            ///< The rate exceeds its configured age limit.
        AmountOutOfRange,     ///< The converted amount is outside the signed 64-bit range.
    };

    /// Converts one monetary amount into the policy's reporting currency.
    template <typename Policy>
    concept CurrencyConversionPolicy = requires(const Policy& policy, const Money& amount) {
        { policy.reporting_currency() } -> std::same_as<CurrencyId>;
        { policy.output_scale() } -> std::same_as<PriceScale>;
        { policy.convert(amount) } -> std::same_as<Result<Money, CurrencyConversionError>>;
    };

    namespace currency_conversion_detail {

        struct WideUnsigned {
            std::uint64_t high{};
            std::uint64_t low{};
        };
        struct WideRatio { WideUnsigned numerator; WideUnsigned denominator; };
        struct RateProduct {
            std::int64_t amount;
            std::uint64_t rate;
        };
        [[nodiscard]] constexpr bool wide_less(const WideUnsigned left, const WideUnsigned right) noexcept {
            return left.high < right.high || (left.high == right.high && left.low < right.low);
        }
        [[nodiscard]] constexpr WideUnsigned wide_subtract(const WideUnsigned left, const WideUnsigned right) noexcept {
            const auto borrow = left.low < right.low ? std::uint64_t{1} : std::uint64_t{0};
            return WideUnsigned{.high=left.high - right.high - borrow, .low=left.low - right.low};
        }
        [[nodiscard]] constexpr bool wide_add(WideUnsigned& left, const WideUnsigned right) noexcept {
            const auto low = left.low + right.low;
            const auto carry = low < left.low ? std::uint64_t{1} : std::uint64_t{0};
            if (right.high > std::numeric_limits<std::uint64_t>::max() - left.high ||
                carry > std::numeric_limits<std::uint64_t>::max() - left.high - right.high) {
                return false;
            }
            left.high += right.high + carry;
            left.low = low;
            return true;
        }
        [[nodiscard]] constexpr WideUnsigned wide_shift_left(const WideUnsigned value) noexcept {
            return WideUnsigned{.high=(value.high << std::uint32_t{1}) |
                                        (value.low >> std::uint32_t{63}),
                                .low=value.low << std::uint32_t{1}};
        }
        [[nodiscard]] constexpr bool wide_bit(const WideUnsigned value, const int bit) noexcept {
            const auto shift = static_cast<std::uint32_t>(bit >= 64 ? bit - 64 : bit);
            const auto word = bit >= 64 ? value.high : value.low;
            return ((word >> shift) % std::uint64_t{2}) != 0;
        }
        constexpr void set_wide_bit(WideUnsigned& value, const int bit) noexcept {
            auto& word = bit >= 64 ? value.high : value.low;
            const auto shift = static_cast<std::uint32_t>(bit >= 64 ? bit - 64 : bit);
            word += std::uint64_t{1} << shift;
        }
        [[nodiscard]] constexpr WideUnsigned wide_product(const RateProduct factors) noexcept {
            constexpr auto word_base = std::uint64_t{1} << std::uint32_t{32};
            const auto magnitude = factors.amount < 0
                ? static_cast<std::uint64_t>(-(factors.amount + 1)) + 1
                : static_cast<std::uint64_t>(factors.amount);
            const auto left_low = magnitude % word_base;
            const auto left_high = magnitude / word_base;
            const auto right_low = factors.rate % word_base;
            const auto right_high = factors.rate / word_base;
            const auto low_product = left_low * right_low;
            const auto cross_one = left_low * right_high;
            const auto cross_two = left_high * right_low;
            const auto middle = (low_product / word_base) + (cross_one % word_base) +
                (cross_two % word_base);
            return WideUnsigned{.high=(left_high * right_high) + (cross_one / word_base) +
                                        (cross_two / word_base) + (middle / word_base),
                                .low=((middle % word_base) * word_base) + (low_product % word_base)};
        }
        [[nodiscard]] constexpr std::optional<WideUnsigned> wide_times_ten(const WideUnsigned value) noexcept {
            WideUnsigned result{};
            for (int count = 0; count < 10; ++count) {
                if (!wide_add(result, value)) {
                    return std::nullopt;
                }
            }
            return result;
        }
        struct WideDivision {
            WideUnsigned quotient;
            WideUnsigned remainder;
        };
        [[nodiscard]] constexpr std::optional<WideDivision> wide_divide(const WideRatio &ratio) noexcept {
            if (ratio.denominator.high == 0 && ratio.denominator.low == 0) {
                return std::nullopt;
            }
            WideDivision result{};
            for (int bit = 127; bit >= 0; --bit) {
                const auto carry = result.remainder.high >> std::uint32_t{63};
                result.remainder = wide_shift_left(result.remainder);
                result.remainder.low += wide_bit(ratio.numerator, bit) ? std::uint64_t{1} : 0;
                if (carry != 0 || !wide_less(result.remainder, ratio.denominator)) {
                    result.remainder = wide_subtract(result.remainder, ratio.denominator);
                    set_wide_bit(result.quotient, bit);
                }
            }
            return result;
        }
        [[nodiscard]] constexpr std::optional<std::int64_t> rounded_signed_quotient(
                const WideRatio &ratio, const bool negative) noexcept {
            const auto division = wide_divide(ratio);
            if (!division) {
                return std::nullopt;
            }
            auto quotient = division->quotient;
            const auto complement = wide_subtract(ratio.denominator, division->remainder);
            const auto round_up = wide_less(complement, division->remainder) ||
                (division->remainder.high == complement.high &&
                 division->remainder.low == complement.low && (quotient.low & 1U) != 0);
            if (round_up && !wide_add(quotient, WideUnsigned{.high=0, .low=1})) {
                return std::nullopt;
            }
            constexpr auto positive_limit = static_cast<std::uint64_t>(
                    std::numeric_limits<std::int64_t>::max());
            constexpr auto negative_limit = positive_limit + 1;
            const auto limit = negative ? negative_limit : positive_limit;
            if (quotient.high != 0 || quotient.low > limit) {
                return std::nullopt;
            }
            if (negative && quotient.low == negative_limit) {
                return std::numeric_limits<std::int64_t>::min();
            }
            const auto value = static_cast<std::int64_t>(quotient.low);
            return negative ? -value : value;
        }
        [[nodiscard]] constexpr std::uint64_t unsigned_magnitude(const std::int64_t value) noexcept {
            return value < 0 ? static_cast<std::uint64_t>(-(value + 1)) + 1
                             : static_cast<std::uint64_t>(value);
        }
        [[nodiscard]] constexpr std::optional<std::int64_t> scaled_quotient(
                WideRatio ratio, const int exponent, const bool negative) noexcept {
            auto& scaled = exponent >= 0 ? ratio.numerator : ratio.denominator;
            for (int place = 0; place < (exponent >= 0 ? exponent : -exponent); ++place) {
                const auto next = wide_times_ten(scaled);
                if (!next) {
                    return std::nullopt;
                }
                scaled = *next;
            }
            return rounded_signed_quotient(ratio, negative);
        }
        [[nodiscard]] constexpr std::optional<std::int64_t> convert_direct(
                const std::int64_t amount, const std::uint64_t rate,
                const std::uint8_t input_scale, const std::uint8_t rate_scale,
                const std::uint8_t output_scale) noexcept {
            return scaled_quotient(
                    WideRatio{.numerator=wide_product(RateProduct{.amount=amount, .rate=rate}),
                              .denominator={.high=0, .low=1}},
                    static_cast<int>(output_scale) - input_scale - rate_scale, amount < 0);
        }
        [[nodiscard]] constexpr std::optional<std::int64_t> convert_inverse(
                const std::int64_t amount, const std::uint64_t rate,
                const std::uint8_t input_scale, const std::uint8_t rate_scale,
                const std::uint8_t output_scale) noexcept {
            return scaled_quotient(
                    WideRatio{.numerator={.high=0, .low=unsigned_magnitude(amount)},
                              .denominator={.high=0, .low=rate}},
                    static_cast<int>(rate_scale) + output_scale - input_scale, amount < 0);
        }
        [[nodiscard]] constexpr std::optional<std::int64_t> rescale_amount(
                const std::int64_t amount, const std::uint8_t input_scale,
                const std::uint8_t output_scale) noexcept {
            return scaled_quotient(
                    WideRatio{.numerator={.high=0, .low=unsigned_magnitude(amount)},
                              .denominator={.high=0, .low=1}},
                    static_cast<int>(output_scale) - input_scale, amount < 0);
        }
    } // namespace currency_conversion_detail

    /** @brief Converts using explicit routes and never triangulates.
     * The route span is borrowed and must outlive the converter.
     */
    class ConfiguredCurrencyConverter {
    public:
        /// Creates a converter with caller-owned routes and an explicit output scale.
        constexpr ConfiguredCurrencyConverter(
                const CurrencyId reporting_currency, const PriceScale output_scale,
                const std::span<const CurrencyConversionRoute> routes,
                const MarketTimestamp as_of) noexcept
            : reporting_currency_{reporting_currency}, output_scale_{output_scale},
              routes_{routes}, as_of_{as_of} {}
        /// Returns the configured reporting currency.
        [[nodiscard]] constexpr CurrencyId reporting_currency() const noexcept {
            return reporting_currency_;
        }
        /// Returns the decimal scale used for every converted component.
        [[nodiscard]] constexpr PriceScale output_scale() const noexcept {
            return output_scale_;
        }

        /** @brief Converts one amount without changing inputs or ledger state.
         * @param amount Original amount to value.
         * @return Converted amount at the configured scale or a typed failure.
         */
        [[nodiscard]] constexpr Result<Money, CurrencyConversionError> convert(
                const Money amount) const noexcept {
            using Outcome = Result<Money, CurrencyConversionError>;
            if (amount.currency_id() == reporting_currency_) {
                const auto units = currency_conversion_detail::rescale_amount(
                        amount.scaled_units(), static_cast<std::uint8_t>(amount.decimal_places()),
                        static_cast<std::uint8_t>(output_scale_.decimal_places()));
                if (!units) {
                    return Outcome::failure(CurrencyConversionError::AmountOutOfRange);
                }
                const auto rescaled = Money::from_scaled_units(
                        reporting_currency_, *units, output_scale_.decimal_places());
                return rescaled ? Outcome::success(*rescaled)
                                : Outcome::failure(CurrencyConversionError::AmountOutOfRange);
            }

            const CurrencyConversionRoute* selected = nullptr;
            for (const auto& route : routes_) {
                if (route.input_currency == amount.currency_id()) {
                    if (selected != nullptr) {
                        return Outcome::failure(CurrencyConversionError::DuplicateRoute);
                    }
                    selected = &route;
                }
            }
            if (selected == nullptr || !selected->rate) {
                return Outcome::failure(CurrencyConversionError::MissingRate);
            }
            const auto& rate = *selected->rate;
            if (rate.rate.scaled_units() <= 0) {
                return Outcome::failure(CurrencyConversionError::InvalidRate);
            }
            if (rate.source_instrument_id != selected->source_instrument_id) {
                return Outcome::failure(CurrencyConversionError::RateSourceMismatch);
            }
            if (rate.base_currency != selected->base_currency ||
                rate.quote_currency != selected->quote_currency) {
                return Outcome::failure(CurrencyConversionError::RatePairMismatch);
            }
            const auto timing_error = selected->freshness.error_at(
                    rate.observed_at, rate.available_at, as_of_);
            if (timing_error) {
                switch (*timing_error) {
                case ValuationError::NotYetAvailable:
                    return Outcome::failure(CurrencyConversionError::NotYetAvailable);
                case ValuationError::FutureObservation:
                    return Outcome::failure(CurrencyConversionError::FutureRate);
                case ValuationError::StaleMark:
                    return Outcome::failure(CurrencyConversionError::StaleRate);
                default:
                    return Outcome::failure(CurrencyConversionError::InvalidRate);
                }
            }

            std::optional<std::int64_t> converted;
            if (selected->orientation == CurrencyRateOrientation::Direct) {
                if (selected->input_currency != selected->base_currency ||
                    reporting_currency_ != selected->quote_currency) {
                    return Outcome::failure(CurrencyConversionError::RatePairMismatch);
                }
                converted = currency_conversion_detail::convert_direct(
                        amount.scaled_units(), static_cast<std::uint64_t>(rate.rate.scaled_units()),
                        static_cast<std::uint8_t>(amount.decimal_places()),
                        static_cast<std::uint8_t>(rate.rate_scale.decimal_places()),
                        static_cast<std::uint8_t>(output_scale_.decimal_places()));
            } else if (selected->orientation == CurrencyRateOrientation::Inverse) {
                if (selected->input_currency != selected->quote_currency ||
                    reporting_currency_ != selected->base_currency) {
                    return Outcome::failure(CurrencyConversionError::RatePairMismatch);
                }
                converted = currency_conversion_detail::convert_inverse(
                        amount.scaled_units(), static_cast<std::uint64_t>(rate.rate.scaled_units()),
                        static_cast<std::uint8_t>(amount.decimal_places()),
                        static_cast<std::uint8_t>(rate.rate_scale.decimal_places()),
                        static_cast<std::uint8_t>(output_scale_.decimal_places()));
            } else {
                return Outcome::failure(CurrencyConversionError::InvalidOrientation);
            }
            if (!converted) {
                return Outcome::failure(CurrencyConversionError::AmountOutOfRange);
            }
            const auto result = Money::from_scaled_units(
                    reporting_currency_, *converted, output_scale_.decimal_places());
            return result ? Outcome::success(*result)
                          : Outcome::failure(CurrencyConversionError::AmountOutOfRange);
        }

    private:
        CurrencyId reporting_currency_;
        PriceScale output_scale_;
        std::span<const CurrencyConversionRoute> routes_;
        MarketTimestamp as_of_;
    };

    /// One cash or marked-position contribution and its converted value, when available.
    struct EquityComponent {
        std::optional<InstrumentId> instrument_id; ///< Present for a position contribution.
        Money original;                            ///< Unmodified source-currency amount.
        std::optional<Money> reporting_value;      ///< Empty when conversion failed.
        std::optional<CurrencyConversionError> diagnostic; ///< Conversion failure, if any.
    };

    /// One already-valued position contribution supplied to portfolio aggregation.
    struct PositionEquityContribution {
        InstrumentId instrument_id; ///< Position whose model produced the contribution.
        Money value;                ///< Single-currency marked value from that model.
    };

    /// Complete or incomplete portfolio equity with all component outcomes retained.
    struct PortfolioEquityResult {
        CurrencyId reporting_currency;             ///< Currency selected for aggregate equity.
        std::optional<Money> total;                 ///< Empty unless every component converted and summed.
        std::optional<CurrencyConversionError> aggregate_diagnostic; ///< Sum overflow, if any.
        std::vector<EquityComponent> components;    ///< Converted values and diagnostics in input order.
    };

    /**
     * @brief Aggregates converted cash and position values without mutating inputs.
     * @tparam Converter Policy satisfying `CurrencyConversionPolicy`.
     * @param cash Cash balances in their ledger currencies.
     * @param positions Already-valued position contributions in model currencies.
     * @param converter Explicit conversion policy selected for this reporting snapshot.
     * @return Ordered component results and a total only when all inputs are usable.
     */
    template <CurrencyConversionPolicy Converter>
    [[nodiscard]] PortfolioEquityResult calculate_portfolio_equity(
            const std::span<const Money> cash,
            const std::span<const PositionEquityContribution> positions,
            const Converter& converter) {
        PortfolioEquityResult result{.reporting_currency = converter.reporting_currency(),
                                     .total = {},
                                     .aggregate_diagnostic = {},
                                     .components = {}};
        std::optional<Money> total;
        bool complete = true;
        const auto append = [&result, &total, &complete, &converter](
                                    const Money original, const std::optional<InstrumentId> instrument_id) {
            const auto converted = converter.convert(original);
            if (!converted) {
                result.components.push_back(EquityComponent{.instrument_id = instrument_id,
                                                            .original = original,
                                                            .reporting_value = {},
                                                            .diagnostic = converted.error()});
                complete = false;
                return;
            }
            if (total && !result.aggregate_diagnostic) {
                const auto sum = total->checked_add(converted.value());
                if (!sum) {
                    result.aggregate_diagnostic = CurrencyConversionError::AmountOutOfRange;
                    complete = false;
                } else {
                    total = *sum;
                }
            } else if (!total) {
                total = converted.value();
            }
            result.components.push_back(EquityComponent{.instrument_id = instrument_id,
                                                        .original = original,
                                                        .reporting_value = converted.value(),
                                                        .diagnostic = {}});
        };
        for (const auto amount : cash) {
            append(amount, std::nullopt);
        }
        for (const auto& position : positions) {
            append(position.value, position.instrument_id);
        }
        if (complete && !result.aggregate_diagnostic) {
            if (total) {
                result.total = total;
            } else {
                const auto zero = Money::from_scaled_units(
                        result.reporting_currency, 0, converter.output_scale().decimal_places());
                if (zero) {
                    result.total = *zero;
                } else {
                    result.aggregate_diagnostic = CurrencyConversionError::AmountOutOfRange;
                }
            }
        }
        return result;
    }

} // namespace orvyquant
#endif
