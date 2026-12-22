#include "orvyquant/domain/headers/accounting/cost_basis.hpp"
#include "orvyquant/domain/tests/orders/order_submissions_test_allocator.hpp"

#include <cassert>
#include <cstddef>
#include <cstdio>
#include <new>
#include <optional>
#include <utility>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    template <typename Value>
    constexpr Value require_value(const std::optional<Value> value) {
        assert(value);
        return *value;
    }

    constexpr auto usd = CurrencyId{1};
    constexpr auto stock = InstrumentId{10};
    constexpr auto scale_zero = require_value(PriceScale::from_decimal_places(0));
    constexpr auto start = MarketTimestamp{};

    Money money(const std::int64_t units) {
        return require_value(Money::from_scaled_units(usd, units, 0));
    }

    Fill fill(const std::uint64_t execution, const OrderSide side,
              const std::int64_t price, const std::uint64_t quantity,
              const MarketTimestamp time = start) {
        return require_value(Fill::from_execution(
                ExecutionId{execution}, OrderId{execution}, stock, side,
                require_value(Price::from_scaled_units(price)),
                require_value(Quantity::from_scaled_units(quantity)), time));
    }

    CostBasisInput basis_input(const Fill& execution, const std::uint8_t quantity_scale = 0) {
        return CostBasisInput{.fill = execution, .pricing_currency = usd,
                              .price_scale = scale_zero,
                              .quantity_decimal_places = quantity_scale};
    }

    CashPosting cash_posting(const Fill& execution, const std::int64_t amount) {
        return CashPosting{.amount = money(amount), .source = execution.execution_id(),
                           .posting_time = execution.executed_at()};
    }

    bool applied(const Result<TradePostingStatus, CostBasisTransactionError>& result,
                 const TradePostingStatus expected) noexcept try {
        if (result) {
            return result.value() == expected;
        }
        return false;
    } catch (...) {
        return false;
    }

    /** @brief Checks FIFO partial consumption and reversal from long to short. */
    bool consumes_fifo_lots_and_reverses_long_to_short() {
        PortfolioLedger ledger;
        FifoCostBasisBook basis;
        if (!ledger.open_cash_balance(money(10'000))) {
            return false;
        }
        const auto buy_two = fill(1, OrderSide::Buy, 100, 2);
        const auto buy_three = fill(2, OrderSide::Buy, 110, 3, start + 1ns);
        const auto sell_four = fill(3, OrderSide::Sell, 120, 4, start + 2ns);
        if (!applied(apply_trade_with_cost_basis(ledger, basis, basis_input(buy_two), cash_posting(buy_two, -200)),
                     TradePostingStatus::Applied) ||
            !applied(apply_trade_with_cost_basis(ledger, basis, basis_input(buy_three), cash_posting(buy_three, -330)),
                     TradePostingStatus::Applied) ||
            !applied(apply_trade_with_cost_basis(ledger, basis, basis_input(sell_four), cash_posting(sell_four, 480)),
                     TradePostingStatus::Applied)) {
            return false;
        }
        const auto remaining_lots = basis.lots(stock);
        if (remaining_lots.size() != 1 || remaining_lots.front().side != PositionSide::Long ||
            remaining_lots.front().quantity.scaled_units() != 1 ||
            remaining_lots.front().entry_price.scaled_units() != 110 ||
            remaining_lots.front().opening_execution_id != buy_three.execution_id()) {
            return false;
        }
        const auto sell_three = fill(4, OrderSide::Sell, 125, 3, start + 3ns);
        const auto reversed = apply_trade_with_cost_basis(
                ledger, basis, basis_input(sell_three), cash_posting(sell_three, 375));
        const auto short_lots = basis.lots(stock);
        return applied(reversed, TradePostingStatus::Applied) && short_lots.size() == 1 &&
               short_lots.front().side == PositionSide::Short &&
               short_lots.front().quantity.scaled_units() == 2 &&
               short_lots.front().entry_price.scaled_units() == 125;
    }

    /** @brief Verifies retries and rejected postings leave lot state unchanged. */
    bool preserves_lots_across_retries_and_rejected_cash() {
        PortfolioLedger ledger;
        FifoCostBasisBook basis;
        if (!ledger.open_cash_balance(money(1'000))) {
            return false;
        }
        const auto first = fill(11, OrderSide::Buy, 100, 1);
        const auto input = basis_input(first);
        const auto debit = cash_posting(first, -100);
        if (!applied(apply_trade_with_cost_basis(ledger, basis, input, debit), TradePostingStatus::Applied) ||
            !applied(apply_trade_with_cost_basis(ledger, basis, input, debit), TradePostingStatus::AlreadyApplied) ||
            basis.lots(stock).size() != 1) {
            return false;
        }
        const auto second = fill(12, OrderSide::Buy, 200, 1, start + 1ns);
        auto mismatched_posting = cash_posting(second, -200);
        mismatched_posting.source = ExecutionId{999};
        const auto rejected = apply_trade_with_cost_basis(
                ledger, basis, basis_input(second), mismatched_posting);
        const auto position_after_rejection = ledger.position(stock);
        if (rejected || basis.lots(stock).size() != 1 || !position_after_rejection ||
            position_after_rejection->quantity().scaled_units() != 1) {
            return false;
        }
        const auto accepted = apply_trade_with_cost_basis(
                ledger, basis, basis_input(second), cash_posting(second, -200));
        return applied(accepted, TradePostingStatus::Applied) && basis.lots(stock).size() == 2;
    }

    /** @brief Preserves fractional remainder across differing quantity scales. */
    bool matches_lots_across_quantity_scales() {
        FifoCostBasisBook basis;
        const auto opening = fill(21, OrderSide::Buy, 100, 15);
        auto prepared = basis.prepare(basis_input(opening, 1));
        if (!prepared || !basis.ready(prepared.value()) || !basis.commit(std::move(prepared).value())) {
            return false;
        }
        const auto closing = fill(22, OrderSide::Sell, 120, 1, start + 1ns);
        auto closing_proposal = basis.prepare(basis_input(closing, 0));
        if (!closing_proposal || !basis.ready(closing_proposal.value()) ||
            !basis.commit(std::move(closing_proposal).value())) {
            return false;
        }
        const auto lots = basis.lots(stock);
        return lots.size() == 1 && lots.front().quantity.scaled_units() == 5 &&
               lots.front().quantity_decimal_places == 1 && lots.front().entry_price.scaled_units() == 100;
    }

    /** @brief Fault injection checks allocation rollback and successful retry. */
    bool allocation_failures_preserve_lots_and_ledger() {
        PortfolioLedger ledger;
        FifoCostBasisBook basis;
        if (!ledger.open_cash_balance(money(1'000))) {
            return false;
        }
        const auto first = fill(31, OrderSide::Buy, 100, 1);
        if (!applied(apply_trade_with_cost_basis(
                             ledger, basis, basis_input(first), cash_posting(first, -100)),
                     TradePostingStatus::Applied)) {
            return false;
        }
        const auto second = fill(32, OrderSide::Buy, 200, 1, start + 1ns);
        bool observed_failure = false;
        for (std::size_t successful_allocations = 0; successful_allocations < 16; ++successful_allocations) {
            orvyquant::test::fail_allocation_after(successful_allocations);
            try {
                const auto result = apply_trade_with_cost_basis(
                        ledger, basis, basis_input(second), cash_posting(second, -200));
                (void)orvyquant::test::clear_allocation_fault();
                return observed_failure && applied(result, TradePostingStatus::Applied) &&
                       basis.lots(stock).size() == 2 &&
                       ledger.execution_fill(first.execution_id()) != nullptr &&
                       ledger.execution_fill(second.execution_id()) != nullptr && ledger.cash(usd) == money(700);
            } catch (const std::bad_alloc&) {
                (void)orvyquant::test::clear_allocation_fault();
                observed_failure = true;
                const auto position = ledger.position(stock);
                if (basis.lots(stock).size() != 1 || !position || position->quantity().scaled_units() != 1 ||
                    ledger.execution_fill(second.execution_id()) != nullptr || ledger.cash(usd) != money(900)) {
                    return false;
                }
            }
        }
        (void)orvyquant::test::clear_allocation_fault();
        return false;
    }

    static_assert(TransactionalCostBasisPolicy<FifoCostBasisBook>);

} // namespace

int main() noexcept try {
    if (!consumes_fifo_lots_and_reverses_long_to_short()) {
        std::fputs("FIFO consumption or long-to-short reversal failed\n", stderr);
        return 1;
    }
    if (!preserves_lots_across_retries_and_rejected_cash()) {
        std::fputs("Retry or rejected-cash transaction test failed\n", stderr);
        return 1;
    }
    if (!matches_lots_across_quantity_scales()) {
        std::fputs("Quantity-scale FIFO matching failed\n", stderr);
        return 1;
    }
    if (!allocation_failures_preserve_lots_and_ledger()) {
        std::fputs("Allocation failure changed cost basis or ledger state\n", stderr);
        return 1;
    }
} catch (...) {
    std::fputs("Unexpected exception in cost-basis verification\n", stderr);
    return 1;
}
