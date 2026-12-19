#include "orvyquant/domain/headers/orders/order_submissions.hpp"
#include "orvyquant/domain/tests/test_support.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>

namespace {

    using namespace orvyquant;

    constexpr InstrumentId instrument{91};
    constexpr MarketTimestamp accepted_at{std::chrono::nanoseconds{100}};
    constexpr auto quantity = test_support::must_have_value(Quantity::from_scaled_units(2));
    constexpr OrderSubmissionId unresolved_key{.sequence = 1,
                                               .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId day_key{.sequence = 2,
                                        .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId expired_key{.sequence = 3,
                                            .submitter = OrderSubmitterId{1}};
    constexpr OrderSubmissionId accepted_key{.sequence = 4,
                                             .submitter = OrderSubmitterId{1}};
    constexpr auto accepts = [](const OrderRequest &) { return true; };

    /**
     * @brief Stores validity rejections idempotently without consuming order IDs.
     *
     * Unresolved TIF, DAY without a calendar close, and GTD at its expiry are
     * rejected before admission. Each exact retry returns the same diagnostic,
     * and the first valid request still receives order ID one.
     */
    bool invalid_validity_is_retry_safe_and_preserves_ids() {
        OrderSubmissions submissions;
        constexpr auto unresolved = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity, OrderValidity::unresolved()));
        const auto unresolved_first = submissions.submit(
                unresolved_key, unresolved, accepts, accepted_at);
        const auto unresolved_retry = submissions.submit(
                unresolved_key, unresolved, accepts, accepted_at);
        if (unresolved_first || unresolved_retry ||
            unresolved_first.error() != OrderSubmissionError::UnresolvedTimeInForce ||
            unresolved_retry.error() != unresolved_first.error()) {
            return false;
        }

        constexpr auto day = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity, OrderValidity::day()));
        const auto missing_close = submissions.submit(day_key, day, accepts, accepted_at);
        if (missing_close ||
            missing_close.error() != OrderSubmissionError::MissingSessionCalendar) {
            return false;
        }

        constexpr auto expired = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity,
                OrderValidity::good_till_date(accepted_at)));
        const auto invalid_expiry = submissions.submit(
                expired_key, expired, accepts, accepted_at);
        if (invalid_expiry || invalid_expiry.error() != OrderSubmissionError::InvalidExpiry) {
            return false;
        }

        constexpr auto valid = test_support::must_have_value(OrderRequest::market(
                instrument, OrderSide::Buy, quantity));
        const auto accepted = submissions.submit(accepted_key, valid, accepts, accepted_at);
        return accepted && test_support::must_have_value(accepted).is_new &&
               test_support::must_have_value(accepted).order_id == OrderId{1} &&
               submissions.find(OrderId{1}).has_value() && !submissions.find(OrderId{2});
    }

} // namespace

int main() try {
    if (!invalid_validity_is_retry_safe_and_preserves_ids()) {
        std::fputs("Order validity rejection or ID preservation failed\n", stderr);
        return 1;
    }
    return 0;
} catch (...) {
    return 1;
}
