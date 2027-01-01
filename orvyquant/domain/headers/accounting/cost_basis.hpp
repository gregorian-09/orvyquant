#ifndef ORVYQUANT_DOMAIN_COST_BASIS_HPP
#define ORVYQUANT_DOMAIN_COST_BASIS_HPP

#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Context required to preserve the units of a simple cash-asset fill lot.
    struct CostBasisInput {
        Fill fill;                               ///< Accepted execution to stage.
        CurrencyId pricing_currency;             ///< Currency of the per-unit execution price.
        PriceScale price_scale;                  ///< Price scale effective for this fill.
        std::uint8_t quantity_decimal_places;     ///< Quantity scale effective for this fill.
    };

    /// One remaining FIFO lot with the exact terms under which it was opened.
    struct CostBasisLot {
        PositionSide side;                       ///< Long for a buy lot, short for a sell lot.
        Quantity quantity;                       ///< Remaining quantity in the stored decimal scale.
        std::uint8_t quantity_decimal_places;     ///< Decimal places used by `quantity`.
        CurrencyId pricing_currency;             ///< Currency of the recorded per-unit price.
        Price entry_price;                       ///< Execution price that opened the lot.
        PriceScale price_scale;                  ///< Price scale effective when the lot opened.
        ExecutionId opening_execution_id;        ///< Fill that opened this lot.
        MarketTimestamp opened_at;               ///< Simulated execution time.
    };

    /// Failures reported while staging simple cash-asset FIFO lots.
    enum class CostBasisError : std::uint8_t {
        WrongThread,             ///< The call is outside the book's owner thread.
        InvalidQuantityScale,    ///< Quantity decimal places are outside the supported range.
        InvalidOrderSide,        ///< The fill side is not buy or sell.
        QuantityOutOfRange,      ///< Rescaling quantity for FIFO matching would overflow.
        StaleProposal,           ///< Another proposal committed after this one was staged.
        StorageOutOfRange,       ///< The book cannot represent another instrument or lot.
        InvalidPolicyProposal,   ///< A user-defined cost-basis model returned an invalid proposal.
    };

    /// Result when an atomic fill and its cost-basis proposal are applied together.
    using CostBasisTransactionError = std::variant<CostBasisError, TradePostingError>;
    class FifoCostBasisBook;

    /// Move-only proposal for a lot change staged before its ledger transaction.
    class PreparedCostBasisChange {
    public:
        PreparedCostBasisChange(const PreparedCostBasisChange&) = delete;
        PreparedCostBasisChange& operator=(const PreparedCostBasisChange&) = delete;
        PreparedCostBasisChange(PreparedCostBasisChange&&) noexcept = default;
        PreparedCostBasisChange& operator=(PreparedCostBasisChange&&) noexcept = default;
        ~PreparedCostBasisChange() = default;

    private:
        friend class FifoCostBasisBook;
        PreparedCostBasisChange(const CostBasisInput &input, std::vector<CostBasisLot> next_lots,
                                const std::uint64_t version, const bool inserts_instrument,
                                std::optional<CostBasisLot> appended_lot = std::nullopt) noexcept
            : input_{input}, next_lots_{std::move(next_lots)}, version_{version},
              inserts_instrument_{inserts_instrument}, appended_lot_{appended_lot} {}

        CostBasisInput input_;
        std::vector<CostBasisLot> next_lots_;
        std::uint64_t version_{};
        bool inserts_instrument_{};
        std::optional<CostBasisLot> appended_lot_;
    };

    static_assert(std::is_nothrow_move_constructible_v<PreparedCostBasisChange>);

    /// Stages FIFO lot updates for simple cash assets; the caller selects eligible fills.
    class FifoCostBasisBook {
        struct InstrumentLots {
            InstrumentId instrument_id;
            std::vector<CostBasisLot> lots;
        };
        struct QuantityScaleConversion {
            std::uint8_t from;
            std::uint8_t to;
        };
        using Iterator = std::vector<InstrumentLots>::iterator;
        using ConstIterator = std::vector<InstrumentLots>::const_iterator;

    public:
        using proposal_type = PreparedCostBasisChange;

        FifoCostBasisBook() = default;
        FifoCostBasisBook(const FifoCostBasisBook&) = delete;
        FifoCostBasisBook& operator=(const FifoCostBasisBook&) = delete;
        FifoCostBasisBook(FifoCostBasisBook&&) = delete;
        FifoCostBasisBook& operator=(FifoCostBasisBook&&) = delete;
        ~FifoCostBasisBook() = default;

        /**
         * @brief Stages FIFO consumption or lot creation without changing lot data.
         * @param input Fill and the instrument scales effective at its execution.
         * @return A move-only proposal or a typed validation failure.
         * @throws std::bad_alloc If staging storage cannot be allocated.
         */
        [[nodiscard]] Result<PreparedCostBasisChange, CostBasisError> prepare(
                const CostBasisInput& input) {
            using Outcome = Result<PreparedCostBasisChange, CostBasisError>;
            if (std::this_thread::get_id() != owner_) {
                return Outcome::failure(CostBasisError::WrongThread);
            }
            if (input.quantity_decimal_places > max_quantity_decimal_places) {
                return Outcome::failure(CostBasisError::InvalidQuantityScale);
            }
            if (version_ == std::numeric_limits<std::uint64_t>::max()) {
                return Outcome::failure(CostBasisError::StaleProposal);
            }
            const auto fill_side = side_for(input.fill.side());
            if (!fill_side) {
                return Outcome::failure(CostBasisError::InvalidOrderSide);
            }
            const auto instrument_id = input.fill.instrument_id();
            const auto position = find_instrument(instrument_id);
            const bool inserts_instrument = position == instruments_.end() ||
                position->instrument_id != instrument_id;
            if (!inserts_instrument && position->lots.front().side == *fill_side) {
                if (!reserve_one_more(position->lots)) {
                    return Outcome::failure(CostBasisError::StorageOutOfRange);
                }
                return Outcome::success(PreparedCostBasisChange{
                        input, {}, version_, false,
                        make_lot(input, *fill_side, input.fill.quantity(), input.quantity_decimal_places)});
            }
            const std::span<const CostBasisLot> existing = inserts_instrument
                ? std::span<const CostBasisLot>{}
                : std::span<const CostBasisLot>{position->lots};
            auto staged = stage_lots(existing, input, *fill_side);
            if (!staged) {
                return Outcome::failure(staged.error());
            }
            if (inserts_instrument && !reserve_one_more(instruments_)) {
                return Outcome::failure(CostBasisError::StorageOutOfRange);
            }
            return Outcome::success(PreparedCostBasisChange{
                    input, std::move(staged).value(), version_, inserts_instrument});
        }

        /// Checks whether a proposal still matches the book state and owner thread.
        [[nodiscard]] bool ready(const PreparedCostBasisChange& proposal) const noexcept {
            if (std::this_thread::get_id() != owner_ || proposal.version_ != version_) {
                return false;
            }
            if (!proposal.inserts_instrument_) {
                const auto position = find_instrument(proposal.input_.fill.instrument_id());
                return position != instruments_.end() &&
                       position->instrument_id == proposal.input_.fill.instrument_id();
            }
            return true;
        }

        /**
         * @brief Commits a ready proposal without allocation or exceptions.
         * @param proposal Prepared change; it must still satisfy `ready`.
         * @return False if the proposal became stale or the call is on another thread.
         */
        [[nodiscard]] bool commit(PreparedCostBasisChange proposal) noexcept {
            if (!ready(proposal)) {
                return false;
            }
            const auto instrument_id = proposal.input_.fill.instrument_id();
            const auto position = find_instrument(instrument_id);
            auto next_lots = std::move(proposal.next_lots_);
            if (proposal.inserts_instrument_) {
                instruments_.insert(position, InstrumentLots{.instrument_id = instrument_id,
                                                             .lots = std::move(next_lots)});
            } else if (proposal.appended_lot_) {
                position->lots.push_back(*proposal.appended_lot_);
            } else if (next_lots.empty()) {
                instruments_.erase(position);
            } else {
                position->lots.swap(next_lots);
            }
            ++version_;
            return true;
        }

        /// Borrows FIFO lots in opening order; the span lasts until the next commit.
        [[nodiscard]] std::span<const CostBasisLot> lots(const InstrumentId instrument_id) const noexcept {
            if (std::this_thread::get_id() != owner_) {
                return {};
            }
            const auto position = find_instrument(instrument_id);
            return position == instruments_.end() || position->instrument_id != instrument_id
                ? std::span<const CostBasisLot>{}
                : std::span<const CostBasisLot>{position->lots};
        }

    private:
        [[nodiscard]] static constexpr std::optional<PositionSide> side_for(const OrderSide side) noexcept {
            if (side == OrderSide::Buy) {
                return PositionSide::Long;
            }
            if (side == OrderSide::Sell) {
                return PositionSide::Short;
            }
            return std::nullopt;
        }

        [[nodiscard]] Iterator find_instrument(const InstrumentId instrument_id) noexcept {
            return std::ranges::lower_bound(instruments_, instrument_id, {}, &InstrumentLots::instrument_id);
        }

        [[nodiscard]] ConstIterator find_instrument(const InstrumentId instrument_id) const noexcept {
            return std::ranges::lower_bound(instruments_, instrument_id, {}, &InstrumentLots::instrument_id);
        }

        template <typename Value>
        [[nodiscard]] static bool reserve_one_more(std::vector<Value>& values) {
            if (values.size() == values.max_size()) {
                return false;
            }
            if (values.capacity() > values.size()) {
                return true;
            }
            auto next_capacity = std::size_t{1};
            if (values.capacity() != 0) {
                next_capacity = values.capacity() > values.max_size() / 2
                    ? values.max_size() : values.capacity() * 2;
            }
            values.reserve(std::max(values.size() + 1, next_capacity));
            return true;
        }

        [[nodiscard]] static std::optional<Quantity> rescale(
                const Quantity quantity, const QuantityScaleConversion conversion) noexcept {
            auto units = quantity.scaled_units();
            for (auto place = conversion.from; place < conversion.to; ++place) {
                if (units > std::numeric_limits<std::uint64_t>::max() / 10) {
                    return std::nullopt;
                }
                units *= 10;
            }
            return Quantity::from_scaled_units(units);
        }

        [[nodiscard]] static CostBasisLot make_lot(const CostBasisInput& input, const PositionSide side,
                                                   const Quantity quantity,
                                                   const std::uint8_t quantity_scale) noexcept {
            return CostBasisLot{.side = side,
                                .quantity = quantity,
                                .quantity_decimal_places = quantity_scale,
                                .pricing_currency = input.pricing_currency,
                                .entry_price = input.fill.price(),
                                .price_scale = input.price_scale,
                                .opening_execution_id = input.fill.execution_id(),
                                .opened_at = input.fill.executed_at()};
        }

        [[nodiscard]] static Result<std::vector<CostBasisLot>, CostBasisError> stage_lots(
                const std::span<const CostBasisLot> existing, const CostBasisInput& input,
                const PositionSide fill_side) {
            using Outcome = Result<std::vector<CostBasisLot>, CostBasisError>;
            std::vector<CostBasisLot> next_lots;
            if (existing.size() >= next_lots.max_size()) {
                return Outcome::failure(CostBasisError::StorageOutOfRange);
            }
            next_lots.reserve(existing.size() + 1);
            if (existing.empty()) {
                next_lots.push_back(make_lot(input, fill_side, input.fill.quantity(),
                                             input.quantity_decimal_places));
                return Outcome::success(std::move(next_lots));
            }

            auto remaining = input.fill.quantity();
            auto remaining_scale = input.quantity_decimal_places;
            for (const auto& lot : existing) {
                if (lot.side != existing.front().side) {
                    return Outcome::failure(CostBasisError::InvalidOrderSide);
                }
                if (remaining.scaled_units() == 0) {
                    next_lots.push_back(lot);
                    continue;
                }
                const auto common_scale = std::max(remaining_scale, lot.quantity_decimal_places);
                const auto comparable_remaining = rescale(
                        remaining, QuantityScaleConversion{.from = remaining_scale, .to = common_scale});
                const auto comparable_lot = rescale(
                        lot.quantity,
                        QuantityScaleConversion{.from = lot.quantity_decimal_places, .to = common_scale});
                if (!comparable_remaining || !comparable_lot) {
                    return Outcome::failure(CostBasisError::QuantityOutOfRange);
                }
                if (comparable_remaining->scaled_units() >= comparable_lot->scaled_units()) {
                    const auto next_remaining = comparable_remaining->checked_subtract(*comparable_lot);
                    if (!next_remaining) {
                        return Outcome::failure(CostBasisError::QuantityOutOfRange);
                    }
                    remaining = *next_remaining;
                    remaining_scale = common_scale;
                    continue;
                }
                const auto lot_remainder = comparable_lot->checked_subtract(*comparable_remaining);
                if (!lot_remainder) {
                    return Outcome::failure(CostBasisError::QuantityOutOfRange);
                }
                auto updated_lot = lot;
                updated_lot.quantity = *lot_remainder;
                updated_lot.quantity_decimal_places = common_scale;
                next_lots.push_back(updated_lot);
                remaining = Quantity{};
            }
            if (remaining.scaled_units() != 0) {
                next_lots.push_back(make_lot(input, fill_side, remaining, remaining_scale));
            }
            return Outcome::success(std::move(next_lots));
        }

        const std::thread::id owner_{std::this_thread::get_id()};
        std::vector<InstrumentLots> instruments_;
        std::uint64_t version_{};
    };

    /// Extension contract for cost-basis policies that stage no-throw fill updates.
    template <typename Policy>
    concept TransactionalCostBasisPolicy = requires(
            Policy& policy, const CostBasisInput& input, typename Policy::proposal_type& proposal) {
        { policy.prepare(input) } -> std::same_as<Result<typename Policy::proposal_type, CostBasisError>>;
        { policy.ready(proposal) } noexcept -> std::same_as<bool>;
        { policy.commit(std::move(proposal)) } noexcept -> std::same_as<bool>;
    };

    /**
     * @brief Applies a fill and commits its prepared cost basis in the ledger transaction.
     * @param ledger Portfolio ledger that owns the cash and position transition.
     * @param policy Cost-basis model whose proposal commits without throwing.
     * @param input Fill and the price/quantity scales used by the basis model.
     * @param posting Cash movement linked to the execution.
     * @param fees Execution-time fee postings for this fill.
     * @return Ledger status or a cost-basis/ledger validation error.
     * @throws std::bad_alloc If either participant cannot stage storage.
     */
    template <TransactionalCostBasisPolicy Policy>
    [[nodiscard]] Result<TradePostingStatus, CostBasisTransactionError> apply_trade_with_cost_basis(
            PortfolioLedger& ledger, Policy& policy, const CostBasisInput& input,
            const CashPosting& posting, const std::span<const FeePosting> fees = {}) {
        using Outcome = Result<TradePostingStatus, CostBasisTransactionError>;
        if (ledger.execution_fill(input.fill.execution_id()) != nullptr) {
            const auto existing = ledger.apply_trade_with_fees(input.fill, posting, fees, []() noexcept {});
            return existing ? Outcome::success(existing.value())
                            : Outcome::failure(CostBasisTransactionError{existing.error()});
        }
        auto prepared = policy.prepare(input);
        if (!prepared) {
            return Outcome::failure(CostBasisTransactionError{prepared.error()});
        }
        auto proposal = std::move(prepared).value();
        if (!policy.ready(proposal)) {
            return Outcome::failure(CostBasisTransactionError{CostBasisError::StaleProposal});
        }
        const auto finalized = [&policy, &proposal]() noexcept {
            if (!policy.commit(std::move(proposal))) {
                std::terminate();
            }
        };
        const auto applied = ledger.apply_trade_with_fees(input.fill, posting, fees, finalized);
        return applied ? Outcome::success(applied.value())
                       : Outcome::failure(CostBasisTransactionError{applied.error()});
    }

} // namespace orvyquant

#endif
