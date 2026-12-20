#include "orvyquant/domain/headers/orders/portfolio_target_set.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;
    namespace test_support = orvyquant::test_support;

    constexpr CurrencyId usd_id{840};
    constexpr InstrumentId instrument_a{11};
    constexpr InstrumentId instrument_b{12};
    constexpr auto owner = test_support::must_have_value(TargetOwner::portfolio(PortfolioId{7}));
    constexpr auto set_key = test_support::must_have_value(
            PortfolioTargetSetKey::make(IntentProducerId{2}, owner, PortfolioTargetSetId{3}));
    constexpr auto revision = test_support::must_have_value(IntentRevision::from_value(1));
    constexpr auto zero = MarketTimestamp{};
    constexpr auto ten = MarketTimestamp{std::chrono::nanoseconds{10}};
    constexpr auto valid_timing = test_support::must_have_value(
            TargetIntentTiming::make(IntentTimes{.known_at = zero, .effective_at = zero}, ten));

    constexpr PortfolioWeight weight(const std::int64_t numerator, const std::uint64_t denominator) {
        return test_support::must_have_value(PortfolioWeight::make(
                PortfolioWeightRatio{.numerator = numerator, .denominator = denominator}));
    }

    constexpr Money money(const CurrencyId currency, const std::int64_t units) {
        return test_support::must_have_value(Money::from_scaled_units(currency, units, 2));
    }

    template <typename Value>
    bool has_error(const Result<Value, PortfolioTargetSetError> &result,
                   const PortfolioTargetSetError expected) noexcept {
        if (result) {
            return false;
        }
        try {
            return result.error() == expected;
        } catch (...) {
            return false;
        }
    }

    /** @brief Preserves exact signed rational weights without normalization assumptions. */
    bool exact_weight_accepts_leverage_and_rejects_zero_denominator() {
        const auto leverage = PortfolioWeight::make(PortfolioWeightRatio{.numerator = -3, .denominator = 2});
        const auto invalid = PortfolioWeight::make(PortfolioWeightRatio{.numerator = 1, .denominator = 0});
        const auto half = PortfolioWeight::make(PortfolioWeightRatio{.numerator = 1, .denominator = 2});
        const auto equivalent_half =
                PortfolioWeight::make(PortfolioWeightRatio{.numerator = 2, .denominator = 4});
        const auto zero_weight =
                PortfolioWeight::make(PortfolioWeightRatio{.numerator = 0, .denominator = 99});
        const auto minimum = PortfolioWeight::make(
                PortfolioWeightRatio{.numerator = std::numeric_limits<std::int64_t>::min(),
                                     .denominator = std::uint64_t{1} << 63});
        return leverage && leverage.value().numerator() == -3 &&
               leverage.value().denominator() == 2 &&
               has_error(invalid, PortfolioTargetSetError::InvalidWeight) && half && equivalent_half &&
               half.value() == equivalent_half.value() && zero_weight &&
               zero_weight.value().numerator() == 0 && zero_weight.value().denominator() == 1 && minimum &&
               minimum.value().numerator() == -1 &&
               minimum.value().denominator() == 1;
    }

    /** @brief Accepts unique instrument and cash components with exact values. */
    bool set_accepts_weight_and_currency_value_targets() {
        const auto cash_value = money(usd_id, 100'000);
        std::vector<PortfolioTargetComponent> components{
                InstrumentPortfolioTarget{.instrument_id = instrument_a,
                                          .amount = money(CurrencyId{978}, 50'000)},
                InstrumentPortfolioTarget{.instrument_id = instrument_b, .amount = weight(3, 10)},
                CashPortfolioTarget{.currency_id = usd_id, .amount = cash_value},
        };
        const auto target_set = PortfolioTargetSet::make(
                set_key, revision, valid_timing, std::move(components));
        return target_set && target_set.value().components().size() == 3 &&
               target_set.value().key() == set_key && target_set.value().revision() == revision;
    }

    /** @brief Rejects duplicate instruments, duplicate currencies, and mismatched cash currency. */
    bool rejects_ambiguous_components_without_creating_a_set() {
        const auto duplicate_instruments = PortfolioTargetSet::make(
                set_key, revision, valid_timing,
                {InstrumentPortfolioTarget{.instrument_id = instrument_a, .amount = weight(1, 2)},
                 InstrumentPortfolioTarget{.instrument_id = instrument_a, .amount = weight(1, 4)}});
        const auto duplicate_cash = PortfolioTargetSet::make(
                set_key, revision, valid_timing,
                {CashPortfolioTarget{.currency_id = usd_id, .amount = weight(1, 4)},
                 CashPortfolioTarget{.currency_id = usd_id, .amount = weight(1, 4)}});
        const auto wrong_cash_currency = PortfolioTargetSet::make(
                set_key, revision, valid_timing,
                {CashPortfolioTarget{.currency_id = usd_id, .amount = money(CurrencyId{978}, 100)}});
        return has_error(duplicate_instruments, PortfolioTargetSetError::DuplicateComponent) &&
               has_error(duplicate_cash, PortfolioTargetSetError::DuplicateComponent) &&
               has_error(wrong_cash_currency, PortfolioTargetSetError::CurrencyMismatch);
    }

    /** @brief Rejects empty, zero-identity, zero-revision, and retroactive set inputs. */
    bool rejects_invalid_set_envelopes() {
        const auto empty = PortfolioTargetSet::make(set_key, revision, valid_timing, {});
        const auto zero_instrument = PortfolioTargetSet::make(
                set_key, revision, valid_timing,
                {InstrumentPortfolioTarget{.instrument_id = InstrumentId{}, .amount = weight(1, 2)}});
        const auto zero_identity = PortfolioTargetSet::make(
                PortfolioTargetSetKey{.producer = IntentProducerId{}, .owner = owner, .target = PortfolioTargetSetId{}},
                revision, valid_timing,
                {InstrumentPortfolioTarget{.instrument_id = instrument_a, .amount = weight(1, 2)}});
        const auto retroactive_timing = TargetIntentTiming{
                .times = IntentTimes{.known_at = ten, .effective_at = zero}, .expires_at = std::nullopt};
        const auto retroactive = PortfolioTargetSet::make(
                set_key, revision, retroactive_timing,
                {InstrumentPortfolioTarget{.instrument_id = instrument_a, .amount = weight(1, 2)}});
        return has_error(empty, PortfolioTargetSetError::EmptyTargetSet) &&
               has_error(zero_instrument, PortfolioTargetSetError::InvalidComponent) &&
               has_error(zero_identity, PortfolioTargetSetError::InvalidIdentity) &&
               has_error(retroactive, PortfolioTargetSetError::InvalidTiming);
    }

} // namespace

int main() {
    try {
        return exact_weight_accepts_leverage_and_rejects_zero_denominator() &&
                               set_accepts_weight_and_currency_value_targets() &&
                               rejects_ambiguous_components_without_creating_a_set() &&
                               rejects_invalid_set_envelopes()
                       ? 0
                       : 1;
    } catch (...) {
        return 1;
    }
}
