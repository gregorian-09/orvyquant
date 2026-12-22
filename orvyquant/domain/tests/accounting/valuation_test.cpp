#include "orvyquant/concepts/headers/concepts.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <type_traits>

namespace {

    using namespace std::chrono_literals;
    using orvyquant::BarEvent;
    using orvyquant::BarInterval;
    using orvyquant::CashAssetValuationModel;
    using orvyquant::CurrencyId;
    using orvyquant::DefaultMarkPolicy;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::MarkFreshness;
    using orvyquant::Money;
    using orvyquant::OhlcBar;
    using orvyquant::Position;
    using orvyquant::PositionSide;
    using orvyquant::Price;
    using orvyquant::PriceScale;
    using orvyquant::QuoteEvent;
    using orvyquant::QuoteSide;
    using orvyquant::ReplayEvent;
    using orvyquant::ReplayPayload;
    using orvyquant::StockTerms;
    using orvyquant::TopOfBook;
    using orvyquant::Trade;
    using orvyquant::TradePrintEvent;
    using orvyquant::ValuationError;
    using orvyquant::ValuationMarkSource;

    constexpr auto instrument = InstrumentId{12};
    constexpr auto currency = CurrencyId{4};
    constexpr auto scale = PriceScale::from_decimal_places(2).value();
    constexpr auto t0 = MarketTimestamp{};

    constexpr ReplayEvent quote_event(const std::int64_t bid, const std::int64_t ask,
                                      const MarketTimestamp source_time = t0,
                                      const MarketTimestamp available_at = t0) {
        const TopOfBook book{
            .bid = QuoteSide{.price = Price::from_scaled_units(bid).value(), .displayed_size = {}},
            .ask = QuoteSide{.price = Price::from_scaled_units(ask).value(), .displayed_size = {}},
        };
        const ReplayPayload payload = QuoteEvent{.top_of_book = book,
                                                 .timestamp = source_time,
                                                 .instrument_id = instrument};
        return ReplayEvent::from_payload(payload, available_at).value();
    }

    constexpr ReplayEvent bar_event(const MarketTimestamp end, const MarketTimestamp available_at) {
        const auto interval = BarInterval::from_bounds(t0, end).value();
        const OhlcBar bar{.open = Price::from_scaled_units(100).value(),
                          .high = Price::from_scaled_units(120).value(),
                          .low = Price::from_scaled_units(90).value(),
                          .close = Price::from_scaled_units(115).value(),
                          .volume = {}};
        const auto completed = BarEvent::from_observation(instrument, interval, available_at, bar).value();
        const ReplayPayload payload = completed;
        return ReplayEvent::from_payload(payload, available_at).value();
    }

    constexpr ReplayEvent trade_event(const std::int64_t price, const MarketTimestamp source_time,
                                      const MarketTimestamp available_at) {
        const ReplayPayload payload = TradePrintEvent{.trade = Trade{.price = Price::from_scaled_units(price).value(),
                                                                     .size = {}},
                                                      .timestamp = source_time,
                                                      .instrument_id = instrument};
        return ReplayEvent::from_payload(payload, available_at).value();
    }

    static_assert(orvyquant::ValuationMarkPolicy<DefaultMarkPolicy>);
    static_assert(orvyquant::PositionValuationModel<CashAssetValuationModel, StockTerms>);
    static_assert(sizeof(ValuationMarkSource) == sizeof(std::uint8_t));
    static_assert(std::is_trivially_copyable_v<orvyquant::ValuationMark>);

    bool rounds_midpoints_to_even_without_tick_rounding() {
        const auto no_age = MarkFreshness::from_maximum_age(std::nullopt).value();
        const DefaultMarkPolicy policy{ValuationMarkSource::QuoteMidpoint, no_age};
        const auto lower_even = policy.select(quote_event(10'000, 10'001), scale, t0);
        const auto upper_even = policy.select(quote_event(10'001, 10'002), scale, t0);
        return lower_even && lower_even.value().has_value() &&
               lower_even.value()->value.scaled_units() == 10'000 && upper_even &&
               upper_even.value().has_value() && upper_even.value()->value.scaled_units() == 10'002;
    }

    bool selects_only_the_configured_source_and_checks_visibility() {
        const auto age = MarkFreshness::from_maximum_age(5ns).value();
        const DefaultMarkPolicy policy{ValuationMarkSource::CompletedBarClose, age};
        const auto unrelated = policy.select(quote_event(100, 101), scale, t0);
        const auto fresh = policy.select(bar_event(t0 + 3ns, t0 + 4ns), scale, t0 + 4ns);
        const auto age_boundary = policy.select(bar_event(t0 + 3ns, t0 + 8ns), scale, t0 + 8ns);
        const auto unavailable = policy.select(bar_event(t0 + 3ns, t0 + 8ns), scale, t0 + 4ns);
        const auto stale = policy.select(bar_event(t0 + 3ns, t0 + 8ns), scale, t0 + 9ns);
        return unrelated && !unrelated.value().has_value() && fresh && fresh.value().has_value() &&
               fresh.value()->value.scaled_units() == 115 &&
               age_boundary && age_boundary.value().has_value() &&
               !unavailable && !stale;
    }

    bool rejects_invalid_quotes_without_fallback() {
        const auto no_age = MarkFreshness::from_maximum_age(std::nullopt).value();
        const DefaultMarkPolicy policy{ValuationMarkSource::QuoteMidpoint, no_age};
        const auto locked = policy.select(quote_event(100, 100), scale, t0);
        const auto crossed = policy.select(quote_event(101, 100), scale, t0);
        const ReplayPayload incomplete_payload = QuoteEvent{
            .top_of_book = TopOfBook{.bid = QuoteSide{.price = Price::from_scaled_units(100).value(),
                                                       .displayed_size = {}},
                                     .ask = {}},
            .timestamp = t0,
            .instrument_id = instrument};
        const auto incomplete_event = ReplayEvent::from_payload(incomplete_payload, t0).value();
        const auto incomplete = policy.select(incomplete_event, scale, t0);
        const DefaultMarkPolicy invalid_policy{static_cast<ValuationMarkSource>(255), no_age};
        const auto invalid_source = invalid_policy.select(quote_event(100, 101), scale, t0);
        return !locked && !crossed && !incomplete && !invalid_source;
    }

    bool marks_use_the_latest_delivered_trade_print_candidate() {
        const auto no_age = MarkFreshness::from_maximum_age(std::nullopt).value();
        const DefaultMarkPolicy policy{ValuationMarkSource::TradePrint, no_age};
        const auto first = policy.select(trade_event(100, t0, t0), scale, t0);
        const auto later = policy.select(trade_event(103, t0 + 1ns, t0 + 2ns), scale, t0 + 2ns);
        return first && first.value().has_value() && later && later.value().has_value() &&
               first.value()->observed_at < later.value()->observed_at &&
               later.value()->value.scaled_units() == 103 &&
               later.value()->available_at == t0 + 2ns;
    }

    bool values_cash_assets_in_their_pricing_currency() {
        const auto no_age = MarkFreshness::from_maximum_age(std::nullopt).value();
        const DefaultMarkPolicy policy{ValuationMarkSource::TradePrint, no_age};
        const auto mark = policy.select(trade_event(11'500, t0, t0), scale, t0).value().value();
        auto position = Position{instrument};
        const auto quantity = orvyquant::Quantity::from_scaled_units(1'000).value(); // 10.00 shares
        if (!position.apply_adjustment(PositionSide::Long, quantity)) {
            return false;
        }
        const auto terms = StockTerms::from_share_decimal_places(currency, 2).value();
        const auto value = CashAssetValuationModel{}.value(position, terms, scale, mark);
        const auto wrong_scale = CashAssetValuationModel{}.value(
                position, terms, PriceScale::from_decimal_places(3).value(), mark);
        const auto short_value = [&terms, &mark]() {
            Position short_position{instrument};
            if (!short_position.apply_adjustment(PositionSide::Short,
                                                 orvyquant::Quantity::from_scaled_units(1'000).value())) {
                return std::optional<Money>{};
            }
            const auto result = CashAssetValuationModel{}.value(short_position, terms, scale, mark);
            return result ? std::optional<Money>{result.value()} : std::nullopt;
        }();
        return value && value.value().currency_id() == currency &&
               value.value().decimal_places() == 2 && value.value().scaled_units() == 115'000 &&
               short_value && short_value->scaled_units() == -115'000 &&
               !wrong_scale &&
               position.side() == PositionSide::Long && position.quantity().scaled_units() == 1'000;
    }

} // namespace

int main() {
    const volatile std::int64_t runtime_price = 11'500;
    if (!rounds_midpoints_to_even_without_tick_rounding() ||
        !selects_only_the_configured_source_and_checks_visibility() ||
        !rejects_invalid_quotes_without_fallback() ||
        !marks_use_the_latest_delivered_trade_print_candidate() ||
        !values_cash_assets_in_their_pricing_currency() || runtime_price != 11'500) {
        std::fputs("Valuation mark or cash-asset model violated its contract\n", stderr);
        return 1;
    }
}
