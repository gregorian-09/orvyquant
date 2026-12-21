#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/headers/execution/fresh_standing_quote.hpp"
#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <span>
#include <variant>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;
    using test_support::must_have_value;

    constexpr InstrumentId stock{42};
    constexpr CurrencyId usd{1};
    constexpr CurrencyId jpy{2};
    constexpr FeeCategoryId commission{1};
    constexpr MarketTimestamp accepted_at{10s};
    constexpr auto executed_at = accepted_at + 1min;
    constexpr auto second_fill_at = executed_at + 1min;
    constexpr auto deferred_fee_at = executed_at + 30s;
    constexpr auto two_shares = must_have_value(Quantity::from_scaled_units(2));
    constexpr auto request =
            must_have_value(OrderRequest::market(stock, OrderSide::Buy, two_shares));
    constexpr OrderSubmissionId submission{.sequence = 1,
                                           .submitter = OrderSubmitterId{1}};
    constexpr auto opening_cash = must_have_value(Money::from_scaled_units(usd, 100'000, 2));
    constexpr auto price = must_have_value(Price::from_scaled_units(1'000));

    constexpr ReplayEvent observation(const MarketTimestamp time,
                                      const Price value) {
        return must_have_value(ReplayEvent::from_payload(
                ReplayPayload{MarketEvent{
                        .timestamp = time, .price = value, .instrument_id = stock}},
                time));
    }

    constexpr ReplayEvent quote_observation(const MarketTimestamp time,
                                            const int bid_units,
                                            const int ask_units) {
        const auto book = TopOfBook{
                .bid = QuoteSide{.price = must_have_value(Price::from_scaled_units(bid_units)),
                                 .displayed_size = std::nullopt},
                .ask = QuoteSide{.price = must_have_value(Price::from_scaled_units(ask_units)),
                                 .displayed_size = std::nullopt},
        };
        return must_have_value(ReplayEvent::from_payload(
                ReplayPayload{QuoteEvent{.top_of_book = book,
                                         .timestamp = time,
                                         .instrument_id = stock}},
                time));
    }

    constexpr std::array feed{
            observation(accepted_at, price),
            observation(executed_at, price),
    };
    constexpr std::array partial_fill_feed{
            observation(accepted_at, price),
            observation(executed_at, price),
            observation(second_fill_at, price),
    };

    struct ObservedFeeModel {
        struct Proposal {
            std::optional<std::array<FeePosting, 2>> entries;
            std::size_t count{};

            [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
                return entries ? std::span<const FeePosting>{entries->data(), count}
                               : std::span<const FeePosting>{};
            }
        };

        Money amount;
        std::optional<Money> deferred_amount;
        MarketTimestamp deferred_at;
        std::size_t commits{};

        explicit ObservedFeeModel(
                const Money immediate_amount,
                const std::optional<Money> later_amount = std::nullopt,
                const MarketTimestamp later_at = {}) noexcept
            : amount{immediate_amount}, deferred_amount{later_amount},
              deferred_at{later_at} {}

        [[nodiscard]] Proposal prepare(const FeeModelEvent &event) const noexcept {
            const auto immediate = FeePosting{
                    .amount = amount,
                    .posting_time = event.fill.executed_at(),
                    .attribution = event.fill.order_id(),
                    .category_id = commission,
            };
            const auto deferred = deferred_amount
                                          ? FeePosting{
                                                    .amount = *deferred_amount,
                                                    .posting_time = deferred_at,
                                                    .attribution = event.fill.order_id(),
                                                    .category_id = commission,
                                            }
                                          : immediate;
            return Proposal{.entries = std::array{immediate, deferred},
                            .count = deferred_amount ? 2U : 1U};
        }

        [[nodiscard]] std::span<const Money>
        estimate_reserve(const FeeReserveEstimateEvent &event) const & noexcept {
            if (!deferred_amount || deferred_amount->scaled_units() <= 0 ||
                (is_terminal(event.order.status()) &&
                 event.order.filled_quantity().scaled_units() == 0) ||
                event.as_of >= deferred_at) {
                return {};
            }
            return {&*deferred_amount, 1};
        }

        void commit(
                Proposal &&
                        proposal) noexcept { // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved):
                                             // the fixture counts commits without
                                             // inspecting proposal contents.
            static_cast<void>(proposal);
            ++commits;
        }
    };

    struct ReservationAuditGate {
        std::array<std::int64_t, 3> *reserved_units{};
        std::size_t *calls{};
        [[nodiscard]] RiskAssessment assess(const RiskCandidate &candidate,
                                            const ExecutionRiskSnapshot &snapshot) const noexcept {
            static_cast<void>(candidate);
            std::int64_t total = 0;
            static_cast<void>(snapshot.visit_reservations(
                    [&total](const CapitalReservation &reservation) noexcept {
                        total += reservation.amount.scaled_units();
                    }));
            if (*calls >= reserved_units->size()) {
                return RiskAssessment::reject(
                        RiskDiagnostic{.constraint_id = RiskConstraintId{1},
                                       .reason_code = RiskReasonCode{1}});
            }
            reserved_units->at(*calls) = total;
            ++*calls;
            return RiskAssessment::allow();
        }
    };
    [[nodiscard]] std::optional<Fill>
    fill_at_market(const ReplayEvent &event, const WorkingOrder &order,
                   [[maybe_unused]] const MarketTimestamp accepted_at,
                   [[maybe_unused]] const OrderAcceptanceCutoff cutoff,
                   const ExecutionId execution_id) {
        const auto *market = std::get_if<MarketEvent>(&event.payload());
        if (market == nullptr || market->instrument_id != stock ||
            order.open_quantity().scaled_units() == 0) {
            return std::nullopt;
        }
        return Fill::from_execution(execution_id, order.id(), stock,
                                    order.request().side(), market->price,
                                    order.open_quantity(), event.available_at());
    }

    [[nodiscard]] std::optional<Fill>
    fill_one_share_at_market(const ReplayEvent &event, const WorkingOrder &order,
                             [[maybe_unused]] const MarketTimestamp accepted_at,
                             [[maybe_unused]] const OrderAcceptanceCutoff cutoff,
                             const ExecutionId execution_id) {
        const auto *market = std::get_if<MarketEvent>(&event.payload());
        if (market == nullptr || market->instrument_id != stock ||
            order.open_quantity().scaled_units() == 0) {
            return std::nullopt;
        }
        constexpr auto one_share = must_have_value(Quantity::from_scaled_units(1));
        return Fill::from_execution(execution_id, order.id(), stock,
                                    order.request().side(), market->price, one_share,
                                    event.available_at());
    }

    [[nodiscard]] CashPosting trade_cash(const Fill &fill) {
        // This fixture always fills two shares at 10.00, a debit of 20.00.
        return CashPosting{
                .amount = must_have_value(Money::from_scaled_units(usd, -2'000, 2)),
                .source = fill.execution_id(),
                .posting_time = fill.executed_at(),
        };
    }

    [[nodiscard]] CashPosting trade_cash_per_share(const Fill &fill) {
        // This fixture fills one share at 10.00 per execution.
        return CashPosting{
                .amount = must_have_value(Money::from_scaled_units(usd, -1'000, 2)),
                .source = fill.execution_id(),
                .posting_time = fill.executed_at(),
        };
    }

    [[nodiscard]] bool has_cash(const PortfolioLedger &ledger,
                                const Money expected) {
        const auto actual = ledger.cash(expected.currency_id());
        return actual && actual->scaled_units() == expected.scaled_units() &&
               actual->decimal_places() == expected.decimal_places();
    }

    /** @brief Accounted partial fills update reserves before the next risk admission. */
    bool accounted_partial_fill_updates_the_risk_snapshot() {
        constexpr auto one_share = must_have_value(Quantity::from_scaled_units(1));
        constexpr auto observer_key = OrderSubmissionId{.sequence = 2, .submitter = OrderSubmitterId{1}};
        constexpr auto later_observer_key =
                OrderSubmissionId{.sequence = 3, .submitter = OrderSubmitterId{1}};
        constexpr auto observer_request = must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, one_share));
        const auto reserve = must_have_value(Money::from_scaled_units(usd, 6'000, 2));
        const std::array reserves{reserve};
        constexpr auto fee = must_have_value(Money::from_scaled_units(usd, 100, 2));
        const auto cash_model = [](const Fill &fill, const WorkingOrder &, const WorkingOrder &) {
            return trade_cash_per_share(fill);
        };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        std::array<std::int64_t, 3> observed_reserves{};
        std::size_t gate_calls = 0;
        const HardRiskGate gate{ReservationAuditGate{.reserved_units = &observed_reserves,
                                                     .calls = &gate_calls}};
        FlatPerOrderFeeModel fees{fee, commission, FlatPerOrderFeeTiming::FirstFill};
        bool accepted = false;
        bool partial_state_visible = false;
        bool canceled = false;
        const auto replayed = replay_with_accounting(
                feed, fill_one_share_at_market, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at) {
                        accepted = context.submit_reserved(
                                                  submission, request, reserves,
                                                  CapitalReservationRemainderPolicy::ProportionalToOpenQuantity)
                                           .has_value();
                        return;
                    }
                    if (std::holds_alternative<Fill>(event.payload())) {
                        const auto order = context.order(OrderId{1});
                        const auto cash = context.cash(usd);
                        const auto position = context.position(stock);
                        partial_state_visible = order &&
                                                order->status() == OrderStatus::PartiallyFilled &&
                                                order->open_quantity().scaled_units() == 1U &&
                                                cash && cash->scaled_units() == 98'900 &&
                                                position && position->quantity().scaled_units() == 1U;
                        static_cast<void>(context.submit(observer_key, observer_request));
                        canceled = context.cancel(
                                                  OrderCancelRequestId{
                                                          .sequence = 1,
                                                          .submitter = OrderSubmitterId{1}},
                                                  OrderId{1})
                                           .has_value();
                        static_cast<void>(context.submit(later_observer_key, observer_request));
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && accepted && partial_state_visible && canceled && gate_calls == 3U &&
               observed_reserves == std::array<std::int64_t, 3>{0, 3'000, 100};
    }

    /** @brief Deferred fee posting releases its order reserve before strategy visibility. */
    bool deferred_fee_posting_releases_its_reserve_before_strategy_callback() {
        constexpr auto observer_key =
                OrderSubmissionId{.sequence = 2, .submitter = OrderSubmitterId{1}};
        constexpr auto later_observer_key =
                OrderSubmissionId{.sequence = 3, .submitter = OrderSubmitterId{1}};
        constexpr auto observer_request = must_have_value(
                OrderRequest::market(stock, OrderSide::Buy, two_shares));
        constexpr auto no_immediate_fee =
                must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto deferred_amount =
                must_have_value(Money::from_scaled_units(jpy, 100, 0));
        constexpr auto opening_jpy =
                must_have_value(Money::from_scaled_units(jpy, 1'000, 0));
        constexpr auto expected_jpy =
                must_have_value(Money::from_scaled_units(jpy, 900, 0));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash) ||
            !ledger.open_cash_balance(opening_jpy)) {
            return false;
        }
        std::array<std::int64_t, 3> observed_reserves{};
        std::size_t gate_calls = 0;
        const HardRiskGate gate{ReservationAuditGate{.reserved_units = &observed_reserves,
                                                     .calls = &gate_calls}};
        ObservedFeeModel fees{no_immediate_fee, deferred_amount, deferred_fee_at};
        bool submitted = false;
        bool deferred_fee_visible = false;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        const auto replayed = replay_with_accounting(
                feed, fill_at_market, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at) {
                        submitted = context.submit(submission, request).has_value();
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        const auto observer = context.submit(observer_key, observer_request);
                        if (observer && must_have_value(observer).order_id) {
                            static_cast<void>(context.cancel(
                                    OrderCancelRequestId{.sequence = 1,
                                                         .submitter = OrderSubmitterId{1}},
                                    *must_have_value(observer).order_id));
                        }
                    } else if (const auto *fee = std::get_if<FeePosting>(&event.payload());
                               fee != nullptr && fee->posting_time == deferred_fee_at) {
                        const auto receipt = context.submit(later_observer_key, observer_request);
                        const auto cash = context.cash(jpy);
                        deferred_fee_visible = receipt.has_value() && cash &&
                                               cash->scaled_units() == 900;
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, gate);
        return replayed && submitted && deferred_fee_visible && fees.commits == 1 &&
               gate_calls == 3 &&
               observed_reserves == std::array<std::int64_t, 3>{0, 100, 0} &&
               has_cash(ledger, expected_jpy);
    }

    [[nodiscard]] bool is_ledger_error(const TradePostingError &error,
                                       const LedgerError expected) {
        const auto *ledger_error = std::get_if<LedgerError>(&error);
        return ledger_error != nullptr && *ledger_error == expected;
    }

    [[nodiscard]] bool
    has_ledger_error(const Result<void, AccountingReplayError> &result,
                     const LedgerError expected) {
        if (result) {
            return false;
        }
        const auto *posting_error = std::get_if<TradePostingError>(&result.error());
        return posting_error != nullptr && is_ledger_error(*posting_error, expected);
    }

    [[nodiscard]] bool
    has_cash_error(const Result<void, AccountingReplayError> &result,
                   const CashBalanceError expected) {
        if (result) {
            return false;
        }
        const auto *posting_error = std::get_if<TradePostingError>(&result.error());
        const auto *cash_error = posting_error != nullptr
                                         ? std::get_if<CashBalanceError>(posting_error)
                                         : nullptr;
        return cash_error != nullptr && *cash_error == expected;
    }

    [[nodiscard]] bool
    has_ledger_error(const Result<TradePostingStatus, TradePostingError> &result,
                     const LedgerError expected) {
        return !result && is_ledger_error(result.error(), expected);
    }

    /**
     * @brief Advances strategy-visible state once per delivered fill report.
     *
     * One observation commits two fills before their reports are dispatched.
     * Its first report must expose only the first fill, while the second report
     * and the market callback must expose both fills.
     */
    bool strategy_visibility_advances_one_fill_report_at_a_time() {
        constexpr auto one_share = must_have_value(Quantity::from_scaled_units(1));
        constexpr auto one_share_order =
                must_have_value(OrderRequest::market(stock, OrderSide::Buy, one_share));
        constexpr OrderSubmissionId first_key{.sequence = 11,
                                              .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId second_key{.sequence = 12,
                                               .submitter = OrderSubmitterId{1}};
        constexpr std::array input{observation(accepted_at, price),
                                   observation(executed_at, price)};
        constexpr auto no_usd_fee = must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto jpy_fee = must_have_value(Money::from_scaled_units(jpy, 100, 0));
        constexpr auto opening_jpy = must_have_value(Money::from_scaled_units(jpy, 1'000, 0));

        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash) ||
            !ledger.open_cash_balance(opening_jpy)) {
            return false;
        }
        ObservedFeeModel fees{no_usd_fee, jpy_fee, executed_at};
        bool valid = true;
        std::size_t reports = 0;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) {
            return trade_cash_per_share(fill);
        };
        const auto replayed = replay_with_accounting(
                input, fill_one_share_at_market, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at) {
                        valid = context.submit(first_key, one_share_order).has_value() &&
                                context.submit(second_key, one_share_order).has_value();
                        return;
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++reports;
                        const auto first = context.order(OrderId{1});
                        const auto second = context.order(OrderId{2});
                        const auto cash = context.cash(usd);
                        const auto jpy_cash = context.cash(jpy);
                        const auto position = context.position(stock);
                        const auto first_report = fill->order_id() == OrderId{1};
                        valid = valid && first && first->status() == OrderStatus::Filled &&
                                second &&
                                second->status() == (first_report ? OrderStatus::Working
                                                                  : OrderStatus::Filled) &&
                                cash &&
                                cash->scaled_units() == (first_report ? 99'000 : 98'000) &&
                                jpy_cash &&
                                jpy_cash->scaled_units() == (first_report ? 900 : 800) &&
                                position && position->side() == PositionSide::Long &&
                                position->quantity().scaled_units() == (first_report ? 1 : 2);
                        return;
                    }
                    if (event.available_at() == executed_at) {
                        const auto cash = context.cash(usd);
                        const auto jpy_cash = context.cash(jpy);
                        const auto position = context.position(stock);
                        valid = valid && cash && cash->scaled_units() == 98'000 && position &&
                                jpy_cash && jpy_cash->scaled_units() == 800 &&
                                position->quantity().scaled_units() == 2;
                    }
                });

        constexpr auto expected_cash =
                must_have_value(Money::from_scaled_units(usd, 98'000, 2));
        constexpr auto expected_jpy_cash =
                must_have_value(Money::from_scaled_units(jpy, 800, 0));
        const auto final_position = ledger.position(stock);
        return replayed && valid && reports == 2 && fees.commits == 2 &&
               has_cash(ledger, expected_cash) &&
               has_cash(ledger, expected_jpy_cash) && final_position &&
               final_position->quantity().scaled_units() == 2;
    }

    template <typename Policy>
    bool successful_replay_commits_accounting_before_strategy_observes_it(
            const std::array<ReplayEvent, 2> &input, Policy &policy) {
        constexpr auto fee_amount = must_have_value(Money::from_scaled_units(usd, 100, 2));
        constexpr auto deferred_amount = must_have_value(Money::from_scaled_units(usd, 25, 2));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{fee_amount, deferred_amount, deferred_fee_at};
        bool submitted = false;
        bool saw_committed_state = false;
        bool saw_deferred_state = false;
        std::size_t fill_reports = 0;
        std::size_t deferred_fee_reports = 0;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        const auto replayed = replay_with_accounting(
                input, policy, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at) {
                        const auto receipt = context.submit(submission, request);
                        submitted = receipt && must_have_value(receipt).order_id.has_value();
                    } else if (std::holds_alternative<MarketEvent>(event.payload()) ||
                               std::holds_alternative<TradePrintEvent>(event.payload())) {
                        const auto cash = context.cash(usd);
                        const auto position = context.position(stock);
                        saw_committed_state = cash && cash->scaled_units() == 97'900 &&
                                              position &&
                                              position->side() == PositionSide::Long &&
                                              position->quantity().scaled_units() == 2;
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        ++fill_reports;
                    } else if (const auto *fee =
                                       std::get_if<FeePosting>(&event.payload())) {
                        const auto cash = context.cash(usd);
                        saw_deferred_state = event.available_at() == deferred_fee_at &&
                                             fee->posting_time == deferred_fee_at &&
                                             fee->amount.scaled_units() == 25 && cash &&
                                             cash->scaled_units() == 97'875;
                        ++deferred_fee_reports;
                    }
                });

        constexpr auto expected_cash =
                must_have_value(Money::from_scaled_units(usd, 97'875, 2));
        if (!replayed || !submitted || !saw_committed_state || !saw_deferred_state ||
            fill_reports != 1 || deferred_fee_reports != 1 || fees.commits != 1 ||
            !has_cash(ledger, expected_cash)) {
            return false;
        }

        constexpr auto fill =
                must_have_value(Fill::from_execution(
                        ExecutionId{1}, OrderId{1}, stock, OrderSide::Buy, price,
                        two_shares, executed_at));
        const auto posting = trade_cash(fill);
        constexpr auto fee = FeePosting{
                .amount = fee_amount,
                .posting_time = executed_at,
                .attribution = OrderId{1},
                .category_id = commission,
        };
        const std::array fees_for_retry{fee};
        const auto retry =
                ledger.apply_trade_with_fees(fill, posting, fees_for_retry);
        if (!retry || must_have_value(retry) != TradePostingStatus::AlreadyApplied ||
            !has_cash(ledger, expected_cash)) {
            return false;
        }

        auto changed_fee = fee;
        changed_fee.amount = must_have_value(Money::from_scaled_units(usd, 101, 2));
        const std::array conflicting_fees{changed_fee};
        const auto conflict =
                ledger.apply_trade_with_fees(fill, posting, conflicting_fees);
        return has_ledger_error(conflict, LedgerError::ConflictingExecution) &&
               has_cash(ledger, expected_cash);
    }

    bool rejected_fee_rolls_back_trade_and_does_not_publish_a_fill() {
        constexpr auto fee_amount = must_have_value(Money::from_scaled_units(jpy, 100, 0));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{fee_amount};
        std::size_t strategy_calls = 0;
        std::size_t fill_reports = 0;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        const auto replayed = replay_with_accounting(
                feed, fill_at_market, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    ++strategy_calls;
                    fill_reports += std::holds_alternative<Fill>(event.payload());
                    if (event.available_at() == accepted_at) {
                        (void)context.submit(submission, request);
                    }
                });

        return has_ledger_error(replayed, LedgerError::CashBalanceMissing) &&
               strategy_calls == 1 && fill_reports == 0 && fees.commits == 0 &&
               has_cash(ledger, opening_cash) && !ledger.position(stock);
    }

    bool pre_execution_fee_rejects_the_fill_transaction() {
        constexpr auto no_execution_fee = must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto early_amount = must_have_value(Money::from_scaled_units(usd, 100, 2));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{no_execution_fee, early_amount, accepted_at};
        std::size_t strategy_calls = 0;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        const auto replayed = replay_with_accounting(
                feed, fill_at_market, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    ++strategy_calls;
                    if (event.available_at() == accepted_at) {
                        (void)context.submit(submission, request);
                    }
                });

        return has_ledger_error(replayed, LedgerError::FeePostingTimeMismatch) &&
               strategy_calls == 1 && fees.commits == 0 &&
               has_cash(ledger, opening_cash) && !ledger.position(stock);
    }

    bool failed_deferred_fee_keeps_the_prior_execution_and_cash_unchanged() {
        constexpr auto no_execution_fee = must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto deferred_amount =
                must_have_value(Money::from_scaled_units(jpy, 100, 0));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{no_execution_fee, deferred_amount, deferred_fee_at};
        std::size_t strategy_calls = 0;
        std::size_t fee_reports = 0;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        const auto replayed = replay_with_accounting(
                feed, fill_at_market, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    ++strategy_calls;
                    fee_reports += std::holds_alternative<FeePosting>(event.payload());
                    if (event.available_at() == accepted_at) {
                        (void)context.submit(submission, request);
                    }
                });

        const auto position = ledger.position(stock);
        return has_ledger_error(replayed, LedgerError::CashBalanceMissing) &&
               strategy_calls == 3 && fee_reports == 0 && fees.commits == 1 &&
               has_cash(ledger, must_have_value(Money::from_scaled_units(usd, 98'000, 2))) &&
               !ledger.cash(jpy) && position &&
               position->side() == PositionSide::Long &&
               position->quantity().scaled_units() == 2;
    }

    bool overflowing_deferred_fee_keeps_cash_unchanged() {
        constexpr auto opening = must_have_value(Money::from_scaled_units(usd, -2, 2));
        constexpr auto no_execution_fee = must_have_value(Money::from_scaled_units(usd, 0, 2));
        constexpr auto deferred_amount =
                must_have_value(Money::from_scaled_units(
                        usd, std::numeric_limits<std::int64_t>::max(), 2));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening)) {
            return false;
        }
        ObservedFeeModel fees{no_execution_fee, deferred_amount, deferred_fee_at};
        std::size_t strategy_calls = 0;
        std::size_t fee_reports = 0;
        const auto zero_cash_model = [](const Fill &fill, const WorkingOrder &,
                                        const WorkingOrder &) {
            return CashPosting{
                    .amount = must_have_value(Money::from_scaled_units(usd, 0, 2)),
                    .source = fill.execution_id(),
                    .posting_time = fill.executed_at(),
            };
        };
        const auto replayed = replay_with_accounting(
                feed, fill_at_market, zero_cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    ++strategy_calls;
                    fee_reports += std::holds_alternative<FeePosting>(event.payload());
                    if (event.available_at() == accepted_at) {
                        (void)context.submit(submission, request);
                    }
                });

        const auto position = ledger.position(stock);
        return has_cash_error(replayed, CashBalanceError::AmountOutOfRange) &&
               strategy_calls == 3 && fee_reports == 0 && fees.commits == 1 &&
               has_cash(ledger, opening) && position &&
               position->side() == PositionSide::Long &&
               position->quantity().scaled_units() == 2;
    }

    bool flat_order_fee_obeys_partial_fill_timing(
            const FlatPerOrderFeeTiming timing, const std::int64_t first_fill_cash) {
        constexpr auto fee_amount = must_have_value(Money::from_scaled_units(usd, 100, 2));
        constexpr auto completed_cash =
                must_have_value(Money::from_scaled_units(usd, 97'900, 2));
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        FlatPerOrderFeeModel fees{fee_amount, commission, timing};
        std::optional<OrderId> order_id;
        bool submitted = false;
        bool saw_partial = false;
        bool saw_completed = false;
        std::size_t fill_reports = 0;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) {
            return trade_cash_per_share(fill);
        };
        const auto replayed = replay_with_accounting(
                partial_fill_feed, fill_one_share_at_market, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at) {
                        const auto receipt = context.submit(submission, request);
                        submitted = receipt && must_have_value(receipt).order_id.has_value();
                        if (submitted) {
                            order_id = must_have_value(receipt).order_id;
                        }
                        return;
                    }
                    if (std::holds_alternative<Fill>(event.payload())) {
                        ++fill_reports;
                        return;
                    }
                    const auto *market = std::get_if<MarketEvent>(&event.payload());
                    if (!market || !order_id || context.now() != event.available_at()) {
                        return;
                    }
                    const auto cash = context.cash(usd);
                    const auto order = context.order(*order_id);
                    const auto position = context.position(stock);
                    if (market->timestamp == executed_at) {
                        saw_partial = cash && cash->scaled_units() == first_fill_cash &&
                                      order &&
                                      order->status() == OrderStatus::PartiallyFilled &&
                                      order->filled_quantity().scaled_units() == 1 &&
                                      position && position->side() == PositionSide::Long &&
                                      position->quantity().scaled_units() == 1;
                    } else if (market->timestamp == second_fill_at) {
                        saw_completed = cash && cash->scaled_units() == 97'900 && order &&
                                        order->status() == OrderStatus::Filled &&
                                        order->filled_quantity().scaled_units() == 2 &&
                                        position && position->side() == PositionSide::Long &&
                                        position->quantity().scaled_units() == 2;
                    }
                });

        return replayed && submitted && saw_partial && saw_completed &&
               fill_reports == 2 && has_cash(ledger, completed_cash);
    }

    bool built_in_flat_fee_waits_for_the_configured_fill_transition() {
        return flat_order_fee_obeys_partial_fill_timing(
                       FlatPerOrderFeeTiming::FirstFill, 98'900) &&
               flat_order_fee_obeys_partial_fill_timing(
                       FlatPerOrderFeeTiming::OrderFilled, 99'000);
    }

    bool accounting_replay_skips_crossed_quotes_by_default() {
        const std::array input{observation(accepted_at, price),
                               quote_observation(executed_at, 1'001, 1'000)};
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        constexpr auto fee = must_have_value(Money::from_scaled_units(usd, 100, 2));
        ObservedFeeModel fees{fee};
        std::optional<OrderId> order_id;
        std::size_t policy_calls = 0;
        std::size_t fill_reports = 0;
        bool submitted = false;
        bool quote_left_order_working = false;
        const auto policy = [&](const ReplayEvent &event, const WorkingOrder &order,
                                MarketTimestamp, OrderAcceptanceCutoff,
                                ExecutionId execution) -> std::optional<Fill> {
            const auto *quote = std::get_if<QuoteEvent>(&event.payload());
            if (!quote) {
                return std::nullopt;
            }
            ++policy_calls;
            return Fill::from_execution(execution, order.id(), stock, OrderSide::Buy,
                                        quote->top_of_book.ask->price,
                                        order.open_quantity(), event.available_at());
        };
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        const auto replayed = replay_with_accounting(
                input, policy, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *market = std::get_if<MarketEvent>(&event.payload());
                        market && market->timestamp == accepted_at) {
                        const auto receipt = context.submit(submission, request);
                        submitted = receipt && must_have_value(receipt).order_id.has_value();
                        if (submitted) {
                            order_id = must_have_value(receipt).order_id;
                        }
                    } else if (std::holds_alternative<QuoteEvent>(event.payload()) &&
                               order_id) {
                        const auto order = context.order(*order_id);
                        quote_left_order_working =
                                order && order->status() == OrderStatus::Working;
                    } else if (std::holds_alternative<Fill>(event.payload())) {
                        ++fill_reports;
                    }
                });
        if (!replayed || !submitted || !quote_left_order_working ||
            policy_calls != 0 || fill_reports != 0 || fees.commits != 0 ||
            !has_cash(ledger, opening_cash) || ledger.position(stock)) {
            return false;
        }

        const std::array strict_input{quote_observation(executed_at, 1'001, 1'000)};
        PortfolioLedger strict_ledger;
        if (!strict_ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        std::size_t strict_strategy_calls = 0;
        const auto strict_result = replay_with_accounting(
                strict_input, policy, cash_model, fees, strict_ledger,
                [&](const ReplayEvent &, const ExecutionReplayContext &) {
                    ++strict_strategy_calls;
                },
                0,
                QuoteQualityPolicy{
                        .invalid_quote_action = QuoteQualityAction::StopReplay,
                        .maximum_quote_age = std::nullopt,
                });
        const auto *diagnostic =
                strict_result
                        ? nullptr
                        : std::get_if<QuoteQualityDiagnostic>(&strict_result.error());
        return diagnostic != nullptr &&
               diagnostic->spread_state == SpreadState::Crossed &&
               diagnostic->issue == QuoteQualityIssue::Crossed &&
               diagnostic->action == QuoteQualityAction::StopReplay &&
               strict_strategy_calls == 0 && policy_calls == 0 && fees.commits == 0 &&
               has_cash(strict_ledger, opening_cash) &&
               !strict_ledger.position(stock);
    }

    bool standing_arrival_commits_accounting_before_its_report(
            const bool reject = false) {
        struct BudgetPolicy {
            FreshStandingQuotePolicy quote_policy;
            unsigned attempts{};
            unsigned commits{};

            explicit BudgetPolicy(FreshStandingQuotePolicy policy) noexcept
                : quote_policy{policy} {}

            std::optional<Fill> on_order_arrival(const QuoteEvent &quote,
                                                 const WorkingOrder &order,
                                                 const MarketTimestamp now,
                                                 const ExecutionId execution) {
                ++attempts;
                return commits == 0
                               ? quote_policy.on_order_arrival(quote, order, now, execution)
                               : std::nullopt;
            }
            void on_fill_applied([[maybe_unused]] const Fill &fill) noexcept {
                ++commits;
            }
        };
        BudgetPolicy policy{must_have_value(FreshStandingQuotePolicy::create(
                0ns, UnknownQuoteSizeRule::AssumeFullRemainder))};
        constexpr std::array input{quote_observation(accepted_at, 999, 1'000),
                                   observation(executed_at, price)};
        PortfolioLedger ledger;
        if (!reject && !ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{must_have_value(Money::from_scaled_units(usd, 100, 2))};
        bool submitted = false;
        bool reported = false;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        const auto replayed = replay_with_accounting(
                input, policy, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<QuoteEvent>(event.payload())) {
                        const auto receipt = context.submit(submission, request);
                        const auto second = context.submit(
                                OrderSubmissionId{.sequence = 2,
                                                  .submitter = submission.submitter},
                                request);
                        submitted = receipt && must_have_value(receipt).order_id && second &&
                                    must_have_value(second).is_new;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        const auto order = context.order(fill->order_id());
                        const auto cash = context.cash(usd);
                        reported = !reported && fill->order_id() == OrderId{1} && order &&
                                   order->status() == OrderStatus::Filled &&
                                   policy.commits == 1 &&
                                   context.position(stock).has_value() && fees.commits == 1 &&
                                   cash && cash->scaled_units() == 97'900 &&
                                   has_cash(ledger,
                                            must_have_value(Money::from_scaled_units(usd, 97'900, 2)));
                    } else {
                        submitted =
                                submitted &&
                                context
                                        .submit(OrderSubmissionId{.sequence = 3,
                                                                  .submitter = submission.submitter},
                                                request)
                                        .has_value();
                    }
                });
        if (reject) {
            return !replayed && submitted && !reported && policy.attempts == 1 &&
                   policy.commits == 0 && fees.commits == 0 && !ledger.position(stock);
        }
        // The third attempt comes from the later strategy callback after the
        // standing quote has become stale; it must not increase committed fills.
        const bool passed = replayed && submitted && reported &&
                            policy.attempts == 3 && policy.commits == 1;
        return passed;
    }

    struct RejectExecutionCapital {
        mutable std::size_t calls{};

        [[nodiscard]] CapitalExecutionResult evaluate_execution(
                const CapitalExecutionSnapshot &snapshot,
                const CapitalExecutionCandidate &candidate) const noexcept {
            static_cast<void>(snapshot);
            ++calls;
            return CapitalExecutionResult::success(CapitalExecutionDecision::reject(
                    CapitalPolicyDiagnostic{
                            .error = CapitalPolicyError::InsufficientExecutionCapital,
                            .as_of = candidate.fill.executed_at(),
                            .instrument_id = candidate.fill.instrument_id(),
                            .currency_id = usd,
                    }));
        }
    };

    /** @brief Rejects a fill without committing its staged order, fees, or ledger changes. */
    bool execution_capital_rejection_rolls_back_fill_and_preserves_order() {
        constexpr std::array input{observation(accepted_at, price),
                                   observation(executed_at, price)};
        const auto policy = [](const ReplayEvent &event, const WorkingOrder &order,
                               [[maybe_unused]] const MarketTimestamp accepted_at,
                               const OrderAcceptanceCutoff,
                               const ExecutionId execution) {
            return Fill::from_execution(execution, order.id(), stock, order.request().side(),
                                        price, order.open_quantity(), event.available_at());
        };
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{must_have_value(Money::from_scaled_units(usd, 100, 2))};
        RejectExecutionCapital capital;
        std::optional<OrderId> accepted_order;
        bool observed_unfilled = false;
        const auto replayed = replay_with_accounting(
                input, policy, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at) {
                        const auto receipt = context.submit(submission, request);
                        if (receipt) {
                            accepted_order = must_have_value(receipt).order_id;
                        }
                    } else if (event.available_at() == executed_at) {
                        const auto order = accepted_order ? context.order(*accepted_order)
                                                          : std::nullopt;
                        observed_unfilled = observed_unfilled ||
                                            (order && order->status() == OrderStatus::Working &&
                                             order->filled_quantity().scaled_units() == 0 &&
                                             !context.position(stock) && fees.commits == 0 &&
                                             ledger.cash(usd) == opening_cash);
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, detail::NoHardRiskGate{},
                capital);
        return replayed && accepted_order == OrderId{1} && observed_unfilled &&
               capital.calls == 1 && fees.commits == 0 && !ledger.position(stock) &&
               ledger.cash(usd) == opening_cash;
    }

    struct ReduceExecutionCapital {
        mutable std::array<std::uint64_t, 2> quantities{};
        mutable std::size_t calls{};

        [[nodiscard]] CapitalExecutionResult evaluate_execution(
                const CapitalExecutionSnapshot &,
                const CapitalExecutionCandidate &candidate) const noexcept {
            if (calls < quantities.size()) {
                quantities.at(calls) = candidate.fill.quantity().scaled_units();
            }
            ++calls;
            if (candidate.fill.quantity().scaled_units() > 1) {
                return CapitalExecutionResult::success(CapitalExecutionDecision::reduce_to(
                        must_have_value(Quantity::from_scaled_units(1))));
            }
            return CapitalExecutionResult::success(CapitalExecutionDecision::accept());
        }
    };

    struct FullFillObservationPolicy {
        [[nodiscard]] bool supports_time_in_force(const OrderRequest &) const noexcept {
            return true;
        }

        [[nodiscard]] bool execution_attempt(
                const ReplayEvent &event, const WorkingOrder &,
                const MarketTimestamp accepted_at, const OrderAcceptanceCutoff) const noexcept {
            return event.available_at() > accepted_at;
        }

        [[nodiscard]] std::optional<Fill> operator()(
                const ReplayEvent &event, const WorkingOrder &order,
                [[maybe_unused]] const MarketTimestamp accepted_at,
                const OrderAcceptanceCutoff, const ExecutionId execution) const noexcept {
            return Fill::from_execution(execution, order.id(), stock, order.request().side(),
                                        price, order.open_quantity(), event.available_at());
        }
    };

    /** @brief Recomputes fees and commits only the affordable quantity before canceling its remainder. */
    bool execution_capital_reduction_rebuilds_exact_fill_transaction() {
        constexpr std::array input{observation(accepted_at, price),
                                   observation(executed_at, price)};
        FullFillObservationPolicy policy;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash_per_share(fill); };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{must_have_value(Money::from_scaled_units(usd, 100, 2))};
        ReduceExecutionCapital capital;
        std::optional<OrderId> accepted_order;
        bool observed_partial_close = false;
        const auto replayed = replay_with_accounting(
                input, policy, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at) {
                        const auto receipt = context.submit(submission, request);
                        if (receipt) {
                            accepted_order = must_have_value(receipt).order_id;
                        }
                    }
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        const auto order = accepted_order ? context.order(*accepted_order)
                                                          : std::nullopt;
                        const auto position = context.position(stock);
                        observed_partial_close = fill->quantity().scaled_units() == 1 && order &&
                                                 order->status() == OrderStatus::Canceled &&
                                                 order->closure_reason() ==
                                                         OrderClosureReason::CapitalPolicy &&
                                                 position &&
                                                 position->quantity().scaled_units() == 1;
                    }
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, detail::NoHardRiskGate{},
                capital);
        return replayed && accepted_order == OrderId{1} && observed_partial_close &&
               capital.calls == 2 && capital.quantities.at(0) == 2 &&
               capital.quantities.at(1) == 1 && fees.commits == 1 &&
               ledger.cash(usd) == must_have_value(Money::from_scaled_units(usd, 98'900, 2));
    }

    /** @brief Cancels a FOK order when capital policy will only allow a partial fill. */
    bool execution_capital_reduction_cancels_fill_or_kill_without_filling() {
        constexpr std::array input{observation(accepted_at, price),
                                   observation(executed_at, price)};
        constexpr auto fok_request = must_have_value(OrderRequest::market(
                stock, OrderSide::Buy, two_shares, OrderValidity::fill_or_kill()));
        FullFillObservationPolicy policy;
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) { return trade_cash(fill); };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{must_have_value(Money::from_scaled_units(usd, 100, 2))};
        ReduceExecutionCapital capital;
        std::optional<OrderId> accepted_order;
        std::optional<std::size_t> submission_error;
        bool observed_capital_cancel = false;
        bool observed_fill = false;
        const auto replayed = replay_with_accounting(
                input, policy, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == accepted_at && !accepted_order) {
                        const auto receipt = context.submit(submission, fok_request);
                        if (receipt) {
                            accepted_order = must_have_value(receipt).order_id;
                        } else {
                            submission_error = receipt.error().index();
                        }
                    }
                    if (const auto *update = std::get_if<OrderUpdate>(&event.payload())) {
                        const auto order = update->order_id()
                                                   ? context.order(*update->order_id())
                                                   : std::nullopt;
                        observed_capital_cancel =
                                observed_capital_cancel ||
                                (update->order_id() == accepted_order &&
                                 update->status() == OrderStatus::Canceled &&
                                 update->closure_reason() == OrderClosureReason::CapitalPolicy &&
                                 order && order->status() == OrderStatus::Canceled);
                    }
                    observed_fill = observed_fill || std::holds_alternative<Fill>(event.payload());
                },
                0, {}, {}, {}, nullptr, DefaultOrderValidationPolicy{}, detail::NoHardRiskGate{},
                capital);
        const auto final_order = accepted_order ? ledger.position(stock) : std::nullopt;
        const bool passed = replayed && accepted_order == OrderId{1} && observed_capital_cancel &&
                            !observed_fill && capital.calls == 1 && fees.commits == 0 &&
                            !final_order && ledger.cash(usd) == opening_cash;
        if (!passed) {
            std::fprintf(stderr,
                         "FOK capital: replay=%d order=%d submit-error=%zu cancel=%d fill=%d calls=%zu fees=%zu position=%d cash=%d\n",
                         replayed.has_value(), accepted_order == OrderId{1},
                         submission_error.value_or(999), observed_capital_cancel, observed_fill,
                         capital.calls, fees.commits, final_order.has_value(),
                         ledger.cash(usd) == opening_cash);
        }
        return passed;
    }

} // namespace

int main() try {
    const auto check = [](const char *name, const bool passed) {
        if (!passed) {
            std::fputs("Replay accounting check failed: ", stderr);
            std::fputs(name, stderr);
            std::fputc('\n', stderr);
        }
        return passed;
    };
    constexpr std::array print_feed{
            observation(accepted_at, price),
            must_have_value(ReplayEvent::from_payload(
                    TradePrintEvent{
                            .trade = Trade{.price = price, .size = two_shares},
                            .timestamp = accepted_at + 1ns,
                            .instrument_id = stock,
                    },
                    executed_at)),
    };
    auto print_policy = must_have_value(NextTradePrintPolicy::create(
            TradePrintLimitRule::TouchOrBetter,
            UnknownTradeSizeRule::WaitForKnownSize));
    if (!check("strategy visibility", strategy_visibility_advances_one_fill_report_at_a_time()) ||
        !check("market fill accounting", successful_replay_commits_accounting_before_strategy_observes_it(
                                                 feed, fill_at_market)) ||
        !check("accounted partial reserve update", accounted_partial_fill_updates_the_risk_snapshot()) ||
        !check("deferred fee reserve release",
               deferred_fee_posting_releases_its_reserve_before_strategy_callback()) ||
        !check("trade print accounting", successful_replay_commits_accounting_before_strategy_observes_it(
                                                 print_feed, print_policy)) ||
        !check("fee rollback", rejected_fee_rolls_back_trade_and_does_not_publish_a_fill()) ||
        !check("pre-execution fee rejection", pre_execution_fee_rejects_the_fill_transaction()) ||
        !check("deferred fee rollback", failed_deferred_fee_keeps_the_prior_execution_and_cash_unchanged()) ||
        !check("deferred fee overflow", overflowing_deferred_fee_keeps_cash_unchanged()) ||
        !check("flat fee timing", built_in_flat_fee_waits_for_the_configured_fill_transition()) ||
        !check("crossed quote handling", accounting_replay_skips_crossed_quotes_by_default()) ||
        !check("standing quote accounting", standing_arrival_commits_accounting_before_its_report()) ||
        !check("standing quote rollback", standing_arrival_commits_accounting_before_its_report(true)) ||
        !check("execution capital rejection",
               execution_capital_rejection_rolls_back_fill_and_preserves_order()) ||
        !check("execution capital reduction",
               execution_capital_reduction_rebuilds_exact_fill_transaction()) ||
        !check("capital-reduced FOK cancellation",
               execution_capital_reduction_cancels_fill_or_kill_without_filling())) {
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
