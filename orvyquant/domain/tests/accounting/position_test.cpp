#include "orvyquant/domain/headers/accounting/position.hpp"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <type_traits>

namespace {

    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderId;
    using orvyquant::OrderSide;
    using orvyquant::Position;
    using orvyquant::PositionError;
    using orvyquant::PositionSide;
    using orvyquant::Price;
    using orvyquant::Quantity;

    constexpr InstrumentId instrument{42};

    constexpr Fill execution(const ExecutionId id, const OrderSide side, const std::uint64_t amount,
                             const InstrumentId instrument_id = instrument) {
        return Fill::from_execution(id, OrderId{7}, instrument_id, side, Price{},
                                    Quantity::from_scaled_units(amount).value(),
                                    MarketTimestamp{}).value();
    }

    constexpr bool has_holding(const Position& position, const PositionSide side,
                               const std::uint64_t units) noexcept {
        return position.instrument_id() == instrument && position.side() == side &&
               position.quantity().scaled_units() == units;
    }

    constexpr bool grows_and_closes_a_long_position(const std::uint64_t unit) {
        Position position{instrument};
        return has_holding(position, PositionSide::Flat, 0) &&
               position.apply_fill(execution(ExecutionId{1}, OrderSide::Buy, 100 * unit)) &&
               has_holding(position, PositionSide::Long, 100) &&
               position.apply_fill(execution(ExecutionId{2}, OrderSide::Buy, 20 * unit)) &&
               has_holding(position, PositionSide::Long, 120) &&
               position.apply_fill(execution(ExecutionId{3}, OrderSide::Sell, 40 * unit)) &&
               has_holding(position, PositionSide::Long, 80) &&
               position.apply_fill(execution(ExecutionId{4}, OrderSide::Sell, 80 * unit)) &&
               has_holding(position, PositionSide::Flat, 0);
    }

    constexpr bool reduces_and_reverses_positions(const std::uint64_t unit) {
        Position position{instrument};
        return position.apply_fill(execution(ExecutionId{1}, OrderSide::Sell, 100 * unit)) &&
               has_holding(position, PositionSide::Short, 100) &&
               position.apply_fill(execution(ExecutionId{2}, OrderSide::Buy, 40 * unit)) &&
               has_holding(position, PositionSide::Short, 60) &&
               position.apply_fill(execution(ExecutionId{3}, OrderSide::Buy, 75 * unit)) &&
               has_holding(position, PositionSide::Long, 15) &&
               position.apply_fill(execution(ExecutionId{4}, OrderSide::Sell, 20 * unit)) &&
               has_holding(position, PositionSide::Short, 5) &&
               position.apply_fill(execution(ExecutionId{5}, OrderSide::Buy, 5 * unit)) &&
               has_holding(position, PositionSide::Flat, 0);
    }

    constexpr bool rejects_invalid_fills(const std::uint64_t unit) {
        Position position{instrument};
        if (!position.apply_fill(execution(ExecutionId{1}, OrderSide::Buy, 100 * unit))) {
            return false;
        }
        const auto wrong_instrument = position.apply_fill(
            execution(ExecutionId{2}, OrderSide::Sell, unit, InstrumentId{43}));
        if (wrong_instrument || wrong_instrument.error() != PositionError::InstrumentMismatch ||
            !has_holding(position, PositionSide::Long, 100)) {
            return false;
        }
        const auto invalid_side = position.apply_fill(
            execution(ExecutionId{3}, static_cast<OrderSide>(2), unit));
        return !invalid_side && invalid_side.error() == PositionError::InvalidOrderSide &&
               has_holding(position, PositionSide::Long, 100);
    }

    constexpr bool checks_the_unsigned_limit(const OrderSide trade_side, const PositionSide side,
                                             const std::uint64_t unit) {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        Position position{instrument};
        if (!position.apply_fill(execution(ExecutionId{1}, trade_side, maximum - 1)) ||
            !position.apply_fill(execution(ExecutionId{2}, trade_side, unit)) ||
            !has_holding(position, side, maximum)) {
            return false;
        }
        const auto overflow = position.apply_fill(execution(ExecutionId{3}, trade_side, unit));
        return !overflow && overflow.error() == PositionError::QuantityOverflow &&
               has_holding(position, side, maximum);
    }

    static_assert(grows_and_closes_a_long_position(1));
    static_assert(reduces_and_reverses_positions(1));
    static_assert(rejects_invalid_fills(1));
    static_assert(checks_the_unsigned_limit(OrderSide::Buy, PositionSide::Long, 1));
    static_assert(checks_the_unsigned_limit(OrderSide::Sell, PositionSide::Short, 1));
    static_assert(!std::is_default_constructible_v<Position>);

}  // namespace

int main() {
    // Keep fill quantities dependent on a runtime read in optimized builds.
    const volatile std::uint64_t runtime_unit = 1;
    const std::uint64_t unit = runtime_unit;
    if (!grows_and_closes_a_long_position(unit) || !reduces_and_reverses_positions(unit)) {
        std::fputs("Position transition produced an unexpected holding\n", stderr);
        return 1;
    }
    if (!rejects_invalid_fills(unit) ||
        !checks_the_unsigned_limit(OrderSide::Buy, PositionSide::Long, unit) ||
        !checks_the_unsigned_limit(OrderSide::Sell, PositionSide::Short, unit)) {
        std::fputs("Rejected fill did not preserve the position\n", stderr);
        return 1;
    }
}
