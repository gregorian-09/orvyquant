#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/headers/execution/fresh_standing_quote.hpp"
#include "orvyquant/domain/headers/execution/next_trade_print.hpp"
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

    constexpr InstrumentId stock{42};
    constexpr CurrencyId usd{1};
    constexpr CurrencyId jpy{2};
    constexpr FeeCategoryId commission{1};
    constexpr MarketTimestamp accepted_at{10s};
    constexpr auto executed_at = accepted_at + 1min;
    constexpr auto second_fill_at = executed_at + 1min;
    constexpr auto deferred_fee_at = executed_at + 30s;
    constexpr auto two_shares = Quantity::from_scaled_units(2).value();
    constexpr auto request = OrderRequest::market(stock, OrderSide::Buy, two_shares).value();
    constexpr OrderSubmissionId submission{.sequence = 1, .submitter = OrderSubmitterId{1}};
    constexpr auto opening_cash = Money::from_scaled_units(usd, 100'000, 2).value();
    constexpr auto price = Price::from_scaled_units(1'000).value();

    constexpr ReplayEvent observation(const MarketTimestamp time, const Price value) {
        return ReplayEvent::from_payload(ReplayPayload{MarketEvent{
            .timestamp = time, .price = value, .instrument_id = stock}}, time).value();
    }

    constexpr ReplayEvent quote_observation(const MarketTimestamp time, const int bid_units,
                                            const int ask_units) {
        const auto book = TopOfBook{
            .bid = QuoteSide{.price = Price::from_scaled_units(bid_units).value(),
                             .displayed_size = std::nullopt},
            .ask = QuoteSide{.price = Price::from_scaled_units(ask_units).value(),
                             .displayed_size = std::nullopt},
        };
        return ReplayEvent::from_payload(ReplayPayload{QuoteEvent{
            .top_of_book = book, .timestamp = time, .instrument_id = stock}}, time).value();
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
            std::array<FeePosting, 2> entries;
            std::size_t count;

            [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
                return {entries.data(), count};
            }
        };

        Money amount;
        std::optional<Money> deferred_amount{};
        MarketTimestamp deferred_at{};
        std::size_t commits{};

        [[nodiscard]] Proposal prepare(const FeeModelEvent& event) const noexcept {
            const auto immediate = FeePosting{
                .amount = amount,
                .posting_time = event.fill.executed_at(),
                .order_id = event.fill.order_id(),
                .category_id = commission,
            };
            const auto deferred = deferred_amount
                ? FeePosting{
                    .amount = *deferred_amount,
                    .posting_time = deferred_at,
                    .order_id = event.fill.order_id(),
                    .category_id = commission,
                }
                : immediate;
            return Proposal{{immediate, deferred}, deferred_amount ? 2U : 1U};
        }

        void commit(Proposal&&) noexcept { ++commits; }
    };

    [[nodiscard]] std::optional<Fill> fill_at_market(
        const ReplayEvent& event, const WorkingOrder& order, MarketTimestamp,
        OrderAcceptanceCutoff, const ExecutionId execution_id) {
        const auto* market = std::get_if<MarketEvent>(&event.payload());
        if (!market || market->instrument_id != stock || order.open_quantity().scaled_units() == 0) {
            return std::nullopt;
        }
        return Fill::from_execution(execution_id, order.id(), stock, order.request().side(),
                                    market->price, order.open_quantity(), event.available_at());
    }

    [[nodiscard]] std::optional<Fill> fill_one_share_at_market(
        const ReplayEvent& event, const WorkingOrder& order, MarketTimestamp,
        OrderAcceptanceCutoff, const ExecutionId execution_id) {
        const auto* market = std::get_if<MarketEvent>(&event.payload());
        if (!market || market->instrument_id != stock || order.open_quantity().scaled_units() == 0) {
            return std::nullopt;
        }
        constexpr auto one_share = Quantity::from_scaled_units(1).value();
        return Fill::from_execution(execution_id, order.id(), stock, order.request().side(),
                                    market->price, one_share, event.available_at());
    }

    [[nodiscard]] CashPosting trade_cash(const Fill& fill) {
        // This fixture always fills two shares at 10.00, a debit of 20.00.
        return CashPosting{
            .amount = Money::from_scaled_units(usd, -2'000, 2).value(),
            .source = fill.execution_id(),
            .posting_time = fill.executed_at(),
        };
    }

    [[nodiscard]] CashPosting trade_cash_per_share(const Fill& fill) {
        // This fixture fills one share at 10.00 per execution.
        return CashPosting{
            .amount = Money::from_scaled_units(usd, -1'000, 2).value(),
            .source = fill.execution_id(),
            .posting_time = fill.executed_at(),
        };
    }

    [[nodiscard]] bool has_cash(const PortfolioLedger& ledger, const Money expected) {
        const auto actual = ledger.cash(expected.currency_id());
        return actual && actual->scaled_units() == expected.scaled_units() &&
               actual->decimal_places() == expected.decimal_places();
    }

    [[nodiscard]] bool is_ledger_error(const TradePostingError& error, const LedgerError expected) {
        const auto* ledger_error = std::get_if<LedgerError>(&error);
        return ledger_error && *ledger_error == expected;
    }

    [[nodiscard]] bool has_ledger_error(
        const Result<void, AccountingReplayError>& result, const LedgerError expected) {
        if (result) {
            return false;
        }
        const auto* posting_error = std::get_if<TradePostingError>(&result.error());
        return posting_error && is_ledger_error(*posting_error, expected);
    }

    [[nodiscard]] bool has_cash_error(
        const Result<void, AccountingReplayError>& result, const CashBalanceError expected) {
        if (result) {
            return false;
        }
        const auto* posting_error = std::get_if<TradePostingError>(&result.error());
        const auto* cash_error = posting_error ? std::get_if<CashBalanceError>(posting_error) : nullptr;
        return cash_error && *cash_error == expected;
    }

    [[nodiscard]] bool has_ledger_error(
        const Result<TradePostingStatus, TradePostingError>& result, const LedgerError expected) {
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
        constexpr auto one_share = Quantity::from_scaled_units(1).value();
        constexpr auto one_share_order = OrderRequest::market(stock, OrderSide::Buy, one_share).value();
        constexpr OrderSubmissionId first_key{.sequence = 11, .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId second_key{.sequence = 12, .submitter = OrderSubmitterId{1}};
        constexpr std::array input{observation(accepted_at, price), observation(executed_at, price)};
        constexpr auto no_usd_fee = Money::from_scaled_units(usd, 0, 2).value();
        constexpr auto jpy_fee = Money::from_scaled_units(jpy, 100, 0).value();
        constexpr auto opening_jpy = Money::from_scaled_units(jpy, 1'000, 0).value();

        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash) || !ledger.open_cash_balance(opening_jpy)) {
            return false;
        }
        ObservedFeeModel fees{no_usd_fee, jpy_fee, executed_at};
        bool valid = true;
        std::size_t reports = 0;
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash_per_share(fill);
        };
        const auto replayed = replay_with_accounting(input, fill_one_share_at_market, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (event.available_at() == accepted_at) {
                    valid = context.submit(first_key, one_share_order).has_value() &&
                            context.submit(second_key, one_share_order).has_value();
                    return;
                }
                if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    ++reports;
                    const auto first = context.order(OrderId{1});
                    const auto second = context.order(OrderId{2});
                    const auto cash = context.cash(usd);
                    const auto jpy_cash = context.cash(jpy);
                    const auto position = context.position(stock);
                    const auto first_report = fill->order_id() == OrderId{1};
                    valid = valid && first && first->status() == OrderStatus::Filled &&
                        second && second->status() == (first_report ? OrderStatus::Working : OrderStatus::Filled) &&
                        cash && cash->scaled_units() == (first_report ? 99'000 : 98'000) &&
                        jpy_cash && jpy_cash->scaled_units() == (first_report ? 900 : 800) &&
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

        constexpr auto expected_cash = Money::from_scaled_units(usd, 98'000, 2).value();
        constexpr auto expected_jpy_cash = Money::from_scaled_units(jpy, 800, 0).value();
        const auto final_position = ledger.position(stock);
        return replayed && valid && reports == 2 && fees.commits == 2 &&
               has_cash(ledger, expected_cash) && has_cash(ledger, expected_jpy_cash) && final_position &&
               final_position->quantity().scaled_units() == 2;
    }

    template <typename Policy>
    bool successful_replay_commits_accounting_before_strategy_observes_it(
        const std::array<ReplayEvent, 2>& input, Policy& policy) {
        constexpr auto fee_amount = Money::from_scaled_units(usd, 100, 2).value();
        constexpr auto deferred_amount = Money::from_scaled_units(usd, 25, 2).value();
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
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash(fill);
        };
        const auto replayed = replay_with_accounting(input, policy, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (event.available_at() == accepted_at) {
                    const auto receipt = context.submit(submission, request);
                    submitted = receipt && receipt.value().order_id.has_value();
                } else if (std::holds_alternative<MarketEvent>(event.payload()) ||
                           std::holds_alternative<TradePrintEvent>(event.payload())) {
                    const auto cash = context.cash(usd);
                    const auto position = context.position(stock);
                    saw_committed_state = cash && cash->scaled_units() == 97'900 && position &&
                        position->side() == PositionSide::Long && position->quantity().scaled_units() == 2;
                } else if (std::holds_alternative<Fill>(event.payload())) {
                    ++fill_reports;
                } else if (const auto* fee = std::get_if<FeePosting>(&event.payload())) {
                    const auto cash = context.cash(usd);
                    saw_deferred_state = event.available_at() == deferred_fee_at &&
                        fee->posting_time == deferred_fee_at && fee->amount.scaled_units() == 25 &&
                        cash && cash->scaled_units() == 97'875;
                    ++deferred_fee_reports;
                }
            });

        constexpr auto expected_cash = Money::from_scaled_units(usd, 97'875, 2).value();
        if (!replayed || !submitted || !saw_committed_state || !saw_deferred_state ||
            fill_reports != 1 || deferred_fee_reports != 1 ||
            fees.commits != 1 || !has_cash(ledger, expected_cash)) {
            return false;
        }

        constexpr auto fill = Fill::from_execution(ExecutionId{1}, OrderId{1}, stock,
            OrderSide::Buy, price, two_shares, executed_at).value();
        const auto posting = trade_cash(fill);
        constexpr auto fee = FeePosting{
            .amount = fee_amount,
            .posting_time = executed_at,
            .order_id = OrderId{1},
            .category_id = commission,
        };
        const std::array fees_for_retry{fee};
        const auto retry = ledger.apply_trade_with_fees(fill, posting, fees_for_retry);
        if (!retry || retry.value() != TradePostingStatus::AlreadyApplied ||
            !has_cash(ledger, expected_cash)) {
            return false;
        }

        auto changed_fee = fee;
        changed_fee.amount = Money::from_scaled_units(usd, 101, 2).value();
        const std::array conflicting_fees{changed_fee};
        const auto conflict = ledger.apply_trade_with_fees(fill, posting, conflicting_fees);
        return has_ledger_error(conflict, LedgerError::ConflictingExecution) &&
               has_cash(ledger, expected_cash);
    }

    bool rejected_fee_rolls_back_trade_and_does_not_publish_a_fill() {
        constexpr auto fee_amount = Money::from_scaled_units(jpy, 100, 0).value();
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{fee_amount};
        std::size_t strategy_calls = 0;
        std::size_t fill_reports = 0;
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash(fill);
        };
        const auto replayed = replay_with_accounting(feed, fill_at_market, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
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
        constexpr auto no_execution_fee = Money::from_scaled_units(usd, 0, 2).value();
        constexpr auto early_amount = Money::from_scaled_units(usd, 100, 2).value();
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{no_execution_fee, early_amount, accepted_at};
        std::size_t strategy_calls = 0;
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash(fill);
        };
        const auto replayed = replay_with_accounting(feed, fill_at_market, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                ++strategy_calls;
                if (event.available_at() == accepted_at) {
                    (void)context.submit(submission, request);
                }
            });

        return has_ledger_error(replayed, LedgerError::FeePostingTimeMismatch) &&
               strategy_calls == 1 && fees.commits == 0 && has_cash(ledger, opening_cash) &&
               !ledger.position(stock);
    }

    bool failed_deferred_fee_keeps_the_prior_execution_and_cash_unchanged() {
        constexpr auto no_execution_fee = Money::from_scaled_units(usd, 0, 2).value();
        constexpr auto deferred_amount = Money::from_scaled_units(jpy, 100, 0).value();
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{no_execution_fee, deferred_amount, deferred_fee_at};
        std::size_t strategy_calls = 0;
        std::size_t fee_reports = 0;
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash(fill);
        };
        const auto replayed = replay_with_accounting(feed, fill_at_market, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                ++strategy_calls;
                fee_reports += std::holds_alternative<FeePosting>(event.payload());
                if (event.available_at() == accepted_at) {
                    (void)context.submit(submission, request);
                }
            });

        const auto position = ledger.position(stock);
        return has_ledger_error(replayed, LedgerError::CashBalanceMissing) &&
               strategy_calls == 3 && fee_reports == 0 && fees.commits == 1 &&
               has_cash(ledger, Money::from_scaled_units(usd, 98'000, 2).value()) &&
               !ledger.cash(jpy) && position && position->side() == PositionSide::Long &&
               position->quantity().scaled_units() == 2;
    }

    bool overflowing_deferred_fee_keeps_cash_unchanged() {
        constexpr auto opening = Money::from_scaled_units(usd, -2, 2).value();
        constexpr auto no_execution_fee = Money::from_scaled_units(usd, 0, 2).value();
        constexpr auto deferred_amount = Money::from_scaled_units(
            usd, std::numeric_limits<std::int64_t>::max(), 2).value();
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening)) {
            return false;
        }
        ObservedFeeModel fees{no_execution_fee, deferred_amount, deferred_fee_at};
        std::size_t strategy_calls = 0;
        std::size_t fee_reports = 0;
        const auto zero_cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return CashPosting{
                .amount = Money::from_scaled_units(usd, 0, 2).value(),
                .source = fill.execution_id(),
                .posting_time = fill.executed_at(),
            };
        };
        const auto replayed = replay_with_accounting(feed, fill_at_market, zero_cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                ++strategy_calls;
                fee_reports += std::holds_alternative<FeePosting>(event.payload());
                if (event.available_at() == accepted_at) {
                    (void)context.submit(submission, request);
                }
            });

        const auto position = ledger.position(stock);
        return has_cash_error(replayed, CashBalanceError::AmountOutOfRange) &&
               strategy_calls == 3 && fee_reports == 0 && fees.commits == 1 &&
               has_cash(ledger, opening) && position && position->side() == PositionSide::Long &&
               position->quantity().scaled_units() == 2;
    }

    bool flat_order_fee_obeys_partial_fill_timing(const FlatPerOrderFeeTiming timing,
                                                   const std::int64_t first_fill_cash) {
        constexpr auto fee_amount = Money::from_scaled_units(usd, 100, 2).value();
        constexpr auto completed_cash = Money::from_scaled_units(usd, 97'900, 2).value();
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
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash_per_share(fill);
        };
        const auto replayed = replay_with_accounting(partial_fill_feed, fill_one_share_at_market,
            cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (event.available_at() == accepted_at) {
                    const auto receipt = context.submit(submission, request);
                    submitted = receipt && receipt.value().order_id.has_value();
                    if (submitted) {
                        order_id = receipt.value().order_id;
                    }
                    return;
                }
                if (std::holds_alternative<Fill>(event.payload())) {
                    ++fill_reports;
                    return;
                }
                const auto* market = std::get_if<MarketEvent>(&event.payload());
                if (!market || !order_id || context.now() != event.available_at()) {
                    return;
                }
                const auto cash = context.cash(usd);
                const auto order = context.order(*order_id);
                const auto position = context.position(stock);
                if (market->timestamp == executed_at) {
                    saw_partial = cash && cash->scaled_units() == first_fill_cash && order &&
                        order->status() == OrderStatus::PartiallyFilled &&
                        order->filled_quantity().scaled_units() == 1 && position &&
                        position->side() == PositionSide::Long &&
                        position->quantity().scaled_units() == 1;
                } else if (market->timestamp == second_fill_at) {
                    saw_completed = cash && cash->scaled_units() == 97'900 && order &&
                        order->status() == OrderStatus::Filled &&
                        order->filled_quantity().scaled_units() == 2 && position &&
                        position->side() == PositionSide::Long &&
                        position->quantity().scaled_units() == 2;
                }
            });

        return replayed && submitted && saw_partial && saw_completed && fill_reports == 2 &&
               has_cash(ledger, completed_cash);
    }

    bool built_in_flat_fee_waits_for_the_configured_fill_transition() {
        return flat_order_fee_obeys_partial_fill_timing(FlatPerOrderFeeTiming::FirstFill, 98'900) &&
               flat_order_fee_obeys_partial_fill_timing(FlatPerOrderFeeTiming::OrderFilled, 99'000);
    }

    bool accounting_replay_skips_crossed_quotes_by_default() {
        const std::array input{observation(accepted_at, price),
                               quote_observation(executed_at, 1'001, 1'000)};
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        constexpr auto fee = Money::from_scaled_units(usd, 100, 2).value();
        ObservedFeeModel fees{fee};
        std::optional<OrderId> order_id;
        std::size_t policy_calls = 0;
        std::size_t fill_reports = 0;
        bool submitted = false;
        bool quote_left_order_working = false;
        const auto policy = [&](const ReplayEvent& event, const WorkingOrder& order,
                                MarketTimestamp, OrderAcceptanceCutoff, ExecutionId execution)
            -> std::optional<Fill> {
            const auto* quote = std::get_if<QuoteEvent>(&event.payload());
            if (!quote) {
                return std::nullopt;
            }
            ++policy_calls;
            return Fill::from_execution(execution, order.id(), stock, OrderSide::Buy,
                                        quote->top_of_book.ask->price, order.open_quantity(),
                                        event.available_at());
        };
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash(fill);
        };
        const auto replayed = replay_with_accounting(input, policy, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (const auto* market = std::get_if<MarketEvent>(&event.payload());
                    market && market->timestamp == accepted_at) {
                    const auto receipt = context.submit(submission, request);
                    submitted = receipt && receipt.value().order_id.has_value();
                    if (submitted) {
                        order_id = receipt.value().order_id;
                    }
                } else if (std::holds_alternative<QuoteEvent>(event.payload()) && order_id) {
                    const auto order = context.order(*order_id);
                    quote_left_order_working = order && order->status() == OrderStatus::Working;
                } else if (std::holds_alternative<Fill>(event.payload())) {
                    ++fill_reports;
                }
            });
        if (!replayed || !submitted || !quote_left_order_working || policy_calls != 0 ||
            fill_reports != 0 || fees.commits != 0 || !has_cash(ledger, opening_cash) ||
            ledger.position(stock)) {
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
            [&](const ReplayEvent&, const ExecutionReplayContext&) { ++strict_strategy_calls; }, 0,
            QuoteQualityPolicy{.invalid_quote_action = QuoteQualityAction::StopReplay});
        const auto* diagnostic = strict_result
            ? nullptr : std::get_if<QuoteQualityDiagnostic>(&strict_result.error());
        return diagnostic && diagnostic->spread_state == SpreadState::Crossed &&
               diagnostic->issue == QuoteQualityIssue::Crossed &&
               diagnostic->action == QuoteQualityAction::StopReplay && strict_strategy_calls == 0 &&
               policy_calls == 0 && fees.commits == 0 && has_cash(strict_ledger, opening_cash) &&
               !strict_ledger.position(stock);
    }

    bool standing_arrival_commits_accounting_before_its_report(const bool reject = false) {
        struct BudgetPolicy : FreshStandingQuotePolicy {
            unsigned attempts{};
            unsigned commits{};

            std::optional<Fill> on_order_arrival(const QuoteEvent& quote, const WorkingOrder& order,
                                                  const MarketTimestamp now, const ExecutionId execution) {
                ++attempts;
                return commits == 0 ? FreshStandingQuotePolicy::on_order_arrival(quote, order, now, execution)
                                    : std::nullopt;
            }
            void on_fill_applied(const Fill&) noexcept { ++commits; }
        };
        BudgetPolicy policy{FreshStandingQuotePolicy::create(0ns, UnknownQuoteSizeRule::AssumeFullRemainder).value()};
        constexpr std::array input{quote_observation(accepted_at, 999, 1'000), observation(executed_at, price)};
        PortfolioLedger ledger;
        if (!reject && !ledger.open_cash_balance(opening_cash)) {
            return false;
        }
        ObservedFeeModel fees{Money::from_scaled_units(usd, 100, 2).value()};
        bool submitted = false;
        bool reported = false;
        const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
            return trade_cash(fill);
        };
        const auto replayed = replay_with_accounting(input, policy, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (std::holds_alternative<QuoteEvent>(event.payload())) {
                    const auto receipt = context.submit(submission, request);
                    const auto second = context.submit({2, submission.submitter}, request);
                    submitted = receipt && receipt.value().order_id && second && second.value().is_new;
                } else if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    const auto order = context.order(fill->order_id());
                    const auto cash = context.cash(usd);
                    reported = !reported && fill->order_id() == OrderId{1} && order &&
                               order->status() == OrderStatus::Filled && policy.commits == 1 &&
                               context.position(stock).has_value() && fees.commits == 1 &&
                               cash && cash->scaled_units() == 97'900 &&
                               has_cash(ledger, Money::from_scaled_units(usd, 97'900, 2).value());
                } else {
                    submitted = submitted && context.submit({3, submission.submitter}, request).has_value();
                }
            });
        if (reject) {
            return !replayed && submitted && !reported && policy.attempts == 1 && policy.commits == 0 &&
                   fees.commits == 0 && !ledger.position(stock);
        }
        return replayed && submitted && reported && policy.attempts == 2 && policy.commits == 1;
    }

}  // namespace

int main() {
    constexpr std::array print_feed{
        observation(accepted_at, price),
        ReplayEvent::from_payload(TradePrintEvent{
            .trade = Trade{.price = price, .size = two_shares},
            .timestamp = accepted_at + 1ns,
            .instrument_id = stock,
        }, executed_at).value(),
    };
    auto print_policy = NextTradePrintPolicy::create(
        TradePrintLimitRule::TouchOrBetter, UnknownTradeSizeRule::WaitForKnownSize).value();
    if (!strategy_visibility_advances_one_fill_report_at_a_time() ||
        !successful_replay_commits_accounting_before_strategy_observes_it(feed, fill_at_market) ||
        !successful_replay_commits_accounting_before_strategy_observes_it(print_feed, print_policy) ||
        !rejected_fee_rolls_back_trade_and_does_not_publish_a_fill() ||
        !pre_execution_fee_rejects_the_fill_transaction() ||
        !failed_deferred_fee_keeps_the_prior_execution_and_cash_unchanged() ||
        !overflowing_deferred_fee_keeps_cash_unchanged() ||
        !built_in_flat_fee_waits_for_the_configured_fill_transition() ||
        !accounting_replay_skips_crossed_quotes_by_default() ||
        !standing_arrival_commits_accounting_before_its_report() ||
        !standing_arrival_commits_accounting_before_its_report(true)) {
        std::fputs("Replay accounting failed atomic commit or rollback checks\n", stderr);
        return 1;
    }
}
