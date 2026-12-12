#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_TERM_IDS_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_TERM_IDS_HPP

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Caller-mapped identifier for the unit represented by a quantity.
    enum class QuantityUnitId : std::uint32_t {};

    /// Caller-mapped identifier for a trading or settlement calendar.
    enum class CalendarId : std::uint32_t {};

    /// Distinguishes market-session calendars from settlement business calendars.
    enum class CalendarKind : std::uint8_t { Trading, Settlement };

    static_assert(sizeof(QuantityUnitId) == sizeof(std::uint32_t));
    static_assert(sizeof(CalendarId) == sizeof(std::uint32_t));
    static_assert(sizeof(CalendarKind) == sizeof(std::uint8_t));
    static_assert(std::is_trivially_copyable_v<QuantityUnitId>);
    static_assert(std::is_trivially_copyable_v<CalendarId>);

}  // namespace orvyquant

#endif
