#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_ALIAS_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_ALIAS_HPP

#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <optional>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace orvyquant {

    /**
     * @brief An external identifier for an instrument, scoped by namespace and source.
     *
     * Alias validity and knowledge time are separate: a record can be learned
     * later while describing an earlier effective interval. This record does
     * not identify a venue or listing unless its namespace explicitly does so.
     */
    struct InstrumentAlias {
        InstrumentId instrument_id; ///< Stable internal catalog key.
        std::string identifier_namespace; ///< Identifier scheme, such as a vendor or ISO namespace.
        std::string source; ///< Adapter/source that supplied this alias.
        std::string value; ///< Exact external identifier; normalization is adapter-owned.
        MarketTimestamp known_at; ///< Earliest replay time at which the alias may be resolved.
        MarketTimestamp valid_from; ///< Inclusive effective start.
        std::optional<MarketTimestamp> valid_until; ///< Exclusive effective end, when supplied.
    };

    /// Failures while adding or resolving an external identifier.
    enum class InstrumentAliasError : std::uint8_t {
        EmptyNamespace, ///< The identifier scheme is required.
        EmptySource, ///< The supplying source is required.
        EmptyValue, ///< The external identifier is required.
        InvalidValidityInterval, ///< The validity end is not later than its start.
        AmbiguousAlias, ///< More than one instrument matches the same point-in-time key.
        UnknownAlias, ///< No matching alias is known and valid at the requested time.
    };

    /**
     * @brief Owns source-scoped aliases and resolves them without future leakage.
     *
     * The catalog rejects overlapping records for the same namespace, source,
     * and value when they refer to different instruments and were both known
     * by the queried time. Multiple non-overlapping historical records are
     * supported. Input normalization remains the adapter's responsibility.
     */
    class InstrumentAliasCatalog {
    public:
        /**
         * @brief Adds an alias record.
         * @param alias Identifier and its source, knowledge, and validity interval.
         * @return Success or a validation error.
         * @throws std::bad_alloc If alias storage cannot grow.
         */
        [[nodiscard]] Result<void, InstrumentAliasError> insert(InstrumentAlias alias) {
            using Outcome = Result<void, InstrumentAliasError>;
            if (alias.identifier_namespace.empty()) {
                return Outcome::failure(InstrumentAliasError::EmptyNamespace);
            }
            if (alias.source.empty()) {
                return Outcome::failure(InstrumentAliasError::EmptySource);
            }
            if (alias.value.empty()) {
                return Outcome::failure(InstrumentAliasError::EmptyValue);
            }
            if (alias.valid_until && *alias.valid_until <= alias.valid_from) {
                return Outcome::failure(InstrumentAliasError::InvalidValidityInterval);
            }
            aliases_.push_back(std::move(alias));
            return Outcome::success();
        }

        /**
         * @brief Resolves an alias using only records known and valid at the requested times.
         * @param identifier_namespace Exact namespace supplied by the adapter.
         * @param source Exact source supplied by the adapter.
         * @param value Exact external identifier.
         * @param known_at Latest knowledge time available in replay.
         * @param effective_at Time for which the identifier's validity is requested.
         * @return One instrument ID or a missing/ambiguous diagnostic.
         */
        [[nodiscard]] Result<InstrumentId, InstrumentAliasError> resolve(
            const std::string_view identifier_namespace, const std::string_view source,
            const std::string_view value, const MarketTimestamp known_at,
            const MarketTimestamp effective_at) const noexcept {
            using Outcome = Result<InstrumentId, InstrumentAliasError>;
            std::optional<InstrumentId> selected;
            for (const auto& alias : aliases_) {
                if (alias.identifier_namespace != identifier_namespace || alias.source != source ||
                    alias.value != value || alias.known_at > known_at || alias.valid_from > effective_at ||
                    (alias.valid_until && effective_at >= *alias.valid_until)) {
                    continue;
                }
                if (selected && *selected != alias.instrument_id) {
                    return Outcome::failure(InstrumentAliasError::AmbiguousAlias);
                }
                selected = alias.instrument_id;
            }
            return selected ? Outcome::success(*selected)
                            : Outcome::failure(InstrumentAliasError::UnknownAlias);
        }

    private:
        std::vector<InstrumentAlias> aliases_;
    };

}  // namespace orvyquant

#endif
