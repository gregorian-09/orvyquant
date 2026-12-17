#ifndef ORVYQUANT_DOMAIN_TESTS_TEST_SUPPORT_HPP
#define ORVYQUANT_DOMAIN_TESTS_TEST_SUPPORT_HPP

#include <cstdlib>
#include <utility>

namespace orvyquant::test_support {

    /**
     * @brief Extracts a fixture value after verifying its factory succeeded.
     * @param outcome Optional or Result produced while building a test fixture.
     * @return The owned value.
     * @note An invalid fixture terminates the test rather than throwing from constexpr setup.
     */
    template <typename Outcome>
    [[nodiscard]] constexpr auto must_have_value(Outcome &&outcome) {
        if (!outcome.has_value()) {
            std::abort();
        }
        return std::forward<Outcome>(outcome).value();
    }

} // namespace orvyquant::test_support

#endif
