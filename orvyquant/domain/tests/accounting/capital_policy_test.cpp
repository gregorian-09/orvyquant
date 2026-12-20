#include "orvyquant/concepts/headers/concepts.hpp"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    constexpr CurrencyId usd{1};
    constexpr CurrencyId eur{2};
    constexpr InstrumentId stock_id{10};
    constexpr MarketTimestamp decision_time{10s};

    static_assert(CapitalPolicy<CashOnlyCapitalPolicy>);
    static_assert(!CapitalPolicy<int>);

    template <typename Value>
    Value require_value(const std::optional<Value> value) {
        if (!value) {
            std::abort();
        }
        return *value;
    }

    Money money(const CurrencyId currency, const std::int64_t units) {
        return require_value(Money::from_scaled_units(currency, units, 2));
    }

    InstrumentTermsRevision stock_terms(const InstrumentId id, const CurrencyId currency) {
        return InstrumentTermsRevision{
                .terms = CommonInstrumentTerms{
                        .instrument_id = id,
                        .asset_class = AssetClass::Stock,
                        .pricing_currency_id = currency,
                        .price_scale = require_value(PriceScale::from_decimal_places(2)),
                        .quantity_unit_id = QuantityUnitId{1},
                        .quantity_decimal_places = 0,
                        .calendars = {},
                        .trading_rules = {},
                },
                .family_terms = StockInstrumentTerms{
                        .shares = require_value(StockTerms::from_share_decimal_places(currency, 0)),
                        .listing_id = ListingId{1},
                        .venue_id = VenueId{1},
                },
                .version = 1,
                .known_at = decision_time,
                .effective_at = decision_time,
                .effective_until = std::nullopt,
        };
    }

    /** @brief Preserves separate currencies and subtracts shared reservations without mutation. */
    bool cash_only_proposes_currency_specific_buying_power_and_reserve() {
        const std::array cash{money(usd, 100'000), money(eur, 50'000)};
        const std::array positions{Position{stock_id}};
        const std::array reservations{
                CapitalReservation{.order_id = OrderId{1}, .amount = money(usd, 20'000)},
                CapitalReservation{.order_id = OrderId{2}, .amount = money(eur, 5'000)},
        };
        const std::array terms{stock_terms(stock_id, usd)};
        const std::array marks{CapitalMark{
                .instrument_id = stock_id,
                .price = require_value(Price::from_scaled_units(10'000)),
                .available_at = decision_time,
        }};
        const auto snapshot = CapitalSnapshot::make(decision_time, cash, positions,
                                                    reservations, terms, marks);
        const auto quantity = require_value(Quantity::from_scaled_units(10));
        const auto request = require_value(OrderRequest::market(stock_id, OrderSide::Buy, quantity));
        const RiskCandidate candidate{
                .source = OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{1}},
                .request = request,
        };
        const std::array estimate{money(usd, 30'000), money(eur, 1'000)};
        const CapitalRequest capital_request{.candidate = candidate,
                                             .reserve_estimates = estimate};
        if (!snapshot) {
            return false;
        }
        const auto proposal = CashOnlyCapitalPolicy::evaluate(snapshot.value(), capital_request);
        return proposal && proposal.value().buying_power == std::vector<Money>{money(usd, 80'000), money(eur, 45'000)} &&
               proposal.value().required_reserve.size() == estimate.size() &&
               proposal.value().required_reserve.at(0) == estimate.at(0) &&
               proposal.value().required_reserve.at(1) == estimate.at(1) &&
               cash.at(0) == money(usd, 100'000) && cash.at(1) == money(eur, 50'000) &&
               reservations.at(0).amount == money(usd, 20'000) &&
               positions.at(0).side() == PositionSide::Flat;
    }

    /** @brief Rejects future marks and future-known or inactive terms before policy access. */
    bool capital_snapshot_rejects_future_information() {
        const std::array cash{money(usd, 10'000)};
        const std::array positions{Position{stock_id}};
        const std::array<CapitalReservation, 0> reservations{};
        const std::array terms{stock_terms(stock_id, usd)};
        const std::array future_mark{CapitalMark{
                .instrument_id = stock_id,
                .price = require_value(Price::from_scaled_units(10'000)),
                .available_at = decision_time + 1s,
        }};
        const auto rejected_mark = CapitalSnapshot::make(
                decision_time, cash, positions, reservations, terms, future_mark);
        auto future_terms = stock_terms(stock_id, usd);
        future_terms.known_at = decision_time + 1s;
        const std::array future_terms_range{future_terms};
        const auto rejected_terms = CapitalSnapshot::make(
                decision_time, cash, positions, reservations, future_terms_range,
                std::span<const CapitalMark>{});
        if (rejected_mark || rejected_terms) {
            return false;
        }
        return rejected_mark.error().error == CapitalPolicyError::FutureMark &&
               rejected_terms.error().error == CapitalPolicyError::InvalidTermsTime;
    }

    /** @brief Reports missing cash policy, missing terms, and absent reserve estimates. */
    bool capital_policy_reports_missing_configuration_inputs() {
        const auto missing = missing_capital_policy(stock_id, decision_time);
        const std::array cash{money(usd, 10'000)};
        const std::array positions{Position{stock_id}};
        const std::array<CapitalReservation, 0> reservations{};
        const auto without_terms = CapitalSnapshot::make(
                decision_time, cash, positions, reservations,
                std::span<const InstrumentTermsRevision>{}, std::span<const CapitalMark>{});
        const RiskCandidate candidate{
                .source = OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{1}},
                .request = require_value(OrderRequest::market(
                        stock_id, OrderSide::Buy, require_value(Quantity::from_scaled_units(1)))),
        };
        const CapitalRequest no_estimate{.candidate = candidate,
                                         .reserve_estimates = std::span<const Money>{}};
        const std::array stock_terms_range{stock_terms(stock_id, usd)};
        const auto stock = CapitalSnapshot::make(
                decision_time, cash, positions, reservations, stock_terms_range,
                std::span<const CapitalMark>{});
        const auto missing_estimate = stock
                                              ? CashOnlyCapitalPolicy::evaluate(stock.value(), no_estimate)
                                              : CapitalPolicyResult::failure(missing);
        const auto missing_terms = without_terms
                                           ? CashOnlyCapitalPolicy::evaluate(without_terms.value(), no_estimate)
                                           : CapitalPolicyResult::failure(missing);
        return missing.error == CapitalPolicyError::MissingPolicy && missing.instrument_id == stock_id &&
               missing_estimate.error().error == CapitalPolicyError::MissingReserveEstimate &&
               missing_terms.error().error == CapitalPolicyError::MissingInstrumentTerms;
    }

    /** @brief Rejects invalid reserve arithmetic and ambiguous terms without changing inputs. */
    bool cash_only_rejects_invalid_reservation_inputs() {
        const std::array positions{Position{stock_id}};
        const RiskCandidate candidate{
                .source = OrderSubmissionId{.sequence = 1, .submitter = OrderSubmitterId{1}},
                .request = require_value(OrderRequest::market(
                        stock_id, OrderSide::Buy, require_value(Quantity::from_scaled_units(1)))),
        };
        const std::array estimate{money(usd, 0)};
        const std::array terms{stock_terms(stock_id, usd)};
        const auto evaluate = [&](const std::span<const Money> cash,
                                  const std::span<const CapitalReservation> reservations,
                                  const std::span<const InstrumentTermsRevision> supplied_terms) {
            const auto snapshot = CapitalSnapshot::make(
                    decision_time, cash, positions, reservations, supplied_terms,
                    std::span<const CapitalMark>{});
            if (!snapshot) {
                return snapshot.error().error;
            }
            const auto result = CashOnlyCapitalPolicy::evaluate(
                    snapshot.value(), CapitalRequest{.candidate = candidate,
                                                     .reserve_estimates = estimate});
            return result ? CapitalPolicyError::InvalidProposal : result.error().error;
        };

        const std::array short_cash{money(usd, -1)};
        const std::array no_reservations{CapitalReservation{.order_id = OrderId{1},
                                                            .amount = money(usd, 0)}};
        const auto short_snapshot = CapitalSnapshot::make(
                decision_time, short_cash, positions, no_reservations, terms,
                std::span<const CapitalMark>{});
        const auto short_result = short_snapshot
                                          ? CashOnlyCapitalPolicy::evaluate(
                                                    short_snapshot.value(),
                                                    CapitalRequest{.candidate = candidate,
                                                                   .reserve_estimates = estimate})
                                          : CapitalPolicyResult::failure(missing_capital_policy(
                                                    stock_id, decision_time));
        const bool preserves_shortfall = short_result &&
                                         short_result.value().buying_power.at(0) ==
                                                 money(usd, -1);

        constexpr auto minimum_units = std::numeric_limits<std::int64_t>::min();
        const std::array minimum_cash{money(usd, minimum_units)};
        const std::array overflowing_reservation{CapitalReservation{
                .order_id = OrderId{1}, .amount = money(usd, 1)}};
        const auto overflow = evaluate(minimum_cash, overflowing_reservation, terms);
        const std::array positive_cash{money(usd, 10)};
        const std::array negative_reservation{CapitalReservation{
                .order_id = OrderId{1}, .amount = money(usd, -1)}};
        const auto negative_reserve = evaluate(positive_cash, negative_reservation, terms);

        const std::array invalid_reservation{CapitalReservation{
                .order_id = OrderId{}, .amount = money(usd, 1)}};
        const auto invalid_order = evaluate(positive_cash, invalid_reservation, terms);

        const std::array wrong_scale{CapitalReservation{
                .order_id = OrderId{1},
                .amount = require_value(Money::from_scaled_units(usd, 1, 1))}};
        const auto scale_mismatch = evaluate(positive_cash, wrong_scale, terms);

        const std::array duplicate_cash{money(usd, 10), money(usd, 20)};
        const std::array no_reserve{CapitalReservation{.order_id = OrderId{1},
                                                       .amount = money(usd, 0)}};
        const auto duplicate_currency = evaluate(duplicate_cash, no_reserve, terms);

        const std::array duplicate_terms{terms.at(0), terms.at(0)};
        const auto ambiguous_terms = evaluate(positive_cash, no_reserve, duplicate_terms);

        auto mismatched_terms = stock_terms(stock_id, usd);
        mismatched_terms.family_terms = StockInstrumentTerms{
                .shares = require_value(StockTerms::from_share_decimal_places(eur, 0)),
                .listing_id = ListingId{1},
                .venue_id = VenueId{1},
        };
        const std::array invalid_terms{mismatched_terms};
        const auto malformed_terms = evaluate(positive_cash, no_reserve, invalid_terms);

        const std::array foreign_reservation{CapitalReservation{
                .order_id = OrderId{1}, .amount = money(eur, 1)}};
        const auto missing_cash = evaluate(positive_cash, foreign_reservation, terms);
        return preserves_shortfall && overflow == CapitalPolicyError::AmountOutOfRange &&
               negative_reserve == CapitalPolicyError::NegativeReserve &&
               invalid_order == CapitalPolicyError::InvalidReservation &&
               scale_mismatch == CapitalPolicyError::ScaleMismatch &&
               duplicate_currency == CapitalPolicyError::DuplicateCurrency &&
               ambiguous_terms == CapitalPolicyError::InvalidInstrumentTerms &&
               malformed_terms == CapitalPolicyError::InvalidInstrumentTerms &&
               missing_cash == CapitalPolicyError::MissingCashBalance &&
               short_cash.at(0) == money(usd, -1) &&
               overflowing_reservation.at(0).amount == money(usd, 1) &&
               negative_reservation.at(0).amount == money(usd, -1);
    }

} // namespace

int main() {
    try {
        if (!cash_only_proposes_currency_specific_buying_power_and_reserve()) {
            std::fputs("Cash-only buying-power or reserve proposal failed\n", stderr);
            return 1;
        }
        if (!capital_snapshot_rejects_future_information()) {
            std::fputs("Capital snapshot accepted unavailable market or terms data\n", stderr);
            return 1;
        }
        if (!capital_policy_reports_missing_configuration_inputs()) {
            std::fputs("Capital policy missing-configuration diagnostics failed\n", stderr);
            return 1;
        }
        if (!cash_only_rejects_invalid_reservation_inputs()) {
            std::fputs("Cash-only policy accepted invalid reserve inputs or mutated them\n", stderr);
            return 1;
        }
        return 0;
    } catch (...) {
        std::fputs("Capital policy test threw unexpectedly\n", stderr);
        return 1;
    }
}
