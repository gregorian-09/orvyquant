#ifndef ORVYQUANT_DOMAIN_DEPTH_SWEEP_HPP
#define ORVYQUANT_DOMAIN_DEPTH_SWEEP_HPP

#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/depth_level_liquidity.hpp"
#include "orvyquant/domain/headers/market_data/depth_frame.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace orvyquant {

    /// Borrows the visible levels of the selected execution book.
    struct DepthSweepBookView {
        DepthSnapshotView depth; ///< Historical levels in best-price-first order.
        DepthBookKey key;        ///< Instrument and selected book.
    };

    /// Proposed execution at one historical price in the instrument's units.
    struct DepthFillProposal {
        Price price;       ///< Proposed execution price.
        Quantity quantity; ///< Positive proposed execution quantity.
    };

    /// Proposed fills in matching order and the quantity that remains open.
    struct DepthSweepPlan {
        std::span<const DepthFillProposal> fills; ///< Borrows the written prefix of the output buffer.
        Quantity unfilled;                        ///< Open quantity left after the proposals.
    };

    /// Why a depth sweep could not produce a complete plan.
    enum class DepthSweepError : std::uint8_t {
        InstrumentMismatch, ///< The selected book belongs to a different instrument.
        InvalidOrderSide,   ///< The order side is neither buy nor sell.
        LiquidityMismatch,  ///< The liquidity state has a different displayed size than the level.
        OutputTooSmall,     ///< More executable levels were found than the output can hold.
        StopNotTriggered,   ///< A conditional order has not yet activated.
        QuantityUnderflow,  ///< The planned quantity could not be subtracted from the open amount.
    };

    /**
     * @brief Plans a sweep of the currently visible asks for a buy or bids for a sell.
     * @tparam Lookup Read-only callable that resolves simulated liquidity at one level.
     * @param order Working order. Only its open quantity is eligible.
     * @param book Selected book. Supply a validated, best-first snapshot of its visible levels.
     * @param lookup Receives the book key, consumed side, and observed level. Return
     *               liquidity from that same book state, using the observed size and
     *               zero consumption for a level with no simulated fills. Keep replay
     *               state and input storage unchanged throughout the call.
     * @param output Caller-owned scratch space for one proposal per executed level.
     *               Space for the selected side's depth is sufficient. On failure or
     *               a lookup exception, a prefix may have been written to this buffer.
     * @return A plan borrowing the written prefix until the buffer is reused, or
     *         an error in `DepthSweepError`. Lookup exceptions propagate.
     *
     * A limit price is inclusive. Unavailable levels are skipped. The planner
     * stops when the order is satisfied or the next price exceeds its limit.
     * It leaves the order, the historical book, and consumed liquidity intact.
     * The caller determines time and quote eligibility before planning and
     * commits each proposal against its source state before consuming liquidity.
     */
    template <DepthSweepLiquidityLookup Lookup>
    [[nodiscard]] constexpr Result<DepthSweepPlan, DepthSweepError> plan_depth_sweep(
            const WorkingOrder &order, const DepthSweepBookView &book,
            Lookup &&lookup, // NOLINT(cppcoreguidelines-missing-std-forward): one stateful lookup is reused for every level.
            const std::span<DepthFillProposal> output) {
        using Outcome = Result<DepthSweepPlan, DepthSweepError>;
        const auto request = order.request();
        if (request.is_stop() && !order.is_triggered()) {
            return Outcome::failure(DepthSweepError::StopNotTriggered);
        }
        if (request.instrument_id() != book.key.instrument_id) {
            return Outcome::failure(DepthSweepError::InstrumentMismatch);
        }
        const auto direction = request.side();
        if (direction != OrderSide::Buy && direction != OrderSide::Sell) {
            return Outcome::failure(DepthSweepError::InvalidOrderSide);
        }

        const bool buying = direction == OrderSide::Buy;
        const auto side = buying ? BookSide::Ask : BookSide::Bid;
        const auto levels = buying ? book.depth.asks : book.depth.bids;
        const auto limit = request.limit_price();
        auto remaining = order.open_quantity();
        std::size_t count = 0;
        for (const auto &level : levels) {
            const auto price = level.price.scaled_units();
            if (remaining.scaled_units() == 0 ||
                (limit && (buying ? price > limit->scaled_units() : price < limit->scaled_units()))) {
                break;
            }

            const auto liquidity = lookup(book.key, side, level);
            if (liquidity.displayed().scaled_units() != level.displayed_size.scaled_units()) {
                return Outcome::failure(DepthSweepError::LiquidityMismatch);
            }
            const auto quantity = std::ranges::min(remaining, liquidity.available(), {}, &Quantity::scaled_units);
            if (quantity.scaled_units() == 0) {
                continue;
            }
            if (count == output.size()) {
                return Outcome::failure(DepthSweepError::OutputTooSmall);
            }
            output[count++] = {.price = level.price, .quantity = quantity};
            const auto unfilled = remaining.checked_subtract(quantity);
            if (!unfilled) {
                return Outcome::failure(DepthSweepError::QuantityUnderflow);
            }
            remaining = *unfilled;
        }
        return Outcome::success(DepthSweepPlan{.fills = output.first(count), .unfilled = remaining});
    }

    static_assert(sizeof(DepthSweepBookView) <= 40);
    static_assert(sizeof(DepthFillProposal) <= 16);
    static_assert(sizeof(DepthSweepPlan) <= 24);
    static_assert(std::is_trivially_copyable_v<DepthSweepBookView>);
    static_assert(std::is_trivially_copyable_v<DepthFillProposal>);
    static_assert(std::is_trivially_copyable_v<DepthSweepPlan>);

} // namespace orvyquant

#endif
