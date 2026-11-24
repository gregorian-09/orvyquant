#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_CATALOG_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_CATALOG_HPP

#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <unordered_map>

namespace orvyquant {

    /// Owns the instrument definitions associated with one simulation's IDs.
    class InstrumentCatalog {
    public:
        /**
         * @brief Registers a copy of an instrument definition.
         * @param id The instrument's catalog-scoped ID.
         * @param instrument The definition to store under that ID.
         * @return True for a new ID. A duplicate returns false and leaves the existing definition intact.
         * @throws std::bad_alloc If allocation for a new entry fails.
         */
        [[nodiscard]] bool insert(const InstrumentId id, const Instrument& instrument) {
            return instruments_.try_emplace(id, instrument).second;
        }

        /**
         * @brief Looks up a definition by ID.
         * @param id The instrument's catalog-scoped ID.
         * @return A borrowed pointer, or `nullptr` if the ID is unknown.
         *         Insertions keep existing pointers valid. Keep the pointer
         *         within the lifetime of the catalog and discard it before
         *         moving from or assigning to the catalog.
         */
        [[nodiscard]] const Instrument* find(const InstrumentId id) const & {
            const auto entry = instruments_.find(id);
            return entry == instruments_.end() ? nullptr : &entry->second;
        }

        const Instrument* find(InstrumentId) const && = delete;

    private:
        std::unordered_map<InstrumentId, Instrument> instruments_;
    };

}  // namespace orvyquant

#endif
