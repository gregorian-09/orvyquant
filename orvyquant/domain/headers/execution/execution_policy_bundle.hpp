#ifndef ORVYQUANT_DOMAIN_EXECUTION_POLICY_BUNDLE_HPP
#define ORVYQUANT_DOMAIN_EXECUTION_POLICY_BUNDLE_HPP

#include "orvyquant/domain/headers/replay/replay_event.hpp"
#include "orvyquant/domain/headers/orders/working_order.hpp"

#include <chrono>
#include <concepts>
#include <functional>
#include <utility>

namespace orvyquant {

    /**
     * @brief Borrows an execution model and a separate stop-trigger model for one run.
     *
     * The execution model continues to own fill price, quantity, and liquidity
     * behavior. The trigger model owns only the conditional observation rule
     * and its staged per-order state. Both objects must outlive the replay call.
     */
    template <typename Execution, typename Trigger>
    class ExecutionPolicyBundle {
    public:
        constexpr ExecutionPolicyBundle(Execution &execution, Trigger &trigger) noexcept
            : execution_{execution}, trigger_{trigger} {}

        ExecutionPolicyBundle(const ExecutionPolicyBundle &) = delete;
        ExecutionPolicyBundle &operator=(const ExecutionPolicyBundle &) = delete;
        ExecutionPolicyBundle(ExecutionPolicyBundle &&) = delete;
        ExecutionPolicyBundle &operator=(ExecutionPolicyBundle &&) = delete;
        ~ExecutionPolicyBundle() = default;

        [[nodiscard]] bool supports_time_in_force(const OrderRequest &request) const noexcept
            requires requires(const Execution &execution) {
                { execution.supports_time_in_force(request) } noexcept -> std::same_as<bool>;
            }
        {
            return execution_.supports_time_in_force(request);
        }

        [[nodiscard]] bool execution_attempt(const ReplayEvent &event, const WorkingOrder &order,
                                             const MarketTimestamp accepted_at, const OrderAcceptanceCutoff cutoff) const noexcept
            requires requires(const Execution &execution) {
                { execution.execution_attempt(event, order, accepted_at, cutoff) } noexcept
                  -> std::same_as<bool>;
            }
        {
            return execution_.execution_attempt(event, order, accepted_at, cutoff);
        }

        /// Returns the separately configured stop-trigger model.
        [[nodiscard]] Trigger &stop_trigger_policy() const noexcept { return trigger_; }

        template <typename... Args>
            requires requires(Execution &execution, Args &&...args) {
                std::invoke(execution, std::forward<Args>(args)...);
            }
        decltype(auto) operator()(Args &&...args) noexcept(noexcept(std::invoke(execution_, std::forward<Args>(args)...))) {
            return std::invoke(execution_, std::forward<Args>(args)...);
        }

        template <typename... Args>
            requires requires(Execution &execution, Args &&...args) {
                execution.on_order_arrival(std::forward<Args>(args)...);
            }
        decltype(auto) on_order_arrival(Args &&...args) noexcept(noexcept(execution_.on_order_arrival(std::forward<Args>(args)...))) {
            return execution_.on_order_arrival(std::forward<Args>(args)...);
        }

        template <typename Event>
            requires requires(Execution &execution, const Event &event) {
                { execution.begin_event(event) } noexcept;
            }
        void begin_event(const Event &event) noexcept { execution_.begin_event(event); }

        template <typename Print, typename Timestamp>
            requires requires(Execution &execution, const Print &print, Timestamp at) {
                { execution.begin_trade_print(print, at) } noexcept;
            }
        void begin_trade_print(const Print &print, const Timestamp at) noexcept {
            execution_.begin_trade_print(print, at);
        }

        /// Ends any observation borrow held by the wrapped execution model.
        void end_event() noexcept {
            if constexpr (requires { { execution_.end_event() } noexcept; }) {
                execution_.end_event();
            }
        }

        template <typename Fill>
            requires requires(Execution &execution, const Fill &fill) {
                execution.on_fill_applied(fill);
            }
        decltype(auto) on_fill_applied(const Fill &fill) noexcept(noexcept(execution_.on_fill_applied(fill))) {
            return execution_.on_fill_applied(fill);
        }

        [[nodiscard]] bool can_match_more_orders() const noexcept
            requires requires(const Execution &execution) {
                { execution.can_match_more_orders() } noexcept -> std::same_as<bool>;
            }
        {
            return execution_.can_match_more_orders();
        }

        [[nodiscard]] std::chrono::nanoseconds maximum_quote_age() const noexcept
            requires requires(const Execution &execution) {
                { execution.maximum_quote_age() } noexcept -> std::same_as<std::chrono::nanoseconds>;
            }
        {
            return execution_.maximum_quote_age();
        }

        /// Acquires exclusive run use from both models when they expose a guard.
        [[nodiscard]] bool try_begin_replay() noexcept {
            if (active_) {
                return false;
            }
            if constexpr (has_replay_guard<Execution>()) {
                if (!execution_.try_begin_replay()) {
                    return false;
                }
                execution_active_ = true;
            }
            if constexpr (has_replay_guard<Trigger>()) {
                if (!trigger_.try_begin_replay()) {
                    release_execution();
                    return false;
                }
                trigger_active_ = true;
            }
            active_ = true;
            return true;
        }

        /// Releases successfully acquired run guards.
        void end_replay() noexcept {
            if (!active_) {
                return;
            }
            if constexpr (has_replay_guard<Trigger>()) {
                if (trigger_active_) {
                    trigger_.end_replay();
                    trigger_active_ = false;
                }
            }
            release_execution();
            active_ = false;
        }

    private:
        template <typename Model>
        static consteval bool has_replay_guard() {
            return requires(Model &model) {
                { model.try_begin_replay() } noexcept -> std::same_as<bool>;
                { model.end_replay() } noexcept -> std::same_as<void>;
            };
        }

        void release_execution() noexcept {
            if constexpr (has_replay_guard<Execution>()) {
                if (execution_active_) {
                    execution_.end_replay();
                    execution_active_ = false;
                }
            }
        }

        Execution &execution_;
        Trigger &trigger_;
        bool execution_active_{};
        bool trigger_active_{};
        bool active_{};
    };

    /// Creates a run-scoped bundle without taking ownership of either model.
    template <typename Execution, typename Trigger>
    [[nodiscard]] constexpr auto with_stop_trigger_policy(Execution &execution, Trigger &trigger) noexcept {
        return ExecutionPolicyBundle<Execution, Trigger>{execution, trigger};
    }

} // namespace orvyquant

#endif
