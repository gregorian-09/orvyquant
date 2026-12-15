#include "orvyquant/engine/headers/lifecycle_models/built_in_instrument_lifecycle_model.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace orvyquant;

constexpr CurrencyId usd{1};
constexpr CurrencyId eur{2};
constexpr InstrumentId stock{10};
constexpr InstrumentId future{20};
constexpr InstrumentId physical_future{21};
constexpr InstrumentId option{30};
constexpr InstrumentId fx{40};
constexpr CalendarId settlement_calendar{2};
constexpr auto t0 = MarketTimestamp{0s};

MarketTimestamp at(const std::int64_t seconds) {
    return MarketTimestamp{std::chrono::seconds{seconds}};
}

Money cash(const CurrencyId currency, const std::int64_t units) {
    return Money::from_scaled_units(currency, units, 2).value();
}

CommonInstrumentTerms common(const InstrumentId id, const AssetClass family,
                             const CurrencyId currency, const std::uint8_t quantity_scale) {
    return CommonInstrumentTerms{
        .instrument_id = id,
        .asset_class = family,
        .pricing_currency_id = currency,
        .price_scale = PriceScale::from_decimal_places(2).value(),
        .quantity_unit_id = QuantityUnitId{1},
        .quantity_decimal_places = quantity_scale,
        .calendars = {{CalendarId{1}, CalendarKind::Trading},
                      {settlement_calendar, CalendarKind::Settlement}},
        .trading_rules = {},
    };
}

LifecycleEventKey key(const char* id) {
    return {"orvyquant-test", "scenario-fixture", id, 1};
}

InstrumentLifecycleEvent event(const char* id, const InstrumentId instrument,
                               const MarketTimestamp effective,
                               InstrumentLifecyclePayload payload,
                               std::vector<InstrumentId> affected = {}) {
    if (affected.empty()) {
        affected.push_back(instrument);
    }
    return InstrumentLifecycleEvent{
        .envelope = LifecycleEventEnvelope{
            .key = key(id),
            .terms_instrument_id = instrument,
            .action = LifecycleRevisionAction::Original,
            .affected_instruments = std::move(affected),
            .known_at = effective,
            .effective_at = effective,
            .supersedes = std::nullopt,
        },
        .payload = std::move(payload),
    };
}

InstrumentTermsRevision revision(CommonInstrumentTerms terms, InstrumentFamilyTerms family) {
    return {std::move(terms), std::move(family), 1, t0, t0, std::nullopt};
}

bool seed_position(PortfolioLedger& ledger, const InstrumentId instrument,
                   const PositionSide direction, const std::uint64_t units) {
    const auto identity = "opening-position-" + std::to_string(static_cast<std::uint32_t>(instrument));
    auto opening = event(identity.c_str(), instrument, t0,
                         CustomLifecycleEvent{"test-fixture", "opening holding"});
    LifecyclePostingPlan plan;
    plan.positions.push_back({instrument, direction, Quantity::from_scaled_units(units).value()});
    return ledger.apply_lifecycle_event(opening, plan, t0).has_value();
}

bool has_issue(const Result<LifecyclePostingStatus, LifecycleApplyError>& result,
               const LifecyclePreparationIssue expected) {
    if (result) {
        return false;
    }
    const auto* diagnostic = std::get_if<LifecycleDiagnostic>(&result.error());
    return diagnostic && diagnostic->issue == expected;
}

/** @brief Verifies split-adjusted holdings and delayed distribution cash.
 * @details Entitlement uses its supplied share snapshot, exact retries are idempotent, and payment alone moves settled cash.
 */
bool stock_split_distribution_and_payment_are_distinct() {
    PortfolioLedger ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    const auto terms = revision(common(stock, AssetClass::Stock, usd, 0),
        StockInstrumentTerms{StockTerms::from_share_decimal_places(usd, 0).value(),
                             ListingId{1}, VenueId{1}});
    if (!ledger.open_cash_balance(cash(usd, 100'000)) ||
        !seed_position(ledger, stock, PositionSide::Long, 10)) {
        return false;
    }

    const auto split = event("split-2-for-1", stock, at(10),
        StockSplitEvent{2, 1, std::nullopt, RoundingMode::HalfEven});
    const auto split_result = apply_instrument_lifecycle(model, split, terms, at(10), ledger, orders);
    const auto split_position = ledger.position(stock);
    if (!split_result || split_position->quantity().scaled_units() != 20) {
        return false;
    }

    const auto entitlement = event("cash-distribution", stock, at(20),
        CashDistributionEntitlementEvent{{20, 0, false}, cash(usd, 50), 0,
            at(18), at(19), at(30), RoundingMode::HalfEven});
    const auto accrued = apply_instrument_lifecycle(model, entitlement, terms, at(20), ledger, orders);
    const auto receivable = ledger.receivable(entitlement.envelope.key);
    const auto cash_before_payment = ledger.cash(usd);
    const auto retry = apply_instrument_lifecycle(model, entitlement, terms, at(20), ledger, orders);
    if (!accrued || accrued.value() != LifecyclePostingStatus::Applied || !receivable ||
        receivable->amount.scaled_units() != 1'000 || !cash_before_payment ||
        cash_before_payment->scaled_units() != 100'000 || !retry ||
        retry.value() != LifecyclePostingStatus::AlreadyApplied) {
        return false;
    }

    const auto payment = event("cash-distribution-payment", stock, at(30),
        CashDistributionPaymentEvent{entitlement.envelope.key});
    const auto paid = apply_instrument_lifecycle(model, payment, terms, at(30), ledger, orders);
    const auto final_cash = ledger.cash(usd);
    return paid && final_cash && final_cash->scaled_units() == 101'000 &&
           !ledger.receivable(entitlement.envelope.key) &&
           ledger.position(stock)->quantity().scaled_units() == 20;
}

/** @brief Verifies daily and final futures cash settlement with explicit variation.
 * @details Cash settlement closes the position; physical exposure at notice cutoff fails without changing the holding or audit.
 */
bool futures_settlement_uses_supplied_variation_and_guards_delivery_cutoff() {
    PortfolioLedger ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    if (!ledger.open_cash_balance(cash(usd, 1'000'000)) ||
        !seed_position(ledger, future, PositionSide::Long, 2) ||
        !seed_position(ledger, physical_future, PositionSide::Long, 1)) {
        return false;
    }
    const auto futures_terms = [&](const InstrumentId id, const FuturesSettlementType type) {
        auto common_terms = common(id, AssetClass::Future, usd, 0);
        return revision(std::move(common_terms), FuturesInstrumentTerms{
            .contract_month = {2026, 3}, .multiplier = cash(usd, 5'000),
            .settlement_currency = usd, .settlement_calendar = settlement_calendar,
            .settlement_type = type, .settlement_model = InstrumentModelId{1},
            .first_position_at = std::nullopt, .first_notice_at = std::nullopt,
            .last_trade_at = std::nullopt, .delivery_from = std::nullopt,
            .delivery_until = std::nullopt, .official_settlement_source = {}});
    };
    const auto terms = futures_terms(future, FuturesSettlementType::Cash);
    const auto daily_one = event("daily-settlement-1", future, at(10),
        FuturesSettlementEvent{Price::from_scaled_units(501'000).value(), false, cash(usd, 100'000)});
    const auto daily_two = event("daily-settlement-2", future, at(20),
        FuturesSettlementEvent{Price::from_scaled_units(500'600).value(), false, cash(usd, -40'000)});
    const auto final = event("final-settlement", future, at(30),
        FuturesSettlementEvent{Price::from_scaled_units(502'000).value(), true, cash(usd, 140'000)});
    if (!apply_instrument_lifecycle(model, daily_one, terms, at(10), ledger, orders) ||
        ledger.position(future)->quantity().scaled_units() != 2 ||
        !apply_instrument_lifecycle(model, daily_two, terms, at(20), ledger, orders) ||
        !apply_instrument_lifecycle(model, final, terms, at(30), ledger, orders)) {
        return false;
    }
    const auto settled_cash = ledger.cash(usd);
    if (!settled_cash || settled_cash->scaled_units() != 1'200'000 ||
        ledger.position(future)->side() != PositionSide::Flat) {
        return false;
    }

    const auto physical_terms = futures_terms(physical_future, FuturesSettlementType::Physical);
    const auto cutoff = event("physical-delivery-cutoff", physical_future, at(40),
                              PhysicalDeliveryCutoffEvent{at(40)});
    const auto unresolved = apply_instrument_lifecycle(
        model, cutoff, physical_terms, at(40), ledger, orders);
    const auto residual = ledger.position(physical_future);
    return has_issue(unresolved, LifecyclePreparationIssue::UnresolvedDeliveryExposure) &&
           residual && residual->side() == PositionSide::Long &&
           residual->quantity().scaled_units() == 1 &&
           ledger.lifecycle_event(cutoff.envelope.key) == nullptr;
}

/** @brief Verifies an explicit European exercise and its full deferred deliverable.
 * @details Early exercise is rejected; expiry cancels working orders, blocks same-time resubmission, and settles shares plus strike cash.
 */
bool option_expiration_settles_the_full_deliverable_and_closes_orders() {
    PortfolioLedger ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    constexpr auto expiry = MarketTimestamp{10s};
    constexpr auto settlement = MarketTimestamp{20s};
    if (!ledger.open_cash_balance(cash(usd, 10'000'000)) ||
        !seed_position(ledger, option, PositionSide::Long, 4)) {
        return false;
    }

    auto stock_terms = revision(common(stock, AssetClass::Stock, usd, 0),
        StockInstrumentTerms{StockTerms::from_share_decimal_places(usd, 0).value(),
                             ListingId{1}, VenueId{1}});
    const auto option_common = common(option, AssetClass::Option, usd, 0);
    auto option_terms = revision(option_common, OptionInstrumentTerms{
        .underlying_id = stock, .right = OptionRight::Call,
        .strike = Price::from_scaled_units(10'000).value(),
        .exercise_style = OptionExerciseStyle::European,
        .settlement_type = OptionSettlementType::Physical, .premium_multiplier = 100,
        .settlement_currency = usd, .settlement_calendar = settlement_calendar,
        .expires_at = expiry, .last_trading_at = expiry, .exercise_cutoff = expiry,
        .final_settlement_reference = std::nullopt, .settlement_rounding = RoundingMode::HalfEven,
        .deliverable = {OptionAssetDeliverable{stock, 100, 0, false},
                        OptionCashDeliverable{cash(usd, -1'000'000)}}});
    InstrumentTermsCatalog terms;
    if (!terms.insert(stock_terms) || !terms.insert(option_terms)) {
        return false;
    }

    const auto request = OrderRequest::market(option, OrderSide::Buy,
        Quantity::from_scaled_units(1).value()).value();
    const auto accepted = orders.submit({1, OrderSubmitterId{1}}, request,
        [](const OrderRequest&) { return true; }, at(9));
    if (!accepted || !accepted.value().order_id) {
        return false;
    }
    const auto early = event("early-exercise", option, at(9),
        OptionExerciseEvent{Quantity::from_scaled_units(1).value(), settlement, {}});
    if (!has_issue(apply_instrument_lifecycle(model, early, option_terms, at(9), ledger,
                                             orders, &terms),
                   LifecyclePreparationIssue::InvalidEventData) ||
        ledger.position(option)->quantity().scaled_units() != 4) {
        return false;
    }

    const auto expiration = event("option-expiration", option, expiry,
        OptionExpirationEvent{OptionExpirationEvent::Outcome::Exercised,
            Quantity::from_scaled_units(4).value(), settlement, {}}, {option, stock});
    const auto applied = apply_instrument_lifecycle(
        model, expiration, option_terms, expiry, ledger, orders, &terms);
    const auto due = ledger.obligation(expiration.envelope.key);
    const auto working = orders.find(*accepted.value().order_id);
    const auto cash_before_delivery = ledger.cash(usd);
    const auto blocked = orders.submit({2, OrderSubmitterId{1}}, request,
        [](const OrderRequest&) { return true; }, expiry);
    if (!applied || !due || due->due_at != settlement || due->legs.size() != 2 ||
        !working || working->status() != OrderStatus::Canceled || !cash_before_delivery ||
        cash_before_delivery->scaled_units() != 10'000'000 || !blocked ||
        blocked.value().order_id || ledger.position(option)->side() != PositionSide::Flat) {
        return false;
    }

    const auto settle = event("option-delivery", option, settlement,
        LifecycleObligationSettlementEvent{expiration.envelope.key}, {option, stock});
    const auto delivered = apply_instrument_lifecycle(
        model, settle, option_terms, settlement, ledger, orders, &terms);
    const auto stock_position = ledger.position(stock);
    const auto final_cash = ledger.cash(usd);
    return delivered && stock_position && stock_position->quantity().scaled_units() == 400 &&
           final_cash && final_cash->scaled_units() == 6'000'000 &&
           !ledger.obligation(expiration.envelope.key);
}

/** @brief Verifies deliverable FX legs across an adapter-supplied weekend and currency holiday.
 * @details The value date is not inferred globally; early settlement leaves both currency balances and the obligation unchanged.
 */
bool fx_value_date_legs_wait_until_the_adapter_supplied_date() {
    PortfolioLedger ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    if (!ledger.open_cash_balance(cash(usd, 20'000'000)) ||
        !ledger.open_cash_balance(cash(eur, 0))) {
        return false;
    }
    const auto trade_day = std::chrono::sys_days{2026y / std::chrono::March / 5};
    const auto value_day = std::chrono::sys_days{2026y / std::chrono::March / 10};
    const auto trade_time = std::chrono::time_point_cast<std::chrono::nanoseconds>(trade_day) + 10h;
    const auto value_date = std::chrono::time_point_cast<std::chrono::nanoseconds>(value_day);
    const auto fill = Fill::from_execution(ExecutionId{1}, OrderId{1}, fx, OrderSide::Buy,
        Price::from_scaled_units(11'000).value(), Quantity::from_scaled_units(100'000).value(),
        trade_time).value();
    if (!ledger.apply_trade(fill, {cash(usd, 0), fill.execution_id(), trade_time})) {
        return false;
    }
    const auto terms = revision(common(fx, AssetClass::Forex, usd, 0),
        DeliverableSpotTerms{eur, usd, FxQuoteConvention::QuoteCurrencyPerBase,
                             settlement_calendar, 2, 16h});
    const auto trade = event("eur-usd-spot", fx, trade_time,
        FxDeliverableSpotTradeEvent{fill.execution_id(), value_date,
            {{cash(eur, 10'000'000)}, {cash(usd, -11'000'000)}}});
    const auto created = apply_instrument_lifecycle(model, trade, terms, trade_time, ledger, orders);
    const auto unsettled = ledger.obligation(trade.envelope.key);
    const auto early_payment = event("eur-usd-value-date", fx, value_date - 24h,
        LifecycleObligationSettlementEvent{trade.envelope.key});
    const auto too_early = apply_instrument_lifecycle(
        model, early_payment, terms, value_date - 24h, ledger, orders);
    const auto* transaction = too_early
        ? nullptr : std::get_if<LifecycleTransactionError>(&too_early.error());
    const auto* posting = transaction ? std::get_if<LifecyclePostingError>(transaction) : nullptr;
    const auto later_payment = event("eur-usd-value-date", fx, value_date,
        LifecycleObligationSettlementEvent{trade.envelope.key});
    const auto settled = apply_instrument_lifecycle(
        model, later_payment, terms, value_date, ledger, orders);
    const auto eur_cash = ledger.cash(eur);
    const auto usd_cash = ledger.cash(usd);
    return created && unsettled && unsettled->due_at == value_date && posting &&
           *posting == LifecyclePostingError::ObligationNotDue &&
           settled && eur_cash && eur_cash->scaled_units() == 10'000'000 &&
           usd_cash && usd_cash->scaled_units() == 9'000'000 &&
           !ledger.obligation(trade.envelope.key);
}

}  // namespace

int main() {
    if (!stock_split_distribution_and_payment_are_distinct()) {
        std::fputs("Stock split/distribution scenario failed\n", stderr);
        return 1;
    }
    if (!futures_settlement_uses_supplied_variation_and_guards_delivery_cutoff()) {
        std::fputs("Futures settlement/delivery-cutoff scenario failed\n", stderr);
        return 1;
    }
    if (!option_expiration_settles_the_full_deliverable_and_closes_orders()) {
        std::fputs("Option exercise/deliverable scenario failed\n", stderr);
        return 1;
    }
    if (!fx_value_date_legs_wait_until_the_adapter_supplied_date()) {
        std::fputs("FX value-date scenario failed\n", stderr);
        return 1;
    }
    return 0;
}
