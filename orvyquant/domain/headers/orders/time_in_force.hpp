#ifndef ORVYQUANT_DOMAIN_TIME_IN_FORCE_HPP
#define ORVYQUANT_DOMAIN_TIME_IN_FORCE_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Controls order validity independently of its price instruction.
    enum class TimeInForce : std::uint8_t {
        Unresolved,
        GoodTillCanceled,
        GoodTillDate,
        Day,
        ImmediateOrCancel,
        FillOrKill,
    };

    /// Returns whether an order is canceled after its first eligible execution attempt.
    [[nodiscard]] constexpr bool is_one_shot(const TimeInForce value) noexcept {
        return value == TimeInForce::ImmediateOrCancel || value == TimeInForce::FillOrKill;
    }

    /**
     * @brief Resolved validity instruction for one order request.
     *
     * GTD carries an absolute simulated expiry time. DAY carries no timestamp;
     * replay resolves it from the selected instrument session calendar. The
     * default is the explicit generic GTC behavior. `unresolved()` is available
     * for adapters that require a run-level default and is rejected if replay
     * cannot resolve it.
     */
    class OrderValidity {
    public:
        constexpr OrderValidity() noexcept = default;

        [[nodiscard]] static constexpr OrderValidity unresolved() noexcept {
            return OrderValidity{TimeInForce::Unresolved, {}};
        }

        [[nodiscard]] static constexpr OrderValidity good_till_canceled() noexcept {
            return OrderValidity{TimeInForce::GoodTillCanceled, {}};
        }

        [[nodiscard]] static constexpr OrderValidity good_till_date(
                const MarketTimestamp expires_at) noexcept {
            return OrderValidity{TimeInForce::GoodTillDate, expires_at};
        }

        [[nodiscard]] static constexpr OrderValidity day() noexcept {
            return OrderValidity{TimeInForce::Day, {}};
        }

        [[nodiscard]] static constexpr OrderValidity immediate_or_cancel() noexcept {
            return OrderValidity{TimeInForce::ImmediateOrCancel, {}};
        }

        [[nodiscard]] static constexpr OrderValidity fill_or_kill() noexcept {
            return OrderValidity{TimeInForce::FillOrKill, {}};
        }

        [[nodiscard]] constexpr TimeInForce time_in_force() const noexcept { return time_in_force_; }

        /// Returns the absolute deadline for GTD and empty for other instructions.
        [[nodiscard]] constexpr std::optional<MarketTimestamp> expires_at() const noexcept {
            return time_in_force_ == TimeInForce::GoodTillDate
                           ? std::optional{expires_at_}
                           : std::nullopt;
        }

        [[nodiscard]] constexpr bool is_well_formed() const noexcept {
            switch (time_in_force_) {
            case TimeInForce::Unresolved:
            case TimeInForce::GoodTillCanceled:
            case TimeInForce::Day:
            case TimeInForce::ImmediateOrCancel:
            case TimeInForce::FillOrKill:
                return expires_at_ == MarketTimestamp{};
            case TimeInForce::GoodTillDate:
                return true;
            }
            return false;
        }

        friend constexpr bool operator==(const OrderValidity &, const OrderValidity &) noexcept = default;

    private:
        constexpr OrderValidity(const TimeInForce time_in_force, const MarketTimestamp expires_at) noexcept
            : expires_at_{expires_at}, time_in_force_{time_in_force} {}

        MarketTimestamp expires_at_;
        TimeInForce time_in_force_{TimeInForce::GoodTillCanceled};
    };

    static_assert(sizeof(TimeInForce) == 1);
    static_assert(sizeof(OrderValidity) <= 16);
    static_assert(std::is_trivially_copyable_v<OrderValidity>);

} // namespace orvyquant

#endif
