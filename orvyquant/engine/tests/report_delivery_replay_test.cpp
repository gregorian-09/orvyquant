#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/headers/execution/next_quote_at_touch.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;
    using test_support::must_have_value;

    constexpr InstrumentId instrument{81};
    constexpr CurrencyId usd{1};
    constexpr OrderSubmissionId submission_key{.sequence = 1,
                                               .submitter = OrderSubmitterId{1}};
    constexpr OrderCancelRequestId cancel_key{.sequence = 1,
                                              .submitter = OrderSubmitterId{1}};

    constexpr auto quantity(const std::uint64_t units) {
        return must_have_value(Quantity::from_scaled_units(units));
    }

    constexpr auto price(const std::int64_t units) {
        return must_have_value(Price::from_scaled_units(units));
    }

    constexpr auto delay(const std::int64_t nanoseconds) {
        return must_have_value(LatencyDuration::from_nanoseconds(nanoseconds));
    }

    constexpr ReplayEvent quote(const MarketTimestamp at,
                                const std::optional<Quantity> ask_size) {
        const auto top = TopOfBook{
                .bid = QuoteSide{.price = price(99), .displayed_size = quantity(10)},
                .ask = QuoteSide{.price = price(100), .displayed_size = ask_size},
        };
        return must_have_value(ReplayEvent::from_payload(
                QuoteEvent{.top_of_book = top, .timestamp = at, .instrument_id = instrument},
                at));
    }

    constexpr ReplayEvent market(const MarketTimestamp at) {
        return must_have_value(ReplayEvent::from_payload(
                MarketEvent{.timestamp = at, .price = price(100),
                            .instrument_id = instrument},
                at));
    }

    struct OrderedReportDelay {
        [[nodiscard]] static Result<ReportDeliveryDecision, ReportDeliveryPolicyError>
        plan(const ReportDeliveryRequest &request) noexcept {
            const auto report_delay = request.kind == OrderReportKind::Acknowledgement
                                              ? delay(10)
                                              : delay(0);
            return Result<ReportDeliveryDecision, ReportDeliveryPolicyError>::success(
                    ReportDeliveryDecision{.delay = report_delay,
                                           .ordered_stream = must_have_value(
                                                   ReportStreamId::from_value(1)),
                                           .route = must_have_value(ReportRouteId::from_value(7)),
                                           .profile_id = LatencyProfileId{9},
                                           .profile_version = 2});
        }
    };

    /** @brief Retains stream sequence when modeled report delays invert it.
     * The acknowledgement is created at 0 ns and delayed to 10 ns. Its fill
     * and final order-state reports are created at 5 ns, but the one ordered
     * stream holds them at 10 ns and records 5 ns of queueing for each.
     */
    bool ordered_reports_retain_sequence_and_timing_attribution() {
        constexpr MarketTimestamp submit_at{0ns};
        constexpr MarketTimestamp fill_at{5ns};
        constexpr auto one = quantity(1);
        constexpr auto request = must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, one));
        const std::array events{market(submit_at), quote(fill_at, one)};
        auto execution_policy = must_have_value(NextQuoteAtTouchPolicy::create(
                UnknownQuoteSizeRule::AssumeFullRemainder));
        std::optional<OrderId> accepted;
        std::vector<OrderReportKind> kinds;
        std::vector<std::uint64_t> sequences;
        std::vector<MarketTimestamp> visible_times;
        std::vector<LatencyDuration> queueing;
        std::vector<std::optional<ReportRouteId>> routes;
        bool order_states_valid = true;
        const auto report_policy = OrderedReportDelay{};
        const auto replayed = replay_with_execution(
                events, execution_policy,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *observed = std::get_if<MarketEvent>(&event.payload());
                        observed != nullptr && observed->timestamp == submit_at) {
                        const auto submitted = context.submit(submission_key, request);
                        accepted = submitted ? submitted.value().order_id : std::nullopt;
                        return;
                    }
                    const auto timing = context.report_delivery_timing();
                    if (!timing) {
                        return;
                    }
                    kinds.push_back(timing->kind);
                    sequences.push_back(timing->stream_sequence);
                    visible_times.push_back(timing->strategy_visible_at);
                    queueing.push_back(timing->queueing_delay);
                    routes.push_back(timing->route);
                    const auto state = accepted ? context.order(*accepted) : std::nullopt;
                    if (timing->kind == OrderReportKind::Acknowledgement) {
                        order_states_valid = order_states_valid && state &&
                                             state->status() == OrderStatus::Working;
                    } else {
                        order_states_valid = order_states_valid && state &&
                                             state->status() == OrderStatus::Filled;
                    }
                },
                0, {}, {}, {}, nullptr, {}, {}, ZeroLatencyOrderEligibility{}, report_policy);

        constexpr auto zero = delay(0);
        constexpr auto five = delay(5);
        const auto expected_route = std::optional{
                must_have_value(ReportRouteId::from_value(7))};
        return replayed && accepted == OrderId{1} && order_states_valid &&
               kinds == std::vector<OrderReportKind>{OrderReportKind::Acknowledgement,
                                                     OrderReportKind::Execution} &&
               sequences == std::vector<std::uint64_t>{1, 2} &&
               visible_times == std::vector<MarketTimestamp>{MarketTimestamp{10ns},
                                                              MarketTimestamp{10ns}} &&
               queueing == std::vector<LatencyDuration>{zero, five} &&
               routes == std::vector<std::optional<ReportRouteId>>{expected_route,
                                                                   expected_route};
    }

    struct IndependentReportDelay {
        [[nodiscard]] static Result<ReportDeliveryDecision, ReportDeliveryPolicyError>
        plan(const ReportDeliveryRequest &request) noexcept {
            const auto report_delay = request.kind == OrderReportKind::Acknowledgement
                                              ? delay(10)
                                              : delay(0);
            return Result<ReportDeliveryDecision, ReportDeliveryPolicyError>::success(
                    ReportDeliveryDecision{.delay = report_delay});
        }
    };

    struct DelayedCancellationEligibility {
        [[nodiscard]] static constexpr Result<MarketTimestamp, OrderEligibilityError>
        order_effective_at(const MarketTimestamp now,
                           [[maybe_unused]] const OrderRequest &request) noexcept {
            return Result<MarketTimestamp, OrderEligibilityError>::success(now);
        }

        [[nodiscard]] static constexpr Result<MarketTimestamp, OrderEligibilityError>
        cancellation_effective_at(const MarketTimestamp now,
                                  [[maybe_unused]] const OrderRequest &request) noexcept {
            const auto effective = add_latency(now, delay(6));
            if (!effective) {
                return Result<MarketTimestamp, OrderEligibilityError>::failure(
                        OrderEligibilityError::TimestampOutOfRange);
            }
            return Result<MarketTimestamp, OrderEligibilityError>::success(*effective);
        }
    };

    /** @brief Allows a pending-cancel report to overtake an acknowledgement safely.
     * The order is accepted and canceled at 0 ns, with cancellation effectiveness
     * at 6 ns. Its pending-cancel and canceled reports arrive before the 10 ns
     * acknowledgement; that stale acknowledgement must not restore a live state.
     */
    bool independent_reports_can_arrive_out_of_order_without_state_regression() {
        constexpr MarketTimestamp submit_at{0ns};
        constexpr auto one = quantity(1);
        constexpr auto request = must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, one));
        const std::array events{market(submit_at)};
        auto execution_policy = must_have_value(NextQuoteAtTouchPolicy::create(
                UnknownQuoteSizeRule::AssumeFullRemainder));
        const auto eligibility = DelayedCancellationEligibility{};
        std::optional<OrderId> accepted;
        std::optional<OrderCancelReceipt> cancellation;
        std::vector<OrderReportKind> kinds;
        std::vector<OrderStatus> visible_statuses;
        std::vector<std::uint64_t> revisions;
        const auto report_policy = IndependentReportDelay{};
        const auto replayed = replay_with_execution(
                events, execution_policy,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *observed = std::get_if<MarketEvent>(&event.payload());
                        observed != nullptr && observed->timestamp == submit_at) {
                        const auto submitted = context.submit(submission_key, request);
                        accepted = submitted ? submitted.value().order_id : std::nullopt;
                        if (accepted) {
                            const auto canceled = context.cancel(cancel_key, *accepted);
                            cancellation = canceled ? std::optional{canceled.value()}
                                                    : std::nullopt;
                        }
                        return;
                    }
                    if (const auto timing = context.report_delivery_timing()) {
                        const auto state = accepted ? context.order(*accepted) : std::nullopt;
                        kinds.push_back(timing->kind);
                        revisions.push_back(timing->order_state_revision);
                        if (state) {
                            visible_statuses.push_back(state->status());
                        }
                    }
                },
                0, {}, {}, {}, nullptr, {}, {}, eligibility, report_policy);

        return replayed && accepted == OrderId{1} && cancellation &&
               cancellation->result == OrderCancelResult::Pending &&
               kinds == std::vector<OrderReportKind>{OrderReportKind::OrderState,
                                                     OrderReportKind::Cancellation,
                                                     OrderReportKind::Acknowledgement} &&
               visible_statuses == std::vector<OrderStatus>{OrderStatus::PendingCancel,
                                                            OrderStatus::Canceled,
                                                            OrderStatus::Canceled} &&
               revisions == std::vector<std::uint64_t>{2, 3, 1};
    }

    struct CancellationRaceReportDelay {
        [[nodiscard]] static Result<ReportDeliveryDecision, ReportDeliveryPolicyError>
        plan(const ReportDeliveryRequest &request) noexcept {
            const auto report_delay = request.kind == OrderReportKind::Execution
                                              ? delay(10)
                                              : delay(0);
            return Result<ReportDeliveryDecision, ReportDeliveryPolicyError>::success(
                    ReportDeliveryDecision{.delay = report_delay});
        }
    };

    struct OlderFillReportArrivesLast {
        [[nodiscard]] static Result<ReportDeliveryDecision, ReportDeliveryPolicyError>
        plan(const ReportDeliveryRequest &request) noexcept {
            const auto report_delay =
                    request.kind == OrderReportKind::Execution &&
                                    request.created_at == MarketTimestamp{10ns}
                            ? delay(20)
                            : delay(0);
            return Result<ReportDeliveryDecision, ReportDeliveryPolicyError>::success(
                    ReportDeliveryDecision{.delay = report_delay});
        }
    };

    struct NoFeeModel {
        struct Proposal {
            [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
                return {};
            }
        };

        [[nodiscard]] Proposal prepare(const FeeModelEvent &) const noexcept { return {}; }
        void commit(Proposal &&) noexcept {}
    };

    /** @brief Keeps cash and position snapshots monotonic across fill reports.
     * Three one-share fills occur at 10, 20, and 25 ns. The first fill report
     * arrives at 30 ns, after the later two reports. Its older snapshot must not
     * overwrite the cash or position visible after those newer reports.
     */
    bool delayed_fill_reports_preserve_newest_portfolio_snapshots() {
        constexpr auto one = quantity(1);
        constexpr auto request = must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, one));
        constexpr auto opening_cash = must_have_value(Money::from_scaled_units(usd, 100'000, 2));
        constexpr auto debit = must_have_value(Money::from_scaled_units(usd, -100, 2));
        constexpr OrderSubmissionId first_key{.sequence = 1,
                                              .submitter = OrderSubmitterId{2}};
        constexpr OrderSubmissionId second_key{.sequence = 2,
                                               .submitter = OrderSubmitterId{2}};
        constexpr OrderSubmissionId third_key{.sequence = 3,
                                              .submitter = OrderSubmitterId{2}};
        const std::array events{market(MarketTimestamp{0ns}),
                                quote(MarketTimestamp{10ns}, one),
                                quote(MarketTimestamp{20ns}, one),
                                quote(MarketTimestamp{25ns}, one)};
        auto execution_policy = must_have_value(NextQuoteAtTouchPolicy::create(
                UnknownQuoteSizeRule::AssumeFullRemainder));
        const auto cash_model = [debit](const Fill &fill, const WorkingOrder &,
                                        const WorkingOrder &) {
            return CashPosting{.amount = debit,
                               .source = fill.execution_id(),
                               .posting_time = fill.executed_at()};
        };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        NoFeeModel fee_model;
        OlderFillReportArrivesLast report_policy;
        bool submitted_all = false;
        bool snapshots_are_valid = true;
        std::vector<MarketTimestamp> report_creation_times;
        std::vector<std::int64_t> visible_cash_units;
        std::vector<std::uint64_t> visible_position_units;
        const auto replayed = replay_with_accounting(
                events, execution_policy, cash_model, fee_model, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *observed = std::get_if<MarketEvent>(&event.payload());
                        observed != nullptr && observed->timestamp == MarketTimestamp{0ns}) {
                        submitted_all = context.submit(first_key, request).has_value() &&
                                        context.submit(second_key, request).has_value() &&
                                        context.submit(third_key, request).has_value();
                        return;
                    }
                    const auto timing = context.report_delivery_timing();
                    if (!timing || timing->kind != OrderReportKind::Execution) {
                        return;
                    }
                    const auto cash = context.cash(usd);
                    const auto position = context.position(instrument);
                    if (!cash || !position) {
                        snapshots_are_valid = false;
                        return;
                    }
                    report_creation_times.push_back(timing->created_at);
                    visible_cash_units.push_back(cash->scaled_units());
                    visible_position_units.push_back(position->quantity().scaled_units());
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{},
                detail::NoHardRiskGate{}, UnrestrictedExecutionCapitalPolicy{},
                ZeroLatencyOrderEligibility{}, report_policy);

        return replayed && submitted_all && snapshots_are_valid &&
               report_creation_times == std::vector<MarketTimestamp>{MarketTimestamp{20ns},
                                                                       MarketTimestamp{25ns},
                                                                       MarketTimestamp{10ns}} &&
               visible_cash_units == std::vector<std::int64_t>{99'800, 99'700, 99'700} &&
               visible_position_units == std::vector<std::uint64_t>{2, 3, 3};
    }

    /** @brief Delivers a cumulative cancellation snapshot before delayed fill detail.
     * Three units fill at 5 ns, cancellation becomes effective at 6 ns, and its
     * snapshot is visible at 6 ns. The detailed fill report arrives at 15 ns and
     * must not restore the pre-cancel order state.
     */
    bool cancellation_snapshot_precedes_late_fill_without_reopening_order() {
        constexpr MarketTimestamp submit_at{0ns};
        constexpr MarketTimestamp fill_at{5ns};
        constexpr auto ten = quantity(10);
        constexpr auto three = quantity(3);
        constexpr auto request = must_have_value(
                OrderRequest::market(instrument, OrderSide::Buy, ten));
        const std::array events{market(submit_at), quote(fill_at, three)};
        auto execution_policy = must_have_value(NextQuoteAtTouchPolicy::create(
                UnknownQuoteSizeRule::AssumeFullRemainder));
        std::optional<OrderId> accepted;
        std::optional<OrderCancelReceipt> cancellation;
        bool cancel_snapshot_valid = false;
        bool late_fill_state_valid = false;
        std::size_t execution_reports = 0;
        const auto report_policy = CancellationRaceReportDelay{};
        const auto eligibility = DelayedCancellationEligibility{};
        const auto replayed = replay_with_execution(
                events, execution_policy,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *observed = std::get_if<MarketEvent>(&event.payload());
                        observed != nullptr && observed->timestamp == submit_at) {
                        const auto submitted = context.submit(submission_key, request);
                        accepted = submitted ? submitted.value().order_id : std::nullopt;
                        if (accepted) {
                            const auto canceled = context.cancel(cancel_key, *accepted);
                            cancellation = canceled ? std::optional{canceled.value()}
                                                    : std::nullopt;
                        }
                        return;
                    }
                    const auto timing = context.report_delivery_timing();
                    if (!timing || !accepted) {
                        return;
                    }
                    const auto state = context.order(*accepted);
                    if (timing->kind == OrderReportKind::Cancellation) {
                        const auto *report =
                                std::get_if<OrderCancelReport>(&event.payload());
                        cancel_snapshot_valid = report != nullptr && state &&
                                                report->result() == OrderCancelResult::Canceled &&
                                                report->filled_quantity() == three &&
                                                report->open_quantity() == quantity(0) &&
                                                state->status() == OrderStatus::Canceled &&
                                                state->filled_quantity() == three;
                    } else if (timing->kind == OrderReportKind::Execution) {
                        const auto *fill = std::get_if<Fill>(&event.payload());
                        ++execution_reports;
                        late_fill_state_valid = fill != nullptr && state &&
                                                fill->quantity() == three &&
                                                state->status() == OrderStatus::Canceled &&
                                                state->filled_quantity() == three;
                    }
                },
                0, {}, {}, {}, nullptr, {}, {}, eligibility, report_policy);

        return replayed && accepted == OrderId{1} && cancellation &&
               cancellation->result == OrderCancelResult::Pending && cancel_snapshot_valid &&
               late_fill_state_valid && execution_reports == 1;
    }

} // namespace

int main() try {
    if (!ordered_reports_retain_sequence_and_timing_attribution()) {
        std::fputs("Ordered report delivery or queueing attribution failed\n", stderr);
        return 1;
    }
    if (!independent_reports_can_arrive_out_of_order_without_state_regression()) {
        std::fputs("Independent report ordering or order revision handling failed\n", stderr);
        return 1;
    }
    if (!delayed_fill_reports_preserve_newest_portfolio_snapshots()) {
        std::fputs("Delayed fill reports regressed cash or position snapshots\n", stderr);
        return 1;
    }
    if (!cancellation_snapshot_precedes_late_fill_without_reopening_order()) {
        std::fputs("Cancellation/fill report race handling failed\n", stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
