#ifndef ORVYQUANT_DOMAIN_FEE_POSTING_HPP
#define ORVYQUANT_DOMAIN_FEE_POSTING_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>
#include <variant>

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
        Money amount;                                         ///< Signed fee in its own currency and decimal scale.
        MarketTimestamp posting_time;                         ///< Effective ledger time in Unix-epoch nanoseconds.
        std::variant<OrderId, OrderSubmissionId> attribution; ///< Accepted order or rejected submission.
        FeeCategoryId category_id;                            ///< Category in the run's fee category mapping.

        /// Returns the accepted order attribution, or empty for a rejected submission.
        [[nodiscard]] constexpr std::optional<OrderId> order_id() const noexcept {
            if (const auto *id = std::get_if<OrderId>(&attribution)) {
                return *id;
            }
            return std::nullopt;
        }

        /// Returns the submission attribution, or empty for an accepted order.
        [[nodiscard]] constexpr std::optional<OrderSubmissionId> submission_id() const noexcept {
            if (const auto *id = std::get_if<OrderSubmissionId>(&attribution)) {
                return *id;
            }
            return std::nullopt;
        }
    };

    static_assert(sizeof(FeePosting) <= 56);
    static_assert(std::is_trivially_copyable_v<FeePosting>);

} // namespace orvyquant

#endif
