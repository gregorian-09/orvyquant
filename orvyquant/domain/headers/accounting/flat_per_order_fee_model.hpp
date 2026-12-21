#ifndef ORVYQUANT_DOMAIN_FLAT_PER_ORDER_FEE_MODEL_HPP
#define ORVYQUANT_DOMAIN_FLAT_PER_ORDER_FEE_MODEL_HPP

#include "orvyquant/domain/headers/accounting/fee_model_event.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>

namespace orvyquant {

    /// Determines when a flat order fee becomes due.
    enum class FlatPerOrderFeeTiming : std::uint8_t {
        FirstFill,   ///< Post once with the first partial or complete fill.
        OrderFilled, ///< Post once only when a fill completes the order.
    };

    /**
     * @brief A configurable flat fee model for one fee per order.
     *
     * The default timing posts the fee with the first fill. Order-filled timing
     * waits until a fill makes the order's status `Filled`. The fee is posted
     * in the configured amount's currency and scale at the fill's execution
     * time. Firms can supply another `FeeModel` for different schedules,
     * posting times, or state. `OrderFilled` does not charge an order that is
     * canceled before completion.
     */
    class FlatPerOrderFeeModel {
    public:
        /// A prepared fee result; an empty posting range means no fee is due.
        struct Proposal {
            Proposal() noexcept = default;
            explicit Proposal(const FeePosting &posting) noexcept : posting_{posting} {}

            Proposal(const Proposal &) = delete;
            Proposal &operator=(const Proposal &) = delete;

            Proposal(Proposal &&other) noexcept : posting_{other.posting_} {
                other.posting_.reset();
            }

            ~Proposal() = default;

            Proposal &operator=(Proposal &&other) noexcept {
                if (this != &other) {
                    posting_ = other.posting_;
                    other.posting_.reset();
                }
                return *this;
            }

            /// Borrows the single prepared posting until this proposal changes or is destroyed.
            [[nodiscard]] std::span<const FeePosting> postings() const noexcept {
                if (!posting_) {
                    return {};
                }
                return {&*posting_, 1};
            }

            /// Discards the proposal after its effects have been committed.
            void consume() noexcept { posting_.reset(); }

        private:
            std::optional<FeePosting> posting_;
        };

        /**
         * @brief Configures the amount, category, and posting trigger.
         * @param amount Signed fee amount in its own currency and scale.
         * @param category_id Caller-defined fee category.
         * @param timing Trigger, defaulting to the first fill of the order.
         */
        constexpr FlatPerOrderFeeModel(
                const Money amount, const FeeCategoryId category_id,
                const FlatPerOrderFeeTiming timing = FlatPerOrderFeeTiming::FirstFill) noexcept
            : amount_{amount}, category_id_{category_id}, timing_{timing} {}

        /**
         * @brief Prepares the fee associated with a staged fill transition.
         * @param event Validated fill and order snapshots before and after it.
         * @return One fee posting when the configured trigger is reached, otherwise none.
         * @note Preparation does not mutate the model. The proposal is committed
         *       by the engine only after the associated accounting transaction succeeds.
         */
        [[nodiscard]] Proposal prepare(const FeeModelEvent &event) const noexcept {
            bool due = false;
            switch (timing_) {
            case FlatPerOrderFeeTiming::FirstFill:
                due = event.order_before.filled_quantity().scaled_units() == 0;
                break;
            case FlatPerOrderFeeTiming::OrderFilled:
                due = event.order_after.status() == OrderStatus::Filled;
                break;
            }
            if (!due) {
                return {};
            }
            return Proposal{FeePosting{
                    .amount = amount_,
                    .posting_time = event.fill.executed_at(),
                    .attribution = event.fill.order_id(),
                    .category_id = category_id_,
            }};
        }

        /**
         * @brief Estimates the remaining unposted charge for one working order.
         * @param event Order state and capital decision time.
         * @return A borrowed one-element view for a possible positive fee, or empty.
         * @note The view borrows this model's configured amount and is valid
         *       only while the model remains alive and unmoved.
         */
        [[nodiscard]] std::span<const Money> estimate_reserve(
                const FeeReserveEstimateEvent &event) const & noexcept {
            if (amount_.scaled_units() <= 0 || is_terminal(event.order.status())) {
                return {};
            }
            bool fee_remains_possible = false;
            switch (timing_) {
            case FlatPerOrderFeeTiming::FirstFill:
                fee_remains_possible = event.order.filled_quantity().scaled_units() == 0;
                break;
            case FlatPerOrderFeeTiming::OrderFilled:
                fee_remains_possible = true;
                break;
            }
            return fee_remains_possible ? std::span<const Money>{&amount_, 1}
                                        : std::span<const Money>{};
        }

        /**
         * @brief Leaves order lifecycle transitions uncharged by this fill-only model.
         * @param event Accepted, rejected, or terminal order transition.
         * @return An empty proposal; the configured flat amount is posted on fills only.
         */
        [[nodiscard]] static Proposal prepare_lifecycle(const OrderLifecycleFeeEvent &event) noexcept {
            static_cast<void>(event);
            return {};
        }

        /// Completes the model protocol; this stateless model has no state to update.
        // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved): commit consumes the proposal in place; moving it would not alter its contract.
        static void commit(Proposal &&proposal) noexcept { proposal.consume(); }

    private:
        Money amount_;
        FeeCategoryId category_id_;
        FlatPerOrderFeeTiming timing_;
    };

    static_assert(sizeof(FlatPerOrderFeeModel) <= 24);
    static_assert(std::is_trivially_copyable_v<FlatPerOrderFeeModel>);
    static_assert(!std::is_trivially_copyable_v<FlatPerOrderFeeModel::Proposal>);
    static_assert(!std::is_copy_constructible_v<FlatPerOrderFeeModel::Proposal>);
    static_assert(std::is_nothrow_move_constructible_v<FlatPerOrderFeeModel::Proposal>);

} // namespace orvyquant

#endif
