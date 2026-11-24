#ifndef ORVYQUANT_DOMAIN_TRADE_HPP
#define ORVYQUANT_DOMAIN_TRADE_HPP

#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"

#include <optional>
#include <type_traits>

namespace orvyquant {

    /// An observed trade. The surrounding event supplies instrument identity and timing.
    struct Trade {
        Price price{};                ///< Trade price in the instrument's scale.
        std::optional<Quantity> size; ///< Reported size in instrument units, if supplied.
    };

    static_assert(sizeof(Trade) <= 24);
    static_assert(std::is_trivially_copyable_v<Trade>);

}  // namespace orvyquant

#endif
