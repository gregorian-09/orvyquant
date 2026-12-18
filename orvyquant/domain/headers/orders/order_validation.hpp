#ifndef ORVYQUANT_DOMAIN_ORDERS_ORDER_VALIDATION_HPP
#define ORVYQUANT_DOMAIN_ORDERS_ORDER_VALIDATION_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"
#include "orvyquant/domain/headers/orders/order_request.hpp"

#include <cstdint>

namespace orvyquant {

    /// Reasons the configured order validation policy can reject a request.
    enum class OrderValidationError : std::uint8_t {
        PriceOffTick,
        QuantityOffIncrement,
        MissingInstrumentTerms,
        InvalidEffectiveRequest,
        PolicyRejected,
    };

    /**
     * @brief Validates or explicitly adjusts an order before admission.
     *
     * Implementations receive the point-in-time terms selected by the engine,
     * or `nullptr` when no terms catalog was configured. They return the
     * effective request that risk checks and execution will use. The engine
     * records that request separately from the caller's original request.
     */
    struct DefaultOrderValidationPolicy {
        /**
         * @brief Rejects prices and quantities outside the active instrument rules.
         * @param request Caller-supplied instructions.
         * @param terms Active point-in-time terms, or null when no catalog is configured.
         * @param at Effective order acceptance time.
         * @return The unchanged request or the first violated rule.
         */
        [[nodiscard]] static Result<OrderRequest, OrderValidationError> validate(
                const OrderRequest &request, const InstrumentTermsRevision *terms,
                const MarketTimestamp at) noexcept {
            using Outcome = Result<OrderRequest, OrderValidationError>;
            if (terms == nullptr) {
                return Outcome::success(request);
            }
            if (terms->terms.instrument_id != request.instrument_id()) {
                return Outcome::failure(OrderValidationError::MissingInstrumentTerms);
            }
            if (!terms->terms.allows_quantity(request.quantity(), at)) {
                return Outcome::failure(OrderValidationError::QuantityOffIncrement);
            }
            const auto limit = request.limit_price();
            if (limit && !terms->terms.allows_price(*limit, at)) {
                return Outcome::failure(OrderValidationError::PriceOffTick);
            }
            const auto stop = request.stop_price();
            if (stop && !terms->terms.allows_price(*stop, at)) {
                return Outcome::failure(OrderValidationError::PriceOffTick);
            }
            return Outcome::success(request);
        }
    };

} // namespace orvyquant

#endif
