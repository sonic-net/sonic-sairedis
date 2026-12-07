#include "GearboxMdioAccess.h"
#include "meta/Globals.h"
#include "swss/logger.h"
#include "swss/tokenize.h"

#include <climits>
#include <cstdlib>
#include <dlfcn.h>

using namespace syncd;

#define MDIO_READ_SYMBOL  "mdio_read"
#define MDIO_WRITE_SYMBOL "mdio_write"
#define MDIO_READ_CL22_SYMBOL  "mdio_read_cl22"
#define MDIO_WRITE_CL22_SYMBOL "mdio_write_cl22"

#define GEARBOX_TABLE_NAME "_GEARBOX_TABLE"

GearboxMdioAccess::GearboxMdioAccess(
        _In_ const std::string& libraryDir):
    m_libraryDir(libraryDir),
    m_loaded(false)
{
    SWSS_LOG_ENTER();
}

GearboxMdioAccess::~GearboxMdioAccess()
{
    SWSS_LOG_ENTER();

    /* Library handles are never closed: the vendor SAI may still call through these while it shuts down. */
}

void GearboxMdioAccess::loadLibraryNames()
{
    SWSS_LOG_ENTER();

    m_loaded = true;

    try
    {
        m_applDb = std::make_shared<swss::DBConnector>("APPL_DB", 0);
        m_gearboxTable = std::make_shared<swss::Table>(m_applDb.get(), GEARBOX_TABLE_NAME);

        std::vector<std::string> keys;

        m_gearboxTable->getKeys(keys);

        for (auto& key: keys)
        {
            auto token = swss::tokenize(key, ':');

            /* "phy:<id>" is a PHY; "phy:<id>:ports:<n>" and friends are not. */
            if (token.size() != 2 || token[0] != "phy")
            {
                continue;
            }

            std::vector<swss::FieldValueTuple> values;

            m_gearboxTable->get(key, values);

            std::string hwinfo;
            PhyAccess access = { "", false };

            for (auto& fv: values)
            {
                if (fvField(fv) == "hwinfo")
                {
                    hwinfo = fvValue(fv);
                }
                else if (fvField(fv) == "phy_access_lib_name")
                {
                    access.library = fvValue(fv);
                }
                else if (fvField(fv) == "mdio_cl22_only")
                {
                    access.cl22Only = (fvValue(fv) == "true");
                }
            }

            if (hwinfo.empty() || access.library.empty())
            {
                continue;
            }

            m_accessByHwinfo[hwinfo] = access;

            SWSS_LOG_INFO("gearbox PHY hwinfo '%s' uses MDIO access library %s%s",
                    hwinfo.c_str(), access.library.c_str(),
                    access.cl22Only ? " (clause 22)" : "");
        }
    }
    catch (const std::exception& e)
    {
        SWSS_LOG_ERROR("failed to read %s from APPL_DB: %s", GEARBOX_TABLE_NAME, e.what());

        m_accessByHwinfo.clear();
    }

    SWSS_LOG_NOTICE("loaded MDIO access library names for %zu gearbox PHYs",
            m_accessByHwinfo.size());
}

const GearboxMdioAccess::MdioSymbols* GearboxMdioAccess::getSymbols(
        _In_ const std::string& hwinfo)
{
    SWSS_LOG_ENTER();

    if (!m_loaded)
    {
        loadLibraryNames();
    }

    auto configured = m_accessByHwinfo.find(hwinfo);

    if (configured == m_accessByHwinfo.end())
    {
        SWSS_LOG_INFO("%s names no phy_access_lib_name for hwinfo '%s'",
                GEARBOX_TABLE_NAME, hwinfo.c_str());

        return nullptr;
    }

    const auto& path = configured->second.library;
    const bool cl22Only = configured->second.cl22Only;
    const auto key = std::make_pair(path, cl22Only);

    auto cached = m_symbolsByLibrary.find(key);

    if (cached != m_symbolsByLibrary.end())
    {
        return &cached->second;
    }

    char resolved[PATH_MAX];
    char resolvedDir[PATH_MAX];

    if (path.empty() || path[0] != '/' ||
            realpath(path.c_str(), resolved) == NULL ||
            realpath(m_libraryDir.c_str(), resolvedDir) == NULL ||
            std::string(resolved).rfind(std::string(resolvedDir) + "/", 0) != 0)
    {
        SWSS_LOG_ERROR("refusing MDIO access library %s for hwinfo '%s': not an existing file under %s",
                path.c_str(), hwinfo.c_str(), m_libraryDir.c_str());

        return nullptr;
    }

    void* handle = dlopen(resolved, RTLD_NOW | RTLD_LOCAL);

    if (handle == NULL)
    {
        SWSS_LOG_ERROR("failed to load MDIO access library %s: %s", path.c_str(), dlerror());

        return nullptr;
    }

    MdioSymbols symbols = {};

    dlerror();

    const char* readSymbol = cl22Only ? MDIO_READ_CL22_SYMBOL : MDIO_READ_SYMBOL;
    const char* writeSymbol = cl22Only ? MDIO_WRITE_CL22_SYMBOL : MDIO_WRITE_SYMBOL;

    symbols.read = dlsym(handle, readSymbol);
    symbols.write = dlsym(handle, writeSymbol);

    if (symbols.read == NULL || symbols.write == NULL)
    {
        SWSS_LOG_ERROR("MDIO access library %s is missing %s or %s: %s",
                path.c_str(), readSymbol, writeSymbol, dlerror());

        dlclose(handle);

        return nullptr;
    }

    SWSS_LOG_NOTICE("loaded MDIO access library %s (%s/%s) for hwinfo '%s'",
            path.c_str(), readSymbol, writeSymbol, hwinfo.c_str());

    m_symbolsByLibrary[key] = symbols;

    return &m_symbolsByLibrary[key];
}

void GearboxMdioAccess::updateMdioPointers(
        _In_ uint32_t attr_count,
        _Inout_ sai_attribute_t* attr_list)
{
    SWSS_LOG_ENTER();

    sai_attribute_t* readAttr = NULL;
    sai_attribute_t* writeAttr = NULL;

    for (uint32_t idx = 0; idx < attr_count; idx++)
    {
        switch (attr_list[idx].id)
        {
            case SAI_SWITCH_ATTR_REGISTER_READ:
                readAttr = &attr_list[idx];
                break;

            case SAI_SWITCH_ATTR_REGISTER_WRITE:
                writeAttr = &attr_list[idx];
                break;

            default:
                break;
        }
    }

    if (readAttr == NULL && writeAttr == NULL)
    {
        return;
    }

    auto hwinfo = saimeta::Globals::getHardwareInfo(attr_count, attr_list);

    const MdioSymbols* symbols = hwinfo.empty() ? nullptr : getSymbols(hwinfo);

    if (symbols == nullptr)
    {
        SWSS_LOG_INFO("no MDIO access library for hwinfo '%s'; register access pointers stay NULL",
                hwinfo.c_str());
    }

    /* Null on failure beats the sender's address, which the vendor SAI would call. */
    if (readAttr != NULL)
    {
        readAttr->value.ptr = symbols ? symbols->read : NULL;
    }

    if (writeAttr != NULL)
    {
        writeAttr->value.ptr = symbols ? symbols->write : NULL;
    }
}
