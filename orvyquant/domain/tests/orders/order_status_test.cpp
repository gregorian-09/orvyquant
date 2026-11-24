#include "orvyquant/domain/headers/orders/order_status.hpp"

namespace {

    using orvyquant::is_terminal;
    using orvyquant::OrderStatus;

    static_assert(!is_terminal(OrderStatus::PendingAcceptance));
    static_assert(!is_terminal(OrderStatus::Working));
    static_assert(!is_terminal(OrderStatus::PartiallyFilled));
    static_assert(is_terminal(OrderStatus::Filled));
    static_assert(is_terminal(OrderStatus::Canceled));
    static_assert(is_terminal(OrderStatus::Rejected));
    static_assert(is_terminal(OrderStatus::Expired));
    static_assert(noexcept(is_terminal(OrderStatus::Working)));

}  // namespace

int main() {}
