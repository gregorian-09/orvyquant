#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <chrono>
#include <limits>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace {

    using namespace orvyquant;

    constexpr CurrencyId usd{1};
    constexpr OrderId order{7};
    constexpr InstrumentId stock{9};
    constexpr OrderSubmissionId submission{.sequence = 42,
                                           .submitter = OrderSubmitterId{3}};
    constexpr FeeCategoryId commission{1};
    constexpr MarketTimestamp at{std::chrono::seconds{10}};

    constexpr Money money(const std::int64_t units) {
        return test_support::must_have_value(Money::from_scaled_units(usd, units, 2));
    }

    constexpr FeePosting order_fee(const std::int64_t units) {
        return FeePosting{.amount = money(units),
                          .posting_time = at,
                          .attribution = order,
                          .category_id = commission};
    }

    constexpr FeePosting submission_fee(const std::int64_t units) {
        return FeePosting{.amount = money(units),
                          .posting_time = at,
                          .attribution = submission,
                          .category_id = commission};
    }

    constexpr OrderLifecycleFeeEventId accepted_id() {
        return {.kind = OrderLifecycleFeeKind::Accepted,
                .source = submission,
                .order_id = order};
    }

    constexpr OrderLifecycleFeeEventId rejected_id() {
        return {.kind = OrderLifecycleFeeKind::Rejected,
                .source = submission,
                .order_id = std::nullopt};
    }

    constexpr OrderLifecycleFeeEventId cancel_request_id() {
        return {.kind = OrderLifecycleFeeKind::CancellationRequested,
                .source = OrderCancelRequestId{.sequence = 43,
                                               .submitter = OrderSubmitterId{3}},
                .order_id = order};
    }

    bool cash_is(const PortfolioLedger &ledger, const std::int64_t units) {
        const auto current = ledger.cash(usd);
        return current && current->scaled_units() == units &&
               current->decimal_places() == 2;
    }

    /**
     * @brief Posts a charge and rebate together, then proves an exact retry is
     * inert.
     * @return True only when the batch, audit identity, and finalizer commit once.
     */
    bool test_batch_commit_and_exact_retry() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(10'000))) {
            return false;
        }
        const std::vector fees{order_fee(100), order_fee(-25)};
        int finalized = 0;
        const auto finalize = [&]() noexcept { ++finalized; };
        const auto applied =
                ledger.apply_order_lifecycle_fees(accepted_id(), at, at, fees, finalize);
        if (!applied || applied.value() != OrderLifecycleFeePostingStatus::Applied ||
            !cash_is(ledger, 9'925) || finalized != 1) {
            return false;
        }
        const auto retried =
                ledger.apply_order_lifecycle_fees(accepted_id(), at, at, fees, finalize);
        return retried &&
               retried.value() == OrderLifecycleFeePostingStatus::AlreadyApplied &&
               cash_is(ledger, 9'925) && finalized == 1;
    }

    /**
     * @brief Attributes a rejection fee to its submission key without creating an
     * order ID.
     * @return True when the submission-based posting is applied and auditable.
     */
    bool test_rejected_submission_fee() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(10'000))) {
            return false;
        }
        const auto fee = submission_fee(50);
        if (fee.order_id() || fee.submission_id() != submission) {
            return false;
        }
        const auto posted = ledger.apply_order_lifecycle_fees(
                rejected_id(), at, at, std::span<const FeePosting>{&fee, 1});
        return posted && posted.value() == OrderLifecycleFeePostingStatus::Applied &&
               cash_is(ledger, 9'950);
    }

    /**
     * @brief Ensures a late overflow rejects the entire fee batch and releases its
     * event key.
     * @return True when cash/finalizer stay unchanged and a corrected retry can
     * commit.
     */
    bool test_batch_rollback_and_retry() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(
                    money(std::numeric_limits<std::int64_t>::max()))) {
            return false;
        }
        const std::vector invalid_fees{order_fee(1), order_fee(-2)};
        int finalized = 0;
        const auto finalize = [&]() noexcept { ++finalized; };
        const auto failed = ledger.apply_order_lifecycle_fees(accepted_id(), at, at,
                                                              invalid_fees, finalize);
        if (failed || !std::holds_alternative<CashBalanceError>(failed.error()) ||
            std::get<CashBalanceError>(failed.error()) !=
                    CashBalanceError::AmountOutOfRange ||
            !cash_is(ledger, std::numeric_limits<std::int64_t>::max()) ||
            finalized != 0) {
            return false;
        }
        const std::vector valid_fees{order_fee(1)};
        const auto retried = ledger.apply_order_lifecycle_fees(accepted_id(), at, at,
                                                               valid_fees, finalize);
        return retried &&
               retried.value() == OrderLifecycleFeePostingStatus::Applied &&
               cash_is(ledger, std::numeric_limits<std::int64_t>::max() - 1) &&
               finalized == 1;
    }

    /**
     * @brief Rejects fee postings whose order/submission attribution conflicts with
     * the event.
     * @return True only if the mismatch leaves cash and lifecycle history
     * untouched.
     */
    bool test_attribution_mismatch() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(1'000))) {
            return false;
        }
        const auto fee = submission_fee(25);
        const auto failed = ledger.apply_order_lifecycle_fees(
                accepted_id(), at, at, std::span<const FeePosting>{&fee, 1});
        if (failed || !std::holds_alternative<LedgerError>(failed.error()) ||
            std::get<LedgerError>(failed.error()) !=
                    LedgerError::FeeAttributionMismatch ||
            !cash_is(ledger, 1'000)) {
            return false;
        }
        const auto corrected = order_fee(25);
        return ledger.apply_order_lifecycle_fees(
                       accepted_id(), at, at,
                       std::span<const FeePosting>{&corrected, 1}) &&
               cash_is(ledger, 975);
    }

    /**
     * @brief Commits multiple event identities together and rejects a partial batch
     * retry.
     * @return True only when cash and the shared finalizer change once for the
     * complete batch.
     */
    bool test_multi_event_transaction_and_retry() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(1'000))) {
            return false;
        }
        const std::vector events{
                OrderLifecycleFeePostingBatch{
                        .id = accepted_id(), .effective_at = at, .fees = {order_fee(100)}},
                OrderLifecycleFeePostingBatch{.id = cancel_request_id(),
                                              .effective_at = at,
                                              .fees = {order_fee(50)}},
        };
        int finalized = 0;
        const auto finalize = [&]() noexcept { ++finalized; };
        const auto applied =
                ledger.apply_order_lifecycle_fee_batches(events, at, finalize);
        if (!applied || applied.value() != OrderLifecycleFeePostingStatus::Applied ||
            !cash_is(ledger, 850) || finalized != 1) {
            return false;
        }
        const auto retried =
                ledger.apply_order_lifecycle_fee_batches(events, at, finalize);
        if (!retried ||
            retried.value() != OrderLifecycleFeePostingStatus::AlreadyApplied ||
            !cash_is(ledger, 850) || finalized != 1) {
            return false;
        }
        const std::vector partial_retry{
                events.front(),
                OrderLifecycleFeePostingBatch{
                        .id = {.kind = OrderLifecycleFeeKind::CancellationEffective,
                               .source =
                                       OrderCancelRequestId{.sequence = 44,
                                                            .submitter = OrderSubmitterId{3}},
                               .order_id = order},
                        .effective_at = at,
                        .fees = {order_fee(25)},
                },
        };
        const auto partial =
                ledger.apply_order_lifecycle_fee_batches(partial_retry, at, finalize);
        return !partial && std::holds_alternative<LedgerError>(partial.error()) &&
               std::get<LedgerError>(partial.error()) ==
                       LedgerError::ConflictingOrderLifecycleFeeEvent &&
               cash_is(ledger, 850) && finalized == 1;
    }

    /**
     * @brief Rolls back cash and every event key when a later lifecycle charge
     * overflows.
     * @return True when a corrected complete batch can claim both identities and
     * post once.
     */
    bool test_multi_event_rollback() {
        PortfolioLedger ledger;
        const auto maximum = std::numeric_limits<std::int64_t>::max();
        if (!ledger.open_cash_balance(money(maximum))) {
            return false;
        }
        const std::vector invalid{
                OrderLifecycleFeePostingBatch{
                        .id = accepted_id(), .effective_at = at, .fees = {order_fee(1)}},
                OrderLifecycleFeePostingBatch{.id = cancel_request_id(),
                                              .effective_at = at,
                                              .fees = {order_fee(-2)}},
        };
        int finalized = 0;
        const auto finalize = [&]() noexcept { ++finalized; };
        const auto failed =
                ledger.apply_order_lifecycle_fee_batches(invalid, at, finalize);
        if (failed || !std::holds_alternative<CashBalanceError>(failed.error()) ||
            std::get<CashBalanceError>(failed.error()) !=
                    CashBalanceError::AmountOutOfRange ||
            !cash_is(ledger, maximum) || finalized != 0) {
            return false;
        }
        const std::vector corrected{
                OrderLifecycleFeePostingBatch{
                        .id = accepted_id(), .effective_at = at, .fees = {order_fee(1)}},
                OrderLifecycleFeePostingBatch{.id = cancel_request_id(),
                                              .effective_at = at,
                                              .fees = {order_fee(0)}},
        };
        const auto retried =
                ledger.apply_order_lifecycle_fee_batches(corrected, at, finalize);
        return retried &&
               retried.value() == OrderLifecycleFeePostingStatus::Applied &&
               cash_is(ledger, maximum - 1) && finalized == 1;
    }

    /**
     * @brief Commits a fill and another order's lifecycle fee under one ledger
     * guard.
     * @return True when execution, position, fee history, cash, and exact-retry
     * behavior agree.
     */
    bool test_trade_and_lifecycle_fee_are_one_transaction() {
        PortfolioLedger ledger;
        if (!ledger.open_cash_balance(money(1'000))) {
            return false;
        }
        constexpr ExecutionId execution{71};
        constexpr auto fill = test_support::must_have_value(Fill::from_execution(
                execution, order, stock, OrderSide::Buy,
                test_support::must_have_value(Price::from_scaled_units(10'000)),
                test_support::must_have_value(Quantity::from_scaled_units(2)), at));
        constexpr CashPosting cash{
                .amount = money(0),
                .source = execution,
                .posting_time = at,
        };
        constexpr OrderLifecycleFeeEventId closure{
                .kind = OrderLifecycleFeeKind::CancellationEffective,
                .source =
                        OrderSubmissionId{.sequence = 73, .submitter = OrderSubmitterId{3}},
                .order_id = OrderId{8}};
        const std::vector lifecycle_fees{
                OrderLifecycleFeePostingBatch{
                        .id = closure,
                        .effective_at = at,
                        .fees = {FeePosting{.amount = money(25),
                                            .posting_time = at,
                                            .attribution = OrderId{8},
                                            .category_id = commission}}},
        };
        int finalized = 0;
        const auto finalize = [&]() noexcept { ++finalized; };
        const auto applied = ledger.apply_trade_with_lifecycle_fees(
                fill, cash, {}, lifecycle_fees, finalize);
        const auto position = ledger.position(stock);
        if (!applied || applied.value() != TradePostingStatus::Applied ||
            !cash_is(ledger, 975) || !position ||
            position->side() != PositionSide::Long ||
            position->quantity() !=
                    test_support::must_have_value(Quantity::from_scaled_units(2)) ||
            finalized != 1) {
            return false;
        }
        const auto retried = ledger.apply_trade_with_lifecycle_fees(
                fill, cash, {}, lifecycle_fees, finalize);
        if (!retried || retried.value() != TradePostingStatus::AlreadyApplied ||
            !cash_is(ledger, 975) || finalized != 2) {
            return false;
        }
        auto conflicting = lifecycle_fees;
        conflicting.front().fees.front().amount = money(26);
        const auto rejected = ledger.apply_trade_with_lifecycle_fees(
                fill, cash, {}, std::move(conflicting), finalize);
        const auto after_conflict = ledger.position(stock);
        return !rejected && std::holds_alternative<LedgerError>(rejected.error()) &&
               std::get<LedgerError>(rejected.error()) ==
                       LedgerError::ConflictingExecution &&
               cash_is(ledger, 975) && after_conflict &&
               after_conflict->quantity() ==
                       test_support::must_have_value(Quantity::from_scaled_units(2)) &&
               finalized == 2;
    }

    /**
     * @brief Leaves no fill, position, or lifecycle history when a sibling fee
     * overflows.
     * @return True when correcting the fee retries the identical execution and
     * event IDs.
     */
    bool test_trade_lifecycle_fee_overflow_rolls_back_everything() {
        PortfolioLedger ledger;
        const auto minimum = std::numeric_limits<std::int64_t>::min();
        if (!ledger.open_cash_balance(money(minimum))) {
            return false;
        }
        constexpr ExecutionId execution{72};
        constexpr auto fill = test_support::must_have_value(Fill::from_execution(
                execution, order, stock, OrderSide::Buy,
                test_support::must_have_value(Price::from_scaled_units(10'000)),
                test_support::must_have_value(Quantity::from_scaled_units(1)), at));
        constexpr CashPosting cash{
                .amount = money(0),
                .source = execution,
                .posting_time = at,
        };
        constexpr OrderLifecycleFeeEventId closure{
                .kind = OrderLifecycleFeeKind::CancellationEffective,
                .source =
                        OrderSubmissionId{.sequence = 74, .submitter = OrderSubmitterId{3}},
                .order_id = OrderId{8}};
        const std::vector invalid{
                OrderLifecycleFeePostingBatch{
                        .id = closure,
                        .effective_at = at,
                        .fees = {FeePosting{.amount = money(1),
                                            .posting_time = at,
                                            .attribution = OrderId{8},
                                            .category_id = commission}}},
        };
        int finalized = 0;
        const auto finalize = [&]() noexcept { ++finalized; };
        const auto failed =
                ledger.apply_trade_with_lifecycle_fees(fill, cash, {}, invalid, finalize);
        if (failed || !std::holds_alternative<CashBalanceError>(failed.error()) ||
            std::get<CashBalanceError>(failed.error()) !=
                    CashBalanceError::AmountOutOfRange ||
            !cash_is(ledger, minimum) || ledger.position(stock) || finalized != 0) {
            return false;
        }
        const std::vector corrected{
                OrderLifecycleFeePostingBatch{
                        .id = closure,
                        .effective_at = at,
                        .fees = {FeePosting{.amount = money(0),
                                            .posting_time = at,
                                            .attribution = OrderId{8},
                                            .category_id = commission}}},
        };
        const auto retried = ledger.apply_trade_with_lifecycle_fees(
                fill, cash, {}, corrected, finalize);
        return retried && retried.value() == TradePostingStatus::Applied &&
               cash_is(ledger, minimum) && ledger.position(stock) && finalized == 1;
    }

} // namespace

int main() try {
    if (!test_batch_commit_and_exact_retry()) {
        return 1;
    }
    if (!test_rejected_submission_fee()) {
        return 2;
    }
    if (!test_batch_rollback_and_retry()) {
        return 3;
    }
    if (!test_attribution_mismatch()) {
        return 4;
    }
    if (!test_multi_event_transaction_and_retry()) {
        return 5;
    }
    if (!test_multi_event_rollback()) {
        return 6;
    }
    if (!test_trade_and_lifecycle_fee_are_one_transaction()) {
        return 7;
    }
    if (!test_trade_lifecycle_fee_overflow_rolls_back_everything()) {
        return 8;
    }
    return 0;
} catch (...) {
    return 9;
}
