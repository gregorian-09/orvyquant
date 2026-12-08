#ifndef ORVYQUANT_DOMAIN_EVENTS_HPP
#define ORVYQUANT_DOMAIN_EVENTS_HPP

#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/market_data/top_of_book.hpp"
#include "orvyquant/domain/headers/market_data/trade.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <type_traits>

namespace orvyquant {

    /// A price observation for an instrument in the replay's catalog.
    struct MarketEvent {
        MarketTimestamp timestamp{}; ///< Time of the observation.
        Price price{}; ///< Observed price in the instrument's configured scale.
        InstrumentId instrument_id{}; ///< Instrument whose price was observed.
    };

    static_assert(sizeof(MarketEvent) <= 24, "MarketEvent exceeded its size budget");
    static_assert(std::is_trivially_copyable_v<MarketEvent>);

    /**
     * @brief One Level 1 quote observation for an instrument.
     * @pre Both present sides use the instrument's configured price scale.
     *
     * The replay envelope carries availability time separately from the
     * observation timestamp. Locked, crossed, and incomplete quotes remain
     * represented so the selected quote-quality behavior can inspect them.
     */
    struct QuoteEvent {
        TopOfBook top_of_book;           ///< Best bid and ask observed at this time.
        MarketTimestamp timestamp{};     ///< Source observation time.
        InstrumentId instrument_id{};    ///< Instrument whose quote was observed.
    };

    static_assert(sizeof(QuoteEvent) <= 80, "QuoteEvent exceeded its size budget");
    static_assert(std::is_trivially_copyable_v<QuoteEvent>);

    /// A reported trade with its source time and replay catalog identity.
    struct TradePrintEvent {
        Trade trade{};                   ///< Observed price and optional reported size.
        MarketTimestamp timestamp{};     ///< Source trade time in Unix epoch nanoseconds.
        InstrumentId instrument_id{};    ///< Instrument whose trade was reported.
    };

    static_assert(sizeof(TradePrintEvent) <= 40, "TradePrintEvent exceeded its size budget");
    static_assert(std::is_trivially_copyable_v<TradePrintEvent>);

}  // namespace orvyquant

#endif
