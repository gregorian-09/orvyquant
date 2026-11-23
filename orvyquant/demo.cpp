#include "orvyquant/engine.hpp"
#include "orvyquant/domain/events.hpp"
#include "orvyquant/domain/instrument.hpp"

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
    using orvyquant::Symbol;

    constexpr InstrumentId eur_usd{1};
    constexpr InstrumentId aapl{2};
    constexpr auto eur_usd_symbol = Symbol::parse("EUR/USD").value();
    constexpr auto aapl_symbol = Symbol::parse("AAPL").value();
    const std::unordered_map<InstrumentId, Instrument> instruments{
        {eur_usd, {eur_usd_symbol, AssetClass::Forex}},
        {aapl, {aapl_symbol, AssetClass::Stock}},
    };

    const auto timestamp = sys_days{2025y / January / 2} + hours{15};
    const std::array events{
        MarketEvent{
            .timestamp = timestamp,
            .price_millionths = 1'035'000,
            .instrument_id = eur_usd,
        },
        MarketEvent{
            .timestamp = timestamp,
            .price_millionths = 243'850'000,
            .instrument_id = aapl,
        },
    };

    orvyquant::replay(events, [&instruments](const MarketEvent& event) {
        std::println("{:%FT%T}Z {} {} millionths",
                     floor<seconds>(event.timestamp),
                     instruments.at(event.instrument_id).symbol.view(),
                     event.price_millionths);
    });
}
