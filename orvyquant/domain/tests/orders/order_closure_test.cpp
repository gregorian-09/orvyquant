#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <chrono>
#include <cstdint>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;
    using test_support::must_have_value;

    constexpr auto instrument = InstrumentId{25};
    constexpr auto submission_id = OrderSubmissionId{
            .sequence = 1,
            .submitter = OrderSubmitterId{1},
    };
    constexpr auto request = must_have_value(OrderRequest::market(
            instrument, OrderSide::Buy,
            must_have_value(Quantity::from_scaled_units(10))));
    constexpr auto closed_at = MarketTimestamp{5s};

    /// @brief Rolls back a prepared closure until its owner explicitly commits it.
    bool prepared_closure_rolls_back_then_commits() {
        OrderSubmissions submissions;
        const auto accepted = submissions.submit(
                submission_id, request, [](const OrderRequest &) { return true; });
        if (!accepted) {
            return false;
        }
        const auto receipt = must_have_value(accepted);
        if (!receipt.order_id) {
            return false;
        }
        const auto id = *receipt.order_id;
        {
            auto prepared = submissions.prepare_close_order(
                    id, false, OrderClosureReason::UserRequest, closed_at);
            if (!prepared) {
                return false;
            }
            const auto &transition = prepared.value();
            const auto update = transition.update();
            if (!update || transition.after().status() != OrderStatus::Canceled ||
                update->effective_at() != closed_at ||
                update->submission_id() != submission_id) {
                return false;
            }
            const auto visible = submissions.find(id);
            if (!visible || visible->status() != OrderStatus::Working) {
                return false;
            }
        }
        const auto after_rollback = submissions.find(id);
        if (!after_rollback || after_rollback->status() != OrderStatus::Working) {
            return false;
        }

        auto prepared = submissions.prepare_close_order(
                id, false, OrderClosureReason::UserRequest, closed_at);
        if (!prepared) {
            return false;
        }
        auto &transition = prepared.value();
        if (!transition.update()) {
            return false;
        }
        transition.commit();
        const auto after_commit = submissions.find(id);
        return after_commit && after_commit->status() == OrderStatus::Canceled &&
               after_commit->closure_reason() == OrderClosureReason::UserRequest &&
               after_commit->open_quantity().scaled_units() == 0;
    }

} // namespace

int main() {
    try {
        return prepared_closure_rolls_back_then_commits() ? 0 : 1;
    } catch (...) {
        return 1;
    }
}
