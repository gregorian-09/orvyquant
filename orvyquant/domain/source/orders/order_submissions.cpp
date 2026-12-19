#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <algorithm>

namespace orvyquant {

    std::optional<OrderUpdate> OrderSubmissions::order_update(
            const OrderSubmissionId id, const MarketTimestamp effective_at) const noexcept {
        const auto entry = submissions_.find(id);
        if (entry == submissions_.end() || active_key_ == id) {
            return std::nullopt;
        }
        const auto &submission = entry->second;
        if (submission.order_id.has_value()) {
            const auto index = order_index(submission.order_id.value());
            if (!index.has_value()) {
                return std::nullopt;
            }
            return OrderUpdate::from_order(id, orders_[index.value()], effective_at);
        }
        return OrderUpdate::rejected(id, submission.request.instrument_id(), effective_at);
    }

    Result<FillApplication, ApplyFillError> OrderSubmissions::apply_fill(const Fill &fill) {
        using Outcome = Result<FillApplication, ApplyFillError>;
        auto prepared = prepare_fill(fill);
        if (!prepared) {
            return Outcome::failure(prepared.error());
        }
        const auto application = prepared.value().application();
        if (application == FillApplication::Applied) {
            prepared.value().commit();
        }
        return Outcome::success(application);
    }

    Result<OrderSubmissions::PreparedFill, ApplyFillError> OrderSubmissions::prepare_fill(
            const Fill &fill, const bool cancel_remainder, const OrderClosureReason remainder_reason,
            const std::span<const OrderId> cancel_orders, const OrderClosureReason sibling_reason,
            const std::span<const OrderId> activate_orders,
            const std::optional<OrderId> additional_cancel_order,
            const std::span<const OrderId> resize_orders,
            const std::optional<Quantity> resized_open_quantity) {
        using Outcome = Result<PreparedFill, ApplyFillError>;
        if (active_key_ || fill_active_) {
            return Outcome::failure(ApplyFillError::AdmissionInProgress);
        }
        const auto prior = executions_.find(fill.execution_id());
        if (prior != executions_.end()) {
            if (prior->second != fill) {
                return Outcome::failure(ApplyFillError::ConflictingExecution);
            }
            const auto index = order_index(fill.order_id());
            if (!index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            const auto &current = orders_[*index];
            return Outcome::success(PreparedFill{nullptr, *index, fill.execution_id(),
                                                 FillApplication::AlreadyApplied, current, current});
        }
        const auto index = order_index(fill.order_id());
        if (!index) {
            return Outcome::failure(ApplyFillError::UnknownOrder);
        }

        const auto before = orders_[*index];
        const auto cutoff = instrument_cutoffs_.find(before.request().instrument_id());
        if (cutoff != instrument_cutoffs_.end() && fill.executed_at() >= cutoff->second) {
            return Outcome::failure(ApplyFillError::InstrumentClosed);
        }
        auto updated = before;
        const auto applied = updated.apply_fill(fill);
        if (!applied) {
            return Outcome::failure(applied.error());
        }
        std::vector<std::pair<std::size_t, WorkingOrder>> additional_updates;
        std::vector<OrderUpdate> closure_reports;
        if (cancel_remainder && !is_terminal(updated.status())) {
            static_cast<void>(updated.cancel(remainder_reason));
            closure_reports.push_back(OrderUpdate::from_order(
                    order_submission_ids_[*index], updated, fill.executed_at()));
        }
        const auto extra_cancel = additional_cancel_order ? std::size_t{1} : std::size_t{0};
        if (cancel_orders.size() > additional_updates.max_size() - additional_updates.size() ||
            activate_orders.size() > additional_updates.max_size() - additional_updates.size() - cancel_orders.size() ||
            extra_cancel > additional_updates.max_size() - additional_updates.size() -
                                   cancel_orders.size() - activate_orders.size() ||
            resize_orders.size() > additional_updates.max_size() - additional_updates.size() -
                                           cancel_orders.size() - activate_orders.size() - extra_cancel ||
            cancel_orders.size() > closure_reports.max_size() - closure_reports.size() ||
            activate_orders.size() > closure_reports.max_size() - closure_reports.size() - cancel_orders.size() ||
            extra_cancel > closure_reports.max_size() - closure_reports.size() -
                                   cancel_orders.size() - activate_orders.size() ||
            resize_orders.size() > closure_reports.max_size() - closure_reports.size() -
                                           cancel_orders.size() - activate_orders.size() - extra_cancel) {
            return Outcome::failure(ApplyFillError::AdmissionInProgress);
        }
        additional_updates.reserve(cancel_orders.size() + activate_orders.size() + extra_cancel +
                                   resize_orders.size());
        closure_reports.reserve(closure_reports.size() + cancel_orders.size() +
                                activate_orders.size() + extra_cancel + resize_orders.size());
        for (const auto cancel_id : cancel_orders) {
            if (cancel_id == fill.order_id()) {
                continue;
            }
            const auto cancel_index = order_index(cancel_id);
            if (!cancel_index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            if (std::ranges::any_of(additional_updates, [cancel_index](const auto &item) {
                    return item.first == *cancel_index;
                })) {
                continue;
            }
            auto canceled = orders_[*cancel_index];
            if (is_terminal(canceled.status())) {
                continue;
            }
            if (!canceled.cancel(sibling_reason)) {
                continue;
            }
            additional_updates.emplace_back(*cancel_index, canceled);
            closure_reports.push_back(OrderUpdate::from_order(
                    order_submission_ids_[*cancel_index], canceled, fill.executed_at()));
        }
        if (additional_cancel_order && *additional_cancel_order != fill.order_id()) {
            const auto cancel_index = order_index(*additional_cancel_order);
            if (!cancel_index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            if (!std::ranges::any_of(additional_updates, [cancel_index](const auto &item) {
                    return item.first == *cancel_index;
                })) {
                auto canceled = orders_[*cancel_index];
                if (!is_terminal(canceled.status()) && canceled.cancel(sibling_reason)) {
                    additional_updates.emplace_back(*cancel_index, canceled);
                    closure_reports.push_back(OrderUpdate::from_order(
                            order_submission_ids_[*cancel_index], canceled, fill.executed_at()));
                }
            }
        }
        for (const auto activate_id : activate_orders) {
            const auto activate_index = order_index(activate_id);
            if (!activate_index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            if (std::ranges::any_of(additional_updates, [activate_index](const auto &item) {
                    return item.first == *activate_index;
                }) ||
                activate_id == fill.order_id()) {
                continue;
            }
            auto activated = orders_[*activate_index];
            if (is_terminal(activated.status())) {
                continue;
            }
            if (!activated.activate_contingent()) {
                return Outcome::failure(ApplyFillError::OrderNotActive);
            }
            if (resized_open_quantity && !activated.resize_open_quantity(*resized_open_quantity)) {
                return Outcome::failure(ApplyFillError::ExcessQuantity);
            }
            additional_updates.emplace_back(*activate_index, activated);
            closure_reports.push_back(OrderUpdate::from_order(
                    order_submission_ids_[*activate_index], activated, fill.executed_at()));
        }
        for (const auto resize_id : resize_orders) {
            const auto resize_index = order_index(resize_id);
            if (!resize_index) {
                return Outcome::failure(ApplyFillError::UnknownOrder);
            }
            if (std::ranges::any_of(additional_updates, [resize_index](const auto &item) {
                    return item.first == *resize_index;
                }) ||
                resize_id == fill.order_id()) {
                continue;
            }
            auto resized = orders_[*resize_index];
            if (is_terminal(resized.status())) {
                continue;
            }
            if (!resized_open_quantity || !resized.resize_open_quantity(*resized_open_quantity)) {
                return Outcome::failure(ApplyFillError::ExcessQuantity);
            }
            additional_updates.emplace_back(*resize_index, resized);
            closure_reports.push_back(OrderUpdate::from_order(
                    order_submission_ids_[*resize_index], resized, fill.executed_at()));
        }
        fill_active_ = true;
        try {
            const auto [entry, inserted] = executions_.emplace(fill.execution_id(), fill);
            (void)entry;
            if (!inserted) {
                fill_active_ = false;
                return Outcome::failure(ApplyFillError::ConflictingExecution);
            }
        } catch (...) {
            fill_active_ = false;
            throw;
        }
        return Outcome::success(PreparedFill{this, *index, fill.execution_id(),
                                             FillApplication::Applied, before, updated, std::move(additional_updates),
                                             std::move(closure_reports)});
    }

} // namespace orvyquant
