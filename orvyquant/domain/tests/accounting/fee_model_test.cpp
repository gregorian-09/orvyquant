#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"

#include <array>
#include <chrono>
#include <span>

namespace {

    using orvyquant::CurrencyId;
    using orvyquant::ExecutionId;
    using orvyquant::FeeCategoryId;
    using orvyquant::FeeModel;
    using orvyquant::FeeModelEvent;
    using orvyquant::Fill;
    using orvyquant::FlatPerOrderFeeModel;
    using orvyquant::FlatPerOrderFeeTiming;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::Money;
    using orvyquant::OrderId;
    using orvyquant::OrderSide;
    using orvyquant::OrderStatus;
    using orvyquant::OrderRequest;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::WorkingOrder;

    constexpr CurrencyId usd{1};
    constexpr InstrumentId stock{1};
    constexpr OrderId order_id{7};
    constexpr FeeCategoryId commission{1};
    constexpr auto fee_amount = Money::from_scaled_units(usd, 100, 2).value();
    constexpr auto price = Price::from_scaled_units(5'000).value();
    constexpr auto five_shares = Quantity::from_scaled_units(5).value();
    constexpr auto ten_shares = Quantity::from_scaled_units(10).value();
    constexpr MarketTimestamp first_time{std::chrono::seconds{10}};
    constexpr MarketTimestamp second_time{std::chrono::seconds{20}};

    struct MutablePreparationModel {
        using Proposal = FlatPerOrderFeeModel::Proposal;
        [[nodiscard]] Proposal prepare(const FeeModelEvent&) { return {}; }
        void commit(Proposal&&) noexcept {}
    };

    struct ThrowingCommitModel {
        using Proposal = FlatPerOrderFeeModel::Proposal;
        [[nodiscard]] Proposal prepare(const FeeModelEvent&) const { return {}; }
        void commit(Proposal&&) {}
    };

    struct WrongPostingModel {
        struct WrongProposal {
            [[nodiscard]] std::span<const int> postings() const noexcept { return values; }
            std::array<int, 1> values{};
        };
        using Proposal = WrongProposal;
        [[nodiscard]] Proposal prepare(const FeeModelEvent&) const { return {}; }
        void commit(Proposal&&) noexcept {}
    };

    static_assert(FeeModel<FlatPerOrderFeeModel>);
    static_assert(!FeeModel<MutablePreparationModel>);
    static_assert(!FeeModel<ThrowingCommitModel>);
    static_assert(!FeeModel<WrongPostingModel>);

    [[nodiscard]] bool apply_fill(WorkingOrder& order, const Fill& fill) noexcept {
        return order.apply_fill(fill).has_value();
    }

    [[nodiscard]] Fill make_fill(const ExecutionId execution_id, const MarketTimestamp time) {
        return Fill::from_execution(execution_id, order_id, stock, OrderSide::Buy,
                                    price, five_shares, time).value();
    }

}  // namespace

int main() {
    constexpr auto request = OrderRequest::market(stock, OrderSide::Buy, ten_shares).value();
    const auto first_fill = make_fill(ExecutionId{1}, first_time);
    const auto second_fill = make_fill(ExecutionId{2}, second_time);
    constexpr auto initial = WorkingOrder::from_accepted(order_id, request);

    auto after_first = initial;
    if (!apply_fill(after_first, first_fill) ||
        after_first.status() != OrderStatus::PartiallyFilled) {
        return 1;
    }
    const FeeModelEvent first_event{
        .fill = first_fill,
        .order_before = initial,
        .order_after = after_first,
    };

    auto after_second = after_first;
    if (!apply_fill(after_second, second_fill) || after_second.status() != OrderStatus::Filled) {
        return 2;
    }
    const FeeModelEvent second_event{
        .fill = second_fill,
        .order_before = after_first,
        .order_after = after_second,
    };

    FlatPerOrderFeeModel first_fill_fee{fee_amount, commission};
    auto first_proposal = first_fill_fee.prepare(first_event);
    if (first_proposal.postings().size() != 1 ||
        first_proposal.postings().front().amount.scaled_units() != 100 ||
        first_proposal.postings().front().amount.currency_id() != usd ||
        first_proposal.postings().front().amount.decimal_places() != 2 ||
        first_proposal.postings().front().order_id != order_id ||
        first_proposal.postings().front().category_id != commission ||
        first_proposal.postings().front().posting_time != first_time) {
        return 3;
    }
    first_fill_fee.commit(std::move(first_proposal));
    if (!first_proposal.postings().empty()) {
        return 4;
    }
    auto second_proposal = first_fill_fee.prepare(second_event);
    if (!second_proposal.postings().empty()) {
        return 5;
    }
    first_fill_fee.commit(std::move(second_proposal));

    FlatPerOrderFeeModel completion_fee{fee_amount, commission,
                                        FlatPerOrderFeeTiming::OrderFilled};
    auto partial_proposal = completion_fee.prepare(first_event);
    if (!partial_proposal.postings().empty()) {
        return 6;
    }
    completion_fee.commit(std::move(partial_proposal));
    auto completed_proposal = completion_fee.prepare(second_event);
    if (completed_proposal.postings().size() != 1 ||
        completed_proposal.postings().front().amount.scaled_units() != 100 ||
        completed_proposal.postings().front().amount.currency_id() != usd ||
        completed_proposal.postings().front().amount.decimal_places() != 2 ||
        completed_proposal.postings().front().order_id != order_id ||
        completed_proposal.postings().front().category_id != commission ||
        completed_proposal.postings().front().posting_time != second_time) {
        return 8;
    }
    completion_fee.commit(std::move(completed_proposal));
    if (!completed_proposal.postings().empty()) {
        return 9;
    }

    return 0;
}
