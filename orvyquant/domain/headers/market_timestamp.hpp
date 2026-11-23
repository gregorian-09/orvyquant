#ifndef ORVYQUANT_DOMAIN_MARKET_TIMESTAMP_HPP
#define ORVYQUANT_DOMAIN_MARKET_TIMESTAMP_HPP

#include <chrono>

namespace orvyquant {

    /// System time in nanoseconds since the Unix epoch.
    using MarketTimestamp = std::chrono::sys_time<std::chrono::nanoseconds>;

}  // namespace orvyquant

#endif
