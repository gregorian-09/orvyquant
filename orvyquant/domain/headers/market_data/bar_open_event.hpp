#ifndef ORVYQUANT_DOMAIN_BAR_OPEN_EVENT_HPP
#define ORVYQUANT_DOMAIN_BAR_OPEN_EVENT_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <type_traits>

namespace orvyquant {

    /**
     * @brief Opening price for one instrument's bar.
     *
     * An OHLC adapter can emit this event at the start of an interval for
     * next-bar-open execution. The completed bar is delivered separately.
     */
    struct BarOpenEvent {
        MarketTimestamp starts_at;    ///< Inclusive start of the bar in Unix-epoch nanoseconds.
        Price price;                  ///< Bar's opening price in the instrument's scale.
        InstrumentId instrument_id{}; ///< Catalog ID of the instrument.
    };

    static_assert(sizeof(BarOpenEvent) <= 24);
    static_assert(std::is_trivially_copyable_v<BarOpenEvent>);

} // namespace orvyquant

#endif
