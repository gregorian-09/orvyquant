#ifndef ORVYQUANT_DOMAIN_BAR_EVENT_HPP
#define ORVYQUANT_DOMAIN_BAR_EVENT_HPP

#include "orvyquant/domain/headers/market_data/bar_interval.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/market_data/ohlc_bar.hpp"

#include <optional>
#include <type_traits>

namespace orvyquant {

    /// An owning completed bar with the time at which replay may expose it.
    class BarEvent {
    public:
        /**
         * @brief Creates a completed bar observation for replay.
         * @param instrument_id Catalog ID for the observed instrument.
         * @param interval Period covered by the bar.
         * @param available_at Time the completed bar becomes visible.
         * @param bar Observed prices and optional volume to copy into the event.
         * @return The event, or `std::nullopt` if the bar is available before its end.
         *
         * Observed prices are preserved for the data-quality policy to assess.
         */
        [[nodiscard]] static constexpr std::optional<BarEvent> from_observation(
            const InstrumentId instrument_id, const BarInterval interval,
            const MarketTimestamp available_at, const OhlcBar& bar) noexcept {
            if (!interval.is_complete_at(available_at)) {
                return std::nullopt;
            }
            return BarEvent{instrument_id, interval, available_at, bar};
        }

        /// Borrows the observed bar for the lifetime of this event.
        [[nodiscard]] constexpr const OhlcBar& bar() const & noexcept {
            return bar_;
        }

        [[nodiscard]] const OhlcBar& bar() const && = delete;

        /// Returns the interval covered by the bar.
        [[nodiscard]] constexpr BarInterval interval() const noexcept {
            return interval_;
        }

        /// Returns the time the completed bar becomes available to replay.
        [[nodiscard]] constexpr MarketTimestamp available_at() const noexcept {
            return available_at_;
        }

        /// Returns the catalog ID of the instrument observed.
        [[nodiscard]] constexpr InstrumentId instrument_id() const noexcept {
            return instrument_id_;
        }

    private:
        constexpr BarEvent(const InstrumentId instrument_id, const BarInterval interval,
                           const MarketTimestamp available_at, const OhlcBar& bar) noexcept
            : bar_{bar}, interval_{interval}, available_at_{available_at}, instrument_id_{instrument_id} {}

        OhlcBar bar_;
        BarInterval interval_;
        MarketTimestamp available_at_;
        InstrumentId instrument_id_;
    };

    static_assert(sizeof(BarEvent) <= 80);
    static_assert(std::is_trivially_copyable_v<BarEvent>);

}  // namespace orvyquant

#endif
