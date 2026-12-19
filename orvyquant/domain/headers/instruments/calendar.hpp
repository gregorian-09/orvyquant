#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_CALENDAR_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_CALENDAR_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <chrono>
#include <concepts>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Civil settlement date normalized to a day boundary in the Unix calendar.
    using SettlementDate = std::chrono::sys_days;

    /// One active, instrument-specific trading session window.
    struct TradingSessionWindow {
        MarketTimestamp opens_at;    ///< Inclusive session activation time.
        MarketTimestamp closes_at;   ///< Exclusive DAY expiry time.
        std::uint64_t session_key{}; ///< Stable calendar identity; zero is invalid.
    };

    /**
     * @brief Non-owning adapter for a user's instrument-specific session calendar.
     *
     * The borrowed calendar must outlive replay and implement
     * `session_at(instrument, time) -> optional<TradingSessionWindow>`. Returning
     * empty means no active trading session contains that instant.
     */
    class OrderSessionCalendar {
    public:
        constexpr OrderSessionCalendar() noexcept = default;

        template <typename Calendar>
            requires requires(const Calendar &calendar, InstrumentId instrument, MarketTimestamp at) {
                { calendar.session_at(InstrumentId{instrument}, MarketTimestamp{at}) }
                  -> std::same_as<std::optional<TradingSessionWindow>>;
            }
        [[nodiscard]] static OrderSessionCalendar borrow(const Calendar &calendar) noexcept {
            return OrderSessionCalendar{&calendar,
                                        [](const void *model, const InstrumentId instrument, const MarketTimestamp at) {
                                            return static_cast<const Calendar *>(model)->session_at(instrument, at);
                                        }};
        }

        [[nodiscard]] std::optional<TradingSessionWindow> session_at(
                const InstrumentId instrument, const MarketTimestamp at) const {
            return (lookup_ != nullptr) ? lookup_(calendar_, instrument, at) : std::nullopt;
        }

        [[nodiscard]] constexpr explicit operator bool() const noexcept { return lookup_ != nullptr; }

    private:
        using Lookup = std::optional<TradingSessionWindow> (*)(const void *, InstrumentId, MarketTimestamp);

        constexpr OrderSessionCalendar(const void *calendar, const Lookup lookup) noexcept
            : calendar_{calendar}, lookup_{lookup} {}

        const void *calendar_{};
        Lookup lookup_{};
    };

    static_assert(sizeof(TradingSessionWindow) <= 24);
    static_assert(std::is_trivially_copyable_v<TradingSessionWindow>);
    static_assert(sizeof(OrderSessionCalendar) <= 16);
    static_assert(std::is_trivially_copyable_v<OrderSessionCalendar>);

} // namespace orvyquant

#endif
