#include "orvyquant/engine/headers/engine.hpp"
#include "orvyquant/domain/headers/market_data/events.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/instruments/instrument_catalog.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <array>
#include <chrono>
#include <print>
#include <stdexcept>

int main() {
    using namespace std::chrono;
    using orvyquant::AssetClass;
    using orvyquant::Instrument;
    using orvyquant::InstrumentCatalog;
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
    constexpr Instrument forex{
        .symbol = eur_usd_symbol,
        .asset_class = AssetClass::Forex,
        .price_scale = forex_scale,
    };
    constexpr Instrument stock{
        .symbol = aapl_symbol,
        .asset_class = AssetClass::Stock,
        .price_scale = stock_scale,
    };
    InstrumentCatalog instruments;
    if (!instruments.insert(eur_usd, forex) || !instruments.insert(aapl, stock)) {
        return 1;
    }

    constexpr auto timestamp = sys_days{2025y / January / 2} + hours{15};
    constexpr std::array events{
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
        const auto* instrument = instruments.find(event.instrument_id);
        if (instrument == nullptr) {
            throw std::logic_error("Demo event references an unknown instrument");
        }
        std::println("{:%FT%T}Z {} {} (decimal scale {})",
                     floor<seconds>(event.timestamp),
                     instrument->symbol.view(),
                     event.price.scaled_units(),
                     instrument->price_scale.decimal_places());
    });
}
