#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <print>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId stock{42};
    constexpr CurrencyId usd{1};
    constexpr OrderGroupId bracket_id{19};
    constexpr auto entry_price = Price::from_scaled_units(10'000).value();
    constexpr auto target_price = Price::from_scaled_units(10'200).value();
    constexpr auto stop_price = Price::from_scaled_units(9'800).value();
    constexpr MarketTimestamp submit_at{0ns};
    constexpr MarketTimestamp entry_at{1s};
    constexpr MarketTimestamp second_entry_at{1500ms};
    constexpr MarketTimestamp target_at{2s};
    constexpr MarketTimestamp stop_at{3s};
    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }

    constexpr ReplayEvent market_at(const MarketTimestamp time, const Price price) {
        return test_support::must_have_value(ReplayEvent::from_payload(
                ReplayPayload{MarketEvent{
                        .timestamp = time, .price = price, .instrument_id = stock}},
                time));
    }

    struct BracketExecutionPolicy {
        std::size_t same_event_child_policy_calls{};

        [[nodiscard]] std::optional<Fill>
        operator()(const ReplayEvent &event, const WorkingOrder &order,
                   const MarketTimestamp accepted_at,
                   const OrderAcceptanceCutoff cutoff,
                   const ExecutionId execution_id) {
            static_cast<void>(accepted_at);
            static_cast<void>(cutoff);
            const auto *market = std::get_if<MarketEvent>(&event.payload());
            if (market == nullptr || market->instrument_id != stock) {
                return std::nullopt;
            }
            if ((event.available_at() == entry_at ||
                 event.available_at() == second_entry_at) &&
                order.id() != OrderId{1}) {
                ++same_event_child_policy_calls;
            }
            Quantity executed{};
            auto fill_price = market->price;
            if (event.available_at() == entry_at && order.id() == OrderId{1}) {
                executed = quantity(40);
                fill_price = entry_price;
            } else if (event.available_at() == second_entry_at &&
                       order.id() == OrderId{1}) {
                executed = quantity(30);
                fill_price = entry_price;
            } else if (event.available_at() == target_at && order.id() == OrderId{2}) {
                executed = quantity(20);
                fill_price = target_price;
            } else if (event.available_at() == stop_at && order.id() == OrderId{3}) {
                executed = quantity(50);
                fill_price = stop_price;
            }
            if (executed.scaled_units() == 0) {
                return std::nullopt;
            }
            return Fill::from_execution(execution_id, order.id(), stock,
                                        order.request().side(), fill_price, executed,
                                        event.available_at());
        }
    };

    struct ReservationCountProbe {
        std::array<std::size_t, 8> *counts{};
        std::size_t *evaluations{};

        [[nodiscard]] RiskAssessment assess(const RiskCandidate &,
                                            const ExecutionRiskSnapshot &snapshot) const noexcept {
            std::size_t count = 0;
            static_cast<void>(snapshot.visit_reservations(
                    [&count](const CapitalReservation &) noexcept { ++count; }));
            counts->at(*evaluations) = count;
            ++*evaluations;
            return RiskAssessment::allow();
        }
    };

    /**
     * @brief Activates bracket capacity only after a committed entry fill.
     *
     * The entry fills in two parts, 40 then 30 of 100 units. Neither exit may
     * be offered to the execution policy on either event that expands bracket
     * capacity, and their visible open quantity follows the committed entry
     * quantity. The target fills 20 and atomically cancels the parent's
     * remainder; the stop then closes the remaining 50 and the OCO group
     * closes both child remainders.
     */
    [[nodiscard]] bool partial_entry_activates_and_coordinates_bracket_exits() {
        constexpr std::array feed{
                market_at(submit_at, entry_price),
                market_at(entry_at, entry_price),
                market_at(second_entry_at, entry_price),
                market_at(target_at, target_price),
                market_at(stop_at, stop_price),
        };
        constexpr OrderSubmissionId parent_key{.sequence = 1,
                                               .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId target_key{.sequence = 2,
                                               .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId stop_key{.sequence = 3,
                                             .submitter = OrderSubmitterId{1}};
        constexpr auto zero_cash =
                test_support::must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto opening_cash = test_support::must_have_value(
                Money::from_scaled_units(usd, 100'000'000, 2));
        const auto parent = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, quantity(100)));
        const auto target = test_support::must_have_value(
                                    OrderRequest::limit(stock, OrderSide::Sell,
                                                        quantity(100), target_price))
                                    .with_reduce_only();
        const auto stop = test_support::must_have_value(
                                  OrderRequest::limit(stock, OrderSide::Sell,
                                                      quantity(100), stop_price))
                                  .with_reduce_only();
        const BracketDefinition definition{bracket_id, OrderId{1}, target_key,
                                           target, stop_key, stop};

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
        bool bracket_created = false;
        bool same_event_exit_attempt = false;
        bool activation_reported = false;
        bool parent_canceled = false;
        bool initial_activation_size_reported = false;
        bool expanded_activation_size_reported = false;
        std::uint64_t entry_filled = 0;
        std::uint64_t target_filled = 0;
        std::uint64_t stop_filled = 0;
        std::size_t oco_closures = 0;
        BracketExecutionPolicy execution;
        const auto replayed = replay_with_accounting(
                feed, execution, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == submit_at &&
                        std::holds_alternative<MarketEvent>(event.payload())) {
                        const auto accepted = context.submit(parent_key, parent);
                        const auto linked =
                                accepted && accepted.value().order_id == OrderId{1}
                                        ? context.create_bracket(definition)
                                        : Result<void, OrderBracketError>::failure(
                                                  OrderBracketIssue::InvalidParent);
                        const auto retry =
                                linked ? context.create_bracket(definition) : linked;
                        const auto first = context.order(OrderId{2});
                        const auto second = context.order(OrderId{3});
                        submitted = accepted && accepted.value().order_id == OrderId{1} &&
                                    linked && retry && first && second &&
                                    first->status() == OrderStatus::Contingent &&
                                    second->status() == OrderStatus::Contingent;
                        bracket_created = static_cast<bool>(linked);
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        if (fill->order_id() == OrderId{1}) {
                            entry_filled += fill->quantity().scaled_units();
                            if (event.available_at() == entry_at ||
                                event.available_at() == second_entry_at) {
                                const auto first = context.order(OrderId{2});
                                const auto second = context.order(OrderId{3});
                                const auto initial_capacity = event.available_at() == entry_at;
                                same_event_exit_attempt =
                                        same_event_exit_attempt || !first || !second ||
                                        (initial_capacity &&
                                         (first->status() != OrderStatus::Contingent ||
                                          second->status() != OrderStatus::Contingent)) ||
                                        (!initial_capacity &&
                                         (first->status() != OrderStatus::Working ||
                                          second->status() != OrderStatus::Working ||
                                          first->open_quantity() != quantity(40) ||
                                          second->open_quantity() != quantity(40)));
                            }
                        } else if (fill->order_id() == OrderId{2}) {
                            target_filled += fill->quantity().scaled_units();
                        } else if (fill->order_id() == OrderId{3}) {
                            stop_filled += fill->quantity().scaled_units();
                        }
                    }
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                        if (update->order_id() == OrderId{2} &&
                            update->status() == OrderStatus::Working &&
                            update->effective_at() == entry_at) {
                            activation_reported = true;
                            initial_activation_size_reported =
                                    update->filled_quantity() == quantity(0) &&
                                    update->open_quantity() == quantity(40);
                        }
                        if (update->order_id() == OrderId{2} &&
                            update->status() == OrderStatus::Working &&
                            update->effective_at() == second_entry_at) {
                            expanded_activation_size_reported =
                                    update->filled_quantity() == quantity(0) &&
                                    update->open_quantity() == quantity(70);
                        }
                        if (update->order_id() == OrderId{1} &&
                            update->status() == OrderStatus::Canceled &&
                            update->closure_reason() == OrderClosureReason::OcoGroup) {
                            parent_canceled = update->filled_quantity() == quantity(70);
                        }
                        if (update->closure_reason() == OrderClosureReason::OcoGroup) {
                            ++oco_closures;
                        }
                    }
                });
        const auto position = ledger.position(stock);
        const bool success =
                replayed && submitted && bracket_created && !same_event_exit_attempt &&
                execution.same_event_child_policy_calls == 0 && activation_reported &&
                initial_activation_size_reported && expanded_activation_size_reported &&
                parent_canceled && entry_filled == 70 && target_filled == 20 &&
                stop_filled == 50 && oco_closures == 3 && position &&
                position->side() == PositionSide::Flat &&
                position->quantity().scaled_units() == 0;
        if (!success) {
            std::println(
                    stderr,
                    "state replay={} submitted={} bracket={} same_event={} policy_calls={} "
                    "activation={} initial_size={} expanded_size={} parent_cancel={} "
                    "fills={},{},{} "
                    "closures={} position={} side={} quantity={}",
                    replayed.has_value(), submitted, bracket_created,
                    same_event_exit_attempt, execution.same_event_child_policy_calls,
                    activation_reported, initial_activation_size_reported,
                    expanded_activation_size_reported, parent_canceled, entry_filled,
                    target_filled, stop_filled, oco_closures, position.has_value(),
                    position ? static_cast<unsigned>(position->side()) : 0U,
                    position ? position->quantity().scaled_units() : 0);
        }
        return success;
    }

    /**
     * @brief Rolls back the first child when its sibling fails bracket admission.
     *
     * The second exit initially has an expiry at its acceptance time. Bracket
     * creation must leave no child, group, consumed ID, or locked submission
     * key. Retrying the same bracket and child keys with a valid expiry then
     * accepts both children as IDs 2 and 3.
     */
    bool bracket_child_admission_is_atomic() {
        constexpr auto ten = quantity(10);
        constexpr auto later = submit_at + 1s;
        constexpr OrderSubmissionId parent_key{.sequence = 11,
                                               .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId first_key{.sequence = 12,
                                              .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId second_key{.sequence = 13,
                                               .submitter = OrderSubmitterId{1}};
        constexpr std::array feed{market_at(submit_at, entry_price)};
        const auto parent = test_support::must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, ten));
        const auto first_exit =
                test_support::must_have_value(
                        OrderRequest::limit(stock, OrderSide::Sell, ten, target_price))
                        .with_reduce_only();
        const auto invalid_second =
                test_support::must_have_value(
                        OrderRequest::limit(stock, OrderSide::Sell, ten, stop_price,
                                            OrderValidity::good_till_date(submit_at)))
                        .with_reduce_only();
        const auto valid_second =
                test_support::must_have_value(
                        OrderRequest::limit(stock, OrderSide::Sell, ten, stop_price,
                                            OrderValidity::good_till_date(later)))
                        .with_reduce_only();
        constexpr auto zero_cash =
                test_support::must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto opening_cash = test_support::must_have_value(
                Money::from_scaled_units(usd, 1'000'000, 2));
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

        bool valid = true;
        std::optional<OrderId> first_id;
        std::optional<OrderId> second_id;
        std::array<std::size_t, 8> reservation_counts{};
        std::size_t risk_evaluations = 0;
        bool first_ack_visible = false;
        bool second_ack_visible = false;
        const HardRiskGate gate{ReservationCountProbe{.counts = &reservation_counts,
                                                      .evaluations = &risk_evaluations}};
        constexpr OrderSubmissionId observer_key{.sequence = 14,
                                                 .submitter = OrderSubmitterId{1}};
        const auto first_reserve = test_support::must_have_value(
                Money::from_scaled_units(usd, 1'000, 2));
        const auto second_reserve = test_support::must_have_value(
                Money::from_scaled_units(usd, 2'000, 2));
        const std::array first_amounts{first_reserve};
        const std::array second_amounts{second_reserve};
        BracketExecutionPolicy execution;
        const auto replayed = replay_with_accounting(
                feed, execution, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                        const auto timing = context.report_delivery_timing();
                        if (timing && timing->kind == OrderReportKind::Acknowledgement &&
                            update->status() == OrderStatus::Contingent) {
                            const auto visible = update->order_id()
                                                         ? context.order(*update->order_id())
                                                         : std::nullopt;
                            if (update->order_id() == OrderId{2}) {
                                first_ack_visible = visible &&
                                                    visible->status() == OrderStatus::Contingent;
                            } else if (update->order_id() == OrderId{3}) {
                                second_ack_visible = visible &&
                                                     visible->status() == OrderStatus::Contingent;
                            }
                        }
                        return;
                    }
                    if (event.available_at() != submit_at ||
                        !std::holds_alternative<MarketEvent>(event.payload())) {
                        return;
                    }
                    const auto accepted_parent = context.submit(parent_key, parent);
                    const BracketDefinition rejected_definition{bracket_id, OrderId{1},
                                                                first_key, first_exit,
                                                                second_key, invalid_second};
                    const std::array rejected_proposals{
                            OrderCapitalReservationProposal{.submission_id = first_key,
                                                            .amounts = first_amounts},
                    };
                    const auto rejected = context.create_bracket_reserved(
                            rejected_definition, rejected_proposals);
                    valid = valid && accepted_parent &&
                            accepted_parent.value().order_id == OrderId{1} && !rejected &&
                            !context.order(OrderId{2}) && !context.order(OrderId{3});

                    const BracketDefinition corrected_definition{bracket_id, OrderId{1},
                                                                 first_key, first_exit,
                                                                 second_key, valid_second};
                    const std::array corrected_proposals{
                            OrderCapitalReservationProposal{.submission_id = first_key,
                                                            .amounts = first_amounts},
                            OrderCapitalReservationProposal{.submission_id = second_key,
                                                            .amounts = second_amounts},
                    };
                    const auto created = context.create_bracket_reserved(
                            corrected_definition, corrected_proposals);
                    const auto observer = context.submit(observer_key, parent);
                    first_id = created ? std::optional{OrderId{2}} : std::nullopt;
                    second_id = created ? std::optional{OrderId{3}} : std::nullopt;
                    valid = valid && created && observer &&
                            observer.value().order_id == OrderId{4};
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && valid && first_ack_visible && second_ack_visible &&
               first_id == OrderId{2} && second_id == OrderId{3} &&
               risk_evaluations == 6U &&
               reservation_counts == std::array<std::size_t, 8>{0, 0, 1, 0, 1, 2, 0, 0};
    }

} // namespace

int main() try {
    if (!partial_entry_activates_and_coordinates_bracket_exits()) {
        std::println(stderr, "Bracket replay failed: partial activation, "
                             "cancellation, or OCO closure");
        return 1;
    }
    if (!bracket_child_admission_is_atomic()) {
        std::println(stderr, "Bracket child admission was not atomic");
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
