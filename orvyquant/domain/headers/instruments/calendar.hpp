#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_CALENDAR_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_CALENDAR_HPP

#include <chrono>

namespace orvyquant {

    /// Civil settlement date normalized to a day boundary in the Unix calendar.
    using SettlementDate = std::chrono::sys_days;

}  // namespace orvyquant

#endif
