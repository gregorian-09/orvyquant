#ifndef ORVYQUANT_DOMAIN_ACCOUNTING_CAPITAL_POLICY_HPP
#define ORVYQUANT_DOMAIN_ACCOUNTING_CAPITAL_POLICY_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"
#include "orvyquant/domain/headers/orders/hard_risk.hpp"
#include "orvyquant/domain/headers/orders/order_id.hpp"
#include "orvyquant/domain/headers/orders/order_submission_id.hpp"

#include <algorithm>
#include <cstdint>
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
        MissingCashBalance,     ///< A reservation currency has no opened cash balance.
        InvalidReservation,     ///< A reservation has no accepted order identity.
        ScaleMismatch,          ///< Monetary amounts use different decimal scales.
        NegativeReserve,        ///< A reserve proposal cannot reserve a negative amount.
        DuplicateCurrency,      ///< A per-currency input or proposal contains duplicate entries.
        AmountOutOfRange,       ///< Checked aggregation or subtraction exceeded the Money range.
        InvalidProposal,        ///< Policy output does not match its candidate or input units.
        AllocationFailure,      ///< Proposal storage could not be allocated.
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

    /// One order candidate with caller- or estimator-provided currency reserves.
    struct CapitalRequest {
        RiskCandidate candidate;                  ///< Risk-checked request and stable producer identity.
        std::span<const Money> reserve_estimates; ///< Estimated cash requirements by currency.
    };

    /// Caller-provided reserve proposal attached to one order identity.
    /// The amounts span is borrowed and must remain valid through the admission call.
    struct OrderCapitalReservationProposal {
        OrderSubmissionId submission_id; ///< Submission identity receiving this proposal.
        std::span<const Money> amounts;   ///< Nonnegative per-currency amounts held on admission.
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
     * The reserve estimate is supplied by the caller; eligible-mark sizing,
     * buffers, fee estimates, and affordability enforcement belong to later
     * capital-policy stages. This policy reports settled buying power without
     * changing ledger state or assuming margin for other instrument families.
     */
    class CashOnlyCapitalPolicy {
    public:
        [[nodiscard]] static CapitalPolicyResult evaluate(const CapitalSnapshot &snapshot,
                                                          const CapitalRequest &request) {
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
            if (request.reserve_estimates.empty()) {
                return fail(CapitalPolicyError::MissingReserveEstimate);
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
                for (const auto reserve : request.reserve_estimates) {
                    if (reserve.scaled_units() < 0) {
                        return fail(CapitalPolicyError::NegativeReserve, reserve.currency_id());
                    }
                    proposal.required_reserve.push_back(reserve);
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
    };

} // namespace orvyquant

#endif
