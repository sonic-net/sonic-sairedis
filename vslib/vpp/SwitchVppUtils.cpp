#include "SwitchVppUtils.h"

#include "swss/logger.h"

#include "vppxlate/SaiVppXlate.h"

#include <arpa/inet.h>

#include <cstring>
#include <map>
#include <string>

using namespace saivs;

sai_status_t saivs::sonicExtFeatureEnabled(const char *feature, bool& enabled)
{
    SWSS_LOG_ENTER();

    static std::map<std::string, bool> s_cache;

    auto it = s_cache.find(feature);

    if (it != s_cache.end())
    {
        enabled = it->second;
        return SAI_STATUS_SUCCESS;
    }

    enabled = false;

    if (vpp_sonic_ext_feature_get(feature, &enabled) != 0)
    {
        SWSS_LOG_ERROR("sonic_ext_feature_get(%s) failed", feature);
        return SAI_STATUS_FAILURE;
    }

    if (!enabled)
    {
        SWSS_LOG_NOTICE("sonic-ext feature %s disabled in startup.conf", feature);
    }

    s_cache[feature] = enabled;

    return SAI_STATUS_SUCCESS;
}

bool saivs::sonicExtFeatureEnabled(const char *feature)
{
    SWSS_LOG_ENTER();

    bool enabled = false;
    if (sonicExtFeatureEnabled(feature, enabled) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("Treating sonic-ext feature %s as disabled after query failure", feature);
        return false;
    }
    return enabled;
}

sai_status_t saivs::find_attrib_in_list(
        _In_ uint32_t                       attr_count,
        _In_ const sai_attribute_t         *attr_list,
        _In_ sai_attr_id_t                  attrib_id,
        _Out_ const sai_attribute_value_t **attr_value,
        _Out_ uint32_t                     *index)
{
    SWSS_LOG_ENTER();

    uint32_t ii;

    if ((attr_count) && (NULL == attr_list)) {
        SWSS_LOG_ERROR("NULL value attr list\n");
        return SAI_STATUS_INVALID_PARAMETER;
    }

    if (NULL == attr_value) {
        SWSS_LOG_ERROR("NULL value attr value\n");
        return SAI_STATUS_INVALID_PARAMETER;
    }

    if (NULL == index) {
        SWSS_LOG_ERROR("NULL value index\n");
        return SAI_STATUS_INVALID_PARAMETER;
    }

    for (ii = 0; ii < attr_count; ii++) {
        if (attr_list[ii].id == attrib_id) {
            *attr_value = &(attr_list[ii].value);
            *index = ii;
            return SAI_STATUS_SUCCESS;
        }
    }

    *attr_value = NULL;

    return SAI_STATUS_ITEM_NOT_FOUND;
}

int saivs::getPrefixLenFromAddrMask(const uint8_t *addr, int len)
{
    SWSS_LOG_ENTER();

    // Iterate over each byte from left to right
    for (int i = 0; i < len; ++i)
    {
        uint8_t byte = addr[i];

        // If the byte is 0xFF, it means all bits are set, continue to the next byte
        if (byte == 0xFF)
        {
            continue;
        }

        // If the byte is not 0xFF, count the number of leading 1s in this byte
        int leading_ones = 0;
        for (int j = 7; j >= 0; --j)
        {
            if ((byte >> j) & 0x1)
            {
                ++leading_ones;
            }
            else
            {
                break;
            }
        }

        // Return the total number of leading 1s in the address mask
        return i * 8 + leading_ones;
    }

    // If all bytes are 0xFF, return the total length in bits
    return len * 8;
}

swss::IpPrefix saivs::getIpPrefixFromSaiPrefix(const sai_ip_prefix_t& src)
{
    SWSS_LOG_ENTER();

    swss::ip_addr_t ip;
    switch(src.addr_family)
    {
        case SAI_IP_ADDR_FAMILY_IPV4:
            ip.family = AF_INET;
            ip.ip_addr.ipv4_addr = src.addr.ip4;
            return swss::IpPrefix(ip, getPrefixLenFromAddrMask(reinterpret_cast<const uint8_t*>(&src.mask.ip4), 4));
        case SAI_IP_ADDR_FAMILY_IPV6:
            ip.family = AF_INET6;
            memcpy(ip.ip_addr.ipv6_addr, src.addr.ip6, 16);
            return swss::IpPrefix(ip, getPrefixLenFromAddrMask(src.mask.ip6, 16));
        default:
            throw std::logic_error("Invalid family");
    }
}

sai_ip_prefix_t& saivs::subnet(sai_ip_prefix_t& dst, const sai_ip_prefix_t& src)
{
    SWSS_LOG_ENTER();

    dst.addr_family = src.addr_family;
    switch(src.addr_family)
    {
        case SAI_IP_ADDR_FAMILY_IPV4:
            dst.addr.ip4 = src.addr.ip4 & src.mask.ip4;
            dst.mask.ip4 = src.mask.ip4;
            break;
        case SAI_IP_ADDR_FAMILY_IPV6:
            for (size_t i = 0; i < 16; i++)
            {
                dst.addr.ip6[i] = src.addr.ip6[i] & src.mask.ip6[i];
                dst.mask.ip6[i] = src.mask.ip6[i];
            }
            break;
        default:
            throw std::logic_error("Invalid family");
    }
    return dst;
}

sai_ip_prefix_t& saivs::copy(sai_ip_prefix_t& dst, const swss::IpPrefix& src)
{
    SWSS_LOG_ENTER();

    auto ia = src.getIp().getIp();
    auto ma = src.getMask().getIp();
    switch(ia.family)
    {
        case AF_INET:
            dst.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
            dst.addr.ip4 = ia.ip_addr.ipv4_addr;
            dst.mask.ip4 = ma.ip_addr.ipv4_addr;
            break;
        case AF_INET6:
            dst.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
            memcpy(dst.addr.ip6, ia.ip_addr.ipv6_addr, 16);
            memcpy(dst.mask.ip6, ma.ip_addr.ipv6_addr, 16);
            break;
        default:
            throw std::logic_error("Invalid family");
    }
    return dst;
}

void saivs::sai_ip_address_t_to_vpp_ip_addr_t(sai_ip_address_t& src, vpp_ip_addr_t& dst)
{
    SWSS_LOG_ENTER();

    if (SAI_IP_ADDR_FAMILY_IPV4 == src.addr_family) {
        struct sockaddr_in *sin =  &dst.addr.ip4;

        dst.sa_family = AF_INET;
        sin->sin_family = AF_INET;
        sin->sin_addr.s_addr = src.addr.ip4;
    } else {
        struct sockaddr_in6 *sin6 =  &dst.addr.ip6;

        dst.sa_family = AF_INET6;
        sin6->sin6_family = AF_INET6;
        memcpy(sin6->sin6_addr.s6_addr, src.addr.ip6, sizeof(sin6->sin6_addr.s6_addr));
    }
}

/* Utility function for IP addr translation from VS to SAI */
void saivs::vpp_ip_addr_t_to_sai_ip_address_t(vpp_ip_addr_t& src, sai_ip_address_t& dst)
{
    SWSS_LOG_ENTER();

    if (src.sa_family == AF_INET)
    {
        dst.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
        struct sockaddr_in* sin = &src.addr.ip4;
        memcpy(&dst.addr.ip4, &sin->sin_addr.s_addr,
                sizeof(sin->sin_addr.s_addr));
    }
    else {
        dst.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
        struct sockaddr_in6* sin6 = &src.addr.ip6;
        memcpy(&dst.addr.ip6, sin6->sin6_addr.s6_addr,
                sizeof(sin6->sin6_addr.s6_addr));
    }
}

bool saivs::sai_ip_address_equal(const sai_ip_address_t &a, const sai_ip_address_t &b)
{
    SWSS_LOG_ENTER();

    if (a.addr_family != b.addr_family) {
        return false;
    }
    if (a.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        return a.addr.ip4 == b.addr.ip4;
    }
    return memcmp(a.addr.ip6, b.addr.ip6, sizeof(a.addr.ip6)) == 0;
}

bool saivs::sai_ip_prefix_from_mask(
    _In_ const sai_ip_address_t &addr,
    _In_ const sai_ip_address_t &mask,
    _Out_ sai_ip_prefix_t &prefix)
{
    SWSS_LOG_ENTER();

    memset(&prefix, 0, sizeof(prefix));
    if (addr.addr_family != mask.addr_family) {
        return false;
    }
    prefix.addr_family = addr.addr_family;
    if (addr.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        uint32_t host = ~ntohl(mask.addr.ip4);
        if (host & (host + 1)) {
            return false;
        }
        prefix.addr.ip4 = addr.addr.ip4;
        prefix.mask.ip4 = mask.addr.ip4;
        return true;
    }
    if (addr.addr_family != SAI_IP_ADDR_FAMILY_IPV6) {
        return false;
    }
    bool in_host = false;
    for (size_t i = 0; i < sizeof(mask.addr.ip6); i++) {
        uint8_t host = static_cast<uint8_t>(~mask.addr.ip6[i]);
        if ((in_host && host != 0xff) || (host & (host + 1))) {
            return false;
        }
        in_host = in_host || host != 0;
    }
    memcpy(prefix.addr.ip6, addr.addr.ip6, sizeof(prefix.addr.ip6));
    memcpy(prefix.mask.ip6, mask.addr.ip6, sizeof(prefix.mask.ip6));
    return true;
}

uint8_t saivs::sai_ip_prefix_len(_In_ const sai_ip_prefix_t &prefix)
{
    SWSS_LOG_ENTER();

    if (prefix.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        return static_cast<uint8_t>(__builtin_popcount(prefix.mask.ip4));
    }
    uint8_t len = 0;
    for (size_t i = 0; i < sizeof(prefix.mask.ip6); i++) {
        len = static_cast<uint8_t>(len + __builtin_popcount(prefix.mask.ip6[i]));
    }
    return len;
}

void saivs::sai_ip_prefix_to_vpp_ip_addr(_In_ const sai_ip_prefix_t &prefix, _Out_ vpp_ip_addr_t &addr)
{
    SWSS_LOG_ENTER();

    sai_ip_address_t ip;
    memset(&ip, 0, sizeof(ip));
    ip.addr_family = prefix.addr_family;
    if (prefix.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        ip.addr.ip4 = prefix.addr.ip4;
    } else {
        memcpy(ip.addr.ip6, prefix.addr.ip6, sizeof(ip.addr.ip6));
    }
    memset(&addr, 0, sizeof(addr));
    sai_ip_address_t_to_vpp_ip_addr_t(ip, addr);
}

bool saivs::vpp_ip_addr_in_prefix(
    _In_ const vpp_ip_addr_t &addr,
    _In_ const vpp_ip_addr_t &prefix,
    _In_ uint8_t prefix_len)
{
    SWSS_LOG_ENTER();

    if (addr.sa_family != prefix.sa_family) {
        return false;
    }
    const uint8_t *a;
    const uint8_t *p;
    size_t size;
    if (addr.sa_family == AF_INET) {
        a = reinterpret_cast<const uint8_t *>(&addr.addr.ip4.sin_addr);
        p = reinterpret_cast<const uint8_t *>(&prefix.addr.ip4.sin_addr);
        size = sizeof(addr.addr.ip4.sin_addr);
    } else {
        a = addr.addr.ip6.sin6_addr.s6_addr;
        p = prefix.addr.ip6.sin6_addr.s6_addr;
        size = sizeof(addr.addr.ip6.sin6_addr);
    }
    if (prefix_len > size * 8) {
        return false;
    }
    size_t bytes = prefix_len / 8;
    if (memcmp(a, p, bytes) != 0) {
        return false;
    }
    uint8_t bits = prefix_len % 8;
    if (bits == 0) {
        return true;
    }
    uint8_t mask = static_cast<uint8_t>(0xff << (8 - bits));
    return ((a[bytes] ^ p[bytes]) & mask) == 0;
}
