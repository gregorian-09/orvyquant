#include "orvyquant/engine.hpp"
#include "orvyquant/events.hpp"

#include <array>
#include <chrono>
#include <print>

int main() {
    using namespace std::chrono;
    using orvyquant::AssetClass;
    using orvyquant::MarketEvent;

    const auto timestamp = sys_days{2025y / January / 2} + hours{15};
    const std::array events{
        MarketEvent{timestamp, {"EUR/USD", AssetClass::Forex}, 1'035'000},
        MarketEvent{timestamp, {"AAPL", AssetClass::Stock}, 243'850'000},
    };

    orvyquant::replay(events, [](const MarketEvent& event) {
        std::println("{:%FT%T}Z {} {} millionths",
                     floor<seconds>(event.timestamp),
                     event.instrument.symbol,
                     event.price_millionths);
    });
}
