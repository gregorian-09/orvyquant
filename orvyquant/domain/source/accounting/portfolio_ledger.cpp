#include "orvyquant/domain/headers/accounting/portfolio_ledger.hpp"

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

    Result<TradePostingStatus, TradePostingError> PortfolioLedger::apply_trade(
        const Fill& fill, const CashPosting& posting) {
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
            return prior->second.fill == fill && same_posting(prior->second.posting, posting)
                ? Outcome::success(TradePostingStatus::AlreadyApplied)
                : Outcome::failure(LedgerError::ConflictingExecution);
        }
        const auto source = std::get_if<ExecutionId>(&posting.source);
        if (!source || *source != execution_id) {
            return Outcome::failure(LedgerError::CashSourceMismatch);
        }
        if (posting.posting_time < fill.executed_at()) {
            return Outcome::failure(LedgerError::CashBeforeExecution);
        }
        const auto cash_entry = cash_.find(posting.amount.currency_id());
        if (cash_entry == cash_.end()) {
            return Outcome::failure(LedgerError::CashBalanceMissing);
        }

        auto updated_cash = cash_entry->second;
        if (const auto result = updated_cash.apply_posting(posting); !result) {
            return Outcome::failure(result.error());
        }
        const auto instrument_id = fill.instrument_id();
        const auto existing_position = positions_.lower_bound(instrument_id);
        const bool has_position = existing_position != positions_.end() &&
                                  existing_position->first == instrument_id;
        Position updated_position = has_position ? existing_position->second : Position{instrument_id};
        if (const auto result = updated_position.apply_fill(fill); !result) {
            return Outcome::failure(result.error());
        }

        const auto trade = trades_.emplace_hint(prior, execution_id, PostedTrade{fill, posting});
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
        cash_entry->second = updated_cash;
        return Outcome::success(TradePostingStatus::Applied);
    }

}  // namespace orvyquant
