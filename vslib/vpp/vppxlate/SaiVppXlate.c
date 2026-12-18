/*
 * Copyright (c) 2023 Cisco and/or its affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at:
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <stdio.h>
#include <stdint.h>
#include <endian.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include "sai.h"

#include <vat/vat.h>
#include <vlibapi/api.h>
#include <vlibmemory/api.h>
#include <vppinfra/error.h>
#include <vnet/api_errno.h>

#include "SaiVppXlate.h"
#include "SaiVppStats.h"

#include <vnet/ip/ip_types_api.h>

#include <vlibapi/vat_helper_macros.h>

/* Declare message IDs */
#include <vnet/format_fns.h>
#include <vnet/interface.api_enum.h>
#include <vnet/interface.api_types.h>

#include <vnet/ip/ip.api_enum.h>
#include <vnet/ip/ip.api_types.h>

#include <vnet/ip-neighbor/ip_neighbor.api_enum.h>
#include <vnet/ip-neighbor/ip_neighbor.api_types.h>

#include <vpp_plugins/linux_cp/lcp.api_enum.h>
#include <vpp_plugins/linux_cp/lcp.api_types.h>

#include <vpp_plugins/gre/gre.api_enum.h>
#include <vpp_plugins/gre/gre.api_types.h>

#include <vpp_plugins/acl/acl.api_enum.h>
#include <vpp_plugins/acl/acl.api_types.h>

#include <vpp_plugins/sflow/sflow.api_enum.h>
#include <vpp_plugins/sflow/sflow.api_types.h>

#include <vpp_plugins/nat/nat44-ed/nat44_ed.api_enum.h>
#include <vpp_plugins/nat/nat44-ed/nat44_ed.api_types.h>

#include <vpp_plugins/tunterm_acl/tunterm_acl.api_enum.h>
#include <vpp_plugins/tunterm_acl/tunterm_acl.api_types.h>

#include <vpp_plugins/sonic_ext/sonic_ext.api_enum.h>
#include <vpp_plugins/sonic_ext/sonic_ext.api_types.h>
#include <vpp_plugins/sonic_ext/sonic_ext_copp.api_enum.h>
#include <vpp_plugins/sonic_ext/sonic_ext_copp.api_types.h>

#include <vpp_plugins/sonic_ext/sonic_ext_trim.api_enum.h>
#include <vpp_plugins/sonic_ext/sonic_ext_trim.api_types.h>

#include <vpp_plugins/sonic_ext/sonic_ext_tunnel.api_enum.h>
#include <vpp_plugins/sonic_ext/sonic_ext_tunnel.api_types.h>

#include <vpp_plugins/sonic_ext/sonic_ext_subnet_decap.api_enum.h>
#include <vpp_plugins/sonic_ext/sonic_ext_subnet_decap.api_types.h>

#include <vpp_plugins/sonic_ext/sonic_ext_acl.api_enum.h>
#include <vpp_plugins/sonic_ext/sonic_ext_acl.api_types.h>
#include <vpp_plugins/sonic_ext/sonic_ext_macsec.api_enum.h>
#include <vpp_plugins/sonic_ext/sonic_ext_macsec.api_types.h>

#include <vlibmemory/vlib.api_types.h>
#include <vlibmemory/memclnt.api_enum.h>

#include <vnet/l2/l2.api_enum.h>
#include <vnet/l2/l2.api_types.h>

#include <vnet/bonding/bond.api_enum.h>
#include <vnet/bonding/bond.api_types.h>

#include <vpp_plugins/vxlan/vxlan.api_enum.h>
#include <vpp_plugins/vxlan/vxlan.api_types.h>

#include <vnet/bfd/bfd.api_enum.h>
#include <vnet/bfd/bfd.api_types.h>

#include <vnet/srv6/sr.api_enum.h>
#include <vnet/srv6/sr.api_types.h>
#include <vnet/mpls/mpls.api_enum.h>
#include <vnet/mpls/mpls.api_types.h>

#include <vpp_plugins/ipip/ipip.api_enum.h>
#include <vpp_plugins/ipip/ipip.api_types.h>

#include <vpp_plugins/policer/policer.api_enum.h>
#include <vpp_plugins/policer/policer.api_types.h>

#include <vnet/classify/classify.api_enum.h>
#include <vnet/classify/classify.api_types.h>

#include <vlibmemory/vlib.api_enum.h>
#include <vlibmemory/vlib.api_types.h>

/* l2 API inclusion */

#define vl_typedefs
#include <vnet/l2/l2.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/l2/l2.api.h>
#undef vl_endianfun

#define vl_print(handle, ...)  vlib_cli_output (handle, __VA_ARGS__)
#define vl_printfun
#include <vnet/l2/l2.api.h>
#undef vl_printfun

#define vl_calcsizefun
#include <vnet/l2/l2.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 l2_api_version = v;
#include <vnet/l2/l2.api.h>
#undef vl_api_version

/* classify API inclusion */

#define vl_typedefs
#include <vnet/classify/classify.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/classify/classify.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vnet/classify/classify.api.h>
#undef vl_calcsizefun

#define vl_print(handle, ...)  vlib_cli_output (handle, __VA_ARGS__)
#define vl_printfun
#include <vnet/classify/classify.api.h>
#undef vl_printfun

#define vl_api_version(n, v) static u32 classify_api_version = v;
#include <vnet/classify/classify.api.h>
#undef vl_api_version

/* vlib API inclusion (for get_next_index) */

#define  vl_endianfun
#include <vlibmemory/vlib.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vlibmemory/vlib.api.h>
#undef vl_calcsizefun

#define vl_print(handle, ...)  vlib_cli_output (handle, __VA_ARGS__)
#define vl_printfun
#include <vlibmemory/vlib.api.h>
#undef vl_printfun

#define vl_api_version(n, v) static u32 vlibapi_version = v;
#include <vlibmemory/vlib.api.h>
#undef vl_api_version

/* tunterm API inclusion */

#define vl_typedefs
#include <vpp_plugins/tunterm_acl/tunterm_acl.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vpp_plugins/tunterm_acl/tunterm_acl.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/tunterm_acl/tunterm_acl.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 tunterm_api_version = v;
#include <vpp_plugins/tunterm_acl/tunterm_acl.api.h>
#undef vl_api_version

/* sonic_ext API inclusion */

#define vl_typedefs
#include <vpp_plugins/sonic_ext/sonic_ext.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/sonic_ext/sonic_ext.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sonic_ext/sonic_ext.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sonic_ext_api_version = v;
#include <vpp_plugins/sonic_ext/sonic_ext.api.h>
#undef vl_api_version

/* compatibility-isolated sonic_ext semantic API inclusion */

#define vl_typedefs
#include <vpp_plugins/sonic_ext/sonic_ext_copp.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/sonic_ext/sonic_ext_copp.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sonic_ext/sonic_ext_copp.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sonic_ext_copp_api_version = v;
#include <vpp_plugins/sonic_ext/sonic_ext_copp.api.h>
#undef vl_api_version

/* sonic_ext packet-trim API inclusion */

#define vl_typedefs
#include <vpp_plugins/sonic_ext/sonic_ext_trim.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vpp_plugins/sonic_ext/sonic_ext_trim.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sonic_ext/sonic_ext_trim.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sonic_ext_trim_api_version = v;
#include <vpp_plugins/sonic_ext/sonic_ext_trim.api.h>
#undef vl_api_version

/* sonic_ext tunnel API inclusion */

#define vl_typedefs
#include <vpp_plugins/sonic_ext/sonic_ext_tunnel.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/sonic_ext/sonic_ext_tunnel.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sonic_ext/sonic_ext_tunnel.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sonic_ext_tunnel_api_version = v;
#include <vpp_plugins/sonic_ext/sonic_ext_tunnel.api.h>
#undef vl_api_version

/* sonic_ext subnet decap API inclusion (optional, see sonic_ext_subnet_decap_msg_id_base) */

#define vl_typedefs
#include <vpp_plugins/sonic_ext/sonic_ext_subnet_decap.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/sonic_ext/sonic_ext_subnet_decap.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sonic_ext/sonic_ext_subnet_decap.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sonic_ext_subnet_decap_api_version = v;
#include <vpp_plugins/sonic_ext/sonic_ext_subnet_decap.api.h>
#undef vl_api_version

/* sonic_ext ACL rule extension API inclusion */

#define vl_typedefs
#include <vpp_plugins/sonic_ext/sonic_ext_acl.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/sonic_ext/sonic_ext_acl.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sonic_ext/sonic_ext_acl.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sonic_ext_acl_api_version = v;
#include <vpp_plugins/sonic_ext/sonic_ext_acl.api.h>
#undef vl_api_version

/* sonic_ext_macsec API inclusion (separate msg-id base from sonic_ext.api) */
#define vl_typedefs
#include <vpp_plugins/sonic_ext/sonic_ext_macsec.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/sonic_ext/sonic_ext_macsec.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sonic_ext/sonic_ext_macsec.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sonic_ext_macsec_api_version = v;
#include <vpp_plugins/sonic_ext/sonic_ext_macsec.api.h>
#undef vl_api_version

/* interface API inclusion */

#define vl_typedefs
#include <vnet/interface.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/interface.api.h>
#undef vl_endianfun


#define vl_print(handle, ...)        vlib_cli_output (handle, __VA_ARGS__)
#define vl_printfun
#include <vnet/interface.api.h>

#undef vl_printfun

#define vl_calcsizefun
#include <vnet/interface.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 interface_api_version = v;
#include <vnet/interface.api.h>
#undef vl_api_version

/* SRv6 API inclusion */

#define vl_typedefs
#include <vnet/srv6/sr.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/srv6/sr.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vnet/srv6/sr.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sr_api_version = v;
#include <vnet/srv6/sr.api.h>
#undef vl_api_version

/* MPLS API inclusion */

#define vl_typedefs
#include <vnet/mpls/mpls.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/mpls/mpls.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vnet/mpls/mpls.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 mpls_api_version = v;
#include <vnet/mpls/mpls.api.h>
#undef vl_api_version

/* ipv4 API inclusion */

#define vl_typedefs
#include <vnet/ip/ip.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/ip/ip.api.h>
#undef vl_endianfun


#define vl_print(handle, ...)        vlib_cli_output (handle, __VA_ARGS__)
#define vl_printfun
#include <vnet/ip/ip.api.h>

#undef vl_printfun

#define vl_calcsizefun
#include <vnet/ip/ip.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 ip_api_version = v;
#include <vnet/ip/ip.api.h>
#undef vl_api_version

/* ip neighbor API inclusion */

#define vl_typedefs
#include <vnet/ip-neighbor/ip_neighbor.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/ip-neighbor/ip_neighbor.api.h>
#undef vl_endianfun


#define vl_print(handle, ...)        vlib_cli_output (handle, __VA_ARGS__)
#define vl_printfun
#include <vnet/ip-neighbor/ip_neighbor.api.h>

#undef vl_printfun

#define vl_calcsizefun
#include <vnet/ip-neighbor/ip_neighbor.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 ip_neighbor_api_version = v;
#include <vnet/ip-neighbor/ip_neighbor.api.h>
#undef vl_api_version

#define vl_typedefs
#include <vpp_plugins/policer/policer.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vpp_plugins/policer/policer.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/policer/policer.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 policer_api_version = v;
#include <vpp_plugins/policer/policer.api.h>
#undef vl_api_version

/* linux_cp API inclusion */

#define vl_typedefs
#include <vpp_plugins/linux_cp/lcp.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vpp_plugins/linux_cp/lcp.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/linux_cp/lcp.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 lcp_api_version = v;
#include <vpp_plugins/linux_cp/lcp.api.h>
#undef vl_api_version

/* acl API inclusion */

#define vl_typedefs
#include <vpp_plugins/acl/acl.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vpp_plugins/acl/acl.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/acl/acl.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 acl_api_version = v;
#include <vpp_plugins/acl/acl.api.h>
#undef vl_api_version

/* sflow API inclusion */

#define vl_typedefs
#include <vpp_plugins/sflow/sflow.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/sflow/sflow.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/sflow/sflow.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 sflow_api_version = v;
#include <vpp_plugins/sflow/sflow.api.h>
#undef vl_api_version

/* nat44_ed API inclusion (nat_plugin.so; optional, see nat44_ed_msg_id_base) */

#define vl_typedefs
#include <vpp_plugins/nat/nat44-ed/nat44_ed.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/nat/nat44-ed/nat44_ed.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/nat/nat44-ed/nat44_ed.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 nat44_ed_api_version = v;
#include <vpp_plugins/nat/nat44-ed/nat44_ed.api.h>
#undef vl_api_version

/* BOND API inclusion */

#define vl_typedefs
#include <vnet/bonding/bond.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/bonding/bond.api.h>
#undef vl_endianfun

#define vl_printfun
#include <vnet/bonding/bond.api.h>
#undef vl_printfun

#define vl_calcsizefun
#include <vnet/bonding/bond.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 bond_api_version = v;
#include <vnet/bonding/bond.api.h>
#undef vl_api_version

/* vxlan API inclusion */
#define vl_typedefs
#include <vpp_plugins/vxlan/vxlan.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vpp_plugins/vxlan/vxlan.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/vxlan/vxlan.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 vxlan_api_version = v;
#include <vpp_plugins/vxlan/vxlan.api.h>
#undef vl_api_version

/* ipip API inclusion */
#define vl_typedefs
#include <vpp_plugins/ipip/ipip.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/ipip/ipip.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/ipip/ipip.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 ipip_api_version = v;
#include <vpp_plugins/ipip/ipip.api.h>
#undef vl_api_version

/* memclnt API inclusion */

#define vl_typedefs /* define message structures */
#include <vlibmemory/memclnt.api.h>
#undef vl_typedefs

/* instantiate all the print functions we know about */
#define vl_print(handle, ...) vlib_cli_output (handle, __VA_ARGS__)
#define vl_printfun
#include <vlibmemory/memclnt.api.h>
#undef vl_printfun

/* instantiate all the endian swap functions we know about */
#define vl_endianfun
#include <vlibmemory/memclnt.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vlibmemory/memclnt.api.h>
#undef vl_calcsizefun

/*
#define vl_api_version(n, v) static u32 memclnt_api_version = v;
#include <vlibmemory/memclnt.api.h>
#undef vl_api_version
*/

/*include bfd */
#define vl_typedefs
#include <vnet/bfd/bfd.api.h>
#undef vl_typedefs

#define  vl_endianfun
#include <vnet/bfd/bfd.api.h>
#undef vl_endianfun

#define vl_printfun
#include <vnet/bfd/bfd.api.h>
#undef vl_printfun

#define vl_calcsizefun
#include <vnet/bfd/bfd.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 bfd_api_version = v;
#include <vnet/bfd/bfd.api.h>
#undef vl_api_version

/* SPAN API inclusion */
#include <vnet/span/span.api_enum.h>
#include <vnet/span/span.api_types.h>

#define vl_typedefs
#include <vnet/span/span.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vnet/span/span.api.h>
#undef vl_endianfun

#define vl_printfun
#include <vnet/span/span.api.h>
#undef vl_printfun

#define vl_calcsizefun
#include <vnet/span/span.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 span_api_version = v;
#include <vnet/span/span.api.h>
#undef vl_api_version

/* Feature arc API inclusion */
#include <vnet/feature/feature.api_enum.h>
#include <vnet/feature/feature.api_types.h>

#define vl_typedefs
#include <vnet/feature/feature.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vnet/feature/feature.api.h>
#undef vl_endianfun

#define vl_printfun
#include <vnet/feature/feature.api.h>
#undef vl_printfun

#define vl_calcsizefun
#include <vnet/feature/feature.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 feature_api_version = v;
#include <vnet/feature/feature.api.h>
#undef vl_api_version

/* GRE API inclusion */
#define vl_typedefs
#include <vpp_plugins/gre/gre.api.h>
#undef vl_typedefs

#define vl_endianfun
#include <vpp_plugins/gre/gre.api.h>
#undef vl_endianfun

#define vl_calcsizefun
#include <vpp_plugins/gre/gre.api.h>
#undef vl_calcsizefun

#define vl_api_version(n, v) static u32 gre_api_version = v;
#include <vpp_plugins/gre/gre.api.h>
#undef vl_api_version

void classify_get_trace_chain(void ){}
void os_exit(int code) {}

#include "../SaiVppLog.h"

/*
 * Normalize VPP return code so add/delete operations are idempotent.
 * - delete + NO_SUCH_ENTRY: the entry is already gone — treat as success.
 * - add    + VALUE_EXIST:   the entry already exists — treat as success.
 * This lets the SAI backend re-run a create/remove cycle in one process
 * (e.g. host-interface recreate) without failing on leftover VPP state.
 */
static inline int vpp_normalize_ret(int ret, bool is_del, const char *func)
{
    if (is_del && ret == VNET_API_ERROR_NO_SUCH_ENTRY) {
	    SAIVPP_INFO("%s: ignoring NO_SUCH_ENTRY(%d) on delete", func, ret);
	    ret = 0;
    } else if (!is_del && ret == VNET_API_ERROR_VALUE_EXIST) {
	    SAIVPP_INFO("%s: ignoring VALUE_EXIST(%d) on add", func, ret);
	    ret = 0;
    }
    if (!is_del && ret == VNET_API_ERROR_VALUE_EXIST) {
	    SAIVPP_INFO("%s: ignoring VALUE_EXIST(%d) on add", func, ret);
	    ret = 0;
    }
    return ret;
}

#define M22(T, mp, n)                                            \
do {                                                            \
    socket_client_main_t *scm = vam->socket_client_main;	\
    vam->result_ready = 0;                                      \
    if (scm && scm->socket_enable) {                            \
      /* vl_socket_client_msg_alloc() only vec_set_len()s the fixed-size TX   \
         buffer allocated at connect time, so a large variable-length message \
         (e.g. an ACL add-replace with many rules) would overflow into the    \
         adjacent heap. Grow the buffer to fit this message first. */         \
      vec_validate (scm->socket_tx_buffer, (uword)(sizeof(*mp) + n) - 1); \
      mp = vl_socket_client_msg_alloc ((int)(sizeof(*mp) + n));        \
    } else                                                      \
      mp = vl_msg_api_alloc_as_if_client((int)(sizeof(*mp) + n));      \
    clib_memset (mp, 0, sizeof (*mp));                          \
    mp->_vl_msg_id = ntohs (VL_API_##T+__plugin_msg_base);      \
    mp->client_index = vam->my_client_index;			\
} while(0);

/**
 * Wait for result and retry if necessary. The retry is necessary because there could be unsolicited
 * events causing vl_socket_client_read to return before the expected result is received. If
 * vam->result_ready is not set, which should be set when API callback function is called, then
 * it means we get some unsolicited events and we need to retry.
 *
 * The reply message queue can be saturated when there are lots of events. Use a dynamic timeout:
 *   - Hard cap: 10 seconds total wait time. Tolerates large bursts of unsolicited events that
 *     delay processing of the actual reply.
 *   - Idle cap: 1 second since the last successfully processed message. Each time a message is
 *     processed (even an unsolicited one) the idle deadline is extended by 1 second, up to the
 *     hard cap.
 *   - vl_socket_client_read is called with a 1 second wait so it returns frequently while
 *     messages are being drained, allowing the WR loop to refresh the idle deadline and re-check
 *     result_ready promptly.
 *   - The loop breaks when we get the expected reply (vam->result_ready == 1), the 10 second hard
 *     cap is reached, or 1 second elapses with no new message processed.
 */
#define WR(ret)                                                 \
do {                                                            \
    f64 start_time = vat_time_now (vam);                        \
    f64 hard_deadline = start_time + 10.0;                      \
    f64 idle_deadline = start_time + 1.0;                       \
    socket_client_main_t *scm = vam->socket_client_main;        \
    int _wr_rv;                                                 \
    ret = -99;                                                  \
    while (1) {                                                 \
        f64 now = vat_time_now (vam);                           \
        if (now >= hard_deadline || now >= idle_deadline)       \
            break;                                              \
        if (scm && scm->socket_enable) {                        \
            _wr_rv = vl_socket_client_read (1);                 \
            if (_wr_rv == 0) {                                  \
                idle_deadline = vat_time_now (vam) + 1.0;       \
                if (idle_deadline > hard_deadline)              \
                    idle_deadline = hard_deadline;              \
            }                                                   \
        }                                                       \
        if (vam->result_ready == 1) {                           \
            ret = vam->retval;                                  \
            break;                                              \
        }                                                       \
        vat_suspend (vam->vlib_main, 1e-5);                     \
    }                                                            \
} while(0);

/*
 * Event-connection variants of M / S / PING / WR.
 *
 * The asynchronous VPP event stream is carried on a dedicated binary-API
 * socket (event_socket_client_main / vat_event_main) that is independent of
 * the synchronous request/reply socket used by the command path. These macros
 * therefore operate on the explicit "scm" passed via vam->socket_client_main
 * using the vl_socket_client_*2() APIs instead of the global-socket helpers.
 */
#define M_EV(T, mp)                                             \
do {                                                            \
    socket_client_main_t *scm = vam->socket_client_main;        \
    vam->result_ready = 0;                                      \
    if (scm && scm->socket_enable)                              \
        mp = vl_socket_client_msg_alloc2 (scm, (int)sizeof(*mp)); \
    else                                                        \
        mp = vl_msg_api_alloc_as_if_client((int)sizeof(*mp));   \
    clib_memset (mp, 0, sizeof (*mp));                          \
    mp->_vl_msg_id = ntohs (VL_API_##T+__plugin_msg_base);      \
    mp->client_index = vam->my_client_index;                    \
} while(0);

#define PING_EV(mp_ping)                                        \
do {                                                            \
    socket_client_main_t *scm = vam->socket_client_main;        \
    if (scm && scm->socket_enable)                              \
        mp_ping = vl_socket_client_msg_alloc2 (scm, (int)sizeof (*mp_ping)); \
    else                                                        \
        mp_ping = vl_msg_api_alloc_as_if_client ((int)sizeof (*mp_ping)); \
    clib_memset (mp_ping, 0, sizeof (*mp_ping));                \
    mp_ping->_vl_msg_id = htons (VL_API_CONTROL_PING + 1);      \
    mp_ping->client_index = vam->my_client_index;               \
    vam->result_ready = 0;                                      \
    if (scm)                                                    \
        scm->control_pings_outstanding++;                       \
} while(0);

#define S_EV(mp)                                                \
do {                                                            \
    socket_client_main_t *scm = vam->socket_client_main;        \
    if (scm && scm->socket_enable)                              \
        vl_socket_client_write2 (scm);                          \
    else                                                        \
        vl_msg_api_send_shmem (vam->vl_input_queue, (u8 *)&mp); \
} while (0);

#define WR_EV(ret)                                              \
do {                                                            \
    f64 start_time = vat_time_now (vam);                        \
    f64 hard_deadline = start_time + 10.0;                      \
    f64 idle_deadline = start_time + 1.0;                       \
    socket_client_main_t *scm = vam->socket_client_main;        \
    ret = -99;                                                  \
    while (1) {                                                 \
        f64 now = vat_time_now (vam);                           \
        if (now >= hard_deadline || now >= idle_deadline)       \
            break;                                              \
        if (scm && scm->socket_enable) {                        \
            int _wr_rv = vl_socket_client_read2 (scm, 1);     \
            if (_wr_rv < 0) {                                   \
                ret = _wr_rv;                                   \
                break;                                          \
            }                                                   \
            if (_wr_rv == 0) {                                  \
                idle_deadline = vat_time_now (vam) + 1.0;       \
                if (idle_deadline > hard_deadline)              \
                    idle_deadline = hard_deadline;              \
            }                                                   \
        }                                                       \
        if (vam->result_ready == 1) {                           \
            ret = vam->retval;                                  \
            break;                                              \
        }                                                       \
        vat_suspend (vam->vlib_main, 1e-5);                     \
    }                                                           \
} while(0);

#define VPP_MAX_CTX 16
#define VPP_CTX_INDEX_MASK 0xff
#define VPP_CTX_GENERATION_SHIFT 8
/* Context index 0 is reserved to mean "no/invalid context"; valid indices are 1..VPP_MAX_CTX-1. */
#define VPP_INVALID_CTX_INDEX 0
typedef struct _vpp_index_map_ {
    uint32_t index_map;
    uintptr_t ptr[VPP_MAX_CTX];
    uint32_t generation[VPP_MAX_CTX];
} vpp_index_map_t;

static vpp_index_map_t idx_map;

static vpp_event_queue_t vpp_ev_queue, *vpp_evq_p;

static void vpp_ev_enqueue (vpp_event_info_t *ev)
{
    *vpp_evq_p->tail = ev;
    ev->next = NULL;
    vpp_evq_p->tail = &ev->next;
}

vpp_event_info_t * vpp_ev_dequeue ()
{
    vpp_event_info_t *evp;

    evp = vpp_evq_p->head;
    if (evp) {
        vpp_evq_p->head = vpp_evq_p->head->next;
    }
    if (vpp_evq_p->head == NULL) {
        vpp_evq_p->tail = &vpp_evq_p->head;
    }

    return evp;
}

void vpp_ev_free (vpp_event_info_t *ev)
{
    free(ev);
}

static void vpp_evq_init ()
{
    vpp_evq_p = &vpp_ev_queue;

    vpp_evq_p->head = NULL;
    vpp_evq_p->tail = &vpp_evq_p->head;
    vpp_evq_p->free = vpp_ev_free;
}

static int vpp_acl_counters_enable_disable(bool enable);
static int vpp_intf_events_enable_disable(bool enable);
static int vpp_bfd_events_enable_disable(bool enable);
static int vpp_l2_macs_events_enable_disable(bool enable);
static int vpp_event_client_setup(void);
static int vpp_event_connect(void);
static int vpp_event_reconnect(void);
static int vpp_bfd_udp_enable_multihop();
static int vpp_lcp_ethertype_enable(u16 ethertype);

static pthread_mutex_t vpp_mutex;

void vpp_mutex_lock_init ()
{
    /*
     * Recursive so the command path can nest EVENT_LOCK inside VPP_LOCK (e.g.
     * event registration/reconnect issued while holding VPP_LOCK). EVENT_LOCK
     * now maps onto this same mutex (see EVENT_LOCK below): the command path and
     * the background event thread both allocate on VPP's process-global,
     * non-thread-safe clib heap, so they must be mutually exclusive to avoid
     * heap corruption (os_panic in clib_mem_heap_realloc_aligned).
     */
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&vpp_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}

void vpp_mutex_lock ()
{
    pthread_mutex_lock(&vpp_mutex);
}

void vpp_mutex_unlock ()
{
    pthread_mutex_unlock(&vpp_mutex);
}

#define VPP_LOCK() vpp_mutex_lock()
#define VPP_UNLOCK() vpp_mutex_unlock()

/*
 * Legacy dedicated event-connection mutex. No longer used for locking: EVENT_LOCK
 * now maps onto the recursive vpp_mutex (see EVENT_LOCK below) so that command-path
 * and event-thread clib allocations are mutually exclusive on VPP's shared,
 * non-thread-safe clib heap. Retained only to keep the init/teardown surface
 * unchanged; kept unused otherwise.
 */
static pthread_mutex_t vpp_event_mutex;

void vpp_event_mutex_lock_init ()
{
    pthread_mutex_init(&vpp_event_mutex, NULL);
}

void vpp_event_mutex_lock ()
{
    pthread_mutex_lock(&vpp_event_mutex);
}

void vpp_event_mutex_unlock ()
{
    pthread_mutex_unlock(&vpp_event_mutex);
}

/*
 * EVENT_LOCK maps onto the same recursive vpp_mutex as VPP_LOCK. The event
 * connection (vat_event_main) and the command connection (vat_main) both
 * allocate on VPP's process-global, non-thread-safe clib heap; a background
 * event-thread clib allocation racing a command-thread clib allocation corrupts
 * the heap and crashes (os_panic in clib_mem_heap_realloc_aligned). Serializing
 * every VPP client/clib operation under one recursive mutex prevents that. The
 * mutex is recursive so the command path may still nest EVENT_LOCK inside
 * VPP_LOCK (event registration/reconnect). No command operation blocks waiting
 * on an unsolicited event, so this single lock cannot deadlock.
 */
#define EVENT_LOCK() vpp_mutex_lock()
#define EVENT_UNLOCK() vpp_mutex_unlock()

/*
 * Leaf lock protecting the shared interface lookup tables
 * (vat_main.sw_if_index_by_interface_name, interface_name_by_sw_index and
 * link_speed_by_sw_index). These tables are read and written from both the
 * synchronous command path and the asynchronous event handler. All mutations,
 * including sub-interface cache updates after API replies, must hold VPP_LOCK
 * and this lock. Some lookups run outside the connection lock, so VPP_LOCK
 * alone is not sufficient to protect a concurrent write/rehash/free.
 *
 * Lock ordering: this is a leaf lock. It may be acquired while holding
 * VPP_LOCK or EVENT_LOCK, but code holding it must never acquire VPP_LOCK,
 * EVENT_LOCK, or re-acquire this lock (keep the critical sections to the raw
 * hash operations only). Do not hold it while dispatching VPP replies, whose
 * handlers acquire it. Statically initialized so it is valid before
 * any thread (including the background event thread) starts.
 */
static pthread_mutex_t vpp_intf_table_mutex = PTHREAD_MUTEX_INITIALIZER;

#define INTF_TABLE_LOCK() pthread_mutex_lock(&vpp_intf_table_mutex)
#define INTF_TABLE_UNLOCK() pthread_mutex_unlock(&vpp_intf_table_mutex)

/*
 * Right now configuration is done synchronously in a single thread.
 * When the need arises for multiple requests in pipeline we can move to a pool to
 * allocate index.
 */
static uint32_t alloc_index ()
{
    /* idx starts at 1 because index 0 (VPP_INVALID_CTX_INDEX) is reserved. */
    for (uint32_t idx = 1; idx < VPP_MAX_CTX; idx++) {
        uint32_t mask = (uint32_t)(1 << idx);
        if ((idx_map.index_map & mask) == 0) {
            idx_map.index_map |= mask;
            return idx;
        }
    }

    return VPP_INVALID_CTX_INDEX;
}

static uint32_t store_ptr (void *ptr)
{
    uint32_t idx = alloc_index();

    if (idx == VPP_INVALID_CTX_INDEX) {
        return VPP_INVALID_CTX_INDEX;
    }

    idx_map.ptr[idx] = (uintptr_t) ptr;

    return (idx_map.generation[idx] << VPP_CTX_GENERATION_SHIFT) | idx;
}

static void release_index (uint32_t context)
{
    uint32_t idx = context & VPP_CTX_INDEX_MASK;

    if (idx == VPP_INVALID_CTX_INDEX || idx >= VPP_MAX_CTX) {
        return;
    }

    idx_map.ptr[idx] = (uintptr_t) NULL;
    idx_map.index_map &= ~((uint32_t)(1 << idx));
    idx_map.generation[idx]++;
}

static uintptr_t get_index_ptr (uint32_t context)
{
    uint32_t idx = context & VPP_CTX_INDEX_MASK;
    uint32_t generation = context >> VPP_CTX_GENERATION_SHIFT;

    if (idx == VPP_INVALID_CTX_INDEX || idx >= VPP_MAX_CTX) {
        return (uintptr_t) NULL;
    }

    if (generation != idx_map.generation[idx]) {
        return (uintptr_t) NULL;
    }

    return idx_map.ptr[idx];
}

vat_main_t vat_main;
uword *interface_name_by_sw_index = NULL;
uword *link_speed_by_sw_index = NULL;

/*
 * Dedicated binary-API connection for the asynchronous VPP event stream
 * (sw_interface_event / bfd events). Owned by the background event-polling
 * thread and isolated from the synchronous request/reply connection so the
 * unsolicited event flood cannot starve or deadlock the command path.
 */
static socket_client_main_t event_socket_client_main;
vat_main_t vat_event_main;

static int event_client_connected = 0;
static int event_mutex_initialized = 0;

/*
 * Per-thread "current" vat_main. Reply handlers run in the context of whatever
 * thread is reading its connection's socket; they use cur_vam() so that a reply
 * read on a given connection updates only that connection's result state.
 * Defaults to the command connection (&vat_main) when unset.
 */
static __thread vat_main_t *tl_cur_vam;

static inline vat_main_t *cur_vam (void)
{
    return tl_cur_vam ? tl_cur_vam : &vat_main;
}


f64
vat_time_now (vat_main_t * vam)
{
#if VPP_API_TEST_BUILTIN
  return vlib_time_now (vam->vlib_main);
#else
  return clib_time_now (&vam->clib_time);
#endif
}

void __clib_no_tail_calls
vat_suspend (vlib_main_t *vm, f64 interval)
{
    const struct timespec req = {0, 100000000};
    nanosleep(&req, NULL);
}

/*
 * vl_msg_api_set_handlers
 * preserve the old API for a while
*/
void
vl_msg_api_set_handlers (int id, const char *name, void *handler, void *cleanup,
                         void *endian, int size, unsigned char traced,
                         void *tojson, void *fromjson, void *calc_size)
{
    vl_msg_api_msg_config_t cfg;
    vl_msg_api_msg_config_t *c = &cfg;
    char* name_copy = strdup(name);
    clib_memset (c, 0, sizeof (*c));

    c->id = id;
    c->name = name_copy;
    c->handler = handler;
    c->cleanup = cleanup;
    c->endian = endian;
    c->traced = (u32)traced & 0x1;
    c->replay = 1;
    c->message_bounce = 0;
    c->is_mp_safe = 0;
    c->is_autoendian = 0;
    c->tojson = tojson;
    c->fromjson = fromjson;
    c->calc_size = calc_size;
    vl_msg_api_config (c);
    /* Do not free name_copy: vl_msg_api_config stores the pointer in
       m->name and in the msg_id_by_name hash table. Freeing it causes
       use-after-free when the hash does strcmp on existing keys. */
}

static bool vl_api_to_vpp_ip_addr(vl_api_address_t *vpp_addr, vpp_ip_addr_t *ipaddr)
{
    bool ret = true;
    if (vpp_addr->af == ADDRESS_IP4)
    {
        ipaddr->sa_family = AF_INET;
        struct sockaddr_in *ip4 = &(ipaddr->addr.ip4);
        memcpy(&(ip4->sin_addr.s_addr), &vpp_addr->un.ip4, sizeof(ip4->sin_addr.s_addr));

    }
    else if (vpp_addr->af == ADDRESS_IP6)
    {
        ipaddr->sa_family = AF_INET6;
        struct sockaddr_in6 *ip6 = &(ipaddr->addr.ip6);
        memcpy(&(ip6->sin6_addr.s6_addr), &vpp_addr->un.ip6, sizeof(ip6->sin6_addr.s6_addr));
    }
    else
    {
        return false;
    }
    return ret;
}

static bool vpp_to_vl_api_ip_addr(vl_api_address_t *vpp_addr, vpp_ip_addr_t *ipaddr)
{
    bool ret = true;
    if (ipaddr->sa_family == AF_INET)
    {
        struct sockaddr_in *ip4 = &(ipaddr->addr.ip4);
        vpp_addr->af = ADDRESS_IP4;
        memcpy(&vpp_addr->un.ip4, &ip4->sin_addr.s_addr, sizeof(vpp_addr->un.ip4));
    }
    else if (ipaddr->sa_family == AF_INET6)
    {
        struct sockaddr_in6 *ip6 = &(ipaddr->addr.ip6);
        vpp_addr->af = ADDRESS_IP6;
        memcpy(&vpp_addr->un.ip6, &ip6->sin6_addr.s6_addr, sizeof(vpp_addr->un.ip6));
    }
    else
    {
        return false;
    }
    return ret;
}

static bool vpp_to_vl_api_ip6_address(vl_api_ip6_address_t *vpp_addr, vpp_ip_addr_t *ipaddr)
{
    bool ret = true;
    if (ipaddr->sa_family == AF_INET)
    {
        return false;
    }
    else if (ipaddr->sa_family == AF_INET6)
    {
        struct sockaddr_in6 *ip6 = &(ipaddr->addr.ip6);
        memcpy(vpp_addr, &ip6->sin6_addr.s6_addr, sizeof(vl_api_ip6_address_t));
    }
    else
    {
        return false;
    }
    return ret;
}

void
vl_noop_handler (void *mp)
{
}

static void set_reply_status (int retval)
{
    vat_main_t *vam = cur_vam();

    if (vam->async_mode)
    {
        vam->async_errors += (retval < 0);
    }
    else
    {
        vam->retval = retval;
        vam->result_ready = 1;
    }
}

static void set_reply_sw_if_index (vl_api_interface_index_t sw_if_index)
{
    vat_main_t *vam = cur_vam();
    vam->sw_if_index = sw_if_index;
}

/*
 * A request tagged with a store_ptr() context completes only on its own
 * reply. A reply to an earlier request that timed out, whose context was
 * released, completes nothing, so it can't end the WR() of the request now
 * pending.
 */
static void complete_tagged_reply (uint32_t context, int retval)
{
    if (!get_index_ptr(context)) {
        return;
    }
    release_index(context);
    set_reply_status(retval);
}

/*
 * The result of a request tagged with context, once WR() is done. If its own
 * reply didn't complete it, WR() timed out or another request's reply ended
 * it: release the context, so that its reply, should it come later, completes
 * nothing, and fail the request.
 */
static int finish_tagged_request (uint32_t context, int ret)
{
    if (get_index_ptr(context)) {
        release_index(context);
        return ret ? ret : -EAGAIN;
    }

    return ret;
}

/*
 * Context of the last control ping reply read. Every read holds vpp_mutex, so
 * a request that tags its ping can tell the reply to it from one left over
 * from an earlier request that timed out (see vpp_l2fib_dump()).
 */
static uint32_t last_ping_reply_context;
static int last_ping_reply_status;

static void
vl_api_control_ping_reply_t_handler (vl_api_control_ping_reply_t *mp)
{
  vat_main_t *vam = cur_vam();

  last_ping_reply_context = mp->context;
  last_ping_reply_status = (int)ntohl ((uint32_t)mp->retval);
  set_reply_status(last_ping_reply_status);

  if (vam->socket_client_main)
    vam->socket_client_main->control_pings_outstanding--;
}

static void
vl_api_want_interface_events_reply_t_handler (vl_api_want_interface_events_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_event_t_handler (vl_api_sw_interface_event_t *mp)
{
    uint32_t flags, sw_if_index;
    uword *ptr;

    sw_if_index = ntohl(mp->sw_if_index);

    /*
     * Copy the interface name out while holding the table lock; the pointer
     * returned by hash_get points into interface_name_by_sw_index, which the
     * command path may concurrently rewrite/free under VPP_LOCK.
     */
    char hw_ifname[64];
    INTF_TABLE_LOCK();
    ptr = hash_get(interface_name_by_sw_index, sw_if_index);
    if (NULL == ptr) {
        INTF_TABLE_UNLOCK();
        SAIVPP_INFO("vpp cannot get interface name for sw index %u", sw_if_index);
        return;
    }
    snprintf(hw_ifname, sizeof(hw_ifname), "%s", (const char *) ptr[0]);
    INTF_TABLE_UNLOCK();

    flags = ntohl(mp->flags);
    if (flags & IF_STATUS_API_FLAG_ADMIN_UP &&
        !(flags & IF_STATUS_API_FLAG_LINK_UP)) {
        return;
    }
    bool link_up;
    if (flags & IF_STATUS_API_FLAG_LINK_UP) {
        link_up = true;
    } else {
        link_up = false;
    }
    SAIVPP_INFO("Sending vpp link %s event for interface %s index %u",
		link_up ? "UP" : "DOWN", hw_ifname, sw_if_index);

    vpp_event_info_t *evinfo;
    evinfo = calloc(1, sizeof(*evinfo));

    if (evinfo) {
        evinfo->type = VPP_INTF_LINK_STATUS;
        vpp_intf_status_t *stp = &evinfo->data.intf_status;

        stp->link_up = link_up;
        snprintf(stp->hwif_name, sizeof(stp->hwif_name), "%s", hw_ifname);

        vpp_ev_enqueue(evinfo);
    }
}

typedef struct {
    vpp_interface_state_t state;
    bool found;
} interface_state_query_t;

static void
vl_api_sw_interface_details_t_handler (vl_api_sw_interface_details_t *mp)
{
  if (mp->context) {
      interface_state_query_t *query = (interface_state_query_t *) get_index_ptr(mp->context);
      if (!query) {
          return;
      }
      query->state.link_up = (ntohl(mp->flags) & IF_STATUS_API_FLAG_LINK_UP) != 0;
      query->state.admin_up = (ntohl(mp->flags) & IF_STATUS_API_FLAG_ADMIN_UP) != 0;
      for (size_t i = 0; i < 4; ++i) {
          query->state.mtu[i] = ntohl(mp->mtu[i]);
      }
      query->found = true;
      return;
  }
  vat_main_t *vam = &vat_main;
  u8 *s = format (0, "%s%c", mp->interface_name, 0);

  INTF_TABLE_LOCK();
  hash_set_mem (vam->sw_if_index_by_interface_name, s,
                ntohl (mp->sw_if_index));
  hash_set (interface_name_by_sw_index, ntohl (mp->sw_if_index), s);

  /* Save link speed (in Kbps) per interface */
  hash_set (link_speed_by_sw_index, ntohl (mp->sw_if_index), ntohl (mp->link_speed));
  INTF_TABLE_UNLOCK();

  /* In sub interface case, fill the sub interface table entry */
  if (mp->sw_if_index != mp->sup_sw_if_index)
    {
      sw_interface_subif_t *sub = NULL;

      vec_add2 (vam->sw_if_subif_table, sub, 1);

      vec_validate (sub->interface_name, strlen ((char *) s) + 1);
      strncpy ((char *) sub->interface_name, (char *) s,
               vec_len (sub->interface_name));
      sub->sw_if_index = ntohl (mp->sw_if_index);
      sub->sub_id = ntohl (mp->sub_id);

      sub->raw_flags = (u16)ntohl (mp->sub_if_flags & SUB_IF_API_FLAG_MASK_VNET);

      sub->sub_number_of_tags = mp->sub_number_of_tags;
      sub->sub_outer_vlan_id = ntohs (mp->sub_outer_vlan_id);
      sub->sub_inner_vlan_id = ntohs (mp->sub_inner_vlan_id);

      /* vlan tag rewrite */
      sub->vtr_op = ntohl (mp->vtr_op);
      sub->vtr_push_dot1q = ntohl (mp->vtr_push_dot1q);
      sub->vtr_tag1 = ntohl (mp->vtr_tag1);
      sub->vtr_tag2 = ntohl (mp->vtr_tag2);
    }
}

static void
vl_api_create_loopback_instance_reply_t_handler (
    vl_api_create_loopback_instance_reply_t * msg)
{
    /*set_reply_sw_if_index(ntohl(msg->sw_if_index));*/
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_delete_loopback_reply_t_handler (
    vl_api_delete_loopback_reply_t * msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_create_subif_reply_t_handler (vl_api_create_subif_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (msg->context) {
      u32 *swif_idx = (u32 *) get_index_ptr(msg->context);
      if (swif_idx) {
        *swif_idx = ntohl(msg->sw_if_index);
      }
      release_index(msg->context);
    }
}

static void
vl_api_delete_subif_reply_t_handler (vl_api_delete_subif_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_set_table_reply_t_handler (vl_api_sw_interface_set_table_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_get_table_reply_t_handler (vl_api_sw_interface_get_table_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (msg->context) {
        uint32_t *vrf_id = (uint32_t *) get_index_ptr(msg->context);
        if (vrf_id) {
            *vrf_id = ntohl(msg->vrf_id);
        }
    }

    SAIVPP_DEBUG("sw interface get table %s(%d) vrf_id=%u",
                 retval ? "failed" : "successful", retval, ntohl(msg->vrf_id));
}

static void
vl_api_sw_interface_add_del_address_reply_t_handler (vl_api_sw_interface_add_del_address_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_set_flags_reply_t_handler (vl_api_sw_interface_set_flags_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_set_promisc_reply_t_handler (vl_api_sw_interface_set_promisc_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_set_ip_directed_broadcast_reply_t_handler (
    vl_api_sw_interface_set_ip_directed_broadcast_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_set_mtu_reply_t_handler (vl_api_sw_interface_set_mtu_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}
static void
vl_api_sw_interface_set_link_speed_reply_t_handler (vl_api_sw_interface_set_link_speed_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}
static void
vl_api_sw_interface_set_mac_address_reply_t_handler (vl_api_sw_interface_set_mac_address_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_set_unnumbered_reply_t_handler (vl_api_sw_interface_set_unnumbered_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    SAIVPP_DEBUG("sw interface unnumbered set %s(%d)", retval ? "failed" : "successful", retval);
}
static void
vl_api_hw_interface_set_mtu_reply_t_handler (vl_api_hw_interface_set_mtu_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_ip_table_add_del_reply_t_handler (vl_api_ip_table_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_ip_route_add_del_reply_t_handler (vl_api_ip_route_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    if (msg->context) {
        uint32_t *stats_index = (uint32_t *) get_index_ptr(msg->context);
        if (!stats_index) {
            return;
        }
        set_reply_status(retval);
        if (stats_index && retval == 0) {
            *stats_index = ntohl(msg->stats_index);
        }
        release_index(msg->context);
    } else {
        set_reply_status(retval);
    }
}

static void
vl_api_ip_mroute_add_del_reply_t_handler (vl_api_ip_mroute_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_ip6_enable_disable_reply_t_handler(
    vl_api_sw_interface_ip6_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_set_ip_flow_hash_v2_reply_t_handler (vl_api_ip_route_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_set_ip_flow_hash_router_id_reply_t_handler (vl_api_set_ip_flow_hash_router_id_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_ip_neighbor_add_del_reply_t_handler (vl_api_ip_neighbor_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bridge_domain_add_del_reply_t_handler (vl_api_bridge_domain_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}
static void
vl_api_sw_interface_set_l2_bridge_reply_t_handler (vl_api_sw_interface_set_l2_bridge_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}
static void
vl_api_l2_interface_vlan_tag_rewrite_reply_t_handler (vl_api_l2_interface_vlan_tag_rewrite_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}
static void
vl_api_bvi_create_reply_t_handler (vl_api_bvi_create_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bvi_delete_reply_t_handler (vl_api_bvi_delete_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bridge_flags_reply_t_handler (vl_api_bridge_flags_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bridge_domain_set_mac_age_reply_t_handler (vl_api_bridge_domain_set_mac_age_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    complete_tagged_reply(msg->context, retval);
}

static void
vl_api_l2_flags_reply_t_handler (vl_api_l2_flags_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_l2fib_add_del_reply_t_handler (vl_api_l2fib_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}
static void
vl_api_l2fib_flush_all_reply_t_handler (vl_api_l2fib_flush_all_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}
static void
vl_api_l2fib_flush_int_reply_t_handler (vl_api_l2fib_flush_int_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_l2fib_flush_bd_reply_t_handler (vl_api_l2fib_flush_bd_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

/* ----- WANT_L2_MACS_EVENTS2: push-based MAC learn/age/move notifications ----- */

static vpp_mac_event_cb_fn g_mac_event_cb = NULL;
static void *g_mac_event_ctx = NULL;

#define VPP_MAC_EVENT_BATCH_MAX 128
static vpp_mac_event_t g_mac_event_batch[VPP_MAC_EVENT_BATCH_MAX];

static void
vl_api_want_l2_macs_events2_reply_t_handler (vl_api_want_l2_macs_events2_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_l2fib_set_scan_delay_reply_t_handler (vl_api_l2fib_set_scan_delay_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

/*
 * Handler for unsolicited L2_MACS_EVENT notifications pushed by VPP on the
 * event socket. Runs under EVENT_LOCK on the thread reading that socket
 * (normally the vpp event thread) — MUST NOT acquire the saivpp main
 * mutex.  Callers register a callback that enqueues the event for safe
 * processing on a thread that holds the mutex.
 */
static void
vl_api_l2_macs_event_t_handler (vl_api_l2_macs_event_t *mp)
{
    if (!g_mac_event_cb)
        return;

    u32 n = ntohl(mp->n_macs);
    if (n == 0) return;

    // Process the full batch in chunks to avoid dropping FDB state deltas.
    for (u32 off = 0; off < n; off += VPP_MAC_EVENT_BATCH_MAX)
    {
        u32 chunk = n - off;
        if (chunk > VPP_MAC_EVENT_BATCH_MAX)
            chunk = VPP_MAC_EVENT_BATCH_MAX;

        for (u32 i = 0; i < chunk; i++) {
            vl_api_mac_entry_t *e = &mp->mac[off + i];
            memcpy(g_mac_event_batch[i].mac, e->mac_addr, 6);
            g_mac_event_batch[i].sw_if_index = ntohl(e->sw_if_index);
            /*
             * mac_entry.action is a 4-byte vl_api_mac_event_action_t that VPP
             * sends in network byte order, exactly like sw_if_index above:
             *   l2fib_scan(): mp->mac[evt_idx].action = htonl(...action);
             * Casting the raw field to uint8_t without ntohl() truncates to the
             * least significant byte, which on little-endian hosts is 0 for every
             * non-zero action:
             *   ADD    (0) -> htonl(0) = 0x00000000 -> 0 -> ADD    (correct by luck)
             *   DELETE (1) -> htonl(1) = 0x01000000 -> 0 -> ADD    (WRONG)
             *   MOVE   (2) -> htonl(2) = 0x02000000 -> 0 -> ADD    (WRONG)
             * i.e. aged-out and flushed MACs were reported to SONiC as LEARNED,
             * repopulating ASIC_DB/STATE_DB with entries VPP had just deleted.
             */
            g_mac_event_batch[i].action = (uint8_t)ntohl((uint32_t)e->action);
        }
        g_mac_event_cb(g_mac_event_batch, chunk, g_mac_event_ctx);
    }
}

/*
 * Tell the MAC event consumer that events may have been lost (see
 * VPP_MAC_ACTION_RESYNC). Delivered like an event batch, through the callback
 * under EVENT_LOCK, so it is ordered with the events around it.
 */
static void
vpp_mac_events_resync (void)
{
    vpp_mac_event_t ev;

    memset(&ev, 0, sizeof(ev));
    ev.sw_if_index = ~0u;
    ev.action = VPP_MAC_ACTION_RESYNC;

    EVENT_LOCK();
    if (g_mac_event_cb)
        g_mac_event_cb(&ev, 1, g_mac_event_ctx);
    EVENT_UNLOCK();
}

/* l2_fib_table_dump accumulator, passed to the details handler via context */
typedef struct {
    vpp_l2fib_entry_t *entries; /* clib vector */
} l2fib_dump_ctx_t;

static void
vl_api_l2_fib_table_details_t_handler (vl_api_l2_fib_table_details_t *mp)
{
    vpp_l2fib_entry_t e;

    if (!mp->context)
        return;

    l2fib_dump_ctx_t *ctx = (l2fib_dump_ctx_t *) get_index_ptr(mp->context);
    if (!ctx)
        return;

    memcpy(e.mac, mp->mac, sizeof(e.mac));
    e.bd_id = ntohl(mp->bd_id);
    e.sw_if_index = ntohl(mp->sw_if_index);
    e.is_static = mp->static_mac || mp->filter_mac || mp->bvi_mac;
    vec_add1(ctx->entries, e);
}

/* ----- end WANT_L2_MACS_EVENTS2 handlers (implementations below) ----- */

static void
vl_api_bfd_udp_add_reply_t_handler (vl_api_bfd_udp_add_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bfd_udp_del_reply_t_handler (vl_api_bfd_udp_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_want_bfd_events_reply_t_handler (vl_api_want_bfd_events_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bfd_udp_enable_multihop_reply_t_handler (vl_api_bfd_udp_enable_multihop_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_nat44_ed_plugin_enable_disable_reply_t_handler(vl_api_nat44_ed_plugin_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_nat44_forwarding_enable_disable_reply_t_handler(vl_api_nat44_forwarding_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_nat44_ed_add_del_output_interface_reply_t_handler(vl_api_nat44_ed_add_del_output_interface_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_nat44_add_del_static_mapping_v2_reply_t_handler(vl_api_nat44_add_del_static_mapping_v2_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

typedef struct {
    vpp_nat44_session_cb_fn cb;
    void *ctx;
} nat44_session_dump_ctx_t;

static void
vl_api_nat44_user_session_v3_details_t_handler(vl_api_nat44_user_session_v3_details_t *mp)
{
    if (!mp->context)
        return;

    nat44_session_dump_ctx_t *dctx = (nat44_session_dump_ctx_t *) get_index_ptr(mp->context);
    if (!dctx || !dctx->cb)
        return;

    vpp_nat44_session_t s;

    memset(&s, 0, sizeof(s));
    memcpy(&s.inside_addr, mp->inside_ip_address, 4);
    memcpy(&s.outside_addr, mp->outside_ip_address, 4);
    memcpy(&s.ext_host_addr, mp->ext_host_address, 4);
    s.inside_port = ntohs(mp->inside_port);
    s.outside_port = ntohs(mp->outside_port);
    s.ext_host_port = ntohs(mp->ext_host_port);
    s.protocol = ntohs(mp->protocol);
    s.is_static = (mp->flags & NAT_IS_STATIC) != 0;
    s.total_bytes = clib_net_to_host_u64(mp->total_bytes);
    s.total_pkts = ntohl(mp->total_pkts);

    dctx->cb(&s, dctx->ctx);
}

static void
vl_api_sflow_enable_disable_reply_t_handler(vl_api_sflow_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sflow_sampling_rate_set_reply_t_handler(vl_api_sflow_sampling_rate_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sflow_drop_monitoring_set_reply_t_handler(vl_api_sflow_drop_monitoring_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sflow_drop_policer_set_reply_t_handler(vl_api_sflow_drop_policer_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_ip2me_enable_disable_reply_t_handler(vl_api_sonic_ext_ip2me_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_iface_loopback_set_action_reply_t_handler(vl_api_sonic_ext_iface_loopback_set_action_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_tunnel_encap_ttl_set_reply_t_handler(vl_api_sonic_ext_tunnel_encap_ttl_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_subnet_decap_add_del_reply_t_handler(vl_api_sonic_ext_subnet_decap_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_feature_get_reply_t_handler(vl_api_sonic_ext_feature_get_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (msg->context) {
        bool *enabled = (bool *) get_index_ptr(msg->context);
        if (enabled) {
            *enabled = msg->enabled ? true : false;
        }
        release_index(msg->context);
    }
}

static void
vl_api_sonic_ext_macsec_port_add_del_reply_t_handler(
    vl_api_sonic_ext_macsec_port_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_macsec_sc_add_del_reply_t_handler(
    vl_api_sonic_ext_macsec_sc_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_macsec_sc_set_encoding_an_reply_t_handler(
    vl_api_sonic_ext_macsec_sc_set_encoding_an_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_macsec_sa_add_del_reply_t_handler(
    vl_api_sonic_ext_macsec_sa_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    if (!msg->context) {
        set_reply_status(retval);
        return;
    }

    uint32_t *sa_index = (uint32_t *) get_index_ptr(msg->context);

    if (!sa_index)
        return;

    *sa_index = ntohl(msg->sa_index);
    complete_tagged_reply(msg->context, retval);
}

static void
vl_api_sonic_ext_macsec_sa_clear_stats_reply_t_handler(
    vl_api_sonic_ext_macsec_sa_clear_stats_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_macsec_sa_set_xpn_reply_t_handler(
    vl_api_sonic_ext_macsec_sa_set_xpn_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bfd_udp_set_tos_reply_t_handler (vl_api_bfd_udp_set_tos_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sflow_interface_sampling_rate_set_reply_t_handler(vl_api_sflow_interface_sampling_rate_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sflow_interface_direction_set_reply_t_handler(vl_api_sflow_interface_direction_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bfd_udp_session_event_t_handler (vl_api_bfd_udp_session_event_t *msg)
{
  bool multihop = (htonl(msg->sw_if_index) == (uint32_t)~0);

    SAIVPP_INFO("Sending bfd state change event, multihop: %d, sw_if_index: %d, "
                "state: %d ",
                multihop, htonl(msg->sw_if_index), htonl(msg->state));

    vpp_event_info_t *evinfo;
    evinfo = calloc(1, sizeof(*evinfo));

    vpp_ip_addr_t vpp_local_addr, vpp_peer_addr;
    memset(&vpp_local_addr, 0, sizeof(vl_api_address_t));
    memset(&vpp_peer_addr, 0, sizeof(vl_api_address_t));

    if (evinfo) {
       evinfo->type = VPP_BFD_STATE_CHANGE;
       vpp_bfd_state_notif_t *bfd_notif = &evinfo->data.bfd_notif;

       bfd_notif->multihop = multihop;
       bfd_notif->sw_if_index = htonl(msg->sw_if_index);
       bfd_notif->state = htonl(msg->state);

        if(!((true == vl_api_to_vpp_ip_addr(&msg->local_addr, &bfd_notif->local_addr)) && \
             (true == vl_api_to_vpp_ip_addr(&msg->peer_addr, &bfd_notif->peer_addr))))
        {
            SAIVPP_ERROR("Invalid IP address passed from vpp for bfd event");
            return;
        }

       vpp_ev_enqueue(evinfo);
    }

    SAIVPP_INFO("BFD udp session event, multihop: %d, sw_if_index: %d, "
                 "state: %d ",
                 multihop, htonl(msg->sw_if_index), htonl(msg->state));
}

/* bfd_udp_session_dump accumulator, passed to the details handler via context */
typedef struct {
    vpp_bfd_state_notif_t *sessions; /* clib vector */
} bfd_session_dump_ctx_t;

static void
vl_api_bfd_udp_session_details_t_handler (vl_api_bfd_udp_session_details_t *mp)
{
    vpp_bfd_state_notif_t s;

    if (!mp->context)
        return;

    bfd_session_dump_ctx_t *ctx = (bfd_session_dump_ctx_t *) get_index_ptr(mp->context);
    if (!ctx)
        return;

    memset(&s, 0, sizeof(s));
    s.sw_if_index = ntohl(mp->sw_if_index);
    s.multihop = (s.sw_if_index == (uint32_t)~0);
    s.state = ntohl(mp->state);

    if (!vl_api_to_vpp_ip_addr(&mp->local_addr, &s.local_addr) ||
        !vl_api_to_vpp_ip_addr(&mp->peer_addr, &s.peer_addr))
    {
        SAIVPP_ERROR("Invalid IP address in a bfd session dump");
        return;
    }

    vec_add1(ctx->sessions, s);
}

static void
vl_api_bridge_domain_details_t_handler (vl_api_bridge_domain_details_t *mp)
{
    if (!mp->context)
    {
        return;
    }

    void *ptr = (void *) get_index_ptr(mp->context);
    if (!ptr)
    {
        return;
    }

    /* Legacy: treat context as u32 *member_count */
    u32 *member_count = (u32 *) ptr;
    *member_count = ntohl(mp->n_sw_ifs);
    SAIVPP_INFO("bridge member count: %d", ntohl(mp->n_sw_ifs));
}

static void
vl_api_vxlan_add_del_tunnel_v3_reply_t_handler (
    vl_api_vxlan_add_del_tunnel_v3_reply_t * msg)
{
    set_reply_sw_if_index(ntohl(msg->sw_if_index));

    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_ipip_add_tunnel_reply_t_handler(vl_api_ipip_add_tunnel_reply_t *msg)
{
    set_reply_sw_if_index(ntohl(msg->sw_if_index));

    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
    SAIVPP_DEBUG("ipip_add_tunnel handler: if_idx,%d,status,%d", ntohl(msg->sw_if_index), retval);
}

static void
vl_api_ipip_del_tunnel_reply_t_handler(vl_api_ipip_del_tunnel_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
    SAIVPP_DEBUG("ipip_del_tunnel handler: status,%d", retval);
}

/*
 * ip_address_dump result accumulator.
 * The details handler is called once per address in the W() loop.
 * We pass a pointer to this struct via context.
 */
typedef struct {
    uint32_t  target_sw_if_index;   /* OUT: sw_if_index that owns the IP, ~0 if not found */
    vpp_ip_addr_t search_ip;        /* IN:  the IP we are looking for */
} ip_addr_dump_ctx_t;

static void
vl_api_ip_address_details_t_handler(vl_api_ip_address_details_t *mp)
{
    if (!mp->context)
        return;

    ip_addr_dump_ctx_t *ctx = (ip_addr_dump_ctx_t *) get_index_ptr(mp->context);
    if (!ctx)
        return;

    /* Already found? Skip further processing */
    if (ctx->target_sw_if_index != (uint32_t)~0)
        return;

    /* Extract the address from the reply */
    vl_api_address_t *addr = &mp->prefix.address;
    if (ctx->search_ip.sa_family == AF_INET && addr->af == ADDRESS_IP4) {
        if (memcmp(&addr->un.ip4, &ctx->search_ip.addr.ip4.sin_addr, 4) == 0) {
            ctx->target_sw_if_index = ntohl(mp->sw_if_index);
        }
    } else if (ctx->search_ip.sa_family == AF_INET6 && addr->af == ADDRESS_IP6) {
        if (memcmp(&addr->un.ip6, &ctx->search_ip.addr.ip6.sin6_addr, 16) == 0) {
            ctx->target_sw_if_index = ntohl(mp->sw_if_index);
        }
    }
}

static void
vl_api_tunterm_acl_add_replace_reply_t_handler(vl_api_tunterm_acl_add_replace_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    uint32_t *tunterm_index = (uint32_t *) get_index_ptr(msg->context);
    if (!tunterm_index) {
        return;
    }
    set_reply_status(retval);
    *tunterm_index = ntohl(msg->tunterm_acl_index);

    release_index(msg->context);
}

static void
vl_api_tunterm_acl_del_reply_t_handler(vl_api_tunterm_acl_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_tunterm_acl_interface_add_del_reply_t_handler(vl_api_tunterm_acl_interface_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_copp_ifout_bind_reply_t_handler(vl_api_sonic_ext_copp_ifout_bind_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_copp_neighbor_miss_bind_reply_t_handler(
        vl_api_sonic_ext_copp_neighbor_miss_bind_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_copp_dhcp_bind_reply_t_handler(
        vl_api_sonic_ext_copp_dhcp_bind_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_copp_ip2me_addr_add_del_reply_t_handler(vl_api_sonic_ext_copp_ip2me_addr_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_copp_ip2me_bind_reply_t_handler(vl_api_sonic_ext_copp_ip2me_bind_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_copp_ip2me_bind_condition_reply_t_handler(vl_api_sonic_ext_copp_ip2me_bind_condition_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_copp_ttl_punt_bind_reply_t_handler(vl_api_sonic_ext_copp_ttl_punt_bind_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_egress_mirror_enable_disable_reply_t_handler(
    vl_api_sonic_ext_egress_mirror_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (retval) { SAIVPP_ERROR("sonic_ext egress mirror feature update failed(%d)", retval); }
    else { SAIVPP_INFO("sonic_ext egress mirror feature update successful"); }
}

static void
vl_api_sonic_ext_trim_global_set_reply_t_handler(vl_api_sonic_ext_trim_global_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    complete_tagged_reply(msg->context, retval);
}

static void
vl_api_sonic_ext_trim_dscp_map_set_reply_t_handler(vl_api_sonic_ext_trim_dscp_map_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    complete_tagged_reply(msg->context, retval);
}

static void
vl_api_sonic_ext_trim_queue_set_reply_t_handler(vl_api_sonic_ext_trim_queue_set_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    complete_tagged_reply(msg->context, retval);
}

static void
vl_api_sonic_ext_trim_counters_get_reply_t_handler(vl_api_sonic_ext_trim_counters_get_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    vpp_sonic_ext_trim_counters_t *out =
        (vpp_sonic_ext_trim_counters_t *) get_index_ptr(msg->context);

    if (!out) {
        return;
    }

    out->trim_sent = be64toh(msg->trim_sent);
    out->trim_drop = be64toh(msg->trim_drop);
    out->trim_admit_fail = be64toh(msg->trim_admit_fail);

    release_index(msg->context);
    set_reply_status(retval);
}

static void
vl_api_bond_create_reply_t_handler (vl_api_bond_create_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    if (msg->context) {
      u32 *swif_idx = (u32 *) get_index_ptr(msg->context);
      if (!swif_idx) {
          return;
      }
      set_reply_status(retval);
      *swif_idx = ntohl(msg->sw_if_index);
      release_index(msg->context);
    } else {
      set_reply_status(retval);
    }
}

static void
vl_api_bond_delete_reply_t_handler (vl_api_bond_delete_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bond_add_member_reply_t_handler (vl_api_bond_add_member_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_bond_detach_member_reply_t_handler (vl_api_bond_detach_member_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sr_localsid_add_del_v2_reply_t_handler(vl_api_sr_localsid_add_del_v2_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sr_policy_add_v2_reply_t_handler(vl_api_sr_policy_add_v2_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sr_policy_del_reply_t_handler(vl_api_sr_policy_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sr_steering_add_del_reply_t_handler(vl_api_sr_steering_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sr_set_encap_source_reply_t_handler(vl_api_sr_set_encap_source_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_span_enable_disable_reply_t_handler(vl_api_sw_interface_span_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (retval) { SAIVPP_ERROR("span enable/disable failed(%d)", retval); }
    else { SAIVPP_INFO("span enable/disable successful"); }
}

static void
vl_api_feature_enable_disable_reply_t_handler(vl_api_feature_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

/* classify API reply handlers */

static void vl_api_classify_add_del_table_reply_t_handler(
    vl_api_classify_add_del_table_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (msg->context) {
        uint32_t *table_index = (uint32_t *) get_index_ptr(msg->context);
        if (table_index) {
            *table_index = ntohl(msg->new_table_index);
        }
        release_index(msg->context);
    }
}

static void vl_api_classify_add_del_session_reply_t_handler(
    vl_api_classify_add_del_session_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void vl_api_classify_set_interface_l2_tables_reply_t_handler(
    vl_api_classify_set_interface_l2_tables_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

/* vlib API reply handler (get_next_index) */

static void vl_api_get_next_index_reply_t_handler(
    vl_api_get_next_index_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (msg->context) {
        uint32_t *next_index = (uint32_t *) get_index_ptr(msg->context);
        if (next_index) {
            *next_index = ntohl(msg->next_index);
        }
        release_index(msg->context);
    }
}

/* vlib API reply handler (add_node_next) */

static void vl_api_add_node_next_reply_t_handler(
    vl_api_add_node_next_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (msg->context) {
        uint32_t *next_index = (uint32_t *) get_index_ptr(msg->context);
        if (next_index) {
            *next_index = ntohl(msg->next_index);
        }
        release_index(msg->context);
    }
}

static void
vl_api_gre_tunnel_add_del_v2_reply_t_handler(vl_api_gre_tunnel_add_del_v2_reply_t *msg)
{
    set_reply_sw_if_index(ntohl(msg->sw_if_index));

    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (retval) { SAIVPP_ERROR("gre_tunnel_add_del_v2 handler failed(%d)", retval); }
    else { SAIVPP_INFO("gre_tunnel_add_del_v2 handler successful: if_idx,%d", ntohl(msg->sw_if_index)); }
}

static void
vl_api_sonic_ext_mirror_encap_fixup_enable_disable_reply_t_handler(
    vl_api_sonic_ext_mirror_encap_fixup_enable_disable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    if (retval) { SAIVPP_ERROR("sonic_ext mirror encap fixup update failed(%d)", retval); }
    else { SAIVPP_INFO("sonic_ext mirror encap fixup update successful"); }
}

/* policer API reply handlers */

static void vl_api_policer_add_reply_t_handler(vl_api_policer_add_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);

    uint32_t *policer_index = (uint32_t *) get_index_ptr(msg->context);
    if (policer_index) {
        *policer_index = ntohl(msg->policer_index);
    }

    release_index(msg->context);
}

static void vl_api_policer_del_reply_t_handler(vl_api_policer_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

#define vl_api_get_first_msg_id_reply_t_handler vl_noop_handler
#define vl_api_get_first_msg_id_reply_t_handler_json vl_noop_handler

#define MEMCLNT_MSG_ID(id)  VL_API_##id

#define foreach_vpe_base_api_reply_msg                   \
    _(MEMCLNT_MSG_ID(GET_FIRST_MSG_ID_REPLY), get_first_msg_id_reply) \
    _(MEMCLNT_MSG_ID(CONTROL_PING_REPLY), control_ping_reply)

static u16 interface_msg_id_base, memclnt_msg_id_base;
/*
 * __plugin_msg_base selects the message-id base for the message currently
 * being constructed. The command path and the dedicated event-connection path
 * run on different threads under different locks, so this must be thread-local
 * to avoid a data race between "set base" and the immediately following M()/PING().
 */
static __thread u16 __plugin_msg_base;
static u16 l2_msg_id_base, vxlan_msg_id_base, ipip_msg_id_base;
static u16 tunterm_msg_id_base;
static u16 sonic_ext_trim_msg_id_base;
static u16 sonic_ext_tunnel_msg_id_base;
static u16 bfd_msg_id_base;
static u16 sr_msg_id_base;
static u16 mpls_msg_id_base;
static u16 bond_msg_id_base;
static u16 span_msg_id_base;
static u16 feature_msg_id_base;
static u16 gre_msg_id_base;
static u16 classify_msg_id_base;
static u16 vlib_msg_id_base;

static void vpp_base_vpe_init(void)
{
#define _(N,n)                                                  \
    vl_msg_api_set_handlers(N+1,                                \
                            #n,                                 \
                            vl_api_##n##_t_handler,             \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_endian,              \
                            sizeof(vl_api_##n##_t), 1,          \
                            vl_api_##n##_t_tojson,              \
                            vl_api_##n##_t_fromjson,            \
                            vl_api_##n##_t_calc_size);

    foreach_vpe_base_api_reply_msg;
#undef _
}

#define INTERFACE_MSG_ID(id) \
    (VL_API_##id + interface_msg_id_base)

#define IP_MSG_ID(id) \
    (VL_API_##id + ip_msg_id_base)

#define IP_NBR_MSG_ID(id) \
    (VL_API_##id + ip_nbr_msg_id_base)

#define L2_MSG_ID(id) \
    (VL_API_##id + l2_msg_id_base)

#define BOND_MSG_ID(id) \
    (VL_API_##id + bond_msg_id_base)

#define BFD_MSG_ID(id) \
    (VL_API_##id + bfd_msg_id_base)

#define SPAN_MSG_ID(id) \
    (VL_API_##id + span_msg_id_base)

#define FEATURE_MSG_ID(id) \
    (VL_API_##id + feature_msg_id_base)

#define GRE_MSG_ID(id) \
    (VL_API_##id + gre_msg_id_base)

#define POLICER_MSG_ID(id) \
    (VL_API_##id + policer_msg_id_base)

#define CLASSIFY_MSG_ID(id) \
    (VL_API_##id + classify_msg_id_base)

#define VLIB_API_MSG_ID(id) \
    (VL_API_##id + vlib_msg_id_base)

#define SFLOW_MSG_ID(id) \
    (VL_API_##id + sflow_msg_id_base)

#define NAT44_ED_MSG_ID(id) \
    (VL_API_##id + nat44_ed_msg_id_base)

#define SONIC_EXT_SUBNET_DECAP_MSG_ID(id) \
    (VL_API_##id + sonic_ext_subnet_decap_msg_id_base)

#define foreach_vpe_sonic_ext_subnet_decap_api_reply_msg                \
    _(SONIC_EXT_SUBNET_DECAP_MSG_ID(SONIC_EXT_SUBNET_DECAP_ADD_DEL_REPLY), sonic_ext_subnet_decap_add_del_reply)

#define foreach_vpe_nat44_ed_api_reply_msg                              \
    _(NAT44_ED_MSG_ID(NAT44_ED_PLUGIN_ENABLE_DISABLE_REPLY), nat44_ed_plugin_enable_disable_reply) \
    _(NAT44_ED_MSG_ID(NAT44_FORWARDING_ENABLE_DISABLE_REPLY), nat44_forwarding_enable_disable_reply) \
    _(NAT44_ED_MSG_ID(NAT44_ED_ADD_DEL_OUTPUT_INTERFACE_REPLY), nat44_ed_add_del_output_interface_reply) \
    _(NAT44_ED_MSG_ID(NAT44_ADD_DEL_STATIC_MAPPING_V2_REPLY), nat44_add_del_static_mapping_v2_reply) \
    _(NAT44_ED_MSG_ID(NAT44_USER_SESSION_V3_DETAILS), nat44_user_session_v3_details)

#define foreach_vpe_ext_api_reply_msg                                   \
    _(INTERFACE_MSG_ID(SW_INTERFACE_DETAILS), sw_interface_details)     \
    _(INTERFACE_MSG_ID(CREATE_LOOPBACK_INSTANCE_REPLY), create_loopback_instance_reply) \
    _(INTERFACE_MSG_ID(DELETE_LOOPBACK_REPLY), delete_loopback_reply) \
    _(INTERFACE_MSG_ID(CREATE_SUBIF_REPLY), create_subif_reply) \
    _(INTERFACE_MSG_ID(DELETE_SUBIF_REPLY), delete_subif_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_TABLE_REPLY), sw_interface_set_table_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_GET_TABLE_REPLY), sw_interface_get_table_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_ADD_DEL_ADDRESS_REPLY), sw_interface_add_del_address_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_FLAGS_REPLY), sw_interface_set_flags_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_PROMISC_REPLY), sw_interface_set_promisc_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_IP_DIRECTED_BROADCAST_REPLY), sw_interface_set_ip_directed_broadcast_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_MTU_REPLY), sw_interface_set_mtu_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_LINK_SPEED_REPLY), sw_interface_set_link_speed_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_MAC_ADDRESS_REPLY), sw_interface_set_mac_address_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_SET_UNNUMBERED_REPLY), sw_interface_set_unnumbered_reply) \
    _(INTERFACE_MSG_ID(HW_INTERFACE_SET_MTU_REPLY), hw_interface_set_mtu_reply) \
    _(INTERFACE_MSG_ID(WANT_INTERFACE_EVENTS_REPLY), want_interface_events_reply) \
    _(INTERFACE_MSG_ID(SW_INTERFACE_EVENT), sw_interface_event) \
    _(IP_MSG_ID(IP_TABLE_ADD_DEL_REPLY), ip_table_add_del_reply) \
    _(IP_MSG_ID(IP_ROUTE_ADD_DEL_REPLY), ip_route_add_del_reply) \
    _(IP_MSG_ID(IP_MROUTE_ADD_DEL_REPLY), ip_mroute_add_del_reply) \
    _(IP_MSG_ID(SW_INTERFACE_IP6_ENABLE_DISABLE_REPLY), sw_interface_ip6_enable_disable_reply) \
    _(IP_MSG_ID(SET_IP_FLOW_HASH_V2_REPLY), set_ip_flow_hash_v2_reply)        \
    _(IP_MSG_ID(SET_IP_FLOW_HASH_ROUTER_ID_REPLY), set_ip_flow_hash_router_id_reply) \
    _(IP_MSG_ID(IP_ADDRESS_DETAILS), ip_address_details) \
    _(IP_NBR_MSG_ID(IP_NEIGHBOR_ADD_DEL_REPLY), ip_neighbor_add_del_reply) \
    _(L2_MSG_ID(BRIDGE_DOMAIN_ADD_DEL_REPLY), bridge_domain_add_del_reply) \
    _(L2_MSG_ID(SW_INTERFACE_SET_L2_BRIDGE_REPLY), sw_interface_set_l2_bridge_reply) \
    _(L2_MSG_ID(L2_INTERFACE_VLAN_TAG_REWRITE_REPLY), l2_interface_vlan_tag_rewrite_reply) \
    _(L2_MSG_ID(BRIDGE_DOMAIN_DETAILS), bridge_domain_details) \
    _(L2_MSG_ID(BVI_CREATE_REPLY), bvi_create_reply) \
    _(L2_MSG_ID(BVI_DELETE_REPLY), bvi_delete_reply) \
    _(L2_MSG_ID(BRIDGE_FLAGS_REPLY), bridge_flags_reply) \
    _(L2_MSG_ID(BRIDGE_DOMAIN_SET_MAC_AGE_REPLY), bridge_domain_set_mac_age_reply) \
    _(L2_MSG_ID(L2_FLAGS_REPLY), l2_flags_reply) \
    _(BOND_MSG_ID(BOND_CREATE_REPLY), bond_create_reply) \
    _(BOND_MSG_ID(BOND_DELETE_REPLY), bond_delete_reply) \
    _(BOND_MSG_ID(BOND_ADD_MEMBER_REPLY), bond_add_member_reply) \
    _(BOND_MSG_ID(BOND_DETACH_MEMBER_REPLY), bond_detach_member_reply) \
    _(L2_MSG_ID(L2FIB_ADD_DEL_REPLY), l2fib_add_del_reply) \
    _(L2_MSG_ID(L2FIB_FLUSH_ALL_REPLY), l2fib_flush_all_reply) \
    _(L2_MSG_ID(L2FIB_FLUSH_INT_REPLY), l2fib_flush_int_reply) \
    _(L2_MSG_ID(L2FIB_FLUSH_BD_REPLY), l2fib_flush_bd_reply) \
    _(L2_MSG_ID(WANT_L2_MACS_EVENTS2_REPLY), want_l2_macs_events2_reply) \
    _(L2_MSG_ID(L2_MACS_EVENT), l2_macs_event) \
    _(L2_MSG_ID(L2_FIB_TABLE_DETAILS), l2_fib_table_details) \
    _(L2_MSG_ID(L2FIB_SET_SCAN_DELAY_REPLY), l2fib_set_scan_delay_reply) \
    _(BFD_MSG_ID(BFD_UDP_ADD_REPLY), bfd_udp_add_reply) \
    _(BFD_MSG_ID(BFD_UDP_DEL_REPLY), bfd_udp_del_reply) \
    _(BFD_MSG_ID(BFD_UDP_SESSION_EVENT), bfd_udp_session_event) \
    _(BFD_MSG_ID(BFD_UDP_SESSION_DETAILS), bfd_udp_session_details) \
    _(BFD_MSG_ID(WANT_BFD_EVENTS_REPLY), want_bfd_events_reply) \
    _(BFD_MSG_ID(BFD_UDP_ENABLE_MULTIHOP_REPLY), bfd_udp_enable_multihop_reply) \
    _(BFD_MSG_ID(BFD_UDP_SET_TOS_REPLY), bfd_udp_set_tos_reply) \
    _(SPAN_MSG_ID(SW_INTERFACE_SPAN_ENABLE_DISABLE_REPLY), sw_interface_span_enable_disable_reply) \
    _(CLASSIFY_MSG_ID(CLASSIFY_ADD_DEL_TABLE_REPLY), classify_add_del_table_reply) \
    _(CLASSIFY_MSG_ID(CLASSIFY_ADD_DEL_SESSION_REPLY), classify_add_del_session_reply) \
    _(CLASSIFY_MSG_ID(CLASSIFY_SET_INTERFACE_L2_TABLES_REPLY), classify_set_interface_l2_tables_reply) \
    _(VLIB_API_MSG_ID(GET_NEXT_INDEX_REPLY), get_next_index_reply) \
    _(VLIB_API_MSG_ID(ADD_NODE_NEXT_REPLY), add_node_next_reply)


static u16 ip_msg_id_base, ip_nbr_msg_id_base, lcp_msg_id_base;
static u16 acl_msg_id_base;
/* ~0 when sonic_ext has no ACL extension API; see vpp_acl_add_replace(). */
static u16 sonic_ext_acl_msg_id_base = (u16) ~0;
static u16 sflow_msg_id_base;
/*
 * ~0 when VPP runs without nat_plugin.so: the NAT44 calls then fail with
 * -ENOTSUP instead of the connect asserting, so an image whose startup.conf
 * does not load the plugin keeps working without NAT.
 */
static u16 nat44_ed_msg_id_base = (u16) ~0;
static u16 sonic_ext_subnet_decap_msg_id_base = (u16) ~0;
static u16 sonic_ext_msg_id_base;
static u16 sonic_ext_copp_msg_id_base;
static u16 sonic_ext_macsec_msg_id_base;
static u16 policer_msg_id_base;

static void vpp_ext_vpe_init(void)
{
#define _(N,n)                                                  \
    vl_msg_api_set_handlers(N,                                  \
                            #n,                                 \
                            vl_api_##n##_t_handler,             \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_endian,              \
                            sizeof(vl_api_##n##_t), 1,          \
                            vl_api_##n##_t_tojson,              \
                            vl_api_##n##_t_fromjson,            \
                            vl_api_##n##_t_calc_size);

    foreach_vpe_ext_api_reply_msg;
#undef _

// no tojson/fromjson for gre
vl_msg_api_set_handlers(GRE_MSG_ID(GRE_TUNNEL_ADD_DEL_V2_REPLY),
                        "gre_tunnel_add_del_v2_reply",
                        vl_api_gre_tunnel_add_del_v2_reply_t_handler,
                        vl_noop_handler,
                        vl_api_gre_tunnel_add_del_v2_reply_t_endian,
                        sizeof(vl_api_gre_tunnel_add_del_v2_reply_t), 1,
                        0, 0,
                        vl_api_gre_tunnel_add_del_v2_reply_t_calc_size);

vl_msg_api_set_handlers(FEATURE_MSG_ID(FEATURE_ENABLE_DISABLE_REPLY),
                        "feature_enable_disable_reply",
                        vl_api_feature_enable_disable_reply_t_handler,
                        vl_noop_handler,
                        vl_api_feature_enable_disable_reply_t_endian,
                        sizeof(vl_api_feature_enable_disable_reply_t), 1,
                        0, 0,
                        vl_api_feature_enable_disable_reply_t_calc_size);
}

static void vl_api_lcp_itf_pair_add_del_reply_t_handler(vl_api_lcp_itf_pair_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void vl_api_lcp_ethertype_enable_reply_t_handler(vl_api_lcp_ethertype_enable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void vl_api_acl_add_replace_reply_t_handler(vl_api_acl_add_replace_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    uint32_t *acl_index = (uint32_t *) get_index_ptr(msg->context);
    if (!acl_index) {
        return;
    }
    set_reply_status(retval);
    *acl_index = ntohl(msg->acl_index);

    release_index(msg->context);
}

static void vl_api_sonic_acl_add_replace_reply_t_handler(vl_api_sonic_acl_add_replace_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    uint32_t *acl_index = (uint32_t *) get_index_ptr(msg->context);
    if (!acl_index) {
        return;
    }
    set_reply_status(retval);
    *acl_index = ntohl(msg->acl_index);

    release_index(msg->context);
}

static void vl_api_acl_del_reply_t_handler(vl_api_acl_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_acl_stats_intf_counters_enable_reply_t_handler (vl_api_acl_stats_intf_counters_enable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

typedef struct {
    bool seen;
    int retval;
} acl_list_set_result_t;

typedef struct {
    u32 sw_if_index;
    bool seen;
    bool invalid;
    u32 input_count;
    u32 output_count;
    u32 input[255];
    u32 output[255];
} acl_list_dump_result_t;

static void
vl_api_acl_interface_set_acl_list_reply_t_handler(vl_api_acl_interface_set_acl_list_reply_t *msg)
{
    acl_list_set_result_t *result = (void *)get_index_ptr(msg->context);
    if (result) {
        result->seen = true;
        result->retval = (int)ntohl((uint32_t)msg->retval);
        set_reply_status(result->retval);
    }
}

static void
vl_api_acl_interface_list_details_t_handler(vl_api_acl_interface_list_details_t *msg)
{
    acl_list_dump_result_t *result = (void *)get_index_ptr(msg->context);
    if (!result || ntohl(msg->sw_if_index) != result->sw_if_index) {
        return;
    }
    if (result->seen || msg->n_input > msg->count) {
        result->invalid = true;
        return;
    }
    result->seen = true;
    result->input_count = msg->n_input;
    result->output_count = msg->count - msg->n_input;
    for (u32 i = 0; i < msg->count; ++i) {
        if (i < msg->n_input) {
            result->input[i] = ntohl(msg->acls[i]);
        } else {
            result->output[i - msg->n_input] = ntohl(msg->acls[i]);
        }
    }
}

static void
vl_api_acl_interface_add_del_reply_t_handler(vl_api_acl_interface_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sw_interface_set_mpls_enable_reply_t_handler (vl_api_sw_interface_set_mpls_enable_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_mpls_interface_details_t_handler (vl_api_mpls_interface_details_t *msg)
{
    bool *enabled = (bool *) get_index_ptr(msg->context);
    if (enabled) {
        *enabled = true;
    }
}

static void
vl_api_mpls_table_add_del_reply_t_handler (vl_api_mpls_table_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_mpls_route_add_del_reply_t_handler (vl_api_mpls_route_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_pbh_profile_add_del_reply_t_handler (vl_api_sonic_ext_pbh_profile_add_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    uint32_t *profile_index = (uint32_t *) get_index_ptr(msg->context);
    if (!profile_index) {
        return;
    }
    set_reply_status(retval);
    *profile_index = ntohl(msg->profile_index);

    release_index(msg->context);
}

static void
vl_api_sonic_ext_pbh_table_add_replace_reply_t_handler (vl_api_sonic_ext_pbh_table_add_replace_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);

    uint32_t *table_index = (uint32_t *) get_index_ptr(msg->context);
    if (!table_index) {
        return;
    }
    set_reply_status(retval);
    *table_index = ntohl(msg->table_index);

    release_index(msg->context);
}

static void
vl_api_sonic_ext_pbh_table_del_reply_t_handler (vl_api_sonic_ext_pbh_table_del_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

static void
vl_api_sonic_ext_pbh_interface_attach_detach_reply_t_handler (vl_api_sonic_ext_pbh_interface_attach_detach_reply_t *msg)
{
    int retval = (int)ntohl((uint32_t)msg->retval);
    set_reply_status(retval);
}

#define LCP_MSG_ID(id) \
    (VL_API_##id + lcp_msg_id_base)

#define ACL_MSG_ID(id) \
    (VL_API_##id + acl_msg_id_base)

#define TUNTERM_MSG_ID(id) \
    (VL_API_##id + tunterm_msg_id_base)

#define SONIC_EXT_TRIM_MSG_ID(id) \
    (VL_API_##id + sonic_ext_trim_msg_id_base)

#define SONIC_EXT_ACL_MSG_ID(id) \
    (VL_API_##id + sonic_ext_acl_msg_id_base)

#define foreach_vpe_sonic_ext_acl_api_reply_msg                         \
    _(SONIC_EXT_ACL_MSG_ID(SONIC_ACL_ADD_REPLACE_REPLY), sonic_acl_add_replace_reply)

#define SONIC_EXT_TUNNEL_MSG_ID(id) \
    (VL_API_##id + sonic_ext_tunnel_msg_id_base)

#define VXLAN_MSG_ID(id) \
    (VL_API_##id + vxlan_msg_id_base)

#define IPIP_MSG_ID(id) \
    (VL_API_##id + ipip_msg_id_base)

#define SR_MSG_ID(id) \
    (VL_API_##id + sr_msg_id_base)

#define MPLS_MSG_ID(id) \
    (VL_API_##id + mpls_msg_id_base)

#define SONIC_EXT_MSG_ID(id) \
    (VL_API_##id + sonic_ext_msg_id_base)

#define SONIC_EXT_COPP_MSG_ID(id) \
    (VL_API_##id + sonic_ext_copp_msg_id_base)

#define SONIC_EXT_MACSEC_MSG_ID(id) \
    (VL_API_##id + sonic_ext_macsec_msg_id_base)

#define foreach_vpe_plugin_api_reply_msg                                \
    _(LCP_MSG_ID(LCP_ITF_PAIR_ADD_DEL_REPLY), lcp_itf_pair_add_del_reply) \
    _(LCP_MSG_ID(LCP_ETHERTYPE_ENABLE_REPLY), lcp_ethertype_enable_reply) \
    _(ACL_MSG_ID(ACL_ADD_REPLACE_REPLY), acl_add_replace_reply)        \
    _(ACL_MSG_ID(ACL_DEL_REPLY), acl_del_reply) \
    _(ACL_MSG_ID(ACL_STATS_INTF_COUNTERS_ENABLE_REPLY), acl_stats_intf_counters_enable_reply) \
    _(ACL_MSG_ID(ACL_INTERFACE_ADD_DEL_REPLY), acl_interface_add_del_reply) \
    _(ACL_MSG_ID(ACL_INTERFACE_SET_ACL_LIST_REPLY), acl_interface_set_acl_list_reply) \
    _(ACL_MSG_ID(ACL_INTERFACE_LIST_DETAILS), acl_interface_list_details) \
    _(VXLAN_MSG_ID(VXLAN_ADD_DEL_TUNNEL_V3_REPLY), vxlan_add_del_tunnel_v3_reply) \
    _(TUNTERM_MSG_ID(TUNTERM_ACL_INTERFACE_ADD_DEL_REPLY), tunterm_acl_interface_add_del_reply) \
    _(TUNTERM_MSG_ID(TUNTERM_ACL_DEL_REPLY), tunterm_acl_del_reply) \
    _(TUNTERM_MSG_ID(TUNTERM_ACL_ADD_REPLACE_REPLY), tunterm_acl_add_replace_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_EGRESS_MIRROR_ENABLE_DISABLE_REPLY), sonic_ext_egress_mirror_enable_disable_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_MIRROR_ENCAP_FIXUP_ENABLE_DISABLE_REPLY), sonic_ext_mirror_encap_fixup_enable_disable_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_COPP_IFOUT_BIND_REPLY), sonic_ext_copp_ifout_bind_reply) \
    _(SONIC_EXT_COPP_MSG_ID(SONIC_EXT_COPP_NEIGHBOR_MISS_BIND_REPLY), sonic_ext_copp_neighbor_miss_bind_reply) \
    _(SONIC_EXT_COPP_MSG_ID(SONIC_EXT_COPP_DHCP_BIND_REPLY), sonic_ext_copp_dhcp_bind_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_COPP_IP2ME_ADDR_ADD_DEL_REPLY), sonic_ext_copp_ip2me_addr_add_del_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_COPP_IP2ME_BIND_REPLY), sonic_ext_copp_ip2me_bind_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_COPP_IP2ME_BIND_CONDITION_REPLY), sonic_ext_copp_ip2me_bind_condition_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_COPP_TTL_PUNT_BIND_REPLY), sonic_ext_copp_ttl_punt_bind_reply) \
    _(SR_MSG_ID(SR_LOCALSID_ADD_DEL_V2_REPLY), sr_localsid_add_del_v2_reply) \
    _(SR_MSG_ID(SR_POLICY_ADD_V2_REPLY), sr_policy_add_v2_reply) \
    _(SR_MSG_ID(SR_POLICY_DEL_REPLY), sr_policy_del_reply) \
    _(SR_MSG_ID(SR_STEERING_ADD_DEL_REPLY), sr_steering_add_del_reply) \
    _(SR_MSG_ID(SR_SET_ENCAP_SOURCE_REPLY), sr_set_encap_source_reply) \
    _(SFLOW_MSG_ID(SFLOW_ENABLE_DISABLE_REPLY), sflow_enable_disable_reply) \
    _(SFLOW_MSG_ID(SFLOW_SAMPLING_RATE_SET_REPLY), sflow_sampling_rate_set_reply) \
    _(SFLOW_MSG_ID(SFLOW_DROP_MONITORING_SET_REPLY), sflow_drop_monitoring_set_reply) \
    _(SFLOW_MSG_ID(SFLOW_DROP_POLICER_SET_REPLY), sflow_drop_policer_set_reply) \
    _(SFLOW_MSG_ID(SFLOW_INTERFACE_SAMPLING_RATE_SET_REPLY), sflow_interface_sampling_rate_set_reply) \
    _(SFLOW_MSG_ID(SFLOW_INTERFACE_DIRECTION_SET_REPLY), sflow_interface_direction_set_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_IP2ME_ENABLE_DISABLE_REPLY), sonic_ext_ip2me_enable_disable_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_IFACE_LOOPBACK_SET_ACTION_REPLY), sonic_ext_iface_loopback_set_action_reply) \
    _(SONIC_EXT_TUNNEL_MSG_ID(SONIC_EXT_TUNNEL_ENCAP_TTL_SET_REPLY), sonic_ext_tunnel_encap_ttl_set_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_FEATURE_GET_REPLY), sonic_ext_feature_get_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_PBH_PROFILE_ADD_DEL_REPLY), sonic_ext_pbh_profile_add_del_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_PBH_TABLE_ADD_REPLACE_REPLY), sonic_ext_pbh_table_add_replace_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_PBH_TABLE_DEL_REPLY), sonic_ext_pbh_table_del_reply) \
    _(SONIC_EXT_MSG_ID(SONIC_EXT_PBH_INTERFACE_ATTACH_DETACH_REPLY), sonic_ext_pbh_interface_attach_detach_reply) \
    _(SONIC_EXT_MACSEC_MSG_ID(SONIC_EXT_MACSEC_PORT_ADD_DEL_REPLY), sonic_ext_macsec_port_add_del_reply) \
    _(SONIC_EXT_MACSEC_MSG_ID(SONIC_EXT_MACSEC_SC_ADD_DEL_REPLY), sonic_ext_macsec_sc_add_del_reply) \
    _(SONIC_EXT_MACSEC_MSG_ID(SONIC_EXT_MACSEC_SC_SET_ENCODING_AN_REPLY), sonic_ext_macsec_sc_set_encoding_an_reply) \
    _(SONIC_EXT_MACSEC_MSG_ID(SONIC_EXT_MACSEC_SA_ADD_DEL_REPLY), sonic_ext_macsec_sa_add_del_reply) \
    _(SONIC_EXT_MACSEC_MSG_ID(SONIC_EXT_MACSEC_SA_SET_XPN_REPLY), sonic_ext_macsec_sa_set_xpn_reply) \
    _(SONIC_EXT_MACSEC_MSG_ID(SONIC_EXT_MACSEC_SA_CLEAR_STATS_REPLY), sonic_ext_macsec_sa_clear_stats_reply) \
    _(IPIP_MSG_ID(IPIP_ADD_TUNNEL_REPLY), ipip_add_tunnel_reply) \
    _(IPIP_MSG_ID(IPIP_DEL_TUNNEL_REPLY), ipip_del_tunnel_reply) \
    _(MPLS_MSG_ID(SW_INTERFACE_SET_MPLS_ENABLE_REPLY), sw_interface_set_mpls_enable_reply) \
    _(MPLS_MSG_ID(MPLS_INTERFACE_DETAILS), mpls_interface_details) \
    _(MPLS_MSG_ID(MPLS_TABLE_ADD_DEL_REPLY), mpls_table_add_del_reply) \
    _(MPLS_MSG_ID(MPLS_ROUTE_ADD_DEL_REPLY), mpls_route_add_del_reply) \
    _(POLICER_MSG_ID(POLICER_ADD_REPLY), policer_add_reply) \
    _(POLICER_MSG_ID(POLICER_DEL_REPLY), policer_del_reply) \
    _(SONIC_EXT_TRIM_MSG_ID(SONIC_EXT_TRIM_GLOBAL_SET_REPLY), sonic_ext_trim_global_set_reply) \
    _(SONIC_EXT_TRIM_MSG_ID(SONIC_EXT_TRIM_DSCP_MAP_SET_REPLY), sonic_ext_trim_dscp_map_set_reply) \
    _(SONIC_EXT_TRIM_MSG_ID(SONIC_EXT_TRIM_QUEUE_SET_REPLY), sonic_ext_trim_queue_set_reply) \
    _(SONIC_EXT_TRIM_MSG_ID(SONIC_EXT_TRIM_COUNTERS_GET_REPLY), sonic_ext_trim_counters_get_reply)

static void vpp_plugin_vpe_init(void)
{
#define _(N,n)                                                  \
    vl_msg_api_set_handlers(N,                                  \
                            #n,                                 \
                            vl_api_##n##_t_handler,             \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_endian,              \
                            sizeof(vl_api_##n##_t), 1,          \
                            vl_noop_handler,                    \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_calc_size);

    foreach_vpe_plugin_api_reply_msg;
#undef _
}

static void vpp_nat44_ed_vpe_init(void)
{
    if (nat44_ed_msg_id_base == (u16) ~0)
        return;

#define _(N,n)                                                  \
    vl_msg_api_set_handlers(N,                                  \
                            #n,                                 \
                            vl_api_##n##_t_handler,             \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_endian,              \
                            sizeof(vl_api_##n##_t), 1,          \
                            vl_noop_handler,                    \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_calc_size);

    foreach_vpe_nat44_ed_api_reply_msg;
#undef _
}

static void vpp_sonic_ext_subnet_decap_vpe_init(void)
{
    if (sonic_ext_subnet_decap_msg_id_base == (u16) ~0)
        return;

#define _(N,n)                                                  \
    vl_msg_api_set_handlers(N,                                  \
                            #n,                                 \
                            vl_api_##n##_t_handler,             \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_endian,              \
                            sizeof(vl_api_##n##_t), 1,          \
                            vl_noop_handler,                    \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_calc_size);

    foreach_vpe_sonic_ext_subnet_decap_api_reply_msg;
#undef _
}

static void vpp_sonic_ext_acl_vpe_init(void)
{
    if (sonic_ext_acl_msg_id_base == (u16) ~0)
        return;

#define _(N,n)                                                  \
    vl_msg_api_set_handlers(N,                                  \
                            #n,                                 \
                            vl_api_##n##_t_handler,             \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_endian,              \
                            sizeof(vl_api_##n##_t), 1,          \
                            vl_noop_handler,                    \
                            vl_noop_handler,                    \
                            vl_api_##n##_t_calc_size);

    foreach_vpe_sonic_ext_acl_api_reply_msg;
#undef _
}

static void get_base_msg_id()
{
    u8 *msg_base_lookup_name = format (0, "interface_%08x%c", interface_api_version, 0);
    interface_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(interface_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "ip_%08x%c", ip_api_version, 0);
    ip_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(ip_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "ip_neighbor_%08x%c", ip_neighbor_api_version, 0);
    ip_nbr_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(ip_nbr_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "lcp_%08x%c", lcp_api_version, 0);
    lcp_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(lcp_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "acl_%08x%c", acl_api_version, 0);
    acl_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(acl_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "policer_%08x%c", policer_api_version, 0);
    policer_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(policer_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "classify_%08x%c", classify_api_version, 0);
    classify_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(classify_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "l2_%08x%c", l2_api_version, 0);
    l2_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(l2_msg_id_base != (u16) ~0);
    //SAIVPP_ERROR("DELME: l2_msg_id_base %s msg_base_lookup_name:%s l2_api_version:%08x\n", l2_msg_id_base,msg_base_lookup_name,l2_api_version);
    //printf("DELME: New change added l2_msg_id_base %s\n", l2_msg_id_base);

    msg_base_lookup_name = format (0, "bond_%08x%c", bond_api_version, 0);
    bond_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(bond_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "bfd_%08x%c", bfd_api_version, 0);
    bfd_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(bfd_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "sr_%08x%c", sr_api_version, 0);
    sr_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(sr_msg_id_base != (u16) ~0);
    msg_base_lookup_name = format (0, "mpls_%08x%c", mpls_api_version, 0);
    mpls_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(mpls_msg_id_base != (u16) ~0);


    memclnt_msg_id_base = 0;

    msg_base_lookup_name = format (0, "vxlan_%08x%c", vxlan_api_version, 0);
    vxlan_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(vxlan_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "ipip_%08x%c", ipip_api_version, 0);
    ipip_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(ipip_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "tunterm_acl_%08x%c", tunterm_api_version, 0);
    tunterm_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(tunterm_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "span_%08x%c", span_api_version, 0);
    span_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(span_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "feature_%08x%c", feature_api_version, 0);
    feature_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(feature_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "gre_%08x%c", gre_api_version, 0);
    gre_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(gre_msg_id_base != (u16) ~0);
    msg_base_lookup_name = format (0, "sonic_ext_trim_%08x%c", sonic_ext_trim_api_version, 0);
    sonic_ext_trim_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(sonic_ext_trim_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "sonic_ext_tunnel_%08x%c", sonic_ext_tunnel_api_version, 0);
    sonic_ext_tunnel_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(sonic_ext_tunnel_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "classify_%08x%c", classify_api_version, 0);
    classify_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(classify_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "vlib_%08x%c", vlibapi_version, 0);
    vlib_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(vlib_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "sflow_%08x%c", sflow_api_version, 0);
    sflow_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(sflow_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "sonic_ext_%08x%c", sonic_ext_api_version, 0);
    sonic_ext_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(sonic_ext_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "sonic_ext_copp_%08x%c", sonic_ext_copp_api_version, 0);
    sonic_ext_copp_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(sonic_ext_copp_msg_id_base != (u16) ~0);

    msg_base_lookup_name = format (0, "nat44_ed_%08x%c", nat44_ed_api_version, 0);
    nat44_ed_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    if (nat44_ed_msg_id_base == (u16) ~0) {
        SAIVPP_WARN("VPP has no nat44_ed API (nat_plugin.so not loaded): NAT is not supported");
    }

    msg_base_lookup_name = format (0, "sonic_ext_subnet_decap_%08x%c", sonic_ext_subnet_decap_api_version, 0);
    sonic_ext_subnet_decap_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    if (sonic_ext_subnet_decap_msg_id_base == (u16) ~0) {
        SAIVPP_WARN("VPP has no sonic_ext_subnet_decap API: MP2MP tunnel termination is not supported");
    }

    msg_base_lookup_name = format (0, "sonic_ext_acl_%08x%c", sonic_ext_acl_api_version, 0);
    sonic_ext_acl_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    if (sonic_ext_acl_msg_id_base == (u16) ~0) {
        SAIVPP_WARN("VPP has no sonic_ext_acl API: ACL in-port, outer-VLAN and mirror are not supported");
    }
    msg_base_lookup_name = format (0, "sonic_ext_macsec_%08x%c", sonic_ext_macsec_api_version, 0);
    sonic_ext_macsec_msg_id_base = vl_client_get_first_plugin_msg_id ((char *) msg_base_lookup_name);
    assert(sonic_ext_macsec_msg_id_base != (u16) ~0);
}

#define API_SOCKET_FILE "/run/vpp/api.sock"
#define VPP_SOCKET_PATH API_SOCKET_FILE

typedef struct _vsclient_main_ {
    socket_client_main_t *socket_client_main;
    char *socket_name;
    u32 my_client_index;
} vsclient_main_t;

static int
vsc_socket_connect (vat_main_t * vam, char *client_name)
{
    int rv;
    api_main_t *am = vlibapi_get_main ();
    vam->socket_client_main = &socket_client_main;
    if ((rv = vl_socket_client_connect ((char *) vam->socket_name,
                                        client_name,
                                        0 /* default socket rx, tx buffer */ )))
        return rv;

    /* vpp expects the client index in network order */
    vam->my_client_index = (u32)htonl (socket_client_main.client_index);
    am->my_client_index = (int)vam->my_client_index;
    return 0;
}

/*
 * Establish the dedicated event connection. Uses the explicit-scm
 * vl_socket_client_connect2() so it is a fully independent client connection
 * (its own VPP client_index and socket fd). Deliberately does NOT touch the
 * global api_main->my_client_index, which belongs to the command connection;
 * messages on this connection carry vat_event_main.my_client_index via the
 * M_EV/PING_EV macros.
 */
static int
vsc_event_socket_connect (vat_main_t * vam, char *client_name)
{
    int rv;
    vam->socket_client_main = &event_socket_client_main;
    if ((rv = vl_socket_client_connect2 (&event_socket_client_main,
                                         (char *) vam->socket_name,
                                         client_name,
                                         0 /* default socket rx, tx buffer */ )))
        return rv;

    /* vpp expects the client index in network order */
    vam->my_client_index = (u32)htonl (event_socket_client_main.client_index);
    return 0;
}

static int init_vpp_event_client (void)
{
    return vpp_event_connect();
}

static int
vpp_event_client_setup (void)
{
    vat_main_t *vam = &vat_event_main;
    static int vam_setup_done = 0;

    if (!event_mutex_initialized)
    {
        vpp_event_mutex_lock_init();
        event_mutex_initialized = 1;
    }

    if (!vam_setup_done)
    {
        clib_time_init (&vam->clib_time);
        vam->socket_name = format (0, "%s%c", API_SOCKET_FILE, 0);
        vam->vlib_main = vat_main.vlib_main;
        vam_setup_done = 1;
    }

    return 0;
}

static int
vpp_event_connect (void)
{
    char client_name[] = "sonic_vpp_event_client";
    vat_main_t *vam = &vat_event_main;

    vpp_event_client_setup();

    if (vsc_event_socket_connect(vam, client_name) == 0)
    {
        event_client_connected = 1;
        SAIVPP_INFO("vpp event socket connect successful\n");
        return 0;
    }

    event_client_connected = 0;
    SAIVPP_ERROR("vpp event socket connect failed\n");
    return -1;
}

/*
 * Subscribe the event connection to every VPP event source. A failure marks the
 * connection down, so the event thread's next vpp_sync_for_events() reconnects
 * and retries all of them instead of running without the subscription.
 */
static int
vpp_event_subscribe (void)
{
    if (vpp_intf_events_enable_disable(true) == 0 &&
        vpp_bfd_events_enable_disable(true) == 0 &&
        /* MAC events are delivered to the subscribing connection */
        vpp_l2_macs_events_enable_disable(true) == 0)
        return 0;

    SAIVPP_ERROR("vpp event subscription failed, will reconnect and retry\n");
    event_client_connected = 0;
    return -1;
}

/*
 * Tell the event consumer that link or BFD events may have been lost (see
 * VPP_INTF_LINK_RESYNC and VPP_BFD_RESYNC). Runs on the event thread, the only
 * user of vpp_evq after init, so it lands behind the events already read.
 */
static void
vpp_events_resync (vpp_event_type_e type)
{
    vpp_event_info_t *evinfo = calloc(1, sizeof(*evinfo));

    if (!evinfo)
    {
        SAIVPP_ERROR("failed to queue the state resync %d\n", type);
        return;
    }

    evinfo->type = type;
    vpp_ev_enqueue(evinfo);
}

static int
vpp_event_reconnect (void)
{
    vat_main_t *vam = &vat_event_main;

    SAIVPP_INFO("attempting vpp event socket reconnect\n");

    EVENT_LOCK();
    vl_socket_client_disconnect2 (&event_socket_client_main);
    /*
     * A ping still awaiting its reply on the old connection (the one
     * vpp_sync_for_events() was waiting on when it failed) stays counted, and
     * vl_socket_client_connect2() does not reset the count: its read loop would
     * wait for that reply on the new socket, spinning on EAGAIN forever.
     */
    event_socket_client_main.control_pings_outstanding = 0;
    event_client_connected = 0;
    vam->result_ready = 0;
    EVENT_UNLOCK();

    if (vpp_event_connect() != 0)
        return -1;

    if (vpp_event_subscribe() != 0)
        return -1;

    /*
     * MAC events VPP generated while the old connection was down are lost.
     * Ask the consumer to reconcile with VPP's L2FIB, ahead of any event from
     * the new subscription.
     */
    vpp_mac_events_resync();

    /* So are link and BFD events: re-read their state after the queued ones */
    vpp_events_resync(VPP_INTF_LINK_RESYNC);
    vpp_events_resync(VPP_BFD_RESYNC);

    SAIVPP_INFO("vpp event socket reconnect successful\n");
    return 0;
}


typedef struct
{
  u8 *name;
  u32 value;
} name_sort_t;

int
api_sw_interface_dump (vat_main_t *vam)
{
    vl_api_sw_interface_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    hash_pair_t *p;
    name_sort_t *nses = 0, *ns;
    sw_interface_subif_t *sub = NULL;
    int ret;

    VPP_LOCK();

    /*
     * Toss and recreate the name tables atomically w.r.t. the event handler,
     * which reads interface_name_by_sw_index under INTF_TABLE_LOCK. The lock is
     * released before the dump below because WR() dispatches the
     * sw_interface_details handler, which re-acquires INTF_TABLE_LOCK.
     */
    INTF_TABLE_LOCK();

    /* Toss the old name table */
    hash_foreach_pair (p, vam->sw_if_index_by_interface_name, ({
                vec_add2 (nses, ns, 1);
                ns->name = (u8 *) (p->key);
                ns->value = (u32) p->value[0];
            }));

    hash_free (vam->sw_if_index_by_interface_name);

    vec_foreach (ns, nses)
        vec_free (ns->name);

    vec_free (nses);

    /* Interface name is from the index_table which is already freed */
    hash_free (interface_name_by_sw_index);
    hash_free (link_speed_by_sw_index);

    vec_foreach (sub, vam->sw_if_subif_table)
    {
        vec_free (sub->interface_name);
    }
    vec_free (vam->sw_if_subif_table);

    /* recreate the interface name hash table */
    vam->sw_if_index_by_interface_name = hash_create_string (0, sizeof (uword));

    INTF_TABLE_UNLOCK();

    __plugin_msg_base = interface_msg_id_base;
    /*
     * Ask for all interface names. Otherwise, the epic catalog of
     * name filters becomes ridiculously long, and vat ends up needing
     * to be taught about new interface types.
     */
    M (SW_INTERFACE_DUMP, mp);
    S (mp);

    /* Use a control ping for synchronization */
    __plugin_msg_base = memclnt_msg_id_base;

    PING (NULL, mp_ping);
    S (mp_ping);

    WR (ret);

    VPP_UNLOCK();

    return ret;
}

static int
name_sort_cmp (void *a1, void *a2)
{
  name_sort_t *n1 = a1;
  name_sort_t *n2 = a2;

  return strcmp ((char *) n1->name, (char *) n2->name);
}

static int
dump_interface_table (vat_main_t *vam)
{
    hash_pair_t *p;
    name_sort_t *nses = 0, *ns;

    if (vam->json_output)
    {
        clib_warning (
            "JSON output supported only for VPE API calls and dump_stats_table");
        return -99;
    }

    INTF_TABLE_LOCK();
    hash_foreach_pair (p, vam->sw_if_index_by_interface_name, ({
                vec_add2 (nses, ns, 1);
                ns->name = (u8 *) (p->key);
                ns->value = (u32) p->value[0];
            }));
    INTF_TABLE_UNLOCK();

    vec_sort_with_function (nses, name_sort_cmp);

    print (vam->ofp, "%-25s%-15s", "Interface", "sw_if_index");
    vec_foreach (ns, nses)
    {
        print (vam->ofp, "%-25s%-15d", ns->name, ns->value);
    }
    vec_free (nses);
    return 0;
}

static u32 get_swif_idx (vat_main_t *vam, const char *ifname)
{
    hash_pair_t *p;
    u8 *name;
    u32 value;
    u32 found = (u32) -1;

    INTF_TABLE_LOCK();
    hash_foreach_pair (p, vam->sw_if_index_by_interface_name, ({
                name = (u8 *) (p->key);
                value = (u32) p->value[0];
                if (strcmp((char *) name, ifname) == 0) { found = value; }
            }));
    INTF_TABLE_UNLOCK();
    return found;
}

static const char * get_swif_name (vat_main_t *vam, const u32 swif_idx)
{
    hash_pair_t *p;
    u8 *name;
    u32 value;
    const char *found = NULL;

    INTF_TABLE_LOCK();
    hash_foreach_pair (p, vam->sw_if_index_by_interface_name, ({
                name = (u8 *) (p->key);
                value = (u32) p->value[0];
                if (value == swif_idx) { found = (const char *) name; }
            }));
    INTF_TABLE_UNLOCK();
    return found;
}

static int config_lcp_hostif (vat_main_t *vam,
                              vl_api_interface_index_t if_idx,
                              const char *hostif_name,
                              bool is_add)
{
    vl_api_lcp_itf_pair_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = lcp_msg_id_base;

    M (LCP_ITF_PAIR_ADD_DEL, mp);
    mp->is_add = is_add;
    mp->sw_if_index = htonl(if_idx);
    strncpy((char *) mp->host_if_name, hostif_name, sizeof(mp->host_if_name) - 1);
    mp->host_if_type = LCP_API_ITF_HOST_TAP;
    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) if_idx %u hostif %s is_add %d", __func__, ret, if_idx, hostif_name, is_add); }
    else { SAIVPP_INFO("%s if_idx %u hostif %s is_add %d", __func__, if_idx, hostif_name, is_add); }

    VPP_UNLOCK();

    return ret;
}

static int __create_loopback_instance (vat_main_t *vam, u32 instance)
{
    vl_api_create_loopback_instance_t *mp;
    int ret;
    u8 mac_address[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (CREATE_LOOPBACK_INSTANCE, mp);
    mp->is_specified = true;
    mp->user_instance = htonl(instance);
    /* Set MAC address */
    memcpy(mp->mac_address, mac_address, sizeof(mac_address));

    /* create loopback interfaces from vnet/interface_cli.c */
    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) instance %u", __func__, ret, instance); }
    else { SAIVPP_INFO("%s instance %u", __func__, instance); }

    VPP_UNLOCK();

    return ret;
}

static int __delete_loopback (vat_main_t *vam, const char *hwif_name, u32 instance)
{
    vl_api_delete_loopback_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (DELETE_LOOPBACK, mp);
    u32 idx;
    idx = get_swif_idx(vam, hwif_name);
    if (idx != (u32) -1) {
        mp->sw_if_index = htonl(idx);
    } else {
        SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s instance %u", __func__, ret, hwif_name, instance); }
    else { SAIVPP_INFO("%s %s instance %u", __func__, hwif_name, instance); }

    VPP_UNLOCK();

    return ret;
}

static int __create_sub_interface (vat_main_t *vam, vl_api_interface_index_t if_idx, u32 sub_id, u16 vlan_id, bool exact_match, u32 *new_sw_if_index)
{
    vl_api_create_subif_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (CREATE_SUBIF, mp);
    mp->sw_if_index = htonl(if_idx);
    mp->sub_id = htonl(sub_id);
    mp->outer_vlan_id = htons(vlan_id);

    /* create_sub_interfaces() from vnet/interface_cli.c */
    /* A bridged VLAN admits QinQ by its outer tag and preserves the inner
     * tag. Routed sub-port interfaces still require an exact single tag. */
    mp->sub_if_flags = htonl(SUB_IF_API_FLAG_ONE_TAG |
                           (exact_match ? SUB_IF_API_FLAG_EXACT_MATCH : 0));

    if (new_sw_if_index) {
        *new_sw_if_index = (u32) ~0;
        mp->context = store_ptr(new_sw_if_index);
    }

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) if_idx %u sub_id %u vlan %u", __func__, ret, if_idx, sub_id, vlan_id); }
    else { SAIVPP_INFO("%s if_idx %u sub_id %u vlan %u", __func__, if_idx, sub_id, vlan_id); }

    VPP_UNLOCK();

    return ret;
}

static int __delete_sub_interface (vat_main_t *vam, vl_api_interface_index_t if_idx)
{
    vl_api_create_subif_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (DELETE_SUBIF, mp);
    mp->sw_if_index = htonl(if_idx);
    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) if_idx %u", __func__, ret, if_idx); }
    else { SAIVPP_INFO("%s if_idx %u", __func__, if_idx); }

    VPP_UNLOCK();

    return ret;
}

static __thread int vpp_client_init;

int init_vpp_client()
{
    char client_name[] = "sonic_vpp_api_client";
    if (vpp_client_init) return 0;

    vat_main_t *vam = &vat_main;

    vpp_mutex_lock_init();

    clib_mem_init(0, 128 << 20);
    vlib_main_init();
    clib_time_init (&vam->clib_time);
    /* Set up the plugin message ID allocator right now... */
    vl_msg_api_set_first_available_msg_id (VL_MSG_MEMCLNT_LAST + 1);

    vpp_base_vpe_init();
    vam->socket_name = format (0, "%s%c", API_SOCKET_FILE, 0);
    INTF_TABLE_LOCK();
    vam->sw_if_index_by_interface_name = hash_create_string (0, sizeof (uword));
    interface_name_by_sw_index = hash_create (0, sizeof (uword));
    link_speed_by_sw_index = hash_create (0, sizeof (uword));
    INTF_TABLE_UNLOCK();

    if (vsc_socket_connect(vam, client_name) == 0) {
        int rc;

        SAIVPP_INFO("vpp socket connect successful\n");
        get_base_msg_id();
        vpp_ext_vpe_init();
        vpp_plugin_vpe_init();
        vpp_nat44_ed_vpe_init();
        vpp_sonic_ext_subnet_decap_vpe_init();
        vpp_sonic_ext_acl_vpe_init();

        rc = api_sw_interface_dump(vam);
        if (rc == 0) {
            SAIVPP_INFO("Interface dump available");
        }
        dump_interface_table(vam);

        /* Initialize the event queue before enabling any VPP event source,
         * otherwise an early sw_interface_event from VPP can be dispatched
         * to vl_api_sw_interface_event_t_handler -> vpp_ev_enqueue while
         * vpp_evq_p is still NULL, causing a SIGSEGV. */
        vpp_evq_init();

        vpp_acl_counters_enable_disable(true);

        /* Enable LACP punt/xc in linux-cp (no flood) */
        vpp_lcp_ethertype_enable(0x8809);
        /* Enable LLDP in linux-cp */
        vpp_lcp_ethertype_enable(0x88cc);
        /* Enable ARP pass through in linux-cp */
        vpp_lcp_ethertype_enable(0x0806);

        /*
         * Wait 50ms between L2FIB scans for MAC learn/age/move events (VPP
         * default 100ms). Each scan walks every L2FIB bucket however few MACs
         * there are, so a shorter wait keeps vpp_main busier.
         */
        vpp_l2fib_set_scan_delay(5);

        /* Enable EAPOL in linux-cp */
        vpp_lcp_ethertype_enable(0x888e);

        /*
         * Bring up the dedicated event connection before subscribing to any
         * VPP event source. The want_*_events registrations below are issued
         * on this connection, so VPP delivers all unsolicited notifications to
         * the event socket, keeping the command socket reply-only.
         */
        if (init_vpp_event_client() != 0) {
            SAIVPP_ERROR("vpp event client init failed; async events disabled\n");
        } else {
            /*
             * Interface, BFD and L2 MAC learn/age/move notifications.
             * SONiC periodically polls the port status, so interface events are
             * not strictly needed. MAC events are handed to the callback set by
             * vpp_set_mac_event_cb() and dropped until one is set; none can be
             * lost here, since VPP flushes its L2FIB on this registration and no
             * bridge domain exists yet. A failed subscription is retried by the
             * event thread.
             */
            vpp_event_subscribe();
        }

        /* Enable BFD multihop support in VPP */
        vpp_bfd_udp_enable_multihop();

        vpp_client_init = 1;
        return 0;
    } else {
        SAIVPP_ERROR("vpp socket connect failed\n");
    }
    return -1;
}

int refresh_interfaces_list ()
{
    vat_main_t *vam = &vat_main;
    int rc;

    rc = api_sw_interface_dump(vam);
    if (rc == 0) {
        SAIVPP_INFO("Interface dump available");
    }
    dump_interface_table(vam);

    return rc;
}

int configure_lcp_interface (const char *hwif_name, const char *hostif_name, bool is_add)
{
    u32 idx;
    vat_main_t *vam = &vat_main;

    idx = get_swif_idx(vam, hwif_name);
    SAIVPP_INFO("swif index of interface %s is %u\n", hwif_name, idx);

    return config_lcp_hostif(vam, idx, hostif_name, is_add);
}

int create_loopback_instance (const char *hwif_name, u32 instance)
{
    vat_main_t *vam = &vat_main;
    return __create_loopback_instance(vam, instance);
}

int delete_loopback (const char *hwif_name, u32 instance)
{
    vat_main_t *vam = &vat_main;
    return __delete_loopback(vam, hwif_name, instance);
}

static int create_sub_interface_mode (const char *hwif_name, u32 sub_id, u16 vlan_id, bool exact_match)
{
    u32 idx;
    u32 new_sw_if_index = (u32) ~0;
    int rc;
    vat_main_t *vam = &vat_main;

    VPP_LOCK();

    idx = get_swif_idx(vam, hwif_name);
    SAIVPP_INFO("swif index of interface %s is %u\n", hwif_name, idx);

    rc = __create_sub_interface(vam, idx, sub_id, vlan_id, exact_match, &new_sw_if_index);

    /* Insert the new sub-interface into the local sw_if_index cache so
     * that subsequent get_swif_idx() lookups (e.g. configure_lcp_interface)
     * resolve without a full sw_interface_dump. */
    if (rc == 0 && new_sw_if_index != (u32) ~0) {
        char subif_name[64];
        u8 *s;

        INTF_TABLE_LOCK();
        snprintf(subif_name, sizeof(subif_name), "%s.%u", hwif_name, sub_id);
        s = format(0, "%s%c", subif_name, 0);
        hash_set_mem(vam->sw_if_index_by_interface_name, s, new_sw_if_index);
        hash_set(interface_name_by_sw_index, new_sw_if_index, s);
        INTF_TABLE_UNLOCK();
    }

    VPP_UNLOCK();
    return rc;
}

int create_sub_interface (const char *hwif_name, u32 sub_id, u16 vlan_id)
{
    return create_sub_interface_mode(hwif_name, sub_id, vlan_id, true);
}

int create_vlan_sub_interface (const char *hwif_name, u32 sub_id, u16 vlan_id)
{
    return create_sub_interface_mode(hwif_name, sub_id, vlan_id, false);
}

int delete_sub_interface (const char *hwif_name, u32 sub_id)
{
    u32 idx;
    int rc;
    vat_main_t *vam = &vat_main;
    char tmpbuf[64];

    VPP_LOCK();

    snprintf(tmpbuf, sizeof(tmpbuf), "%s.%u", hwif_name, sub_id);
    idx = get_swif_idx(vam, tmpbuf);
    SAIVPP_INFO("swif index of interface %s is %u\n", tmpbuf, idx);
    rc = __delete_sub_interface(vam, idx);

    /* Evict from local cache on success. */
    if (rc == 0 && idx != (u32) ~0) {
        hash_pair_t *p;
        u8 *key_to_free = NULL;

        INTF_TABLE_LOCK();
        hash_foreach_pair (p, vam->sw_if_index_by_interface_name, ({
                    if (strcmp((char *) p->key, tmpbuf) == 0) {
                        key_to_free = (u8 *) p->key;
                    }
                }));
        if (key_to_free) {
            hash_unset_mem(vam->sw_if_index_by_interface_name, key_to_free);
            vec_free(key_to_free);
        }
        hash_unset(interface_name_by_sw_index, idx);
        INTF_TABLE_UNLOCK();
    }
    VPP_UNLOCK();
    return rc;
}

static int __set_interface_vrf (vat_main_t *vam, vl_api_interface_index_t if_idx,
                                u32 vrf_id, bool is_ipv6)
{
    vl_api_sw_interface_set_table_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_TABLE, mp);
    mp->sw_if_index = htonl(if_idx);
    mp->vrf_id = htonl(vrf_id);
    mp->is_ipv6 = is_ipv6;

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) if_idx %u vrf_id %u is_ipv6 %d", __func__, ret, if_idx, vrf_id, is_ipv6); }
    else { SAIVPP_INFO("%s if_idx %u vrf_id %u is_ipv6 %d", __func__, if_idx, vrf_id, is_ipv6); }

    VPP_UNLOCK();

    return ret;
}

int set_interface_vrf (const char *hwif_name, u32 sub_id, u32 vrf_id, bool is_ipv6)
{
    u32 idx;
    vat_main_t *vam = &vat_main;
    char tmpbuf[64];

    if (sub_id) {
        snprintf(tmpbuf, sizeof(tmpbuf), "%s.%u", hwif_name, sub_id);
        hwif_name = tmpbuf;
    }
    idx = get_swif_idx(vam, hwif_name);
    SAIVPP_INFO("swif index of interface %s is %u\n", hwif_name, idx);

    return __set_interface_vrf(vam, idx, vrf_id, is_ipv6);
}

static int vpp_intf_events_enable_disable (bool enable)
{
    vat_main_t *vam = &vat_event_main;
    vl_api_want_interface_events_t *mp;
    int ret;

    EVENT_LOCK();
    tl_cur_vam = &vat_event_main;

    __plugin_msg_base = interface_msg_id_base;

    M_EV (WANT_INTERFACE_EVENTS, mp);
    mp->enable_disable = enable;
    mp->pid = htonl((uint32_t)getpid());

    S_EV (mp);
    WR_EV (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) enable %d", __func__, ret, enable); }
    else { SAIVPP_INFO("%s enable %d", __func__, enable); }

    tl_cur_vam = NULL;
    EVENT_UNLOCK();

    return ret;
}

static int __ip_vrf_add_del (vat_main_t *vam, u32 vrf_id,
                             const char *vrf_name, bool is_ipv6, bool is_add)
{
    vl_api_ip_table_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = ip_msg_id_base;

    M (IP_TABLE_ADD_DEL, mp);
    mp->is_add = is_add;
    mp->table.is_ip6 = is_ipv6;
    mp->table.table_id = htonl(vrf_id);

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) vrf_id %u is_ipv6 %d is_add %d", __func__, ret, vrf_id, is_ipv6, is_add); }
    else { SAIVPP_INFO("%s vrf_id %u is_ipv6 %d is_add %d", __func__, vrf_id, is_ipv6, is_add); }

    VPP_UNLOCK();

    return ret;
}

int ip_vrf_add (u32 vrf_id, const char *vrf_name, bool is_ipv6)
{
    vat_main_t *vam = &vat_main;

    return (__ip_vrf_add_del(vam, vrf_id, vrf_name, is_ipv6, true));
}

int ip_vrf_del (u32 vrf_id, const char *vrf_name, bool is_ipv6)
{
    vat_main_t *vam = &vat_main;

    return (__ip_vrf_add_del(vam, vrf_id, vrf_name, is_ipv6, false));
}

static int __ip_nbr_add_del (vat_main_t *vam, vl_api_address_t *nbr_addr, u32 if_idx,
                             uint8_t *mac, bool is_static, bool no_fib_entry, bool is_add)
{
    vl_api_ip_neighbor_add_del_t *mp;
    int ret;
    VPP_LOCK();

    __plugin_msg_base = ip_nbr_msg_id_base;

    M (IP_NEIGHBOR_ADD_DEL, mp);
    mp->is_add = is_add;
    mp->neighbor.flags = IP_API_NEIGHBOR_FLAG_NONE;
    if (is_static) {
        mp->neighbor.flags |= IP_API_NEIGHBOR_FLAG_STATIC;
    }
    if (no_fib_entry) {
        mp->neighbor.flags |= IP_API_NEIGHBOR_FLAG_NO_FIB_ENTRY;
    }
    mp->neighbor.sw_if_index = htonl(if_idx);
    mp->neighbor.ip_address = *nbr_addr;
    memcpy(mp->neighbor.mac_address, mac, sizeof(mp->neighbor.mac_address));

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) if_idx %u is_add %d", __func__, ret, if_idx, is_add); }
    else { SAIVPP_INFO("%s if_idx %u is_add %d", __func__, if_idx, is_add); }

    VPP_UNLOCK();
    return ret;
}

static int ip_nbr_add_del (const char *hwif_name, uint32_t sw_if_index, struct sockaddr *addr,
                           bool is_static, bool no_fib_entry, uint8_t *mac, bool is_add)
{
    vat_main_t *vam = &vat_main;

    vl_api_address_t api_addr;
    if (addr->sa_family == AF_INET) {
        struct sockaddr_in ip4;
        memcpy(&ip4, addr, sizeof(struct sockaddr_in));
        api_addr.af = ADDRESS_IP4;
        memcpy(api_addr.un.ip4, &ip4.sin_addr.s_addr, sizeof(api_addr.un.ip4));

    } else if (addr->sa_family == AF_INET6) {
       struct sockaddr_in6 ip6;
       memcpy(&ip6, addr, sizeof(struct sockaddr_in6));
       api_addr.af = ADDRESS_IP6;
       memcpy(api_addr.un.ip6, &ip6.sin6_addr.s6_addr, sizeof(api_addr.un.ip6));
    } else {
        return -EINVAL;
    }
    if (sw_if_index == (uint32_t)~0) {
        sw_if_index = get_swif_idx(vam, hwif_name);
    }

    return __ip_nbr_add_del(vam, &api_addr, sw_if_index, mac, is_static, no_fib_entry, is_add);
}

int ip4_nbr_add_del (const char *hwif_name, uint32_t sw_if_index, struct sockaddr_in *addr, bool is_static, bool no_fib_entry, uint8_t *mac, bool is_add)
{
    return ip_nbr_add_del(hwif_name, sw_if_index, (struct sockaddr *) addr, is_static, no_fib_entry, mac, is_add);
}

int ip6_nbr_add_del (const char *hwif_name, uint32_t sw_if_index, struct sockaddr_in6 *addr, bool is_static, bool no_fib_entry, uint8_t *mac, bool is_add)
{
    return ip_nbr_add_del(hwif_name, sw_if_index, (struct sockaddr *) addr, is_static, no_fib_entry, mac, is_add);
}

int sw_interface_set_mpls_enable (const char *hwif_name, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_mpls_enable_t *mp;
    u32 sw_if_index;
    int ret;

    VPP_LOCK();

    sw_if_index = get_swif_idx(vam, hwif_name);
    if (sw_if_index == (u32) -1) {
        SAIVPP_ERROR("%s: unknown interface %s", __func__, hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    __plugin_msg_base = mpls_msg_id_base;

    M (SW_INTERFACE_SET_MPLS_ENABLE, mp);
    mp->sw_if_index = htonl(sw_if_index);
    mp->enable = enable;

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, false, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) intf %s enable %d", __func__, ret, hwif_name, enable); }
    else { SAIVPP_INFO("%s intf %s enable %d", __func__, hwif_name, enable); }

    VPP_UNLOCK();

    return ret;
}

int mpls_table_add_del (uint32_t table_id, bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_mpls_table_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = mpls_msg_id_base;

    M (MPLS_TABLE_ADD_DEL, mp);
    mp->mt_is_add = is_add;
    mp->mt_table.mt_table_id = htonl(table_id);

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) table %u is_add %d", __func__, ret, table_id, is_add); }
    else { SAIVPP_INFO("%s table %u is_add %d", __func__, table_id, is_add); }

    VPP_UNLOCK();

    return ret;
}

int mpls_route_add_del (vpp_mpls_route_t *route, bool is_add)
{
    u32 idx, path_count;
    vat_main_t *vam = &vat_main;
    vl_api_mpls_route_t *mr;
    vl_api_mpls_route_add_del_t *mp;
    int ret;

    VPP_LOCK();

    path_count = route->nexthop_cnt;

    /*
     * Validate every path before allocating the API message: the message is
     * only freed once it is sent, so an early return afterwards would leak it.
     */
    for (unsigned int i = 0; i < path_count; i++) {
        if (route->nexthop[i].addr.sa_family != AF_INET &&
            route->nexthop[i].addr.sa_family != AF_INET6) {
            VPP_UNLOCK();
            return -EINVAL;
        }
        if (route->nexthop[i].n_labels > VPP_MPLS_MAX_LABELS) {
            VPP_UNLOCK();
            return -EINVAL;
        }
    }

    __plugin_msg_base = mpls_msg_id_base;

    M22 (MPLS_ROUTE_ADD_DEL, mp, sizeof (vl_api_fib_path_t) * path_count);
    mr = &mp->mr_route;

    mr->mr_table_id = htonl(route->table_id);
    mr->mr_label = htonl(route->label);
    mr->mr_eos = route->eos;
    mr->mr_eos_proto = (u8)((route->eos_proto_af == AF_INET6) ?
        FIB_API_PATH_NH_PROTO_IP6 : FIB_API_PATH_NH_PROTO_IP4);
    mr->mr_is_multicast = false;
    mr->mr_n_paths = (u8)path_count;

    for (unsigned int i = 0; i < path_count; i++) {
        vpp_mpls_nexthop_t *nexthop = &route->nexthop[i];
        vl_api_fib_path_t *fib_path = &mr->mr_paths[i];
        vl_api_address_union_t *nh_addr = &fib_path->nh.address;
        vpp_ip_addr_t *addr = &nexthop->addr;

        memset(fib_path, 0, sizeof(*fib_path));

        if (nexthop->sw_if_index != (u32) -1) {
            fib_path->sw_if_index = htonl(nexthop->sw_if_index);
        } else if (nexthop->hwif_name) {
            idx = get_swif_idx(vam, nexthop->hwif_name);
            fib_path->sw_if_index = htonl(idx != (u32) -1 ? idx : (uint32_t)~0);
        } else {
            fib_path->sw_if_index = htonl((uint32_t)~0);
        }

        if (addr->sa_family == AF_INET) {
            struct sockaddr_in *ip4 = &addr->addr.ip4;
            memcpy(nh_addr->ip4, &ip4->sin_addr.s_addr, sizeof(nh_addr->ip4));
            fib_path->proto = htonl(FIB_API_PATH_NH_PROTO_IP4);
        } else if (addr->sa_family == AF_INET6) {
            struct sockaddr_in6 *ip6 = &addr->addr.ip6;
            memcpy(nh_addr->ip6, &ip6->sin6_addr.s6_addr, sizeof(nh_addr->ip6));
            fib_path->proto = htonl(FIB_API_PATH_NH_PROTO_IP6);
        }

        if (nexthop->type == VPP_NEXTHOP_LOCAL) {
            fib_path->type = htonl(FIB_API_PATH_TYPE_LOCAL);
        } else {
            fib_path->type = htonl(FIB_API_PATH_TYPE_NORMAL);
        }

        fib_path->table_id = 0;
        fib_path->rpf_id = htonl((uint32_t)~0);
        fib_path->weight = nexthop->weight;
        fib_path->preference = nexthop->preference;

        fib_path->n_labels = nexthop->n_labels;
        for (uint8_t l = 0; l < nexthop->n_labels && l < VPP_MPLS_MAX_LABELS; l++) {
            fib_path->label_stack[l].label = htonl(nexthop->label_stack[l].label);
            fib_path->label_stack[l].ttl = nexthop->label_stack[l].ttl;
            fib_path->label_stack[l].exp = nexthop->label_stack[l].exp;
            fib_path->label_stack[l].is_uniform = nexthop->label_stack[l].is_uniform;
        }
    }

    mp->mr_is_add = is_add;
    mp->mr_is_multipath = route->is_multipath;

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) label %u eos %u is_add %d", __func__, ret, route->label, route->eos, is_add); }
    else { SAIVPP_INFO("%s label %u eos %u paths %u is_add %d", __func__, route->label, route->eos, path_count, is_add); }

    VPP_UNLOCK();

    return ret;
}

int ip_route_add_del_get_stats (vpp_ip_route_t *prefix, bool is_add, uint32_t *stats_index)
{
    u32 idx, path_count = 1;
    vat_main_t *vam = &vat_main;
    vpp_ip_addr_t *addr;
    vl_api_ip_route_t *ip_route;
    vl_api_address_t *api_addr;
    vl_api_ip_route_add_del_t *mp;
    int ret;

    VPP_LOCK();

    if (stats_index) {
        *stats_index = UINT32_MAX;
    }

    path_count = prefix->nexthop_cnt;

    if (prefix->prefix_addr.sa_family != AF_INET &&
        prefix->prefix_addr.sa_family != AF_INET6) {
        VPP_UNLOCK();
        return -EINVAL;
    }

    for (unsigned int i = 0; i < path_count; i++) {
        if (prefix->nexthop[i].addr.sa_family != AF_INET &&
            prefix->nexthop[i].addr.sa_family != AF_INET6) {
            VPP_UNLOCK();
            return -EINVAL;
        }
    }

    uint32_t context = VPP_INVALID_CTX_INDEX;
    if (stats_index) {
        context = store_ptr(stats_index);
        if (context == VPP_INVALID_CTX_INDEX) {
            VPP_UNLOCK();
            return -ENOMEM;
        }
    }

    __plugin_msg_base = ip_msg_id_base;

    M22 (IP_ROUTE_ADD_DEL, mp, sizeof (vl_api_fib_path_t) * path_count);
    ip_route = &mp->route;

    api_addr = &ip_route->prefix.address;
    addr = &prefix->prefix_addr;

    if (addr->sa_family == AF_INET) {
        struct sockaddr_in *ip4 = &addr->addr.ip4;
        api_addr->af = ADDRESS_IP4;
        memcpy(api_addr->un.ip4, &ip4->sin_addr.s_addr, sizeof(api_addr->un.ip4));
    } else if (addr->sa_family == AF_INET6) {
        struct sockaddr_in6 *ip6 =  &addr->addr.ip6;
        api_addr->af = ADDRESS_IP6;
        memcpy(api_addr->un.ip6, &ip6->sin6_addr.s6_addr, sizeof(api_addr->un.ip6));
    }
    ip_route->prefix.len = (u8)prefix->prefix_len;
    ip_route->n_paths = (u8)path_count;

    for (unsigned int i = 0; i < path_count; i++) {
        vpp_ip_nexthop_t *nexthop = &prefix->nexthop[i];
        vl_api_fib_path_t *fib_path = &ip_route->paths[i];
        vl_api_address_union_t *nh_addr = &fib_path->nh.address;
        memset (fib_path, 0, sizeof (*fib_path));
        if (nexthop->sw_if_index != (u32) - 1) {
           fib_path->sw_if_index = htonl(nexthop->sw_if_index);
        }
        else if (nexthop->hwif_name) {
            idx = get_swif_idx(vam, nexthop->hwif_name);
            if (idx != (u32) -1) {
                fib_path->sw_if_index = htonl(idx);
            } else {
                printf("Unable to get sw_index for %s\n", nexthop->hwif_name);
            }
        } else {
            fib_path->sw_if_index = htonl((uint32_t)~0);
        }

        addr = &nexthop->addr;

        if (addr->sa_family == AF_INET) {
            struct sockaddr_in *ip4 = &addr->addr.ip4;
            memcpy(nh_addr->ip4, &ip4->sin_addr.s_addr, sizeof(nh_addr->ip4));
            fib_path->proto = htonl(FIB_API_PATH_NH_PROTO_IP4);
        } else if (addr->sa_family == AF_INET6) {
            struct sockaddr_in6 *ip6 =  &addr->addr.ip6;
            memcpy(nh_addr->ip6, &ip6->sin6_addr.s6_addr, sizeof(nh_addr->ip6));
            fib_path->proto = htonl(FIB_API_PATH_NH_PROTO_IP6);
        }
        if (nexthop->type == VPP_NEXTHOP_NORMAL) {
            fib_path->type = htonl(FIB_API_PATH_TYPE_NORMAL);
        } else if (nexthop->type == VPP_NEXTHOP_LOCAL) {
            fib_path->type = htonl(FIB_API_PATH_TYPE_LOCAL);
        } else if (nexthop->type == VPP_NEXTHOP_DROP) {
            fib_path->type = htonl(FIB_API_PATH_TYPE_DROP);
        }
        fib_path->table_id = 0;
        fib_path->rpf_id = htonl((uint32_t)~0);
        fib_path->weight = nexthop->weight;
        fib_path->preference = nexthop->preference;
        /*
         * Clamp before assigning: only VPP_MPLS_MAX_LABELS entries are ever
         * populated below, so an unclamped n_labels would tell VPP the message
         * carries more labels than it actually does.
         */
        uint8_t n_labels = nexthop->n_labels > VPP_MPLS_MAX_LABELS ?
                           VPP_MPLS_MAX_LABELS : nexthop->n_labels;
        fib_path->n_labels = n_labels;
        for (uint8_t l = 0; l < n_labels; l++) {
            fib_path->label_stack[l].label = htonl(nexthop->label_stack[l]);
            fib_path->label_stack[l].ttl = nexthop->out_ttl;
            fib_path->label_stack[l].exp = nexthop->out_exp;
            fib_path->label_stack[l].is_uniform = nexthop->out_is_uniform;
        }
    }
    ip_route->table_id = htonl(prefix->vrf_id);

    mp->is_add = is_add;
    mp->is_multipath = prefix->is_multipath;
    if (context) {
        mp->context = context;
    }

    S (mp);

    WR (ret);

    if (context && get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) vrf %u prefix_len %u is_add %d", __func__, ret, prefix->vrf_id, prefix->prefix_len, is_add); }
    else { SAIVPP_INFO("%s vrf %u prefix_len %u is_add %d", __func__, prefix->vrf_id, prefix->prefix_len, is_add); }

    VPP_UNLOCK();

    return ret;
}

int ip_route_add_del (vpp_ip_route_t *prefix, bool is_add)
{
    return ip_route_add_del_get_stats(prefix, is_add, NULL);
}

/*
 * The equivalent of
 *   ip mroute add [table N] <grp>/<len> via <accept_hwif> Accept
 *   ip mroute add [table N] <grp>/<len> via local Forward
 * or, with is_add false, the removal of both paths, which removes the
 * entry once it has no path left.
 */
int ip6_mroute_local_add_del (uint32_t table_id, const uint8_t grp[16], uint8_t grp_len,
                              const char *accept_hwif, bool with_local_path, bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_ip_mroute_add_del_t *mp;
    vl_api_mfib_path_t *path;
    u32 sw_if_index;
    int ret;

    if (!grp || !accept_hwif || grp_len > 128) {
        return -EINVAL;
    }

    VPP_LOCK();

    sw_if_index = get_swif_idx(vam, accept_hwif);
    if (sw_if_index == (u32) -1) {
        SAIVPP_ERROR("%s: unable to get sw_if_index for %s", __func__, accept_hwif);
        VPP_UNLOCK();
        return -EINVAL;
    }

    __plugin_msg_base = ip_msg_id_base;

    M22 (IP_MROUTE_ADD_DEL, mp,
            sizeof (vl_api_mfib_path_t) * (with_local_path ? 2 : 1));

    mp->is_add = is_add;
    mp->is_multipath = true;
    mp->route.table_id = htonl(table_id);
    mp->route.entry_flags = htonl(MFIB_API_ENTRY_FLAG_NONE);
    mp->route.rpf_id = htonl((uint32_t)~0);
    mp->route.prefix.af = ADDRESS_IP6;
    mp->route.prefix.grp_address_length = htons(grp_len);
    memcpy(mp->route.prefix.grp_address.ip6, grp, sizeof(mp->route.prefix.grp_address.ip6));
    mp->route.n_paths = with_local_path ? 2 : 1;

    path = &mp->route.paths[0];
    memset(path, 0, sizeof(*path) * (with_local_path ? 2 : 1));

    path[0].itf_flags = htonl(MFIB_API_ITF_FLAG_ACCEPT);
    path[0].path.sw_if_index = htonl(sw_if_index);
    path[0].path.type = htonl(FIB_API_PATH_TYPE_NORMAL);
    path[0].path.proto = htonl(FIB_API_PATH_NH_PROTO_IP6);
    path[0].path.rpf_id = htonl((uint32_t)~0);

    if (with_local_path) {
        path[1].itf_flags = htonl(MFIB_API_ITF_FLAG_FORWARD);
        path[1].path.sw_if_index = htonl((uint32_t)~0);
        path[1].path.type = htonl(FIB_API_PATH_TYPE_LOCAL);
        path[1].path.proto = htonl(FIB_API_PATH_NH_PROTO_IP6);
        path[1].path.rpf_id = htonl((uint32_t)~0);
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) table %u accept %s is_add %d", __func__, ret, table_id, accept_hwif, is_add); }
    else { SAIVPP_INFO("%s table %u accept %s is_add %d", __func__, table_id, accept_hwif, is_add); }

    VPP_UNLOCK();

    return ret;
}

static unsigned int ipv4_mask_len (uint32_t mask)
{
    u64 val = 0;

    memcpy(&val, &mask, sizeof(mask));
    return (unsigned int) count_set_bits(val);
}

static unsigned int ipv6_mask_len (const uint8_t *mask)
{
    u64 val = 0, len;

    memcpy(&val, mask, 8);
    len = count_set_bits(val);

    memcpy(&val, &mask[8], 8);
    len += count_set_bits(val);

    return (unsigned int) len;
}

static void vpp_acl_prefix_encode (const vpp_ip_addr_t *addr, const vpp_ip_addr_t *mask,
                                   vl_api_prefix_t *prefix)
{
    vl_api_address_t *api_addr = &prefix->address;

    if (addr->sa_family == AF_INET) {
        api_addr->af = ADDRESS_IP4;
        memcpy(api_addr->un.ip4, &addr->addr.ip4.sin_addr.s_addr, sizeof(api_addr->un.ip4));
        prefix->len = (u8)ipv4_mask_len(mask->addr.ip4.sin_addr.s_addr);
    } else if (addr->sa_family == AF_INET6) {
        api_addr->af = ADDRESS_IP6;
        memcpy(api_addr->un.ip6, &addr->addr.ip6.sin6_addr.s6_addr, sizeof(api_addr->un.ip6));
        prefix->len = (u8)ipv6_mask_len(mask->addr.ip6.sin6_addr.s6_addr);
    } else {
        memset(api_addr, 0, sizeof(*api_addr));
        prefix->len = 0;
    }
}

/* Whether a rule needs a sonic_ext extension: qualifiers or a mirror. */
static bool vpp_acl_rule_has_ext (const vpp_acl_rule_t *in_rule)
{
    return in_rule->in_hwif_name[0] != '\0' || in_rule->outer_vlan_id_mask != 0 ||
           in_rule->mirror;
}

/*
 * Encode one rule into its upstream part and, if vpp_ext is not NULL, its
 * sonic_ext extension. An extension flag is set only when its field is used,
 * so a rule without one has upstream semantics. Called with VPP_LOCK held.
 */
static int vpp_acl_rule_encode (vat_main_t *vam, uint32_t idx, const vpp_acl_rule_t *in_rule,
                                vl_api_acl_rule_t *vpp_rule, vl_api_sonic_acl_ext_t *vpp_ext)
{
    u32 ext_flags = 0;

    vpp_acl_prefix_encode(&in_rule->src_prefix, &in_rule->src_prefix_mask, &vpp_rule->src_prefix);
    vpp_acl_prefix_encode(&in_rule->dst_prefix, &in_rule->dst_prefix_mask, &vpp_rule->dst_prefix);

    vpp_rule->proto = in_rule->proto;
    vpp_rule->srcport_or_icmptype_first = htons(in_rule->srcport_or_icmptype_first);
    vpp_rule->srcport_or_icmptype_last = htons(in_rule->srcport_or_icmptype_last);
    vpp_rule->dstport_or_icmpcode_first = htons(in_rule->dstport_or_icmpcode_first);
    vpp_rule->dstport_or_icmpcode_last = htons(in_rule->dstport_or_icmpcode_last);

    if (vpp_rule->proto != 0) {
        if (vpp_rule->srcport_or_icmptype_first == 0 && vpp_rule->srcport_or_icmptype_last == 0) {
            vpp_rule->srcport_or_icmptype_first = htons(0);
            vpp_rule->srcport_or_icmptype_last = htons(0xFFFF);
        }
        if (vpp_rule->dstport_or_icmpcode_first == 0 && vpp_rule->dstport_or_icmpcode_last == 0) {
            vpp_rule->dstport_or_icmpcode_first = htons(0);
            vpp_rule->dstport_or_icmpcode_last = htons(0xFFFF);
        }
    }

    vpp_rule->tcp_flags_mask = in_rule->tcp_flags_mask;
    vpp_rule->tcp_flags_value = in_rule->tcp_flags_value;
    vpp_rule->is_permit = (vl_api_acl_action_t)in_rule->action;

    if (vpp_ext) {
        clib_memset(vpp_ext, 0, sizeof(*vpp_ext));

        /*
         * Ingress interface match. Resolved here rather than by the caller so
         * the SAI layer keeps working in interface names, as it does for
         * binding. No name means any interface.
         */
        if (in_rule->in_hwif_name[0] != '\0') {
            u32 in_idx = get_swif_idx(vam, in_rule->in_hwif_name);

            if (in_idx == (u32) -1) {
                SAIVPP_ERROR("Unable to get sw_index for %s in acl rule\n",
                             in_rule->in_hwif_name);
                return -EINVAL;
            }
            ext_flags |= SONIC_ACL_EXT_IN_PORT;
            vpp_ext->in_sw_if_index = htonl(in_idx);
        }

        /* A zero mask matches any VLAN. */
        if (in_rule->outer_vlan_id_mask) {
            ext_flags |= SONIC_ACL_EXT_OUTER_VLAN;
            vpp_ext->outer_vlan_id = htons(in_rule->outer_vlan_id);
            vpp_ext->outer_vlan_id_mask = htons(in_rule->outer_vlan_id_mask);
        }

        if (in_rule->mirror) {
            ext_flags |= SONIC_ACL_EXT_MIRROR;
            vpp_ext->mirror_sw_if_index = htonl(in_rule->mirror_sw_if_index);
            vpp_ext->mirror_flags =
                (vl_api_sonic_acl_mirror_flags_t) htonl(in_rule->mirror_flags);
        }
        vpp_ext->flags = (vl_api_sonic_acl_ext_flags_t) htonl(ext_flags);
    }

    SAIVPP_INFO("VPP Rule %u: proto: %u, "
                 "srcport/icmptype: %u-%u, dstport/icmpcode: %u-%u, "
                 "tcp_flags: mask=0x%x, value=0x%x, ext: 0x%x, action: %s",
                 idx,
                 vpp_rule->proto,
                 ntohs(vpp_rule->srcport_or_icmptype_first),
                 ntohs(vpp_rule->srcport_or_icmptype_last),
                 ntohs(vpp_rule->dstport_or_icmpcode_first),
                 ntohs(vpp_rule->dstport_or_icmpcode_last),
                 vpp_rule->tcp_flags_mask,
                 vpp_rule->tcp_flags_value,
                 ext_flags,
                 vpp_rule->is_permit ? "permit" : "deny");
    return 0;
}

/*
 * acl_index is set with the index returned by the VPP API reply.
 *
 * Rules go through the sonic_ext sonic_acl_add_replace message: the upstream
 * ACL rule plus a SONiC extension for the ingress-port and outer-VLAN
 * qualifiers and the mirror action. Binding, deletion and the ACL index
 * space stay with the ACL plugin. Without the sonic_ext ACL API, an ACL
 * whose rules need no extension goes through upstream acl_add_replace, and
 * one that does fails: dropping a qualifier would widen what the rule hits.
 */
int vpp_acl_add_replace (vpp_acl_t *in_acl, uint32_t *acl_index, bool is_replace)
{
    u32 idx, acl_count;
    vat_main_t *vam = &vat_main;
    vl_api_sonic_acl_add_replace_t *ext_mp = NULL;
    vl_api_acl_add_replace_t *mp = NULL;
    void *msg;
    bool use_ext = sonic_ext_acl_msg_id_base != (u16) ~0;
    int ret;

    acl_count = in_acl->count;

    if (!use_ext) {
        for (idx = 0; idx < acl_count; idx++) {
            if (vpp_acl_rule_has_ext(&in_acl->rules[idx])) {
                SAIVPP_ERROR("%s: ACL %s rule %u needs the sonic_ext ACL API, which VPP lacks",
                             __func__, in_acl->acl_name, idx);
                return -ENOTSUP;
            }
        }
    }

    init_vpp_client();

    VPP_LOCK();

#define ACL_ADD_REPLACE_FILL_HDR(m)                                        \
    do {                                                                \
        (m)->count = htonl(acl_count);                                  \
        (m)->acl_index = htonl(is_replace ? *acl_index : (uint32_t)~0); \
        strncpy((char *)(m)->tag, in_acl->acl_name, sizeof ((m)->tag) - 1); \
    } while (0)

    if (use_ext) {
        __plugin_msg_base = sonic_ext_acl_msg_id_base;
        M22 (SONIC_ACL_ADD_REPLACE, ext_mp, sizeof (vl_api_sonic_acl_rule_t) * acl_count);
        ACL_ADD_REPLACE_FILL_HDR(ext_mp);
        msg = ext_mp;
    } else {
        __plugin_msg_base = acl_msg_id_base;
        M22 (ACL_ADD_REPLACE, mp, sizeof (vl_api_acl_rule_t) * acl_count);
        ACL_ADD_REPLACE_FILL_HDR(mp);
        msg = mp;
    }
#undef ACL_ADD_REPLACE_FILL_HDR

    for (idx = 0; idx < acl_count; idx++) {
        if (use_ext) {
            ret = vpp_acl_rule_encode(vam, idx, &in_acl->rules[idx],
                                      &ext_mp->r[idx].rule, &ext_mp->r[idx].ext);
        } else {
            ret = vpp_acl_rule_encode(vam, idx, &in_acl->rules[idx], &mp->r[idx], NULL);
        }
        if (ret) {
            VPP_UNLOCK();
            return ret;
        }
    }
    uint32_t context = store_ptr(acl_index);
    if (context == 0) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    if (use_ext) {
        ext_mp->context = context;
    } else {
        mp->context = context;
    }

    S (msg);

    WR (ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    if (ret) { SAIVPP_ERROR("%s failed(%d) acl_index %u is_replace %d", __func__, ret, *acl_index, is_replace); }
    else { SAIVPP_INFO("%s acl_index %u is_replace %d", __func__, *acl_index, is_replace); }

    VPP_UNLOCK();

    return ret;
}

int vpp_acl_del (uint32_t acl_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_acl_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = acl_msg_id_base;

    M (ACL_DEL, mp);
    mp->acl_index = htonl(acl_index);

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) acl_index %u", __func__, ret, acl_index); }
    else { SAIVPP_INFO("%s acl_index %u", __func__, acl_index); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_egress_mirror_enable_disable(bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_egress_mirror_enable_disable_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M (SONIC_EXT_EGRESS_MIRROR_ENABLE_DISABLE, mp);
    mp->enable = enable;

    S (mp);
    WR (ret);

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_mirror_encap_fixup_enable_disable(uint32_t sw_if_index,
				      uint16_t gre_protocol, uint8_t ttl, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_mirror_encap_fixup_enable_disable_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M (SONIC_EXT_MIRROR_ENCAP_FIXUP_ENABLE_DISABLE, mp);
    mp->sw_if_index = htonl(sw_if_index);
    mp->gre_protocol = htons(gre_protocol);
    mp->hop_limit = ttl;
    mp->enable = enable;

    S (mp);
    WR (ret);

    SAIVPP_INFO("sonic_ext mirror encap fixup: sw_if_index=%u gre_protocol=0x%04x ttl=%u enable=%d ret=%d",
		sw_if_index, gre_protocol, ttl, enable, ret);

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_tunnel_encap_ttl_set(uint32_t sw_if_index, uint8_t ttl)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_tunnel_encap_ttl_set_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_tunnel_msg_id_base;

    M (SONIC_EXT_TUNNEL_ENCAP_TTL_SET, mp);
    mp->sw_if_index = htonl(sw_if_index);
    mp->ttl = ttl;

    S (mp);
    WR (ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sw_if_index %u ttl %u", __func__, ret, sw_if_index, ttl);
    } else {
        SAIVPP_INFO("%s sw_if_index %u ttl %u", __func__, sw_if_index, ttl);
    }

    VPP_UNLOCK();

    return ret;
}

bool vpp_sonic_ext_subnet_decap_supported(void)
{
    init_vpp_client();

    return sonic_ext_subnet_decap_msg_id_base != (u16) ~0;
}

int vpp_sonic_ext_subnet_decap_add_del(bool is_add, uint32_t vrf_id,
                                       vpp_ip_addr_t *dst, uint8_t dst_len,
                                       vpp_ip_addr_t *src, uint8_t src_len,
                                       uint32_t sw_if_index, uint8_t flags)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_subnet_decap_add_del_t *mp;
    vl_api_address_t api_dst, api_src;
    int ret;

    if (!vpp_sonic_ext_subnet_decap_supported())
        return -ENOTSUP;

    if (!vpp_to_vl_api_ip_addr(&api_dst, dst) || !vpp_to_vl_api_ip_addr(&api_src, src))
        return -EINVAL;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_subnet_decap_msg_id_base;

    M (SONIC_EXT_SUBNET_DECAP_ADD_DEL, mp);
    mp->is_add = is_add;
    mp->table_id = htonl(vrf_id);
    mp->dst.address = api_dst;
    mp->src.address = api_src;
    mp->dst.len = dst_len;
    mp->src.len = src_len;
    mp->sw_if_index = htonl(sw_if_index);
    mp->flags = flags;

    S (mp);
    WR (ret);
    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) is_add %d vrf %u dst/%u src/%u sw_if_index %u flags 0x%x",
                     __func__, ret, is_add, vrf_id, dst_len, src_len, sw_if_index, flags);
    } else {
        SAIVPP_INFO("%s is_add %d vrf %u dst/%u src/%u sw_if_index %u flags 0x%x",
                    __func__, is_add, vrf_id, dst_len, src_len, sw_if_index, flags);
    }

    VPP_UNLOCK();

    return ret;
}

#define foreach_vpp_policer_rate_type \
    _(VPP_POLICER_RATE_KBPS, SSE2_QOS_RATE_API_KBPS) \
    _(VPP_POLICER_RATE_PPS, SSE2_QOS_RATE_API_PPS)

#define foreach_vpp_policer_round_type \
    _(VPP_POLICER_ROUND_CLOSEST, SSE2_QOS_ROUND_API_TO_CLOSEST) \
    _(VPP_POLICER_ROUND_UP, SSE2_QOS_ROUND_API_TO_UP) \
    _(VPP_POLICER_ROUND_DOWN, SSE2_QOS_ROUND_API_TO_DOWN)

#define foreach_vpp_policer_type \
    _(VPP_POLICER_TYPE_1R2C, SSE2_QOS_POLICER_TYPE_API_1R2C) \
    _(VPP_POLICER_TYPE_1R3C_RFC2697, SSE2_QOS_POLICER_TYPE_API_1R3C_RFC_2697) \
    _(VPP_POLICER_TYPE_2R3C_RFC2698, SSE2_QOS_POLICER_TYPE_API_2R3C_RFC_2698) \
    _(VPP_POLICER_TYPE_2R3C_RFC4115, SSE2_QOS_POLICER_TYPE_API_2R3C_RFC_4115) \
    _(VPP_POLICER_TYPE_2R3C_MEF5CF1, SSE2_QOS_POLICER_TYPE_API_2R3C_RFC_MEF5CF1)

#define foreach_vpp_policer_action \
    _(VPP_POLICER_ACTION_DROP, SSE2_QOS_ACTION_API_DROP) \
    _(VPP_POLICER_ACTION_TRANSMIT, SSE2_QOS_ACTION_API_TRANSMIT) \
    _(VPP_POLICER_ACTION_MARK_AND_TRANSMIT, SSE2_QOS_ACTION_API_MARK_AND_TRANSMIT)

static vl_api_sse2_qos_rate_type_t vpp_policer_xlate_rate_type(vpp_policer_rate_type_e rate_type)
{
#define _(vpp_type, api_type) case vpp_type: return api_type;
    switch (rate_type)
    {
        foreach_vpp_policer_rate_type;
        default: return SSE2_QOS_RATE_API_KBPS;
    }
#undef _
}

static vl_api_sse2_qos_round_type_t vpp_policer_xlate_round_type(vpp_policer_round_type_e round_type)
{
#define _(vpp_type, api_type) case vpp_type: return api_type;
    switch (round_type)
    {
        foreach_vpp_policer_round_type;
        default: return SSE2_QOS_ROUND_API_TO_CLOSEST;
    }
#undef _
}

static vl_api_sse2_qos_policer_type_t vpp_policer_xlate_type(vpp_policer_type_e type)
{
#define _(vpp_type, api_type) case vpp_type: return api_type;
    switch (type)
    {
        foreach_vpp_policer_type;
        default: return SSE2_QOS_POLICER_TYPE_API_1R2C;
    }
#undef _
}

static vl_api_sse2_qos_action_type_t vpp_policer_xlate_action(vpp_policer_action_e action)
{
#define _(vpp_type, api_type) case vpp_type: return api_type;
    switch (action)
    {
        foreach_vpp_policer_action;
        default: return SSE2_QOS_ACTION_API_DROP;
    }
#undef _
}

int vpp_policer_add_replace (vpp_policer_t *in_policer, uint32_t *policer_index, bool is_replace)
{
    vat_main_t *vam = &vat_main;
    vl_api_policer_add_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    if (is_replace && *policer_index != (uint32_t)~0) {
        vl_api_policer_del_t *dmp;
        int dret;

        __plugin_msg_base = policer_msg_id_base;
        M (POLICER_DEL, dmp);
        dmp->policer_index = htonl(*policer_index);
        S (dmp);
        WR (dret);
        (void) dret;
        /* Best-effort: proceed to (re)create even if the delete failed
         * (e.g. index already gone); the add below is authoritative. */
    }

    __plugin_msg_base = policer_msg_id_base;

    M (POLICER_ADD, mp);

    // Bounded copy (avoid -Wstringop-truncation on strncpy with a
    // possibly-full-length source): explicit memcpy of at most
    // sizeof(mp->name)-1 bytes, always NUL-terminated.
    {
        size_t name_len = strnlen(in_policer->name, sizeof(mp->name) - 1);
        memcpy((char *)mp->name, in_policer->name, name_len);
        ((char *)mp->name)[name_len] = '\0';
    }
    mp->infos.cir = htonl(in_policer->cir);
    mp->infos.eir = htonl(in_policer->eir);
    mp->infos.cb = clib_host_to_net_u64(in_policer->cb);
    mp->infos.eb = clib_host_to_net_u64(in_policer->eb);
    mp->infos.rate_type = vpp_policer_xlate_rate_type(in_policer->rate_type);
    mp->infos.round_type = vpp_policer_xlate_round_type(in_policer->round_type);
    mp->infos.type = vpp_policer_xlate_type(in_policer->type);
    mp->infos.color_aware = in_policer->color_aware;
    mp->infos.conform_action.type = vpp_policer_xlate_action(in_policer->conform_action);
    mp->infos.exceed_action.type = vpp_policer_xlate_action(in_policer->exceed_action);
    mp->infos.violate_action.type = vpp_policer_xlate_action(in_policer->violate_action);

    mp->context = store_ptr(policer_index);

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) name %s", __func__, ret, in_policer->name); }
    else { SAIVPP_INFO("%s name %s -> policer_index %u", __func__, in_policer->name, *policer_index); }

    VPP_UNLOCK();

    return ret;
}

int vpp_policer_del (uint32_t policer_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_policer_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = policer_msg_id_base;

    M (POLICER_DEL, mp);
    mp->policer_index = htonl(policer_index);

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) policer_index %u", __func__, ret, policer_index); }
    else { SAIVPP_INFO("%s policer_index %u", __func__, policer_index); }

    VPP_UNLOCK();

    return ret;
}

/* Read back one native VPP policer's cumulative color counters through
 * the existing reentrant stats client. vpp_stats_dump() invokes the callback
 * once per worker thread; accumulate matching indices across all workers. */
typedef struct _vpp_policer_stats_query
{
    uint32_t policer_index;
    vpp_policer_counters_t *counters;
    bool found;
} vpp_policer_stats_query_t;

static void handle_policer_stat(
        const char *stat_name,
        uint32_t index,
        uint64_t packets,
        uint64_t bytes,
        void *data)
{
    vpp_policer_stats_query_t *query = (vpp_policer_stats_query_t *)data;

    if (index != query->policer_index)
    {
        return;
    }

    if (strcmp(stat_name, "conform") == 0)
    {
        query->counters->green_packets += packets;
        query->counters->green_bytes += bytes;
    }
    else if (strcmp(stat_name, "exceed") == 0)
    {
        query->counters->yellow_packets += packets;
        query->counters->yellow_bytes += bytes;
    }
    else if (strcmp(stat_name, "violate") == 0)
    {
        query->counters->red_packets += packets;
        query->counters->red_bytes += bytes;
    }
    else
    {
        return;
    }

    query->found = true;
}

int vpp_policer_get_counters (uint32_t policer_index, vpp_policer_counters_t *counters)
{
    char path[] = "/net/policer/";
    vpp_policer_stats_query_t query;

    memset(counters, 0, sizeof(*counters));

    query.policer_index = policer_index;
    query.counters = counters;
    query.found = false;

    if (vpp_stats_dump(path, NULL, handle_policer_stat, &query) != 0)
    {
        SAIVPP_ERROR("%s: failed to dump /net/policer/* stats for policer_index %u",
                __func__, policer_index);
        return -1;
    }

    if (!query.found)
    {
        SAIVPP_ERROR("%s: no /net/policer/* stats entries found for policer_index %u",
                __func__, policer_index);
        return -1;
    }

    return 0;
}

/*
 * interface-output-arc ethertype -> policer binding (ARP/LACP/LLDP/
 * UDLD/TTL_ERROR), part of sonic_ext.
 */
int vpp_sonic_ext_copp_ifout_bind(
        uint16_t ethertype,
        const char *policer_name,
        bool is_bind,
        bool match_ip4_ttl_expiring)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_copp_ifout_bind_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M (SONIC_EXT_COPP_IFOUT_BIND, mp);

    mp->ethertype = htons(ethertype);
    snprintf((char *)mp->policer_name, sizeof(mp->policer_name), "%s", policer_name ? policer_name : "");
    mp->is_bind = is_bind;
    mp->match_ip4_ttl_expiring = match_ip4_ttl_expiring;

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) ethertype 0x%04x policer_name %s is_bind %d", __func__, ret, ethertype, policer_name ? policer_name : "", is_bind); }
    else { SAIVPP_INFO("%s ethertype 0x%04x policer_name %s is_bind %d", __func__, ethertype, policer_name ? policer_name : "", is_bind); }

    VPP_UNLOCK();

    return ret;
}

/*
 * Dedicated semantic NEIGHBOR_MISS binding. The provider identifies this
 * reason from its per-buffer side-band rather than from a wire ethertype.
 */
int vpp_sonic_ext_copp_neighbor_miss_bind(
        const char *policer_name,
        bool is_bind)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_copp_neighbor_miss_bind_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_copp_msg_id_base;

    M (SONIC_EXT_COPP_NEIGHBOR_MISS_BIND, mp);

    snprintf((char *)mp->policer_name, sizeof(mp->policer_name), "%s",
            policer_name ? policer_name : "");
    mp->is_bind = is_bind;

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) policer_name %s is_bind %d", __func__, ret, policer_name ? policer_name : "", is_bind); }
    else { SAIVPP_INFO("%s policer_name %s is_bind %d", __func__, policer_name ? policer_name : "", is_bind); }

    VPP_UNLOCK();

    return ret;
}

/* Dedicated DHCPv4/DHCPv6 semantic policer binding. Classifier and MFIB
 * programming in sairedis continue to own TRAP versus COPY delivery. */
int vpp_sonic_ext_copp_dhcp_bind(
        const char *policer_name,
        bool is_ipv6,
        bool is_bind)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_copp_dhcp_bind_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_copp_msg_id_base;

    M (SONIC_EXT_COPP_DHCP_BIND, mp);

    snprintf((char *)mp->policer_name, sizeof(mp->policer_name), "%s",
            policer_name ? policer_name : "");
    mp->is_ipv6 = is_ipv6;
    mp->is_bind = is_bind;

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) policer_name %s is_ipv6 %d is_bind %d", __func__, ret, policer_name ? policer_name : "", is_ipv6, is_bind); }
    else { SAIVPP_INFO("%s policer_name %s is_ipv6 %d is_bind %d", __func__, policer_name ? policer_name : "", is_ipv6, is_bind); }

    VPP_UNLOCK();

    return ret;
}

/*

 * ip4-punt-arc IP2ME address set + shared policer binding, part of
 * sonic_ext (formerly the standalone copp_ip2me_policer plugin).
 */
int vpp_sonic_ext_copp_ip2me_addr_add_del(
        uint32_t addr,
        bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_copp_ip2me_addr_add_del_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M (SONIC_EXT_COPP_IP2ME_ADDR_ADD_DEL, mp);

    mp->addr = addr;
    mp->is_add = is_add;

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, false, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) addr 0x%08x is_add %d", __func__, ret, addr, is_add); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_copp_ip2me_bind(
        const char *policer_name,
        bool is_bind)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_copp_ip2me_bind_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M (SONIC_EXT_COPP_IP2ME_BIND, mp);

    snprintf((char *)mp->policer_name, sizeof(mp->policer_name), "%s", policer_name ? policer_name : "");
    mp->is_bind = is_bind;

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, false, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) policer %s is_bind %d", __func__, ret, policer_name, is_bind); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_copp_ip2me_bind_condition(
        const char *policer_name,
        uint16_t tcp_port,
        bool is_bind)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_copp_ip2me_bind_condition_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M (SONIC_EXT_COPP_IP2ME_BIND_CONDITION, mp);

    snprintf((char *)mp->policer_name, sizeof(mp->policer_name), "%s", policer_name ? policer_name : "");
    mp->tcp_port = htons(tcp_port);
    mp->is_bind = is_bind;

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, false, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) policer %s tcp_port %u is_bind %d", __func__, ret, policer_name, tcp_port, is_bind); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_copp_ttl_punt_bind(
        bool is_bind)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_copp_ttl_punt_bind_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M (SONIC_EXT_COPP_TTL_PUNT_BIND, mp);

    mp->is_bind = is_bind;

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, false, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) is_bind %d", __func__, ret, is_bind); }

    VPP_UNLOCK();

    return ret;
}

int vpp_tunterm_acl_interface_add_del (uint32_t tunterm_index, bool is_bind, const char *hwif_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_tunterm_acl_interface_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = tunterm_msg_id_base;
    M (TUNTERM_ACL_INTERFACE_ADD_DEL, mp);

    if (hwif_name) {
        u32 idx;
        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->is_add = is_bind;
    mp->tunterm_acl_index= htonl(tunterm_index);

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, !is_bind, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) tunterm_index %u is_bind %d", __func__, ret, tunterm_index, is_bind); }
    else { SAIVPP_INFO("%s tunterm_index %u is_bind %d", __func__, tunterm_index, is_bind); }

    VPP_UNLOCK();

    return ret;
}


int vpp_tunterm_acl_del (uint32_t tunterm_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_tunterm_acl_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = tunterm_msg_id_base;
    M (TUNTERM_ACL_DEL, mp);

    mp->tunterm_acl_index= htonl(tunterm_index);

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) tunterm_index %u", __func__, ret, tunterm_index); }
    else { SAIVPP_INFO("%s tunterm_index %u", __func__, tunterm_index); }

    VPP_UNLOCK();

    return ret;
}

int vpp_tunterm_acl_add_replace (uint32_t *tunterm_index, uint32_t count, vpp_tunterm_acl_t *in_acl)
{
    u32 idx;
    vat_main_t *vam = &vat_main;
    vpp_ip_addr_t *addr;
    vpp_tunterm_acl_rule_t *in_rule;
    vl_api_address_t *api_addr;
    vl_api_tunterm_acl_rule_t *vpp_rule;
    vl_api_tunterm_acl_add_replace_t *mp;
    int ret;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = tunterm_msg_id_base;

    M22 (TUNTERM_ACL_ADD_REPLACE, mp, count*sizeof(vl_api_tunterm_acl_rule_t));

    mp->count = htonl(count);
    mp->tunterm_acl_index = htonl(*tunterm_index);

    for (idx = 0; idx < count; idx++) {
        in_rule = &in_acl->rules[idx];
        vpp_rule = &mp->r[idx];

        addr = &in_rule->dst_prefix;
        api_addr = &vpp_rule->dst;

        if (!vpp_to_vl_api_ip_addr(api_addr, addr)) {
            SAIVPP_NOTICE("Unknown protocol in tunterm acl destination prefix");
            VPP_UNLOCK();
            return -EINVAL;
        }

        if (addr->sa_family == AF_INET6) {
            mp->is_ipv6 = true;
        } else {
            mp->is_ipv6 = false;
        }

        if (strlen(in_rule->hwif_name) > 0) {
            u32 my_idx;
            my_idx = get_swif_idx(vam, in_rule->hwif_name);
            if (my_idx != (u32) -1) {
                vpp_rule->path.sw_if_index = htonl(my_idx);
            } else {
                SAIVPP_ERROR("Unable to get sw_index for %s\n", in_rule->hwif_name);
                VPP_UNLOCK();
                return -EINVAL;
            }
        } else {
            SAIVPP_ERROR("No hwif_name provided.\n");
            VPP_UNLOCK();
            return -EINVAL;
        }

        if (in_rule->ip_protocol == 1) {
            vpp_rule->path.proto = htonl(FIB_API_PATH_NH_PROTO_IP4);
            memcpy(vpp_rule->path.nh.address.ip4, &in_rule->next_hop_ip.addr.ip4.sin_addr.s_addr, sizeof(vpp_rule->path.nh.address.ip4));
        } else if (in_rule->ip_protocol == 2) {
            vpp_rule->path.proto  = htonl(FIB_API_PATH_NH_PROTO_IP6);
            memcpy(vpp_rule->path.nh.address.ip6, &in_rule->next_hop_ip.addr.ip6.sin6_addr.s6_addr, sizeof(vpp_rule->path.nh.address.ip6));
        } else {
            SAIVPP_ERROR("Unknown protocol in next hop prefix");
            VPP_UNLOCK();
            return -EINVAL;
        }
    }
    uint32_t context = store_ptr(tunterm_index);
    if (context == 0) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S (mp);

    WR (ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    if (ret) { SAIVPP_ERROR("%s failed(%d) count %u", __func__, ret, count); }
    else { SAIVPP_INFO("%s tunterm_index %u count %u", __func__, *tunterm_index, count); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_trim_global_set(bool is_enable, uint16_t trim_size,
                                  uint8_t dscp_mode, uint8_t dscp_value,
                                  uint8_t tc_value, uint8_t trim_queue)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_trim_global_set_t *mp;
    uint32_t context;
    int ret;

    VPP_LOCK();

    context = store_ptr(&ret);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    __plugin_msg_base = sonic_ext_trim_msg_id_base;
    M (SONIC_EXT_TRIM_GLOBAL_SET, mp);
    mp->context = context;

    mp->is_enable = is_enable;
    mp->trim_size = htons(trim_size);
    mp->dscp_mode = dscp_mode;
    mp->dscp_value = dscp_value;
    mp->tc_value = tc_value;
    mp->trim_queue = trim_queue;

    S (mp);
    WR (ret);
    if (get_index_ptr(context)) {
        release_index(context);
    }

    if (ret) { SAIVPP_ERROR("%s failed(%d) enable %d size %u queue %u", __func__, ret, is_enable, trim_size, trim_queue); }
    else { SAIVPP_INFO("%s enable %d size %u dscp_mode %u dscp %u tc %u queue %u", __func__, is_enable, trim_size, dscp_mode, dscp_value, tc_value, trim_queue); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_trim_dscp_map_set(const uint8_t dscp_to_queue[64])
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_trim_dscp_map_set_t *mp;
    uint32_t context;
    int ret;

    VPP_LOCK();

    context = store_ptr(&ret);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    __plugin_msg_base = sonic_ext_trim_msg_id_base;
    M (SONIC_EXT_TRIM_DSCP_MAP_SET, mp);
    mp->context = context;

    memcpy(mp->dscp_to_queue, dscp_to_queue, 64);

    S (mp);
    WR (ret);
    if (get_index_ptr(context)) {
        release_index(context);
    }

    if (ret) { SAIVPP_ERROR("%s failed(%d)", __func__, ret); }
    else { SAIVPP_INFO("%s ok", __func__); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_trim_queue_set(const char *hwif_name, uint8_t queue,
                                 bool eligible, uint64_t rate_bytes_per_sec,
                                 uint64_t capacity_bytes)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_trim_queue_set_t *mp;
    uint32_t context;
    u32 idx;
    int ret;

    if (!hwif_name) {
        return -EINVAL;
    }

    VPP_LOCK();

    idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    context = store_ptr(&ret);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    __plugin_msg_base = sonic_ext_trim_msg_id_base;
    M (SONIC_EXT_TRIM_QUEUE_SET, mp);
    mp->context = context;

    mp->sw_if_index = htonl(idx);
    mp->queue = queue;
    mp->eligible = eligible;
    mp->rate_bytes_per_sec = htobe64(rate_bytes_per_sec);
    mp->capacity_bytes = htobe64(capacity_bytes);

    S (mp);
    WR (ret);
    if (get_index_ptr(context)) {
        release_index(context);
    }

    if (ret) { SAIVPP_ERROR("%s failed(%d) hwif %s queue %u eligible %d rate %lu cap %lu", __func__, ret, hwif_name, queue, eligible, (unsigned long)rate_bytes_per_sec, (unsigned long)capacity_bytes); }
    else { SAIVPP_INFO("%s hwif %s queue %u eligible %d rate %lu cap %lu", __func__, hwif_name, queue, eligible, (unsigned long)rate_bytes_per_sec, (unsigned long)capacity_bytes); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sonic_ext_trim_counters_get(vpp_sonic_ext_trim_counters_t *out)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_trim_counters_get_t *mp;
    uint32_t context;
    int ret;

    if (!out) {
        return -EINVAL;
    }

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_trim_msg_id_base;
    M (SONIC_EXT_TRIM_COUNTERS_GET, mp);

    context = store_ptr(out);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S (mp);
    WR (ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    if (ret) { SAIVPP_ERROR("%s failed(%d)", __func__, ret); }
    else { SAIVPP_INFO("%s sent %lu drop %lu admit_fail %lu", __func__, (unsigned long)out->trim_sent, (unsigned long)out->trim_drop, (unsigned long)out->trim_admit_fail); }

    VPP_UNLOCK();

    return ret;
}

static int vpp_acl_counters_enable_disable (bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_acl_stats_intf_counters_enable_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = acl_msg_id_base;

    M (ACL_STATS_INTF_COUNTERS_ENABLE, mp);
    mp->enable = enable;

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) enable %d", __func__, ret, enable); }
    else { SAIVPP_INFO("%s enable %d", __func__, enable); }

    VPP_UNLOCK();

    return ret;
}

int vpp_acl_interface_set_acl_list(const char *hwif_name,
        const uint32_t *ingress_acls, uint32_t ingress_count,
        const uint32_t *egress_acls, uint32_t egress_count)
{
    vat_main_t *vam = &vat_main;
    vl_api_acl_interface_set_acl_list_t *mp;
    acl_list_set_result_t result = {0};
    int ret;
    if (!hwif_name || ingress_count > 255 || egress_count > 255 - ingress_count ||
        (ingress_count && !ingress_acls) || (egress_count && !egress_acls)) {
        return -EINVAL;
    }
    // VPP applies the two directions sequentially. Reject duplicate indices
    // in both lists before sending, rather than letting the second one fail.
    for (unsigned int direction = 0; direction < 2; ++direction) {
        const uint32_t *indices = direction ? egress_acls : ingress_acls;
        uint32_t count = direction ? egress_count : ingress_count;
        for (uint32_t i = 0; i < count; ++i) {
            for (uint32_t j = 0; j < i; ++j) {
                if (indices[i] == indices[j]) {
                    return -EINVAL;
                }
            }
        }
    }
    VPP_LOCK();
    u32 index = get_swif_idx(vam, hwif_name);
    if (index == (u32)~0) {
        VPP_UNLOCK();
        return -EINVAL;
    }
    uint32_t context = store_ptr(&result);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    __plugin_msg_base = acl_msg_id_base;
    uint32_t count = ingress_count + egress_count;
    M22(ACL_INTERFACE_SET_ACL_LIST, mp, count * sizeof(mp->acls[0]));
    mp->context = context;
    mp->sw_if_index = htonl(index);
    mp->count = (u8)count;
    mp->n_input = (u8)ingress_count;
    for (uint32_t i = 0; i < count; ++i) {
        mp->acls[i] = htonl(i < ingress_count ? ingress_acls[i] : egress_acls[i - ingress_count]);
    }
    S(mp);
    f64 deadline = vat_time_now(vam) + 10.0;
    while (!result.seen && vat_time_now(vam) < deadline) {
        WR(ret);
        if (ret == -99) {
            break;
        }
        if (!result.seen) {
            vam->result_ready = 0;
        }
    }
    ret = result.seen ? result.retval : -ETIMEDOUT;
    release_index(context);
    if (ret) {
        SAIVPP_ERROR("ACL list replacement failed (%d) on %s", ret, hwif_name);
    }
    VPP_UNLOCK();
    return ret;
}

int vpp_acl_interface_get_acl_list(const char *hwif_name,
        uint32_t *ingress_acls, uint32_t *ingress_count,
        uint32_t *egress_acls, uint32_t *egress_count)
{
    vat_main_t *vam = &vat_main;
    vl_api_acl_interface_list_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    acl_list_dump_result_t result = {0};
    int ret;
    if (!hwif_name || !ingress_acls || !ingress_count || !egress_acls || !egress_count) {
        return -EINVAL;
    }
    VPP_LOCK();
    result.sw_if_index = get_swif_idx(vam, hwif_name);
    if (result.sw_if_index == (u32)~0) {
        VPP_UNLOCK();
        return -EINVAL;
    }
    uint32_t context = store_ptr(&result);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    __plugin_msg_base = acl_msg_id_base;
    M(ACL_INTERFACE_LIST_DUMP, mp);
    mp->context = context;
    mp->sw_if_index = htonl(result.sw_if_index);
    S(mp);
    __plugin_msg_base = memclnt_msg_id_base;
    PING(NULL, mp_ping);
    mp_ping->context = context;
    S(mp_ping);
    // An older request can have timed out. Only our tagged ping proves that
    // this dump has completed, rather than a late reply from that request.
    f64 deadline = vat_time_now(vam) + 10.0;
    while (last_ping_reply_context != context && vat_time_now(vam) < deadline) {
        WR(ret);
        if (ret == -99) {
            break;
        }
        if (last_ping_reply_context != context) {
            vam->result_ready = 0;
        }
    }
    ret = last_ping_reply_context == context ? last_ping_reply_status : -ETIMEDOUT;
    if (ret == 0 && (!result.seen || result.invalid)) {
        ret = -EIO;
    }
    release_index(context);
    if (ret == 0) {
        memcpy(ingress_acls, result.input, result.input_count * sizeof(result.input[0]));
        memcpy(egress_acls, result.output, result.output_count * sizeof(result.output[0]));
        *ingress_count = result.input_count;
        *egress_count = result.output_count;
    }
    VPP_UNLOCK();
    return ret;
}

int __vpp_acl_interface_bind_unbind (const char *hwif_name, uint32_t acl_index,
                                     bool is_input, bool is_bind)
{
    vat_main_t *vam = &vat_main;
    vl_api_acl_interface_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = acl_msg_id_base;
    M (ACL_INTERFACE_ADD_DEL, mp);

    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->is_input = is_input;
    mp->is_add = is_bind;
    mp->acl_index = htonl(acl_index);

    S (mp);
    WR (ret);

    if (ret == VNET_API_ERROR_ACL_IN_USE_INBOUND ||
        ret == VNET_API_ERROR_ACL_IN_USE_OUTBOUND) {
        SAIVPP_NOTICE("ACL index %u is already bound to %s", acl_index, hwif_name);
        ret = 0;
    }

    ret = vpp_normalize_ret(ret, !is_bind, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) acl_index %u is_input %d is_bind %d %s", __func__, ret, acl_index, is_input, is_bind, hwif_name); }
    else { SAIVPP_INFO("%s acl_index %u is_input %d is_bind %d %s", __func__, acl_index, is_input, is_bind, hwif_name); }

    VPP_UNLOCK();

    return ret;
}

int vpp_acl_interface_bind (const char *hwif_name, uint32_t acl_index,
                            bool is_input)
{
    return __vpp_acl_interface_bind_unbind(hwif_name, acl_index, is_input, true);
}

int vpp_acl_interface_unbind (const char *hwif_name, uint32_t acl_index,
                              bool is_input)
{
    return __vpp_acl_interface_bind_unbind(hwif_name, acl_index, is_input, false);
}

int vpp_sflow_enable_disable(const char *hwif_name, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sflow_enable_disable_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sflow_msg_id_base;
    M(SFLOW_ENABLE_DISABLE, mp);

    if(hwif_name){
        u32 idx;
        idx = get_swif_idx(vam, hwif_name);
        if(idx != (u32) - 1){
            mp->hw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get the sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->enable_disable = enable;

    S(mp);
    WR(ret);

    ret = vpp_normalize_ret(ret, false, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) %s enable %d", __func__, ret, hwif_name, enable);
    } else {
        SAIVPP_INFO("%s %s enable %d", __func__, hwif_name, enable);
    }

    VPP_UNLOCK();
    return ret;

}

int vpp_sflow_sampling_rate_set(uint32_t sampling_n)
{
    vat_main_t *vam = &vat_main;
    vl_api_sflow_sampling_rate_set_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sflow_msg_id_base;
    M(SFLOW_SAMPLING_RATE_SET, mp);

    mp->sampling_N = htonl(sampling_n);

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sampling_N %u", __func__, ret, sampling_n);
    } else {
        SAIVPP_INFO("%s sampling_N %u", __func__, sampling_n);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_sflow_drop_monitoring_set(bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sflow_drop_monitoring_set_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sflow_msg_id_base;
    M(SFLOW_DROP_MONITORING_SET, mp);

    mp->drop_M = htonl(enable ? 1 : 0);

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) drop_M %d", __func__, ret, enable);
    } else {
        SAIVPP_INFO("%s drop_M %d", __func__, enable);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_sflow_drop_policer_set(const char *policer_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_sflow_drop_policer_set_t *mp;
    const char *name = policer_name ? policer_name : "";
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sflow_msg_id_base;
    M(SFLOW_DROP_POLICER_SET, mp);

    {
        size_t name_len = strnlen(name, sizeof(mp->name) - 1);
        memcpy((char *)mp->name, name, name_len);
        ((char *)mp->name)[name_len] = '\0';
    }

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) policer '%s'", __func__, ret, name);
    } else {
        SAIVPP_INFO("%s policer '%s'", __func__, name);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_sonic_ext_ip2me_enable_disable(const char *hwif_name, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_ip2me_enable_disable_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;
    M(SONIC_EXT_IP2ME_ENABLE_DISABLE, mp);

    if (hwif_name) {
        u32 idx;
        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get the sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        SAIVPP_ERROR("%s: hwif_name is NULL, cannot %s ip2me", __func__,
                     enable ? "enable" : "disable");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->enable = enable;

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) %s enable %d", __func__, ret, hwif_name, enable);
    } else {
        SAIVPP_INFO("%s %s enable %d", __func__, hwif_name, enable);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_iface_loopback_set_action(const char *hwif_name, int action)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_iface_loopback_set_action_t *mp;
    u32 idx;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;
    M(SONIC_EXT_IFACE_LOOPBACK_SET_ACTION, mp);

    if (!hwif_name) {
        SAIVPP_ERROR("%s: hwif_name is NULL", __func__);
        VPP_UNLOCK();
        return -EINVAL;
    }

    idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("Unable to get the sw_index for %s\n", hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->sw_if_index = htonl(idx);
    mp->action = (u8) action;

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) %s action %d", __func__, ret, hwif_name, action);
    } else {
        SAIVPP_INFO("%s %s action %d", __func__, hwif_name, action);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_sonic_ext_feature_get(const char *feature, bool *enabled)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_feature_get_t *mp;
    int ret;

    if (!feature || !enabled) {
        return -EINVAL;
    }

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;
    M (SONIC_EXT_FEATURE_GET, mp);

    /* Fixed 64-byte field, and M() has already zeroed the message, so a bounded
     * copy leaves it NUL-terminated. */
    strncpy((char *)mp->feature, feature, sizeof(mp->feature) - 1);
    mp->context = store_ptr(enabled);

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) feature %s", __func__, ret, feature);
    } else {
        SAIVPP_INFO("%s %s -> %d", __func__, feature, *enabled);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_pbh_profile_add_del(bool is_add, const vpp_pbh_hash_field_t *fields,
                            uint32_t n_fields, uint32_t *profile_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_pbh_profile_add_del_t *mp;
    uint32_t context, idx;
    int ret;

    if (profile_index == NULL || (is_add && (fields == NULL || n_fields == 0))) {
        return -EINVAL;
    }

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    if (!is_add) {
        n_fields = 0;
    }

    M22(SONIC_EXT_PBH_PROFILE_ADD_DEL, mp,
        sizeof(vl_api_sonic_ext_pbh_hash_field_t) * n_fields);

    mp->is_add = is_add;
    mp->profile_index = htonl(*profile_index);
    mp->n_fields = htonl(n_fields);

    for (idx = 0; idx < n_fields; idx++) {
        vl_api_sonic_ext_pbh_hash_field_t *f = &mp->fields[idx];

        f->field = fields[idx].field;
        f->sequence_id = htonl(fields[idx].sequence_id);
        memcpy(f->mask, fields[idx].mask, sizeof(f->mask));
    }

    context = store_ptr(profile_index);
    if (context == 0) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S(mp);
    WR(ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) is_add %d n_fields %u", __func__, ret,
                     is_add, n_fields);
    } else {
        SAIVPP_INFO("%s is_add %d profile_index %u n_fields %u", __func__,
                    is_add, *profile_index, n_fields);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_pbh_table_add_replace(const char *name, const vpp_pbh_rule_t *rules,
                              uint32_t n_rules, uint32_t *table_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_pbh_table_add_replace_t *mp;
    uint32_t context, idx;
    int ret;

    if (table_index == NULL || (n_rules != 0 && rules == NULL)) {
        return -EINVAL;
    }

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M22(SONIC_EXT_PBH_TABLE_ADD_REPLACE, mp,
        sizeof(vl_api_sonic_ext_pbh_rule_t) * n_rules);

    mp->table_index = htonl(*table_index);
    mp->n_rules = htonl(n_rules);
    if (name) {
        strncpy((char *)mp->name, name, sizeof(mp->name) - 1);
    }

    for (idx = 0; idx < n_rules; idx++) {
        const vpp_pbh_rule_t *in_rule = &rules[idx];
        vl_api_sonic_ext_pbh_rule_t *vpp_rule = &mp->rules[idx];

        vpp_rule->rule_id = htonl(in_rule->rule_id);
        vpp_rule->priority = htonl(in_rule->priority);
        vpp_rule->qualifiers = htonl(in_rule->qualifiers);
        vpp_rule->ether_type = htons(in_rule->ether_type);
        vpp_rule->inner_ether_type = htons(in_rule->inner_ether_type);
        vpp_rule->l4_dst_port = htons(in_rule->l4_dst_port);
        vpp_rule->ip_protocol = in_rule->ip_protocol;
        vpp_rule->ipv6_next_header = in_rule->ipv6_next_header;
        vpp_rule->gre_key = htonl(in_rule->gre_key);
        vpp_rule->gre_key_mask = htonl(in_rule->gre_key_mask);
        vpp_rule->ecmp_profile = htonl(in_rule->ecmp_profile);
        vpp_rule->lag_profile = htonl(in_rule->lag_profile);
        vpp_rule->flow_counter = in_rule->flow_counter;

        SAIVPP_INFO("PBH rule %u: id %u priority %u qualifiers 0x%x "
                    "ecmp_profile %u lag_profile %u",
                    idx, in_rule->rule_id, in_rule->priority,
                    in_rule->qualifiers, in_rule->ecmp_profile,
                    in_rule->lag_profile);
    }

    context = store_ptr(table_index);
    if (context == 0) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S(mp);
    WR(ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) table_index %u n_rules %u", __func__, ret,
                     *table_index, n_rules);
    } else {
        SAIVPP_INFO("%s table_index %u n_rules %u", __func__, *table_index,
                    n_rules);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_pbh_table_del(uint32_t table_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_pbh_table_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_msg_id_base;

    M(SONIC_EXT_PBH_TABLE_DEL, mp);
    mp->table_index = htonl(table_index);

    S(mp);
    WR(ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) table_index %u", __func__, ret, table_index);
    } else {
        SAIVPP_INFO("%s table_index %u", __func__, table_index);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_pbh_interface_attach_detach(const char *hwif_name, uint32_t table_index,
                                    bool attach)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_pbh_interface_attach_detach_t *mp;
    u32 idx;
    int ret;

    if (hwif_name == NULL) {
        return -EINVAL;
    }

    VPP_LOCK();

    idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("Unable to get the sw_index for %s\n", hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    __plugin_msg_base = sonic_ext_msg_id_base;

    M(SONIC_EXT_PBH_INTERFACE_ATTACH_DETACH, mp);
    mp->sw_if_index = htonl(idx);
    mp->table_index = htonl(table_index);
    mp->is_attach = attach;

    S(mp);
    WR(ret);

    ret = vpp_normalize_ret(ret, !attach, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) %s table_index %u attach %d", __func__, ret,
                     hwif_name, table_index, attach);
    } else {
        SAIVPP_INFO("%s %s table_index %u attach %d", __func__, hwif_name,
                    table_index, attach);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_ip_flow_hash_set (uint32_t vrf_id, uint32_t hash_mask, int addr_family)
{
    vat_main_t *vam = &vat_main;
    vl_api_set_ip_flow_hash_v2_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = ip_msg_id_base;

    M (SET_IP_FLOW_HASH_V2, mp);
    mp->table_id = htonl(vrf_id);
    mp->flow_hash_config = htonl(hash_mask);

    if (addr_family == AF_INET) {
        mp->af = ADDRESS_IP4;
    } else if (addr_family == AF_INET6) {
        mp->af = ADDRESS_IP6;
    } else {
        VPP_UNLOCK();
        return -1;
    }

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) vrf_id %u af %d", __func__, ret, vrf_id, addr_family); }
    else { SAIVPP_INFO("%s vrf_id %u af %d", __func__, vrf_id, addr_family); }

    VPP_UNLOCK();

    return ret;
}

int vpp_sflow_interface_sampling_rate_set(const char *hwif_name, uint32_t sampling_n)
{
    vat_main_t *vam = &vat_main;
    vl_api_sflow_interface_sampling_rate_set_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sflow_msg_id_base;
    M(SFLOW_INTERFACE_SAMPLING_RATE_SET, mp);

    if(hwif_name){
        u32 idx = get_swif_idx(vam, hwif_name);
        if(idx != (u32) - 1){
            mp->hw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get the sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        SAIVPP_ERROR("No hwif_name provided");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->sampling_N = htonl(sampling_n);

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) %s sampling_N %u", __func__, ret, hwif_name, sampling_n);
    } else {
        SAIVPP_INFO("%s %s sampling_N %u", __func__, hwif_name, sampling_n);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_sflow_interface_direction_set(const char *hwif_name, uint32_t direction)
{
    vat_main_t *vam = &vat_main;
    vl_api_sflow_interface_direction_set_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sflow_msg_id_base;
    M(SFLOW_INTERFACE_DIRECTION_SET, mp);

    if(hwif_name){
        u32 idx = get_swif_idx(vam, hwif_name);
        if(idx != (u32) - 1){
            mp->hw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get the sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        SAIVPP_ERROR("No hw_index provided");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->direction = htonl(direction);

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) %s direction %u", __func__, ret, hwif_name, direction);
    } else {
        SAIVPP_INFO("%s %s direction %u", __func__, hwif_name, direction);
    }

    VPP_UNLOCK();
    return ret;
}
/*
 * Set the global ECMP flow-hash "router ID" -- the per-router value VPP mixes
 * into the IPv4/IPv6 ECMP flow hash (see ip4_inlines.h / ip6_inlines.h:
 * "a ^= ip_flow_hash_router_id"). This is the natural backend for the SAI
 * switch attribute SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_SEED: changing it
 * re-distributes ECMP/LAG path selection without touching any per-flow state.
 */
int vpp_ip_flow_hash_router_id_set (uint32_t router_id)
{
    vat_main_t *vam = &vat_main;
    vl_api_set_ip_flow_hash_router_id_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = ip_msg_id_base;

    M (SET_IP_FLOW_HASH_ROUTER_ID, mp);
    mp->router_id = htonl(router_id);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) router_id %u", __func__, ret, router_id); }
    else { SAIVPP_INFO("%s router_id %u", __func__, router_id); }

    VPP_UNLOCK();

    return ret;
}

int interface_ip_address_add_del (const char *hwif_name, vpp_ip_route_t *prefix, bool is_add)
{
    vat_main_t *vam = &vat_main;
    vpp_ip_addr_t *addr;
    vl_api_sw_interface_add_del_address_t *mp;
    vl_api_address_t *api_addr;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_ADD_DEL_ADDRESS, mp);

    api_addr = &mp->prefix.address;
    addr = &prefix->prefix_addr;

    if (addr->sa_family == AF_INET) {
        struct sockaddr_in *ip4 = &addr->addr.ip4;
        api_addr->af = ADDRESS_IP4;
        memcpy(api_addr->un.ip4, &ip4->sin_addr.s_addr, sizeof(api_addr->un.ip4));
    } else if (addr->sa_family == AF_INET6) {
        struct sockaddr_in6 *ip6 =  &addr->addr.ip6;
        api_addr->af = ADDRESS_IP6;
        memcpy(api_addr->un.ip6, &ip6->sin6_addr.s6_addr, sizeof(api_addr->un.ip6));
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->prefix.len = (u8)prefix->prefix_len;

    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->is_add = is_add;
    mp->del_all = false;

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s prefix_len %u is_add %d", __func__, ret, hwif_name, prefix->prefix_len, is_add); }
    else { SAIVPP_INFO("%s %s prefix_len %u is_add %d", __func__, hwif_name, prefix->prefix_len, is_add); }

    VPP_UNLOCK();

    return ret;
}

int interface_ip_address_del_all (const char *hwif_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_add_del_address_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_ADD_DEL_ADDRESS, mp);

    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->is_add = false;
    mp->del_all = true;

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s", __func__, ret, hwif_name); }
    else { SAIVPP_INFO("%s %s", __func__, hwif_name); }

    VPP_UNLOCK();

    return ret;
}

int interface_set_state (const char *hwif_name, bool is_up)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_flags_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_FLAGS, mp);
    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->flags = htonl ((is_up) ? IF_STATUS_API_FLAG_ADMIN_UP : 0);

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s is_up %d", __func__, ret, hwif_name, is_up); }
    else { SAIVPP_INFO("%s %s is_up %d", __func__, hwif_name, is_up); }

    VPP_UNLOCK();

    return ret;
}

int interface_set_promiscuous (const char *hwif_name, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_promisc_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_PROMISC, mp);
    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->promisc_on = enable;

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s enable %d", __func__, ret, hwif_name, enable); }
    else { SAIVPP_INFO("%s %s enable %d", __func__, hwif_name, enable); }

    VPP_UNLOCK();

    return ret;
}

int sw_interface_set_ip_directed_broadcast (const char *hwif_name, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_ip_directed_broadcast_t *mp;
    u32 idx;
    int ret;

    if (!hwif_name) {
        return -EINVAL;
    }

    VPP_LOCK();

    idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("Unable to get sw_index for %s", hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_IP_DIRECTED_BROADCAST, mp);
    mp->sw_if_index = htonl(idx);
    mp->enable = enable;

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s enable %d", __func__, ret, hwif_name, enable); }
    else { SAIVPP_INFO("%s %s enable %d", __func__, hwif_name, enable); }

    VPP_UNLOCK();

    return ret;
}

/*
 * Set admin state by sw_if_index, skipping the name lookup that would otherwise
 * require refresh_interfaces_list() and its rebuild of the interface-name hashes.
 */
int interface_set_state_by_index (uint32_t sw_if_index, bool is_up)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_flags_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_FLAGS, mp);
    mp->sw_if_index = htonl(sw_if_index);
    mp->flags = htonl ((is_up) ? IF_STATUS_API_FLAG_ADMIN_UP : 0);

    S (mp);

    WR (ret);

    VPP_UNLOCK();

    return ret;
}

int get_interface_state(const char *hwif_name, vpp_interface_state_t *state)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    interface_state_query_t query = {0};
    int ret;

    if (!hwif_name || !state) {
        SAIVPP_ERROR("%s: missing interface name or output", __func__);
        return -EINVAL;
    }

    VPP_LOCK();

    u32 idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("%s: unable to get sw_index for %s", __func__, hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }
    uint32_t context = store_ptr(&query);
    if (context == 0) {
        SAIVPP_ERROR("%s: cannot allocate query context", __func__);
        VPP_UNLOCK();
        return -ENOMEM;
    }
    __plugin_msg_base = interface_msg_id_base;
    M (SW_INTERFACE_DUMP, mp);
    mp->sw_if_index = htonl(idx);
    mp->context = context;

    S (mp);

    /* Use a control ping for synchronization */
    __plugin_msg_base = memclnt_msg_id_base;

    PING (NULL, mp_ping);
    S (mp_ping);

    WR (ret);

    release_index(context);
    if (ret == 0 && !query.found) {
        ret = -ENOENT;
    }
    if (ret == 0) {
        *state = query.state;
    } else {
        SAIVPP_ERROR("%s: interface dump failed for %s (%d)", __func__, hwif_name, ret);
    }

    VPP_UNLOCK();

    return ret;
}

int interface_get_state(const char *hwif_name, bool *link_is_up)
{
    vpp_interface_state_t state;
    if (!link_is_up) {
        SAIVPP_ERROR("%s: missing link-state output", __func__);
        return -EINVAL;
    }
    int ret = get_interface_state(hwif_name, &state);
    if (ret == 0) {
        *link_is_up = state.link_up;
    }
    return ret;
}

int get_interface_mpls_enabled(const char *hwif_name, bool *enabled)
{
    vat_main_t *vam = &vat_main;
    vl_api_mpls_interface_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    bool result = false;
    int ret;

    if (!hwif_name || !enabled) {
        SAIVPP_ERROR("%s: missing interface name or output", __func__);
        return -EINVAL;
    }

    VPP_LOCK();
    u32 idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("%s: unable to get sw_index for %s", __func__, hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }
    uint32_t context = store_ptr(&result);
    if (context == 0) {
        SAIVPP_ERROR("%s: cannot allocate query context", __func__);
        VPP_UNLOCK();
        return -ENOMEM;
    }

    __plugin_msg_base = mpls_msg_id_base;
    M (MPLS_INTERFACE_DUMP, mp);
    mp->context = context;
    mp->sw_if_index = htonl(idx);
    S (mp);

    __plugin_msg_base = memclnt_msg_id_base;
    PING (NULL, mp_ping);
    S (mp_ping);
    WR (ret);

    release_index(context);
    if (ret == 0) {
        /* The dump returns only interfaces on which MPLS is enabled. */
        *enabled = result;
    } else {
        SAIVPP_ERROR("%s: MPLS dump failed for %s (%d)", __func__, hwif_name, ret);
    }
    VPP_UNLOCK();
    return ret;
}

int vpp_refresh_interface_speed (const char *hwif_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_DUMP, mp);

    u32 idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("%s: unable to get sw_index for %s", __func__, hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->sw_if_index = htonl(idx);
    /* context=0 so the details handler takes the normal path and
     * updates link_speed_by_sw_index. */

    S (mp);

    __plugin_msg_base = memclnt_msg_id_base;
    PING (NULL, mp_ping);
    S (mp_ping);

    WR (ret);

    if (ret) {
        SAIVPP_ERROR("%s: dump failed(%d) for %s (idx %u)", __func__, ret, hwif_name, idx);
    } else {
        SAIVPP_INFO("%s: refreshed speed for %s (idx %u)", __func__, hwif_name, idx);
    }

    VPP_UNLOCK();

    return ret;
}

int vpp_get_interface_speed (const char *hwif_name, uint32_t *speed)
{
    vat_main_t *vam = &vat_main;
    uword *p;

    VPP_LOCK();

    u32 idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        VPP_UNLOCK();
        return -EINVAL;
    }

    INTF_TABLE_LOCK();
    p = hash_get(link_speed_by_sw_index, idx);
    if (!p) {
        INTF_TABLE_UNLOCK();
        VPP_UNLOCK();
        return -ENOENT;
    }

    *speed = (uint32_t) p[0];
    INTF_TABLE_UNLOCK();

    if (*speed == 0 || *speed == UINT32_MAX) {
        VPP_UNLOCK();
        return -ENOENT;
    }

    VPP_UNLOCK();

    return 0;
}

/*
 * Block until VPP pushes a message on the event socket or timeout_ms elapses,
 * so the event thread dispatches MAC/interface/BFD events as they arrive
 * instead of on a fixed tick. Returns > 0 if the socket has something to read
 * or has failed, which vpp_drain_events() handles, and 0 after a quiet
 * interval, which the caller checks with vpp_sync_for_events()'s ping. Only the
 * event thread reconnects the event socket, so its fd is stable here without
 * EVENT_LOCK. A disconnected client (fd 0 after vl_socket_client_disconnect2)
 * polls no fd, which just sleeps for the timeout.
 */
int vpp_wait_for_events (int timeout_ms)
{
    struct pollfd pfd;
    int rv;

    pfd.fd = (event_client_connected && event_socket_client_main.socket_fd > 0) ?
        event_socket_client_main.socket_fd : -1;
    pfd.events = POLLIN;
    pfd.revents = 0;

    rv = poll(&pfd, 1, timeout_ms);
    if (rv < 0 && errno != EINTR) {
        SAIVPP_WARN("poll on vpp event socket failed: %s", strerror(errno));
    }

    return rv;
}

/* Socket reads per vpp_drain_events() call, each of up to the client's 4 KB buffer */
#define VPP_EVENT_DRAIN_MAX_READS 64

/*
 * Dispatch the messages VPP has written to the event socket, without a ping:
 * the event thread calls this when vpp_wait_for_events() reports the socket
 * readable. vl_socket_client_read2() returns once it has dispatched the
 * messages one read got, but spins on EAGAIN if nothing has arrived, and on a
 * closed socket, so it only runs while poll() reports data, and a hung-up
 * socket counts as failed. Messages still buffered on that socket are lost,
 * like those VPP sends while the socket is down: the FDB, link state and BFD
 * state resyncs after the reconnect recover both. The reads are bounded, so
 * that a stream of events cannot keep vpp_mutex, which every VPP API call
 * takes; what is left wakes the event thread again at once. A failure
 * reconnects, as in vpp_sync_for_events().
 */
int vpp_drain_events (void)
{
    socket_client_main_t *scm = &event_socket_client_main;
    struct pollfd pfd;
    int reads, ret = 0;

    if (!event_client_connected || scm->socket_fd <= 0)
        return 0;

    EVENT_LOCK();
    tl_cur_vam = &vat_event_main;

    pfd.fd = scm->socket_fd;
    pfd.events = POLLIN;

    for (reads = 0; reads < VPP_EVENT_DRAIN_MAX_READS; reads++)
    {
        pfd.revents = 0;

        if (poll(&pfd, 1, 0) <= 0)
            break;

        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            vl_socket_client_read2(scm, 0) < 0)
        {
            ret = -1;
            break;
        }
    }

    tl_cur_vam = NULL;
    EVENT_UNLOCK();

    if (ret < 0)
    {
        SAIVPP_ERROR("vpp event socket read failed, reconnecting event socket\n");
        vpp_event_reconnect();
    }

    return ret;
}

/*
 * Synchronize with VPP via the dedicated event socket. Runs under EVENT_LOCK;
 * must not acquire VPP_LOCK (see EVENT_LOCK comment above).
 */
int vpp_sync_for_events ()
{
    vat_main_t *vam = &vat_event_main;
    vl_api_control_ping_t *mp_ping;
    int ret;

    if (!event_client_connected)
    {
        if (vpp_event_reconnect() != 0)
            return -1;
    }

    EVENT_LOCK();
    tl_cur_vam = &vat_event_main;

    vam->result_ready = 0;

    /* Use a control ping for synchronization */
    __plugin_msg_base = memclnt_msg_id_base;

    PING_EV (mp_ping);
    S_EV (mp_ping);

    WR_EV (ret);

    tl_cur_vam = NULL;
    EVENT_UNLOCK();

    if (ret < 0)
    {
        SAIVPP_ERROR("vpp_sync_for_events failed (%d), reconnecting event socket\n", ret);
        vpp_event_reconnect();
    }

    return ret;
}

int sw_interface_set_mtu (const char *hwif_name, uint32_t mtu)
{
    const uint32_t values[4] = {mtu, 0, 0, 0};
    return sw_interface_set_mtu_all(hwif_name, values);
}

int sw_interface_set_mtu_all(const char *hwif_name, const uint32_t mtu[4])
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_mtu_t *mp;
    int ret;

    if (!mtu) {
        SAIVPP_ERROR("%s: missing MTU values", __func__);
        return -EINVAL;
    }

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_MTU, mp);
    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    for (size_t i = 0; i < 4; ++i) {
        mp->mtu[i] = htonl(mtu[i]);
    }

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s mtu %u", __func__, ret, hwif_name, mtu[0]); }
    else { SAIVPP_INFO("%s %s mtu %u", __func__, hwif_name, mtu[0]); }

    VPP_UNLOCK();

    return ret;
}

int sw_interface_set_link_speed (const char *hwif_name, uint32_t link_speed)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_link_speed_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_LINK_SPEED, mp);
    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->link_speed = htonl(link_speed);

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s link_speed %u", __func__, ret, hwif_name, link_speed); }
    else { SAIVPP_INFO("%s %s link_speed %u", __func__, hwif_name, link_speed); }

    VPP_UNLOCK();

    return ret;
}

int sw_interface_set_mac (const char *hwif_name, uint8_t *mac_address)
{
    vat_main_t *vam = &vat_main;
    u32 idx;

    if (hwif_name == NULL) {
        SAIVPP_ERROR("hwif_name cannot be NULL");
        return -EINVAL;
    }

    VPP_LOCK();
    idx = get_swif_idx(vam, hwif_name);
    VPP_UNLOCK();

    if (idx == (u32) -1) {
        SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
        return -EINVAL;
    }

    /* Reuse the index based implementation for the actual VPP API call. */
    return sw_interface_set_mac_by_index(idx, mac_address);
}

int sw_interface_set_mac_by_index (uint32_t sw_if_index, uint8_t *mac_address)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_mac_address_t *mp;
    int ret;

    if (mac_address == NULL) {
        SAIVPP_ERROR("mac address can't be NULL");
        return -EINVAL;
    }

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_MAC_ADDRESS, mp);

    mp->sw_if_index = htonl(sw_if_index);
    memcpy(mp->mac_address, mac_address, sizeof(mp->mac_address));

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) sw_if_index %u", __func__, ret, sw_if_index); }
    else { SAIVPP_INFO("%s sw_if_index %u", __func__, sw_if_index); }

    VPP_UNLOCK();

    return ret;
}

int hw_interface_set_mtu (const char *hwif_name, uint32_t mtu)
{
    vat_main_t *vam = &vat_main;
    vl_api_hw_interface_set_mtu_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (HW_INTERFACE_SET_MTU, mp);
    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->mtu = htons((uint16_t)mtu);

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s mtu %u", __func__, ret, hwif_name, mtu); }
    else { SAIVPP_INFO("%s %s mtu %u", __func__, hwif_name, mtu); }

    VPP_UNLOCK();

    return ret;
}

int sw_interface_ip6_enable_disable(const char *hwif_name, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_ip6_enable_disable_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = ip_msg_id_base;

    M (SW_INTERFACE_IP6_ENABLE_DISABLE, mp);
    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->enable = enable;

    S (mp);

    WR (ret);

    /* enable is an "add"; disable is a "delete". Tolerate VALUE_EXIST when
     * enabling an interface whose IPv6 is already enabled (and NO_SUCH_ENTRY
     * when disabling one that is already disabled) so host-interface recreate
     * in a single process is idempotent. */
    ret = vpp_normalize_ret(ret, !enable, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s enable %d", __func__, ret, hwif_name, enable); }
    else { SAIVPP_INFO("%s %s enable %d", __func__, hwif_name, enable); }

    VPP_UNLOCK();

    return ret;
}

int sw_interface_feature_enable_disable(const char *hwif_name, const char *arc_name,
                                        const char *feature_name, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_feature_enable_disable_t *mp;
    u32 idx;
    int ret;

    if (!hwif_name || !arc_name || !feature_name)
        return -EINVAL;

    VPP_LOCK();

    idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    __plugin_msg_base = feature_msg_id_base;

    M (FEATURE_ENABLE_DISABLE, mp);
    mp->sw_if_index = htonl(idx);
    mp->enable = enable;
    strncpy((char *) mp->arc_name, arc_name, sizeof(mp->arc_name) - 1);
    strncpy((char *) mp->feature_name, feature_name, sizeof(mp->feature_name) - 1);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s %s/%s enable %d", __func__, ret, hwif_name, arc_name, feature_name, enable); }
    else { SAIVPP_INFO("%s %s %s/%s enable %d", __func__, hwif_name, arc_name, feature_name, enable); }

    VPP_UNLOCK();

    return ret;
}

int vpp_bridge_domain_add_del(uint32_t bridge_id, bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_bridge_domain_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (BRIDGE_DOMAIN_ADD_DEL, mp);
    mp->is_add = is_add;
    mp->bd_id = htonl(bridge_id);

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) bd_id %u is_add %d", __func__, ret, bridge_id, is_add); }
    else { SAIVPP_INFO("%s bd_id %u is_add %d", __func__, bridge_id, is_add); }

    VPP_UNLOCK();

    return ret;
}
int set_sw_interface_l2_bridge_shg_by_index(uint32_t sw_if_index, uint32_t bridge_id, bool l2_mode, uint32_t port_type, uint8_t shg)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_l2_bridge_t *mp;
    int ret;

    VPP_LOCK();

    if (l2_mode && (bridge_id == 0))
    {
      SAIVPP_ERROR("Invalide Bridge id\n");
      VPP_UNLOCK();
      return -EINVAL;
    }

    __plugin_msg_base = l2_msg_id_base;

    M (SW_INTERFACE_SET_L2_BRIDGE, mp);

    mp->rx_sw_if_index = htonl(sw_if_index);
    mp->bd_id = htonl (bridge_id);
    mp->shg = (u8) shg;
    mp->port_type = htonl (port_type);
    mp->enable = l2_mode;

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) sw_if_index %u bd_id %u l2_mode %d shg %u", __func__, ret, sw_if_index, bridge_id, l2_mode, shg); }
    else { SAIVPP_INFO("%s sw_if_index %u bd_id %u l2_mode %d shg %u", __func__, sw_if_index, bridge_id, l2_mode, shg); }

    VPP_UNLOCK();

    return ret;
}

int set_sw_interface_l2_bridge_by_index(uint32_t sw_if_index, uint32_t bridge_id, bool l2_mode, uint32_t port_type)
{
    return set_sw_interface_l2_bridge_shg_by_index(sw_if_index, bridge_id, l2_mode, port_type, 0);
}

int set_l2_interface_flags_by_index(uint32_t sw_if_index,
                                     vpp_bd_flags_t flags, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_l2_flags_t *mp;
    const uint32_t supported = VPP_BD_FLAG_LEARN | VPP_BD_FLAG_FWD |
        VPP_BD_FLAG_FLOOD | VPP_BD_FLAG_UU_FLOOD | VPP_BD_FLAG_ARP_TERM;
    int ret;

    if (sw_if_index == (uint32_t)~0 || ((uint32_t)flags & ~supported)) {
        SAIVPP_ERROR("Invalid L2 interface %u or unsupported flags %#x",
                     sw_if_index, (uint32_t)flags);
        return -EINVAL;
    }
    if (flags == VPP_BD_FLAG_NONE) {
        return 0;
    }

    VPP_LOCK();
    __plugin_msg_base = l2_msg_id_base;
    M (L2_FLAGS, mp);
    mp->sw_if_index = htonl(sw_if_index);
    mp->is_set = enable;
    mp->feature_bitmap = htonl((uint32_t)flags);
    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) sw_if_index %u flags %#x enable %d",
                            __func__, ret, sw_if_index, (uint32_t)flags, enable); }
    else { SAIVPP_INFO("%s sw_if_index %u flags %#x enable %d", __func__,
                       sw_if_index, (uint32_t)flags, enable); }
    VPP_UNLOCK();
    return ret;
}

int set_sw_interface_l2_bridge(const char *hwif_name, uint32_t bridge_id, bool l2_mode, uint32_t port_type)
{
    vat_main_t *vam = &vat_main;

    if (hwif_name) {
            u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            return set_sw_interface_l2_bridge_by_index(idx, bridge_id, l2_mode, port_type);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            return -EINVAL;
        }
    } else {
        return -EINVAL;
    }

}

int set_l2_interface_vlan_tag_rewrite(const char *hwif_name, uint32_t tag1, uint32_t tag2, uint32_t push_dot1q, uint32_t vtr_op)
{
    vat_main_t *vam = &vat_main;
    vl_api_l2_interface_vlan_tag_rewrite_t * mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (L2_INTERFACE_VLAN_TAG_REWRITE, mp);
    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }
    mp->vtr_op = htonl(vtr_op);
    mp->push_dot1q = htonl(push_dot1q);
    mp->tag1 = htonl(tag1);
    mp->tag2 = htonl(tag2);

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s vtr_op %u tag1 %u", __func__, ret, hwif_name, vtr_op, tag1); }
    else { SAIVPP_INFO("%s %s vtr_op %u tag1 %u", __func__, hwif_name, vtr_op, tag1); }

    VPP_UNLOCK();

    return ret;
}

int bridge_domain_get_member_count (uint32_t bd_id, uint32_t *member_count)
{
    vat_main_t *vam = &vat_main;
    vl_api_bridge_domain_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (BRIDGE_DOMAIN_DUMP, mp);

    if (bd_id == 0 || bd_id == (uint32_t)~0) {
        SAIVPP_ERROR("Invalid bridge id \n");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->bd_id = htonl(bd_id);
    mp->sw_if_index = htonl((uint32_t)~0);
    uint32_t context = store_ptr(member_count);
    if (context == 0) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S (mp);

    /* Use a control ping for synchronization */
    __plugin_msg_base = memclnt_msg_id_base;

    PING (NULL, mp_ping);
    S (mp_ping);

    WR (ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    VPP_UNLOCK();

    return ret;
}
int create_bvi_interface(uint8_t *mac_address, u32 instance)
{
    vat_main_t *vam = &vat_main;
    vl_api_bvi_create_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (BVI_CREATE, mp);

    if (mac_address == NULL) {
        SAIVPP_ERROR("Invalid mac address \n");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->user_instance = htonl(instance);
    memcpy(mp->mac, mac_address, sizeof(mp->mac));

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) instance %u", __func__, ret, instance); }
    else { SAIVPP_INFO("%s instance %u", __func__, instance); }

    VPP_UNLOCK();

    return ret;
}

int delete_bvi_interface(const char *hwif_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_bvi_delete_t * mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (BVI_DELETE, mp);

    if (hwif_name) {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    } else {
        VPP_UNLOCK();
        return -EINVAL;
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s", __func__, ret, hwif_name); }
    else { SAIVPP_INFO("%s %s", __func__, hwif_name); }

    VPP_UNLOCK();

    return ret;
}

int set_bridge_domain_flags(uint32_t bd_id, vpp_bd_flags_t flag, bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_bridge_flags_t * mp;
    int ret;

    SAIVPP_NOTICE("Setting the bd:%d flag %d\n",bd_id,flag);
    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (BRIDGE_FLAGS, mp);

    mp->bd_id = htonl(bd_id);
    mp->is_set = enable;
    mp->flags = htonl(flag);
    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) bd_id %u flag %d enable %d", __func__, ret, bd_id, flag, enable); }
    else { SAIVPP_INFO("%s bd_id %u flag %d enable %d", __func__, bd_id, flag, enable); }

    VPP_UNLOCK();

    return ret;
}

int vpp_bridge_domain_set_mac_age(uint32_t bd_id, uint8_t mac_age)
{
    vat_main_t *vam = &vat_main;
    vl_api_bridge_domain_set_mac_age_t *mp;
    uint32_t context;
    int ret;

    VPP_LOCK();

    /*
     * Tagged, so that the reply to a request that timed out can't pass for
     * this one's: a MAC age VPP rejected would be taken as set on all bridge
     * domains, and not set again.
     */
    context = store_ptr(&ret);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }

    __plugin_msg_base = l2_msg_id_base;

    M (BRIDGE_DOMAIN_SET_MAC_AGE, mp);

    mp->context = context;
    mp->bd_id = htonl(bd_id);
    mp->mac_age = mac_age;
    S (mp);

    WR (ret);
    ret = finish_tagged_request(context, ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) bd_id %u mac_age %u", __func__, ret, bd_id, mac_age); }
    else { SAIVPP_INFO("%s bd_id %u mac_age %u", __func__, bd_id, mac_age); }

    VPP_UNLOCK();

    return ret;
}

int vpp_vxlan_tunnel_add_del(vpp_vxlan_tunnel_t *tunnel, bool is_add, u32 *sw_if_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_vxlan_add_del_tunnel_v3_t *mp;
    int ret;
    vpp_ip_addr_t *addr;
    vl_api_address_t *api_addr;

    VPP_LOCK();

    __plugin_msg_base = vxlan_msg_id_base;

    M (VXLAN_ADD_DEL_TUNNEL_V3, mp);

    mp->is_add = is_add;
    mp->instance = htonl(tunnel->instance);
    api_addr = &mp->src_address;
    addr = &tunnel->src_address;
    if (addr->sa_family == AF_INET) {
        struct sockaddr_in *ip4 = &addr->addr.ip4;
        api_addr->af = ADDRESS_IP4;
        memcpy(api_addr->un.ip4, &ip4->sin_addr.s_addr, sizeof(api_addr->un.ip4));
    } else if (addr->sa_family == AF_INET6) {
        struct sockaddr_in6 *ip6 =  &addr->addr.ip6;
        api_addr->af = ADDRESS_IP6;
        memcpy(api_addr->un.ip6, &ip6->sin6_addr.s6_addr, sizeof(api_addr->un.ip6));
    } else {
            VPP_UNLOCK();
            return -EINVAL;
    }

    api_addr = &mp->dst_address;
    addr = &tunnel->dst_address;
    if (addr->sa_family == AF_INET) {
        struct sockaddr_in *ip4 = &addr->addr.ip4;
        api_addr->af = ADDRESS_IP4;
        memcpy(api_addr->un.ip4, &ip4->sin_addr.s_addr, sizeof(api_addr->un.ip4));
    } else if (addr->sa_family == AF_INET6) {
        struct sockaddr_in6 *ip6 =  &addr->addr.ip6;
        api_addr->af = ADDRESS_IP6;
        memcpy(api_addr->un.ip6, &ip6->sin6_addr.s6_addr, sizeof(api_addr->un.ip6));
    } else {
            VPP_UNLOCK();
            return -EINVAL;
    }

    mp->src_port = htons(tunnel->src_port);
    mp->dst_port = htons(tunnel->dst_port);
    mp->mcast_sw_if_index = htonl(tunnel->mcast_sw_if_index);
    mp->encap_vrf_id = htonl(tunnel->encap_vrf_id);
    mp->vni = htonl(tunnel->vni);
    mp->is_l3 = tunnel->is_l3;
    {
        /* SONiC VNET decap-any: signal a source-independent decap term by
         * setting the high bit of the wire decap_next_index. Force a valid
         * default next index if the caller left it unset (~0), so the bit is
         * distinguishable and the stripped value stays valid in VPP. */
        u32 dni = tunnel->decap_next_index;
        if (tunnel->decap_any) {
            if (dni == (u32)~0) {
                dni = VPP_VXLAN_DECAP_NEXT_L2_INPUT;
            }
            dni |= VPP_VXLAN_DECAP_ANY_FLAG;
        }
        mp->decap_next_index = htonl(dni);
    }

    S (mp);
    WR (ret);
    //reply handler needs to set vam->sw_if_index from reply msg
    *sw_if_index = vam->sw_if_index;

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) vni %u is_add %d", __func__, ret, tunnel->vni, is_add); }
    else { SAIVPP_INFO("%s vni %u is_add %d sw_if_index %u", __func__, tunnel->vni, is_add, *sw_if_index); }

    VPP_UNLOCK();
    return ret;
}

int vpp_ip_addr_t_to_string(vpp_ip_addr_t *ip_addr, char *buffer, size_t maxlen)
{
    struct sockaddr_in *ip4;
    struct sockaddr_in6 *ip6;
    buffer[0] = 0;
    if (ip_addr->sa_family == AF_INET) {
        ip4 = &ip_addr->addr.ip4;
        if(inet_ntop(AF_INET, &ip4->sin_addr, buffer, (socklen_t)maxlen) == NULL){
            return -1;
        }
    } else if (ip_addr->sa_family == AF_INET6) {
        ip6 = &ip_addr->addr.ip6;
        if (inet_ntop(AF_INET6, &ip6->sin6_addr, buffer, (socklen_t)maxlen) == NULL){
            return -1;
        }
    } else {
        return -1;
    }
    return 0;
}

int l2fib_add_del(const char *hwif_name, const uint8_t *mac, uint32_t bd_id, bool is_add, bool is_static_mac)
{

    vat_main_t *vam = &vat_main;
    vl_api_l2fib_add_del_t* mp;

    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (L2FIB_ADD_DEL, mp);

    if (hwif_name)
    {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1)
        {
            mp->sw_if_index = htonl(idx);
        }
        else
        {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    }
    else
    {
        VPP_UNLOCK();
        return -EINVAL;
    }

    if (bd_id == 0 || bd_id == (uint32_t)~0)
    {
        SAIVPP_ERROR("Invalid bridge id for add/del\n");
        VPP_UNLOCK();
        return -EINVAL;
    }
    memcpy(mp->mac, mac, sizeof(mp->mac));
    mp->bd_id = htonl(bd_id);
    mp->is_add = is_add;
    mp->static_mac = is_static_mac;

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s bd_id %u is_add %d", __func__, ret, hwif_name, bd_id, is_add); }
    else { SAIVPP_INFO("%s %s bd_id %u is_add %d", __func__, hwif_name, bd_id, is_add); }

    VPP_UNLOCK();

    return ret;
}

int l2fib_add_del_by_index(uint32_t sw_if_index, const uint8_t *mac, uint32_t bd_id, bool is_add, bool is_static_mac)
{
    vat_main_t *vam = &vat_main;
    vl_api_l2fib_add_del_t* mp;
    int ret;

    if (bd_id == 0 || bd_id == (uint32_t)~0)
    {
        SAIVPP_ERROR("Invalid bridge id for add/del\n");
        return -EINVAL;
    }

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (L2FIB_ADD_DEL, mp);

    mp->sw_if_index = htonl(sw_if_index);
    memcpy(mp->mac, mac, sizeof(mp->mac));
    mp->bd_id = htonl(bd_id);
    mp->is_add = is_add;
    mp->static_mac = is_static_mac;

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) sw_if_index %u bd_id %u is_add %d", __func__, ret, sw_if_index, bd_id, is_add); }
    else { SAIVPP_INFO("%s sw_if_index %u bd_id %u is_add %d", __func__, sw_if_index, bd_id, is_add); }

    VPP_UNLOCK();

    return ret;
}

int l2fib_flush_all()
{

    vat_main_t *vam = &vat_main;
    vl_api_l2fib_flush_all_t* mp;

    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (L2FIB_FLUSH_ALL, mp);

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d)", __func__, ret); }
    else { SAIVPP_INFO("%s", __func__); }

    VPP_UNLOCK();

    return ret;
}

int l2fib_flush_int(const char *hwif_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_l2fib_flush_int_t* mp;

    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (L2FIB_FLUSH_INT, mp);

    if (hwif_name)
    {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1)
        {
            mp->sw_if_index = htonl(idx);
        }
        else
        {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    }
    else
    {
        VPP_UNLOCK();
        return -EINVAL;
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s", __func__, ret, hwif_name); }
    else { SAIVPP_INFO("%s %s", __func__, hwif_name); }

    VPP_UNLOCK();

    return ret;
}

int l2fib_flush_bd(uint32_t bd_id)
{
    vat_main_t *vam = &vat_main;
    vl_api_l2fib_flush_bd_t* mp;

    int ret;

    VPP_LOCK();

    __plugin_msg_base = l2_msg_id_base;

    M (L2FIB_FLUSH_BD, mp);

    if (bd_id == 0 || bd_id == (uint32_t)~0)
    {
        SAIVPP_ERROR("Invalid bridge id for Flush FDB Entry\n");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->bd_id = htonl(bd_id);

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) bd_id %u", __func__, ret, bd_id); }
    else { SAIVPP_INFO("%s bd_id %u", __func__, bd_id); }

    VPP_UNLOCK();

    return ret;
}

int bfd_udp_add(bool multihop, const char *hwif_name, vpp_ip_addr_t *local_addr,
                vpp_ip_addr_t *peer_addr, uint8_t detect_mult,
                uint32_t desired_min_tx, uint32_t required_min_rx)
{
    vat_main_t *vam = &vat_main;
    vl_api_bfd_udp_add_t* mp;

    int ret;

    VPP_LOCK();

    __plugin_msg_base = bfd_msg_id_base;

    M (BFD_UDP_ADD, mp);

    if (hwif_name)
    {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1)
        {
            mp->sw_if_index = htonl(idx);
        }
        else
        {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    }
    else if (multihop)
    {
        /* use special sw_if_index value of ~0 to indicate multihop */
        mp->sw_if_index = (uint32_t)~0;
    }
    else
    {
        VPP_UNLOCK();
        return -EINVAL;
    }

    vl_api_address_t vpp_local_addr, vpp_peer_addr;
    memset(&vpp_local_addr, 0, sizeof(vl_api_address_t));
    memset(&vpp_peer_addr, 0, sizeof(vl_api_address_t));

    if(!((true == vpp_to_vl_api_ip_addr(&vpp_local_addr, local_addr)) && \
         (true == vpp_to_vl_api_ip_addr(&vpp_peer_addr, peer_addr))))
    {
        SAIVPP_ERROR("Invalid IP address passed for vpp for bfd_add");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->desired_min_tx = htonl(desired_min_tx);
    mp->required_min_rx = htonl(required_min_rx);
    mp->detect_mult = detect_mult;
    mp->local_addr = vpp_local_addr;
    mp->peer_addr = vpp_peer_addr;
    mp->is_authenticated = false;

    S (mp);

    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) multihop %d", __func__, ret, multihop); }
    else { SAIVPP_INFO("%s multihop %d", __func__, multihop); }

    VPP_UNLOCK();

    return ret;
}

int bfd_udp_del(bool multihop, const char *hwif_name, vpp_ip_addr_t *local_addr,
                vpp_ip_addr_t *peer_addr)
{
    vat_main_t *vam = &vat_main;
    vl_api_bfd_udp_del_t* mp;

    int ret;

    VPP_LOCK();

    __plugin_msg_base = bfd_msg_id_base;

    M (BFD_UDP_DEL, mp);

    if (hwif_name)
    {
        u32 idx;

        idx = get_swif_idx(vam, hwif_name);
        if (idx != (u32) -1)
        {
            mp->sw_if_index = htonl(idx);
        }
        else
        {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    }
    else if (multihop)
    {
        /* use special sw_if_index value of ~0 to indicate multihop */
        mp->sw_if_index = (uint32_t)~0;
    }
    else
    {
        VPP_UNLOCK();
        return -EINVAL;
    }

    vl_api_address_t vpp_local_addr, vpp_peer_addr;
    memset(&vpp_local_addr, 0, sizeof(vl_api_address_t));
    memset(&vpp_peer_addr, 0, sizeof(vl_api_address_t));

    if(!((true == vpp_to_vl_api_ip_addr(&vpp_local_addr, local_addr)) && \
         (true == vpp_to_vl_api_ip_addr(&vpp_peer_addr, peer_addr))))
    {
        SAIVPP_NOTICE("Invalid IP address passed for vpp for bfd_del");
        VPP_UNLOCK();
        return -EINVAL;
    }

    mp->local_addr = vpp_local_addr;
    mp->peer_addr = vpp_peer_addr;

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) multihop %d", __func__, ret, multihop); }
    else { SAIVPP_INFO("%s multihop %d", __func__, multihop); }

    VPP_UNLOCK();

    return ret;
}

static int vpp_bfd_events_enable_disable (bool enable)
{
    vat_main_t *vam = &vat_event_main;
    vl_api_want_bfd_events_t *mp;
    int ret;

    EVENT_LOCK();
    tl_cur_vam = &vat_event_main;

    __plugin_msg_base = bfd_msg_id_base;

    M_EV (WANT_BFD_EVENTS, mp);
    mp->enable_disable = enable;
    mp->pid = htonl((uint32_t)getpid());

    S_EV (mp);
    WR_EV (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) enable %d", __func__, ret, enable); }
    else { SAIVPP_INFO("%s enable %d", __func__, enable); }

    tl_cur_vam = NULL;
    EVENT_UNLOCK();

    return ret;
}

static int vpp_bfd_udp_enable_multihop ()
{
    vat_main_t *vam = &vat_main;
    vl_api_bfd_udp_enable_multihop_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = bfd_msg_id_base;

    M (BFD_UDP_ENABLE_MULTIHOP, mp);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d)", __func__, ret); }
    else { SAIVPP_INFO("%s", __func__); }

    VPP_UNLOCK();

    return ret;
}

int bfd_udp_set_tos (uint8_t tos)
{
    vat_main_t *vam = &vat_main;
    vl_api_bfd_udp_set_tos_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = bfd_msg_id_base;

    M (BFD_UDP_SET_TOS, mp);

    mp->tos = tos;

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) tos 0x%02x", __func__, ret, tos); }
    else { SAIVPP_INFO("%s tos 0x%02x", __func__, tos); }

    VPP_UNLOCK();

    return ret;
}

int
vpp_bfd_session_dump (vpp_bfd_session_cb_fn cb, void *cb_ctx)
{
    vat_main_t *vam = &vat_main;
    vl_api_bfd_udp_session_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    bfd_session_dump_ctx_t ctx = { .sessions = NULL };
    vpp_bfd_state_notif_t *s;
    int ret;

    VPP_LOCK();

    uint32_t context = store_ptr(&ctx);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }

    __plugin_msg_base = bfd_msg_id_base;

    M (BFD_UDP_SESSION_DUMP, mp);
    mp->context = context;
    S (mp);

    /* Use a control ping for synchronization */
    __plugin_msg_base = memclnt_msg_id_base;

    PING (NULL, mp_ping);
    mp_ping->context = context;
    S (mp_ping);

    WR (ret);

    /* As in vpp_l2fib_dump(): only this dump's own ping reply shows it is complete */
    if (ret == 0 && last_ping_reply_context != context) {
        SAIVPP_ERROR("ended by an earlier request's reply, dump incomplete");
        ret = -EAGAIN;
    }

    release_index(context);

    VPP_UNLOCK();

    if (ret) {
        SAIVPP_ERROR("%s failed(%d)", __func__, ret);
    } else {
        SAIVPP_INFO("%s: %u sessions", __func__, (uint32_t)vec_len(ctx.sessions));
        vec_foreach (s, ctx.sessions)
            cb(s, cb_ctx);
    }

    vec_free(ctx.sessions);

    return ret;
}

static int vpp_lcp_ethertype_enable(u16 ethertype)
{
    vat_main_t *vam = &vat_main;
    vl_api_lcp_ethertype_enable_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = lcp_msg_id_base;

    M (LCP_ETHERTYPE_ENABLE, mp);
    mp->ethertype = ethertype;

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) ethertype 0x%04x", __func__, ret, ethertype); }
    else { SAIVPP_INFO("%s ethertype 0x%04x", __func__, ethertype); }

    VPP_UNLOCK();

    return ret;
}

/* ========================================================================
 * VPP Classify API wrappers for L2 input and output
 * ======================================================================== */

int vpp_classify_table_create(uint32_t nbuckets, uint32_t memory_size,
                              uint32_t skip_n_vectors, uint32_t match_n_vectors,
                              uint32_t next_table_index, uint32_t miss_next_index,
                              const uint8_t *mask, uint32_t mask_len,
                              uint32_t *new_table_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_classify_add_del_table_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = classify_msg_id_base;

    M22 (CLASSIFY_ADD_DEL_TABLE, mp, mask_len);
    mp->is_add = true;
    mp->del_chain = false;
    mp->table_index = htonl(~0u); /* create new */
    mp->nbuckets = htonl(nbuckets);
    mp->memory_size = htonl(memory_size);
    mp->skip_n_vectors = htonl(skip_n_vectors);
    mp->match_n_vectors = htonl(match_n_vectors);
    mp->next_table_index = htonl(next_table_index);
    mp->miss_next_index = htonl(miss_next_index);
    mp->current_data_flag = 0;
    mp->current_data_offset = 0;
    mp->mask_len = htonl(mask_len);
    clib_memcpy(mp->mask, mask, mask_len);
    mp->context = store_ptr(new_table_index);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d)", __func__, ret); }
    else { SAIVPP_INFO("%s table_index=%u", __func__, *new_table_index); }

    VPP_UNLOCK();
    return ret;
}

int vpp_classify_table_delete(uint32_t table_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_classify_add_del_table_t *mp;
    int ret;
    uint32_t dummy_idx = ~0u;

    VPP_LOCK();

    __plugin_msg_base = classify_msg_id_base;

    M (CLASSIFY_ADD_DEL_TABLE, mp);
    mp->is_add = false;
    mp->del_chain = true;
    mp->table_index = htonl(table_index);
    mp->mask_len = 0;
    mp->context = store_ptr(&dummy_idx);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) table %u", __func__, ret, table_index); }
    else { SAIVPP_INFO("%s table %u", __func__, table_index); }

    VPP_UNLOCK();
    return ret;
}

int vpp_classify_session_add(uint32_t table_index, uint32_t hit_next_index,
                             const uint8_t *match, uint32_t match_len,
                             uint32_t opaque_index, int32_t advance,
                             uint8_t action)
{
    vat_main_t *vam = &vat_main;
    vl_api_classify_add_del_session_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = classify_msg_id_base;

    M22 (CLASSIFY_ADD_DEL_SESSION, mp, match_len);
    mp->is_add = true;
    mp->table_index = htonl(table_index);
    mp->hit_next_index = htonl(hit_next_index);
    mp->opaque_index = htonl(opaque_index);
    mp->advance = (i32)htonl((u32)advance);
    mp->action = action;
    mp->metadata = 0;
    mp->match_len = htonl(match_len);
    clib_memcpy(mp->match, match, match_len);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) table %u", __func__, ret, table_index); }
    else { SAIVPP_INFO("%s table %u hit_next %u", __func__, table_index, hit_next_index); }

    VPP_UNLOCK();
    return ret;
}

int vpp_classify_session_del(uint32_t table_index,
                             const uint8_t *match, uint32_t match_len)
{
    vat_main_t *vam = &vat_main;
    vl_api_classify_add_del_session_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = classify_msg_id_base;

    M22 (CLASSIFY_ADD_DEL_SESSION, mp, match_len);
    mp->is_add = false;
    mp->table_index = htonl(table_index);
    mp->hit_next_index = 0;
    mp->match_len = htonl(match_len);
    clib_memcpy(mp->match, match, match_len);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) table %u", __func__, ret, table_index); }
    else { SAIVPP_INFO("%s table %u", __func__, table_index); }

    VPP_UNLOCK();
    return ret;
}

static int vpp_classify_set_interface_l2_tables_internal(uint32_t sw_if_index,
                                                  const char *hwif_name,
                                                  uint32_t ip4_table_index,
                                                  uint32_t ip6_table_index,
                                                  uint32_t other_table_index,
                                                  bool is_input)
{
    vat_main_t *vam = &vat_main;
    vl_api_classify_set_interface_l2_tables_t *mp;
    char interface_name[64] = "<unknown>";
    int ret;

    if (sw_if_index == (u32) -1) {
        SAIVPP_ERROR("%s: hwif %s invalid sw_if_index %u", __func__,
                     hwif_name ? hwif_name : "<unknown>", sw_if_index);
        return -1;
    }

    VPP_LOCK();

    if (hwif_name) {
        snprintf(interface_name, sizeof(interface_name), "%s", hwif_name);
    } else {
        // Copy the cached name while locked; API replies can refresh the table.
        INTF_TABLE_LOCK();
        uword *name = hash_get(interface_name_by_sw_index, sw_if_index);
        if (name) {
            snprintf(interface_name, sizeof(interface_name), "%s", (const char *)name[0]);
        }
        INTF_TABLE_UNLOCK();
    }

    __plugin_msg_base = classify_msg_id_base;

    M (CLASSIFY_SET_INTERFACE_L2_TABLES, mp);
    mp->sw_if_index = htonl(sw_if_index);
    mp->ip4_table_index = htonl(ip4_table_index);
    mp->ip6_table_index = htonl(ip6_table_index);
    mp->other_table_index = htonl(other_table_index);
    mp->is_input = is_input ? 1 : 0;

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) hwif %s sw_if_index %u", __func__,
                            ret, interface_name, sw_if_index); }
    else { SAIVPP_INFO("%s hwif %s sw_if_index %u ip4=%u ip6=%u other=%u", __func__,
                       interface_name, sw_if_index, ip4_table_index,
                       ip6_table_index, other_table_index); }

    VPP_UNLOCK();
    return ret;
}

int vpp_classify_set_interface_l2_tables_by_index(uint32_t sw_if_index,
                                                  uint32_t ip4_table_index,
                                                  uint32_t ip6_table_index,
                                                  uint32_t other_table_index,
                                                  bool is_input)
{
    // A new VXLAN tunnel's index is usable before its name is cached.
    return vpp_classify_set_interface_l2_tables_internal(sw_if_index, NULL,
                                                        ip4_table_index,
                                                        ip6_table_index,
                                                        other_table_index,
                                                        is_input);
}

int vpp_classify_set_interface_l2_tables(const char *hwif_name,
                                         uint32_t ip4_table_index,
                                         uint32_t ip6_table_index,
                                         uint32_t other_table_index,
                                         bool is_input)
{
    vat_main_t *vam = &vat_main;
    u32 sw_if_index = hwif_name ? get_swif_idx(vam, hwif_name) : (u32)~0;

    if (sw_if_index == (u32) -1) {
        SAIVPP_ERROR("%s: hwif %s not found", __func__, hwif_name ? hwif_name : "<null>");
        return -1;
    }

    return vpp_classify_set_interface_l2_tables_internal(sw_if_index, hwif_name,
                                                        ip4_table_index,
                                                        ip6_table_index,
                                                        other_table_index,
                                                        is_input);
}

int vpp_add_node_next(const char *node_name, const char *next_name,
                            uint32_t *next_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_add_node_next_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = vlib_msg_id_base;

    M (ADD_NODE_NEXT, mp);
    strncpy((char *)mp->node_name, node_name, sizeof(mp->node_name) - 1);
    strncpy((char *)mp->next_name, next_name, sizeof(mp->next_name) - 1);
    mp->context = store_ptr(next_index);

    S (mp);
    WR (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) node %s next %s", __func__, ret, node_name, next_name); }
    else { SAIVPP_INFO("%s node %s next %s -> %u", __func__, node_name, next_name, *next_index); }

    VPP_UNLOCK();
    return ret;
}

int create_bond_interface(uint32_t bond_id, uint32_t mode, uint32_t lb, uint32_t  *swif_idx)
{
    vat_main_t *vam = &vat_main;
    vl_api_bond_create_t * mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = bond_msg_id_base;

    M (BOND_CREATE, mp);

    mp->id = htonl(bond_id);
    mp->mode = htonl(mode);
    mp->lb = htonl(lb);
    mp->numa_only = false;
    mp->use_custom_mac = false;
    uint32_t context = store_ptr(swif_idx);
    if (context == 0) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S (mp);

    WR (ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    if (ret) { SAIVPP_ERROR("%s failed(%d) bond_id %u mode %u", __func__, ret, bond_id, mode); }
    else { SAIVPP_INFO("%s bond_id %u mode %u", __func__, bond_id, mode); }

    VPP_UNLOCK();

    return ret;
}

int delete_bond_interface(const char *hwif_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_bond_delete_t * mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = bond_msg_id_base;


    M (BOND_DELETE, mp);

    if (hwif_name) {
	u32 idx;

	idx = get_swif_idx(vam, hwif_name);
	if (idx != (u32) -1) {
	    mp->sw_if_index = htonl(idx);
	} else {
	    SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
	    VPP_UNLOCK();
	    return -EINVAL;
	}
    } else {
	VPP_UNLOCK();
	return -EINVAL;
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s", __func__, ret, hwif_name); }
    else { SAIVPP_INFO("%s %s", __func__, hwif_name); }

    VPP_UNLOCK();

    return ret;
}
int create_bond_member(uint32_t bond_sw_if_index, const char *hwif_name, bool is_passive, bool is_long_timeout)
{
    vat_main_t *vam = &vat_main;
    vl_api_bond_add_member_t * mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = bond_msg_id_base;


    M (BOND_ADD_MEMBER, mp);

    if (hwif_name) {
	u32 idx;

	idx = get_swif_idx(vam, hwif_name);
	if (idx != (u32) -1) {
	    mp->sw_if_index = htonl(idx);
	} else {
	    SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
	    VPP_UNLOCK();
	    return -EINVAL;
	}
    } else {
	VPP_UNLOCK();
	return -EINVAL;
    }
    mp->bond_sw_if_index = htonl(bond_sw_if_index);
    mp->is_passive = is_passive;
    mp->is_long_timeout = is_long_timeout;

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, false, __func__);

    if (ret) { SAIVPP_ERROR("%s failed(%d) %s bond_sw_if_index %u", __func__, ret, hwif_name, bond_sw_if_index); }
    else { SAIVPP_INFO("%s %s bond_sw_if_index %u", __func__, hwif_name, bond_sw_if_index); }

    VPP_UNLOCK();

    return ret;
}

const char * vpp_get_swif_name (const u32 swif_idx)
{
    vat_main_t *vam = &vat_main;
    return get_swif_name(vam, swif_idx);
}

int get_sw_if_idx(const char *ifname)
{
    vat_main_t *vam = &vat_main;

    VPP_LOCK();
    u32 idx = get_swif_idx(vam, ifname);
    VPP_UNLOCK();

    return (int)idx;
}


int delete_bond_member(const char * hwif_name)
{
    vat_main_t *vam = &vat_main;
    vl_api_bond_detach_member_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = bond_msg_id_base;

    M (BOND_DETACH_MEMBER, mp);

    if (hwif_name) {
	u32 idx;

	idx = get_swif_idx(vam, hwif_name);
	if (idx != (u32) -1) {
	    mp->sw_if_index = htonl(idx);
	} else {
	    SAIVPP_ERROR("Unable to get sw_index for %s\n", hwif_name);
	    VPP_UNLOCK();
	    return -EINVAL;
	}
    } else {
	VPP_UNLOCK();
	return -EINVAL;
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) {
	SAIVPP_ERROR("%s failed(%d) %s", __func__, ret, hwif_name);
    } else {
	SAIVPP_INFO("%s %s", __func__, hwif_name);
    }

    VPP_UNLOCK();

    return ret;
}

static u8 translate_sr_behavior(u32 behavior)
{
    switch(behavior) {
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_E:
            return SR_BEHAVIOR_API_END;
            break;
        // case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_X:
        //     return SR_BEHAVIOR_API_X;
        //     break;
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_T:
            return SR_BEHAVIOR_API_T;
            break;
        // case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DX6:
        //     return SR_BEHAVIOR_API_DX6;
        //     break;
        // case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DX4:
        //     return SR_BEHAVIOR_API_DX4;
        //     break;
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UDT6:
            return SR_BEHAVIOR_API_DT6;
            break;
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UDT4:
            return SR_BEHAVIOR_API_DT4;
            break;
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DT6:
            return SR_BEHAVIOR_API_DT6;
            break;
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DT4:
            return SR_BEHAVIOR_API_DT4;
            break;
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UN:
            return SR_BEHAVIOR_API_END_UN;
            break;
        case SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UA:
            return SR_BEHAVIOR_API_UA;
            break;
        default:
            return SR_BEHAVIOR_API_LAST;
            break;
    }
}

int vpp_my_sid_entry_add_del (vpp_my_sid_entry_t *my_sid, bool is_del)
{
    int                           ret;
    vat_main_t                   *vam = &vat_main;
    vl_api_sr_localsid_add_del_v2_t *mp;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sr_msg_id_base;

    M (SR_LOCALSID_ADD_DEL_V2, mp);

    if (!vpp_to_vl_api_ip6_address(&mp->localsid, &my_sid->localsid)) {
        SAIVPP_ERROR("Unknown protocol in local sid");
        VPP_UNLOCK();
        return -EINVAL;
    }

    u8 behavior = translate_sr_behavior(my_sid->behavior);
    if (behavior == SR_BEHAVIOR_API_LAST && !is_del) {
        SAIVPP_ERROR("Unsupported behavior %u in local sid", behavior);
        VPP_UNLOCK();
        return -EINVAL;
    }

    if (behavior == SR_BEHAVIOR_API_UA && !is_del) {
        if (!vpp_to_vl_api_ip_addr(&mp->nh_addr, &my_sid->nh_addr)) {
            SAIVPP_ERROR("Unknown protocol in nh address");
            VPP_UNLOCK();
            return -EINVAL;
        }

        u32 idx = get_swif_idx(vam, my_sid->hwif_name);
        if (idx != (u32) -1) {
            mp->sw_if_index = htonl(idx);
        } else {
            SAIVPP_ERROR("Unable to get sw_index for %s\n", my_sid->hwif_name);
            VPP_UNLOCK();
            return -EINVAL;
        }
    }

    mp->is_del =  is_del;
    mp->end_psp = my_sid->end_psp;
    mp->behavior = behavior;
    mp->vlan_index = htonl(my_sid->vlan_index);
    mp->fib_table = htonl(my_sid->fib_table);
    mp->locator_block_len = my_sid->locator_block_len;
    mp->locator_node_len = my_sid->locator_node_len;
    mp->function_len = my_sid->function_len;

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, is_del, __func__);

    if (ret) {
	SAIVPP_ERROR("%s failed(%d) is_del=%d behavior=%u", __func__, ret, is_del, my_sid->behavior);
    } else {
	SAIVPP_INFO("%s is_del=%d behavior=%u", __func__, is_del, my_sid->behavior);
    }

    VPP_UNLOCK();

    return ret;
}

int vpp_sidlist_add(vpp_sidlist_t *sidlist)
{
    int                           ret;
    vat_main_t                   *vam = &vat_main;
    vl_api_sr_policy_add_v2_t    *mp;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sr_msg_id_base;

    M (SR_POLICY_ADD_V2, mp);

    mp->weight = htonl(sidlist->weight);
    mp->is_encap = sidlist->is_encap;
    mp->type = sidlist->type;
    mp->fib_table = htonl(sidlist->fib_table);
    mp->sids.num_sids = sidlist->sids.num_sids;

    if (!vpp_to_vl_api_ip6_address(&mp->bsid_addr, &sidlist->bsid)) {
        SAIVPP_ERROR("Unknown protocol in bsid");
        VPP_UNLOCK();
        return -EINVAL;
    }

    if (!vpp_to_vl_api_ip6_address(&mp->encap_src, &sidlist->encap_src)) {
        SAIVPP_ERROR("Unknown protocol in encap src");
        VPP_UNLOCK();
        return -EINVAL;
    }

    for(uint8_t i = 0; i<mp->sids.num_sids; i++) {
        if (!vpp_to_vl_api_ip6_address(&mp->sids.sids[i], &sidlist->sids.sids[i])) {
            SAIVPP_ERROR("Unknown protocol in sid");
            VPP_UNLOCK();
            return -EINVAL;
        }
    }

    S (mp);

    WR (ret);

    if (ret) {
	SAIVPP_ERROR("%s failed(%d) num_sids=%u", __func__, ret, sidlist->sids.num_sids);
    } else {
	SAIVPP_INFO("%s num_sids=%u", __func__, sidlist->sids.num_sids);
    }

    VPP_UNLOCK();

    return ret;
}

int vpp_sidlist_del(vpp_ip_addr_t *bsid)
{
    int                     ret;
    vat_main_t             *vam = &vat_main;
    vl_api_sr_policy_del_t *mp;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sr_msg_id_base;

    M (SR_POLICY_DEL, mp);

    mp->sr_policy_index = htonl((uint32_t)~0);
    if (!vpp_to_vl_api_ip6_address(&mp->bsid_addr, bsid)) {
        SAIVPP_ERROR("Unknown protocol in bsid");
        VPP_UNLOCK();
        return -EINVAL;
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, true, __func__);

    if (ret) {
	SAIVPP_ERROR("%s failed(%d)", __func__, ret);
    } else {
	SAIVPP_INFO("%s", __func__);
    }

    VPP_UNLOCK();

    return ret;
}

int  vpp_sr_steer_add_del(vpp_sr_steer_t *sr_steer, bool is_del)
{
    int                     ret;
    vat_main_t             *vam = &vat_main;
    vl_api_sr_steering_add_del_t *mp;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sr_msg_id_base;

    M (SR_STEERING_ADD_DEL, mp);

    mp->is_del = is_del;
    mp->sr_policy_index = htonl((uint32_t)~0);
    mp->table_id = htonl(sr_steer->fib_table);
    mp->sw_if_index =  htonl((uint32_t)~0);   //L2 currently unsupported
    mp->prefix.len = sr_steer->prefix.prefix_len;
    mp->traffic_type = SR_STEER_API_IPV4;
    if (sr_steer->prefix.address.sa_family == AF_INET6) {
        mp->traffic_type = SR_STEER_API_IPV6;
    }

    if (!vpp_to_vl_api_ip6_address(&mp->bsid_addr, &sr_steer->bsid)) {
        SAIVPP_ERROR("Unknown protocol in bsid");
        VPP_UNLOCK();
        return -EINVAL;
    }

    if (!vpp_to_vl_api_ip_addr(&mp->prefix.address, &sr_steer->prefix.address)) {
        SAIVPP_ERROR("Unknown protocol in nh address");
        VPP_UNLOCK();
        return -EINVAL;
    }

    S (mp);

    WR (ret);

    ret = vpp_normalize_ret(ret, is_del, __func__);

    if (ret) {
	SAIVPP_ERROR("%s failed(%d) is_del=%d fib_table=%u", __func__, ret, is_del, sr_steer->fib_table);
    } else {
	SAIVPP_INFO("%s is_del=%d fib_table=%u", __func__, is_del, sr_steer->fib_table);
    }

    VPP_UNLOCK();

    return ret;
}

int vpp_sr_set_encap_source(vpp_ip_addr_t *encap_src)
{
    int                     ret;
    vat_main_t             *vam = &vat_main;
    vl_api_sr_set_encap_source_t *mp;

    init_vpp_client();

    VPP_LOCK();

    __plugin_msg_base = sr_msg_id_base;

    M (SR_SET_ENCAP_SOURCE, mp);

    if (!vpp_to_vl_api_ip6_address(&mp->encaps_source, encap_src)) {
        SAIVPP_ERROR("Unknown protocol in encap_src");
        VPP_UNLOCK();
        return -EINVAL;
    }

    S (mp);

    WR (ret);

    if (ret) {
	SAIVPP_ERROR("%s failed(%d)", __func__, ret);
    } else {
	SAIVPP_INFO("%s", __func__);
    }

    VPP_UNLOCK();

    return ret;
}

int vpp_span_enable_disable(uint32_t sw_if_index_from, uint32_t sw_if_index_to, uint32_t state, bool is_l2)
{
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_span_enable_disable_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = span_msg_id_base;

    M (SW_INTERFACE_SPAN_ENABLE_DISABLE, mp);

    mp->sw_if_index_from = htonl(sw_if_index_from);
    mp->sw_if_index_to = htonl(sw_if_index_to);
    mp->state = htonl(state);
    mp->is_l2 = is_l2;

    S (mp);
    WR (ret);

    SAIVPP_INFO("span enable/disable: from=%d to=%d state=%d is_l2=%d ret=%d", sw_if_index_from, sw_if_index_to, state, is_l2, ret);

    VPP_UNLOCK();

    return ret;

}

int vpp_gre_tunnel_add_del(vpp_gre_tunnel_t *tunnel, bool is_add, u32 *sw_if_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_gre_tunnel_add_del_v2_t *mp;
    int ret;
    vpp_ip_addr_t *addr;
    vl_api_address_t *api_addr;

    VPP_LOCK();

    __plugin_msg_base = gre_msg_id_base;

    M (GRE_TUNNEL_ADD_DEL_V2, mp);

    mp->is_add = is_add;
    mp->tunnel.type = tunnel->type;
    mp->tunnel.instance = htonl(tunnel->instance);
    mp->tunnel.outer_table_id = htonl(tunnel->outer_table_id);

    api_addr = &mp->tunnel.src;
    addr = &tunnel->src;
    if (addr->sa_family == AF_INET) {
        struct sockaddr_in *ip4 = &addr->addr.ip4;
        api_addr->af = ADDRESS_IP4;
        memcpy(api_addr->un.ip4, &ip4->sin_addr.s_addr, sizeof(api_addr->un.ip4));
    } else if (addr->sa_family == AF_INET6) {
        struct sockaddr_in6 *ip6 =  &addr->addr.ip6;
        api_addr->af = ADDRESS_IP6;
        memcpy(api_addr->un.ip6, &ip6->sin6_addr.s6_addr, sizeof(api_addr->un.ip6));
    } else {
            VPP_UNLOCK();
            return -EINVAL;
    }

    api_addr = &mp->tunnel.dst;
    addr = &tunnel->dst;
    if (addr->sa_family == AF_INET) {
        struct sockaddr_in *ip4 = &addr->addr.ip4;
        api_addr->af = ADDRESS_IP4;
        memcpy(api_addr->un.ip4, &ip4->sin_addr.s_addr, sizeof(api_addr->un.ip4));
    } else if (addr->sa_family == AF_INET6) {
        struct sockaddr_in6 *ip6 =  &addr->addr.ip6;
        api_addr->af = ADDRESS_IP6;
        memcpy(api_addr->un.ip6, &ip6->sin6_addr.s6_addr, sizeof(api_addr->un.ip6));
    } else {
            VPP_UNLOCK();
            return -EINVAL;
    }

    S (mp);
    WR (ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    *sw_if_index = vam->sw_if_index;
    SAIVPP_INFO("gre_add_del: is_add=%d type=%u instance=%u if_index=%d ret=%d", is_add, tunnel->type, tunnel->instance, vam->sw_if_index, ret);

    VPP_UNLOCK();
    return ret;
}

int vpp_ipip_tunnel_add(vpp_ipip_tunnel_t *tunnel, uint32_t *sw_if_index)
{
    int ret;
    vat_main_t *vam = &vat_main;
    vl_api_ipip_add_tunnel_t *mp;

    VPP_LOCK();

    __plugin_msg_base = ipip_msg_id_base;

    M (IPIP_ADD_TUNNEL, mp);

    mp->tunnel.instance = htonl(tunnel->instance);
    mp->tunnel.mode = tunnel->mode;
    mp->tunnel.table_id = htonl(tunnel->table_id);
    mp->tunnel.flags = tunnel->flags;
    mp->tunnel.dscp = tunnel->dscp;

    if (!vpp_to_vl_api_ip_addr(&mp->tunnel.src, &tunnel->src_address)) {
        SAIVPP_ERROR("Unknown protocol in ipip tunnel src address");
        VPP_UNLOCK();
        return -EINVAL;
    }

    if (!vpp_to_vl_api_ip_addr(&mp->tunnel.dst, &tunnel->dst_address)) {
        SAIVPP_ERROR("Unknown protocol in ipip tunnel dst address");
        VPP_UNLOCK();
        return -EINVAL;
    }

    S (mp);

    WR (ret);

    // vam->sw_if_index is set in the reply handler for this message
    *sw_if_index = vam->sw_if_index;

    SAIVPP_DEBUG("ipip_add done: if_idx,%d",vam->sw_if_index);
    VPP_UNLOCK();
    return ret;
}

int vpp_ipip_tunnel_del(uint32_t sw_if_index)
{
    int ret;
    vat_main_t *vam = &vat_main;
    vl_api_ipip_del_tunnel_t *mp;

    VPP_LOCK();

    __plugin_msg_base = ipip_msg_id_base;

    M (IPIP_DEL_TUNNEL, mp);

    mp->sw_if_index = htonl(sw_if_index);
    S (mp);

    WR (ret);

    SAIVPP_DEBUG("ipip_del done: if_idx,%d",vam->sw_if_index);
    VPP_UNLOCK();
    return ret;
}

int sw_interface_set_unnumbered(uint32_t unnumbered_sw_if_index,
                                uint32_t ip_sw_if_index, bool is_add)
{
    int ret;
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_set_unnumbered_t *mp;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_SET_UNNUMBERED, mp);

    mp->sw_if_index = htonl(ip_sw_if_index);
    mp->unnumbered_sw_if_index = htonl(unnumbered_sw_if_index);
    mp->is_add = is_add;

    S (mp);

    WR (ret);

    VPP_UNLOCK();
    return ret;
}

static int __sw_interface_get_table(uint32_t sw_if_index, bool is_ipv6, uint32_t *out_table_id)
{
    int ret;
    vat_main_t *vam = &vat_main;
    vl_api_sw_interface_get_table_t *mp;

    VPP_LOCK();

    __plugin_msg_base = interface_msg_id_base;

    M (SW_INTERFACE_GET_TABLE, mp);
    mp->sw_if_index = htonl(sw_if_index);
    mp->is_ipv6 = is_ipv6;

    uint32_t context = store_ptr(out_table_id);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S (mp);

    WR (ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    VPP_UNLOCK();
    return ret;
}

int get_interface_vrf(const char *hwif_name, bool is_ipv6, uint32_t *vrf_id)
{
    if (!hwif_name || !vrf_id) {
        SAIVPP_ERROR("%s requires an interface name and output table", __func__);
        return -EINVAL;
    }

    u32 idx = get_swif_idx(&vat_main, hwif_name);
    if (idx == ~0U) {
        SAIVPP_ERROR("%s: interface %s not found", __func__, hwif_name);
        return -ENOENT;
    }

    return __sw_interface_get_table(idx, is_ipv6, vrf_id);
}

int vpp_sw_interface_find_by_ip(vpp_ip_addr_t *search_ip, uint32_t vrf_id,
                                uint32_t *out_sw_if_index)
{
    int ret;
    vat_main_t *vam = &vat_main;

    if (!search_ip || !out_sw_if_index)
        return -EINVAL;

    bool is_ipv6 = (search_ip->sa_family == AF_INET6);

    // Iterates all known sw intfs to collect addresses.
    u32 *sw_if_idxs = NULL;
    hash_pair_t *p;
    INTF_TABLE_LOCK();
    hash_foreach_pair(p, interface_name_by_sw_index, ({
        vec_add1(sw_if_idxs, (u32) p->key);
    }));
    INTF_TABLE_UNLOCK();

    for (unsigned int i = 0; i < vec_len(sw_if_idxs); i++) {
        /* Pre-filter: skip interfaces not in the target VRF */
        if (vrf_id != (uint32_t)~0) {
            uint32_t if_vrf_id = (uint32_t)~0;
            if (__sw_interface_get_table(sw_if_idxs[i], is_ipv6, &if_vrf_id) != 0 || if_vrf_id != vrf_id)
                continue;
        }

        ip_addr_dump_ctx_t ctx;
        ctx.target_sw_if_index = (uint32_t)~0;
        ctx.search_ip = *search_ip;

        vl_api_ip_address_dump_t *mp;
        vl_api_control_ping_t *mp_ping;

        VPP_LOCK();

        __plugin_msg_base = ip_msg_id_base;

        M (IP_ADDRESS_DUMP, mp);
        mp->sw_if_index = htonl(sw_if_idxs[i]);
        mp->is_ipv6 = is_ipv6;

        uint32_t context = store_ptr(&ctx);
        if (context == VPP_INVALID_CTX_INDEX) {
            VPP_UNLOCK();
            vec_free(sw_if_idxs);
            return -ENOMEM;
        }
        mp->context = context;

        S (mp);

        __plugin_msg_base = memclnt_msg_id_base;
        PING (NULL, mp_ping);
        S (mp_ping);

        WR (ret);

        if (get_index_ptr(context) != (uintptr_t) NULL) {
            release_index(context);
        }

        VPP_UNLOCK();

        if (ret == 0 && ctx.target_sw_if_index != (uint32_t)~0) {
            *out_sw_if_index = ctx.target_sw_if_index;
            vec_free(sw_if_idxs);
            return 0;
        }
    }

    vec_free(sw_if_idxs);
    return -ENOENT;
}

/* =========================================================================
 * WANT_L2_MACS_EVENTS2 implementation functions
 * These must appear after l2_msg_id_base and __plugin_msg_base declarations.
 * ========================================================================= */

/*
 * Issue WANT_L2_MACS_EVENTS2 on the dedicated event connection, like interface
 * and BFD events: from init_vpp_client() and again from vpp_event_reconnect().
 * VPP pushes L2_MACS_EVENT to the client index that subscribed; only the event
 * socket is read continuously (vpp_sync_for_events), whereas on the command
 * socket the events sat unread until an unrelated request happened to poll it,
 * delaying FDB learn/age notifications indefinitely.
 */
static int
vpp_l2_macs_events_enable_disable (bool enable)
{
    vat_main_t *vam = &vat_event_main;
    vl_api_want_l2_macs_events2_t *mp;
    int ret;

    EVENT_LOCK();
    tl_cur_vam = &vat_event_main;

    __plugin_msg_base = l2_msg_id_base;

    M_EV (WANT_L2_MACS_EVENTS2, mp);
    mp->enable_disable = enable ? 1 : 0;
    // Set the maximum number of MAC entries in each event to 10
    // Each entry can contain up to 10 MACs, so 100 MACs per event
    mp->max_macs_in_event = 10;
    mp->pid = htonl((uint32_t)getpid());

    S_EV (mp);
    WR_EV (ret);

    if (ret) { SAIVPP_ERROR("%s failed(%d) enable %d", __func__, ret, enable); }
    else { SAIVPP_INFO("%s enable %d", __func__, enable); }

    tl_cur_vam = NULL;
    EVENT_UNLOCK();

    return ret;
}

void
vpp_set_mac_event_cb (vpp_mac_event_cb_fn cb, void *ctx)
{
    /*
     * NOTE: Single-switch assumption: VPP has one L2 MAC event stream per process.
     * g_mac_event_cb/ctx are process-globals — the last registration wins and
     * one switch's teardown nulls the callback for all.  Assert here so a
     * future multi-switch deployment fails loudly instead of silently losing
     * MAC events from all but the last registered switch.
     * Supporting multiple switches would require demultiplexing events by
     * sw_if_index at this layer.
     */
    if (cb) {
        assert(g_mac_event_cb == NULL && "only one switch may register MAC events at a time");
    }

    /*
     * The callback runs on the thread reading the event socket, always under
     * EVENT_LOCK, so swap it under that lock: once a clear returns, no handler
     * can still be calling into the old ctx.
     */
    EVENT_LOCK();

    g_mac_event_cb = cb;
    g_mac_event_ctx = cb ? ctx : NULL;

    EVENT_UNLOCK();
}

int
vpp_l2fib_set_scan_delay (uint16_t delay_10ms)
{
    vat_main_t *vam = &vat_main;
    vl_api_l2fib_set_scan_delay_t *mp;
    int ret;

    VPP_LOCK();
    __plugin_msg_base = l2_msg_id_base;

    M(L2FIB_SET_SCAN_DELAY, mp);
    mp->scan_delay = htons(delay_10ms);
    S(mp);
    WR(ret);

    VPP_UNLOCK();
    return ret;
}

int
vpp_l2fib_dump (uint32_t bd_id, vpp_l2fib_entry_cb_fn cb, void *cb_ctx)
{
    vat_main_t *vam = &vat_main;
    vl_api_l2_fib_table_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    l2fib_dump_ctx_t ctx = { .entries = NULL };
    vpp_l2fib_entry_t *e;
    int ret;

    VPP_LOCK();

    uint32_t context = store_ptr(&ctx);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }

    __plugin_msg_base = l2_msg_id_base;

    M (L2_FIB_TABLE_DUMP, mp);
    mp->bd_id = htonl(bd_id);
    mp->context = context;
    S (mp);

    /* Use a control ping for synchronization */
    __plugin_msg_base = memclnt_msg_id_base;

    PING (NULL, mp_ping);
    mp_ping->context = context;
    S (mp_ping);

    WR (ret);

    /*
     * A reply left over from an earlier request that timed out, such as the
     * ping of a previous dump, also ends WR(), possibly before this dump has
     * arrived. VPP answers in order, so only the reply to this dump's own ping
     * shows that every entry has been read.
     */
    if (ret == 0 && last_ping_reply_context != context) {
        SAIVPP_ERROR("bd %u: ended by an earlier request's reply, dump incomplete", bd_id);
        ret = -EAGAIN;
    }

    release_index(context);

    VPP_UNLOCK();

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) bd %u", __func__, ret, bd_id);
    } else {
        SAIVPP_INFO("%s bd %u: %u entries", __func__, bd_id, (uint32_t)vec_len(ctx.entries));
        vec_foreach (e, ctx.entries)
            cb(e, cb_ctx);
    }

    vec_free(ctx.entries);

    return ret;
}

uint32_t
vpp_get_swif_idx_by_name (const char *hwif_name)
{
    vat_main_t *vam = &vat_main;
    u32 idx = get_swif_idx(vam, hwif_name);
    return (idx == (u32)~0) ? (uint32_t)~0u : (uint32_t)idx;
}

/* =========================================================================
 * NAT44 endpoint-dependent (nat_plugin.so)
 * ========================================================================= */

bool vpp_nat44_ed_supported(void)
{
    return nat44_ed_msg_id_base != (u16) ~0;
}

int vpp_nat44_ed_enable_disable(bool enable, uint32_t sessions)
{
    vat_main_t *vam = &vat_main;
    vl_api_nat44_ed_plugin_enable_disable_t *mp;
    int ret;

    if (!vpp_nat44_ed_supported())
        return -ENOTSUP;

    VPP_LOCK();

    __plugin_msg_base = nat44_ed_msg_id_base;
    M(NAT44_ED_PLUGIN_ENABLE_DISABLE, mp);
    mp->enable = enable;
    mp->sessions = htonl(sessions);
    mp->inside_vrf = 0;
    mp->outside_vrf = 0;
    mp->flags = 0;

    S(mp);
    WR(ret);

    /* enabling an enabled plugin, or disabling a disabled one, is not an error */
    if (ret == VNET_API_ERROR_FEATURE_ALREADY_ENABLED || ret == VNET_API_ERROR_FEATURE_ALREADY_DISABLED)
        ret = 0;

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) enable %d sessions %u", __func__, ret, enable, sessions);
    } else {
        SAIVPP_INFO("%s enable %d sessions %u", __func__, enable, sessions);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_nat44_forwarding_enable_disable(bool enable)
{
    vat_main_t *vam = &vat_main;
    vl_api_nat44_forwarding_enable_disable_t *mp;
    int ret;

    if (!vpp_nat44_ed_supported())
        return -ENOTSUP;

    VPP_LOCK();

    __plugin_msg_base = nat44_ed_msg_id_base;
    M(NAT44_FORWARDING_ENABLE_DISABLE, mp);
    mp->enable = enable;

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) enable %d", __func__, ret, enable);
    } else {
        SAIVPP_INFO("%s enable %d", __func__, enable);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_nat44_ed_output_interface_add_del(const char *hwif_name, bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_nat44_ed_add_del_output_interface_t *mp;
    int ret;
    u32 idx;

    if (!vpp_nat44_ed_supported())
        return -ENOTSUP;

    if (!hwif_name)
        return -EINVAL;

    VPP_LOCK();

    idx = get_swif_idx(vam, hwif_name);
    if (idx == (u32) -1) {
        SAIVPP_ERROR("Unable to get the sw_index for %s\n", hwif_name);
        VPP_UNLOCK();
        return -EINVAL;
    }

    __plugin_msg_base = nat44_ed_msg_id_base;
    M(NAT44_ED_ADD_DEL_OUTPUT_INTERFACE, mp);
    /* autoendian: VPP converts from network order on receipt */
    mp->sw_if_index = htonl(idx);
    mp->is_add = is_add;

    S(mp);
    WR(ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) %s is_add %d", __func__, ret, hwif_name, is_add);
    } else {
        SAIVPP_INFO("%s %s is_add %d", __func__, hwif_name, is_add);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_nat44_static_mapping_add_del(const vpp_nat44_static_mapping_t *m, bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_nat44_add_del_static_mapping_v2_t *mp;
    int ret;

    if (!vpp_nat44_ed_supported())
        return -ENOTSUP;

    if (!m)
        return -EINVAL;

    VPP_LOCK();

    __plugin_msg_base = nat44_ed_msg_id_base;
    M(NAT44_ADD_DEL_STATIC_MAPPING_V2, mp);
    mp->is_add = is_add;
    mp->match_pool = 0;
    memcpy(mp->local_ip_address, &m->local, 4);
    memcpy(mp->external_ip_address, &m->external, 4);
    mp->external_sw_if_index = htonl(~0U);
    mp->vrf_id = htonl(m->vrf_id);
    if (m->addr_only) {
        mp->flags = NAT_IS_ADDR_ONLY;
    } else {
        mp->flags = NAT_IS_NONE;
        mp->protocol = m->protocol;
        /* VPP keeps ports in network order */
        mp->local_port = htons(m->local_port);
        mp->external_port = htons(m->external_port);
    }
    snprintf((char *) mp->tag, sizeof(mp->tag), "sai");

    S(mp);
    WR(ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    char l[INET_ADDRSTRLEN], e[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &m->local, l, sizeof(l));
    inet_ntop(AF_INET, &m->external, e, sizeof(e));

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) local %s:%u external %s:%u proto %u vrf %u addr_only %d is_add %d",
                     __func__, ret, l, m->local_port, e, m->external_port, m->protocol, m->vrf_id,
                     m->addr_only, is_add);
    } else {
        SAIVPP_INFO("%s local %s:%u external %s:%u proto %u vrf %u addr_only %d is_add %d",
                    __func__, l, m->local_port, e, m->external_port, m->protocol, m->vrf_id,
                    m->addr_only, is_add);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_nat44_user_sessions_dump(struct in_addr inside_addr, uint32_t vrf_id,
                                 vpp_nat44_session_cb_fn cb, void *ctx)
{
    vat_main_t *vam = &vat_main;
    vl_api_nat44_user_session_v3_dump_t *mp;
    vl_api_control_ping_t *mp_ping;
    nat44_session_dump_ctx_t dctx = { cb, ctx };
    int ret;

    if (!vpp_nat44_ed_supported())
        return -ENOTSUP;

    VPP_LOCK();

    __plugin_msg_base = nat44_ed_msg_id_base;
    M(NAT44_USER_SESSION_V3_DUMP, mp);
    memcpy(mp->ip_address, &inside_addr, 4);
    mp->vrf_id = htonl(vrf_id);

    uint32_t context = store_ptr(&dctx);
    if (context == VPP_INVALID_CTX_INDEX) {
        VPP_UNLOCK();
        return -ENOMEM;
    }
    mp->context = context;

    S(mp);

    __plugin_msg_base = memclnt_msg_id_base;
    PING(NULL, mp_ping);
    S(mp_ping);

    WR(ret);

    if (get_index_ptr(context) != (uintptr_t) NULL) {
        release_index(context);
    }

    VPP_UNLOCK();
    return ret;
}

/*
 * SAI SCI is an 8-octet host string; IEEE SecTAG/IV SCI is those octets
 * as a big-endian u64. Same transform as SwitchStateBaseMACsec (htobe64).
 */
static uint64_t
vpp_macsec_sci_from_sai(uint64_t sai_sci)
{
    return htobe64(sai_sci);
}

int vpp_macsec_port_add_del(uint32_t sw_if_index, uint8_t direction,
                            uint8_t encrypt, uint8_t send_sci,
                            uint8_t replay_protect, uint32_t replay_window,
                            bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_macsec_port_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_macsec_msg_id_base;
    M(SONIC_EXT_MACSEC_PORT_ADD_DEL, mp);

    mp->sw_if_index = htonl(sw_if_index);
    mp->direction = direction;
    mp->encrypt = encrypt;
    mp->send_sci = send_sci;
    mp->replay_protect = replay_protect;
    mp->replay_window = htonl(replay_window);
    mp->is_add = is_add;

    S(mp);
    WR(ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sw_if %u dir %u is_add %d",
                     __func__, ret, sw_if_index, direction, is_add);
    } else {
        SAIVPP_INFO("%s sw_if %u dir %u encrypt %u send_sci %u is_add %d",
                    __func__, sw_if_index, direction, encrypt, send_sci, is_add);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_macsec_sc_add_del(uint32_t sw_if_index, uint8_t direction, uint64_t sci,
                          uint8_t cipher_suite, uint8_t explicit_sci,
                          uint8_t conf_offset, bool is_add)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_macsec_sc_add_del_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_macsec_msg_id_base;
    M(SONIC_EXT_MACSEC_SC_ADD_DEL, mp);

    mp->sw_if_index = htonl(sw_if_index);
    mp->direction = direction;
    mp->sci = clib_host_to_net_u64(vpp_macsec_sci_from_sai(sci));
    mp->cipher_suite = cipher_suite;
    mp->explicit_sci = explicit_sci;
    mp->confidentiality_offset = conf_offset;
    mp->is_add = is_add;

    S(mp);
    WR(ret);

    ret = vpp_normalize_ret(ret, !is_add, __func__);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sw_if %u dir %u sci 0x%llx cipher %u is_add %d",
                     __func__, ret, sw_if_index, direction,
                     (unsigned long long)sci, cipher_suite, is_add);
    } else {
        SAIVPP_INFO("%s sw_if %u dir %u sci 0x%llx cipher %u is_add %d",
                    __func__, sw_if_index, direction,
                    (unsigned long long)sci, cipher_suite, is_add);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_macsec_sc_set_encoding_an(uint32_t sw_if_index, uint64_t sci, uint8_t an)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_macsec_sc_set_encoding_an_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_macsec_msg_id_base;
    M(SONIC_EXT_MACSEC_SC_SET_ENCODING_AN, mp);

    mp->sw_if_index = htonl(sw_if_index);
    mp->sci = clib_host_to_net_u64(vpp_macsec_sci_from_sai(sci));
    mp->an = an;

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sw_if %u sci 0x%llx an %u",
                     __func__, ret, sw_if_index, (unsigned long long)sci, an);
    } else {
        SAIVPP_INFO("%s sw_if %u sci 0x%llx an %u",
                    __func__, sw_if_index, (unsigned long long)sci, an);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_macsec_sa_add_del(uint32_t sw_if_index, uint8_t direction, uint64_t sci,
                          uint8_t an, const uint8_t sak[32], uint8_t sak_len,
                          const uint8_t salt[12], uint32_t ssci, uint8_t xpn_en,
                          uint64_t init_xpn, bool is_add, uint32_t *sa_index)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_macsec_sa_add_del_t *mp;
    uint32_t context = 0;
    int ret;

    VPP_LOCK();

    if (is_add && sa_index) {
        *sa_index = ~0u;
        context = store_ptr(sa_index);
        if (context == VPP_INVALID_CTX_INDEX) {
            VPP_UNLOCK();
            return -ENOMEM;
        }
    }

    __plugin_msg_base = sonic_ext_macsec_msg_id_base;
    M(SONIC_EXT_MACSEC_SA_ADD_DEL, mp);

    mp->sw_if_index = htonl(sw_if_index);
    mp->direction = direction;
    mp->sci = clib_host_to_net_u64(vpp_macsec_sci_from_sai(sci));
    mp->an = an;
    if (sak) {
        memcpy(mp->sak, sak, sizeof(mp->sak));
    }
    mp->sak_len = sak_len;
    if (salt) {
        memcpy(mp->salt, salt, sizeof(mp->salt));
    }
    mp->ssci = htonl(ssci);
    mp->xpn_en = xpn_en;
    mp->init_xpn = clib_host_to_net_u64(init_xpn);
    mp->is_add = is_add;
    if (context)
        mp->context = context;

    S(mp);
    WR(ret);

    if (context)
        ret = finish_tagged_request(context, ret);

    /* Delete of a missing SA is idempotent. VALUE_EXIST on add must fail:
     * SAI SAK is create-only, so an existing AN still holds the old key. */
    if (!is_add)
        ret = vpp_normalize_ret(ret, true, __func__);

    /* Do not log SAK or salt. */
    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sw_if %u dir %u sci 0x%llx an %u sak_len %u xpn_en %u is_add %d",
                     __func__, ret, sw_if_index, direction, (unsigned long long)sci,
                     an, sak_len, xpn_en, is_add);
    } else {
        SAIVPP_INFO("%s sw_if %u dir %u sci 0x%llx an %u sak_len %u xpn_en %u is_add %d",
                    __func__, sw_if_index, direction, (unsigned long long)sci,
                    an, sak_len, xpn_en, is_add);
    }

    VPP_UNLOCK();
    return ret;
}

int vpp_macsec_sa_set_xpn(uint32_t sw_if_index, uint8_t direction, uint64_t sci,
                          uint8_t an, uint64_t xpn)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_macsec_sa_set_xpn_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_macsec_msg_id_base;
    M(SONIC_EXT_MACSEC_SA_SET_XPN, mp);

    mp->sw_if_index = htonl(sw_if_index);
    mp->direction = direction;
    mp->sci = clib_host_to_net_u64(vpp_macsec_sci_from_sai(sci));
    mp->an = an;
    mp->xpn = clib_host_to_net_u64(xpn);

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sw_if %u dir %u an %u",
                     __func__, ret, sw_if_index, direction, an);
    } else {
        SAIVPP_INFO("%s sw_if %u dir %u an %u",
                    __func__, sw_if_index, direction, an);
    }

    VPP_UNLOCK();
    return ret;
}

static void handle_macsec_sa_stat(const char *stat_name, uint32_t index, uint64_t value, void *data)
{
    vpp_macsec_sa_stats_t *stats = (vpp_macsec_sa_stats_t *)data;

    (void)index;
    if (!stat_name || !stats) {
        return;
    }

    if (strcmp(stat_name, "current-xpn") == 0) {
        stats->current_xpn = value;
    } else if (strcmp(stat_name, "out-pkts-encrypted") == 0) {
        stats->out_pkts_encrypted += value;
    } else if (strcmp(stat_name, "out-pkts-protected") == 0) {
        stats->out_pkts_protected += value;
    } else if (strcmp(stat_name, "octets-encrypted") == 0) {
        stats->octets_encrypted += value;
    } else if (strcmp(stat_name, "octets-protected") == 0) {
        stats->octets_protected += value;
    } else if (strcmp(stat_name, "in-pkts-ok") == 0) {
        stats->in_pkts_ok += value;
    } else if (strcmp(stat_name, "in-pkts-invalid") == 0) {
        stats->in_pkts_invalid += value;
    } else if (strcmp(stat_name, "in-pkts-not-valid") == 0) {
        stats->in_pkts_not_valid += value;
    } else if (strcmp(stat_name, "in-pkts-late") == 0) {
        stats->in_pkts_late += value;
    } else if (strcmp(stat_name, "in-pkts-delayed") == 0) {
        stats->in_pkts_delayed += value;
    } else if (strcmp(stat_name, "in-pkts-unchecked") == 0) {
        stats->in_pkts_unchecked += value;
    } else if (strcmp(stat_name, "in-pkts-not-using-sa") == 0) {
        stats->in_pkts_not_using_sa += value;
    } else if (strcmp(stat_name, "in-pkts-unused-sa") == 0) {
        stats->in_pkts_unused_sa += value;
    } else if (strcmp(stat_name, "in-octets-decrypted") == 0) {
        stats->in_octets_decrypted += value;
    } else if (strcmp(stat_name, "in-octets-validated") == 0) {
        stats->in_octets_validated += value;
    }
}

int vpp_macsec_sa_get_stats(uint32_t sa_index, vpp_macsec_sa_stats_t *stats)
{
    char path[64];

    if (!stats) {
        return -1;
    }

    memset(stats, 0, sizeof(*stats));
    snprintf(path, sizeof(path), "/macsec/sa/%u/", sa_index);
    return vpp_stats_dump(path, handle_macsec_sa_stat, NULL, stats);
}

int vpp_macsec_sa_clear_stats(uint32_t sw_if_index, uint8_t direction,
                              uint64_t sci, uint8_t an)
{
    vat_main_t *vam = &vat_main;
    vl_api_sonic_ext_macsec_sa_clear_stats_t *mp;
    int ret;

    VPP_LOCK();

    __plugin_msg_base = sonic_ext_macsec_msg_id_base;
    M(SONIC_EXT_MACSEC_SA_CLEAR_STATS, mp);

    mp->sw_if_index = htonl(sw_if_index);
    mp->direction = direction;
    mp->sci = clib_host_to_net_u64(vpp_macsec_sci_from_sai(sci));
    mp->an = an;

    S(mp);
    WR(ret);

    if (ret) {
        SAIVPP_ERROR("%s failed(%d) sw_if %u dir %u an %u",
                     __func__, ret, sw_if_index, direction, an);
    }

    VPP_UNLOCK();
    return ret;
}
