#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/headers/orders/order_update.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <type_traits>

namespace {

    using orvyquant::ExecutionId;
    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::OrderId;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderStatus;
    using orvyquant::OrderSubmissionId;
    using orvyquant::OrderSubmissions;
    using orvyquant::OrderSubmitterId;
    using orvyquant::OrderUpdate;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::WorkingOrder;

    constexpr InstrumentId instrument{42};
    constexpr OrderId order_id{1};
    constexpr OrderSubmissionId accepted_key{.sequence = 7, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId rejected_key{.sequence = 8, .submitter = accepted_key.submitter};
    constexpr MarketTimestamp accepted_at{std::chrono::seconds{10}};
    constexpr MarketTimestamp filled_at{std::chrono::seconds{11}};
    constexpr MarketTimestamp closed_at{std::chrono::seconds{12}};
    constexpr auto request = OrderRequest::market(instrument, OrderSide::Buy,
                                                  Quantity::from_scaled_units(100).value()).value();

    constexpr Fill execution(const ExecutionId id, const std::uint64_t units,
                             const MarketTimestamp time) {
        return Fill::from_execution(id, order_id, instrument, OrderSide::Buy, Price{},
                                    Quantity::from_scaled_units(units).value(), time).value();
    }

    constexpr auto partial_fill = execution(ExecutionId{101}, 30, filled_at);
    constexpr auto remaining_fill = execution(ExecutionId{102}, 70, closed_at);

    constexpr bool has_update(const OrderUpdate& update, const OrderSubmissionId key,
                              const std::optional<OrderId> id, const OrderStatus status,
                              const MarketTimestamp time, const std::uint64_t filled,
                              const std::uint64_t open) noexcept {
        return update.submission_id() == key && update.order_id() == id &&
               update.instrument_id() == instrument && update.status() == status &&
               update.effective_at() == time && update.filled_quantity().scaled_units() == filled &&
               update.open_quantity().scaled_units() == open;
    }

    constexpr bool cancellation_preserves_fill_history() {
        auto order = WorkingOrder::from_accepted(order_id, request);
        if (!order.apply_fill(partial_fill)) {
            return false;
        }
        const auto partial = OrderUpdate::from_order(accepted_key, order, filled_at);
        if (!order.cancel()) {
            return false;
        }
        const auto canceled = OrderUpdate::from_order(accepted_key, order, closed_at);
        return has_update(partial, accepted_key, order_id, OrderStatus::PartiallyFilled, filled_at, 30, 70) &&
               has_update(canceled, accepted_key, order_id, OrderStatus::Canceled, closed_at, 30, 0);
    }

    constexpr bool expiry_after_a_partial_fill_retains_the_executed_quantity() {
        auto order = WorkingOrder::from_accepted(order_id, request);
        if (!order.apply_fill(partial_fill) || !order.expire()) {
            return false;
        }
        const auto expired = OrderUpdate::from_order(accepted_key, order, closed_at);
        return has_update(expired, accepted_key, order_id, OrderStatus::Expired, closed_at, 30, 0);
    }

    static_assert(cancellation_preserves_fill_history());
    static_assert(expiry_after_a_partial_fill_retains_the_executed_quantity());
    static_assert(!std::is_default_constructible_v<OrderUpdate>);

    bool registry_reports_admission_and_execution() {
        OrderSubmissions submissions;
        if (submissions.order_update(accepted_key, accepted_at)) {
            return false;
        }
        bool hidden_during_admission = false;
        const auto accepted = submissions.submit(accepted_key, request, [&](const OrderRequest&) {
            hidden_during_admission = !submissions.order_update(accepted_key, accepted_at);
            return true;
        });
        const auto declined = submissions.submit(rejected_key, request, [](const OrderRequest&) {
            return false;
        });
        const auto working = submissions.order_update(accepted_key, accepted_at);
        const auto rejected = submissions.order_update(rejected_key, accepted_at);
        if (!hidden_during_admission || !accepted || accepted.value().order_id != order_id ||
            !declined || declined.value().order_id || !working || !rejected ||
            !has_update(*working, accepted_key, order_id, OrderStatus::Working, accepted_at, 0, 100) ||
            !has_update(*rejected, rejected_key, std::nullopt, OrderStatus::Rejected, accepted_at, 0, 0) ||
            !submissions.apply_fill(partial_fill)) {
            return false;
        }
        const auto partial = submissions.order_update(accepted_key, filled_at);
        if (!partial ||
            !has_update(*partial, accepted_key, order_id, OrderStatus::PartiallyFilled, filled_at, 30, 70) ||
            !submissions.apply_fill(remaining_fill)) {
            return false;
        }
        const auto filled = submissions.order_update(accepted_key, closed_at);
        return filled && has_update(*filled, accepted_key, order_id, OrderStatus::Filled, closed_at, 100, 0);
    }

}  // namespace

int main() {
    if (!registry_reports_admission_and_execution()) {
        std::fputs("Order submission snapshots lost admission or execution details\n", stderr);
        return 1;
    }
    if (!cancellation_preserves_fill_history() ||
        !expiry_after_a_partial_fill_retains_the_executed_quantity()) {
        std::fputs("Closed order update lost its executed quantity or kept open quantity\n", stderr);
        return 1;
    }
}
