#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"

#include <algorithm>
#include <ranges>

namespace orvyquant {

    namespace {

        class MutationGuard {
        public:
            explicit MutationGuard(bool& active) noexcept : active_{active} {
                active_ = true;
            }

            MutationGuard(const MutationGuard&) = delete;
            MutationGuard& operator=(const MutationGuard&) = delete;

            ~MutationGuard() {
                active_ = false;
            }

        private:
            bool& active_;
        };

        bool same_posting(const CashPosting& left, const CashPosting& right) noexcept {
            return left.source == right.source && left.posting_time == right.posting_time &&
                   left.amount.currency_id() == right.amount.currency_id() &&
                   left.amount.decimal_places() == right.amount.decimal_places() &&
                   left.amount.scaled_units() == right.amount.scaled_units();
        }

        bool same_fee(const FeePosting& left, const FeePosting& right) noexcept {
            return left.amount.currency_id() == right.amount.currency_id() &&
                   left.amount.decimal_places() == right.amount.decimal_places() &&
                   left.amount.scaled_units() == right.amount.scaled_units() &&
                   left.posting_time == right.posting_time && left.order_id == right.order_id &&
                   left.category_id == right.category_id;
        }

    }  // namespace

    bool PortfolioLedger::open_cash_balance(const Money opening) {
        if (std::this_thread::get_id() != owner_ || mutation_active_) {
            return false;
        }
        const MutationGuard guard{mutation_active_};
        return cash_.try_emplace(opening.currency_id(), opening).second;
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

    Result<void, TradePostingError> PortfolioLedger::apply_fee(const FeePosting& fee) noexcept {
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

    Result<TradePostingStatus, TradePostingError> PortfolioLedger::apply_trade(
        const Fill& fill, const CashPosting& posting) {
        return apply_trade_transaction(fill, posting, {}, false);
    }

    Result<TradePostingStatus, TradePostingError> PortfolioLedger::apply_trade_with_fees(
        const Fill& fill, const CashPosting& posting, const std::span<const FeePosting> fees) {
        return apply_trade_transaction(fill, posting,
            std::vector<FeePosting>{fees.begin(), fees.end()}, true);
    }

    Result<TradePostingStatus, TradePostingError> PortfolioLedger::apply_trade_transaction(
        const Fill& fill, const CashPosting& posting, std::vector<FeePosting> fees,
        const bool require_execution_time, void (*finalize)(const void*) noexcept,
        const void* finalize_context) {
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
                !std::ranges::equal(prior->second.fees, fees, same_fee)) {
                return Outcome::failure(LedgerError::ConflictingExecution);
            }
            if (finalize) {
                finalize(finalize_context);
            }
            return Outcome::success(TradePostingStatus::AlreadyApplied);
        }
        const auto source = std::get_if<ExecutionId>(&posting.source);
        if (!source || *source != execution_id) {
            return Outcome::failure(LedgerError::CashSourceMismatch);
        }
        if (posting.posting_time < fill.executed_at()) {
            return Outcome::failure(LedgerError::CashBeforeExecution);
        }
        if (require_execution_time && posting.posting_time != fill.executed_at()) {
            return Outcome::failure(LedgerError::CashPostingTimeMismatch);
        }
        if (std::ranges::any_of(fees, [&](const FeePosting& fee) {
                return fee.order_id != fill.order_id();
            })) {
            return Outcome::failure(LedgerError::FeeOrderMismatch);
        }
        if (require_execution_time && std::ranges::any_of(fees, [&](const FeePosting& fee) {
                return fee.posting_time != fill.executed_at();
            })) {
            return Outcome::failure(LedgerError::FeePostingTimeMismatch);
        }

        struct StagedCash {
            CurrencyId currency;
            CashBalance balance;
        };
        std::optional<StagedCash> primary_cash;
        std::vector<StagedCash> additional_cash;
        const auto find_staged = [&](const CurrencyId currency) -> CashBalance* {
            if (primary_cash && primary_cash->currency == currency) {
                return &primary_cash->balance;
            }
            for (auto& staged : additional_cash) {
                if (staged.currency == currency) {
                    return &staged.balance;
                }
            }
            return nullptr;
        };
        const auto stage_cash = [&](const Money amount, const auto& apply) ->
            std::optional<CashBalanceError> {
            auto* balance = find_staged(amount.currency_id());
            if (balance == nullptr) {
                const auto existing = cash_.find(amount.currency_id());
                if (existing == cash_.end()) {
                    return CashBalanceError::CurrencyMismatch;
                }
                if (!primary_cash) {
                    primary_cash.emplace(StagedCash{amount.currency_id(), existing->second});
                    balance = &primary_cash->balance;
                } else {
                    additional_cash.push_back(StagedCash{amount.currency_id(), existing->second});
                    balance = &additional_cash.back().balance;
                }
            }
            const auto result = apply(*balance);
            if (!result) {
                return result.error();
            }
            return std::nullopt;
        };
        if (const auto error = stage_cash(posting.amount, [&](CashBalance& balance) {
                return balance.apply_posting(posting);
            })) {
            if (cash_.contains(posting.amount.currency_id())) {
                return Outcome::failure(*error);
            }
            return Outcome::failure(LedgerError::CashBalanceMissing);
        }
        for (const auto& fee : fees) {
            if (const auto error = stage_cash(fee.amount, [&](CashBalance& balance) {
                    return balance.apply_fee(fee);
                })) {
                if (cash_.contains(fee.amount.currency_id())) {
                    return Outcome::failure(*error);
                }
                return Outcome::failure(LedgerError::CashBalanceMissing);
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

        const auto trade = trades_.emplace_hint(prior, execution_id,
            PostedTrade{.fill = fill, .posting = posting, .fees = std::move(fees)});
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
        if (primary_cash) {
            cash_.find(primary_cash->currency)->second = primary_cash->balance;
        }
        for (const auto& staged : additional_cash) {
            cash_.find(staged.currency)->second = staged.balance;
        }
        if (finalize) {
            finalize(finalize_context);
        }
        return Outcome::success(TradePostingStatus::Applied);
    }

}  // namespace orvyquant
