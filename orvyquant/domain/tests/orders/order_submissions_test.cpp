#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <array>
#include <cstdio>
#include <stdexcept>

namespace {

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

    constexpr InstrumentId instrument{42};
    constexpr auto quantity = Quantity::from_scaled_units(100).value();
    constexpr auto price = Price::from_scaled_units(0).value();
    constexpr auto request = OrderRequest::limit(instrument, OrderSide::Buy, quantity, price).value();
    constexpr OrderSubmissionId first_key{.sequence = 7, .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId second_key{.sequence = 8, .submitter = first_key.submitter};
    constexpr OrderSubmissionId other_submitter{.sequence = 7, .submitter = OrderSubmitterId{2}};
    constexpr auto accept = [](const OrderRequest&) { return true; };
    constexpr auto reject = [](const OrderRequest&) { return false; };

    bool retry_reuses_original_order() {
        OrderSubmissions submissions;
        int checks = 0;
        const auto check = [&](const OrderRequest&) { return ++checks == 1; };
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
            OrderRequest::limit(InstrumentId{43}, OrderSide::Buy, quantity, price).value(),
            OrderRequest::limit(instrument, OrderSide::Sell, quantity, price).value(),
            OrderRequest::limit(instrument, OrderSide::Buy, *Quantity::from_scaled_units(1), price).value(),
            OrderRequest::limit(instrument, OrderSide::Buy, quantity, *Price::from_scaled_units(1)).value(),
            OrderRequest::market(instrument, OrderSide::Buy, quantity).value(),
        };
        int checks = 0;
        for (const auto& conflict : conflicts) {
            const auto result = submissions.submit(first_key, conflict, [&](const OrderRequest&) {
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
            (void)submissions.submit(first_key, request, [](const OrderRequest&) -> bool {
                throw std::runtime_error{"admission failed"};
            });
            return false;
        } catch (const std::runtime_error&) {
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
        const auto original = submissions.submit(first_key, request, [&](const OrderRequest&) {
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
            (void)submissions.submit(second_key, request, [&](const OrderRequest&) -> bool {
                const auto existing = submissions.submit(first_key, request, reject);
                const auto nested = submissions.submit(other_submitter, request, accept);
                read_only = existing && !existing.value().is_new &&
                            existing.value().order_id == OrderId{1} &&
                            !nested && nested.error() == OrderSubmissionError::InProgress &&
                            !submissions.find(OrderId{2});
                throw std::runtime_error{"admission failed"};
            });
        } catch (const std::runtime_error&) {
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

}  // namespace

int main() {
    const std::array checks{
        retry_reuses_original_order,
        conflict_checks_all_order_instructions,
        rejection_consumes_no_order_id,
        exception_leaves_submission_available,
        same_key_cannot_enter_twice_during_check,
        admission_cannot_create_another_order,
    };
    for (std::size_t index = 0; index < checks.size(); ++index) {
        if (!checks[index]()) {
            std::fprintf(stderr, "Order submission check %zu failed\n", index + 1);
            return 1;
        }
    }
}
