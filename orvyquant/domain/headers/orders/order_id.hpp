#ifndef ORVYQUANT_DOMAIN_ORDER_ID_HPP
#define ORVYQUANT_DOMAIN_ORDER_ID_HPP

#include <cstdint>
#include <type_traits>

namespace orvyquant {

    /// Identifies an order within a single simulation run.
    enum class OrderId : std::uint64_t {};

    /// Captures which IDs a single order registry had issued at a point in replay.
    class OrderAcceptanceCutoff {
    public:
        /// Tests whether the same registry had already accepted this order ID.
        [[nodiscard]] constexpr bool includes(const OrderId id) const noexcept {
            return id != OrderId{} && id <= last_accepted_;
        }

    private:
        friend class OrderSubmissions;

        explicit constexpr OrderAcceptanceCutoff(const OrderId last_accepted) noexcept
            : last_accepted_{last_accepted} {}

        OrderId last_accepted_;
    };

    static_assert(sizeof(OrderAcceptanceCutoff) == sizeof(OrderId));
    static_assert(std::is_trivially_copyable_v<OrderAcceptanceCutoff>);

}  // namespace orvyquant

#endif
