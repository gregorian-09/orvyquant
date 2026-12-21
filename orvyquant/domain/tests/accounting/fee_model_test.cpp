#include "orvyquant/concepts/headers/concepts.hpp"
#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"

#include <array>
#include <chrono>
#include <exception>
#include <span>
#include <utility>

namespace {

    using orvyquant::CurrencyId;
    using orvyquant::ExecutionId;
    using orvyquant::FeeCategoryId;
    using orvyquant::FeeModel;
    using orvyquant::FeeModelEvent;
    using orvyquant::FeeReserveEstimateEvent;
    using orvyquant::FeeReserveEstimateModel;
    using orvyquant::Fill;
    using orvyquant::FlatPerOrderFeeModel;
    using orvyquant::FlatPerOrderFeeTiming;
    using orvyquant::InstrumentId;
    using orvyquant::MarketTimestamp;
    using orvyquant::Money;
    using orvyquant::OrderId;
    using orvyquant::OrderLifecycleFeeModel;
    using orvyquant::OrderRequest;
    using orvyquant::OrderSide;
    using orvyquant::OrderStatus;
    using orvyquant::Price;
    using orvyquant::Quantity;
    using orvyquant::WorkingOrder;

    constexpr CurrencyId usd{1};
    constexpr InstrumentId stock{1};
    constexpr OrderId order_id{7};
    constexpr FeeCategoryId commission{1};
    template <typename Outcome>
    constexpr auto must_value(Outcome &&outcome) {
        if (!outcome.has_value()) {
            throw "test fixture expected a valid value";
        }
        return std::forward<Outcome>(outcome).value();
    }

    constexpr auto fee_amount = must_value(Money::from_scaled_units(usd, 100, 2));
    constexpr auto price = must_value(Price::from_scaled_units(5'000));
    constexpr auto five_shares = must_value(Quantity::from_scaled_units(5));
    constexpr auto ten_shares = must_value(Quantity::from_scaled_units(10));
    constexpr MarketTimestamp first_time{std::chrono::seconds{10}};
    constexpr MarketTimestamp second_time{std::chrono::seconds{20}};

    struct MutablePreparationModel {
        using Proposal = FlatPerOrderFeeModel::Proposal;
        std::size_t preparations{};

        [[nodiscard]] Proposal prepare(const FeeModelEvent &event) {
            static_cast<void>(event);
            ++preparations;
            return {};
        }

        void commit([[maybe_unused]] Proposal proposal) noexcept {}
    };

    struct ThrowingCommitModel {
        using Proposal = FlatPerOrderFeeModel::Proposal;
        [[nodiscard]] static Proposal prepare(const FeeModelEvent & /*unused*/) {
            return {};
        }
        void commit([[maybe_unused]] Proposal proposal) {}
    };

    struct WrongPostingModel {
        struct WrongProposal {
            [[nodiscard]] std::span<const int> postings() const noexcept {
                return values;
            }
            std::array<int, 1> values{};
        };
        using Proposal = WrongProposal;
        [[nodiscard]] static Proposal prepare(const FeeModelEvent & /*unused*/) {
            return {};
        }
        void commit([[maybe_unused]] Proposal proposal) noexcept {}
    };

    struct WrongFeeEstimateModel {
        using Proposal = FlatPerOrderFeeModel::Proposal;

        [[nodiscard]] static Proposal prepare(const FeeModelEvent & /*unused*/) {
            return {};
        }
        static void commit([[maybe_unused]] Proposal &&proposal) noexcept {}
        [[nodiscard]] static std::span<const int> estimate_reserve(
                const FeeReserveEstimateEvent & /*unused*/) noexcept {
            return {};
        }
    };

    static_assert(FeeModel<FlatPerOrderFeeModel>);
    static_assert(FeeReserveEstimateModel<FlatPerOrderFeeModel>);
    static_assert(!FeeReserveEstimateModel<int>);
    static_assert(OrderLifecycleFeeModel<FlatPerOrderFeeModel>);
    static_assert(!FeeModel<MutablePreparationModel>);
    static_assert(!FeeModel<ThrowingCommitModel>);
    static_assert(!FeeModel<WrongPostingModel>);
    static_assert(FeeModel<WrongFeeEstimateModel>);
    static_assert(!FeeReserveEstimateModel<WrongFeeEstimateModel>);

    [[nodiscard]] bool apply_fill(WorkingOrder &order, const Fill &fill) noexcept {
        return order.apply_fill(fill).has_value();
    }

    [[nodiscard]] Fill make_fill(const ExecutionId execution_id,
                                 const MarketTimestamp time) {
        return must_value(Fill::from_execution(
                execution_id, order_id, stock, OrderSide::Buy, price, five_shares, time));
    }

    /** @brief Covers fee reserves before fills, across partial fills, and after terminal states. */
    [[nodiscard]] bool fee_reserve_estimates_follow_order_state() {
        constexpr auto request =
                must_value(OrderRequest::market(stock, OrderSide::Buy, ten_shares));
        const auto initial = WorkingOrder::from_accepted(order_id, request);
        auto partial = initial;
        if (!apply_fill(partial, make_fill(ExecutionId{1}, first_time))) {
            return false;
        }
        auto complete = partial;
        if (!apply_fill(complete, make_fill(ExecutionId{2}, second_time))) {
            return false;
        }
        auto canceled = initial;
        if (!canceled.cancel()) {
            return false;
        }
        auto pending_cancel = initial;
        if (!pending_cancel.request_cancel()) {
            return false;
        }

        const FlatPerOrderFeeModel first_fill_fee{fee_amount, commission};
        const auto first_fill_initial = first_fill_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = initial, .as_of = first_time});
        const auto first_fill_partial = first_fill_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = partial, .as_of = second_time});
        const auto first_fill_canceled = first_fill_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = canceled, .as_of = second_time});
        const auto first_fill_pending_cancel = first_fill_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = pending_cancel, .as_of = second_time});
        if (first_fill_initial.size() != 1 || first_fill_initial.front() != fee_amount ||
            !first_fill_partial.empty() || !first_fill_canceled.empty() ||
            first_fill_pending_cancel.size() != 1 ||
            first_fill_pending_cancel.front() != fee_amount) {
            return false;
        }

        const FlatPerOrderFeeModel completion_fee{
                fee_amount, commission, FlatPerOrderFeeTiming::OrderFilled};
        const auto completion_initial = completion_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = initial, .as_of = first_time});
        const auto completion_partial = completion_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = partial, .as_of = second_time});
        const auto completion_filled = completion_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = complete, .as_of = second_time});
        const auto completion_canceled = completion_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = canceled, .as_of = second_time});
        const auto completion_pending_cancel = completion_fee.estimate_reserve(
                FeeReserveEstimateEvent{.order = pending_cancel, .as_of = second_time});
        if (completion_initial.size() != 1 || completion_initial.front() != fee_amount ||
            completion_partial.size() != 1 || completion_partial.front() != fee_amount ||
            !completion_filled.empty() || !completion_canceled.empty() ||
            completion_pending_cancel.size() != 1 ||
            completion_pending_cancel.front() != fee_amount) {
            return false;
        }

        const auto rebate_amount = must_value(Money::from_scaled_units(usd, -100, 2));
        const FlatPerOrderFeeModel rebate{rebate_amount, commission};
        const auto rebate_estimate = rebate.estimate_reserve(
                FeeReserveEstimateEvent{.order = initial, .as_of = first_time});
        return rebate_estimate.empty();
    }

} // namespace

int main() noexcept try {
    if (!fee_reserve_estimates_follow_order_state()) {
        return 10;
    }

    constexpr auto request =
            must_value(OrderRequest::market(stock, OrderSide::Buy, ten_shares));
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
    if (!apply_fill(after_second, second_fill) ||
        after_second.status() != OrderStatus::Filled) {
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
        first_proposal.postings().front().order_id() != order_id ||
        first_proposal.postings().front().category_id != commission ||
        first_proposal.postings().front().posting_time != first_time) {
        return 3;
    }
    orvyquant::FlatPerOrderFeeModel::commit(std::move(first_proposal));
    if (!first_proposal.postings().empty()) { // NOLINT(bugprone-use-after-move):
                                              // proposal guarantees an empty moved-from range.
        return 4;
    }
    auto second_proposal = first_fill_fee.prepare(second_event);
    if (!second_proposal.postings().empty()) {
        return 5;
    }
    orvyquant::FlatPerOrderFeeModel::commit(std::move(second_proposal));

    FlatPerOrderFeeModel completion_fee{fee_amount, commission,
                                        FlatPerOrderFeeTiming::OrderFilled};
    auto partial_proposal = completion_fee.prepare(first_event);
    if (!partial_proposal.postings().empty()) {
        return 6;
    }
    orvyquant::FlatPerOrderFeeModel::commit(std::move(partial_proposal));
    auto completed_proposal = completion_fee.prepare(second_event);
    if (completed_proposal.postings().size() != 1 ||
        completed_proposal.postings().front().amount.scaled_units() != 100 ||
        completed_proposal.postings().front().amount.currency_id() != usd ||
        completed_proposal.postings().front().amount.decimal_places() != 2 ||
        completed_proposal.postings().front().order_id() != order_id ||
        completed_proposal.postings().front().category_id != commission ||
        completed_proposal.postings().front().posting_time != second_time) {
        return 8;
    }
    orvyquant::FlatPerOrderFeeModel::commit(std::move(completed_proposal));
    if (!completed_proposal.postings().empty()) { // NOLINT(bugprone-use-after-move):
                                                  // proposal guarantees an empty moved-from range.
        return 9;
    }

    return 0;
} catch (...) {
    return 1;
}
