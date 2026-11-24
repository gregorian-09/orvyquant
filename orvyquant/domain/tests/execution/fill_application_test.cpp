#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace {

    using orvyquant::ApplyFillError;
    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::FillApplication;
    using orvyquant::InstrumentId;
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

    constexpr InstrumentId instrument{42};
    constexpr OrderId first_order{1};
    constexpr ExecutionId first_execution{101};
    constexpr ExecutionId second_execution{102};
    constexpr ExecutionId third_execution{103};
    constexpr OrderSubmissionId first_key{.sequence = 7, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId second_key{.sequence = 8, .submitter = first_key.submitter};
    constexpr auto size = Quantity::from_scaled_units(400).value();
    constexpr auto request = OrderRequest::market(instrument, OrderSide::Buy, size).value();
    constexpr auto price = Price::from_scaled_units(1000).value();
    constexpr auto accept = [](const OrderRequest&) { return true; };

    constexpr Fill execution(const ExecutionId id, const std::uint64_t quantity,
                             const OrderId order = first_order) {
        return Fill::from_execution(id, order, instrument, OrderSide::Buy, price,
                                    Quantity::from_scaled_units(quantity).value(),
                                    MarketTimestamp{}).value();
    }

    bool applied(const orvyquant::Result<FillApplication, ApplyFillError>& result,
                 const FillApplication expected) {
        return result && result.value() == expected;
    }

    bool two_distinct_partial_fills_complete_the_order() {
        OrderSubmissions submissions;
        const auto accepted = submissions.submit(first_key, request, accept);
        if (!accepted || accepted.value().order_id != first_order) {
            return false;
        }

        constexpr auto first = execution(first_execution, 200);
        constexpr auto second = execution(second_execution, 200);
        if (!applied(submissions.apply_fill(first), FillApplication::Applied) ||
            !applied(submissions.apply_fill(first), FillApplication::AlreadyApplied)) {
            return false;
        }
        const auto partial = submissions.find(first_order);
        if (!partial || partial->status() != OrderStatus::PartiallyFilled ||
            partial->filled_quantity().scaled_units() != 200 ||
            partial->open_quantity().scaled_units() != 200) {
            return false;
        }

        if (!applied(submissions.apply_fill(second), FillApplication::Applied) ||
            !applied(submissions.apply_fill(first), FillApplication::AlreadyApplied) ||
            !applied(submissions.apply_fill(second), FillApplication::AlreadyApplied)) {
            return false;
        }
        const auto complete = submissions.find(first_order);
        if (!complete || complete->status() != OrderStatus::Filled ||
            complete->filled_quantity().scaled_units() != 400 ||
            complete->open_quantity().scaled_units() != 0) {
            return false;
        }

        const auto closed = submissions.apply_fill(execution(third_execution, 200));
        return !closed && closed.error() == ApplyFillError::OrderClosed &&
               submissions.submit(second_key, request, accept) &&
               applied(submissions.apply_fill(execution(third_execution, 200, OrderId{2})),
                       FillApplication::Applied);
    }

    bool conflicting_details_and_failed_applications_preserve_state() {
        OrderSubmissions submissions;
        constexpr auto original = execution(first_execution, 200);
        const auto unknown = submissions.apply_fill(original);
        if (unknown || unknown.error() != ApplyFillError::UnknownOrder ||
            !submissions.submit(first_key, request, accept) ||
            !submissions.submit(second_key, request, accept) ||
            !applied(submissions.apply_fill(original), FillApplication::Applied)) {
            return false;
        }

        constexpr auto executed = original.quantity();
        constexpr auto time = original.executed_at();
        constexpr auto new_price = Price::from_scaled_units(1001).value();
        constexpr auto new_time = time + std::chrono::nanoseconds{1};
        constexpr std::array conflicts{
            execution(first_execution, 100),
            execution(first_execution, 200, OrderId{2}),
            Fill::from_execution(first_execution, first_order, InstrumentId{43}, OrderSide::Buy,
                                 price, executed, time).value(),
            Fill::from_execution(first_execution, first_order, instrument, OrderSide::Sell,
                                 price, executed, time).value(),
            Fill::from_execution(first_execution, first_order, instrument, OrderSide::Buy,
                                 new_price, executed, time).value(),
            Fill::from_execution(first_execution, first_order, instrument, OrderSide::Buy,
                                 price, executed, new_time).value(),
        };
        for (const auto& conflict : conflicts) {
            const auto result = submissions.apply_fill(conflict);
            if (result || result.error() != ApplyFillError::ConflictingExecution) {
                return false;
            }
        }
        const auto oversized = submissions.apply_fill(execution(second_execution, 201));
        if (oversized || oversized.error() != ApplyFillError::ExcessQuantity ||
            !applied(submissions.apply_fill(original), FillApplication::AlreadyApplied)) {
            return false;
        }
        const auto first = submissions.find(first_order);
        const auto second = submissions.find(OrderId{2});
        return first && first->status() == OrderStatus::PartiallyFilled &&
               first->filled_quantity().scaled_units() == 200 &&
               first->open_quantity().scaled_units() == 200 &&
               second && second->status() == OrderStatus::Working &&
               second->filled_quantity().scaled_units() == 0 &&
               second->open_quantity().scaled_units() == 400 &&
               applied(submissions.apply_fill(execution(second_execution, 200)), FillApplication::Applied);
    }

    bool admission_cannot_apply_fills() {
        OrderSubmissions submissions;
        if (!submissions.submit(first_key, request, accept)) {
            return false;
        }
        constexpr auto fill = execution(first_execution, 200);
        bool blocked = false;
        const auto accepted = submissions.submit(second_key, request, [&](const OrderRequest&) {
            const auto result = submissions.apply_fill(fill);
            blocked = !result && result.error() == ApplyFillError::AdmissionInProgress;
            return true;
        });
        const auto first = submissions.find(first_order);
        return blocked && accepted && first && first->open_quantity().scaled_units() == 400 &&
               applied(submissions.apply_fill(fill), FillApplication::Applied);
    }

}  // namespace

int main() {
    if (!two_distinct_partial_fills_complete_the_order()) {
        std::fputs("Fill retries changed the 400-share order more than once\n", stderr);
        return 1;
    }
    if (!conflicting_details_and_failed_applications_preserve_state()) {
        std::fputs("Fill rejection did not preserve the execution history or order state\n", stderr);
        return 1;
    }
    if (!admission_cannot_apply_fills()) {
        std::fputs("Admission allowed a change to an existing order\n", stderr);
        return 1;
    }
}
