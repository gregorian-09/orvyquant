#include "orvyquant/engine.hpp"
#include "orvyquant/domain/events.hpp"
#include "orvyquant/domain/instrument.hpp"
#include "orvyquant/domain/price.hpp"

#include <array>
#include <chrono>
#include <print>
#include <unordered_map>

int main() {
    using namespace std::chrono;
    using orvyquant::AssetClass;
    using orvyquant::Instrument;
    using orvyquant::InstrumentId;
    using orvyquant::MarketEvent;
    using orvyquant::Price;
    using orvyquant::PriceScale;
    using orvyquant::Symbol;

    constexpr InstrumentId eur_usd{1};
    constexpr InstrumentId aapl{2};
    constexpr auto eur_usd_symbol = Symbol::parse("EUR/USD").value();
    constexpr auto aapl_symbol = Symbol::parse("AAPL").value();
    constexpr auto forex_scale = PriceScale::from_decimal_places(5).value();
    constexpr auto stock_scale = PriceScale::from_decimal_places(2).value();
    const std::unordered_map<InstrumentId, Instrument> instruments{
        {eur_usd, {eur_usd_symbol, AssetClass::Forex, forex_scale}},
        {aapl, {aapl_symbol, AssetClass::Stock, stock_scale}},
    };

    const auto timestamp = sys_days{2025y / January / 2} + hours{15};
    const std::array events{
        MarketEvent{
            .timestamp = timestamp,
            .price = Price::from_scaled_units(103'500).value(),
            .instrument_id = eur_usd,
        },
        MarketEvent{
            .timestamp = timestamp,
            .price = Price::from_scaled_units(24'385).value(),
            .instrument_id = aapl,
        },
    };

    orvyquant::replay(events, [&instruments](const MarketEvent& event) {
        const auto& instrument = instruments.at(event.instrument_id);
        std::println("{:%FT%T}Z {} {} (decimal scale {})",
                     floor<seconds>(event.timestamp),
                     instrument.symbol.view(),
                     event.price.scaled_units(),
                     instrument.price_scale.decimal_places());
    });
}
