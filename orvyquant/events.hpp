#ifndef ORVYQUANT_EVENTS_HPP
#define ORVYQUANT_EVENTS_HPP

#include <chrono>
#include <cstdint>
#include <string>

namespace orvyquant {

enum class AssetClass { Forex, Stock, Option, Future, Other };

struct Instrument {
    std::string symbol;
    AssetClass asset_class;
};

struct MarketEvent {
    std::chrono::sys_time<std::chrono::nanoseconds> timestamp;
    Instrument instrument;
    std::int64_t price_millionths;
};

}  // namespace orvyquant

#endif
