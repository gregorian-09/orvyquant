#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <array>
#include <chrono>
#include <print>
#include <stdexcept>
#include <vector>

namespace {

    using orvyquant::Fill;
    using orvyquant::InstrumentId;
    using orvyquant::OrderId;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderStatus;
    using orvyquant::OrderSubmissionError;
    using orvyquant::OrderSubmissionId;
    using orvyquant::OrderSubmissions;
    using orvyquant::OrderSubmitterId;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::test_support::must_have_value;

    constexpr InstrumentId instrument{42};
    constexpr auto quantity = must_have_value(Quantity::from_scaled_units(100));
    constexpr auto price = must_have_value(Price::from_scaled_units(0));
    constexpr auto request = must_have_value(
            OrderRequest::limit(instrument, OrderSide::Buy, quantity, price));
    constexpr OrderSubmissionId first_key{.sequence = 7, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId second_key{.sequence = 8, .submitter = first_key.submitter};
    constexpr OrderSubmissionId other_submitter{.sequence = 7, .submitter = OrderSubmitterId{2}};
    constexpr auto accept = [](const OrderRequest &) { return true; };
    constexpr auto reject = [](const OrderRequest &) { return false; };

    bool retry_reuses_original_order() {
        OrderSubmissions submissions;
        int checks = 0;
        const auto check = [&](const OrderRequest &) { return ++checks == 1; };
        const auto original = submissions.submit(first_key, request, check);
        const auto retry = submissions.submit(first_key, request, check);
        if (!original || !retry || checks != 1) {
            return false;
        }

        const auto order = submissions.find(OrderId{1});
        return original.value().is_new && original.value().order_id == OrderId{1} &&
               !retry.value().is_new && retry.value().order_id == original.value().order_id &&
               order && order->status() == OrderStatus::Working &&
               order->open_quantity().scaled_units() == 100 && !submissions.find(OrderId{2});
    }

    bool conflict_checks_all_order_instructions() {
        OrderSubmissions submissions;
        if (!submissions.submit(first_key, request, accept)) {
            return false;
        }

        const std::array conflicts{
                must_have_value(OrderRequest::limit(InstrumentId{43}, OrderSide::Buy, quantity, price)),
                must_have_value(OrderRequest::limit(instrument, OrderSide::Sell, quantity, price)),
                must_have_value(OrderRequest::limit(
                        instrument, OrderSide::Buy,
                        must_have_value(Quantity::from_scaled_units(1)), price)),
                must_have_value(OrderRequest::limit(
                        instrument, OrderSide::Buy, quantity,
                        must_have_value(Price::from_scaled_units(1)))),
                must_have_value(OrderRequest::market(instrument, OrderSide::Buy, quantity)),
        };
        int checks = 0;
        for (const auto &conflict : conflicts) {
            const auto result = submissions.submit(first_key, conflict, [&](const OrderRequest &) {
                ++checks;
                return true;
            });
            if (result || result.error() != OrderSubmissionError::ConflictingRequest) {
                return false;
            }
        }
        const auto retry = submissions.submit(first_key, request, reject);
        return checks == 0 && retry && !retry.value().is_new &&
               retry.value().order_id == OrderId{1} && !submissions.find(OrderId{2});
    }

    bool rejection_consumes_no_order_id() {
        OrderSubmissions submissions;
        const auto declined = submissions.submit(first_key, request, reject);
        const auto retry = submissions.submit(first_key, request, accept);
        const auto accepted = submissions.submit(second_key, request, accept);
        const auto another = submissions.submit(other_submitter, request, accept);
        return declined && declined.value().is_new && !declined.value().order_id &&
               retry && !retry.value().is_new && !retry.value().order_id &&
               accepted && accepted.value().is_new && accepted.value().order_id == OrderId{1} &&
               another && another.value().is_new && another.value().order_id == OrderId{2} &&
               !submissions.find(OrderId{0}) && !submissions.find(OrderId{3});
    }

    bool exception_leaves_submission_available() {
        OrderSubmissions submissions;
        try {
            (void)submissions.submit(first_key, request, [](const OrderRequest &) -> bool {
                throw std::runtime_error{"admission failed"};
            });
            return false;
        } catch (const std::runtime_error &) {
            if (submissions.find(OrderId{1})) {
                return false;
            }
            const auto retry = submissions.submit(first_key, request, accept);
            return retry && retry.value().is_new && retry.value().order_id == OrderId{1} &&
                   submissions.find(OrderId{1}).has_value();
        }
    }

    bool same_key_cannot_enter_twice_during_check() {
        OrderSubmissions submissions;
        bool in_progress = false;
        const auto original = submissions.submit(first_key, request, [&](const OrderRequest &) {
            const auto retry = submissions.submit(first_key, request, accept);
            in_progress = !retry && retry.error() == OrderSubmissionError::InProgress;
            return in_progress && !submissions.find(OrderId{1});
        });
        return in_progress && original && original.value().order_id == OrderId{1} &&
               !submissions.find(OrderId{2});
    }

    bool admission_cannot_create_another_order() {
        OrderSubmissions submissions;
        if (!submissions.submit(first_key, request, accept)) {
            return false;
        }

        bool read_only = false;
        try {
            (void)submissions.submit(second_key, request, [&](const OrderRequest &) -> bool {
                const auto existing = submissions.submit(first_key, request, reject);
                const auto nested = submissions.submit(other_submitter, request, accept);
                read_only = existing && !existing.value().is_new &&
                            existing.value().order_id == OrderId{1} &&
                            !nested && nested.error() == OrderSubmissionError::InProgress &&
                            !submissions.find(OrderId{2});
                throw std::runtime_error{"admission failed"};
            });
        } catch (const std::runtime_error &) {
            if (!read_only || submissions.find(OrderId{2})) {
                return false;
            }
            const auto outer = submissions.submit(second_key, request, accept);
            const auto nested = submissions.submit(other_submitter, request, accept);
            return outer && outer.value().is_new && outer.value().order_id == OrderId{2} &&
                   nested && nested.value().is_new && nested.value().order_id == OrderId{3};
        }
        return false;
    }

    /**
     * @brief Keeps reduce-only reservation iteration scoped to live orders and their key.
     *
     * The check verifies acceptance ordering and exclusive cutoffs, retains a
     * partial order, and removes entries after a completed fill, cancellation,
     * instrument lifecycle cancellation, and admission rollback.
     */
    bool live_reduce_only_index_tracks_order_transitions() {
        constexpr InstrumentId other_instrument{43};
        constexpr auto reduce_sell =
                must_have_value(OrderRequest::market(instrument, OrderSide::Sell, quantity))
                        .with_reduce_only();
        constexpr auto other_reduce_sell =
                must_have_value(OrderRequest::market(other_instrument, OrderSide::Sell, quantity))
                        .with_reduce_only();
        constexpr auto reduce_buy =
                must_have_value(OrderRequest::market(instrument, OrderSide::Buy, quantity))
                        .with_reduce_only();
        constexpr OrderSubmissionId third_key{.sequence = 9, .submitter = OrderSubmitterId{1}};
        constexpr OrderSubmissionId fourth_key{.sequence = 10, .submitter = OrderSubmitterId{1}};

        OrderSubmissions submissions;
        const auto first = submissions.submit(first_key, reduce_sell, accept);
        const auto second = submissions.submit(second_key, reduce_sell, accept);
        const auto third = submissions.submit(third_key, other_reduce_sell, accept);
        const auto fourth = submissions.submit(fourth_key, reduce_buy, accept);
        if (!first || !second || !third || !fourth) {
            return false;
        }

        std::vector<OrderId> sell_ids;
        submissions.visit_live_reduce_only_orders(
                instrument, OrderSide::Sell, std::nullopt,
                [&](const auto &order) { sell_ids.push_back(order.id()); });
        if (sell_ids != std::vector<OrderId>{OrderId{1}, OrderId{2}}) {
            return false;
        }
        sell_ids.clear();
        submissions.visit_live_reduce_only_orders(
                instrument, OrderSide::Sell, OrderId{2},
                [&](const auto &order) { sell_ids.push_back(order.id()); });
        if (sell_ids != std::vector<OrderId>{OrderId{1}}) {
            return false;
        }

        constexpr auto partial_quantity = must_have_value(Quantity::from_scaled_units(20));
        const auto partial_fill = Fill::from_execution(
                orvyquant::ExecutionId{1}, OrderId{1}, instrument, OrderSide::Sell,
                price, partial_quantity,
                std::chrono::sys_time<std::chrono::nanoseconds>{std::chrono::nanoseconds{1}});
        if (!partial_fill || !submissions.apply_fill(*partial_fill)) {
            return false;
        }
        sell_ids.clear();
        submissions.visit_live_reduce_only_orders(
                instrument, OrderSide::Sell, std::nullopt,
                [&](const auto &order) { sell_ids.push_back(order.id()); });
        const auto partially_filled = submissions.find(OrderId{1});
        if (sell_ids != std::vector<OrderId>{OrderId{1}, OrderId{2}} ||
            !partially_filled || partially_filled->open_quantity().scaled_units() != 80) {
            return false;
        }

        constexpr auto remainder = must_have_value(Quantity::from_scaled_units(80));
        const auto final_fill = Fill::from_execution(
                orvyquant::ExecutionId{2}, OrderId{1}, instrument, OrderSide::Sell,
                price, remainder,
                std::chrono::sys_time<std::chrono::nanoseconds>{std::chrono::nanoseconds{2}});
        if (!final_fill || !submissions.apply_fill(*final_fill)) {
            return false;
        }
        sell_ids.clear();
        submissions.visit_live_reduce_only_orders(
                instrument, OrderSide::Sell, std::nullopt,
                [&](const auto &order) { sell_ids.push_back(order.id()); });
        if (sell_ids != std::vector<OrderId>{OrderId{2}}) {
            return false;
        }

        auto staged_instrument_cancel = submissions.prepare_cancel_instrument(other_instrument);
        if (!staged_instrument_cancel) {
            return false;
        }
        bool other_order_still_indexed = false;
        submissions.visit_live_reduce_only_orders(
                other_instrument, OrderSide::Sell, std::nullopt,
                [&](const auto &) { other_order_still_indexed = true; });
        if (!other_order_still_indexed) {
            return false;
        }
        staged_instrument_cancel.value().commit();
        other_order_still_indexed = false;
        submissions.visit_live_reduce_only_orders(
                other_instrument, OrderSide::Sell, std::nullopt,
                [&](const auto &) { other_order_still_indexed = true; });
        if (other_order_still_indexed) {
            return false;
        }

        auto staged_close = submissions.prepare_close_order(
                OrderId{2}, false, orvyquant::OrderClosureReason::UserRequest,
                std::chrono::sys_time<std::chrono::nanoseconds>{std::chrono::nanoseconds{3}});
        if (!staged_close) {
            return false;
        }
        staged_close.value().commit();
        sell_ids.clear();
        submissions.visit_live_reduce_only_orders(
                instrument, OrderSide::Sell, std::nullopt,
                [&](const auto &order) { sell_ids.push_back(order.id()); });
        if (!sell_ids.empty() || !submissions.rollback_latest_submission(fourth_key)) {
            return false;
        }

        std::vector<OrderId> buy_ids;
        submissions.visit_live_reduce_only_orders(
                instrument, OrderSide::Buy, std::nullopt,
                [&](const auto &order) { buy_ids.push_back(order.id()); });
        return buy_ids.empty();
    }

} // namespace

int main() {
    try {
        const std::array checks{
                retry_reuses_original_order,
                conflict_checks_all_order_instructions,
                rejection_consumes_no_order_id,
                exception_leaves_submission_available,
                same_key_cannot_enter_twice_during_check,
                admission_cannot_create_another_order,
                live_reduce_only_index_tracks_order_transitions,
        };
        std::size_t check_number = 0;
        for (const auto check : checks) {
            ++check_number;
            if (!check()) {
                std::println(stderr, "Order submission check {} failed", check_number);
                return 1;
            }
        }
    } catch (...) {
        return 1;
    }
}
