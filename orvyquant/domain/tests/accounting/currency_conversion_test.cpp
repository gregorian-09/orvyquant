#include "orvyquant/concepts/headers/concepts.hpp"

#include <array>
#include <chrono>
#include <cassert>
#include <cstdio>
#include <optional>
#include <span>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;
    template <typename Value>
    constexpr Value require_value(const std::optional<Value> value) {
        assert(value);
        return *value;
    }
    constexpr auto usd = CurrencyId{1};
    constexpr auto eur = CurrencyId{2};
    constexpr auto fx_instrument = InstrumentId{91};
    constexpr auto two_places = require_value(PriceScale::from_decimal_places(2));
    constexpr auto t0 = MarketTimestamp{};
    CurrencyRateMark eur_usd_rate(const std::int64_t rate_units,
                                  const MarketTimestamp observed_at = t0,
                                  const MarketTimestamp available_at = t0,
                                  const PriceScale rate_scale = two_places) {
        return CurrencyRateMark{.observed_at = observed_at, .available_at = available_at,
                                .rate = require_value(Price::from_scaled_units(rate_units)),
                                .source_instrument_id = fx_instrument, .base_currency = eur,
                                .quote_currency = usd, .rate_scale = rate_scale};
    }
    CurrencyConversionRoute route(const CurrencyId input, const CurrencyRateOrientation orientation,
                                  const std::optional<CurrencyRateMark> rate,
                                  const MarkFreshness freshness,
                                  const InstrumentId source = fx_instrument) {
        return CurrencyConversionRoute{.input_currency = input, .base_currency = eur,
                                       .quote_currency = usd, .orientation = orientation,
                                       .source_instrument_id = source, .rate = rate,
                                       .freshness = freshness};
    }
    bool converts_direct_and_inverse_rates_at_explicit_scales() {
        const auto freshness = require_value(MarkFreshness::from_maximum_age(std::nullopt));
        const auto direct_route = route(eur, CurrencyRateOrientation::Direct, eur_usd_rate(110), freshness);
        const ConfiguredCurrencyConverter direct{usd, two_places, std::span{&direct_route, 1}, t0};
        const auto euro_value = require_value(Money::from_scaled_units(eur, 640'000, 2));
        const auto converted = direct.convert(euro_value);
        const auto inverse_route = route(usd, CurrencyRateOrientation::Inverse, eur_usd_rate(110), freshness);
        const ConfiguredCurrencyConverter inverse{eur, two_places, std::span{&inverse_route, 1}, t0};
        const auto dollar_value = require_value(Money::from_scaled_units(usd, 704'000, 2));
        const auto converted_back = inverse.convert(dollar_value);
        constexpr auto fine_scale = require_value(PriceScale::from_decimal_places(18));
        constexpr auto unit_at_fine_scale = 1'000'000'000'000'000'000LL;
        const auto fine_rate = eur_usd_rate(unit_at_fine_scale, t0, t0, fine_scale);
        const auto fine_route = route(eur, CurrencyRateOrientation::Direct, fine_rate, freshness);
        const auto exact_scale = ConfiguredCurrencyConverter{
                usd, require_value(PriceScale::from_decimal_places(0)), std::span{&fine_route, 1}, t0}.convert(
                require_value(Money::from_scaled_units(eur, unit_at_fine_scale, 18)));
        return converted && converted.value().currency_id() == usd && converted.value().scaled_units() == 704'000 &&
            converted.value().decimal_places() == 2 && converted_back && converted_back.value().currency_id() == eur &&
            converted_back.value().scaled_units() == 640'000 && euro_value.scaled_units() == 640'000 &&
            dollar_value.scaled_units() == 704'000 && exact_scale && exact_scale.value().scaled_units() == 1;
    }
    bool converts_identity_and_rounds_scale_changes_to_even() {
        const ConfiguredCurrencyConverter converter{
                usd, require_value(PriceScale::from_decimal_places(3)), {}, t0};
        const auto whole_minor_unit = require_value(Money::from_scaled_units(usd, 123, 2));
        const auto converted = converter.convert(whole_minor_unit);
        const ConfiguredCurrencyConverter downscale{
                usd, require_value(PriceScale::from_decimal_places(0)), {}, t0};
        const auto half_even_down = downscale.convert(require_value(Money::from_scaled_units(usd, 250, 2)));
        return converted && converted.value().scaled_units() == 1'230 && converted.value().decimal_places() == 3 &&
            half_even_down && half_even_down.value().scaled_units() == 2;
    }
    bool rejects_missing_stale_and_wrong_source_rates() {
        const auto freshness = require_value(MarkFreshness::from_maximum_age(5ns));
        const auto no_rate = route(eur, CurrencyRateOrientation::Direct, {}, freshness);
        const ConfiguredCurrencyConverter missing{usd, two_places, std::span{&no_rate, 1}, t0};
        const auto amount = require_value(Money::from_scaled_units(eur, 100, 2));
        const auto missing_result = missing.convert(amount);
        const auto stale_route = route(eur, CurrencyRateOrientation::Direct,
                                       eur_usd_rate(110, t0, t0), freshness);
        const ConfiguredCurrencyConverter stale{usd, two_places, std::span{&stale_route, 1}, t0 + 6ns};
        const auto stale_result = stale.convert(amount);
        const auto wrong_source_route = route(eur, CurrencyRateOrientation::Direct,
                                              eur_usd_rate(110), freshness, InstrumentId{92});
        const ConfiguredCurrencyConverter wrong_source{usd, two_places, std::span{&wrong_source_route, 1}, t0};
        const auto wrong_source_result = wrong_source.convert(amount);
        return !missing_result && !stale_result && !wrong_source_result;
    }
    bool aggregates_complete_equity_and_preserves_incomplete_components() {
        const auto freshness = require_value(MarkFreshness::from_maximum_age(std::nullopt));
        const auto fx_route = route(eur, CurrencyRateOrientation::Direct, eur_usd_rate(110), freshness);
        const ConfiguredCurrencyConverter converter{usd, two_places, std::span{&fx_route, 1}, t0};
        const std::array cash{require_value(Money::from_scaled_units(usd, 300'000, 2))};
        const std::array positions{
            PositionEquityContribution{.instrument_id = InstrumentId{10},
                                       .value = require_value(Money::from_scaled_units(eur, 640'000, 2))},
            PositionEquityContribution{.instrument_id = InstrumentId{11},
                                       .value = require_value(Money::from_scaled_units(usd, 120'000, 2))},
        };
        const auto equity = calculate_portfolio_equity(std::span<const Money>{cash},
                std::span<const PositionEquityContribution>{positions}, converter);
        const std::array incomplete_cash{
            require_value(Money::from_scaled_units(usd, 100, 2)),
            require_value(Money::from_scaled_units(eur, 100, 2)),
        };
        const ConfiguredCurrencyConverter incomplete_converter{usd, two_places, {}, t0};
        const auto incomplete = calculate_portfolio_equity(std::span<const Money>{incomplete_cash},
                std::span<const PositionEquityContribution>{}, incomplete_converter);
        return equity.total && equity.total->scaled_units() == 1'124'000 && equity.components.size() == 3 &&
            !equity.aggregate_diagnostic && !incomplete.total && incomplete.components.size() == 2 &&
            incomplete.components.front().reporting_value.has_value() && incomplete.components.back().diagnostic.has_value();
    }
    static_assert(orvyquant::CurrencyConversionPolicy<ConfiguredCurrencyConverter>);
} // namespace
int main() {
    if (!converts_direct_and_inverse_rates_at_explicit_scales() || !converts_identity_and_rounds_scale_changes_to_even() ||
        !rejects_missing_stale_and_wrong_source_rates() ||
        !aggregates_complete_equity_and_preserves_incomplete_components()) {
        std::fputs("Currency conversion or portfolio equity violated its contract\n", stderr);
        return 1;
    }
}
