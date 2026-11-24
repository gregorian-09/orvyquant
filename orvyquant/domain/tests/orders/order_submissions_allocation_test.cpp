#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <cstdint>
#include <cstdio>
#include <new>

namespace orvyquant::test {
    void fail_next_allocation() noexcept;
    bool clear_allocation_fault() noexcept;
}

namespace {

    using orvyquant::InstrumentId;
    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::FillApplication;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderId;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderStatus;
    using orvyquant::OrderSubmissionId;
    using orvyquant::OrderSubmissions;
    using orvyquant::OrderSubmitterId;
    using orvyquant::Price;
    using orvyquant::Quantity;

    constexpr auto quantity = Quantity::from_scaled_units(100).value();
    constexpr auto request = OrderRequest::market(InstrumentId{42}, OrderSide::Buy, quantity).value();
    constexpr OrderId first_order{1};
    constexpr OrderSubmissionId accepted_key{.sequence = 1, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId rejected_key{.sequence = 2, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId next_key{.sequence = 3, .submitter = OrderSubmitterId{1}};
    constexpr auto accept = [](const OrderRequest&) { return true; };
    constexpr auto reject = [](const OrderRequest&) { return false; };

    bool record_prior_decisions(OrderSubmissions& submissions) {
        const auto accepted = submissions.submit(accepted_key, request, accept);
        const auto rejected = submissions.submit(rejected_key, request, reject);
        return accepted && accepted.value().is_new && accepted.value().order_id == first_order &&
               rejected && rejected.value().is_new && !rejected.value().order_id;
    }

    bool prior_decisions_preserved(OrderSubmissions& submissions) {
        const auto accepted = submissions.submit(accepted_key, request, reject);
        const auto rejected = submissions.submit(rejected_key, request, accept);
        return accepted && !accepted.value().is_new && accepted.value().order_id == first_order &&
               rejected && !rejected.value().is_new && !rejected.value().order_id &&
               submissions.find(first_order).has_value();
    }

    bool retry_creates_one_order(OrderSubmissions& submissions, const OrderSubmissionId key,
                                 const std::uint64_t next_number) {
        const OrderId expected{next_number};
        const auto accepted = submissions.submit(key, request, accept);
        const auto retry = submissions.submit(key, request, reject);
        return accepted && accepted.value().is_new && accepted.value().order_id == expected &&
               retry && !retry.value().is_new && retry.value().order_id == expected &&
               submissions.find(expected) && !submissions.find(OrderId{next_number + 1});
    }

    bool submission_entry_failure_preserves_decisions() {
        OrderSubmissions submissions;
        if (!record_prior_decisions(submissions)) {
            return false;
        }

        bool check_called = false;
        try {
            orvyquant::test::fail_next_allocation();
            (void)submissions.submit(next_key, request, [&](const OrderRequest&) {
                check_called = true;
                return true;
            });
        } catch (const std::bad_alloc&) {
            return !check_called && !submissions.find(OrderId{2}) &&
                   prior_decisions_preserved(submissions) &&
                   retry_creates_one_order(submissions, next_key, 2);
        }
        orvyquant::test::clear_allocation_fault();
        return false;
    }

    bool working_order_storage_failure_preserves_decisions() {
        OrderSubmissions submissions;
        if (!record_prior_decisions(submissions)) {
            return false;
        }

        // A library can spare capacity after the first order. Try until storage grows.
        constexpr std::uint64_t max_attempts = 64;
        for (std::uint64_t attempt = 0; attempt < max_attempts; ++attempt) {
            const OrderSubmissionId key{.sequence = next_key.sequence + attempt,
                                        .submitter = next_key.submitter};
            const std::uint64_t next_number = 2 + attempt;
            try {
                const auto result = submissions.submit(key, request, [](const OrderRequest&) {
                    orvyquant::test::fail_next_allocation();
                    return true;
                });
                if (!orvyquant::test::clear_allocation_fault() || !result ||
                    !result.value().is_new || result.value().order_id != OrderId{next_number}) {
                    return false;
                }
            } catch (const std::bad_alloc&) {
                return !submissions.find(OrderId{next_number}) &&
                       prior_decisions_preserved(submissions) &&
                       retry_creates_one_order(submissions, key, next_number);
            }
        }
        return false;
    }

    bool execution_storage_failure_preserves_order() {
        OrderSubmissions submissions;
        if (!record_prior_decisions(submissions)) {
            return false;
        }
        constexpr auto half = Quantity::from_scaled_units(50).value();
        constexpr auto first = Fill::from_execution(ExecutionId{101}, first_order, InstrumentId{42},
                                                    OrderSide::Buy, Price{}, half,
                                                    MarketTimestamp{}).value();
        constexpr auto second = Fill::from_execution(ExecutionId{102}, first_order, InstrumentId{42},
                                                     OrderSide::Buy, Price{}, half,
                                                     MarketTimestamp{}).value();
        const auto original = submissions.apply_fill(first);
        if (!original || original.value() != FillApplication::Applied) {
            return false;
        }
        try {
            orvyquant::test::fail_next_allocation();
            (void)submissions.apply_fill(second);
        } catch (const std::bad_alloc&) {
            const auto prior_retry = submissions.apply_fill(first);
            const auto unchanged = submissions.find(first_order);
            if (!prior_retry || prior_retry.value() != FillApplication::AlreadyApplied ||
                !unchanged || unchanged->status() != OrderStatus::PartiallyFilled ||
                unchanged->filled_quantity().scaled_units() != 50 ||
                unchanged->open_quantity().scaled_units() != 50) {
                return false;
            }
            const auto applied = submissions.apply_fill(second);
            const auto duplicate = submissions.apply_fill(second);
            const auto complete = submissions.find(first_order);
            return applied && applied.value() == FillApplication::Applied &&
                   duplicate && duplicate.value() == FillApplication::AlreadyApplied &&
                   complete && complete->status() == OrderStatus::Filled &&
                   complete->filled_quantity().scaled_units() == 100 &&
                   complete->open_quantity().scaled_units() == 0;
        }
        orvyquant::test::clear_allocation_fault();
        return false;
    }

}  // namespace

int main() {
    if (!submission_entry_failure_preserves_decisions()) {
        std::fputs("Submission entry allocation failure corrupted registry state\n", stderr);
        return 1;
    }
    if (!working_order_storage_failure_preserves_decisions()) {
        std::fputs("Working-order allocation failure was not observed or corrupted registry state\n", stderr);
        return 1;
    }
    if (!execution_storage_failure_preserves_order()) {
        std::fputs("Execution allocation failure corrupted order state or blocked a retry\n", stderr);
        return 1;
    }
}
