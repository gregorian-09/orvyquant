#ifndef ORVYQUANT_DOMAIN_ORDER_REQUEST_HPP
#define ORVYQUANT_DOMAIN_ORDER_REQUEST_HPP

#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/orders/order_side.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/orders/trailing_stop_offset.hpp"
#include "orvyquant/domain/headers/orders/time_in_force.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Price instruction carried by an order request.
    enum class OrderType : std::uint8_t { Market,
                                          Limit,
                                          StopMarket,
                                          StopLimit };

    /// Market observation used to activate a stop order.
    enum class StopTriggerSource : std::uint8_t { TradePrice,
                                                  ExecutableQuote,
                                                  CompletedBarRange,
                                                  Custom };

    /**
     * @brief A strategy's request to submit a market, limit, or stop order.
     *
     * The request carries a positive quantity in adapter-supplied units. The
     * instrument catalog supplies the price scale. Order acceptance, tick and
     * lot rules, validity, and execution timing are handled when processed.
     */
    class OrderRequest {
    public:
        /**
         * @brief Creates a request with no price limit or stop condition.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @param validity Explicit validity instruction; defaults to generic GTC.
         * @return The request, or `std::nullopt` for zero quantity.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> market(
                const InstrumentId instrument_id, const OrderSide side,
                const Quantity quantity,
                const OrderValidity validity = OrderValidity::good_till_canceled()) noexcept {
            return make(instrument_id, side, quantity, OrderType::Market, std::nullopt,
                        std::nullopt, std::nullopt, {}, validity);
        }

        /**
         * @brief Creates a request with an explicit limit price.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @param limit_price Maximum buy price or minimum sell price in the instrument scale.
         * @param validity Explicit validity instruction; defaults to generic GTC.
         * @return The request, or `std::nullopt` for zero quantity.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> limit(
                const InstrumentId instrument_id, const OrderSide side,
                const Quantity quantity, const Price limit_price,
                const OrderValidity validity = OrderValidity::good_till_canceled()) noexcept {
            return make(instrument_id, side, quantity, OrderType::Limit, limit_price,
                        std::nullopt, std::nullopt, {}, validity);
        }

        /**
         * @brief Creates a stop-market request with an explicit trigger source.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @param stop_price Inclusive trigger threshold in the instrument scale.
         * @param trigger_source Built-in observation source or `Custom`, which requires a
         *                       custom stop-trigger model on the replay run.
         * @param validity Explicit validity instruction; defaults to generic GTC.
         * @return The request, or `std::nullopt` for zero quantity or an invalid source.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> stop_market(
                const InstrumentId instrument_id, const OrderSide side, const Quantity quantity,
                const Price stop_price, const StopTriggerSource trigger_source,
                const OrderValidity validity = OrderValidity::good_till_canceled()) noexcept {
            if (!valid_trigger_source(trigger_source)) {
                return std::nullopt;
            }
            return make(instrument_id, side, quantity, OrderType::StopMarket, std::nullopt,
                        stop_price, trigger_source, {}, validity);
        }

        /**
         * @brief Creates a stop-limit request with separate trigger and limit prices.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @param stop_price Inclusive trigger threshold in the instrument scale.
         * @param limit_price Maximum buy price or minimum sell price after triggering.
         * @param trigger_source Built-in observation source or `Custom`, which requires a
         *                       custom stop-trigger model on the replay run.
         * @param validity Explicit validity instruction; defaults to generic GTC.
         * @return The request, or `std::nullopt` for zero quantity or an invalid source.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> stop_limit(
                const InstrumentId instrument_id, const OrderSide side, const Quantity quantity,
                const Price stop_price, const Price limit_price,
                const StopTriggerSource trigger_source,
                const OrderValidity validity = OrderValidity::good_till_canceled()) noexcept {
            if (!valid_trigger_source(trigger_source)) {
                return std::nullopt;
            }
            return make(instrument_id, side, quantity, OrderType::StopLimit, limit_price,
                        stop_price, trigger_source, {}, validity);
        }

        /**
         * @brief Creates a synthetic trailing stop-market request.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @param trigger_source Observation source used to update the trail and detect a trigger.
         * @param offset Positive absolute price distance or exact positive percentage.
         * @param validity Explicit validity instruction; defaults to generic GTC.
         * @return The request, or empty for invalid quantity, side, source, or offset.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> trailing_stop_market(
                const InstrumentId instrument_id, const OrderSide side, const Quantity quantity,
                const StopTriggerSource trigger_source, const TrailingStopOffset offset,
                const OrderValidity validity = OrderValidity::good_till_canceled()) noexcept {
            if (!valid_trigger_source(trigger_source) || offset.kind() == TrailingOffsetKind::None) {
                return std::nullopt;
            }
            return make(instrument_id, side, quantity, OrderType::StopMarket, std::nullopt,
                        std::nullopt, trigger_source, offset, validity);
        }

        /**
         * @brief Creates a synthetic trailing stop-limit request.
         * @param instrument_id Catalog ID of the instrument to trade.
         * @param side Purchase or sale.
         * @param quantity Requested size in adapter-supplied quantity units.
         * @param limit_price Maximum buy price or minimum sell price after triggering.
         * @param trigger_source Observation source used to update the trail and detect a trigger.
         * @param offset Positive absolute price distance or exact positive percentage.
         * @param validity Explicit validity instruction; defaults to generic GTC.
         * @return The request, or empty for invalid quantity, side, source, or offset.
         */
        [[nodiscard]] static constexpr std::optional<OrderRequest> trailing_stop_limit(
                const InstrumentId instrument_id, const OrderSide side, const Quantity quantity,
                const Price limit_price, const StopTriggerSource trigger_source,
                const TrailingStopOffset offset,
                const OrderValidity validity = OrderValidity::good_till_canceled()) noexcept {
            if (!valid_trigger_source(trigger_source) || offset.kind() == TrailingOffsetKind::None) {
                return std::nullopt;
            }
            return make(instrument_id, side, quantity, OrderType::StopLimit, limit_price,
                        std::nullopt, trigger_source, offset, validity);
        }

        /// Returns the instrument targeted by this request.
        [[nodiscard]] constexpr InstrumentId instrument_id() const noexcept {
            return instrument_id_;
        }

        /// Returns the requested buy or sell direction.
        [[nodiscard]] constexpr OrderSide side() const noexcept {
            return side_;
        }

        /// Returns the positive requested size in adapter-supplied units.
        [[nodiscard]] constexpr Quantity quantity() const noexcept {
            return quantity_;
        }

        /**
         * @brief Copies the order instruction with a different positive quantity.
         * @param quantity New quantity in the same adapter-supplied unit convention.
         * @return The adjusted request, or empty for zero quantity.
         */
        [[nodiscard]] constexpr std::optional<OrderRequest> with_quantity(
                const Quantity quantity) const noexcept {
            if (quantity.scaled_units() == 0) {
                return std::nullopt;
            }
            auto adjusted = *this;
            adjusted.quantity_ = quantity;
            return adjusted;
        }

        /**
         * @brief Copies the request with the reduce-only constraint selected.
         * @param enabled Whether fills may reduce an existing position only.
         * @return The adjusted request.
         *
         * Replay requires accounting state for this instruction. The engine
         * reserves closing exposure and prevents a fill from crossing flat.
         */
        [[nodiscard]] constexpr OrderRequest with_reduce_only(const bool enabled = true) const noexcept {
            auto adjusted = *this;
            adjusted.reduce_only_ = enabled;
            return adjusted;
        }

        /// Returns whether fills may reduce an existing position only.
        [[nodiscard]] constexpr bool reduce_only() const noexcept { return reduce_only_; }

        /// Returns the request's market, limit, stop-market, or stop-limit type.
        [[nodiscard]] constexpr OrderType type() const noexcept {
            return type_;
        }

        /// Returns the limit price, or an empty result for a market request.
        [[nodiscard]] constexpr std::optional<Price> limit_price() const noexcept {
            return has_limit_price_ ? std::optional{limit_price_} : std::nullopt;
        }

        /// Returns the stop threshold, or empty for market and limit requests.
        [[nodiscard]] constexpr std::optional<Price> stop_price() const noexcept {
            return has_stop_price_ ? std::optional{stop_price_} : std::nullopt;
        }

        /// Returns the selected stop trigger source, or empty for non-stop requests.
        [[nodiscard]] constexpr std::optional<StopTriggerSource> stop_trigger_source() const noexcept {
            return is_stop() ? std::optional{trigger_source_} : std::nullopt;
        }

        /// Returns the trailing offset, or an empty-kind value for a fixed stop.
        [[nodiscard]] constexpr TrailingStopOffset trailing_offset() const noexcept { return trailing_offset_; }

        /// Returns whether the stop threshold follows a favorable observed price extreme.
        [[nodiscard]] constexpr bool is_trailing() const noexcept {
            return trailing_offset_.kind() != TrailingOffsetKind::None;
        }

        /// Returns whether this request remains conditional until a stop is triggered.
        [[nodiscard]] constexpr bool is_stop() const noexcept {
            return type_ == OrderType::StopMarket || type_ == OrderType::StopLimit;
        }

        /// Returns the resolved validity instruction (GTC by default).
        [[nodiscard]] constexpr OrderValidity validity() const noexcept {
            switch (time_in_force_) {
            case TimeInForce::GoodTillDate:
                return OrderValidity::good_till_date(expiry_at_);
            case TimeInForce::Unresolved:
                return OrderValidity::unresolved();
            case TimeInForce::Day:
                return OrderValidity::day();
            case TimeInForce::ImmediateOrCancel:
                return OrderValidity::immediate_or_cancel();
            case TimeInForce::FillOrKill:
                return OrderValidity::fill_or_kill();
            case TimeInForce::GoodTillCanceled:
            default:
                return OrderValidity::good_till_canceled();
            }
        }

        [[nodiscard]] constexpr TimeInForce time_in_force() const noexcept { return time_in_force_; }

        /// Returns the explicit absolute expiry for GTD requests.
        [[nodiscard]] constexpr std::optional<MarketTimestamp> expires_at() const noexcept {
            return has_expiry_
                           ? std::optional{expiry_at_}
                           : std::nullopt;
        }

        friend constexpr bool operator==(const OrderRequest &, const OrderRequest &) noexcept = default;

    private:
        friend class OrderSubmissions;

        [[nodiscard]] constexpr OrderRequest with_resolved_day_expiry(
                const MarketTimestamp expires_at) const noexcept {
            auto resolved = *this;
            if (resolved.time_in_force_ == TimeInForce::Day) {
                resolved.expiry_at_ = expires_at;
                resolved.has_expiry_ = true;
            }
            return resolved;
        }

        [[nodiscard]] static constexpr std::optional<OrderRequest> make(
                const InstrumentId instrument_id, const OrderSide side,
                const Quantity quantity, const OrderType type, const std::optional<Price> limit_price,
                const std::optional<Price> stop_price,
                const std::optional<StopTriggerSource> trigger_source,
                const TrailingStopOffset trailing_offset, const OrderValidity validity) noexcept {
            if (quantity.scaled_units() == 0 ||
                (side != OrderSide::Buy && side != OrderSide::Sell) || !validity.is_well_formed()) {
                return std::nullopt;
            }
            return OrderRequest{instrument_id, side, quantity, type, limit_price, stop_price,
                                trigger_source, trailing_offset, validity};
        }

        [[nodiscard]] static constexpr bool valid_trigger_source(const StopTriggerSource source) noexcept {
            return source == StopTriggerSource::TradePrice ||
                   source == StopTriggerSource::ExecutableQuote ||
                   source == StopTriggerSource::CompletedBarRange ||
                   source == StopTriggerSource::Custom;
        }

        constexpr OrderRequest(const InstrumentId instrument_id, const OrderSide side,
                               const Quantity quantity, const OrderType type,
                               const std::optional<Price> limit_price,
                               const std::optional<Price> stop_price,
                               const std::optional<StopTriggerSource> trigger_source,
                               const TrailingStopOffset trailing_offset,
                               const OrderValidity validity) noexcept
            : limit_price_{limit_price.value_or(Price{})}, stop_price_{stop_price.value_or(Price{})},
              expiry_at_{validity.expires_at().value_or(MarketTimestamp{})}, quantity_{quantity},
              trailing_offset_{trailing_offset}, instrument_id_{instrument_id},
              type_{type}, trigger_source_{trigger_source.value_or(StopTriggerSource::TradePrice)},
              side_{side}, time_in_force_{validity.time_in_force()},
              has_limit_price_{limit_price.has_value()}, has_stop_price_{stop_price.has_value()},
              has_expiry_{validity.expires_at().has_value()} {}

        Price limit_price_;
        Price stop_price_;
        MarketTimestamp expiry_at_;
        Quantity quantity_;
        TrailingStopOffset trailing_offset_;
        InstrumentId instrument_id_;
        OrderType type_;
        StopTriggerSource trigger_source_;
        OrderSide side_;
        TimeInForce time_in_force_;
        bool has_limit_price_;
        bool has_stop_price_;
        bool reduce_only_{false};
        bool has_expiry_;
    };

    static_assert(sizeof(OrderRequest) <= 64);
    static_assert(std::is_trivially_copyable_v<OrderRequest>);

} // namespace orvyquant

#endif
