#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/depth_accounting_replay.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <print>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr DepthBookKey primary{.instrument_id = InstrumentId{1},
                                   .book_id = BookId{1}};
    constexpr DepthBookKey secondary{.instrument_id = primary.instrument_id,
                                     .book_id = BookId{2}};
    constexpr DepthBookKey other_instrument{.instrument_id = InstrumentId{2},
                                            .book_id = primary.book_id};
    constexpr CurrencyId currency{1};
    constexpr std::int64_t initial_cash = 10'000'000;

    constexpr Quantity quantity(const std::uint64_t units) {
        return test_support::must_have_value(Quantity::from_scaled_units(units));
    }
    constexpr Price price(const std::int64_t units) {
        return test_support::must_have_value(Price::from_scaled_units(units));
    }
    constexpr Money money(const std::int64_t units,
                          const CurrencyId id = currency) {
        return test_support::must_have_value(Money::from_scaled_units(id, units, 2));
    }

    constexpr std::array bids{
            DepthLevel{.price = price(10'190), .displayed_size = quantity(100)}};
    constexpr std::array asks{
            DepthLevel{.price = price(10'200), .displayed_size = quantity(100)},
            DepthLevel{.price = price(10'205), .displayed_size = quantity(80)},
            DepthLevel{.price = price(10'210), .displayed_size = quantity(200)},
    };
    constexpr DepthSnapshotView snapshot{.bids = bids, .asks = asks};

    constexpr ReplayEvent depth(const DepthFrame &frame,
                                const MarketTimestamp available_at) {
        return test_support::must_have_value(
                ReplayEvent::from_payload(frame, available_at));
    }

    constexpr ReplayEvent probe(const MarketTimestamp at) {
        return test_support::must_have_value(ReplayEvent::from_payload(
                MarketEvent{.timestamp = at,
                            .price = Price{},
                            .instrument_id = primary.instrument_id},
                at));
    }

    constexpr OrderRequest buy(const std::uint64_t size) {
        return test_support::must_have_value(OrderRequest::limit(
                primary.instrument_id, OrderSide::Buy, quantity(size), price(10'205)));
    }

    constexpr OrderRequest bounded_buy(const std::uint64_t size,
                                       const std::int64_t limit) {
        return test_support::must_have_value(OrderRequest::limit(
                primary.instrument_id, OrderSide::Buy, quantity(size), price(limit)));
    }

    constexpr OrderSubmissionId submission(const std::uint64_t sequence) {
        return {.sequence = sequence, .submitter = OrderSubmitterId{1}};
    }

    const auto route = [](const WorkingOrder &order) -> std::optional<BookId> {
        return order.id() == OrderId{3} ? secondary.book_id : primary.book_id;
    };

    const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                               const WorkingOrder &) {
        const auto units = fill.price().scaled_units();
        const auto size = fill.quantity().scaled_units();
        if (units <= 0 ||
            std::cmp_greater(size,
                             std::numeric_limits<std::int64_t>::max() / units)) {
            throw std::out_of_range{"Fixture trade notional is out of range"};
        }
        return CashPosting{.amount = money(-units * static_cast<std::int64_t>(size)),
                           .source = fill.execution_id(),
                           .posting_time = fill.executed_at()};
    };

    struct FeeModelFixture {
        struct Proposal {
            std::array<FeePosting, 1> fees;
            [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
                return fees;
            }
        };
        bool fail_second{};
        unsigned commits{};

        [[nodiscard]] Proposal prepare(const FeeModelEvent &event) const {
            const auto id = fail_second && event.fill.execution_id() == ExecutionId{2}
                                    ? CurrencyId{2}
                                    : currency;
            return {.fees = {FeePosting{.amount = money(1, id),
                                        .posting_time = event.fill.executed_at(),
                                        .attribution = event.fill.order_id(),
                                        .category_id = FeeCategoryId{1}}}};
        }
        void commit(
                Proposal &&
                        proposal) noexcept { // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved):
                                             // fixture only counts commit
                                             // calls; proposal contents are
                                             // intentionally unobserved.
            static_cast<void>(proposal);
            ++commits;
        }
    };

    struct RejectDepthCapital {
        mutable std::size_t calls{};

        [[nodiscard]] CapitalExecutionResult evaluate_execution(
                const CapitalExecutionSnapshot &,
                const CapitalExecutionCandidate &candidate) const noexcept {
            ++calls;
            return CapitalExecutionResult::success(CapitalExecutionDecision::reject(
                    CapitalPolicyDiagnostic{
                            .error = CapitalPolicyError::InsufficientExecutionCapital,
                            .as_of = candidate.fill.executed_at(),
                            .instrument_id = candidate.fill.instrument_id(),
                            .currency_id = currency,
                    }));
        }
    };

    bool has_balances(const PortfolioLedger &ledger, const std::uint64_t held,
                      const std::int64_t cash) {
        const auto position = ledger.position(primary.instrument_id);
        const auto balance = ledger.cash(currency);
        return position && position->quantity().scaled_units() == held && balance &&
               balance->scaled_units() == cash;
    }

    /**
     * @brief Delivers depth fill reports in sequence without exposing later fills
     * early.
     *
     * The first order sweeps two price levels during one arrival. A later
     * depth update retries the still-open second order before the update's
     * strategy callback, and its first report exposes only the new fill.
     */
    template <typename Replenishment>
    bool sweeps_visible_books_with_accounting(const Replenishment replenish,
                                              const bool resets) {
        constexpr std::array delta{
                DepthUpdate{BookSide::Ask, price(10'205), quantity(60)}};
        const std::array feed{
                depth(DepthFrame{.observation = snapshot,
                                 .timestamp = MarketTimestamp{10ms},
                                 .book = primary},
                      MarketTimestamp{10ms}),
                depth(DepthFrame{.observation = snapshot,
                                 .timestamp = MarketTimestamp{11ms},
                                 .book = secondary},
                      MarketTimestamp{11ms}),
                depth(DepthFrame{.observation = snapshot,
                                 .timestamp = MarketTimestamp{11ms},
                                 .book = other_instrument},
                      MarketTimestamp{11ms}),
                probe(MarketTimestamp{12ms}),
                depth(DepthFrame{.observation = std::span{delta},
                                 .timestamp = MarketTimestamp{11ms},
                                 .book = primary},
                      MarketTimestamp{12ms}),
                probe(MarketTimestamp{14ms}),
                probe(MarketTimestamp{15ms}),
        };
        struct ExpectedFill {
            OrderId order{};
            std::int64_t price_units{};
            std::uint64_t size{};
            MarketTimestamp at;
        };
        constexpr std::array expected{
                ExpectedFill{.order = OrderId{1},
                             .price_units = 10'200,
                             .size = 100,
                             .at = MarketTimestamp{12ms}},
                ExpectedFill{.order = OrderId{1},
                             .price_units = 10'205,
                             .size = 50,
                             .at = MarketTimestamp{12ms}},
                ExpectedFill{.order = OrderId{2},
                             .price_units = 10'205,
                             .size = 30,
                             .at = MarketTimestamp{12ms}},
                ExpectedFill{.order = OrderId{3},
                             .price_units = 10'200,
                             .size = 50,
                             .at = MarketTimestamp{12ms}},
                ExpectedFill{.order = OrderId{4},
                             .price_units = 10'200,
                             .size = 50,
                             .at = MarketTimestamp{12ms}},
                ExpectedFill{.order = OrderId{2},
                             .price_units = 10'205,
                             .size = 20,
                             .at = MarketTimestamp{12ms}},
                ExpectedFill{.order = OrderId{5},
                             .price_units = 10'205,
                             .size = 40,
                             .at = MarketTimestamp{14ms}},
        };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(initial_cash))) {
            return false;
        }
        FeeModelFixture fees;
        const unsigned expected_count = resets ? 7U : 5U;
        unsigned count = 0;
        bool correct = true;
        bool run_end_expired = false;
        const auto result = replay_with_depth_accounting(
                feed, route, replenish, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        if (count >= expected_count) {
                            correct = false;
                            return;
                        }
                        const auto &[order, units, size, at] = expected.at(count++);
                        correct &= fill->execution_id() == ExecutionId{count} &&
                                   fill->order_id() == order &&
                                   fill->price().scaled_units() == units &&
                                   fill->quantity().scaled_units() == size &&
                                   fill->instrument_id() ==
                                           (order == OrderId{4} ? other_instrument.instrument_id
                                                                : primary.instrument_id) &&
                                   fill->executed_at() == at && event.available_at() == at;
                        std::uint64_t reported_quantity = 0;
                        for (std::size_t index = 0; index < count; ++index) {
                            if (expected.at(index).order == order) {
                                reported_quantity += expected.at(index).size;
                            }
                        }
                        const auto visible = context.order(order);
                        correct &= visible && visible->filled_quantity().scaled_units() ==
                                                      reported_quantity;
                    } else if (std::holds_alternative<MarketEvent>(event.payload()) &&
                               event.available_at() == MarketTimestamp{12ms}) {
                        correct &= context.submit(submission(1), buy(150)).has_value();
                        correct &= context.submit(submission(2), buy(50)).has_value();
                        correct &= context.submit(submission(3), buy(50)).has_value();
                        const auto other = OrderRequest::market(
                                other_instrument.instrument_id, OrderSide::Buy, quantity(50));
                        correct &= other && context.submit(submission(4), *other).has_value();
                    } else if (event.available_at() == MarketTimestamp{14ms}) {
                        correct &= context.submit(submission(5), buy(80)).has_value();
                    } else if (std::holds_alternative<MarketEvent>(event.payload()) &&
                               event.available_at() == MarketTimestamp{15ms}) {
                        const auto second = context.order(OrderId{2});
                        const auto fifth = context.order(OrderId{5});
                        correct &=
                                second &&
                                second->open_quantity().scaled_units() == (resets ? 0U : 20U) &&
                                fifth &&
                                fifth->open_quantity().scaled_units() == (resets ? 40U : 80U);
                    } else if (const auto *update =
                                       std::get_if<OrderUpdate>(&event.payload());
                               update && update->order_id() == OrderId{5}) {
                        run_end_expired =
                                update->status() == OrderStatus::Expired &&
                                update->closure_reason() == OrderClosureReason::RunEnded;
                    }
                });
        const auto debits = 2'856'400 + (resets ? 612'300 : 0) + expected_count;
        const auto other_position = ledger.position(other_instrument.instrument_id);
        const bool success =
                result && correct && count == expected_count && fees.commits == count &&
                run_end_expired && other_position &&
                other_position->quantity().scaled_units() == 50 &&
                has_balances(ledger, resets ? 290U : 230U, initial_cash - debits);
        return success;
    }

    bool keeps_first_fill_when_second_fill_fails() {
        constexpr std::array feed{
                depth(DepthFrame{.observation = snapshot,
                                 .timestamp = MarketTimestamp{10ms},
                                 .book = primary},
                      MarketTimestamp{10ms}),
                probe(MarketTimestamp{12ms}),
        };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(initial_cash))) {
            return false;
        }
        FeeModelFixture fees{.fail_second = true};
        bool accepted = false;
        const auto result = replay_with_depth_accounting(
                feed, route, ResetDepthReplenishment{}, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (event.available_at() == MarketTimestamp{12ms}) {
                        accepted = context.submit(submission(1), buy(150)).has_value();
                    }
                });
        const auto *posting =
                result ? nullptr : std::get_if<TradePostingError>(&result.error());
        const auto *error =
                posting != nullptr ? std::get_if<LedgerError>(posting) : nullptr;
        return accepted && error != nullptr &&
               *error == LedgerError::CashBalanceMissing && fees.commits == 1 &&
               has_balances(ledger, 100, initial_cash - 1'020'001);
    }

    bool retries_unconsumed_level_after_commit_failure() {
        const DepthSweepBookView book{.depth = snapshot, .key = primary};
        const auto order = WorkingOrder::from_accepted(OrderId{1}, buy(150));
        std::vector<DepthFillProposal> buffer;
        detail::DepthSweepLiquidity liquidity;
        unsigned attempts = 0;
        const auto failed =
                liquidity.sweep(order, book, buffer, [&](const DepthFillProposal &) {
                    if (++attempts == 2) {
                        return detail::DepthAccountingOutcome::failure(
                                ExecutionReplayFailure::InvalidFill);
                    }
                    return detail::DepthAccountingOutcome::success();
                });
        bool correct = true;
        unsigned retried = 0;
        const auto result = liquidity.sweep(
                order, book, buffer, [&](const DepthFillProposal &proposal) {
                    ++retried;
                    correct &= proposal.price.scaled_units() == 10'205 &&
                               proposal.quantity.scaled_units() == 80;
                    return detail::DepthAccountingOutcome::success();
                });
        return !failed && attempts == 2 && result && retried == 1 && correct;
    }

    bool grows_scratch_for_fills_and_reopens_refreshed_levels() {
        constexpr std::array levels{
                DepthLevel{.price = price(10'200), .displayed_size = quantity(1)},
                DepthLevel{.price = price(10'205), .displayed_size = quantity(1)}};
        const DepthSweepBookView book{
                .depth = DepthSnapshotView{.bids = bids, .asks = levels}, .key = primary};
        detail::DepthSweepLiquidity liquidity;
        std::vector<DepthFillProposal> buffer;
        const auto fill_at =
                [&](const std::uint64_t sequence) -> std::optional<std::int64_t> {
            const auto order =
                    WorkingOrder::from_accepted(OrderId{sequence}, bounded_buy(1, 10'205));
            std::int64_t filled_price = 0;
            const auto result = liquidity.sweep(
                    order, book, buffer, [&](const DepthFillProposal &proposal) {
                        filled_price = proposal.price.scaled_units();
                        return detail::DepthAccountingOutcome::success();
                    });
            return result && buffer.size() == 1 ? std::optional{filled_price}
                                                : std::nullopt;
        };
        if (fill_at(1) != 10'200 || fill_at(2) != 10'205 ||
            liquidity.tracked_levels() != 2) {
            return false;
        }
        constexpr std::array refresh{
                DepthUpdate{BookSide::Ask, price(10'200), quantity(1)}};
        if (!liquidity.observe(DepthFrame{.observation = std::span{refresh},
                                          .timestamp = MarketTimestamp{2ms},
                                          .book = primary},
                               MarketTimestamp{2ms}, ResetDepthReplenishment{}) ||
            liquidity.tracked_levels() != 1) {
            return false;
        }
        const auto result = fill_at(3);
        const auto blocked =
                WorkingOrder::from_accepted(OrderId{4}, bounded_buy(1, 10'199));
        detail::DepthSweepLiquidity empty_liquidity;
        std::vector<DepthFillProposal> empty_buffer;
        const auto no_match = empty_liquidity.sweep(
                blocked, book, empty_buffer, [](const DepthFillProposal &) {
                    return detail::DepthAccountingOutcome::success();
                });
        return result == 10'200 && liquidity.tracked_levels() == 2 && no_match &&
               empty_buffer.capacity() == 0;
    }

    bool respects_quality_on_arrival() {
        constexpr std::array crossed_bids{
                DepthLevel{.price = price(10'205), .displayed_size = quantity(100)}};
        const DepthSnapshotView crossed{.bids = crossed_bids, .asks = asks};
        const std::array sizes{crossed, snapshot};
        constexpr std::array issues{QuoteQualityIssue::Crossed,
                                    QuoteQualityIssue::Stale};
        for (std::size_t index = 0; index < sizes.size(); ++index) {
            const std::array feed{
                    depth(DepthFrame{.observation = sizes.at(index),
                                     .timestamp = MarketTimestamp{10ms},
                                     .book = primary},
                          MarketTimestamp{10ms}),
                    probe(MarketTimestamp{12ms}),
            };
            for (const auto action :
                 {QuoteQualityAction::SkipForExecution, QuoteQualityAction::StopReplay,
                  QuoteQualityAction::AllowForExecution}) {
                PortfolioLedger ledger;
                if (!ledger.open_cash_balance(money(initial_cash))) {
                    return false;
                }
                FeeModelFixture fees;
                bool accepted = false;
                const auto result = replay_with_depth_accounting(
                        feed, route, ResetDepthReplenishment{}, cash_model, fees, ledger,
                        [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                            if (std::holds_alternative<MarketEvent>(event.payload())) {
                                accepted = context.submit(submission(1), buy(1)).has_value();
                            }
                        },
                        0,
                        QuoteQualityPolicy{.invalid_quote_action = action,
                                           .maximum_quote_age = 1ms});
                const auto *diagnostic =
                        result ? nullptr : std::get_if<DepthQuoteDiagnostic>(&result.error());
                const bool handled =
                        action == QuoteQualityAction::StopReplay
                                ? diagnostic != nullptr &&
                                          diagnostic->quote.issue == issues.at(index) &&
                                          diagnostic->book_id == primary.book_id &&
                                          diagnostic->attempted_at == MarketTimestamp{12ms}
                                : result.has_value();
                if (!accepted || !handled ||
                    fees.commits !=
                            (action == QuoteQualityAction::AllowForExecution ? 1U : 0U)) {
                    return false;
                }
            }
        }
        return true;
    }

    /** @brief Rejected capital leaves a displayed depth unit available for a later attempt. */
    bool rejected_depth_fill_does_not_consume_displayed_liquidity() {
        constexpr std::array one_ask{
                DepthLevel{.price = price(10'200), .displayed_size = quantity(1)}};
        const DepthSnapshotView one_level{.bids = bids, .asks = one_ask};
        constexpr std::array refresh_other_level{
                DepthUpdate{BookSide::Ask, price(10'205), quantity(80)}};
        const std::array feed{
                depth(DepthFrame{.observation = one_level,
                                 .timestamp = MarketTimestamp{10ms},
                                 .book = primary},
                      MarketTimestamp{10ms}),
                probe(MarketTimestamp{12ms}),
                depth(DepthFrame{.observation = std::span{refresh_other_level},
                                 .timestamp = MarketTimestamp{13ms},
                                 .book = primary},
                      MarketTimestamp{13ms}),
        };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(initial_cash))) {
            return false;
        }
        FeeModelFixture fees;
        RejectDepthCapital capital;
        bool submitted = false;
        std::size_t fill_reports = 0;
        const auto replayed = replay_with_depth_accounting(
                feed, route, CarryForwardDepthReplenishment{}, cash_model, fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    if (std::holds_alternative<MarketEvent>(event.payload()) && !submitted) {
                        submitted = context.submit(submission(1), buy(1)).has_value();
                    }
                    if (std::holds_alternative<Fill>(event.payload())) {
                        ++fill_reports;
                    }
                },
                0, {}, nullptr, DefaultOrderValidationPolicy{}, capital);
        const bool passed = replayed && submitted && capital.calls == 2 && fill_reports == 0 &&
                            fees.commits == 0 && !ledger.position(primary.instrument_id) &&
                            ledger.cash(currency) == money(initial_cash);
        if (!passed) {
            std::print(stderr, "capital depth: replay={} submitted={} calls={} fills={} fees={} pos={} cash={}\n",
                       replayed.has_value(), submitted, capital.calls, fill_reports,
                       fees.commits, ledger.position(primary.instrument_id).has_value(),
                       ledger.cash(currency) == money(initial_cash));
        }
        return passed;
    }

    /** @brief A delayed L2 order sweeps the last visible book at its exact arrival time.
     * The book is available at 0 ns, the order becomes venue-effective at 5 ns,
     * and the next historical event is at 9 ns. The fill uses the 0 ns book and
     * carries the exact 5 ns arrival timestamp without a timer callback.
     */
    bool delayed_depth_arrival_wakes_at_effective_time() {
        constexpr std::array one_ask{
                DepthLevel{.price = price(10'200), .displayed_size = quantity(1)}};
        const DepthSnapshotView one_level{.bids = bids, .asks = one_ask};
        constexpr MarketTimestamp arrival_at{5ns};
        const std::array feed{
                depth(DepthFrame{.observation = one_level,
                                 .timestamp = MarketTimestamp{0ns},
                                 .book = primary},
                      MarketTimestamp{0ns}),
                probe(MarketTimestamp{0ns}),
                probe(MarketTimestamp{9ns}),
        };
        const FixedLatencyOrderEligibility eligibility{LatencyStageDurations{
                .outbound_route = test_support::must_have_value(
                        LatencyDuration::from_nanoseconds(5)),
        }};
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(initial_cash))) {
            return false;
        }
        FeeModelFixture fees;
        const auto select_book = [](const WorkingOrder &) -> std::optional<BookId> {
            return primary.book_id;
        };
        std::optional<OrderId> accepted;
        std::size_t fills = 0;
        bool control_exposed = false;
        const auto replayed = replay_with_depth_accounting(
                feed, select_book, CarryForwardDepthReplenishment{}, cash_model,
                fees, ledger,
                [&](const ReplayEvent &event, const ExecutionReplayContext &context) {
                    control_exposed = control_exposed ||
                                      std::holds_alternative<ReplayControlEvent>(event.payload());
                    if (std::holds_alternative<MarketEvent>(event.payload()) &&
                        event.available_at() == MarketTimestamp{0ns}) {
                        const auto submitted = context.submit(submission(1), buy(1));
                        accepted = submitted
                                           ? test_support::must_have_value(submitted).order_id
                                           : std::nullopt;
                    } else if (const auto *fill = std::get_if<Fill>(&event.payload())) {
                        ++fills;
                        if (fill->order_id() != OrderId{1} ||
                            fill->executed_at() != arrival_at ||
                            fill->price() != price(10'200) ||
                            fill->quantity() != quantity(1)) {
                            control_exposed = true;
                        }
                    }
                },
                0, {}, nullptr, DefaultOrderValidationPolicy{},
                UnrestrictedExecutionCapitalPolicy{}, eligibility);
        const auto position = ledger.position(primary.instrument_id);
        return replayed && accepted == OrderId{1} && fills == 1 && !control_exposed &&
               position && position->quantity().scaled_units() == 1;
    }

} // namespace

int main() try {
    const auto check = [](const char *name, const bool passed) {
        if (!passed) {
            std::print(stderr, "Depth accounting check failed: {}\n", name);
        }
        return passed;
    };
    if (!check("reset replenishment",
               sweeps_visible_books_with_accounting(ResetDepthReplenishment{}, true)) ||
        !check("carry replenishment",
               sweeps_visible_books_with_accounting(CarryForwardDepthReplenishment{}, false)) ||
        !check("second fill rollback", keeps_first_fill_when_second_fill_fails()) ||
        !check("retry unconsumed level", retries_unconsumed_level_after_commit_failure()) ||
        !check("scratch and refresh", grows_scratch_for_fills_and_reopens_refreshed_levels()) ||
        !check("quote quality", respects_quality_on_arrival()) ||
        !check("capital rejection liquidity", rejected_depth_fill_does_not_consume_displayed_liquidity()) ||
        !check("delayed arrival exact wake", delayed_depth_arrival_wakes_at_effective_time())) {
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
