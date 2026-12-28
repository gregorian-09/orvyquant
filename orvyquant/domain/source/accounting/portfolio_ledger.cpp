#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"

#include <algorithm>
#include <limits>
#include <ranges>
#include <stdexcept>

namespace orvyquant {

    namespace {

        class MutationGuard {
        public:
            explicit MutationGuard(bool &active) noexcept : active_{active} {
                active_ = true;
            }

            MutationGuard(const MutationGuard &) = delete;
            MutationGuard &operator=(const MutationGuard &) = delete;
            MutationGuard(MutationGuard &&) = delete;
            MutationGuard &operator=(MutationGuard &&) = delete;

            ~MutationGuard() {
                active_ = false;
            }

        private:
            bool &active_;
        };

        template <typename Value>
        bool reserve_append(std::vector<Value> &values, const std::size_t additional) {
            if (additional > values.max_size() - values.size()) {
                return false;
            }
            const auto required = values.size() + additional;
            if (required <= values.capacity()) {
                return true;
            }
            const auto maximum = values.max_size();
            const auto capacity = values.capacity();
            auto grown = std::size_t{1};
            if (capacity != 0) {
                grown = capacity > maximum / 2 ? maximum : capacity * 2;
            }
            values.reserve(std::max(required, grown));
            return true;
        }

        template <typename Alternative, typename Variant>
        bool same_variant_alternative(
                const Variant &left, const Variant &right) noexcept { // NOLINT(bugprone-easily-swappable-parameters): exact comparison needs two same-typed variant operands.
            const auto *const left_value = std::get_if<Alternative>(&left);
            const auto *const right_value = std::get_if<Alternative>(&right);
            return left_value != nullptr && right_value != nullptr && *left_value == *right_value;
        }

        bool same_posting(const CashPosting &left, const CashPosting &right) noexcept {
            const bool same_source =
                    same_variant_alternative<CashTransferId>(left.source, right.source) ||
                    same_variant_alternative<ExecutionId>(left.source, right.source);
            return same_source && left.posting_time == right.posting_time &&
                   left.amount.currency_id() == right.amount.currency_id() &&
                   left.amount.decimal_places() == right.amount.decimal_places() &&
                   left.amount.scaled_units() == right.amount.scaled_units();
        }

        bool same_fee(const FeePosting &left, const FeePosting &right) noexcept {
            const bool same_attribution =
                    same_variant_alternative<OrderId>(left.attribution, right.attribution) ||
                    same_variant_alternative<OrderSubmissionId>(left.attribution, right.attribution);
            return left.amount.currency_id() == right.amount.currency_id() &&
                   left.amount.decimal_places() == right.amount.decimal_places() &&
                   left.amount.scaled_units() == right.amount.scaled_units() &&
                   left.posting_time == right.posting_time && same_attribution &&
                   left.category_id == right.category_id;
        }

    } // namespace

    bool PortfolioLedger::open_cash_balance(const Money opening) {
        if (std::this_thread::get_id() != owner_ || mutation_active_) {
            return false;
        }
        const MutationGuard guard{mutation_active_};
        return cash_.try_emplace(opening.currency_id(), opening).second;
    }

    Result<CashTransferPostingStatus, TradePostingError>
    PortfolioLedger::apply_cash_transfer(const CashPosting &posting) {
        using Outcome = Result<CashTransferPostingStatus, TradePostingError>;
        if (std::this_thread::get_id() != owner_) {
            return Outcome::failure(LedgerError::WrongThread);
        }
        if (mutation_active_) {
            return Outcome::failure(LedgerError::MutationInProgress);
        }
        const MutationGuard guard{mutation_active_};
        const auto *const transfer_id = std::get_if<CashTransferId>(&posting.source);
        if (transfer_id == nullptr || static_cast<std::uint64_t>(*transfer_id) == 0) {
            return Outcome::failure(LedgerError::InvalidCashTransferIdentity);
        }
        const auto balance = cash_.find(posting.amount.currency_id());
        if (balance == cash_.end()) {
            return Outcome::failure(LedgerError::CashBalanceMissing);
        }
        auto updated = balance->second;
        if (const auto applied = updated.apply_posting(posting); !applied) {
            return Outcome::failure(applied.error());
        }
        cash_transfers_.push_back(posting);
        balance->second = updated;
        return Outcome::success(CashTransferPostingStatus::Applied);
    }

    std::optional<Money> PortfolioLedger::cash(const CurrencyId currency_id) const noexcept {
        if (std::this_thread::get_id() != owner_) {
            return std::nullopt;
        }
        const auto entry = cash_.find(currency_id);
        if (entry != cash_.end()) {
            return entry->second.amount();
        }
        return std::nullopt;
    }

    std::optional<Position> PortfolioLedger::position(const InstrumentId instrument_id) const noexcept {
        if (std::this_thread::get_id() != owner_) {
            return std::nullopt;
        }
        const auto entry = positions_.find(instrument_id);
        if (entry != positions_.end()) {
            return entry->second;
        }
        return std::nullopt;
    }

    const Fill *PortfolioLedger::execution_fill(const ExecutionId id) const & noexcept {
        if (std::this_thread::get_id() != owner_) {
            return nullptr;
        }
        const auto entry = trades_.find(id);
        return entry == trades_.end() ? nullptr : &entry->second.fill;
    }

    std::optional<LifecycleReceivableBalance> PortfolioLedger::receivable(
            const LifecycleEventKey &id) const {
        if (std::this_thread::get_id() != owner_) {
            return std::nullopt;
        }
        const auto entry = receivables_.find(id);
        return entry == receivables_.end()
                       ? std::nullopt
                       : std::optional<LifecycleReceivableBalance>{entry->second};
    }

    std::optional<LifecycleDueObligation> PortfolioLedger::obligation(
            const LifecycleEventKey &id) const {
        if (std::this_thread::get_id() != owner_) {
            return std::nullopt;
        }
        const auto entry = obligations_.find(id);
        return entry == obligations_.end()
                       ? std::nullopt
                       : std::optional<LifecycleDueObligation>{entry->second};
    }

    const InstrumentLifecycleEvent *PortfolioLedger::lifecycle_event(
            const LifecycleEventKey &id) const & noexcept {
        if (std::this_thread::get_id() != owner_) {
            return nullptr;
        }
        const auto entry = lifecycle_history_.find(id);
        return entry == lifecycle_history_.end() ? nullptr : &entry->second.event;
    }

    const LifecyclePostingPlan *PortfolioLedger::lifecycle_plan(
            const LifecycleEventKey &id) const & noexcept {
        if (std::this_thread::get_id() != owner_) {
            return nullptr;
        }
        const auto entry = lifecycle_history_.find(id);
        return entry == lifecycle_history_.end() ? nullptr : &entry->second.plan;
    }

    Result<LifecyclePostingStatus, LifecycleTransactionError> PortfolioLedger::apply_lifecycle_event(
            const InstrumentLifecycleEvent &event, const LifecyclePostingPlan &plan) {
        return apply_lifecycle_transaction(event, plan, event.envelope.effective_at, nullptr);
    }

    Result<LifecyclePostingStatus, LifecycleTransactionError> PortfolioLedger::apply_lifecycle_event(
            const InstrumentLifecycleEvent &event, const LifecyclePostingPlan &plan,
            const MarketTimestamp applied_at) {
        return apply_lifecycle_transaction(event, plan, applied_at, nullptr);
    }

    Result<LifecyclePostingStatus, LifecycleTransactionError>
    PortfolioLedger::apply_lifecycle_transaction(const InstrumentLifecycleEvent &event,
                                                 const LifecyclePostingPlan &plan, const MarketTimestamp applied_at,
                                                 const InstrumentTermsCatalog *terms,
                                                 void (*finalize)(const void *) noexcept,
                                                 const void *finalize_context) {
        using Outcome = Result<LifecyclePostingStatus, LifecycleTransactionError>;
        if (std::this_thread::get_id() != owner_) {
            return Outcome::failure(LifecyclePostingError::WrongThread);
        }
        if (mutation_active_) {
            return Outcome::failure(LifecyclePostingError::MutationInProgress);
        }
        const MutationGuard guard{mutation_active_};
        if (event.envelope.known_at > applied_at || event.envelope.key.source_namespace.empty() ||
            event.envelope.key.source.empty() || event.envelope.key.event_id.empty() ||
            event.envelope.key.revision == 0 || event.envelope.affected_instruments.empty() ||
            std::ranges::find(event.envelope.affected_instruments,
                              event.envelope.terms_instrument_id) ==
                    event.envelope.affected_instruments.end() ||
            std::ranges::any_of(event.envelope.affected_instruments,
                                [&]<typename Instrument>(const Instrument instrument) {
                                    return std::ranges::count(event.envelope.affected_instruments, instrument) != 1;
                                })) {
            return Outcome::failure(LifecyclePostingError::InvalidPostingPlan);
        }
        const auto &key = event.envelope.key;
        const auto prior = lifecycle_history_.find(key);
        if (prior != lifecycle_history_.end()) {
            if (prior->second.event != event || prior->second.plan != plan) {
                return Outcome::failure(LifecyclePostingError::ConflictingRevision);
            }
            return Outcome::success(LifecyclePostingStatus::AlreadyApplied);
        }
        if (accounting_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
            return Outcome::failure(LifecyclePostingError::AccountingSequenceExhausted);
        }
        const auto next_accounting_sequence = accounting_sequence_ + 1;

        std::map<ExecutionId, LifecycleEventKey> staged_fx_execution;
        if (const auto *spot = std::get_if<FxDeliverableSpotTradeEvent>(&event.payload)) {
            const auto trade = trades_.find(spot->execution_id);
            if (trade == trades_.end() ||
                std::ranges::find(event.envelope.affected_instruments,
                                  trade->second.fill.instrument_id()) ==
                        event.envelope.affected_instruments.end()) {
                return Outcome::failure(LifecyclePostingError::MissingExecutionReference);
            }
            if (fx_spot_execution_history_.contains(spot->execution_id)) {
                return Outcome::failure(LifecyclePostingError::DuplicateExecutionReference);
            }
            staged_fx_execution.emplace(spot->execution_id, key);
        }

        std::map<CurrencyId, CashBalance> staged_cash;
        std::map<InstrumentId, Position> staged_positions;
        std::map<LifecycleEventKey, LifecycleReceivableBalance> staged_receivables;
        std::map<LifecycleEventKey, LifecycleDueObligation> staged_obligations;
        std::vector<LifecycleEventKey> removed_receivables;
        std::vector<LifecycleEventKey> removed_obligations;

        const auto stage_cash = [&](const Money amount) -> std::optional<LifecyclePostingError> {
            auto staged = staged_cash.find(amount.currency_id());
            if (staged == staged_cash.end()) {
                const auto existing = cash_.find(amount.currency_id());
                if (existing == cash_.end()) {
                    return LifecyclePostingError::CashBalanceMissing;
                }
                staged = staged_cash.try_emplace(amount.currency_id(), existing->second).first;
            }
            const auto applied = staged->second.apply_cash(amount);
            if (applied) {
                return std::nullopt;
            }
            return applied.error() == CashBalanceError::AmountOutOfRange
                           ? LifecyclePostingError::CashOutOfRange
                           : LifecyclePostingError::CashMismatch;
        };

        const auto stage_position = [&](const InstrumentId instrument_id,
                                        const PositionSide direction,
                                        const Quantity quantity) -> std::optional<LifecyclePostingError> {
            if (direction == PositionSide::Flat || quantity.scaled_units() == 0 ||
                std::ranges::find(event.envelope.affected_instruments, instrument_id) ==
                        event.envelope.affected_instruments.end()) {
                return LifecyclePostingError::InvalidPositionAdjustment;
            }
            auto staged = staged_positions.find(instrument_id);
            if (staged == staged_positions.end()) {
                const auto existing = positions_.find(instrument_id);
                staged = staged_positions.try_emplace(instrument_id,
                                                      existing == positions_.end() ? Position{instrument_id} : existing->second)
                                 .first;
            }
            const auto applied = staged->second.apply_adjustment(direction, quantity);
            if (applied) {
                return std::nullopt;
            }
            return applied.error() == PositionError::QuantityOverflow
                           ? LifecyclePostingError::PositionOverflow
                           : LifecyclePostingError::InvalidPositionAdjustment;
        };

        const auto validate_asset_scale = [&](const LifecycleAssetLeg &asset)
                -> std::optional<LifecyclePostingError> {
            if (asset.quantity.decimal_places > max_quantity_decimal_places || !terms) {
                return LifecyclePostingError::InstrumentTermsUnavailable;
            }
            const auto revision = terms->find(asset.instrument_id, applied_at,
                                              event.envelope.effective_at);
            if (!revision) {
                return LifecyclePostingError::InstrumentTermsUnavailable;
            }
            if (asset.quantity.decimal_places != revision.value()->terms.quantity_decimal_places) {
                return LifecyclePostingError::AssetQuantityScaleMismatch;
            }
            return std::nullopt;
        };

        for (const auto &adjustment : plan.positions) {
            if (const auto error = stage_position(adjustment.instrument_id,
                                                  adjustment.direction, adjustment.quantity)) {
                return Outcome::failure(*error);
            }
        }
        for (const auto &adjustment : plan.cash) {
            if (const auto error = stage_cash(adjustment.amount)) {
                return Outcome::failure(*error);
            }
        }

        for (const auto &mutation : plan.receivables) {
            const auto applied = std::visit([&]<typename Mutation>(const Mutation &change)
                                                    -> std::optional<LifecyclePostingError> {
                using Change = Mutation;
                if constexpr (std::is_same_v<Change, CreateLifecycleReceivable>) {
                    if (change.id != key || receivables_.contains(change.id) ||
                        staged_receivables.contains(change.id)) {
                        return change.id == key ? LifecyclePostingError::DuplicateReceivable
                                                : LifecyclePostingError::InvalidPostingPlan;
                    }
                    staged_receivables.emplace(change.id,
                                               LifecycleReceivableBalance{change.amount, change.due_at});
                    return std::nullopt;
                } else if constexpr (std::is_same_v<Change, AdjustLifecycleReceivable>) {
                    if (staged_receivables.contains(change.id) ||
                        std::ranges::find(removed_receivables, change.id) != removed_receivables.end()) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    const auto existing = receivables_.find(change.id);
                    if (existing == receivables_.end()) {
                        return LifecyclePostingError::MissingReceivable;
                    }
                    const auto updated = existing->second.amount.checked_add(change.delta);
                    if (!updated) {
                        return existing->second.amount.currency_id() != change.delta.currency_id() ||
                                               existing->second.amount.decimal_places() != change.delta.decimal_places()
                                       ? LifecyclePostingError::ReceivableMismatch
                                       : LifecyclePostingError::ReceivableOutOfRange;
                    }
                    staged_receivables.emplace(change.id,
                                               LifecycleReceivableBalance{*updated, existing->second.due_at});
                    return std::nullopt;
                } else if constexpr (std::is_same_v<Change, CancelLifecycleReceivable>) {
                    if (staged_receivables.contains(change.id) ||
                        std::ranges::find(removed_receivables, change.id) != removed_receivables.end()) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    if (!receivables_.contains(change.id)) {
                        return LifecyclePostingError::MissingReceivable;
                    }
                    removed_receivables.push_back(change.id);
                    return std::nullopt;
                } else {
                    if (staged_receivables.contains(change.id) ||
                        std::ranges::find(removed_receivables, change.id) != removed_receivables.end()) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    const auto existing = receivables_.find(change.id);
                    if (existing == receivables_.end()) {
                        return LifecyclePostingError::MissingReceivable;
                    }
                    if (existing->second.due_at > applied_at) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    if (const auto error = stage_cash(existing->second.amount)) {
                        return error;
                    }
                    removed_receivables.push_back(change.id);
                    return std::nullopt;
                }
            },
                                            mutation);
            if (applied) {
                return Outcome::failure(*applied);
            }
        }

        for (const auto &mutation : plan.obligations) {
            const auto applied = std::visit([&]<typename Mutation>(const Mutation &change)
                                                    -> std::optional<LifecyclePostingError> {
                using Change = Mutation;
                if constexpr (std::is_same_v<Change, CreateLifecycleObligation>) {
                    if (change.id != key || obligations_.contains(change.id) ||
                        staged_obligations.contains(change.id)) {
                        return change.id == key ? LifecyclePostingError::DuplicateObligation
                                                : LifecyclePostingError::InvalidPostingPlan;
                    }
                    if (change.legs.empty()) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    if (std::ranges::any_of(change.legs, [](const LifecycleSettlementLeg &leg) {
                            return std::visit([]<typename Leg>(const Leg &item) {
                                if constexpr (std::is_same_v<Leg, LifecycleCashLeg>) {
                                    return item.amount.scaled_units() == 0;
                                } else {
                                    return item.quantity.scaled_units == 0 ||
                                           item.quantity.decimal_places > max_quantity_decimal_places;
                                }
                            },
                                              leg);
                        }) ||
                        std::ranges::any_of(change.legs, [&](const LifecycleSettlementLeg &leg) {
                            const auto *asset = std::get_if<LifecycleAssetLeg>(&leg);
                            return asset && std::ranges::find(event.envelope.affected_instruments,
                                                              asset->instrument_id) == event.envelope.affected_instruments.end();
                        })) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    for (const auto &leg : change.legs) {
                        if (const auto *asset = std::get_if<LifecycleAssetLeg>(&leg)) {
                            if (const auto error = validate_asset_scale(*asset)) {
                                return error;
                            }
                        }
                    }
                    staged_obligations.emplace(change.id,
                                               LifecycleDueObligation{change.due_at, change.legs});
                    return std::nullopt;
                } else if constexpr (std::is_same_v<Change, RollLifecycleObligation>) {
                    if (staged_obligations.contains(change.id) ||
                        std::ranges::find(removed_obligations, change.id) != removed_obligations.end() ||
                        change.next_due_at <= change.previous_due_at) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    const auto existing = obligations_.find(change.id);
                    if (existing == obligations_.end()) {
                        return LifecyclePostingError::MissingObligation;
                    }
                    if (existing->second.due_at != change.previous_due_at) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    staged_obligations.emplace(change.id,
                                               LifecycleDueObligation{change.next_due_at, existing->second.legs});
                    return std::nullopt;
                } else if constexpr (std::is_same_v<Change, AmendLifecycleObligation>) {
                    if (staged_obligations.contains(change.id) ||
                        std::ranges::find(removed_obligations, change.id) != removed_obligations.end()) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    const auto existing = obligations_.find(change.id);
                    if (existing == obligations_.end()) {
                        return LifecyclePostingError::MissingObligation;
                    }
                    if (existing->second.due_at != change.expected_due_at) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    if (!change.replacement) {
                        removed_obligations.push_back(change.id);
                        return std::nullopt;
                    }
                    if (change.replacement->legs.empty() ||
                        std::ranges::any_of(change.replacement->legs, [](const LifecycleSettlementLeg &leg) {
                            return std::visit([]<typename Leg>(const Leg &item) {
                                if constexpr (std::is_same_v<Leg, LifecycleCashLeg>) {
                                    return item.amount.scaled_units() == 0;
                                } else {
                                    return item.quantity.scaled_units == 0 ||
                                           item.quantity.decimal_places > max_quantity_decimal_places;
                                }
                            },
                                              leg);
                        }) ||
                        std::ranges::any_of(change.replacement->legs, [&](const LifecycleSettlementLeg &leg) {
                            const auto *asset = std::get_if<LifecycleAssetLeg>(&leg);
                            return asset && std::ranges::find(event.envelope.affected_instruments,
                                                              asset->instrument_id) == event.envelope.affected_instruments.end();
                        })) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    for (const auto &leg : change.replacement->legs) {
                        if (const auto *asset = std::get_if<LifecycleAssetLeg>(&leg)) {
                            if (const auto error = validate_asset_scale(*asset)) {
                                return error;
                            }
                        }
                    }
                    staged_obligations.emplace(change.id, *change.replacement);
                    return std::nullopt;
                } else {
                    if (staged_obligations.contains(change.id) ||
                        std::ranges::find(removed_obligations, change.id) != removed_obligations.end()) {
                        return LifecyclePostingError::InvalidPostingPlan;
                    }
                    const auto existing = obligations_.find(change.id);
                    if (existing == obligations_.end()) {
                        return LifecyclePostingError::MissingObligation;
                    }
                    if (existing->second.due_at > applied_at) {
                        return LifecyclePostingError::ObligationNotDue;
                    }
                    for (const auto &leg : existing->second.legs) {
                        const auto error = std::visit([&]<typename Leg>(const Leg &item)
                                                              -> std::optional<LifecyclePostingError> {
                            if constexpr (std::is_same_v<Leg, LifecycleCashLeg>) {
                                if (const auto cash_error = stage_cash(item.amount)) {
                                    return cash_error;
                                }
                                return std::nullopt;
                            } else {
                                if (const auto scale_error = validate_asset_scale(item)) {
                                    return scale_error;
                                }
                                if (item.quantity.decimal_places > max_quantity_decimal_places ||
                                    item.quantity.scaled_units == 0) {
                                    return LifecyclePostingError::InvalidPostingPlan;
                                }
                                const auto quantity = Quantity::from_scaled_units(item.quantity.scaled_units);
                                if (!quantity) {
                                    return LifecyclePostingError::PositionOverflow;
                                }
                                return stage_position(item.instrument_id,
                                                      item.quantity.negative ? PositionSide::Short : PositionSide::Long,
                                                      *quantity);
                            }
                        },
                                                      leg);
                        if (error) {
                            return error;
                        }
                    }
                    removed_obligations.push_back(change.id);
                    return std::nullopt;
                }
            },
                                            mutation);
            if (applied) {
                return Outcome::failure(*applied);
            }
        }

        std::vector<PositionAccountingTransition> staged_transitions;
        staged_transitions.reserve(staged_positions.size());
        for (const auto &[instrument_id, after] : staged_positions) {
            const auto before_entry = positions_.find(instrument_id);
            const auto before = before_entry == positions_.end()
                                        ? Position{instrument_id}
                                        : before_entry->second;
            if (before.side() == after.side() &&
                before.quantity().scaled_units() == after.quantity().scaled_units()) {
                continue;
            }
            staged_transitions.push_back(PositionAccountingTransition{
                    .accounting_sequence = next_accounting_sequence,
                    .before = before,
                    .after = after,
                    .effective_at = event.envelope.effective_at,
                    .applied_at = applied_at,
                    .instrument_id = instrument_id,
                    .source_kind = PositionAccountingSourceKind::Lifecycle});
        }
        if (!reserve_append(position_transitions_, staged_transitions.size())) {
            return Outcome::failure(LifecyclePostingError::PositionHistoryCapacityExceeded);
        }

        std::map<LifecycleEventKey, PostedLifecycleEvent> staged_history;
        staged_history.emplace(key, PostedLifecycleEvent{
                                            .event = event,
                                            .applied_at = applied_at,
                                            .plan = plan,
                                            .accounting_sequence = next_accounting_sequence});

        for (const auto &[currency, balance] : staged_cash) {
            cash_.find(currency)->second = balance;
        }
        for (auto entry = staged_positions.begin(); entry != staged_positions.end();) {
            const auto existing = positions_.find(entry->first);
            if (existing != positions_.end()) {
                existing->second = entry->second;
                ++entry;
            } else {
                auto node = staged_positions.extract(entry++);
                positions_.insert(std::move(node));
            }
        }
        for (auto entry = staged_receivables.begin(); entry != staged_receivables.end();) {
            const auto existing = receivables_.find(entry->first);
            if (existing != receivables_.end()) {
                existing->second = entry->second;
                ++entry;
            } else {
                auto node = staged_receivables.extract(entry++);
                receivables_.insert(std::move(node));
            }
        }
        for (const auto &id : removed_receivables) {
            receivables_.erase(id);
        }
        for (auto entry = staged_obligations.begin(); entry != staged_obligations.end();) {
            const auto existing = obligations_.find(entry->first);
            if (existing != obligations_.end()) {
                existing->second = std::move(entry->second);
                ++entry;
            } else {
                auto node = staged_obligations.extract(entry++);
                obligations_.insert(std::move(node));
            }
        }
        for (const auto &id : removed_obligations) {
            obligations_.erase(id);
        }
        lifecycle_history_.insert(staged_history.extract(staged_history.begin()));
        if (!staged_fx_execution.empty()) {
            fx_spot_execution_history_.insert(staged_fx_execution.extract(staged_fx_execution.begin()));
        }
        for (auto &transition : staged_transitions) {
            position_transitions_.push_back(transition);
        }
        accounting_sequence_ = next_accounting_sequence;
        if (finalize != nullptr) {
            finalize(finalize_context);
        }
        return Outcome::success(LifecyclePostingStatus::Applied);
    }

    Result<void, TradePostingError> PortfolioLedger::apply_fee(const FeePosting &fee) noexcept {
        using Outcome = Result<void, TradePostingError>;
        if (std::this_thread::get_id() != owner_) {
            return Outcome::failure(LedgerError::WrongThread);
        }
        if (mutation_active_) {
            return Outcome::failure(LedgerError::MutationInProgress);
        }
        const MutationGuard guard{mutation_active_};
        const auto balance = cash_.find(fee.amount.currency_id());
        if (balance == cash_.end()) {
            return Outcome::failure(LedgerError::CashBalanceMissing);
        }
        auto updated = balance->second;
        if (const auto posted = updated.apply_fee(fee); !posted) {
            return Outcome::failure(posted.error());
        }
        balance->second = updated;
        return Outcome::success();
    }

    Result<OrderLifecycleFeePostingStatus, TradePostingError>
    PortfolioLedger::apply_order_lifecycle_fees(
            const OrderLifecycleFeeEventId id, const MarketTimestamp effective_at,
            const MarketTimestamp applied_at, const std::span<const FeePosting> fees) {
        return apply_order_lifecycle_fee_transaction(
                id, effective_at, applied_at, std::vector<FeePosting>{fees.begin(), fees.end()});
    }

    Result<OrderLifecycleFeePostingStatus, TradePostingError>
    PortfolioLedger::apply_order_lifecycle_fee_transaction(
            const OrderLifecycleFeeEventId id, const MarketTimestamp effective_at, // NOLINT(bugprone-easily-swappable-parameters): effective and applied times are distinct ordered lifecycle timestamps.
            const MarketTimestamp applied_at, std::vector<FeePosting> fees,
            void (*finalize)(const void *) noexcept, const void *finalize_context) {
        std::vector<OrderLifecycleFeePostingBatch> events;
        events.push_back({.id = id, .effective_at = effective_at, .fees = std::move(fees)});
        return apply_order_lifecycle_fee_batch_transaction(
                std::move(events), applied_at, finalize, finalize_context);
    }

    Result<OrderLifecycleFeePostingStatus, TradePostingError>
    PortfolioLedger::apply_order_lifecycle_fee_batch_transaction(
            std::vector<OrderLifecycleFeePostingBatch> events, const MarketTimestamp applied_at,
            void (*finalize)(const void *) noexcept, const void *finalize_context) {
        using Outcome = Result<OrderLifecycleFeePostingStatus, TradePostingError>;
        if (std::this_thread::get_id() != owner_) {
            return Outcome::failure(LedgerError::WrongThread);
        }
        if (mutation_active_) {
            return Outcome::failure(LedgerError::MutationInProgress);
        }
        const MutationGuard guard{mutation_active_};

        std::map<OrderLifecycleFeeEventId, PostedOrderLifecycleFees> staged_history;
        std::vector<OrderLifecycleFeeEventId> event_order;
        event_order.reserve(events.size());
        for (auto &event : events) {
            event_order.push_back(event.id);
            const auto [entry, inserted] = staged_history.emplace(event.id,
                                                                  PostedOrderLifecycleFees{.effective_at = event.effective_at,
                                                                                           .fees = std::move(event.fees)});
            static_cast<void>(entry);
            if (!inserted) {
                return Outcome::failure(LedgerError::ConflictingOrderLifecycleFeeEvent);
            }
        }
        if (staged_history.empty()) {
            if (finalize != nullptr) {
                finalize(finalize_context);
            }
            return Outcome::success(OrderLifecycleFeePostingStatus::Applied);
        }

        std::size_t already_applied = 0;
        for (const auto &id : event_order) {
            const auto &event = staged_history.find(id)->second;
            if (applied_at < event.effective_at) {
                return Outcome::failure(LedgerError::FeePostingTimeMismatch);
            }
            const auto prior = order_lifecycle_fee_history_.find(id);
            if (prior != order_lifecycle_fee_history_.end()) {
                if (prior->second.effective_at != event.effective_at ||
                    !std::ranges::equal(prior->second.fees, event.fees, same_fee)) {
                    return Outcome::failure(LedgerError::ConflictingOrderLifecycleFeeEvent);
                }
                ++already_applied;
            }
        }
        if (already_applied != 0) {
            return already_applied == event_order.size()
                           ? Outcome::success(OrderLifecycleFeePostingStatus::AlreadyApplied)
                           : Outcome::failure(LedgerError::ConflictingOrderLifecycleFeeEvent);
        }

        struct StagedCash {
            CurrencyId currency;
            CashBalance balance;
        };
        std::vector<StagedCash> staged_cash;
        std::size_t total_fees = 0;
        for (const auto &id : event_order) {
            const auto &event = staged_history.find(id)->second;
            if (event.fees.size() > std::numeric_limits<std::size_t>::max() - total_fees) {
                throw std::length_error("lifecycle fee batch exceeds addressable size");
            }
            total_fees += event.fees.size();
        }
        staged_cash.reserve(total_fees);
        for (const auto &id : event_order) {
            const auto &event = staged_history.find(id)->second;
            const auto *submission_id = std::get_if<OrderSubmissionId>(&id.source);
            for (const auto &fee : event.fees) {
                if (fee.posting_time < event.effective_at) {
                    return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                }
                const auto fee_order = fee.order_id();
                const auto fee_submission = fee.submission_id();
                const bool valid_attribution = id.order_id
                                                       ? fee_order == id.order_id && !fee_submission
                                                       : !fee_order && (submission_id != nullptr) && fee_submission == *submission_id;
                if (!valid_attribution) {
                    return Outcome::failure(LedgerError::FeeAttributionMismatch);
                }
                if (fee.posting_time > applied_at) {
                    continue;
                }
                auto staged = std::ranges::find(staged_cash, fee.amount.currency_id(), &StagedCash::currency);
                if (staged == staged_cash.end()) {
                    const auto balance = cash_.find(fee.amount.currency_id());
                    if (balance == cash_.end()) {
                        return Outcome::failure(LedgerError::CashBalanceMissing);
                    }
                    staged_cash.push_back({fee.amount.currency_id(), balance->second});
                    staged = std::prev(staged_cash.end());
                }
                if (const auto applied = staged->balance.apply_fee(fee); !applied) {
                    return Outcome::failure(applied.error());
                }
            }
        }

        order_lifecycle_fee_history_.merge(staged_history);
        for (const auto &staged : staged_cash) {
            cash_.find(staged.currency)->second = staged.balance;
        }
        if (finalize != nullptr) {
            finalize(finalize_context);
        }
        return Outcome::success(OrderLifecycleFeePostingStatus::Applied);
    }

    Result<TradePostingStatus, TradePostingError> PortfolioLedger::apply_trade(
            const Fill &fill, const CashPosting &posting) {
        return apply_trade_transaction(fill, posting, {}, {}, false);
    }

    Result<TradePostingStatus, TradePostingError> PortfolioLedger::apply_trade_with_fees(
            const Fill &fill, const CashPosting &posting, const std::span<const FeePosting> fees) {
        return apply_trade_transaction(fill, posting,
                                       std::vector<FeePosting>{fees.begin(), fees.end()}, {}, true);
    }

    Result<TradePostingStatus, TradePostingError> PortfolioLedger::apply_trade_transaction(
            const Fill &fill, const CashPosting &posting, std::vector<FeePosting> fees,
            std::vector<OrderLifecycleFeePostingBatch> lifecycle_fees,
            const bool require_execution_time, void (*finalize)(const void *) noexcept,
            const void *finalize_context) {
        using Outcome = Result<TradePostingStatus, TradePostingError>;
        if (std::this_thread::get_id() != owner_) {
            return Outcome::failure(LedgerError::WrongThread);
        }
        if (mutation_active_) {
            return Outcome::failure(LedgerError::MutationInProgress);
        }
        const MutationGuard guard{mutation_active_};
        const auto execution_id = fill.execution_id();
        const auto prior = trades_.lower_bound(execution_id);
        if (prior != trades_.end() && prior->first == execution_id) {
            if (prior->second.fill != fill || !same_posting(prior->second.posting, posting) ||
                !std::ranges::equal(prior->second.fees, fees, same_fee) ||
                prior->second.lifecycle_fee_ids.size() != lifecycle_fees.size()) {
                return Outcome::failure(LedgerError::ConflictingExecution);
            }
            for (std::size_t index = 0; index < lifecycle_fees.size(); ++index) {
                const auto &incoming = lifecycle_fees[index];
                if (prior->second.lifecycle_fee_ids[index] != incoming.id) {
                    return Outcome::failure(LedgerError::ConflictingExecution);
                }
                const auto history = order_lifecycle_fee_history_.find(incoming.id);
                if (history == order_lifecycle_fee_history_.end() ||
                    history->second.effective_at != incoming.effective_at ||
                    !std::ranges::equal(history->second.fees, incoming.fees, same_fee)) {
                    return Outcome::failure(LedgerError::ConflictingExecution);
                }
            }
            if (finalize != nullptr) {
                finalize(finalize_context);
            }
            return Outcome::success(TradePostingStatus::AlreadyApplied);
        }
        const auto *const source = std::get_if<ExecutionId>(&posting.source);
        if ((source == nullptr) || *source != execution_id) {
            return Outcome::failure(LedgerError::CashSourceMismatch);
        }
        if (posting.posting_time < fill.executed_at()) {
            return Outcome::failure(LedgerError::CashBeforeExecution);
        }
        if (require_execution_time && posting.posting_time != fill.executed_at()) {
            return Outcome::failure(LedgerError::CashPostingTimeMismatch);
        }
        if (std::ranges::any_of(fees, [&](const FeePosting &fee) {
                return fee.order_id() != fill.order_id() || fee.submission_id().has_value();
            })) {
            return Outcome::failure(LedgerError::FeeOrderMismatch);
        }
        if (require_execution_time && std::ranges::any_of(fees, [&](const FeePosting &fee) {
                return fee.posting_time != fill.executed_at();
            })) {
            return Outcome::failure(LedgerError::FeePostingTimeMismatch);
        }

        std::map<OrderLifecycleFeeEventId, PostedOrderLifecycleFees> staged_lifecycle_history;
        std::vector<OrderLifecycleFeeEventId> lifecycle_fee_ids;
        lifecycle_fee_ids.reserve(lifecycle_fees.size());
        for (auto &event : lifecycle_fees) {
            if (event.effective_at > fill.executed_at()) {
                return Outcome::failure(LedgerError::FeePostingTimeMismatch);
            }
            if (order_lifecycle_fee_history_.contains(event.id)) {
                return Outcome::failure(LedgerError::ConflictingOrderLifecycleFeeEvent);
            }
            const auto [entry, inserted] = staged_lifecycle_history.emplace(event.id,
                                                                            PostedOrderLifecycleFees{.effective_at = event.effective_at,
                                                                                                     .fees = std::move(event.fees)});
            static_cast<void>(entry);
            if (!inserted) {
                return Outcome::failure(LedgerError::ConflictingOrderLifecycleFeeEvent);
            }
            lifecycle_fee_ids.push_back(event.id);
        }
        for (const auto &id : lifecycle_fee_ids) {
            const auto &event = staged_lifecycle_history.find(id)->second;
            const auto *submission_id = std::get_if<OrderSubmissionId>(&id.source);
            for (const auto &fee : event.fees) {
                const auto fee_order = fee.order_id();
                const auto fee_submission = fee.submission_id();
                const bool valid_attribution = id.order_id
                                                       ? fee_order == id.order_id && !fee_submission
                                                       : !fee_order && (submission_id != nullptr) && fee_submission == *submission_id;
                if (!valid_attribution) {
                    return Outcome::failure(LedgerError::FeeAttributionMismatch);
                }
                if (fee.posting_time < event.effective_at) {
                    return Outcome::failure(LedgerError::FeePostingTimeMismatch);
                }
            }
        }

        struct StagedCash {
            CurrencyId currency;
            CashBalance balance;
        };
        std::optional<StagedCash> primary_cash;
        std::vector<StagedCash> additional_cash;
        const auto find_staged = [&](const CurrencyId currency) -> CashBalance * {
            if (primary_cash && primary_cash->currency == currency) {
                return &primary_cash->balance;
            }
            for (auto &staged : additional_cash) {
                if (staged.currency == currency) {
                    return &staged.balance;
                }
            }
            return nullptr;
        };
        const auto stage_cash = [&]<typename Apply>(const Money amount, const Apply &apply) -> std::optional<CashBalanceError> {
            auto *balance = find_staged(amount.currency_id());
            if (balance == nullptr) {
                const auto existing = cash_.find(amount.currency_id());
                if (existing == cash_.end()) {
                    return CashBalanceError::CurrencyMismatch;
                }
                if (!primary_cash) {
                    primary_cash.emplace(StagedCash{.currency = amount.currency_id(), .balance = existing->second});
                    balance = &primary_cash->balance;
                } else {
                    additional_cash.push_back(StagedCash{.currency = amount.currency_id(), .balance = existing->second});
                    balance = &additional_cash.back().balance;
                }
            }
            const auto result = apply(*balance);
            if (!result) {
                return result.error();
            }
            return std::nullopt;
        };
        if (const auto error = stage_cash(posting.amount, [&](CashBalance &balance) {
                return balance.apply_posting(posting);
            })) {
            if (cash_.contains(posting.amount.currency_id())) {
                return Outcome::failure(*error);
            }
            return Outcome::failure(LedgerError::CashBalanceMissing);
        }
        for (const auto &fee : fees) {
            if (const auto error = stage_cash(fee.amount, [&](CashBalance &balance) {
                    return balance.apply_fee(fee);
                })) {
                if (cash_.contains(fee.amount.currency_id())) {
                    return Outcome::failure(*error);
                }
                return Outcome::failure(LedgerError::CashBalanceMissing);
            }
        }
        for (const auto &id : lifecycle_fee_ids) {
            const auto &event = staged_lifecycle_history.find(id)->second;
            for (const auto &fee : event.fees) {
                if (fee.posting_time > fill.executed_at()) {
                    continue;
                }
                if (const auto error = stage_cash(fee.amount, [&](CashBalance &balance) {
                        return balance.apply_fee(fee);
                    })) {
                    if (cash_.contains(fee.amount.currency_id())) {
                        return Outcome::failure(*error);
                    }
                    return Outcome::failure(LedgerError::CashBalanceMissing);
                }
            }
        }
        const auto instrument_id = fill.instrument_id();
        const auto existing_position = positions_.lower_bound(instrument_id);
        const bool has_position = existing_position != positions_.end() &&
                                  existing_position->first == instrument_id;
        Position updated_position = has_position ? existing_position->second : Position{instrument_id};
        if (const auto result = updated_position.apply_fill(fill); !result) {
            return Outcome::failure(result.error());
        }
        if (accounting_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
            return Outcome::failure(LedgerError::AccountingSequenceExhausted);
        }
        if (!reserve_append(position_transitions_, 1)) {
            return Outcome::failure(LedgerError::PositionHistoryCapacityExceeded);
        }
        const auto next_accounting_sequence = accounting_sequence_ + 1;
        const auto before_position = has_position ? existing_position->second : Position{instrument_id};
        auto transition = PositionAccountingTransition{
                .accounting_sequence = next_accounting_sequence,
                .before = before_position,
                .after = updated_position,
                .effective_at = fill.executed_at(),
                .applied_at = posting.posting_time,
                .instrument_id = instrument_id,
                .source_kind = PositionAccountingSourceKind::Execution};

        const auto trade = trades_.emplace_hint(prior, execution_id,
                                                PostedTrade{.fill = fill,
                                                            .posting = posting,
                                                            .fees = std::move(fees),
                                                            .lifecycle_fee_ids = std::move(lifecycle_fee_ids),
                                                            .accounting_sequence = next_accounting_sequence});
        if (has_position) {
            existing_position->second = updated_position;
        } else {
            try {
                positions_.emplace_hint(existing_position, instrument_id, updated_position);
            } catch (...) {
                trades_.erase(trade);
                throw;
            }
        }
        order_lifecycle_fee_history_.merge(staged_lifecycle_history);
        if (primary_cash) {
            cash_.find(primary_cash->currency)->second = primary_cash->balance;
        }
        for (const auto &staged : additional_cash) {
            cash_.find(staged.currency)->second = staged.balance;
        }
        position_transitions_.push_back(transition);
        accounting_sequence_ = next_accounting_sequence;
        if (finalize != nullptr) {
            finalize(finalize_context);
        }
        return Outcome::success(TradePostingStatus::Applied);
    }

} // namespace orvyquant
