#ifndef ORVYQUANT_DOMAIN_FEE_POSTING_HPP
#define ORVYQUANT_DOMAIN_FEE_POSTING_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Identifies a fee category in the run's caller-supplied mapping.
    enum class FeeCategoryId : std::uint32_t {};

    /**
     * @brief An order-attributed fee or rebate for the accounting ledger.
     *
     * Accounting subtracts the signed amount from cash. Positive values are
     * charges, negative values are rebates, and zero leaves cash unchanged.
     * The fee model supplies the amount, category, and simulated posting
     * time. Posting time may differ from execution time.
     */
    struct FeePosting {
        Money amount;                  ///< Signed fee in its own currency and decimal scale.
        MarketTimestamp posting_time;  ///< Effective ledger time in Unix-epoch nanoseconds.
        OrderId order_id;              ///< Order to which the posting is attributed.
        FeeCategoryId category_id;     ///< Category in the run's fee category mapping.
    };

    static_assert(sizeof(FeePosting) <= 40);
    static_assert(std::is_trivially_copyable_v<FeePosting>);

}  // namespace orvyquant

#endif
