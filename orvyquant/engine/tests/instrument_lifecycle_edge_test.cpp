#include "orvyquant/engine/headers/instrument_lifecycle_replay.hpp"
#include "orvyquant/engine/headers/lifecycle_models/built_in_instrument_lifecycle_model.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace orvyquant;

constexpr CurrencyId usd{1};
constexpr CurrencyId eur{2};
constexpr CurrencyId inr{3};
constexpr InstrumentId stock{100};
constexpr InstrumentId short_stock{101};
constexpr InstrumentId fractional_stock{102};
constexpr InstrumentId overflow_stock{103};
constexpr InstrumentId option{110};
constexpr InstrumentId european_option{111};
constexpr InstrumentId fx{120};
constexpr CalendarId settlement_calendar{2};
constexpr auto t0 = MarketTimestamp{0s};

MarketTimestamp at(const std::int64_t seconds) {
    return MarketTimestamp{std::chrono::seconds{seconds}};
}

Money cash(const CurrencyId currency, const std::int64_t units) {
    return Money::from_scaled_units(currency, units, 2).value();
}

CommonInstrumentTerms common(const InstrumentId id, const AssetClass family,
                             const CurrencyId currency) {
    return CommonInstrumentTerms{
        .instrument_id = id, .asset_class = family, .pricing_currency_id = currency,
        .price_scale = PriceScale::from_decimal_places(2).value(),
        .quantity_unit_id = QuantityUnitId{1}, .quantity_decimal_places = 0,
        .calendars = {{CalendarId{1}, CalendarKind::Trading},
                      {settlement_calendar, CalendarKind::Settlement}},
        .trading_rules = {},
    };
}

LifecycleEventKey key(const char* id) {
    return {"orvyquant-test", "edge-fixture", id, 1};
}

InstrumentLifecycleEvent event(const char* id, const InstrumentId terms_instrument,
                               const MarketTimestamp time, InstrumentLifecyclePayload payload,
                               std::vector<InstrumentId> affected = {}) {
    if (affected.empty()) {
        affected.push_back(terms_instrument);
    }
    return {{key(id), terms_instrument, LifecycleRevisionAction::Original,
             std::move(affected), time, time, std::nullopt}, std::move(payload)};
}

InstrumentTermsRevision revision(CommonInstrumentTerms common_terms,
                                 InstrumentFamilyTerms family_terms) {
    return {std::move(common_terms), std::move(family_terms), 1, t0, t0, std::nullopt};
}

InstrumentTermsRevision stock_terms(const InstrumentId id) {
    return revision(common(id, AssetClass::Stock, usd),
        StockInstrumentTerms{StockTerms::from_share_decimal_places(usd, 0).value(),
                             ListingId{1}, VenueId{1}});
}

InstrumentTermsRevision option_terms(const InstrumentId id, const InstrumentId underlying,
                                     const OptionExerciseStyle style) {
    return revision(common(id, AssetClass::Option, usd), OptionInstrumentTerms{
        .underlying_id = underlying, .right = OptionRight::Call,
        .strike = Price::from_scaled_units(10'000).value(), .exercise_style = style,
        .settlement_type = OptionSettlementType::Physical, .premium_multiplier = 100,
        .settlement_currency = usd, .settlement_calendar = settlement_calendar,
        .expires_at = at(20), .last_trading_at = at(19), .exercise_cutoff = at(10),
        .final_settlement_reference = std::nullopt,
        .settlement_rounding = RoundingMode::HalfEven,
        .deliverable = {OptionAssetDeliverable{underlying, 100, 0, false},
                        OptionCashDeliverable{cash(usd, -1'000'000)}}});
}

bool seed_position(PortfolioLedger& ledger, const InstrumentId instrument,
                   const PositionSide side, const std::uint64_t units) {
    const auto identity = "edge-opening-" + std::to_string(static_cast<std::uint32_t>(instrument));
    auto opening = event(identity.c_str(), instrument, t0,
                         CustomLifecycleEvent{"test-fixture", "opening holding"});
    LifecyclePostingPlan plan;
    plan.positions.push_back({instrument, side, Quantity::from_scaled_units(units).value()});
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

/** @brief Exercises fractional split cash-in-lieu, short liability, and checked ratio overflow.
 * @details A half-cent tie uses explicit half-even rounding; missing CIL and an unrepresentable split leave holdings and cash unchanged.
 */
bool fractional_splits_round_explicitly_and_overflow_rolls_back() {
    PortfolioLedger ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    if (!ledger.open_cash_balance(cash(usd, 0)) ||
        !seed_position(ledger, stock, PositionSide::Long, 1) ||
        !seed_position(ledger, short_stock, PositionSide::Short, 1) ||
        !seed_position(ledger, fractional_stock, PositionSide::Long, 1) ||
        !seed_position(ledger, overflow_stock, PositionSide::Long, 2)) {
        return false;
    }
    const auto long_terms = stock_terms(stock);
    const auto short_terms = stock_terms(short_stock);
    const auto fractional_terms = stock_terms(fractional_stock);
    const auto overflow_terms = stock_terms(overflow_stock);
    const auto cil = Money::from_scaled_units(usd, 301, 2).value();
    const auto long_split = event("long-reverse-split", stock, at(1),
        StockSplitEvent{1, 2, cil, RoundingMode::HalfEven});
    const auto short_split = event("short-reverse-split", short_stock, at(1),
        StockSplitEvent{1, 2, cil, RoundingMode::HalfEven});
    const auto unresolved = event("fraction-without-cil", fractional_stock, at(1),
        StockSplitEvent{1, 2, std::nullopt, RoundingMode::HalfEven});
    const auto overflow = event("split-overflow", overflow_stock, at(1),
        StockSplitEvent{std::numeric_limits<std::uint64_t>::max(), 1, std::nullopt,
                        RoundingMode::HalfEven});
    if (!apply_instrument_lifecycle(model, long_split, long_terms, at(1), ledger, orders) ||
        !apply_instrument_lifecycle(model, short_split, short_terms, at(1), ledger, orders)) {
        return false;
    }
    const auto after_long_and_short = ledger.cash(usd);
    const auto long_position = ledger.position(stock);
    const auto short_position = ledger.position(short_stock);
    const auto missing_cil = apply_instrument_lifecycle(
        model, unresolved, fractional_terms, at(1), ledger, orders);
    const auto overflow_result = apply_instrument_lifecycle(
        model, overflow, overflow_terms, at(1), ledger, orders);
    const auto final_cash = ledger.cash(usd);
    const auto fractional_position = ledger.position(fractional_stock);
    const auto overflow_position = ledger.position(overflow_stock);
    return after_long_and_short && after_long_and_short->scaled_units() == 0 &&
           long_position && long_position->side() == PositionSide::Flat &&
           short_position && short_position->side() == PositionSide::Flat &&
           has_issue(missing_cil, LifecyclePreparationIssue::UnresolvedFractionalQuantity) &&
           has_issue(overflow_result, LifecyclePreparationIssue::ArithmeticOutOfRange) &&
           final_cash && final_cash->scaled_units() == 0 && fractional_position &&
           fractional_position->side() == PositionSide::Long &&
           fractional_position->quantity().scaled_units() == 1 && overflow_position &&
           overflow_position->side() == PositionSide::Long &&
           overflow_position->quantity().scaled_units() == 2 &&
           ledger.lifecycle_event(unresolved.envelope.key) == nullptr &&
           ledger.lifecycle_event(overflow.envelope.key) == nullptr;
}

/** @brief Verifies explicit partial assignment of a short American option.
 * @details Over-assignment and early European assignment reject without mutation; the accepted notice defers shares and strike cash until settlement.
 */
bool partial_assignment_and_exercise_cutoffs_preserve_positions() {
    PortfolioLedger ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    if (!ledger.open_cash_balance(cash(usd, 0)) ||
        !seed_position(ledger, stock, PositionSide::Long, 300) ||
        !seed_position(ledger, option, PositionSide::Short, 3) ||
        !seed_position(ledger, european_option, PositionSide::Short, 1)) {
        return false;
    }
    const auto shares = stock_terms(stock);
    const auto american = option_terms(option, stock, OptionExerciseStyle::American);
    const auto european = option_terms(european_option, stock, OptionExerciseStyle::European);
    InstrumentTermsCatalog terms;
    if (!terms.insert(shares) || !terms.insert(american) || !terms.insert(european)) {
        return false;
    }
    const auto excessive = event("excess-assignment", option, at(4),
        OptionAssignmentEvent{Quantity::from_scaled_units(4).value(), at(15), {}},
        {option, stock});
    const auto rejected = apply_instrument_lifecycle(
        model, excessive, american, at(4), ledger, orders, &terms);
    const auto european_assignment = event("early-european-assignment", european_option, at(5),
        OptionAssignmentEvent{Quantity::from_scaled_units(1).value(), at(15), {}},
        {european_option, stock});
    const auto european_rejected = apply_instrument_lifecycle(
        model, european_assignment, european, at(5), ledger, orders, &terms);
    const auto assigned = event("partial-american-assignment", option, at(5),
        OptionAssignmentEvent{Quantity::from_scaled_units(2).value(), at(15), {}},
        {option, stock});
    const auto applied = apply_instrument_lifecycle(model, assigned, american, at(5), ledger, orders, &terms);
    const auto due = ledger.obligation(assigned.envelope.key);
    const auto cash_before_settlement = ledger.cash(usd);
    const auto assignment_position = ledger.position(option);
    if (!has_issue(rejected, LifecyclePreparationIssue::InsufficientPosition) ||
        !has_issue(european_rejected, LifecyclePreparationIssue::InvalidEventData) ||
        !applied || !due || due->due_at != at(15) || due->legs.size() != 2 ||
        !cash_before_settlement || cash_before_settlement->scaled_units() != 0 ||
        !assignment_position || assignment_position->side() != PositionSide::Short ||
        assignment_position->quantity().scaled_units() != 1) {
        return false;
    }

    const auto settlement = event("assignment-settlement", option, at(15),
        LifecycleObligationSettlementEvent{assigned.envelope.key}, {option, stock});
    const auto settled = apply_instrument_lifecycle(
        model, settlement, american, at(15), ledger, orders, &terms);
    const auto shares_after = ledger.position(stock);
    const auto cash_after = ledger.cash(usd);
    return settled && shares_after && shares_after->side() == PositionSide::Long &&
           shares_after->quantity().scaled_units() == 100 && cash_after &&
           cash_after->scaled_units() == 2'000'000 &&
           ledger.position(option)->quantity().scaled_units() == 1 &&
           ledger.position(european_option)->quantity().scaled_units() == 1 &&
           !ledger.obligation(assigned.envelope.key) &&
           ledger.lifecycle_event(excessive.envelope.key) == nullptr &&
           ledger.lifecycle_event(european_assignment.envelope.key) == nullptr;
}

/** @brief Verifies FX tom/next rollover and authoritative NDF settlement.
 * @details A roll changes only its supplied value date and adjustment once; a missing NDF payout is retryable and does not exchange notional currency.
 */
bool fx_rollover_and_ndf_settlement_are_explicit_and_idempotent() {
    BuiltInInstrumentLifecycleModel model;
    OrderSubmissions orders;
    PortfolioLedger rolling_ledger;
    if (!rolling_ledger.open_cash_balance(cash(usd, 20'000'000)) ||
        !rolling_ledger.open_cash_balance(cash(eur, 0))) {
        return false;
    }
    const auto fill = Fill::from_execution(ExecutionId{1}, OrderId{1}, fx, OrderSide::Buy,
        Price::from_scaled_units(11'000).value(), Quantity::from_scaled_units(100'000).value(), t0).value();
    if (!rolling_ledger.apply_trade(fill, {cash(usd, 0), fill.execution_id(), t0})) {
        return false;
    }
    const DeliverableSpotTerms spot{eur, usd, FxQuoteConvention::QuoteCurrencyPerBase,
                                     settlement_calendar, 2, 16h};
    const auto rolling_terms = revision(common(fx, AssetClass::Forex, usd),
        RollingSpotTerms{spot, InstrumentModelId{1}});
    const auto value_date = at(10);
    const auto next_value_date = at(20);
    const auto trade = event("rolling-spot", fx, t0,
        FxDeliverableSpotTradeEvent{fill.execution_id(), value_date,
            {{cash(eur, 10'000'000)}, {cash(usd, -11'000'000)}}});
    if (!apply_instrument_lifecycle(model, trade, rolling_terms, t0, rolling_ledger, orders)) {
        std::fputs("Rolling spot obligation creation failed\n", stderr);
        return false;
    }
    const auto rollover = event("tom-next", fx, value_date,
        FxTomNextRolloverEvent{trade.envelope.key, value_date, next_value_date,
                               {{cash(usd, -50)}}});
    const auto first_roll = apply_instrument_lifecycle(
        model, rollover, rolling_terms, value_date, rolling_ledger, orders);
    const auto repeated_roll = apply_instrument_lifecycle(
        model, rollover, rolling_terms, value_date, rolling_ledger, orders);
    const auto rolled_obligation = rolling_ledger.obligation(trade.envelope.key);
    const auto rolled_cash = rolling_ledger.cash(usd);
    if (!first_roll || !repeated_roll ||
        repeated_roll.value() != LifecyclePostingStatus::AlreadyApplied || !rolled_obligation ||
        rolled_obligation->due_at != next_value_date || !rolled_cash ||
        rolled_cash->scaled_units() != 19'999'950) {
        std::fputs("Tom/next roll, retry, date, or adjustment failed\n", stderr);
        return false;
    }
    const auto delivery = event("rolling-settlement", fx, next_value_date,
        LifecycleObligationSettlementEvent{trade.envelope.key});
    const auto delivered = apply_instrument_lifecycle(
        model, delivery, rolling_terms, next_value_date, rolling_ledger, orders);
    const auto eur_after = rolling_ledger.cash(eur);
    const auto usd_after = rolling_ledger.cash(usd);
    if (!delivered || !eur_after || eur_after->scaled_units() != 10'000'000 ||
        !usd_after || usd_after->scaled_units() != 8'999'950) {
        std::fputs("Rolled currency obligation settlement failed\n", stderr);
        return false;
    }

    PortfolioLedger ndf_ledger;
    if (!ndf_ledger.open_cash_balance(cash(usd, 0))) {
        return false;
    }
    const auto ndf_terms = revision(common(fx, AssetClass::Forex, usd),
        NonDeliverableForwardTerms{usd, cash(usd, 100'000'000),
            Price::from_scaled_units(8'300).value(), usd, settlement_calendar, InstrumentModelId{2}});
    const auto fixing = event("ndf-fixing", fx, at(30),
        FxNdfFixingEvent{Price::from_scaled_units(8'400).value(), at(30)});
    if (!apply_instrument_lifecycle(model, fixing, ndf_terms, at(30), ndf_ledger, orders)) {
        std::fputs("NDF fixing registration failed\n", stderr);
        return false;
    }
    const auto unresolved = event("ndf-payment", fx, at(40),
        FxNdfSettlementEvent{std::nullopt, fixing.envelope.key});
    const auto missing_payout = apply_instrument_lifecycle(
        model, unresolved, ndf_terms, at(40), ndf_ledger, orders);
    const bool failed_payout_was_not_recorded =
        ndf_ledger.lifecycle_event(unresolved.envelope.key) == nullptr;
    const auto corrected = event("ndf-payment", fx, at(40),
        FxNdfSettlementEvent{cash(usd, 1'190'476), fixing.envelope.key});
    const auto payment = apply_instrument_lifecycle(
        model, corrected, ndf_terms, at(40), ndf_ledger, orders);
    const auto retry = apply_instrument_lifecycle(
        model, corrected, ndf_terms, at(40), ndf_ledger, orders);
    const auto ndf_cash = ndf_ledger.cash(usd);
    const bool valid = has_issue(missing_payout, LifecyclePreparationIssue::UnresolvedNdfSettlement) &&
           failed_payout_was_not_recorded && payment && retry &&
           retry.value() == LifecyclePostingStatus::AlreadyApplied && ndf_cash &&
           ndf_cash->scaled_units() == 1'190'476 && !ndf_ledger.cash(inr);
    if (!valid) {
        std::fprintf(stderr, "NDF state: missing-issue=%d no-failed-record=%d payment=%d retry=%d payout=%lld inr=%d\n",
            has_issue(missing_payout, LifecyclePreparationIssue::UnresolvedNdfSettlement),
            failed_payout_was_not_recorded,
            static_cast<bool>(payment), static_cast<bool>(retry),
            ndf_cash ? static_cast<long long>(ndf_cash->scaled_units()) : -1LL,
            static_cast<bool>(ndf_ledger.cash(inr)));
    }
    return valid;
}

/** @brief Verifies two-time replay, announcement idempotency, and atomic cash-overflow rollback.
 * @details An announced entitlement is scheduled but invisible to accounting until effective time; failed cash staging leaves no partial position or event history.
 */
bool lifecycle_replay_waits_for_effective_time_and_ledger_failure_is_atomic() {
    PortfolioLedger ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    InstrumentTermsCatalog terms;
    const auto stock_revision = stock_terms(stock);
    if (!terms.insert(stock_revision)) {
        return false;
    }
    auto distribution = event("announced-distribution", stock, at(10),
        CashDistributionEntitlementEvent{{10, 0, false}, cash(usd, 25), 0,
            at(9), at(9), at(15), RoundingMode::HalfEven});
    distribution.envelope.known_at = at(5);
    InstrumentLifecycleEventStore events;
    const auto receipt = events.insert(distribution);
    const auto retry_receipt = events.insert(distribution);
    auto conflicting = distribution;
    std::get<CashDistributionEntitlementEvent>(conflicting.payload).amount_per_whole_unit = cash(usd, 26);
    const auto conflict = events.insert(std::move(conflicting));
    if (!receipt || !retry_receipt || retry_receipt.value().is_new ||
        receipt.value().handle != retry_receipt.value().handle || conflict ||
        conflict.error() != LifecycleEventStoreError::ConflictingRevision) {
        std::fputs("Lifecycle event store retry/conflict checks failed\n", stderr);
        return false;
    }
    const auto announcement = events.announcement(receipt.value().handle);
    if (!announcement) {
        return false;
    }
    ReplayScheduler scheduler;
    std::size_t visible_announcements = 0;
    auto observe = [&](const InstrumentLifecycleEvent&) { ++visible_announcements; };
    if (!dispatch_instrument_lifecycle(announcement.value(), events, terms, model,
            ledger, orders, scheduler, observe) ||
        !dispatch_instrument_lifecycle(announcement.value(), events, terms, model,
            ledger, orders, scheduler, observe) || visible_announcements != 1 ||
        ledger.receivable(distribution.envelope.key) || scheduler.next_available_at() != at(10)) {
        std::fprintf(stderr, "Announcement schedule state: observations=%zu receivable=%d next-time=%d\n",
            visible_announcements, static_cast<bool>(ledger.receivable(distribution.envelope.key)),
            scheduler.next_available_at() == at(10));
        return false;
    }
    const auto scheduled = scheduler.pop_next();
    const auto* effective = scheduled
        ? std::get_if<LifecycleReplayEvent>(&scheduled->payload()) : nullptr;
    if (!effective || effective->phase != LifecycleReplayPhase::Effective ||
        !dispatch_instrument_lifecycle(*effective, events, terms, model,
            ledger, orders, scheduler, observe) || !ledger.receivable(distribution.envelope.key)) {
        std::fputs("Lifecycle effective-time dispatch failed\n", stderr);
        return false;
    }

    PortfolioLedger boundary_ledger;
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    if (!boundary_ledger.open_cash_balance(cash(usd, minimum))) {
        return false;
    }
    auto atomic_event = event("cash-position-atomicity", stock, t0,
        CustomLifecycleEvent{"fixture", "cash overflow rollback"});
    LifecyclePostingPlan overflowing;
    overflowing.positions.push_back({stock, PositionSide::Long, Quantity::from_scaled_units(1).value()});
    overflowing.cash.push_back({cash(usd, -1)});
    const auto rejected = boundary_ledger.apply_lifecycle_event(atomic_event, overflowing, t0);
    const auto* posting_error = rejected
        ? nullptr : std::get_if<LifecyclePostingError>(&rejected.error());
    if (!posting_error || *posting_error != LifecyclePostingError::CashOutOfRange ||
        boundary_ledger.position(stock) || boundary_ledger.cash(usd)->scaled_units() != minimum ||
        boundary_ledger.lifecycle_event(atomic_event.envelope.key)) {
        std::fprintf(stderr, "Cash rollback state: posting-error=%d has-position=%d unchanged=%d has-event=%d\n",
            posting_error ? static_cast<int>(*posting_error) : -1,
            static_cast<bool>(boundary_ledger.position(stock)),
            boundary_ledger.cash(usd)->scaled_units() == minimum,
            static_cast<bool>(boundary_ledger.lifecycle_event(atomic_event.envelope.key)));
        return false;
    }
    auto corrected = overflowing;
    corrected.cash.front().amount = cash(usd, 1);
    const auto applied = boundary_ledger.apply_lifecycle_event(atomic_event, corrected, t0);
    const auto position = boundary_ledger.position(stock);
    const auto balance = boundary_ledger.cash(usd);
    const bool valid = applied && position && position->side() == PositionSide::Long &&
           position->quantity().scaled_units() == 1 && balance &&
           balance->scaled_units() == minimum + 1 &&
           boundary_ledger.lifecycle_event(atomic_event.envelope.key);
    if (!valid) {
        std::fputs("Corrected atomic lifecycle retry failed\n", stderr);
    }
    return valid;
}

/** @brief Checks explicit option expiry outcomes and settlement-date enforcement.
 * @details A premature expiry leaves exposure open; cash settlement reduces it only into a due obligation, while a worthless outcome closes without inferring moneyness.
 */
bool option_expiry_outcomes_wait_for_contract_and_payment_dates() {
    PortfolioLedger cash_ledger;
    OrderSubmissions orders;
    BuiltInInstrumentLifecycleModel model;
    if (!cash_ledger.open_cash_balance(cash(usd, 0)) ||
        !seed_position(cash_ledger, european_option, PositionSide::Long, 2)) {
        return false;
    }
    auto cash_terms = option_terms(european_option, stock, OptionExerciseStyle::European);
    auto& cash_family = std::get<OptionInstrumentTerms>(cash_terms.family_terms);
    cash_family.settlement_type = OptionSettlementType::Cash;
    InstrumentTermsCatalog cash_catalog;
    if (!cash_catalog.insert(cash_terms)) {
        return false;
    }
    const auto premature = event("cash-expiration", european_option, at(19),
        OptionExpirationEvent{OptionExpirationEvent::Outcome::CashSettled,
            Quantity::from_scaled_units(2).value(), at(25), {LifecycleCashLeg{cash(usd, 1'250)}}});
    const auto premature_result = apply_instrument_lifecycle(
        model, premature, cash_terms, at(19), cash_ledger, orders, &cash_catalog);
    const auto still_open = cash_ledger.position(european_option);
    if (!has_issue(premature_result, LifecyclePreparationIssue::InvalidEventData) ||
        !still_open || still_open->side() != PositionSide::Long ||
        still_open->quantity().scaled_units() != 2 ||
        cash_ledger.lifecycle_event(premature.envelope.key)) {
        return false;
    }

    const auto expiration = event("cash-expiration", european_option, at(20),
        OptionExpirationEvent{OptionExpirationEvent::Outcome::CashSettled,
            Quantity::from_scaled_units(2).value(), at(25), {LifecycleCashLeg{cash(usd, 1'250)}}});
    const auto applied = apply_instrument_lifecycle(
        model, expiration, cash_terms, at(20), cash_ledger, orders, &cash_catalog);
    const auto closed = cash_ledger.position(european_option);
    const auto unpaid = cash_ledger.obligation(expiration.envelope.key);
    const auto cash_before_due = cash_ledger.cash(usd);
    if (!applied || !closed || closed->side() != PositionSide::Flat || !unpaid ||
        unpaid->due_at != at(25) || !cash_before_due || cash_before_due->scaled_units() != 0) {
        return false;
    }
    const auto early_payment = event("cash-expiration-payment", european_option, at(24),
        LifecycleObligationSettlementEvent{expiration.envelope.key});
    const auto early_result = apply_instrument_lifecycle(
        model, early_payment, cash_terms, at(24), cash_ledger, orders, &cash_catalog);
    const auto* transaction_error = early_result
        ? nullptr : std::get_if<LifecycleTransactionError>(&early_result.error());
    const auto* early_error = transaction_error
        ? std::get_if<LifecyclePostingError>(transaction_error) : nullptr;
    if (!early_error || *early_error != LifecyclePostingError::ObligationNotDue ||
        !cash_ledger.obligation(expiration.envelope.key) ||
        cash_ledger.lifecycle_event(early_payment.envelope.key)) {
        return false;
    }
    const auto payment = event("cash-expiration-payment", european_option, at(25),
        LifecycleObligationSettlementEvent{expiration.envelope.key});
    const auto paid = apply_instrument_lifecycle(
        model, payment, cash_terms, at(25), cash_ledger, orders, &cash_catalog);
    const auto settled_cash = cash_ledger.cash(usd);
    if (!paid || !settled_cash || settled_cash->scaled_units() != 1'250 ||
        cash_ledger.obligation(expiration.envelope.key)) {
        return false;
    }

    PortfolioLedger worthless_ledger;
    if (!seed_position(worthless_ledger, option, PositionSide::Long, 1)) {
        return false;
    }
    const auto physical_terms = option_terms(option, stock, OptionExerciseStyle::American);
    const auto worthless = event("worthless-expiration", option, at(20),
        OptionExpirationEvent{OptionExpirationEvent::Outcome::Worthless,
            Quantity::from_scaled_units(1).value(), at(20), {}});
    const auto written_off = apply_instrument_lifecycle(
        model, worthless, physical_terms, at(20), worthless_ledger, orders);
    const auto worthless_position = worthless_ledger.position(option);
    return written_off && worthless_position &&
           worthless_position->side() == PositionSide::Flat &&
           !worthless_ledger.obligation(worthless.envelope.key);
}

/** @brief Rejects a deferred asset leg whose declared quantity scale differs from point-in-time terms.
 * @details The transaction has a valid position posting before the bad leg; rejection must roll back the position, obligation, and lifecycle audit together.
 */
bool asset_leg_scale_mismatch_rolls_back_the_entire_lifecycle_transaction() {
    PortfolioLedger ledger;
    InstrumentTermsCatalog terms;
    const auto stock_revision = stock_terms(stock);
    if (!terms.insert(stock_revision)) {
        return false;
    }
    const auto source = event("wrong-asset-scale", stock, at(1),
        CustomLifecycleEvent{"fixture", "asset scale rollback"});
    LifecyclePostingPlan plan;
    plan.positions.push_back({stock, PositionSide::Long, Quantity::from_scaled_units(1).value()});
    plan.obligations.emplace_back(CreateLifecycleObligation{source.envelope.key, at(2),
        {LifecycleAssetLeg{stock, LifecycleSignedQuantity{10, 1, false}}}});
    const auto rejected = ledger.apply_lifecycle_event(source, plan, at(1), terms);
    const auto* error = rejected
        ? nullptr : std::get_if<LifecyclePostingError>(&rejected.error());
    return error && *error == LifecyclePostingError::AssetQuantityScaleMismatch &&
           !ledger.position(stock) && !ledger.obligation(source.envelope.key) &&
           !ledger.lifecycle_event(source.envelope.key);
}

}  // namespace

int main() {
    if (!fractional_splits_round_explicitly_and_overflow_rolls_back()) {
        std::fputs("Fractional split boundary scenario failed\n", stderr);
        return 1;
    }
    if (!partial_assignment_and_exercise_cutoffs_preserve_positions()) {
        std::fputs("Option assignment scenario failed\n", stderr);
        return 1;
    }
    if (!fx_rollover_and_ndf_settlement_are_explicit_and_idempotent()) {
        std::fputs("FX rollover/NDF scenario failed\n", stderr);
        return 1;
    }
    if (!lifecycle_replay_waits_for_effective_time_and_ledger_failure_is_atomic()) {
        std::fputs("Lifecycle replay/transaction scenario failed\n", stderr);
        return 1;
    }
    if (!option_expiry_outcomes_wait_for_contract_and_payment_dates()) {
        std::fputs("Option expiry outcome scenario failed\n", stderr);
        return 1;
    }
    if (!asset_leg_scale_mismatch_rolls_back_the_entire_lifecycle_transaction()) {
        std::fputs("Asset quantity scale rollback scenario failed\n", stderr);
        return 1;
    }
    return 0;
}
