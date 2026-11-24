#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"

#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <new>
#include <thread>
#include <variant>

namespace orvyquant::test {
    void fail_allocation_after(std::size_t successful_allocations) noexcept;
    void hook_allocation_after(std::size_t successful_allocations, void (*hook)(void*),
                               void* context, bool fail) noexcept;
    bool clear_allocation_fault() noexcept;
}

namespace {

    using orvyquant::CashBalanceError;
    using orvyquant::CashPosting;
    using orvyquant::CashTransferId;
    using orvyquant::CurrencyId;
    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::LedgerError;
    using orvyquant::MarketTimestamp;
    using orvyquant::Money;
    using orvyquant::OrderId;
    using orvyquant::OrderSide;
    using orvyquant::PortfolioLedger;
    using orvyquant::PositionError;
    using orvyquant::PositionSide;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::Result;
    using orvyquant::TradePostingError;
    using orvyquant::TradePostingStatus;

    constexpr CurrencyId eur{7};
    constexpr CurrencyId gbp{8};
    constexpr InstrumentId first_stock{42};
    constexpr InstrumentId second_stock{43};
    constexpr MarketTimestamp execution_time{std::chrono::seconds{10}};

    constexpr Money amount(const CurrencyId currency, const std::int64_t units,
                           const int scale = 2) {
        return Money::from_scaled_units(currency, units, scale).value();
    }

    constexpr Fill execution(const ExecutionId id, const InstrumentId stock,
                             const std::uint64_t shares, const OrderSide side = OrderSide::Buy) {
        constexpr auto price = Price::from_scaled_units(10'000).value();
        return Fill::from_execution(id, OrderId{7}, stock, side, price,
                                    Quantity::from_scaled_units(shares).value(),
                                    execution_time).value();
    }

    constexpr CashPosting posting(const Fill& fill, const Money movement) {
        return {.amount = movement, .source = fill.execution_id(), .posting_time = execution_time};
    }

    bool has_cash(const PortfolioLedger& ledger, const Money expected) {
        const auto cash = ledger.cash(expected.currency_id());
        return cash && cash->currency_id() == expected.currency_id() &&
               cash->decimal_places() == expected.decimal_places() &&
               cash->scaled_units() == expected.scaled_units();
    }

    bool has_position(const PortfolioLedger& ledger, const InstrumentId instrument,
                      const PositionSide side, const std::uint64_t units) {
        const auto position = ledger.position(instrument);
        return position && position->instrument_id() == instrument && position->side() == side &&
               position->quantity().scaled_units() == units;
    }

    bool has_status(const Result<TradePostingStatus, TradePostingError>& result,
                    const TradePostingStatus expected) {
        return result && result.value() == expected;
    }

    template <typename Error>
    bool has_error(const Result<TradePostingStatus, TradePostingError>& result, const Error expected) {
        if (result) {
            return false;
        }
        const auto* error = std::get_if<Error>(&result.error());
        return error && *error == expected;
    }

    bool stocks_share_cash_and_retries_leave_balances_intact() {
        PortfolioLedger ledger;
        constexpr auto first = execution(ExecutionId{101}, first_stock, 2);
        constexpr auto second = execution(ExecutionId{102}, second_stock, 3);
        constexpr auto sale = execution(ExecutionId{103}, first_stock, 2, OrderSide::Sell);
        constexpr auto debit = posting(first, amount(eur, -20'000));
        constexpr auto conflicting_debit = posting(first, amount(eur, -20'001));
        return ledger.open_cash_balance(amount(eur, 100'000)) &&
               !ledger.open_cash_balance(amount(eur, 999, 3)) &&
               ledger.open_cash_balance(amount(gbp, 10'000)) &&
               !ledger.position(first_stock) &&
               has_status(ledger.apply_trade(first, debit), TradePostingStatus::Applied) &&
               has_cash(ledger, amount(eur, 80'000)) &&
               has_position(ledger, first_stock, PositionSide::Long, 2) &&
               has_status(ledger.apply_trade(second, posting(second, amount(eur, -30'000))),
                          TradePostingStatus::Applied) &&
               has_error(ledger.apply_trade(first, conflicting_debit), LedgerError::ConflictingExecution) &&
               has_status(ledger.apply_trade(first, debit), TradePostingStatus::AlreadyApplied) &&
               has_cash(ledger, amount(eur, 50'000)) &&
               has_position(ledger, first_stock, PositionSide::Long, 2) &&
               has_position(ledger, second_stock, PositionSide::Long, 3) &&
               has_status(ledger.apply_trade(sale, posting(sale, amount(eur, 20'000))),
                          TradePostingStatus::Applied) &&
               has_cash(ledger, amount(eur, 70'000)) && has_cash(ledger, amount(gbp, 10'000)) &&
               has_position(ledger, first_stock, PositionSide::Flat, 0);
    }

    bool rejected_cash_posting_leaves_no_new_position() {
        PortfolioLedger ledger;
        constexpr auto opening = amount(eur, 100'000);
        constexpr auto fill = execution(ExecutionId{101}, first_stock, 2);
        constexpr auto debit = posting(fill, amount(eur, -20'000));
        auto unrelated = debit;
        unrelated.source = CashTransferId{101};
        auto early = debit;
        early.posting_time -= std::chrono::nanoseconds{1};
        return ledger.open_cash_balance(opening) &&
               has_error(ledger.apply_trade(fill, unrelated), LedgerError::CashSourceMismatch) &&
               has_error(ledger.apply_trade(fill, early), LedgerError::CashBeforeExecution) &&
               has_error(ledger.apply_trade(fill, posting(fill, amount(gbp, -20'000))),
                         LedgerError::CashBalanceMissing) &&
               has_error(ledger.apply_trade(fill, posting(fill, amount(eur, -200'000, 3))),
                         CashBalanceError::ScaleMismatch) &&
               !ledger.cash(gbp) && !ledger.position(first_stock) && has_cash(ledger, opening) &&
               has_status(ledger.apply_trade(fill, debit), TradePostingStatus::Applied) &&
               has_cash(ledger, amount(eur, 80'000)) &&
               has_position(ledger, first_stock, PositionSide::Long, 2);
    }

    bool overflow_on_either_side_leaves_both_unchanged() {
        PortfolioLedger ledger;
        constexpr auto opening = amount(eur, std::numeric_limits<std::int64_t>::min());
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        constexpr auto first = execution(ExecutionId{101}, first_stock, maximum);
        constexpr auto extra = execution(ExecutionId{102}, first_stock, 1);
        return ledger.open_cash_balance(opening) &&
               has_error(ledger.apply_trade(first, posting(first, amount(eur, -1))),
                         CashBalanceError::AmountOutOfRange) &&
               has_cash(ledger, opening) && !ledger.position(first_stock) &&
               has_status(ledger.apply_trade(first, posting(first, amount(eur, 0))),
                          TradePostingStatus::Applied) &&
               has_error(ledger.apply_trade(extra, posting(extra, amount(eur, 1))),
                         PositionError::QuantityOverflow) &&
               has_cash(ledger, opening) && has_position(ledger, first_stock, PositionSide::Long, maximum);
    }

    bool allocation_failure_rolls_back_a_new_position_and_trade() {
        PortfolioLedger ledger;
        constexpr auto first = execution(ExecutionId{101}, first_stock, 2);
        constexpr auto second = execution(ExecutionId{102}, second_stock, 3);
        constexpr auto first_debit = posting(first, amount(eur, -20'000));
        constexpr auto second_debit = posting(second, amount(eur, -30'000));
        if (!ledger.open_cash_balance(amount(eur, 100'000)) ||
            !has_status(ledger.apply_trade(first, first_debit), TradePostingStatus::Applied)) {
            return false;
        }
        for (std::size_t successful = 0; successful < 2; ++successful) {
            orvyquant::test::fail_allocation_after(successful);
            try {
                (void)ledger.apply_trade(second, second_debit);
                orvyquant::test::clear_allocation_fault();
                return false;
            } catch (const std::bad_alloc&) {
                if (!has_cash(ledger, amount(eur, 80'000)) || ledger.position(second_stock) ||
                    !has_status(ledger.apply_trade(first, first_debit), TradePostingStatus::AlreadyApplied) ||
                    !has_position(ledger, first_stock, PositionSide::Long, 2)) {
                    return false;
                }
            }
        }
        return has_status(ledger.apply_trade(second, second_debit), TradePostingStatus::Applied) &&
               has_cash(ledger, amount(eur, 50'000)) &&
               has_position(ledger, second_stock, PositionSide::Long, 3);
    }

    bool reentry_does_not_observe_or_overwrite_an_uncommitted_trade(const bool fail_outer) {
        PortfolioLedger ledger;
        constexpr auto first = execution(ExecutionId{101}, first_stock, 2);
        constexpr auto outer = execution(ExecutionId{102}, second_stock, 3);
        constexpr auto nested = execution(ExecutionId{103}, first_stock, 1);
        constexpr auto first_debit = posting(first, amount(eur, -20'000));
        constexpr auto outer_debit = posting(outer, amount(eur, -30'000));
        constexpr auto nested_debit = posting(nested, amount(eur, -10'000));
        if (!ledger.open_cash_balance(amount(eur, 100'000)) ||
            !has_status(ledger.apply_trade(first, first_debit), TradePostingStatus::Applied)) {
            return false;
        }

        struct Reentry {
            PortfolioLedger& ledger;
            const Fill& outer;
            const CashPosting& outer_debit;
            const Fill& nested;
            const CashPosting& nested_debit;
            bool blocked{false};
        };
        Reentry reentry{ledger, outer, outer_debit, nested, nested_debit};
        // The second allocation occurs after provisional insertion into trade history.
        orvyquant::test::hook_allocation_after(1, [](void* context) {
            auto& state = *static_cast<Reentry*>(context);
            const auto exact = state.ledger.apply_trade(state.outer, state.outer_debit);
            const auto different = state.ledger.apply_trade(state.nested, state.nested_debit);
            const bool opened = state.ledger.open_cash_balance(amount(gbp, 500));
            state.blocked = has_error(exact, LedgerError::MutationInProgress) &&
                            has_error(different, LedgerError::MutationInProgress) && !opened &&
                            !state.ledger.position(second_stock) &&
                            has_cash(state.ledger, amount(eur, 80'000));
        }, &reentry, fail_outer);

        bool expected_outcome = false;
        try {
            const auto result = ledger.apply_trade(outer, outer_debit);
            expected_outcome = !fail_outer && has_status(result, TradePostingStatus::Applied);
        } catch (const std::bad_alloc&) {
            expected_outcome = fail_outer;
        }
        const bool hook_pending = orvyquant::test::clear_allocation_fault();
        if (hook_pending || !expected_outcome || !reentry.blocked || ledger.cash(gbp) ||
            !has_cash(ledger, amount(eur, fail_outer ? 80'000 : 50'000))) {
            return false;
        }
        const auto outer_retry = fail_outer ? TradePostingStatus::Applied : TradePostingStatus::AlreadyApplied;
        return has_status(ledger.apply_trade(outer, outer_debit), outer_retry) &&
               has_status(ledger.apply_trade(nested, nested_debit), TradePostingStatus::Applied) &&
               has_cash(ledger, amount(eur, 40'000)) &&
               has_position(ledger, first_stock, PositionSide::Long, 3) &&
               has_position(ledger, second_stock, PositionSide::Long, 3);
    }

    bool only_the_owner_can_access_ledger_state() {
        PortfolioLedger ledger;
        constexpr auto first = execution(ExecutionId{101}, first_stock, 2);
        constexpr auto second = execution(ExecutionId{102}, second_stock, 3);
        constexpr auto first_debit = posting(first, amount(eur, -20'000));
        constexpr auto second_debit = posting(second, amount(eur, -30'000));
        if (!ledger.open_cash_balance(amount(eur, 100'000)) ||
            !has_status(ledger.apply_trade(first, first_debit), TradePostingStatus::Applied)) {
            return false;
        }

        std::barrier start{2};
        bool blocked = false;
        std::jthread other([&] {
            start.arrive_and_wait();
            blocked = has_error(ledger.apply_trade(first, first_debit), LedgerError::WrongThread) &&
                      has_error(ledger.apply_trade(second, second_debit), LedgerError::WrongThread) &&
                      !ledger.open_cash_balance(amount(gbp, 500)) &&
                      !ledger.cash(eur) && !ledger.position(first_stock);
        });
        start.arrive_and_wait();
        const auto result = ledger.apply_trade(second, second_debit);
        other.join();
        return blocked && has_status(result, TradePostingStatus::Applied) &&
               has_cash(ledger, amount(eur, 50'000)) && !ledger.cash(gbp) &&
               has_position(ledger, first_stock, PositionSide::Long, 2) &&
               has_position(ledger, second_stock, PositionSide::Long, 3);
    }

}  // namespace

int main() {
    if (!stocks_share_cash_and_retries_leave_balances_intact()) {
        std::fputs("Trade postings did not preserve shared cash or execution identity\n", stderr);
        return 1;
    }
    if (!rejected_cash_posting_leaves_no_new_position() ||
        !overflow_on_either_side_leaves_both_unchanged()) {
        std::fputs("A rejected trade did not preserve the ledger\n", stderr);
        return 1;
    }
    if (!allocation_failure_rolls_back_a_new_position_and_trade()) {
        std::fputs("Allocation failure did not roll back the trade\n", stderr);
        return 1;
    }
    if (!reentry_does_not_observe_or_overwrite_an_uncommitted_trade(false) ||
        !reentry_does_not_observe_or_overwrite_an_uncommitted_trade(true)) {
        std::fputs("A nested ledger mutation observed or changed uncommitted trade state\n", stderr);
        return 1;
    }
    if (!only_the_owner_can_access_ledger_state()) {
        std::fputs("A non-owner thread accessed the ledger state\n", stderr);
        return 1;
    }
}
