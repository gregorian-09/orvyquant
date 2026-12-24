#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/depth_accounting_replay.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <print>
#include <span>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr DepthBookKey book{.instrument_id = InstrumentId{42},
                                .book_id = BookId{7}};
    constexpr CurrencyId usd{1};
    constexpr OrderGroupId bracket_id{19};
    constexpr MarketTimestamp setup_time{0ns};
    constexpr MarketTimestamp entry_time{1s};
    constexpr MarketTimestamp exit_time{2s};
    constexpr MarketTimestamp stop_time{3s};

    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    constexpr Price price(const std::int64_t units) {
        return test_support::must_have_value(Price::from_scaled_units(units));
    }

    constexpr ReplayEvent depth_event(const DepthSnapshotView snapshot,
                                      const MarketTimestamp time) {
        return test_support::must_have_value(ReplayEvent::from_payload(
                DepthFrame{.observation = snapshot, .timestamp = time, .book = book},
                time));
    }

    constexpr ReplayEvent market_event(const MarketTimestamp time) {
        return test_support::must_have_value(ReplayEvent::from_payload(
                ReplayPayload{MarketEvent{.timestamp = time,
                                          .price = price(10'000),
                                          .instrument_id = book.instrument_id}},
                time));
    }

    constexpr OrderSubmissionId key(const std::uint64_t sequence) {
        return {.sequence = sequence, .submitter = OrderSubmitterId{1}};
    }

    const auto route = [](const WorkingOrder &) noexcept -> std::optional<BookId> {
        return book.book_id;
    };

    const auto replenishment = ResetDepthReplenishment{};

    /**
     * @brief Sweeps entry liquidity, then activates and executes bracket exits on
     * later depth.
     *
     * The parent is submitted before any depth snapshot arrives. The first
     * snapshot fills only 40 of its 100-unit limit order. Its exits remain
     * contingent for that frame and expose only those 40 units afterward.
     * Later snapshots supply target and stop liquidity separately. The first
     * exit cancels the parent's remainder and both exits close the position.
     */
    [[nodiscard]] bool bracket_children_wait_for_a_later_depth_observation() {
        constexpr std::array first_bids{
                DepthLevel{.price = price(9'900), .displayed_size = quantity(100)}};
        constexpr std::array first_asks{
                DepthLevel{.price = price(10'000), .displayed_size = quantity(40)}};
        constexpr std::array second_bids{
                DepthLevel{.price = price(10'200), .displayed_size = quantity(20)}};
        constexpr std::array second_asks{
                DepthLevel{.price = price(10'300), .displayed_size = quantity(100)}};
        constexpr std::array third_bids{
                DepthLevel{.price = price(9'800), .displayed_size = quantity(20)}};
        constexpr std::array third_asks{
                DepthLevel{.price = price(10'300), .displayed_size = quantity(100)}};
        const auto first_snapshot =
                DepthSnapshotView{.bids = first_bids, .asks = first_asks};
        const auto second_snapshot =
                DepthSnapshotView{.bids = second_bids, .asks = second_asks};
        const auto third_snapshot =
                DepthSnapshotView{.bids = third_bids, .asks = third_asks};
        const std::array feed{
                market_event(setup_time),
                depth_event(first_snapshot, entry_time),
                depth_event(second_snapshot, exit_time),
                depth_event(third_snapshot, stop_time),
        };
        constexpr auto zero_cash =
                test_support::must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto opening_cash = test_support::must_have_value(
                Money::from_scaled_units(usd, 100'000'000, 2));
        const auto parent = test_support::must_have_value(OrderRequest::limit(
                book.instrument_id, OrderSide::Buy, quantity(100), price(10'000)));
        const auto target =
                test_support::must_have_value(
                        OrderRequest::limit(book.instrument_id, OrderSide::Sell,
                                            quantity(100), price(10'200)))
                        .with_reduce_only();
        const auto stop = test_support::must_have_value(
                                  OrderRequest::limit(book.instrument_id, OrderSide::Sell,
                                                      quantity(100), price(9'800)))
                                  .with_reduce_only();
        const BracketDefinition bracket{bracket_id, OrderId{1}, key(2),
                                        target, key(3), stop};

        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        FlatPerOrderFeeModel fees{zero_cash, FeeCategoryId{1}};
        const auto cash_model = [zero_cash](const Fill &fill, const WorkingOrder &,
                                            const WorkingOrder &) {
            return CashPosting{.amount = zero_cash,
                               .source = fill.execution_id(),
                               .posting_time = fill.executed_at()};
        };
        std::array<std::uint64_t, 3> filled{};
        bool linked = false;
        bool exits_hidden_until_acknowledgement = false;
        bool first_exit_acknowledged = false;
        bool second_exit_acknowledged = false;
        bool activated_capacity_visible = false;
        std::size_t closures = 0;
        const auto result = replay_with_depth_accounting(
                feed, route, replenishment, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && timing->kind == OrderReportKind::Acknowledgement &&
                            update->status() == OrderStatus::Contingent &&
                            update->order_id()) {
                            const auto visible = context.order(*update->order_id());
                            if (update->order_id() == OrderId{2}) {
                                first_exit_acknowledged =
                                        visible && visible->status() == OrderStatus::Contingent;
                            } else if (update->order_id() == OrderId{3}) {
                                second_exit_acknowledged =
                                        visible && visible->status() == OrderStatus::Contingent;
                            }
                        }
                        if (update->closure_reason() == OrderClosureReason::OcoGroup) {
                            ++closures;
                        }
                        return;
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        const auto index = static_cast<std::size_t>(
                                static_cast<std::uint64_t>(fill->order_id()) - 1);
                        if (index < filled.size()) {
                            filled.at(index) += fill->quantity().scaled_units();
                        }
                    }
                    if (event.available_at() == setup_time &&
                        std::holds_alternative<MarketEvent>(event.payload())) {
                        const auto accepted = context.submit(key(1), parent);
                        const auto created =
                                accepted && accepted.value().order_id == OrderId{1}
                                        ? context.create_bracket(bracket)
                                        : Result<void, OrderBracketError>::failure(
                                                  OrderBracketIssue::InvalidParent);
                        const auto first = context.order(OrderId{2});
                        const auto second = context.order(OrderId{3});
                        linked = accepted && created;
                        exits_hidden_until_acknowledgement = !first && !second;
                    }
                    if (event.available_at() == entry_time &&
                        std::holds_alternative<DepthFrame>(event.payload())) {
                        const auto target_order = context.order(OrderId{2});
                        const auto stop_order = context.order(OrderId{3});
                        activated_capacity_visible =
                                target_order && stop_order &&
                                target_order->status() == OrderStatus::Working &&
                                stop_order->status() == OrderStatus::Working &&
                                target_order->open_quantity() == quantity(40) &&
                                stop_order->open_quantity() == quantity(40);
                    }
                });
        const auto position = ledger.position(book.instrument_id);
        const bool success = result && linked && exits_hidden_until_acknowledgement &&
                             first_exit_acknowledged && second_exit_acknowledged &&
                             activated_capacity_visible && filled[0] == 40 &&
                             filled[1] == 20 && filled[2] == 20 && closures == 3 &&
                             position && position->side() == PositionSide::Flat &&
                             position->quantity().scaled_units() == 0;
        if (!success) {
            std::println(stderr,
                         "state result={} link={} contingent={} active={} "
                         "fills={},{},{} closures={} pos={} side={} qty={}",
                         result.has_value(), linked, exits_hidden_until_acknowledgement,
                         activated_capacity_visible, filled[0], filled[1], filled[2],
                         closures, position.has_value(),
                         position ? static_cast<unsigned>(position->side()) : 0U,
                         position ? position->quantity().scaled_units() : 0);
        }
        return success;
    }

    /**
     * @brief Prevents an order created by a depth callback from consuming that
     * frame.
     *
     * The strategy submits after seeing the first snapshot, so only the next
     * delivered frame may provide liquidity. The fill report must retain that
     * later frame's timestamp and price.
     */
    [[nodiscard]] bool depth_callback_orders_wait_for_the_next_frame() {
        constexpr MarketTimestamp first_time{4s};
        constexpr MarketTimestamp next_time{5s};
        constexpr std::array bids{
                DepthLevel{.price = price(9'900), .displayed_size = quantity(100)}};
        constexpr std::array asks{
                DepthLevel{.price = price(10'000), .displayed_size = quantity(40)}};
        const auto snapshot = DepthSnapshotView{.bids = bids, .asks = asks};
        const std::array feed{
                depth_event(snapshot, first_time),
                depth_event(snapshot, next_time),
        };
        constexpr auto zero_cash =
                test_support::must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto opening_cash = test_support::must_have_value(
                Money::from_scaled_units(usd, 100'000'000, 2));
        constexpr auto request = test_support::must_have_value(
                OrderRequest::market(book.instrument_id, OrderSide::Buy, quantity(3)));
        constexpr auto unsupported_fok = test_support::must_have_value(
                OrderRequest::market(book.instrument_id, OrderSide::Buy, quantity(3),
                                     OrderValidity::fill_or_kill()));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        FlatPerOrderFeeModel fees{zero_cash, FeeCategoryId{1}};
        const auto cash_model = [zero_cash](const Fill &fill, const WorkingOrder &,
                                            const WorkingOrder &) {
            return CashPosting{.amount = zero_cash,
                               .source = fill.execution_id(),
                               .posting_time = fill.executed_at()};
        };
        bool submitted = false;
        bool fok_rejected_before_id = false;
        bool no_fill_on_first_frame = true;
        std::size_t fill_count = 0;
        const auto replayed = replay_with_depth_accounting(
                feed, route, replenishment, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fill_count;
                        no_fill_on_first_frame &= fill->executed_at() == next_time &&
                                                  fill->quantity() == quantity(3) &&
                                                  fill->price() == price(10'000);
                    }
                    if (const auto *frame = std::get_if<DepthFrame>(&event.payload());
                        frame && event.available_at() == first_time) {
                        const auto rejected = context.submit(key(9), unsupported_fok);
                        fok_rejected_before_id =
                                !rejected &&
                                std::get_if<OrderSubmissionError>(&rejected.error()) != nullptr &&
                                std::get<OrderSubmissionError>(rejected.error()) == OrderSubmissionError::UnsupportedTimeInForce;
                        const auto receipt = context.submit(key(10), request);
                        const auto order = receipt && receipt.value().order_id
                                                   ? context.order(*receipt.value().order_id)
                                                   : std::nullopt;
                        submitted = receipt && receipt.value().order_id == OrderId{1} &&
                                    !order;
                    }
                });
        const auto position = ledger.position(book.instrument_id);
        return replayed && submitted && fok_rejected_before_id &&
               no_fill_on_first_frame && fill_count == 1 && position &&
               position->side() == PositionSide::Long &&
               position->quantity() == quantity(3);
    }

    /**
     * @brief Attempts an IOC once at the next book frame and cancels its remainder.
     *
     * The order is submitted after the first frame, so that frame is ineligible.
     * The next frame has 40 units for a 50-unit IOC; replay reports the partial
     * fill and then a terminal cancellation with no open remainder.
     */
    [[nodiscard]] bool depth_ioc_uses_one_attempt_and_cancels_remainder() {
        constexpr MarketTimestamp first_time{6s};
        constexpr MarketTimestamp next_time{7s};
        constexpr std::array bids{
                DepthLevel{.price = price(9'900), .displayed_size = quantity(100)}};
        constexpr std::array asks{
                DepthLevel{.price = price(10'000), .displayed_size = quantity(40)}};
        const auto snapshot = DepthSnapshotView{.bids = bids, .asks = asks};
        const std::array feed{
                depth_event(snapshot, first_time),
                depth_event(snapshot, next_time),
        };
        constexpr auto zero_cash =
                test_support::must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto opening_cash = test_support::must_have_value(
                Money::from_scaled_units(usd, 100'000'000, 2));
        constexpr auto request = test_support::must_have_value(
                OrderRequest::market(book.instrument_id, OrderSide::Buy, quantity(50),
                                     OrderValidity::immediate_or_cancel()));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        FlatPerOrderFeeModel fees{zero_cash, FeeCategoryId{1}};
        const auto cash_model = [zero_cash](const Fill &fill, const WorkingOrder &,
                                            const WorkingOrder &) {
            return CashPosting{.amount = zero_cash,
                               .source = fill.execution_id(),
                               .posting_time = fill.executed_at()};
        };
        bool submitted = false;
        bool no_early_fill = true;
        bool canceled_remainder = false;
        std::uint64_t filled = 0;
        const auto replayed = replay_with_depth_accounting(
                feed, route, replenishment, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        filled += fill->quantity().scaled_units();
                        no_early_fill &= fill->executed_at() == next_time;
                    }
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        update && update->order_id() == OrderId{1}) {
                        canceled_remainder =
                                update->status() == OrderStatus::Canceled &&
                                update->closure_reason() == OrderClosureReason::TimeInForce &&
                                update->filled_quantity() == quantity(40) &&
                                update->open_quantity() == quantity(0);
                    }
                    if (const auto *frame = std::get_if<DepthFrame>(&event.payload());
                        frame && event.available_at() == first_time) {
                        const auto receipt = context.submit(key(11), request);
                        submitted = receipt && receipt.value().order_id == OrderId{1};
                    }
                });
        const auto position = ledger.position(book.instrument_id);
        return replayed && submitted && no_early_fill && filled == 40 &&
               canceled_remainder && position &&
               position->side() == PositionSide::Long &&
               position->quantity() == quantity(40);
    }

} // namespace

int main() try {
    if (!bracket_children_wait_for_a_later_depth_observation()) {
        std::println(stderr, "Depth bracket replay failed: same-frame activation "
                             "or shared OCO execution");
        return 1;
    }
    if (!depth_callback_orders_wait_for_the_next_frame()) {
        std::println(stderr, "Depth replay used a just-observed frame to fill a "
                             "callback-created order");
        return 1;
    }
    if (!depth_ioc_uses_one_attempt_and_cancels_remainder()) {
        std::println(
                stderr,
                "Depth replay did not enforce IOC one-attempt partial-fill semantics");
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
