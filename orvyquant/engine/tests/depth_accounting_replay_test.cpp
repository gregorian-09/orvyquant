#include "orvyquant/engine/headers/depth_accounting_replay.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr DepthBookKey primary{InstrumentId{1}, BookId{1}};
    constexpr DepthBookKey secondary{primary.instrument_id, BookId{2}};
    constexpr DepthBookKey other_instrument{InstrumentId{2}, primary.book_id};
    constexpr CurrencyId currency{1};
    constexpr std::int64_t initial_cash = 10'000'000;

    constexpr Quantity quantity(const std::uint64_t units) { return Quantity::from_scaled_units(units).value(); }
    constexpr Price price(const std::int64_t units) { return Price::from_scaled_units(units).value(); }
    constexpr Money money(const std::int64_t units, const CurrencyId id = currency) {
        return Money::from_scaled_units(id, units, 2).value();
    }

    constexpr std::array bids{DepthLevel{price(10'190), quantity(100)}};
    constexpr std::array asks{DepthLevel{price(10'200), quantity(100)}, DepthLevel{price(10'205), quantity(80)},
                              DepthLevel{price(10'210), quantity(200)}};
    constexpr DepthSnapshotView snapshot{.bids = bids, .asks = asks};

    constexpr ReplayEvent depth(const DepthFrame& frame, const MarketTimestamp available_at) {
        return ReplayEvent::from_payload(frame, available_at).value();
    }

    constexpr ReplayEvent probe(const MarketTimestamp at) {
        return ReplayEvent::from_payload(MarketEvent{.timestamp = at, .instrument_id = primary.instrument_id},
                                         at).value();
    }

    constexpr OrderRequest buy(const std::uint64_t size) {
        return OrderRequest::limit(primary.instrument_id, OrderSide::Buy, quantity(size), price(10'205)).value();
    }

    constexpr OrderRequest bounded_buy(const std::uint64_t size, const std::int64_t limit) {
        return OrderRequest::limit(primary.instrument_id, OrderSide::Buy, quantity(size), price(limit)).value();
    }

    constexpr OrderSubmissionId submission(const std::uint64_t sequence) {
        return {.sequence = sequence, .submitter = OrderSubmitterId{1}};
    }

    const auto route = [](const WorkingOrder& order) -> std::optional<BookId> {
        return order.id() == OrderId{3} ? secondary.book_id : primary.book_id;
    };

    const auto cash_model = [](const Fill& fill, const WorkingOrder&, const WorkingOrder&) {
        const auto units = fill.price().scaled_units();
        const auto size = fill.quantity().scaled_units();
        if (units <= 0 || size > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / units)) {
            throw std::out_of_range{"Fixture trade notional is out of range"};
        }
        return CashPosting{.amount = money(-units * static_cast<std::int64_t>(size)),
                           .source = fill.execution_id(), .posting_time = fill.executed_at()};
    };

    struct FeeModelFixture {
        struct Proposal {
            std::array<FeePosting, 1> fees;
            std::span<const FeePosting> postings() const noexcept { return fees; }
        };
        bool fail_second{};
        unsigned commits{};

        Proposal prepare(const FeeModelEvent& event) const {
            const auto id = fail_second && event.fill.execution_id() == ExecutionId{2} ? CurrencyId{2} : currency;
            return {.fees = {FeePosting{.amount = money(1, id), .posting_time = event.fill.executed_at(),
                                        .order_id = event.fill.order_id(), .category_id = FeeCategoryId{1}}}};
        }
        void commit(Proposal&&) noexcept { ++commits; }
    };

    bool has_balances(const PortfolioLedger& ledger, const std::uint64_t held, const std::int64_t cash) {
        const auto position = ledger.position(primary.instrument_id);
        const auto balance = ledger.cash(currency);
        return position && position->quantity().scaled_units() == held && balance &&
               balance->scaled_units() == cash;
    }

    /**
     * @brief Delivers depth fill reports in sequence without exposing later fills early.
     *
     * The first order sweeps two price levels during one callback. Its first
     * report must show only the quantity from that level.
     */
    template <typename Replenishment>
    bool sweeps_visible_books_with_accounting(const Replenishment replenish, const bool resets) {
        constexpr std::array delta{DepthUpdate{BookSide::Ask, price(10'205), quantity(60)}};
        const std::array feed{
            depth(DepthFrame{snapshot, MarketTimestamp{10ms}, primary}, MarketTimestamp{10ms}),
            depth(DepthFrame{snapshot, MarketTimestamp{11ms}, secondary}, MarketTimestamp{11ms}),
            depth(DepthFrame{snapshot, MarketTimestamp{11ms}, other_instrument}, MarketTimestamp{11ms}),
            probe(MarketTimestamp{12ms}),
            depth(DepthFrame{std::span{delta}, MarketTimestamp{11ms}, primary}, MarketTimestamp{12ms}),
            probe(MarketTimestamp{14ms}), probe(MarketTimestamp{15ms}),
        };
        struct ExpectedFill { OrderId order; std::int64_t price_units; std::uint64_t size; MarketTimestamp at; };
        constexpr std::array expected{
            ExpectedFill{OrderId{1}, 10'200, 100, MarketTimestamp{12ms}},
            ExpectedFill{OrderId{1}, 10'205, 50, MarketTimestamp{12ms}},
            ExpectedFill{OrderId{2}, 10'205, 30, MarketTimestamp{12ms}},
            ExpectedFill{OrderId{3}, 10'200, 50, MarketTimestamp{12ms}},
            ExpectedFill{OrderId{4}, 10'200, 50, MarketTimestamp{12ms}},
            ExpectedFill{OrderId{5}, 10'205, 60, MarketTimestamp{14ms}},
        };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(initial_cash))) {
            return false;
        }
        FeeModelFixture fees;
        const unsigned expected_count = resets ? 6U : 5U;
        unsigned count = 0;
        bool correct = true;
        const auto result = replay_with_depth_accounting(feed, route, replenish, cash_model, fees, ledger,
            [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (const auto* fill = std::get_if<Fill>(&event.payload())) {
                    if (count >= expected_count) {
                        correct = false;
                        return;
                    }
                    const auto& [order, units, size, at] = expected[count++];
                    correct &= fill->execution_id() == ExecutionId{count} && fill->order_id() == order &&
                               fill->price().scaled_units() == units && fill->quantity().scaled_units() == size &&
                               fill->instrument_id() == (order == OrderId{4}
                                   ? other_instrument.instrument_id : primary.instrument_id) &&
                               fill->executed_at() == at && event.available_at() == at;
                    std::uint64_t reported_quantity = 0;
                    for (std::size_t index = 0; index < count; ++index) {
                        if (expected[index].order == order) {
                            reported_quantity += expected[index].size;
                        }
                    }
                    const auto visible = context.order(order);
                    correct &= visible && visible->filled_quantity().scaled_units() == reported_quantity;
                } else if (std::holds_alternative<MarketEvent>(event.payload()) &&
                           event.available_at() == MarketTimestamp{12ms}) {
                    correct &= context.submit(submission(1), buy(150)).has_value();
                    correct &= context.submit(submission(2), buy(50)).has_value();
                    correct &= context.submit(submission(3), buy(50)).has_value();
                    const auto other = OrderRequest::market(other_instrument.instrument_id, OrderSide::Buy, quantity(50));
                    correct &= other && context.submit(submission(4), *other).has_value();
                } else if (event.available_at() == MarketTimestamp{14ms}) {
                    correct &= context.submit(submission(5), buy(80)).has_value();
                } else if (event.available_at() == MarketTimestamp{15ms}) {
                    const auto second = context.order(OrderId{2});
                    const auto fifth = context.order(OrderId{5});
                    correct &= second && second->open_quantity().scaled_units() == 20 && fifth &&
                               fifth->open_quantity().scaled_units() == (resets ? 20U : 80U);
                }
            });
        const auto debits = 2'856'400 + (resets ? 612'300 : 0) + expected_count;
        const auto other_position = ledger.position(other_instrument.instrument_id);
        return result && correct && count == expected_count && fees.commits == count && other_position &&
               other_position->quantity().scaled_units() == 50 &&
               has_balances(ledger, resets ? 290U : 230U, initial_cash - debits);
    }

    bool keeps_first_fill_when_second_fill_fails() {
        constexpr std::array feed{
            depth(DepthFrame{snapshot, MarketTimestamp{10ms}, primary}, MarketTimestamp{10ms}),
            probe(MarketTimestamp{12ms}),
        };
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(initial_cash))) {
            return false;
        }
        FeeModelFixture fees{.fail_second = true};
        bool accepted = false;
        const auto result = replay_with_depth_accounting(feed, route, ResetDepthReplenishment{},
            cash_model, fees, ledger, [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                if (event.available_at() == MarketTimestamp{12ms}) {
                    accepted = context.submit(submission(1), buy(150)).has_value();
                }
            });
        const auto* posting = result ? nullptr : std::get_if<TradePostingError>(&result.error());
        const auto* error = posting ? std::get_if<LedgerError>(posting) : nullptr;
        return accepted && error && *error == LedgerError::CashBalanceMissing && fees.commits == 1 &&
               has_balances(ledger, 100, initial_cash - 1'020'001);
    }

    bool retries_unconsumed_level_after_commit_failure() {
        const DepthSweepBookView book{snapshot, primary};
        const auto order = WorkingOrder::from_accepted(OrderId{1}, buy(150));
        std::vector<DepthFillProposal> buffer;
        detail::DepthSweepLiquidity liquidity;
        unsigned attempts = 0;
        const auto failed = liquidity.sweep(order, book, buffer, [&](const DepthFillProposal&) {
            if (++attempts == 2) {
                return detail::DepthAccountingOutcome::failure(ExecutionReplayFailure::InvalidFill);
            }
            return detail::DepthAccountingOutcome::success();
        });
        bool correct = true;
        unsigned retried = 0;
        const auto result = liquidity.sweep(order, book, buffer, [&](const DepthFillProposal& proposal) {
            ++retried;
            correct &= proposal.price.scaled_units() == 10'205 && proposal.quantity.scaled_units() == 80;
            return detail::DepthAccountingOutcome::success();
        });
        return !failed && attempts == 2 && result && retried == 1 && correct;
    }

    bool grows_scratch_for_fills_and_reopens_refreshed_levels() {
        constexpr std::array levels{DepthLevel{price(10'200), quantity(1)}, DepthLevel{price(10'205), quantity(1)}};
        const DepthSweepBookView book{DepthSnapshotView{.bids = bids, .asks = levels}, primary};
        detail::DepthSweepLiquidity liquidity;
        std::vector<DepthFillProposal> buffer;
        const auto fill_at = [&](const std::uint64_t sequence) -> std::optional<std::int64_t> {
            const auto order = WorkingOrder::from_accepted(OrderId{sequence}, bounded_buy(1, 10'205));
            std::int64_t filled_price = 0;
            const auto result = liquidity.sweep(order, book, buffer, [&](const DepthFillProposal& proposal) {
                filled_price = proposal.price.scaled_units();
                return detail::DepthAccountingOutcome::success();
            });
            return result && buffer.size() == 1 ? std::optional{filled_price} : std::nullopt;
        };
        if (fill_at(1) != 10'200 || fill_at(2) != 10'205 || liquidity.tracked_levels() != 2) {
            return false;
        }
        constexpr std::array refresh{DepthUpdate{BookSide::Ask, price(10'200), quantity(1)}};
        if (!liquidity.observe(DepthFrame{std::span{refresh}, MarketTimestamp{2ms}, primary},
                MarketTimestamp{2ms}, ResetDepthReplenishment{}) || liquidity.tracked_levels() != 1) {
            return false;
        }
        const auto result = fill_at(3);
        const auto blocked = WorkingOrder::from_accepted(OrderId{4}, bounded_buy(1, 10'199));
        detail::DepthSweepLiquidity empty_liquidity;
        std::vector<DepthFillProposal> empty_buffer;
        const auto no_match = empty_liquidity.sweep(blocked, book, empty_buffer,
            [](const DepthFillProposal&) { return detail::DepthAccountingOutcome::success(); });
        return result == 10'200 && liquidity.tracked_levels() == 2 && no_match && empty_buffer.capacity() == 0;
    }

    bool respects_quality_on_arrival() {
        constexpr std::array crossed_bids{DepthLevel{price(10'205), quantity(100)}};
        const DepthSnapshotView crossed{.bids = crossed_bids, .asks = asks};
        const std::array sizes{crossed, snapshot};
        constexpr std::array issues{QuoteQualityIssue::Crossed, QuoteQualityIssue::Stale};
        for (std::size_t index = 0; index < sizes.size(); ++index) {
            const std::array feed{
                depth(DepthFrame{sizes[index], MarketTimestamp{10ms}, primary}, MarketTimestamp{10ms}),
                probe(MarketTimestamp{12ms}),
            };
            for (const auto action : {QuoteQualityAction::SkipForExecution, QuoteQualityAction::StopReplay,
                                      QuoteQualityAction::AllowForExecution}) {
                PortfolioLedger ledger;
                if (!ledger.open_cash_balance(money(initial_cash))) {
                    return false;
                }
                FeeModelFixture fees;
                bool accepted = false;
                const auto result = replay_with_depth_accounting(feed, route, ResetDepthReplenishment{},
                    cash_model, fees, ledger, [&](const ReplayEvent& event, const ExecutionReplayContext& context) {
                        if (std::holds_alternative<MarketEvent>(event.payload())) {
                            accepted = context.submit(submission(1), buy(1)).has_value();
                        }
                    }, 0, QuoteQualityPolicy{.invalid_quote_action = action, .maximum_quote_age = 1ms});
                const auto* diagnostic = result ? nullptr : std::get_if<DepthQuoteDiagnostic>(&result.error());
                const bool handled = action == QuoteQualityAction::StopReplay
                    ? diagnostic && diagnostic->quote.issue == issues[index] &&
                      diagnostic->book_id == primary.book_id && diagnostic->attempted_at == MarketTimestamp{12ms}
                    : result.has_value();
                if (!accepted || !handled || fees.commits != (action == QuoteQualityAction::AllowForExecution ? 1U : 0U)) {
                    return false;
                }
            }
        }
        return true;
    }

}  // namespace

int main() {
    if (!sweeps_visible_books_with_accounting(ResetDepthReplenishment{}, true) ||
        !sweeps_visible_books_with_accounting(CarryForwardDepthReplenishment{}, false) ||
        !keeps_first_fill_when_second_fill_fails() || !retries_unconsumed_level_after_commit_failure() ||
        !grows_scratch_for_fills_and_reopens_refreshed_levels() || !respects_quality_on_arrival()) {
        std::fputs("L2 sweep accounting or liquidity commit failed\n", stderr);
        return 1;
    }
}
