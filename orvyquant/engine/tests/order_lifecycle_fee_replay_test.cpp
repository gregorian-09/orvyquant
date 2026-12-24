#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr CurrencyId usd{1};
    constexpr InstrumentId stock{19};
    constexpr FeeCategoryId fees{1};
    constexpr MarketTimestamp start{100s};
    constexpr MarketTimestamp deadline{101s};
    constexpr OrderSubmitterId strategy_id{1};
    constexpr auto quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }
    constexpr auto key(const std::uint64_t sequence) {
        return OrderSubmissionId{.sequence = sequence, .submitter = strategy_id};
    }
    constexpr auto cancel_key(const std::uint64_t sequence) {
        return OrderCancelRequestId{.sequence = sequence, .submitter = strategy_id};
    }
    constexpr auto amount(const std::int64_t units) {
        return test_support::must_have_value(Money::from_scaled_units(usd, units, 2));
    }

    constexpr ReplayEvent bar(const MarketTimestamp at) {
        const auto interval =
                test_support::must_have_value(BarInterval::from_bounds(at - 1s, at));
        const auto price =
                test_support::must_have_value(Price::from_scaled_units(10'000));
        const auto observation = test_support::must_have_value(
                BarEvent::from_observation(stock, interval, at,
                                           OhlcBar{.open = price,
                                                   .high = price,
                                                   .low = price,
                                                   .close = price,
                                                   .volume = {}}));
        return test_support::must_have_value(
                ReplayEvent::from_payload(observation, at));
    }

    constexpr ReplayEvent trade_print(const MarketTimestamp at,
                                      const Quantity size) {
        const auto print = TradePrintEvent{
                .trade = {.price = test_support::must_have_value(
                                  Price::from_scaled_units(10'000)),
                          .size = size},
                .timestamp = at,
                .instrument_id = stock,
        };
        return test_support::must_have_value(ReplayEvent::from_payload(print, at));
    }

    constexpr ReplayEvent bar_open(const MarketTimestamp at) {
        const auto opening = BarOpenEvent{
                .starts_at = at,
                .price = test_support::must_have_value(Price::from_scaled_units(10'000)),
                .instrument_id = stock,
        };
        return test_support::must_have_value(ReplayEvent::from_payload(opening, at));
    }

    struct LifecycleFeeModel {
        struct Proposal {
            std::optional<FeePosting> fee;

            [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
                return fee ? std::span<const FeePosting>{&*fee, 1}
                           : std::span<const FeePosting>{};
            }
        };

        std::int64_t accepted_units{100};
        std::int64_t trigger_units{75};
        std::int64_t expiry_units{300};
        std::size_t committed{};
        mutable std::size_t run_end_events{};

        [[nodiscard]] static Proposal
        prepare([[maybe_unused]] const FeeModelEvent &event) {
            return {};
        }

        [[nodiscard]] Proposal
        prepare_lifecycle(const OrderLifecycleFeeEvent &event) const {
            std::int64_t units = 0;
            switch (event.id.kind) {
            case OrderLifecycleFeeKind::Accepted:
                units = accepted_units;
                break;
            case OrderLifecycleFeeKind::Rejected:
                units = 50;
                break;
            case OrderLifecycleFeeKind::Triggered:
                units = trigger_units;
                break;
            case OrderLifecycleFeeKind::CancellationRequested:
                units = 80;
                break;
            case OrderLifecycleFeeKind::CancellationEffective:
                units =
                        event.closure_reason == OrderClosureReason::Replacement ? 200 : 150;
                break;
            case OrderLifecycleFeeKind::Expired:
                units = expiry_units;
                break;
            case OrderLifecycleFeeKind::RunEnded:
                ++run_end_events;
                break;
            case OrderLifecycleFeeKind::Replaced:
                units = 400;
                break;
            }
            if (units == 0) {
                return {};
            }
            const auto attribution =
                    event.id.order_id
                            ? std::variant<OrderId, OrderSubmissionId>{*event.id.order_id}
                            : std::variant<OrderId, OrderSubmissionId>{
                                      std::get<OrderSubmissionId>(event.id.source)};
            return Proposal{FeePosting{.amount = amount(units),
                                       .posting_time = event.effective_at,
                                       .attribution = attribution,
                                       .category_id = fees}};
        }

        void commit(
                Proposal &&
                        proposal) noexcept { // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved):
                                             // fixture records the commit without
                                             // inspecting the proposal.
            static_cast<void>(proposal);
            ++committed;
        }
    };

    struct ZeroCashModel {
        [[nodiscard]] CashPosting operator()(
                const Fill &fill, [[maybe_unused]] const WorkingOrder &before, // NOLINT(bugprone-easily-swappable-parameters): snapshots have distinct before/after roles.
                [[maybe_unused]] const WorkingOrder &after) const noexcept {
            return {.amount = amount(0),
                    .source = fill.execution_id(),
                    .posting_time = fill.executed_at()};
        }
    };

    auto execution_policy() {
        return test_support::must_have_value(
                NextTradePrintPolicy::create(TradePrintLimitRule::TouchOrBetter,
                                             UnknownTradeSizeRule::WaitForKnownSize));
    }

    bool cash_is(const PortfolioLedger &ledger, const std::int64_t units) {
        const auto current = ledger.cash(usd);
        return current && current->scaled_units() == units &&
               current->decimal_places() == 2;
    }

    /**
     * @brief Applies acceptance and rejection fees exactly once, including on an
     * exact rejected retry.
     * @return True when both fees post at their transitions and retries do not
     * repeat either fee.
     */
    bool acceptance_and_rejection_fees() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(amount(10'000))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        bool valid = true;
        constexpr std::array events{bar(start)};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto request = test_support::must_have_value(
                            OrderRequest::market(stock, OrderSide::Buy, quantity(2)));
                    const auto accepted = context.submit(key(1), request);
                    const auto accepted_retry = context.submit(key(1), request);
                    const auto rejected =
                            context.submit_oco_member(OrderGroupId{9}, key(2), request);
                    const auto rejected_retry =
                            context.submit_oco_member(OrderGroupId{9}, key(2), request);
                    valid =
                            valid && accepted &&
                            test_support::must_have_value(accepted).is_new &&
                            test_support::must_have_value(accepted).order_id == OrderId{1} &&
                            accepted_retry &&
                            !test_support::must_have_value(accepted_retry).is_new &&
                            !rejected &&
                            std::get_if<OrderSubmissionError>(&rejected.error()) != nullptr &&
                            std::get<OrderSubmissionError>(rejected.error()) == OrderSubmissionError::UnknownOrderGroup &&
                            !rejected_retry &&
                            std::get_if<OrderSubmissionError>(&rejected_retry.error()) != nullptr &&
                            std::get<OrderSubmissionError>(rejected_retry.error()) ==
                                    std::get<OrderSubmissionError>(rejected.error()) &&
                            cash_is(ledger, 9'850) && context.cash(usd) == ledger.cash(usd);
                });
        return replayed && valid && fee_model.committed == 3 &&
               fee_model.run_end_events == 1 && cash_is(ledger, 9'850);
    }

    /**
     * @brief Commits cancellation fees with the terminal order state and retry
     * record.
     * @return True when cancellation reports and exact retries do not charge twice.
     */
    bool cancellation_fee_is_transactional() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(amount(10'000))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        bool valid = true;
        bool cancellation_visible = false;
        bool acceptance_ack_visible = false;
        constexpr std::array events{bar(start)};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        if (update != nullptr && update->order_id() == OrderId{1}) {
                            const auto state = context.order(OrderId{1});
                            acceptance_ack_visible =
                                    state && state->status() == OrderStatus::Working;
                        }
                        return;
                    }
                    if (const auto *report = std::get_if<OrderCancelReport>(&event.payload())) {
                        const auto state = context.order(report->order_id());
                        cancellation_visible =
                                report->result() == OrderCancelResult::Canceled && state &&
                                state->status() == OrderStatus::Canceled;
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto request = test_support::must_have_value(
                            OrderRequest::market(stock, OrderSide::Buy, quantity(2)));
                    const auto accepted = context.submit(key(1), request);
                    const auto id = accepted
                                            ? test_support::must_have_value(accepted).order_id
                                            : std::nullopt;
                    if (!id) {
                        valid = false;
                        return;
                    }
                    const auto canceled = context.cancel(cancel_key(1), *id);
                    const auto retry = context.cancel(cancel_key(1), *id);
                    const auto state = context.order(*id);
                    valid = valid && canceled &&
                            test_support::must_have_value(canceled).result ==
                                    OrderCancelResult::Canceled &&
                            retry && !test_support::must_have_value(retry).is_new && !state &&
                            cash_is(ledger, 9'670);
                });
        return replayed && valid && acceptance_ack_visible && cancellation_visible &&
               fee_model.committed == 3 &&
               cash_is(ledger, 9'670);
    }

    /**
     * @brief Applies the expiry fee before strategy sees the deadline event.
     * @return True when acceptance and inclusive GTD expiry each commit one fee.
     */
    bool expiry_fee_is_applied_at_effective_time() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(amount(10'000))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        bool valid = true;
        constexpr auto request = test_support::must_have_value(OrderRequest::limit(
                stock, OrderSide::Buy, quantity(2),
                test_support::must_have_value(Price::from_scaled_units(9'900)),
                OrderValidity::good_till_date(deadline)));
        constexpr std::array events{bar(start), bar(deadline)};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (const auto *observed = std::get_if<BarEvent>(&event.payload());
                        observed != nullptr && observed->available_at() == start) {
                        const auto accepted = context.submit(key(1), request);
                        valid =
                                valid && accepted &&
                                test_support::must_have_value(accepted).order_id == OrderId{1};
                    } else if (const auto *observed =
                                       std::get_if<BarEvent>(&event.payload());
                               observed != nullptr &&
                               observed->available_at() == deadline) {
                        const auto state = context.order(OrderId{1});
                        valid = valid && state && state->status() == OrderStatus::Expired &&
                                state->closure_reason() == OrderClosureReason::TimeInForce &&
                                cash_is(ledger, 9'600);
                    }
                });
        return replayed && valid && fee_model.committed == 2 &&
               cash_is(ledger, 9'600);
    }

    /**
     * @brief Keeps an expiring order and its report uncommitted when its fee
     * overflows cash.
     * @return True when cash and fee-model state remain at their pre-expiry values.
     */
    bool expiry_fee_overflow_rolls_back_closure() {
        PortfolioLedger ledger;
        constexpr auto opening_units = std::numeric_limits<std::int64_t>::max() - 100;
        if (!ledger.open_cash_balance(amount(opening_units))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        fee_model.accepted_units = 0;
        fee_model.expiry_units = -200;
        bool accepted = false;
        std::size_t expiry_reports = 0;
        constexpr auto request = test_support::must_have_value(OrderRequest::limit(
                stock, OrderSide::Buy, quantity(1),
                test_support::must_have_value(Price::from_scaled_units(9'000)),
                OrderValidity::good_till_date(deadline)));
        constexpr std::array events{bar(start), bar(deadline + 1s)};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (event.available_at() == start &&
                        std::holds_alternative<BarEvent>(event.payload())) {
                        const auto submitted = context.submit(key(25), request);
                        accepted =
                                submitted &&
                                test_support::must_have_value(submitted).order_id == OrderId{1};
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload());
                               update != nullptr &&
                               update->status() == OrderStatus::Expired) {
                        ++expiry_reports;
                    }
                });
        const bool cash_overflow =
                !replayed &&
                std::holds_alternative<TradePostingError>(replayed.error()) &&
                std::holds_alternative<CashBalanceError>(
                        std::get<TradePostingError>(replayed.error())) &&
                std::get<CashBalanceError>(std::get<TradePostingError>(
                        replayed.error())) == CashBalanceError::AmountOutOfRange;
        return accepted && cash_overflow && expiry_reports == 0 &&
               fee_model.committed == 1 && fee_model.run_end_events == 0 &&
               cash_is(ledger, opening_units);
    }

    /**
     * @brief Distinguishes replacement cancellation from an ordinary cancel and
     * charges its new order.
     * @return True when cancel and replacement fees commit with the sequential
     * replacement flow.
     */
    bool replacement_has_ordered_lifecycle_fees() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(amount(10'000))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        bool valid = true;
        std::optional<OrderId> original_id;
        std::optional<OrderId> replacement_id;
        bool cancellation_visible = false;
        bool replacement_ack_visible = false;
        constexpr std::array events{bar(start)};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        if (update != nullptr && replacement_id &&
                            update->order_id() == replacement_id) {
                            const auto visible = context.order(*replacement_id);
                            replacement_ack_visible =
                                    visible && visible->status() == OrderStatus::Working;
                        }
                        return;
                    }
                    if (const auto *report = std::get_if<OrderCancelReport>(&event.payload())) {
                        if (original_id && report->order_id() == original_id) {
                            const auto visible = context.order(*original_id);
                            cancellation_visible =
                                    visible && visible->status() == OrderStatus::Canceled &&
                                    visible->closure_reason() == OrderClosureReason::Replacement;
                        }
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto request = test_support::must_have_value(OrderRequest::limit(
                            stock, OrderSide::Buy, quantity(2),
                            test_support::must_have_value(Price::from_scaled_units(9'900))));
                    const auto accepted = context.submit(key(1), request);
                    const auto id = accepted
                                            ? test_support::must_have_value(accepted).order_id
                                            : std::nullopt;
                    if (!id) {
                        valid = false;
                        return;
                    }
                    original_id = id;
                    const auto replaced =
                            context.replace(cancel_key(1), key(2), *id,
                                            test_support::must_have_value(OrderRequest::limit(
                                                    stock, OrderSide::Buy, quantity(3),
                                                    test_support::must_have_value(
                                                            Price::from_scaled_units(9'800)))));
                    if (replaced && test_support::must_have_value(replaced).replacement) {
                        replacement_id =
                                test_support::must_have_value(replaced).replacement->order_id;
                    }
                    const auto old_state = context.order(*id);
                    const auto new_state = replacement_id ? context.order(*replacement_id)
                                                          : std::nullopt;
                    valid =
                            valid && replaced &&
                            test_support::must_have_value(replaced).replacement &&
                            test_support::must_have_value(replaced).replacement->order_id ==
                                    OrderId{2} &&
                            !old_state && !new_state &&
                            cash_is(ledger, 9'220);
                });
        const bool success = replayed && valid && fee_model.committed == 5 &&
                             fee_model.run_end_events == 1 && cash_is(ledger, 9'220) &&
                             cancellation_visible && replacement_ack_visible;
        return success;
    }

    /**
     * @brief Makes bracket child admission and both acceptance fees one
     * transaction.
     * @return True when a two-child fee overflow rolls back both IDs and a
     * corrected retry commits.
     */
    bool bracket_child_acceptance_fees_are_atomic() {
        PortfolioLedger ledger;
        constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
        if (!ledger.open_cash_balance(amount(minimum + 250))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        bool valid = true;
        bool first_ack_visible = false;
        bool second_ack_visible = false;
        constexpr auto parent_request =
                test_support::must_have_value(OrderRequest::limit(
                        stock, OrderSide::Buy, quantity(2),
                        test_support::must_have_value(Price::from_scaled_units(9'000))));
        constexpr auto first_exit =
                test_support::must_have_value(
                        OrderRequest::limit(
                                stock, OrderSide::Sell, quantity(2),
                                test_support::must_have_value(Price::from_scaled_units(11'000))))
                        .with_reduce_only();
        constexpr auto second_exit =
                test_support::must_have_value(
                        OrderRequest::limit(
                                stock, OrderSide::Sell, quantity(2),
                                test_support::must_have_value(Price::from_scaled_units(12'000))))
                        .with_reduce_only();
        constexpr BracketDefinition bracket{
                OrderGroupId{77}, OrderId{1}, key(2), first_exit, key(3), second_exit};
        constexpr std::array events{bar(start)};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        if (update != nullptr && update->order_id() == OrderId{2}) {
                            const auto visible = context.order(OrderId{2});
                            first_ack_visible =
                                    visible && visible->status() == OrderStatus::Contingent;
                        } else if (update != nullptr && update->order_id() == OrderId{3}) {
                            const auto visible = context.order(OrderId{3});
                            second_ack_visible =
                                    visible && visible->status() == OrderStatus::Contingent;
                        }
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto parent = context.submit(key(1), parent_request);
                    const auto failed = context.create_bracket(bracket);
                    const auto first_after_failure = context.order(OrderId{2});
                    const auto second_after_failure = context.order(OrderId{3});
                    valid = valid && parent &&
                            test_support::must_have_value(parent).order_id == OrderId{1} &&
                            !failed &&
                            std::holds_alternative<OrderSubmissionError>(failed.error()) &&
                            std::get<OrderSubmissionError>(failed.error()) ==
                                    OrderSubmissionError::LifecycleFeePostingFailed &&
                            !first_after_failure && !second_after_failure &&
                            cash_is(ledger, minimum + 150) && fee_model.committed == 1;

                    fee_model.accepted_units = 75;
                    const auto retried = context.create_bracket(bracket);
                    const auto first = context.order(OrderId{2});
                    const auto second = context.order(OrderId{3});
                    valid = valid && retried && !first && !second &&
                            cash_is(ledger, minimum) && fee_model.committed == 3;
                });
        return replayed && valid && fee_model.committed == 6 &&
               fee_model.run_end_events == 3 && cash_is(ledger, minimum) &&
               first_ack_visible && second_ack_visible;
    }

    /**
     * @brief Commits an OCO sibling cancellation fee with the fill that exhausts
     * shared capacity.
     * @return True when the fee, fill, both orders, and strategy-visible cash
     * advance together.
     */
    bool oco_sibling_cancellation_fee_is_atomic_with_fill() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(amount(10'000))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        bool valid = true;
        bool cancellation_reported = false;
        constexpr OrderGroupId group{28};
        constexpr OrderSubmissionId first_key{.sequence = 20,
                                              .submitter = strategy_id};
        constexpr OrderSubmissionId second_key{.sequence = 21,
                                               .submitter = strategy_id};
        constexpr auto first_request = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(1)));
        constexpr auto second_request = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(1)));
        constexpr OcoGroupDefinition definition{.id = group,
                                                .instrument_id = stock,
                                                .side = OrderSide::Buy,
                                                .maximum_fill = quantity(1),
                                                .reduce_only = false};
        constexpr std::array events{bar(start), trade_print(deadline, quantity(1))};
        const auto cash_model = ZeroCashModel{};
        const auto replayed = replay_with_accounting(
                events, policy, cash_model, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (event.available_at() == start &&
                        std::holds_alternative<BarEvent>(event.payload())) {
                        const auto declared = context.create_oco_group(definition);
                        const auto first =
                                context.submit_oco_member(group, first_key, first_request);
                        const auto second =
                                context.submit_oco_member(group, second_key, second_request);
                        valid =
                                valid && declared && first && second &&
                                test_support::must_have_value(first).order_id == OrderId{1} &&
                                test_support::must_have_value(second).order_id == OrderId{2} &&
                                cash_is(ledger, 9'800);
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        const auto sibling = context.order(OrderId{2});
                        const auto visible_cash = context.cash(usd);
                        valid = valid && fill->order_id() == OrderId{1} &&
                                fill->quantity() == quantity(1) && sibling &&
                                sibling->status() == OrderStatus::Working && visible_cash &&
                                visible_cash->scaled_units() == 9'650;
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload());
                               update != nullptr && update->order_id() == OrderId{2}) {
                        const auto sibling = context.order(OrderId{2});
                        const auto visible_cash = context.cash(usd);
                        cancellation_reported =
                                update->status() == OrderStatus::Canceled && sibling &&
                                sibling->status() == OrderStatus::Canceled && visible_cash &&
                                visible_cash->scaled_units() == 9'650;
                    }
                },
                0);
        return replayed && valid && cancellation_reported &&
               fee_model.committed == 4 && cash_is(ledger, 9'650) &&
               fee_model.run_end_events == 0;
    }

    /**
     * @brief Rejects an OCO fill when its sibling cancellation fee overflows cash.
     * @return True when the fill, position, cancellation, and lifecycle proposal
     * all roll back.
     */
    bool oco_cancellation_fee_overflow_rolls_back_fill() {
        PortfolioLedger ledger;
        constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
        if (!ledger.open_cash_balance(amount(minimum + 250))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        bool accepted = false;
        constexpr OrderGroupId group{29};
        constexpr OrderSubmissionId first_key{.sequence = 30,
                                              .submitter = strategy_id};
        constexpr OrderSubmissionId second_key{.sequence = 31,
                                               .submitter = strategy_id};
        constexpr auto first_request = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(1)));
        constexpr auto second_request = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(1)));
        constexpr OcoGroupDefinition definition{.id = group,
                                                .instrument_id = stock,
                                                .side = OrderSide::Buy,
                                                .maximum_fill = quantity(1),
                                                .reduce_only = false};
        constexpr std::array events{bar(start), trade_print(deadline, quantity(1))};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (event.available_at() != start ||
                        !std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto declared = context.create_oco_group(definition);
                    const auto first =
                            context.submit_oco_member(group, first_key, first_request);
                    const auto second =
                            context.submit_oco_member(group, second_key, second_request);
                    accepted = declared && first && second &&
                               cash_is(ledger, minimum + 50) && fee_model.committed == 2;
                },
                0);
        const auto failed_trade =
                !replayed &&
                std::holds_alternative<TradePostingError>(replayed.error()) &&
                std::holds_alternative<CashBalanceError>(
                        std::get<TradePostingError>(replayed.error())) &&
                std::get<CashBalanceError>(std::get<TradePostingError>(
                        replayed.error())) == CashBalanceError::AmountOutOfRange;
        return accepted && failed_trade && cash_is(ledger, minimum + 50) &&
               !ledger.position(stock) && fee_model.committed == 2 &&
               fee_model.run_end_events == 0;
    }

    /**
     * @brief Applies trigger fees with stop activation before a later opening can
     * fill it.
     * @return True when the trigger report sees the committed fee and the next
     * opening fills once.
     */
    bool stop_trigger_fee_precedes_later_fill() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(amount(10'000))) {
            return false;
        }
        NextBarOpenPolicy policy;
        LifecycleFeeModel fee_model;
        bool accepted = false;
        bool trigger_visible = false;
        bool filled_later = false;
        constexpr auto open_after_trigger = deadline + 1s;
        constexpr auto stop_request =
                test_support::must_have_value(OrderRequest::stop_market(
                        stock, OrderSide::Buy, quantity(1),
                        test_support::must_have_value(Price::from_scaled_units(10'000)),
                        StopTriggerSource::CompletedBarRange));
        constexpr std::array events{bar(start), bar(deadline),
                                    bar_open(open_after_trigger)};
        constexpr std::array capability_declarations{
                InstrumentReplayCapabilities{.instrument_id = stock,
                                             .mask =
                                                     ReplayDataCapability::CompletedBars},
        };
        const ReplayInputCapabilities capabilities{
                std::span{capability_declarations}};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (event.available_at() == start &&
                        std::holds_alternative<BarEvent>(event.payload())) {
                        const auto order = context.submit(key(40), stop_request);
                        accepted =
                                order &&
                                test_support::must_have_value(order).order_id == OrderId{1} &&
                                cash_is(ledger, 9'900);
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload());
                               update != nullptr && update->order_id() == OrderId{1} &&
                               update->status() == OrderStatus::Triggered) {
                        const auto order = context.order(OrderId{1});
                        const auto visible_cash = context.cash(usd);
                        trigger_visible =
                                order && order->status() == OrderStatus::Triggered &&
                                visible_cash && visible_cash->scaled_units() == 9'825;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        const auto order = context.order(OrderId{1});
                        filled_later = fill->order_id() == OrderId{1} &&
                                       fill->executed_at() == open_after_trigger && order &&
                                       order->status() == OrderStatus::Filled &&
                                       cash_is(ledger, 9'825);
                    }
                },
                0, {}, capabilities);
        return replayed && accepted && trigger_visible && filled_later &&
               fee_model.committed == 3 && cash_is(ledger, 9'825);
    }

    /**
     * @brief Keeps a stop inactive when its trigger fee cannot post atomically.
     * @return True when the failed fee leaves cash and fee-model state unchanged
     * and emits no trigger report.
     */
    bool trigger_fee_overflow_rolls_back_activation() {
        PortfolioLedger ledger;
        constexpr auto opening_units = std::numeric_limits<std::int64_t>::max() - 100;
        if (!ledger.open_cash_balance(amount(opening_units))) {
            return false;
        }
        NextBarOpenPolicy policy;
        LifecycleFeeModel fee_model;
        fee_model.accepted_units = 0;
        fee_model.trigger_units = -200;
        bool accepted = false;
        std::size_t trigger_reports = 0;
        constexpr auto stop_request =
                test_support::must_have_value(OrderRequest::stop_market(
                        stock, OrderSide::Buy, quantity(1),
                        test_support::must_have_value(Price::from_scaled_units(10'000)),
                        StopTriggerSource::CompletedBarRange));
        constexpr std::array events{bar(start), bar(deadline)};
        constexpr std::array capability_declarations{
                InstrumentReplayCapabilities{.instrument_id = stock,
                                             .mask =
                                                     ReplayDataCapability::CompletedBars},
        };
        const ReplayInputCapabilities capabilities{
                std::span{capability_declarations}};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        return;
                    }
                    if (event.available_at() == start &&
                        std::holds_alternative<BarEvent>(event.payload())) {
                        const auto submitted = context.submit(key(50), stop_request);
                        accepted =
                                submitted &&
                                test_support::must_have_value(submitted).order_id == OrderId{1};
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload());
                               update != nullptr &&
                               update->status() == OrderStatus::Triggered) {
                        ++trigger_reports;
                    }
                },
                0, {}, capabilities);
        const bool cash_overflow =
                !replayed &&
                std::holds_alternative<TradePostingError>(replayed.error()) &&
                std::holds_alternative<CashBalanceError>(
                        std::get<TradePostingError>(replayed.error())) &&
                std::get<CashBalanceError>(std::get<TradePostingError>(
                        replayed.error())) == CashBalanceError::AmountOutOfRange;
        return accepted && cash_overflow && trigger_reports == 0 &&
               fee_model.committed == 1 && fee_model.run_end_events == 0 &&
               cash_is(ledger, opening_units);
    }

    /**
     * @brief Rolls back admission and model state when an acceptance fee overflows
     * cash.
     * @return True when correcting the fee retries with the first unused order ID.
     */
    bool failed_acceptance_fee_leaves_no_order_or_fee() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(
                    amount(std::numeric_limits<std::int64_t>::max()))) {
            return false;
        }
        auto policy = execution_policy();
        LifecycleFeeModel fee_model;
        fee_model.accepted_units = -1;
        bool valid = true;
        bool retried_ack_visible = false;
        constexpr std::array events{bar(start)};
        const auto replayed = replay_with_accounting(
                events, policy, ZeroCashModel{}, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto timing = context.report_delivery_timing();
                        timing && timing->kind == OrderReportKind::Acknowledgement) {
                        const auto *update = std::get_if<OrderUpdate>(&event.payload());
                        if (update != nullptr && update->order_id() == OrderId{1}) {
                            const auto visible = context.order(OrderId{1});
                            retried_ack_visible =
                                    visible && visible->status() == OrderStatus::Working;
                        }
                        return;
                    }
                    if (!std::holds_alternative<BarEvent>(event.payload())) {
                        return;
                    }
                    const auto request = test_support::must_have_value(
                            OrderRequest::market(stock, OrderSide::Buy, quantity(1)));
                    const auto rejected = context.submit(key(1), request);
                    const auto absent = context.order(OrderId{1});
                    fee_model.accepted_units = 1;
                    const auto retried = context.submit(key(1), request);
                    const auto state = context.order(OrderId{1});
                    const auto exact_retry = context.submit(key(1), request);
                    valid = valid && !rejected &&
                            std::get_if<OrderSubmissionError>(&rejected.error()) != nullptr &&
                            std::get<OrderSubmissionError>(rejected.error()) ==
                                    OrderSubmissionError::LifecycleFeePostingFailed &&
                            !absent && retried &&
                            test_support::must_have_value(retried).is_new &&
                            test_support::must_have_value(retried).order_id == OrderId{1} &&
                            exact_retry &&
                            !test_support::must_have_value(exact_retry).is_new && !state &&
                            fee_model.committed == 1 &&
                            cash_is(ledger, std::numeric_limits<std::int64_t>::max() - 1);
                });
        return replayed && valid && retried_ack_visible &&
               cash_is(ledger, std::numeric_limits<std::int64_t>::max() - 1);
    }

} // namespace

int main() try {
    if (!acceptance_and_rejection_fees()) {
        return 1;
    }
    if (!cancellation_fee_is_transactional()) {
        return 2;
    }
    if (!expiry_fee_is_applied_at_effective_time()) {
        return 3;
    }
    if (!expiry_fee_overflow_rolls_back_closure()) {
        return 11;
    }
    if (!replacement_has_ordered_lifecycle_fees()) {
        return 4;
    }
    if (!bracket_child_acceptance_fees_are_atomic()) {
        return 5;
    }
    if (!oco_sibling_cancellation_fee_is_atomic_with_fill()) {
        return 6;
    }
    if (!oco_cancellation_fee_overflow_rolls_back_fill()) {
        return 7;
    }
    if (!stop_trigger_fee_precedes_later_fill()) {
        return 8;
    }
    if (!failed_acceptance_fee_leaves_no_order_or_fee()) {
        return 9;
    }
    if (!trigger_fee_overflow_rolls_back_activation()) {
        return 10;
    }
    return 0;
} catch (...) {
    return 1;
}
