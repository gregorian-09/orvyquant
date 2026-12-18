#include "orvyquant/domain/headers/orders/order_validation.hpp"
#include "orvyquant/domain/headers/replay/replay_capabilities.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <array>
#include <chrono>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;
    using test_support::must_have_value;

    constexpr InstrumentId stock{7};
    constexpr CurrencyId usd{1};
    constexpr MarketTimestamp at{10s};
    constexpr auto qty = must_have_value(Quantity::from_scaled_units(10));
    constexpr auto valid_price = must_have_value(Price::from_scaled_units(1'005));
    constexpr auto off_tick_price = must_have_value(Price::from_scaled_units(1'003));

    CommonInstrumentTerms stock_terms(const InstrumentId id) {
        return CommonInstrumentTerms{
                .instrument_id = id,
                .asset_class = AssetClass::Stock,
                .pricing_currency_id = usd,
                .price_scale = must_have_value(PriceScale::from_decimal_places(2)),
                .quantity_unit_id = QuantityUnitId{1},
                .quantity_decimal_places = 0,
                .calendars = {},
                .trading_rules = {InstrumentTradingRules{
                        .effective_at = MarketTimestamp{},
                        .effective_until = std::nullopt,
                        .tick_size = must_have_value(TickSize::from_increment(
                                must_have_value(Price::from_scaled_units(5)))),
                        .quantity_increment = must_have_value(Quantity::from_scaled_units(5)),
                }},
        };
    }

    InstrumentTermsRevision revision(const InstrumentId id) {
        return InstrumentTermsRevision{
                .terms = stock_terms(id),
                .family_terms = CustomInstrumentTerms{
                        .family_key = "test",
                        .normalized_metadata = {},
                },
                .version = 1,
                .known_at = MarketTimestamp{},
                .effective_at = MarketTimestamp{},
                .effective_until = std::nullopt,
        };
    }

    /// @brief Accepts exact tick and quantity multiples and preserves the request.
    bool accepts_requests_on_configured_increments() {
        const auto request = must_have_value(
                OrderRequest::limit(stock, OrderSide::Buy, qty, valid_price));
        const auto active_terms = revision(stock);
        const auto result = DefaultOrderValidationPolicy::validate(
                request, &active_terms, at);
        return result && result.value() == request;
    }

    /// @brief Rejects the first off-tick price or invalid quantity increment.
    bool rejects_requests_off_configured_increments() {
        const auto off_tick = must_have_value(
                OrderRequest::limit(stock, OrderSide::Buy, qty, off_tick_price));
        const auto eleven = must_have_value(Quantity::from_scaled_units(11));
        const auto off_increment = must_have_value(
                OrderRequest::market(stock, OrderSide::Sell, eleven));
        const auto active_terms = revision(stock);
        const auto price_result = DefaultOrderValidationPolicy::validate(
                off_tick, &active_terms, at);
        const auto quantity_result = DefaultOrderValidationPolicy::validate(
                off_increment, &active_terms, at);
        return !price_result &&
               price_result.error() == OrderValidationError::PriceOffTick &&
               !quantity_result &&
               quantity_result.error() == OrderValidationError::QuantityOffIncrement;
    }

    /// @brief Treats absent terms as no validation and mismatched terms as missing.
    bool handles_optional_and_mismatched_terms() {
        const auto request = must_have_value(
                OrderRequest::limit(stock, OrderSide::Buy, qty, off_tick_price));
        const auto without_terms = DefaultOrderValidationPolicy::validate(
                request, nullptr, at);
        const auto other_instrument = revision(InstrumentId{8});
        const auto mismatch = DefaultOrderValidationPolicy::validate(
                request, &other_instrument, at);
        return without_terms && without_terms.value() == request && !mismatch &&
               mismatch.error() == OrderValidationError::MissingInstrumentTerms;
    }

    /// @brief Matches declared per-instrument capabilities without inferring feed data.
    bool reports_only_declared_replay_capabilities() {
        constexpr auto bars_and_trades = ReplayDataCapability::CompletedBars |
                                         ReplayDataCapability::TradePrints;
        constexpr std::array declarations{
                InstrumentReplayCapabilities{
                        .instrument_id = stock,
                        .mask = bars_and_trades,
                },
                InstrumentReplayCapabilities{
                        .instrument_id = InstrumentId{8},
                        .mask = ReplayDataCapability::DepthBooks,
                },
        };
        const ReplayInputCapabilities capabilities{std::span{declarations}};
        return capabilities.includes(stock, ReplayDataCapability::CompletedBars) &&
               capabilities.includes(stock, bars_and_trades) &&
               !capabilities.includes(stock, ReplayDataCapability::DepthBooks) &&
               capabilities.includes(InstrumentId{8}, ReplayDataCapability::DepthBooks) &&
               !capabilities.includes(InstrumentId{9}, ReplayDataCapability::TradePrints);
    }

} // namespace

int main() {
    try {
        return accepts_requests_on_configured_increments() &&
                               rejects_requests_off_configured_increments() &&
                               handles_optional_and_mismatched_terms() &&
                               reports_only_declared_replay_capabilities()
                       ? 0
                       : 1;
    } catch (...) {
        return 1;
    }
}
