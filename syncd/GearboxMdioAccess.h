#pragma once

#include "swss/dbconnector.h"
#include "swss/table.h"

#include <map>
#include <memory>
#include <string>
#include <utility>

extern "C" {
#include "sai.h"
}

namespace syncd
{
    /**
     * @brief Supplies the MDIO register access callbacks a gearbox PHY's SAI needs.
     */
    class GearboxMdioAccess
    {
        public:

            GearboxMdioAccess(
                    _In_ const std::string& libraryDir = "/usr/lib/");

            virtual ~GearboxMdioAccess();

        public:

            /**
             * @brief Point the MDIO access attributes at this process's symbols.
             */
            void updateMdioPointers(
                    _In_ uint32_t attr_count,
                    _Inout_ sai_attribute_t* attr_list);

        private:

            struct MdioSymbols
            {
                void* read;
                void* write;
            };

            struct PhyAccess
            {
                std::string library;
                bool cl22Only;
            };

            /**
             * @brief Load the library serving this PHY and resolve its symbols.
             */
            const MdioSymbols* getSymbols(
                    _In_ const std::string& hwinfo);

            /**
             * @brief Read the library path each PHY is configured with.
             *
             * Deferred until a PHY switch is created: orchagent only issues that
             * create from this same table, so by then gearsyncd has published it.
             */
            void loadLibraryNames();

        private:

            std::shared_ptr<swss::DBConnector> m_applDb;

            std::shared_ptr<swss::Table> m_gearboxTable;

            std::string m_libraryDir;

            bool m_loaded;

            std::map<std::string, PhyAccess> m_accessByHwinfo;

            std::map<std::pair<std::string, bool>, MdioSymbols> m_symbolsByLibrary;
    };
}
