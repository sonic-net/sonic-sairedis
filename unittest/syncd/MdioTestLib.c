/**
 * @file MdioTestLib.c
 *
 * Stub MDIO access library for the GearboxMdioAccess unit tests. It exports
 * the symbols syncd resolves.
 */

#include <stddef.h>
#include <stdint.h>

#include "sai.h"

sai_status_t mdio_read(
        _In_ uint64_t platform_context,
        _In_ uint32_t device_addr,
        _In_ uint32_t start_reg_addr,
        _In_ uint32_t number_of_registers,
        _Out_ uint32_t *reg_val)
{
    if (reg_val == NULL)
    {
        return SAI_STATUS_FAILURE;
    }

    *reg_val = 0xA5A5A5A5;

    return SAI_STATUS_SUCCESS;
}

sai_status_t mdio_write(
        _In_ uint64_t platform_context,
        _In_ uint32_t device_addr,
        _In_ uint32_t start_reg_addr,
        _In_ uint32_t number_of_registers,
        _In_ const uint32_t *reg_val)
{
    return SAI_STATUS_SUCCESS;
}

sai_status_t mdio_read_cl22(
        _In_ uint64_t platform_context,
        _In_ uint32_t device_addr,
        _In_ uint32_t start_reg_addr,
        _In_ uint32_t number_of_registers,
        _Out_ uint32_t *reg_val)
{
    if (reg_val == NULL)
    {
        return SAI_STATUS_FAILURE;
    }

    *reg_val = 0x5A5A5A5A;

    return SAI_STATUS_SUCCESS;
}

sai_status_t mdio_write_cl22(
        _In_ uint64_t platform_context,
        _In_ uint32_t device_addr,
        _In_ uint32_t start_reg_addr,
        _In_ uint32_t number_of_registers,
        _In_ const uint32_t *reg_val)
{
    return SAI_STATUS_SUCCESS;
}
