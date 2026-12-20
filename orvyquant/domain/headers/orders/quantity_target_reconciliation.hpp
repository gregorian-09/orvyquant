#ifndef ORVYQUANT_DOMAIN_QUANTITY_TARGET_RECONCILIATION_HPP
#define ORVYQUANT_DOMAIN_QUANTITY_TARGET_RECONCILIATION_HPP

#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/orders/order_intent.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>

namespace orvyquant {

    /// Failures while reconciling a desired position against current exposure.
    enum class QuantityTargetReconciliationError : std::uint8_t {
        InstrumentMismatch, ///< Target, position, and eligible orders must refer to one instrument.
        InvalidTarget,      ///< Target direction and magnitude do not form a valid position target.
        InvalidOrderSide,   ///< An eligible order has an invalid side value.
        QuantityOutOfRange, ///< The required order quantity exceeds the quantity representation.
    };

    /// One signed order delta needed to reach a position target.
    struct TargetOrderDelta {
        Quantity quantity; ///< Positive quantity in the instrument's adapter-defined units.
        OrderSide side;    ///< Buy increases signed exposure; sell decreases it.
    };

    static_assert(sizeof(QuantityTargetReconciliationError) == 1);
    static_assert(sizeof(TargetOrderDelta) <= 16);
    static_assert(std::is_trivially_copyable_v<TargetOrderDelta>);

    namespace detail {

        struct WideUnsigned {
            std::uint64_t high{};
            std::uint64_t low{};

            [[nodiscard]] constexpr bool add(const std::uint64_t value) noexcept {
                const auto previous = low;
                low += value;
                if (low < previous) {
                    if (high == std::numeric_limits<std::uint64_t>::max()) {
                        return false;
                    }
                    ++high;
                }
                return true;
            }
        };

        [[nodiscard]] constexpr int compare(const WideUnsigned left, const WideUnsigned right) noexcept {
            if (left.high != right.high) {
                return left.high < right.high ? -1 : 1;
            }
            if (left.low == right.low) {
                return 0;
            }
            return left.low < right.low ? -1 : 1;
        }

        [[nodiscard]] constexpr WideUnsigned subtract(
                const WideUnsigned larger, const WideUnsigned smaller) noexcept {
            const auto borrow = larger.low < smaller.low ? 1U : 0U;
            return WideUnsigned{.high = larger.high - smaller.high - borrow, .low = larger.low - smaller.low};
        }

        [[nodiscard]] constexpr bool valid_target(const PositionTarget &target) noexcept {
            switch (target.direction) {
            case PositionSide::Flat:
                return target.magnitude.scaled_units() == 0;
            case PositionSide::Long:
            case PositionSide::Short:
                return target.magnitude.scaled_units() != 0;
            }
            return false;
        }

        [[nodiscard]] constexpr bool eligible_for_reconciliation(const OrderStatus status) noexcept {
            switch (status) {
            case OrderStatus::Working:
            case OrderStatus::PartiallyFilled:
            case OrderStatus::Triggered:
            case OrderStatus::PendingCancel:
                return true;
            case OrderStatus::PendingAcceptance:
            case OrderStatus::Contingent:
            case OrderStatus::Filled:
            case OrderStatus::Canceled:
            case OrderStatus::Rejected:
            case OrderStatus::Expired:
                return false;
            }
            return false;
        }

    } // namespace detail

    /**
     * @brief Computes the order-side quantity needed to reach a signed position target.
     * @param target Desired signed position for one instrument.
     * @param position Current net position snapshot.
     * @param working_orders Snapshot of orders whose open quantities may affect exposure.
     * @return No delta when projected exposure already equals the target, otherwise the
     *         required buy or sell quantity; errors leave all inputs unchanged.
     *
     * Only accepted executable orders count. A pending cancellation remains executable
     * until it takes effect and therefore still contributes its open quantity. Contingent,
     * pending-acceptance, terminal, and unrelated-instrument orders are ignored. The input
     * snapshot must list each order at most once. This calculation does not create or submit
     * an order; order templates and rebalance scheduling belong to later stages.
     */
    [[nodiscard]] constexpr Result<std::optional<TargetOrderDelta>, QuantityTargetReconciliationError>
    reconcile_quantity_target(const PositionTarget &target, const Position &position,
                              const std::span<const WorkingOrder> working_orders) noexcept {
        using Error = QuantityTargetReconciliationError;
        using Outcome = Result<std::optional<TargetOrderDelta>, Error>;

        if (target.instrument_id != position.instrument_id()) {
            return Outcome::failure(Error::InstrumentMismatch);
        }
        if (!detail::valid_target(target)) {
            return Outcome::failure(Error::InvalidTarget);
        }

        detail::WideUnsigned positive{};
        detail::WideUnsigned negative{};
        for (const auto &order : working_orders) {
            if (!detail::eligible_for_reconciliation(order.status()) ||
                order.open_quantity().scaled_units() == 0) {
                continue;
            }
            const auto request = order.request();
            if (request.instrument_id() != target.instrument_id) {
                continue;
            }
            const auto units = order.open_quantity().scaled_units();
            switch (request.side()) {
            case OrderSide::Buy:
                if (!negative.add(units)) {
                    return Outcome::failure(Error::QuantityOutOfRange);
                }
                break;
            case OrderSide::Sell:
                if (!positive.add(units)) {
                    return Outcome::failure(Error::QuantityOutOfRange);
                }
                break;
            default:
                return Outcome::failure(Error::InvalidOrderSide);
            }
        }

        // delta = target - position - open orders. Sum positive and negative
        // magnitudes separately so cancellation order cannot cause false overflow.
        if (target.direction == PositionSide::Long) {
            if (!positive.add(target.magnitude.scaled_units())) {
                return Outcome::failure(Error::QuantityOutOfRange);
            }
        } else if (target.direction == PositionSide::Short) {
            if (!negative.add(target.magnitude.scaled_units())) {
                return Outcome::failure(Error::QuantityOutOfRange);
            }
        }
        if (position.side() == PositionSide::Long) {
            if (!negative.add(position.quantity().scaled_units())) {
                return Outcome::failure(Error::QuantityOutOfRange);
            }
        } else if (position.side() == PositionSide::Short) {
            if (!positive.add(position.quantity().scaled_units())) {
                return Outcome::failure(Error::QuantityOutOfRange);
            }
        }

        const auto ordering = detail::compare(positive, negative);
        if (ordering == 0) {
            return Outcome::success(std::nullopt);
        }
        const auto magnitude = ordering > 0 ? detail::subtract(positive, negative)
                                            : detail::subtract(negative, positive);
        if (magnitude.high != 0) {
            return Outcome::failure(Error::QuantityOutOfRange);
        }
        const auto quantity = Quantity::from_scaled_units(magnitude.low);
        if (!quantity || magnitude.low == 0) {
            return Outcome::failure(Error::QuantityOutOfRange);
        }
        return Outcome::success(TargetOrderDelta{
                .quantity = *quantity, .side = ordering > 0 ? OrderSide::Buy : OrderSide::Sell});
    }

} // namespace orvyquant

#endif
