#ifndef ORVYQUANT_DOMAIN_EVENTS_HPP
#define ORVYQUANT_DOMAIN_EVENTS_HPP

#include "orvyquant/domain/headers/instrument.hpp"
#include "orvyquant/domain/headers/price.hpp"

#include <chrono>
#include <type_traits>

namespace orvyquant {

    /// A price observation for an instrument in the replay's catalog.
    struct MarketEvent {
        /// System time since the Unix epoch.
        std::chrono::time_point<std::chrono::system_clock, std::chrono::nanoseconds> timestamp{};
        Price price{}; ///< Observed price in the instrument's configured scale.
        InstrumentId instrument_id{}; ///< Instrument whose price was observed.
    };

    static_assert(sizeof(MarketEvent) <= 24, "MarketEvent exceeded its size budget");
    static_assert(std::is_trivially_copyable_v<MarketEvent>);

}  // namespace orvyquant

#endif
