#include "orvyquant/domain/headers/execution/next_bar_open.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <chrono>
#include <cstdio>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;

    constexpr InstrumentId instrument{42};
    constexpr OrderSubmissionId market_key{.sequence = 1, .submitter = OrderSubmitterId{1}};
    constexpr ExecutionId execution_id{31};
    constexpr MarketTimestamp start{9h + 31min};
    constexpr auto price = Price::from_scaled_units(102).value();
    constexpr auto requested = Quantity::from_scaled_units(5).value();
    constexpr auto request = OrderRequest::market(instrument, OrderSide::Sell, requested).value();
    constexpr BarOpenEvent opening{.starts_at = start, .price = price, .instrument_id = instrument};
    constexpr auto event = ReplayEvent::from_payload(opening, start).value();

    OrderId accept(OrderSubmissions& orders, const OrderSubmissionId key, const OrderRequest& instruction) {
        return orders.submit(key, instruction, [](const OrderRequest&) { return true; }).value().order_id.value();
    }

    bool fills_the_remaining_quantity() {
        OrderSubmissions orders;
        const auto order_id = accept(orders, market_key, request);
        const auto earlier_fill = Fill::from_execution(
            ExecutionId{30}, order_id, instrument, OrderSide::Sell, price,
            Quantity::from_scaled_units(2).value(), start - 1ns).value();
        if (!orders.apply_fill(earlier_fill)) {
            return false;
        }
        const auto order = orders.find(order_id).value();
        const auto fill = next_bar_open_fill(event, order, start - 2ns,
                                             orders.acceptance_cutoff(), execution_id);
        return fill && fill->order_id() == order_id && fill->execution_id() == execution_id &&
               fill->side() == OrderSide::Sell && fill->instrument_id() == instrument &&
               fill->price().scaled_units() == 102 && fill->quantity().scaled_units() == 3 &&
               fill->executed_at() == start && order.status() == OrderStatus::PartiallyFilled &&
               order.filled_quantity().scaled_units() == 2 && order.open_quantity().scaled_units() == 3;
    }

    bool skips_ineligible_openings() {
        OrderSubmissions orders;
        const auto order = orders.find(accept(orders, market_key, request)).value();
        const auto cutoff = orders.acceptance_cutoff();
        constexpr auto later = start + 1ns;
        const BarOpenEvent other_open{.starts_at = start, .price = price, .instrument_id = InstrumentId{43}};
        const MarketEvent observation{.timestamp = start, .price = price, .instrument_id = instrument};
        const auto other = ReplayEvent::from_payload(other_open, start).value();
        const auto delayed = ReplayEvent::from_payload(opening, later).value();
        const auto generic = ReplayEvent::from_payload(observation, start).value();
        return !next_bar_open_fill(event, order, later, cutoff, execution_id) &&
               !next_bar_open_fill(other, order, start, cutoff, execution_id) &&
               !next_bar_open_fill(delayed, order, start, cutoff, execution_id) &&
               !next_bar_open_fill(generic, order, start, cutoff, execution_id) &&
               order.status() == OrderStatus::Working && order.open_quantity().scaled_units() == 5;
    }

    bool skips_limit_and_closed_orders() {
        OrderSubmissions orders;
        const auto limit_request = OrderRequest::limit(instrument, OrderSide::Buy, requested, price).value();
        constexpr OrderSubmissionId limit_key{.sequence = 2, .submitter = OrderSubmitterId{1}};
        const auto order_id = accept(orders, market_key, request);
        const auto limit = orders.find(accept(orders, limit_key, limit_request)).value();
        const auto cutoff = orders.acceptance_cutoff();
        auto canceled = orders.find(order_id).value();
        auto expired = canceled;
        auto filled = canceled;
        const auto full_fill = Fill::from_execution(
            ExecutionId{30}, order_id, instrument, request.side(), price, requested, start - 1ns).value();
        return canceled.cancel() && expired.expire() && filled.apply_fill(full_fill) &&
               !next_bar_open_fill(event, limit, start, cutoff, execution_id) &&
               !next_bar_open_fill(event, canceled, start, cutoff, execution_id) &&
               !next_bar_open_fill(event, expired, start, cutoff, execution_id) &&
               !next_bar_open_fill(event, filled, start, cutoff, execution_id);
    }

    bool cutoff_stays_fixed_after_acceptance() {
        OrderSubmissions orders;
        const auto empty = orders.acceptance_cutoff();
        const auto order_id = accept(orders, market_key, request);
        const auto order = orders.find(order_id).value();
        const auto cutoff = orders.acceptance_cutoff();
        constexpr auto later_open = ReplayEvent::from_payload(BarOpenEvent{
            .starts_at = start + 1min, .price = price, .instrument_id = instrument,
        }, start + 1min).value();
        return !empty.includes(OrderId{}) && !empty.includes(order_id) && cutoff.includes(order_id) &&
               !next_bar_open_fill(event, order, start, empty, execution_id) &&
               next_bar_open_fill(later_open, order, start, cutoff, execution_id).has_value();
    }

}  // namespace

int main() {
    if (!fills_the_remaining_quantity() || !skips_ineligible_openings() ||
        !skips_limit_and_closed_orders() || !cutoff_stays_fixed_after_acceptance()) {
        std::fputs("Next-bar-open fill violated price, timing, or order eligibility\n", stderr);
        return 1;
    }
}
