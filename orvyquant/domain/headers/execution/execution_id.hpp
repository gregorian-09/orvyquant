#ifndef ORVYQUANT_DOMAIN_EXECUTION_ID_HPP
#define ORVYQUANT_DOMAIN_EXECUTION_ID_HPP

#include <cstdint>

namespace orvyquant {

    /// Identifies one fill within a simulation run. Retries reuse this ID.
    enum class ExecutionId : std::uint64_t {};

}  // namespace orvyquant

#endif
