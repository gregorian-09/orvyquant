#ifndef ORVYQUANT_DOMAIN_ACCOUNTING_CAPITAL_POLICY_HPP
#define ORVYQUANT_DOMAIN_ACCOUNTING_CAPITAL_POLICY_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/cash_posting.hpp"
#include "orvyquant/domain/headers/accounting/fee_posting.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"
#include "orvyquant/domain/headers/orders/hard_risk.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// How a working order's reserve changes as its open quantity decreases.
    enum class CapitalReservationRemainderPolicy : std::uint8_t {
        ProportionalToOpenQuantity, ///< Scale each amount by remaining / prior open quantity.
        RetainUntilTerminal,        ///< Keep the original reserve until completion or closure.
    };

    /// A mark the capital policy may use, with its information-availability time.
    struct CapitalMark {
        InstrumentId instrument_id{}; ///< Instrument whose normalized price is marked.
        Price price;                  ///< Mark in the instrument's configured price scale.
        MarketTimestamp available_at; ///< Earliest replay time at which this mark is usable.
    };

    /// Conservative cash-price adjustment applied to market-like buy orders.
    struct CashPriceBuffer {
        std::uint32_t basis_points{}; ///< Percentage increase in 1/10,000 units.
        std::uint32_t ticks{};        ///< Additional active tick increments.
    };

    /// Per-instrument override for an account's default cash-price buffer.
    struct CashPriceBufferOverride {
        InstrumentId instrument_id; ///< Instrument receiving this override.
        CashPriceBuffer buffer;     ///< Buffer used instead of the account default.
    };

    /// Configuration borrowed by one cash-only capital policy instance.
    /// The override range must remain alive and unchanged while the policy is used.
    struct CashOnlyCapitalPolicyConfig {
        CashPriceBuffer account_buffer{};                              ///< Default buffer for market-like buy orders.
        std::span<const CashPriceBufferOverride> instrument_overrides; ///< Optional overrides.
    };

    /// Existing protected cash earmark; repeated currencies use separate entries.
    struct CapitalReservation {
        OrderId order_id; ///< Accepted order holding the reservation.
        Money amount;     ///< Nonnegative amount reserved in this currency and scale.
    };

    static_assert(std::is_trivially_copyable_v<CapitalMark>);
    static_assert(std::is_trivially_copyable_v<CapitalReservation>);
    static_assert(sizeof(CapitalMark) <= 24);
    static_assert(sizeof(CapitalReservation) <= 24);

    /// Why capital input or a policy proposal could not be used.
    enum class CapitalPolicyError : std::uint8_t {
        MissingPolicy,          ///< No capital policy is configured for this instrument.
        InvalidCandidate,       ///< Candidate has an invalid source, instrument, or quantity.
        FutureMark,             ///< Snapshot contains a mark not yet available at its decision time.
        InvalidTermsTime,       ///< Snapshot terms are not known and effective at its decision time.
        InvalidInstrumentTerms, ///< Terms are malformed or ambiguous for the requested instrument.
        MissingInstrumentTerms, ///< No active terms identify the candidate's capital convention.
        UnsupportedInstrument,  ///< The selected policy does not define this instrument family.
        MissingReserveEstimate, ///< No budget or reserve estimate was supplied for the candidate.
        MissingTickSize,        ///< A tick buffer was configured without an active tick rule.
        InvalidMark,            ///< The latest eligible mark is non-positive or ambiguous.
        InvalidBuffer,          ///< Buffer overrides contain an invalid or duplicate instrument.
        MissingCashBalance,     ///< A reservation currency has no opened cash balance.
        InvalidReservation,     ///< A reservation has no accepted order identity.
        ScaleMismatch,          ///< Monetary amounts use different decimal scales.
        NegativeReserve,        ///< A reserve proposal cannot reserve a negative amount.
        DuplicateCurrency,      ///< A per-currency input or proposal contains duplicate entries.
        AmountOutOfRange,       ///< Checked aggregation or subtraction exceeded the Money range.
        InvalidProposal,        ///< Policy output does not match its candidate or input units.
        AllocationFailure,      ///< Proposal storage could not be allocated.
        InsufficientExecutionCapital, ///< Candidate cash and charges would use another order's reserve.
    };

    /// Typed diagnostic returned without mutating cash, positions, or reservations.
    struct CapitalPolicyDiagnostic {
        CapitalPolicyError error;                  ///< Failure category.
        MarketTimestamp as_of;                     ///< Capital decision time.
        std::optional<InstrumentId> instrument_id; ///< Relevant instrument, if known.
        std::optional<CurrencyId> currency_id;     ///< Relevant currency, if known.
    };

    /// Read-only point-in-time capital data borrowed for one policy call.
    class CapitalSnapshot {
    public:
        /**
         * @brief Creates a snapshot and rejects future marks or inactive terms.
         * @param as_of Capital decision time.
         * @param settled_cash Cash balances in their original currencies.
         * @param positions Committed net positions.
         * @param reservations Existing order reserves, one amount per currency.
         * @param terms Instrument terms active and known at `as_of`.
         * @param marks Marks available no later than `as_of`.
         * @return A borrowed read-only snapshot or a time-eligibility diagnostic.
         * @note All input ranges must remain alive and unmodified during policy evaluation.
         */
        [[nodiscard]] static Result<CapitalSnapshot, CapitalPolicyDiagnostic> make(
                const MarketTimestamp as_of, const std::span<const Money> settled_cash,
                const std::span<const Position> positions,
                const std::span<const CapitalReservation> reservations,
                const std::span<const InstrumentTermsRevision> terms,
                const std::span<const CapitalMark> marks) noexcept {
            using Outcome = Result<CapitalSnapshot, CapitalPolicyDiagnostic>;
            for (const auto &mark : marks) {
                if (mark.available_at > as_of) {
                    return Outcome::failure(CapitalPolicyDiagnostic{
                            .error = CapitalPolicyError::FutureMark,
                            .as_of = as_of,
                            .instrument_id = mark.instrument_id,
                            .currency_id = std::nullopt,
                    });
                }
            }
            for (const auto &revision : terms) {
                const bool active = revision.known_at <= as_of && revision.effective_at <= as_of &&
                                    (!revision.effective_until || as_of < *revision.effective_until);
                if (!active) {
                    return Outcome::failure(CapitalPolicyDiagnostic{
                            .error = CapitalPolicyError::InvalidTermsTime,
                            .as_of = as_of,
                            .instrument_id = revision.terms.instrument_id,
                            .currency_id = std::nullopt,
                    });
                }
            }
            return Outcome::success(CapitalSnapshot{as_of, settled_cash, positions, reservations,
                                                    terms, marks});
        }

        [[nodiscard]] MarketTimestamp as_of() const noexcept { return as_of_; }
        [[nodiscard]] std::span<const Money> settled_cash() const noexcept { return settled_cash_; }
        [[nodiscard]] std::span<const Position> positions() const noexcept { return positions_; }
        [[nodiscard]] std::span<const CapitalReservation> reservations() const noexcept {
            return reservations_;
        }
        [[nodiscard]] std::span<const InstrumentTermsRevision> terms() const noexcept {
            return terms_;
        }
        [[nodiscard]] std::span<const CapitalMark> marks() const noexcept { return marks_; }

    private:
        CapitalSnapshot(const MarketTimestamp as_of, const std::span<const Money> settled_cash,
                        const std::span<const Position> positions,
                        const std::span<const CapitalReservation> reservations,
                        const std::span<const InstrumentTermsRevision> terms,
                        const std::span<const CapitalMark> marks) noexcept
            : as_of_{as_of}, settled_cash_{settled_cash}, positions_{positions},
              reservations_{reservations}, terms_{terms}, marks_{marks} {}

        MarketTimestamp as_of_;
        std::span<const Money> settled_cash_;
        std::span<const Position> positions_;
        std::span<const CapitalReservation> reservations_;
        std::span<const InstrumentTermsRevision> terms_;
        std::span<const CapitalMark> marks_;
    };

    /// One order candidate with optional explicit per-currency reserve budgets.
    struct CapitalRequest {
        RiskCandidate candidate;                  ///< Risk-checked request and stable producer identity.
        std::span<const Money> reserve_estimates; ///< Explicit reserve budgets; empty selects mark sizing.
    };

    /// Caller-provided reserve proposal attached to one order identity.
    /// The amounts span is borrowed and must remain valid through the admission call.
    struct OrderCapitalReservationProposal {
        OrderSubmissionId submission_id; ///< Submission identity receiving this proposal.
        std::span<const Money> amounts;  ///< Nonnegative per-currency amounts held on admission.
        CapitalReservationRemainderPolicy remainder_policy{
                CapitalReservationRemainderPolicy::ProportionalToOpenQuantity};
    };

    /// Buying-power view and reserve proposal for one candidate; this is not a commitment.
    struct CapitalPolicyProposal {
        RiskCandidateSource source;          ///< Candidate identity retained for audit.
        std::vector<Money> buying_power;     ///< Settled cash less reserves, sorted by currency ID.
        std::vector<Money> required_reserve; ///< Proposed reserve, sorted by currency ID.
    };

    using CapitalPolicyResult = Result<CapitalPolicyProposal, CapitalPolicyDiagnostic>;

    /// Read-only account state available while validating an actual candidate fill.
    struct CapitalExecutionSnapshot {
        MarketTimestamp as_of;                       ///< Current fill decision time.
        std::span<const Money> settled_cash;          ///< Committed cash, in currency order.
        std::span<const Position> positions;          ///< Committed net positions.
        std::span<const CapitalReservation> reserves; ///< Committed per-order cash reserves.
    };

    /// Actual proposed fill effects supplied to the execution capital policy.
    struct CapitalExecutionCandidate {
        Fill fill;                                           ///< Candidate at an available execution price.
        CashPosting trade_cash;                              ///< Exact caller-modelled cash movement.
        std::span<const FeePosting> fees;                    ///< Fee proposal for this exact fill quantity.
        const InstrumentTermsRevision *instrument_terms{};   ///< Terms active at `snapshot.as_of`, when configured.
    };

    /// What replay should do with an actual candidate that fails a capital check.
    enum class CapitalExecutionAction : std::uint8_t {
        Accept,                   ///< Commit the candidate unchanged.
        Reject,                   ///< Leave orders, ledger, fee model, and liquidity unchanged.
        ReduceAndCancelRemainder, ///< Commit the stated quantity and cancel the child's remainder.
    };

    /// Side-effect-free capital decision for one actual candidate fill.
    struct CapitalExecutionDecision {
        CapitalExecutionAction action{CapitalExecutionAction::Accept}; ///< Selected fill treatment.
        std::optional<Quantity> accepted_quantity; ///< Required only for `ReduceAndCancelRemainder`.
        std::optional<CapitalPolicyDiagnostic> diagnostic; ///< Optional explanation for reject or reduce.

        [[nodiscard]] static constexpr CapitalExecutionDecision accept() noexcept {
            return {};
        }

        [[nodiscard]] static constexpr CapitalExecutionDecision reject(
                const CapitalPolicyDiagnostic why) noexcept {
            return CapitalExecutionDecision{.action = CapitalExecutionAction::Reject,
                                            .accepted_quantity = std::nullopt,
                                            .diagnostic = why};
        }

        [[nodiscard]] static constexpr CapitalExecutionDecision reduce_to(
                const Quantity quantity,
                const std::optional<CapitalPolicyDiagnostic> why = std::nullopt) noexcept {
            return CapitalExecutionDecision{.action = CapitalExecutionAction::ReduceAndCancelRemainder,
                                            .accepted_quantity = quantity,
                                            .diagnostic = why};
        }
    };

    using CapitalExecutionResult = Result<CapitalExecutionDecision, CapitalPolicyDiagnostic>;

    /// Accepts candidate executions when no execution-capital policy is configured.
    struct UnrestrictedExecutionCapitalPolicy {
        [[nodiscard]] static constexpr CapitalExecutionResult evaluate_execution(
                const CapitalExecutionSnapshot &snapshot,
                const CapitalExecutionCandidate &candidate) noexcept {
            static_cast<void>(snapshot);
            static_cast<void>(candidate);
            return CapitalExecutionResult::success(CapitalExecutionDecision::accept());
        }
    };

    /// Creates the standard typed result when no policy covers an instrument.
    [[nodiscard]] constexpr CapitalPolicyDiagnostic missing_capital_policy(
            const InstrumentId instrument_id, const MarketTimestamp as_of) noexcept {
        return CapitalPolicyDiagnostic{
                .error = CapitalPolicyError::MissingPolicy,
                .as_of = as_of,
                .instrument_id = instrument_id,
                .currency_id = std::nullopt,
        };
    }

    /**
     * @brief Cash-only proposal policy for fully paid listed stock requests.
     *
     * Explicit per-currency reserve budgets take precedence. Otherwise, buy
     * orders with a finite limit use that limit, while market-like buys use
     * the latest eligible mark plus the configured adverse-price buffer.
     * Estimates do not change ledger state or assume margin for other assets.
     */
    class CashOnlyCapitalPolicy {
    public:
        explicit constexpr CashOnlyCapitalPolicy(
                const CashOnlyCapitalPolicyConfig &config = {}) noexcept
            : config_{config}, config_valid_{valid_config(config.instrument_overrides)} {}

        /**
         * @brief Proposes buying power and a reserve without changing account state.
         * @param snapshot Point-in-time cash, reservations, terms, and eligible marks.
         * @param request Validated candidate and optional explicit per-currency reserve budgets.
         * @return A proposal or a diagnostic; no ledger or fee-model state is changed.
         */
        [[nodiscard]] CapitalPolicyResult evaluate(const CapitalSnapshot &snapshot,
                                                   const CapitalRequest &request) const {
            using Outcome = CapitalPolicyResult;
            const auto &candidate = request.candidate;
            const auto instrument_id = candidate.request.instrument_id();
            const auto fail = [&](const CapitalPolicyError error,
                                  const std::optional<CurrencyId> currency = std::nullopt) {
                return Outcome::failure(CapitalPolicyDiagnostic{
                        .error = error,
                        .as_of = snapshot.as_of(),
                        .instrument_id = instrument_id,
                        .currency_id = currency,
                });
            };
            if (!detail::valid_risk_candidate(candidate)) {
                return fail(CapitalPolicyError::InvalidCandidate);
            }
            const auto term = std::ranges::find_if(snapshot.terms(), [instrument_id](const auto &revision) {
                return revision.terms.instrument_id == instrument_id;
            });
            if (term == snapshot.terms().end()) {
                return fail(CapitalPolicyError::MissingInstrumentTerms);
            }
            if (std::ranges::count_if(snapshot.terms(), [instrument_id](const auto &revision) {
                    return revision.terms.instrument_id == instrument_id;
                }) > 1) {
                return fail(CapitalPolicyError::InvalidInstrumentTerms);
            }
            if (term->terms.asset_class != AssetClass::Stock) {
                return fail(CapitalPolicyError::UnsupportedInstrument);
            }
            const auto *stock = std::get_if<StockInstrumentTerms>(&term->family_terms);
            if (stock == nullptr ||
                stock->shares.pricing_currency_id() != term->terms.pricing_currency_id) {
                return fail(CapitalPolicyError::InvalidInstrumentTerms);
            }
            if (!config_valid_) {
                return fail(CapitalPolicyError::InvalidBuffer);
            }

            CapitalPolicyProposal proposal{
                    .source = candidate.source,
                    .buying_power = {},
                    .required_reserve = {},
            };
            try {
                proposal.buying_power.reserve(snapshot.settled_cash().size());
                for (const auto cash : snapshot.settled_cash()) {
                    proposal.buying_power.push_back(cash);
                }
                std::ranges::sort(proposal.buying_power, {}, &Money::currency_id);
                const auto duplicate_cash = std::ranges::adjacent_find(
                        proposal.buying_power, [](const Money left, const Money right) {
                            return left.currency_id() == right.currency_id();
                        });
                if (duplicate_cash != proposal.buying_power.end()) {
                    return fail(CapitalPolicyError::DuplicateCurrency,
                                duplicate_cash->currency_id());
                }
                for (const auto &reservation : snapshot.reservations()) {
                    if (reservation.order_id == OrderId{}) {
                        return fail(CapitalPolicyError::InvalidReservation,
                                    reservation.amount.currency_id());
                    }
                    if (reservation.amount.scaled_units() < 0) {
                        return fail(CapitalPolicyError::NegativeReserve,
                                    reservation.amount.currency_id());
                    }
                    const auto cash = std::ranges::lower_bound(
                            proposal.buying_power, reservation.amount.currency_id(), {},
                            &Money::currency_id);
                    if (cash == proposal.buying_power.end() ||
                        cash->currency_id() != reservation.amount.currency_id()) {
                        return fail(CapitalPolicyError::MissingCashBalance,
                                    reservation.amount.currency_id());
                    }
                    if (cash->decimal_places() != reservation.amount.decimal_places()) {
                        return fail(CapitalPolicyError::ScaleMismatch,
                                    reservation.amount.currency_id());
                    }
                    const auto available = cash->checked_subtract(reservation.amount);
                    if (!available) {
                        return fail(CapitalPolicyError::AmountOutOfRange,
                                    reservation.amount.currency_id());
                    }
                    *cash = *available;
                }
                if (!request.reserve_estimates.empty()) {
                    for (const auto reserve : request.reserve_estimates) {
                        if (reserve.scaled_units() < 0) {
                            return fail(CapitalPolicyError::NegativeReserve, reserve.currency_id());
                        }
                        proposal.required_reserve.push_back(reserve);
                    }
                } else if (candidate.request.side() == OrderSide::Buy) {
                    const auto reserve = estimate_buy_reserve(snapshot, candidate.request, term->terms,
                                                              stock->shares, proposal.buying_power);
                    if (!reserve) {
                        return Outcome::failure(reserve.error());
                    }
                    proposal.required_reserve.push_back(reserve.value());
                }
                std::ranges::sort(proposal.required_reserve, {}, &Money::currency_id);
                const auto duplicate_reserve = std::ranges::adjacent_find(
                        proposal.required_reserve, [](const Money left, const Money right) {
                            return left.currency_id() == right.currency_id();
                        });
                if (duplicate_reserve != proposal.required_reserve.end()) {
                    return fail(CapitalPolicyError::DuplicateCurrency,
                                duplicate_reserve->currency_id());
                }
                for (const auto reserve : proposal.required_reserve) {
                    const auto cash = std::ranges::lower_bound(
                            proposal.buying_power, reserve.currency_id(), {}, &Money::currency_id);
                    if (cash == proposal.buying_power.end() ||
                        cash->currency_id() != reserve.currency_id()) {
                        return fail(CapitalPolicyError::MissingCashBalance, reserve.currency_id());
                    }
                    if (cash->decimal_places() != reserve.decimal_places()) {
                        return fail(CapitalPolicyError::ScaleMismatch, reserve.currency_id());
                    }
                }
            } catch (const std::bad_alloc &) {
                return fail(CapitalPolicyError::AllocationFailure);
            } catch (const std::length_error &) {
                return fail(CapitalPolicyError::AllocationFailure);
            }
            return Outcome::success(std::move(proposal));
        }

        /**
         * @brief Rejects an execution that would consume another order's cash reserve.
         * @param snapshot Committed balances and reservations at the execution time.
         * @param candidate Exact trade cash and fee effects for the proposed fill.
         * @return Accept when every currency retains other orders' reserves; otherwise
         *         a typed rejection or input diagnostic. No state is changed.
         * @note Positive fees reduce available cash. Rebates do not increase buying
         *       power before their posting is committed.
         */
        [[nodiscard]] static CapitalExecutionResult evaluate_execution(
                const CapitalExecutionSnapshot &snapshot,
                const CapitalExecutionCandidate &candidate) noexcept {
            using Outcome = CapitalExecutionResult;
            const auto fail = [&](const CapitalPolicyError error,
                                  const std::optional<CurrencyId> currency = std::nullopt) {
                return Outcome::failure(CapitalPolicyDiagnostic{
                        .error = error,
                        .as_of = snapshot.as_of,
                        .instrument_id = candidate.fill.instrument_id(),
                        .currency_id = currency,
                });
            };
            const auto *execution_source =
                    std::get_if<ExecutionId>(&candidate.trade_cash.source);
            if (candidate.fill.quantity().scaled_units() == 0 ||
                candidate.trade_cash.posting_time != snapshot.as_of || execution_source == nullptr ||
                *execution_source != candidate.fill.execution_id()) {
                return fail(CapitalPolicyError::InvalidCandidate,
                            candidate.trade_cash.amount.currency_id());
            }
            auto current_cash = snapshot.settled_cash.begin();
            for (std::size_t index = 0; index < snapshot.settled_cash.size();
                 ++index, ++current_cash) {
                const auto cash = *current_cash;
                for (const auto other : snapshot.settled_cash.subspan(index + 1)) {
                    if (other.currency_id() == cash.currency_id()) {
                        return fail(CapitalPolicyError::DuplicateCurrency,
                                    cash.currency_id());
                    }
                }
            }
            for (const auto cash : snapshot.settled_cash) {
                if (cash.scaled_units() < 0) {
                    return fail(CapitalPolicyError::AmountOutOfRange, cash.currency_id());
                }
                auto projected = cash;
                if (candidate.trade_cash.amount.currency_id() == cash.currency_id()) {
                    if (candidate.trade_cash.amount.decimal_places() != cash.decimal_places()) {
                        return fail(CapitalPolicyError::ScaleMismatch, cash.currency_id());
                    }
                    const auto after_trade = projected.checked_add(candidate.trade_cash.amount);
                    if (!after_trade) {
                        return fail(CapitalPolicyError::AmountOutOfRange, cash.currency_id());
                    }
                    projected = *after_trade;
                }
                for (const auto &fee : candidate.fees) {
                    if (fee.amount.currency_id() != cash.currency_id() ||
                        fee.amount.scaled_units() <= 0) {
                        continue;
                    }
                    if (fee.amount.decimal_places() != cash.decimal_places()) {
                        return fail(CapitalPolicyError::ScaleMismatch, cash.currency_id());
                    }
                    const auto after_fee = projected.checked_subtract(fee.amount);
                    if (!after_fee) {
                        return fail(CapitalPolicyError::AmountOutOfRange, cash.currency_id());
                    }
                    projected = *after_fee;
                }

                auto other_reserves = Money::from_scaled_units(
                        cash.currency_id(), 0, cash.decimal_places());
                if (!other_reserves) {
                    return fail(CapitalPolicyError::AmountOutOfRange, cash.currency_id());
                }
                auto reserved = *other_reserves;
                for (const auto &reserve : snapshot.reserves) {
                    if (reserve.amount.currency_id() != cash.currency_id() ||
                        reserve.order_id == candidate.fill.order_id()) {
                        continue;
                    }
                    if (reserve.amount.decimal_places() != cash.decimal_places() ||
                        reserve.amount.scaled_units() < 0) {
                        return fail(reserve.amount.scaled_units() < 0
                                            ? CapitalPolicyError::NegativeReserve
                                            : CapitalPolicyError::ScaleMismatch,
                                    cash.currency_id());
                    }
                    const auto total = reserved.checked_add(reserve.amount);
                    if (!total) {
                        return fail(CapitalPolicyError::AmountOutOfRange, cash.currency_id());
                    }
                    reserved = *total;
                }
                if (projected.scaled_units() < reserved.scaled_units()) {
                    return Outcome::success(CapitalExecutionDecision::reject(
                            CapitalPolicyDiagnostic{
                                    .error = CapitalPolicyError::InsufficientExecutionCapital,
                                    .as_of = snapshot.as_of,
                                    .instrument_id = candidate.fill.instrument_id(),
                                    .currency_id = cash.currency_id(),
                            }));
                }
            }
            for (const auto &reserve : snapshot.reserves) {
                if (std::ranges::none_of(snapshot.settled_cash, [&](const Money cash) {
                        return cash.currency_id() == reserve.amount.currency_id();
                    })) {
                    return fail(CapitalPolicyError::MissingCashBalance,
                                reserve.amount.currency_id());
                }
            }
            for (const auto &fee : candidate.fees) {
                if (fee.amount.scaled_units() > 0 &&
                    std::ranges::none_of(snapshot.settled_cash, [&](const Money cash) {
                        return cash.currency_id() == fee.amount.currency_id();
                    })) {
                    return fail(CapitalPolicyError::MissingCashBalance,
                                fee.amount.currency_id());
                }
            }
            if (std::ranges::none_of(snapshot.settled_cash, [&](const Money cash) {
                    return cash.currency_id() == candidate.trade_cash.amount.currency_id();
                })) {
                return fail(CapitalPolicyError::MissingCashBalance,
                            candidate.trade_cash.amount.currency_id());
            }
            return Outcome::success(CapitalExecutionDecision::accept());
        }

    private:
        [[nodiscard]] static constexpr bool valid_config(
                const std::span<const CashPriceBufferOverride> overrides) noexcept {
            for (auto current = overrides.begin(); current != overrides.end(); ++current) {
                if (current->instrument_id == InstrumentId{}) {
                    return false;
                }
                auto other = current;
                for (++other; other != overrides.end(); ++other) {
                    if (current->instrument_id == other->instrument_id) {
                        return false;
                    }
                }
            }
            return true;
        }

        struct WideUnsigned {
            std::uint64_t high{};
            std::uint64_t low{};
        };

        struct ProductFactors {
            std::uint64_t multiplicand;
            std::uint64_t multiplier;
        };

        [[nodiscard]] static constexpr WideUnsigned multiply(const ProductFactors factors) noexcept {
            const auto left = factors.multiplicand;
            const auto right = factors.multiplier;
            constexpr std::uint64_t low_mask = 0xffff'ffffU;
            const auto left_low = left & low_mask;
            const auto left_high = left >> 32U;
            const auto right_low = right & low_mask;
            const auto right_high = right >> 32U;
            const auto low_product = left_low * right_low;
            const auto cross_left = left_low * right_high;
            const auto cross_right = left_high * right_low;
            const auto middle = (low_product >> 32U) + (cross_left & low_mask) +
                                (cross_right & low_mask);
            return WideUnsigned{
                    .high = (left_high * right_high) + (cross_left >> 32U) +
                            (cross_right >> 32U) + (middle >> 32U),
                    .low = (middle << 32U) | (low_product & low_mask),
            };
        }

        [[nodiscard]] static constexpr std::pair<WideUnsigned, std::uint64_t> divide(
                const WideUnsigned value, const std::uint64_t divisor) noexcept {
            std::array<std::uint32_t, 4> limbs{
                    static_cast<std::uint32_t>(value.high >> 32U),
                    static_cast<std::uint32_t>(value.high),
                    static_cast<std::uint32_t>(value.low >> 32U),
                    static_cast<std::uint32_t>(value.low),
            };
            std::uint64_t remainder = 0;
            for (auto &limb : limbs) {
                const auto current = (remainder << 32U) | limb;
                limb = static_cast<std::uint32_t>(current / divisor);
                remainder = current % divisor;
            }
            return {WideUnsigned{
                            .high = (static_cast<std::uint64_t>(limbs.at(0)) << 32U) | limbs.at(1),
                            .low = (static_cast<std::uint64_t>(limbs.at(2)) << 32U) | limbs.at(3),
                    },
                    remainder};
        }

        [[nodiscard]] static std::optional<std::int64_t> cash_units(
                const Price price, const Quantity quantity, const int price_places,
                const int quantity_places, const int cash_places) noexcept {
            if (price.scaled_units() <= 0 || quantity.scaled_units() == 0) {
                return std::nullopt;
            }
            auto product = multiply(ProductFactors{
                    .multiplicand = static_cast<std::uint64_t>(price.scaled_units()),
                    .multiplier = quantity.scaled_units(),
            });
            const auto exponent = cash_places - price_places - quantity_places;
            if (exponent > 0) {
                for (int place = 0; place < exponent; ++place) {
                    if (product.high != 0 ||
                        product.low > static_cast<std::uint64_t>(
                                              std::numeric_limits<std::int64_t>::max()) /
                                              10U) {
                        return std::nullopt;
                    }
                    product.low *= 10U;
                }
            } else {
                bool discarded = false;
                for (int place = 0; place < -exponent; ++place) {
                    const auto [quotient, remainder] = divide(product, 10U);
                    product = quotient;
                    discarded = discarded || remainder != 0;
                }
                if (discarded) {
                    if (product.high != 0 ||
                        product.low >= static_cast<std::uint64_t>(
                                               std::numeric_limits<std::int64_t>::max())) {
                        return std::nullopt;
                    }
                    ++product.low;
                }
            }
            if (product.high != 0 ||
                product.low > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                return std::nullopt;
            }
            return static_cast<std::int64_t>(product.low);
        }

        [[nodiscard]] static std::optional<std::int64_t> positive_product(
                const ProductFactors factors) noexcept {
            const auto product = multiply(factors);
            if (product.high != 0 ||
                product.low > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                return std::nullopt;
            }
            return static_cast<std::int64_t>(product.low);
        }

        [[nodiscard]] Result<Money, CapitalPolicyDiagnostic> estimate_buy_reserve(
                const CapitalSnapshot &snapshot, const OrderRequest &request,
                const CommonInstrumentTerms &terms, const StockTerms &stock,
                const std::vector<Money> &buying_power) const {
            using Outcome = Result<Money, CapitalPolicyDiagnostic>;
            const auto fail = [&](const CapitalPolicyError error) {
                return Outcome::failure(CapitalPolicyDiagnostic{
                        .error = error,
                        .as_of = snapshot.as_of(),
                        .instrument_id = request.instrument_id(),
                        .currency_id = terms.pricing_currency_id,
                });
            };
            if (terms.quantity_decimal_places != stock.share_decimal_places()) {
                return fail(CapitalPolicyError::InvalidInstrumentTerms);
            }
            const auto cash = std::ranges::lower_bound(
                    buying_power, terms.pricing_currency_id, {}, &Money::currency_id);
            if (cash == buying_power.end() || cash->currency_id() != terms.pricing_currency_id) {
                return fail(CapitalPolicyError::MissingCashBalance);
            }

            auto base_price = request.limit_price();
            const bool use_buffer = !base_price.has_value();
            if (!base_price) {
                const CapitalMark *selected = nullptr;
                for (const auto &mark : snapshot.marks()) {
                    if (mark.instrument_id == request.instrument_id() &&
                        (selected == nullptr || mark.available_at > selected->available_at)) {
                        selected = &mark;
                    } else if (selected != nullptr && mark.instrument_id == request.instrument_id() &&
                               mark.available_at == selected->available_at && mark.price != selected->price) {
                        return fail(CapitalPolicyError::InvalidMark);
                    }
                }
                if (selected == nullptr) {
                    return fail(CapitalPolicyError::MissingReserveEstimate);
                }
                base_price = selected->price;
            }
            if (base_price->scaled_units() <= 0) {
                return fail(CapitalPolicyError::InvalidMark);
            }
            if (!use_buffer && !terms.allows_price(*base_price, snapshot.as_of())) {
                return fail(CapitalPolicyError::InvalidProposal);
            }

            auto price_units = base_price->scaled_units();
            if (use_buffer) {
                auto buffer = config_.account_buffer;
                const auto override = std::ranges::find(
                        config_.instrument_overrides, request.instrument_id(),
                        &CashPriceBufferOverride::instrument_id);
                if (override != config_.instrument_overrides.end()) {
                    buffer = override->buffer;
                }
                const auto percentage = divide(
                        multiply(ProductFactors{
                                .multiplicand = static_cast<std::uint64_t>(price_units),
                                .multiplier = buffer.basis_points,
                        }),
                        10'000U);
                auto percentage_units = percentage.first.low;
                if (percentage.second != 0) {
                    ++percentage_units;
                }
                if (percentage.first.high != 0 ||
                    std::cmp_greater(percentage_units,
                                     std::numeric_limits<std::int64_t>::max() - price_units)) {
                    return fail(CapitalPolicyError::AmountOutOfRange);
                }
                price_units += static_cast<std::int64_t>(percentage_units);
                if (buffer.ticks != 0) {
                    const auto *rules = terms.rules_at(snapshot.as_of());
                    if (rules == nullptr || !rules->tick_size) {
                        return fail(CapitalPolicyError::MissingTickSize);
                    }
                    const auto tick_units = rules->tick_size->increment().scaled_units();
                    const auto ticks = positive_product(ProductFactors{
                            .multiplicand = static_cast<std::uint64_t>(tick_units),
                            .multiplier = buffer.ticks,
                    });
                    if (!ticks || *ticks > std::numeric_limits<std::int64_t>::max() - price_units) {
                        return fail(CapitalPolicyError::AmountOutOfRange);
                    }
                    price_units += *ticks;
                }
                if (const auto *rules = terms.rules_at(snapshot.as_of());
                    rules != nullptr && rules->tick_size) {
                    const auto tick_units = rules->tick_size->increment().scaled_units();
                    const auto remainder = price_units % tick_units;
                    if (remainder != 0) {
                        const auto adjustment = tick_units - remainder;
                        if (adjustment > std::numeric_limits<std::int64_t>::max() - price_units) {
                            return fail(CapitalPolicyError::AmountOutOfRange);
                        }
                        price_units += adjustment;
                    }
                }
            }

            const auto buffered_price = Price::from_scaled_units(price_units);
            if (!buffered_price) {
                return fail(CapitalPolicyError::AmountOutOfRange);
            }
            const auto amount = cash_units(*buffered_price, request.quantity(),
                                           terms.price_scale.decimal_places(),
                                           stock.share_decimal_places(), cash->decimal_places());
            if (!amount) {
                return fail(CapitalPolicyError::AmountOutOfRange);
            }
            const auto money = Money::from_scaled_units(
                    terms.pricing_currency_id, *amount, cash->decimal_places());
            return money ? Outcome::success(std::move(money).value())
                         : fail(CapitalPolicyError::AmountOutOfRange);
        }

        CashOnlyCapitalPolicyConfig config_;
        bool config_valid_;
    };

} // namespace orvyquant

#endif
