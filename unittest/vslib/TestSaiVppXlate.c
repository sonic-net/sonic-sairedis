/* Exercise private reply handlers without opening a live VPP API socket. */
#undef NDEBUG
#include "../../vslib/vpp/vppxlate/SaiVppXlate.c"

static void *request_message;
static int reply_status;
static int check_cache_locks;
static unsigned int cache_updates;
static unsigned int unlocked_cache_updates;

/* the last l2-protection request put on the wire */
static unsigned int protection_requests;
static uint32_t sent_context;
static uint32_t sent_sw_if_index;
static uint8_t sent_active;
static uint16_t sent_n_members;
static vpp_l2_protection_member_t sent_members[2];
/* the context of an earlier request, whose late reply comes first */
static uint32_t late_context = VPP_INVALID_CTX_INDEX;

/* the last classifier table request put on the wire, and whether its reply is lost */
static unsigned int classify_requests;
static uint32_t classify_sent_context;
static int classify_reply_lost;
/* the IPv4 table of the last L2 classify tables request: ~0 unbinds */
static uint32_t l2_tables_sent_ip4;

/* the last sonic-ext feature query put on the wire, and whether its reply is lost */
static unsigned int feature_requests;
static uint32_t feature_sent_context;
static int feature_reply_lost;

/*
 * VXLAN tunnel requests put on the wire, whether the last was an add, its
 * tag, and whether its reply is lost
 */
static unsigned int vxlan_requests;
static uint8_t vxlan_sent_is_add;
static uint32_t vxlan_sent_context;
static uint32_t vxlan_sent_decap_next_index;
static int vxlan_reply_lost;

/*
 * L3-promiscuous set requests put on the wire, the last one's fields and
 * tag, and whether its reply is lost
 */
static unsigned int promisc_requests;
static uint32_t promisc_sent_sw_if_index;
static uint8_t promisc_sent_enable;
static uint32_t promisc_sent_context;
static int promisc_reply_lost;

/* the last MAC age or trim setting request put on the wire, and its tag */
static unsigned int setting_requests;
static uint32_t setting_sent_context;

/*
 * Bridge join and leave requests put on the wire, the last one's tag and
 * join flag, and whether its reply is lost
 */
static unsigned int bridge_requests;
static uint32_t bridge_sent_context;
static uint8_t bridge_sent_enable;
static int bridge_reply_lost;

/*
 * The late reply to an untagged request that timed out, read on the read
 * before the one with the pending request's reply (FOREIGN_REPLY_BEFORE), or
 * on the same read just after it (FOREIGN_REPLY_AFTER)
 */
enum { FOREIGN_REPLY_NONE, FOREIGN_REPLY_BEFORE, FOREIGN_REPLY_AFTER };
static int foreign_reply;
static int foreign_reply_read;

static void read_foreign_reply(void)
{
    vl_api_ipip_add_tunnel_reply_t foreign = {0};
    foreign.retval = htonl((uint32_t)VNET_API_ERROR_TUNNEL_EXIST);
    foreign.sw_if_index = htonl(66);
    vl_api_ipip_add_tunnel_reply_t_handler(&foreign);
}

void *__real__hash_set3(void *v, uword key, void *value, void *old_value);
void *__real__hash_unset(void *v, uword key, void *old_value);

static void *probe_cache_locks(void *arg)
{
    unsigned int *unlocked = arg;
    pthread_mutex_t *locks[] = { &vpp_mutex, &vpp_intf_table_mutex };

    for (size_t i = 0; i < sizeof(locks) / sizeof(locks[0]); ++i) {
        int rc = pthread_mutex_trylock(locks[i]);
        if (rc == 0) {
            ++*unlocked;
            assert(pthread_mutex_unlock(locks[i]) == 0);
        } else {
            assert(rc == EBUSY);
        }
    }
    return NULL;
}

static unsigned int count_unlocked_cache_locks(void)
{
    pthread_t thread;
    unsigned int unlocked = 0;

    /* A different thread must probe the recursive VPP mutex. */
    assert(pthread_create(&thread, NULL, probe_cache_locks, &unlocked) == 0);
    assert(pthread_join(thread, NULL) == 0);
    return unlocked;
}

static void check_cache_update(void)
{
    if (check_cache_locks) {
        ++cache_updates;
        if (count_unlocked_cache_locks())
            ++unlocked_cache_updates;
    }
}

void *__wrap__hash_set3(void *v, uword key, void *value, void *old_value)
{
    check_cache_update();
    return __real__hash_set3(v, key, value, old_value);
}

void *__wrap__hash_unset(void *v, uword key, void *old_value)
{
    check_cache_update();
    return __real__hash_unset(v, key, old_value);
}

void *__wrap_vl_socket_client_msg_alloc(int nbytes)
{
    assert(request_message == NULL);
    foreign_reply_read = 0;
    request_message = calloc(1, nbytes);
    assert(request_message != NULL);
    return request_message;
}

int __wrap_vl_socket_client_write(void)
{
    return 0;
}

int __wrap_vl_socket_client_read(int wait)
{
    vl_api_create_subif_t *request = request_message;
    if (request != NULL && foreign_reply == FOREIGN_REPLY_BEFORE && !foreign_reply_read) {
        foreign_reply_read = 1;
        read_foreign_reply();
        return 0;
    }
    if (request == NULL) {
        /* WR() reads on for a reply that never comes */
        assert(classify_reply_lost || feature_reply_lost || vxlan_reply_lost || bridge_reply_lost ||
               promisc_reply_lost);
        return -1;
    }
    u16 msg_id = ntohs(request->_vl_msg_id);
    if (msg_id == (u16)(VL_API_SONIC_EXT_L2_PROTECTION_SET + sonic_ext_l2_prot_msg_id_base)) {
        vl_api_sonic_ext_l2_protection_set_t *set = request_message;
        vl_api_sonic_ext_l2_protection_set_reply_t reply = {0};
        ++protection_requests;
        sent_context = set->context;
        sent_sw_if_index = ntohl(set->sw_if_index);
        sent_active = set->active;
        sent_n_members = ntohs(set->n_members);
        for (u16 i = 0; i < sent_n_members && i < 2; i++) {
            sent_members[i].tunnel_sw_if_index = ntohl(set->members[i].tunnel_sw_if_index);
            memcpy(sent_members[i].dst_mac, set->members[i].dst_mac, sizeof(sent_members[i].dst_mac));
            sent_members[i].table_id = ntohl(set->members[i].table_id);
            memcpy(sent_members[i].src_mac, set->members[i].src_mac, sizeof(sent_members[i].src_mac));
        }
        reply.context = late_context;
        vl_api_sonic_ext_l2_protection_set_reply_t_handler(&reply);
        assert(!vat_main.result_ready);
        reply.context = set->context;
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_sonic_ext_l2_protection_set_reply_t_handler(&reply);
    } else if (msg_id == (u16)(VL_API_SONIC_EXT_L2_PROTECTION_DEL + sonic_ext_l2_prot_msg_id_base)) {
        vl_api_sonic_ext_l2_protection_del_t *del = request_message;
        vl_api_sonic_ext_l2_protection_del_reply_t reply = {0};
        ++protection_requests;
        sent_context = del->context;
        sent_sw_if_index = ntohl(del->sw_if_index);
        reply.context = late_context;
        vl_api_sonic_ext_l2_protection_del_reply_t_handler(&reply);
        assert(!vat_main.result_ready);
        reply.context = del->context;
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_sonic_ext_l2_protection_del_reply_t_handler(&reply);
    } else if (msg_id == (u16)(VL_API_CLASSIFY_ADD_DEL_TABLE + classify_msg_id_base)) {
        vl_api_classify_add_del_table_t *table = request_message;
        vl_api_classify_add_del_table_reply_t reply = {0};
        ++classify_requests;
        classify_sent_context = table->context;
        if (!classify_reply_lost) {
            reply.context = late_context;
            reply.new_table_index = htonl(0xdead);
            vl_api_classify_add_del_table_reply_t_handler(&reply);
            assert(!vat_main.result_ready);
            reply.context = table->context;
            reply.retval = htonl((uint32_t)reply_status);
            reply.new_table_index = htonl(table->is_add ? 42 : ~0u);
            vl_api_classify_add_del_table_reply_t_handler(&reply);
        }
    } else if (msg_id == (u16)(VL_API_CLASSIFY_SET_INTERFACE_L2_TABLES + classify_msg_id_base)) {
        vl_api_classify_set_interface_l2_tables_t *tables = request_message;
        vl_api_classify_set_interface_l2_tables_reply_t reply = {0};
        ++classify_requests;
        classify_sent_context = tables->context;
        l2_tables_sent_ip4 = ntohl(tables->ip4_table_index);
        if (!classify_reply_lost) {
            /* the late reply to a bind that timed out: VPP did it */
            reply.context = late_context;
            vl_api_classify_set_interface_l2_tables_reply_t_handler(&reply);
            assert(!vat_main.result_ready);
            reply.context = tables->context;
            reply.retval = htonl((uint32_t)reply_status);
            vl_api_classify_set_interface_l2_tables_reply_t_handler(&reply);
        }
    } else if (msg_id == (u16)(VL_API_SONIC_EXT_FEATURE_GET + sonic_ext_msg_id_base)) {
        vl_api_sonic_ext_feature_get_t *get = request_message;
        vl_api_sonic_ext_feature_get_reply_t reply = {0};
        ++feature_requests;
        feature_sent_context = get->context;
        if (!feature_reply_lost) {
            reply.context = late_context;
            reply.enabled = 1;
            vl_api_sonic_ext_feature_get_reply_t_handler(&reply);
            assert(!vat_main.result_ready);
            reply.context = get->context;
            reply.retval = htonl((uint32_t)reply_status);
            vl_api_sonic_ext_feature_get_reply_t_handler(&reply);
        }
    } else if (msg_id == (u16)(VL_API_VXLAN_ADD_DEL_TUNNEL_V3 + vxlan_msg_id_base)) {
        vl_api_vxlan_add_del_tunnel_v3_t *tunnel = request_message;
        vl_api_vxlan_add_del_tunnel_v3_reply_t reply = {0};
        ++vxlan_requests;
        vxlan_sent_is_add = tunnel->is_add;
        vxlan_sent_context = tunnel->context;
        vxlan_sent_decap_next_index = ntohl(tunnel->decap_next_index);
        if (!vxlan_reply_lost) {
            /* the late reply to an add that timed out: VPP had the key */
            reply.context = late_context;
            reply.retval = htonl((uint32_t)VNET_API_ERROR_TUNNEL_EXIST);
            reply.sw_if_index = htonl(66);
            vl_api_vxlan_add_del_tunnel_v3_reply_t_handler(&reply);
            assert(!vat_main.result_ready);
            reply.context = tunnel->context;
            reply.retval = htonl((uint32_t)reply_status);
            reply.sw_if_index = htonl(tunnel->is_add && reply_status == 0 ? 77 : ~0u);
            vl_api_vxlan_add_del_tunnel_v3_reply_t_handler(&reply);
        }
    } else if (msg_id == (u16)(VL_API_VXLAN_TUNNEL_SET_L3_PROMISCUOUS + vxlan_msg_id_base)) {
        vl_api_vxlan_tunnel_set_l3_promiscuous_t *promisc = request_message;
        vl_api_vxlan_tunnel_set_l3_promiscuous_reply_t reply = {0};
        ++promisc_requests;
        promisc_sent_sw_if_index = ntohl(promisc->sw_if_index);
        promisc_sent_enable = promisc->enable;
        promisc_sent_context = promisc->context;
        if (!promisc_reply_lost) {
            /* the late reply to a set that timed out: VPP did it */
            reply.context = late_context;
            vl_api_vxlan_tunnel_set_l3_promiscuous_reply_t_handler(&reply);
            assert(!vat_main.result_ready);
            reply.context = promisc->context;
            reply.retval = htonl((uint32_t)reply_status);
            vl_api_vxlan_tunnel_set_l3_promiscuous_reply_t_handler(&reply);
        }
    } else if (msg_id == (u16)(VL_API_BRIDGE_DOMAIN_SET_MAC_AGE + l2_msg_id_base)) {
        vl_api_bridge_domain_set_mac_age_t *age = request_message;
        vl_api_bridge_domain_set_mac_age_reply_t reply = {0};
        ++setting_requests;
        setting_sent_context = age->context;
        reply.context = age->context;
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_bridge_domain_set_mac_age_reply_t_handler(&reply);
    } else if (msg_id == (u16)(VL_API_SW_INTERFACE_SET_L2_BRIDGE + l2_msg_id_base)) {
        vl_api_sw_interface_set_l2_bridge_t *bridge = request_message;
        vl_api_sw_interface_set_l2_bridge_reply_t reply = {0};
        ++bridge_requests;
        bridge_sent_context = bridge->context;
        bridge_sent_enable = bridge->enable;
        if (!bridge_reply_lost) {
            /* the late reply to a leave that timed out: VPP did it */
            reply.context = late_context;
            vl_api_sw_interface_set_l2_bridge_reply_t_handler(&reply);
            assert(!vat_main.result_ready);
            reply.context = bridge->context;
            reply.retval = htonl((uint32_t)reply_status);
            vl_api_sw_interface_set_l2_bridge_reply_t_handler(&reply);
        }
    } else if (msg_id == (u16)(VL_API_SONIC_EXT_TRIM_GLOBAL_SET + sonic_ext_trim_msg_id_base)) {
        vl_api_sonic_ext_trim_global_set_t *set = request_message;
        vl_api_sonic_ext_trim_global_set_reply_t reply = {0};
        ++setting_requests;
        setting_sent_context = set->context;
        reply.context = set->context;
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_sonic_ext_trim_global_set_reply_t_handler(&reply);
    } else if (msg_id == (u16)(VL_API_SONIC_EXT_TRIM_DSCP_MAP_SET + sonic_ext_trim_msg_id_base)) {
        vl_api_sonic_ext_trim_dscp_map_set_t *set = request_message;
        vl_api_sonic_ext_trim_dscp_map_set_reply_t reply = {0};
        ++setting_requests;
        setting_sent_context = set->context;
        reply.context = set->context;
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_sonic_ext_trim_dscp_map_set_reply_t_handler(&reply);
    } else if (msg_id == (u16)(VL_API_SONIC_EXT_TRIM_QUEUE_SET + sonic_ext_trim_msg_id_base)) {
        vl_api_sonic_ext_trim_queue_set_t *set = request_message;
        vl_api_sonic_ext_trim_queue_set_reply_t reply = {0};
        ++setting_requests;
        setting_sent_context = set->context;
        reply.context = set->context;
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_sonic_ext_trim_queue_set_reply_t_handler(&reply);
    } else if (msg_id == VL_API_CREATE_SUBIF) {
        vl_api_create_subif_reply_t reply = {0};
        reply.context = request->context;
        reply.retval = htonl((uint32_t)reply_status);
        reply.sw_if_index = htonl(139);
        vl_api_create_subif_reply_t_handler(&reply);
    } else {
        assert(msg_id == VL_API_DELETE_SUBIF);
        vl_api_delete_subif_reply_t reply = {0};
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_delete_subif_reply_t_handler(&reply);
    }
    if (foreign_reply == FOREIGN_REPLY_AFTER) {
        read_foreign_reply();
    }
    free(request_message);
    request_message = NULL;
    return 0;
}

void saivpp_log_debug(const char *func, const char *fmt, ...)
{
}

void saivpp_log_info(const char *func, const char *fmt, ...)
{
}

void saivpp_log_warn(const char *func, const char *fmt, ...)
{
}

void saivpp_log_error(const char *func, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    fprintf(stderr, "%s: ", func);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
}

static int test_subinterface_cache(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    interface_msg_id_base = 0;
    clib_time_init(&vat_main.clib_time);
    clib_mem_init(0, 32 << 20);
    vpp_mutex_lock_init();

    vat_main.sw_if_index_by_interface_name = hash_create_string(0, sizeof(uword));
    interface_name_by_sw_index = hash_create(0, sizeof(uword));
    u8 *parent = format(0, "bobm16%c", 0);
    hash_set_mem(vat_main.sw_if_index_by_interface_name, parent, 16);
    hash_set(interface_name_by_sw_index, 16, parent);
    check_cache_locks = 1;

    assert(create_sub_interface("bobm16", 50, 50) == 0);
    assert(cache_updates == 2);
    assert(get_swif_idx(&vat_main, "bobm16.50") == 139);
    assert(strcmp((char *)hash_get(interface_name_by_sw_index, 139)[0], "bobm16.50") == 0);
    assert(count_unlocked_cache_locks() == 2);

    reply_status = -5;
    assert(delete_sub_interface("bobm16", 50) == -5);
    assert(cache_updates == 2);
    assert(get_swif_idx(&vat_main, "bobm16.50") == 139);
    assert(count_unlocked_cache_locks() == 2);

    reply_status = 0;
    assert(delete_sub_interface("bobm16", 50) == 0);
    assert(cache_updates == 4);
    assert(get_swif_idx(&vat_main, "bobm16.50") == (u32)~0);
    assert(hash_get(interface_name_by_sw_index, 139) == NULL);
    assert(count_unlocked_cache_locks() == 2);

    reply_status = -5;
    assert(create_sub_interface("bobm16", 50, 50) == -5);
    assert(cache_updates == 4);
    assert(get_swif_idx(&vat_main, "bobm16.50") == (u32)~0);
    assert(count_unlocked_cache_locks() == 2);

    check_cache_locks = 0;
    hash_free(vat_main.sw_if_index_by_interface_name);
    hash_free(interface_name_by_sw_index);
    vec_free(parent);
    if (unlocked_cache_updates) {
        fprintf(stderr, "%u of %u subinterface cache updates were not protected by both locks\n",
                unlocked_cache_updates, cache_updates);
        return 10;
    }
    return 0;
}

/*
 * l2-protection SET and DEL put their tag on the wire: VPP's reply to each
 * completes it with VPP's result, and the late reply to an earlier request
 * that timed out, which comes first, completes nothing.
 */
static int test_protection_requests(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    vpp_client_init = 1;
    sonic_ext_l2_prot_msg_id_base = 2000;

    int earlier = 0;
    late_context = store_ptr(&earlier);
    if (finish_tagged_request(late_context, -99) != -99 || get_index_ptr(late_context))
        return 20;

    /* two VRFs' members, each with its table and router MAC */
    const vpp_l2_protection_member_t members[2] = {
        { 7, { 0x02, 0x00, 0x00, 0x00, 0x00, 0x07 }, 0x01020304, { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 } },
        { 9, { 0x02, 0x00, 0x00, 0x00, 0x00, 0x09 }, 0, { 0x02, 0x11, 0x22, 0x33, 0x44, 0x66 } },
    };

    reply_status = 0;
    if (vpp_sonic_ext_l2_protection_set(16, true, members, 2) != 0 ||
        protection_requests != 1)
        return 21;
    if (sent_context == VPP_INVALID_CTX_INDEX || sent_context == late_context ||
        get_index_ptr(sent_context) || sent_sw_if_index != 16 || !sent_active ||
        sent_n_members != 2 ||
        sent_members[0].tunnel_sw_if_index != 7 ||
        memcmp(sent_members[0].dst_mac, members[0].dst_mac, sizeof(members[0].dst_mac)) ||
        sent_members[0].table_id != 0x01020304 ||
        memcmp(sent_members[0].src_mac, members[0].src_mac, sizeof(members[0].src_mac)) ||
        sent_members[1].tunnel_sw_if_index != 9 ||
        memcmp(sent_members[1].dst_mac, members[1].dst_mac, sizeof(members[1].dst_mac)) ||
        sent_members[1].table_id != 0 ||
        memcmp(sent_members[1].src_mac, members[1].src_mac, sizeof(members[1].src_mac)))
        return 22;

    reply_status = -7;
    if (vpp_sonic_ext_l2_protection_set(16, false, NULL, 0) != -7 ||
        protection_requests != 2 || sent_context == VPP_INVALID_CTX_INDEX ||
        get_index_ptr(sent_context) || sent_active || sent_n_members)
        return 23;

    reply_status = VPP_L2_PROTECTION_NO_SUCH_ENTRY;
    if (vpp_sonic_ext_l2_protection_del(16) != VPP_L2_PROTECTION_NO_SUCH_ENTRY ||
        protection_requests != 3 || sent_context == VPP_INVALID_CTX_INDEX ||
        sent_context == late_context || get_index_ptr(sent_context) || sent_sw_if_index != 16)
        return 24;

    reply_status = 0;
    if (vpp_sonic_ext_l2_protection_del(17) != 0 || protection_requests != 4 ||
        get_index_ptr(sent_context) || sent_sw_if_index != 17)
        return 25;

    /* refused before anything is sent */
    if (vpp_sonic_ext_l2_protection_set(16, true, NULL, 1) != -EINVAL ||
        vpp_sonic_ext_l2_protection_set(16, true, members,
                                        VPP_L2_PROTECTION_MAX_MEMBERS + 1) != -EINVAL ||
        protection_requests != 4)
        return 26;

    /* a VPP whose node is off applied nothing, as one with no node */
    reply_status = VNET_API_ERROR_FEATURE_DISABLED;
    if (vpp_sonic_ext_l2_protection_set(16, true, members, 2) != -ENOTSUP ||
        vpp_sonic_ext_l2_protection_del(16) != -ENOTSUP || protection_requests != 6)
        return 27;
    reply_status = 0;

    /* the late reply to an untagged request, read first, doesn't end the wait:
     * the set gets VPP's answer to it */
    foreign_reply = FOREIGN_REPLY_BEFORE;
    if (vpp_sonic_ext_l2_protection_set(16, true, members, 2) != 0 ||
        protection_requests != 7 || get_index_ptr(sent_context))
        return 28;
    foreign_reply = FOREIGN_REPLY_NONE;

    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    late_context = VPP_INVALID_CTX_INDEX;
    return 0;
}

/*
 * Classifier table create and delete put their tag on the wire: the late
 * reply to one that timed out writes no table index and completes nothing,
 * and each request's own reply completes it with VPP's result, also when
 * the generation of its context slot wraps.
 */
static int test_classify_table_requests(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    vpp_client_init = 1;
    classify_msg_id_base = 3000;

    const uint8_t mask[16] = { 0xff };
    uint32_t timed_out = 7;

    /* VPP's reply to a create is lost */
    classify_reply_lost = 1;
    if (vpp_classify_table_create(8, 4096, 0, 1, ~0u, 0, mask, sizeof(mask), &timed_out) != -99 ||
        classify_requests != 1 || classify_sent_context == VPP_INVALID_CTX_INDEX ||
        get_index_ptr(classify_sent_context) || timed_out != 7)
        return 30;
    classify_reply_lost = 0;

    /* it comes while a delete is pending, and writes and completes nothing */
    late_context = classify_sent_context;
    reply_status = -3;
    if (vpp_classify_table_delete(5) != -3 || classify_requests != 2 ||
        classify_sent_context == late_context || get_index_ptr(classify_sent_context) ||
        timed_out != 7)
        return 31;

    /* a delete times out, and its reply comes while a create is pending */
    classify_reply_lost = 1;
    if (vpp_classify_table_delete(5) != -99 || classify_requests != 3 ||
        get_index_ptr(classify_sent_context))
        return 32;
    classify_reply_lost = 0;
    late_context = classify_sent_context;

    uint32_t table_index = ~0u;
    reply_status = 0;
    if (vpp_classify_table_create(8, 4096, 0, 1, ~0u, 0, mask, sizeof(mask), &table_index) != 0 ||
        classify_requests != 4 || table_index != 42 || get_index_ptr(classify_sent_context))
        return 33;

    /* the slot's generation wraps: a request on each side of the wrap is
     * completed by its own reply and frees the slot */
    uint32_t slot = classify_sent_context & VPP_CTX_INDEX_MASK;
    idx_map.generation[slot] = VPP_CTX_GENERATION_MASK;
    for (uint32_t generation = VPP_CTX_GENERATION_MASK, i = 0; i < 2; i++, generation = 0) {
        table_index = ~0u;
        if (vpp_classify_table_create(8, 4096, 0, 1, ~0u, 0, mask, sizeof(mask), &table_index) != 0 ||
            table_index != 42 || (classify_sent_context & VPP_CTX_INDEX_MASK) != slot ||
            classify_sent_context >> VPP_CTX_GENERATION_SHIFT != generation ||
            (idx_map.index_map & (1u << slot)))
            return 34;
    }

    /* with no context slot free, nothing is sent */
    uint32_t held = idx_map.index_map;
    unsigned int sent = classify_requests;
    idx_map.index_map = ~0u;
    table_index = 7;
    if (vpp_classify_table_create(8, 4096, 0, 1, ~0u, 0, mask, sizeof(mask), &table_index) != -ENOMEM ||
        vpp_classify_table_delete(5) != -ENOMEM || classify_requests != sent || table_index != 7)
        return 35;
    idx_map.index_map = held;

    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    late_context = VPP_INVALID_CTX_INDEX;
    return 0;
}

static int test_feature_queries(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    vpp_client_init = 1;
    sonic_ext_msg_id_base = 4000;

    /* VPP's reply to a query is lost */
    bool timed_out = false;
    feature_reply_lost = 1;
    if (vpp_sonic_ext_feature_get("l2-protection", &timed_out) != -99 || feature_requests != 1 ||
        feature_sent_context == VPP_INVALID_CTX_INDEX || get_index_ptr(feature_sent_context))
        return 40;
    feature_reply_lost = 0;

    /* it comes while the next query is pending, and writes and completes nothing */
    late_context = feature_sent_context;
    bool enabled = false;
    reply_status = 0;
    if (vpp_sonic_ext_feature_get("pbh", &enabled) != 0 || feature_requests != 2 ||
        feature_sent_context == late_context || get_index_ptr(feature_sent_context) ||
        !enabled || timed_out)
        return 41;
    late_context = VPP_INVALID_CTX_INDEX;

    reply_status = -3;
    if (vpp_sonic_ext_feature_get("pbh", &enabled) != -3 || feature_requests != 3 ||
        get_index_ptr(feature_sent_context))
        return 42;
    reply_status = 0;

    /* with no context slot free, nothing is sent */
    uint32_t held = idx_map.index_map;
    idx_map.index_map = ~0u;
    if (vpp_sonic_ext_feature_get("pbh", &enabled) != -ENOMEM || feature_requests != 3)
        return 43;
    idx_map.index_map = held;

    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    return 0;
}

/*
 * VPP refuses to add a VXLAN tunnel whose key it has with TUNNEL_EXIST,
 * which the caller must see: the tunnel is another's, not one it made. A
 * delete of a tunnel VPP doesn't have is done. The L3-promiscuous set is
 * tagged too: the late success of one that timed out doesn't pass for the
 * reply to the set back that follows, which VPP refuses.
 */
static int test_vxlan_tunnel_requests(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    vpp_client_init = 1;
    vxlan_msg_id_base = 5000;

    vpp_vxlan_tunnel_t tunnel;
    uint32_t sw_if_index = ~0u;

    memset(&tunnel, 0, sizeof(tunnel));
    tunnel.src_address.sa_family = AF_INET;
    tunnel.dst_address.sa_family = AF_INET;
    tunnel.src_port = 4789;
    tunnel.dst_port = 4789;
    tunnel.vni = 2000;
    tunnel.instance = ~0u;
    tunnel.decap_next_index = ~0u;

    reply_status = VNET_API_ERROR_TUNNEL_EXIST;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != VPP_VXLAN_TUNNEL_EXIST ||
        vxlan_requests != 1 || !vxlan_sent_is_add)
        return 50;

    reply_status = VNET_API_ERROR_NO_SUCH_ENTRY;
    if (vpp_vxlan_tunnel_add_del(&tunnel, false, &sw_if_index) != 0 ||
        vxlan_requests != 2 || vxlan_sent_is_add)
        return 51;

    reply_status = 0;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != 0 || sw_if_index != 77 ||
        get_index_ptr(vxlan_sent_context))
        return 52;

    /* VPP's reply to an add is lost: the add fails, and writes nothing */
    vxlan_reply_lost = 1;
    sw_if_index = 5;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != -99 || vxlan_requests != 4 ||
        vxlan_sent_context == VPP_INVALID_CTX_INDEX || get_index_ptr(vxlan_sent_context) ||
        sw_if_index != 5)
        return 53;
    vxlan_reply_lost = 0;

    /*
     * The lost reply, a TUNNEL_EXIST, comes while the next add is pending: it
     * neither ends that add's wait nor writes its sw_if_index, and the add
     * gets VPP's answer to it
     */
    late_context = vxlan_sent_context;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != 0 || vxlan_requests != 5 ||
        vxlan_sent_context == late_context || get_index_ptr(vxlan_sent_context) ||
        sw_if_index != 77)
        return 54;

    /* the late reply to an untagged request, read first, doesn't end the
     * add's wait: the add gets VPP's answer to it and its sw_if_index, not that
     * request's TUNNEL_EXIST */
    foreign_reply = FOREIGN_REPLY_BEFORE;
    sw_if_index = 5;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != 0 || vxlan_requests != 6 ||
        get_index_ptr(vxlan_sent_context) || sw_if_index != 77)
        return 55;

    /* ... nor, should the add's own reply be lost, makes it anything but a
     * timeout */
    vxlan_reply_lost = 1;
    sw_if_index = 5;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != -99 || vxlan_requests != 7 ||
        get_index_ptr(vxlan_sent_context) || sw_if_index != 5)
        return 57;
    vxlan_reply_lost = 0;

    /* read on the same read just after the add's reply, it leaves the add
     * VPP's answer */
    foreign_reply = FOREIGN_REPLY_AFTER;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != 0 || vxlan_requests != 8 ||
        get_index_ptr(vxlan_sent_context) || sw_if_index != 77)
        return 58;
    foreign_reply = FOREIGN_REPLY_NONE;

    /* with no context slot free, nothing is sent */
    sw_if_index = 5;
    uint32_t held = idx_map.index_map;
    idx_map.index_map = ~0u;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != -ENOMEM || vxlan_requests != 8 ||
        sw_if_index != 5)
        return 56;
    idx_map.index_map = held;

    /* patch 0017 reads decap_any from bit 31, over the L2-input next index */
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != 0 ||
        vxlan_sent_decap_next_index != ~0u)
        return 59;
    tunnel.decap_any = true;
    if (vpp_vxlan_tunnel_add_del(&tunnel, true, &sw_if_index) != 0 ||
        vxlan_sent_decap_next_index != (VPP_VXLAN_DECAP_ANY_FLAG | VPP_VXLAN_DECAP_NEXT_L2_INPUT))
        return 60;

    /* L3-promiscuous receive is set on a live tunnel, and VPP's refusal
     * comes back */
    reply_status = 0;
    if (vpp_vxlan_tunnel_set_l3_promiscuous(77, true) != 0 || promisc_requests != 1 ||
        promisc_sent_sw_if_index != 77 || !promisc_sent_enable)
        return 80;
    reply_status = VNET_API_ERROR_INVALID_VALUE;
    if (vpp_vxlan_tunnel_set_l3_promiscuous(77, false) == 0 || promisc_requests != 2 ||
        promisc_sent_enable)
        return 81;
    reply_status = 0;

    /* VPP's reply to a set is lost: the set times out */
    promisc_reply_lost = 1;
    if (vpp_vxlan_tunnel_set_l3_promiscuous(77, true) != -99 || promisc_requests != 3 ||
        promisc_sent_context == VPP_INVALID_CTX_INDEX || get_index_ptr(promisc_sent_context))
        return 82;
    promisc_reply_lost = 0;

    /* its success comes while the set back is pending: that set gets VPP's
     * refusal */
    late_context = promisc_sent_context;
    reply_status = VNET_API_ERROR_INVALID_VALUE;
    if (vpp_vxlan_tunnel_set_l3_promiscuous(77, false) != VNET_API_ERROR_INVALID_VALUE ||
        promisc_requests != 4 || promisc_sent_context == late_context ||
        get_index_ptr(promisc_sent_context))
        return 83;
    reply_status = 0;
    late_context = VPP_INVALID_CTX_INDEX;

    /* with no context slot free, nothing is sent */
    held = idx_map.index_map;
    idx_map.index_map = ~0u;
    if (vpp_vxlan_tunnel_set_l3_promiscuous(77, true) != -ENOMEM || promisc_requests != 4)
        return 84;
    idx_map.index_map = held;

    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    late_context = VPP_INVALID_CTX_INDEX;
    return 0;
}

/*
 * Bridge joins and leaves are tagged: the late success of a leave that timed
 * out doesn't pass for the reply to the join back that follows, which VPP
 * refuses.
 */
static int test_bridge_requests(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    vpp_client_init = 1;
    l2_msg_id_base = 6000;

    reply_status = 0;
    if (set_sw_interface_l2_bridge_by_index(30, 4096, true, VPP_API_PORT_TYPE_BVI) != 0 ||
        bridge_requests != 1 || !bridge_sent_enable ||
        bridge_sent_context == VPP_INVALID_CTX_INDEX || get_index_ptr(bridge_sent_context))
        return 70;

    /* a join to bridge domain 0 is not sent */
    if (set_sw_interface_l2_bridge_by_index(30, 0, true, VPP_API_PORT_TYPE_BVI) != -EINVAL ||
        bridge_requests != 1)
        return 71;

    /* VPP's reply to a leave is lost: the leave times out */
    bridge_reply_lost = 1;
    if (set_sw_interface_l2_bridge_by_index(30, 4096, false, VPP_API_PORT_TYPE_BVI) != -99 ||
        bridge_requests != 2 || bridge_sent_enable || get_index_ptr(bridge_sent_context))
        return 72;
    bridge_reply_lost = 0;

    /* its success comes while the join back is pending: the join gets VPP's refusal */
    late_context = bridge_sent_context;
    reply_status = -3;
    if (set_sw_interface_l2_bridge_by_index(30, 4096, true, VPP_API_PORT_TYPE_BVI) != -3 ||
        bridge_requests != 3 || !bridge_sent_enable || bridge_sent_context == late_context ||
        get_index_ptr(bridge_sent_context))
        return 73;
    late_context = VPP_INVALID_CTX_INDEX;

    /* with no context slot free, nothing is sent */
    uint32_t held = idx_map.index_map;
    idx_map.index_map = ~0u;
    if (set_sw_interface_l2_bridge_by_index(30, 4096, true, VPP_API_PORT_TYPE_BVI) != -ENOMEM ||
        bridge_requests != 3)
        return 74;
    idx_map.index_map = held;

    reply_status = 0;
    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    return 0;
}

/*
 * L2 classify table binds are tagged: the late success of a bind that timed
 * out doesn't pass for the reply to the unbind that follows, which VPP
 * refuses, so the table is not deleted while it may be bound.
 */
static int test_l2_table_requests(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    vpp_client_init = 1;
    classify_msg_id_base = 3000;

    reply_status = 0;
    unsigned int sent = classify_requests;
    if (vpp_classify_set_interface_l2_tables_by_index(77, 5, 5, 5, false) != 0 ||
        classify_requests != sent + 1 || l2_tables_sent_ip4 != 5 ||
        classify_sent_context == VPP_INVALID_CTX_INDEX || get_index_ptr(classify_sent_context))
        return 75;

    /* VPP's reply to a bind is lost: the bind times out */
    classify_reply_lost = 1;
    if (vpp_classify_set_interface_l2_tables_by_index(77, 5, 5, 5, false) != -99 ||
        classify_requests != sent + 2 || get_index_ptr(classify_sent_context))
        return 76;
    classify_reply_lost = 0;

    /* its success comes while the unbind is pending: the unbind gets VPP's refusal */
    late_context = classify_sent_context;
    reply_status = -3;
    if (vpp_classify_set_interface_l2_tables_by_index(77, ~0u, ~0u, ~0u, false) != -3 ||
        classify_requests != sent + 3 || l2_tables_sent_ip4 != ~0u ||
        classify_sent_context == late_context || get_index_ptr(classify_sent_context))
        return 77;
    late_context = VPP_INVALID_CTX_INDEX;

    /* with no context slot free, nothing is sent */
    uint32_t held = idx_map.index_map;
    idx_map.index_map = ~0u;
    if (vpp_classify_set_interface_l2_tables_by_index(77, ~0u, ~0u, ~0u, false) != -ENOMEM ||
        classify_requests != sent + 3)
        return 78;
    idx_map.index_map = held;

    reply_status = 0;
    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    return 0;
}

/*
 * Every request whose reply handler completes it through
 * complete_tagged_reply() waits for its own reply: the late reply to an
 * untagged request that timed out, read first, ends none of their waits, and
 * each gets VPP's answer to it, not that request's TUNNEL_EXIST.
 */
static int test_foreign_replies(void)
{
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    vpp_client_init = 1;
    sonic_ext_l2_prot_msg_id_base = 2000;
    classify_msg_id_base = 3000;
    sonic_ext_msg_id_base = 4000;
    l2_msg_id_base = 6000;
    sonic_ext_trim_msg_id_base = 7000;

    vat_main.sw_if_index_by_interface_name = hash_create_string(0, sizeof(uword));
    u8 *port = format(0, "bobm16%c", 0);
    hash_set_mem(vat_main.sw_if_index_by_interface_name, port, 16);

    foreign_reply = FOREIGN_REPLY_BEFORE;

    reply_status = 0;
    unsigned int sent = protection_requests;
    if (vpp_sonic_ext_l2_protection_del(16) != 0 || protection_requests != sent + 1 ||
        get_index_ptr(sent_context))
        return 60;

    bool enabled = false;
    sent = feature_requests;
    if (vpp_sonic_ext_feature_get("pbh", &enabled) != 0 || !enabled ||
        feature_requests != sent + 1 || get_index_ptr(feature_sent_context))
        return 61;

    const uint8_t mask[16] = { 0xff };
    uint32_t table_index = ~0u;
    sent = classify_requests;
    if (vpp_classify_table_create(8, 4096, 0, 1, ~0u, 0, mask, sizeof(mask), &table_index) != 0 ||
        table_index != 42 || classify_requests != sent + 1 || get_index_ptr(classify_sent_context))
        return 62;
    if (vpp_classify_table_delete(42) != 0 || classify_requests != sent + 2 ||
        get_index_ptr(classify_sent_context))
        return 63;

    reply_status = -3;
    if (vpp_bridge_domain_set_mac_age(10, 3) != -3 || setting_requests != 1 ||
        setting_sent_context == VPP_INVALID_CTX_INDEX || get_index_ptr(setting_sent_context))
        return 64;

    if (vpp_sonic_ext_trim_global_set(true, 256, 0, 0, 0, 7) != -3 || setting_requests != 2 ||
        get_index_ptr(setting_sent_context))
        return 65;

    const uint8_t dscp_to_queue[64] = { 0 };
    if (vpp_sonic_ext_trim_dscp_map_set(dscp_to_queue) != -3 || setting_requests != 3 ||
        get_index_ptr(setting_sent_context))
        return 66;

    if (vpp_sonic_ext_trim_queue_set("bobm16", 7, true, 1000, 2000) != -3 ||
        setting_requests != 4 || get_index_ptr(setting_sent_context))
        return 67;

    sent = bridge_requests;
    if (set_sw_interface_l2_bridge("bobm16", 10, true, VPP_API_PORT_TYPE_NORMAL) != -3 ||
        bridge_requests != sent + 1 || get_index_ptr(bridge_sent_context))
        return 69;

    sent = classify_requests;
    if (vpp_classify_set_interface_l2_tables("bobm16", 42, 42, 42, true) != -3 ||
        classify_requests != sent + 1 || l2_tables_sent_ip4 != 42 ||
        get_index_ptr(classify_sent_context))
        return 79;

    reply_status = 0;
    if (vpp_sonic_ext_trim_global_set(false, 256, 0, 0, 0, 7) != 0 || setting_requests != 5 ||
        get_index_ptr(setting_sent_context))
        return 68;
    foreign_reply = FOREIGN_REPLY_NONE;

    hash_free(vat_main.sw_if_index_by_interface_name);
    vec_free(port);
    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    return 0;
}

int main(void)
{
    vpp_sonic_ext_trim_counters_t expired = {0};
    vpp_sonic_ext_trim_counters_t current = {0};
    uint32_t old_context = store_ptr(&expired);
    release_index(old_context);
    uint32_t current_context = store_ptr(&current);

    if (old_context == current_context ||
        (old_context & VPP_CTX_INDEX_MASK) != (current_context & VPP_CTX_INDEX_MASK))
        return 1;

    vl_api_sonic_ext_trim_counters_get_reply_t reply = {0};
    reply.context = old_context;
    reply.retval = htonl((uint32_t)-9);
    vat_main.retval = 123;
    vat_main.result_ready = 0;
    vl_api_sonic_ext_trim_counters_get_reply_t_handler(&reply);

    if (vat_main.result_ready || vat_main.retval != 123 ||
        current.trim_sent || current.trim_drop || current.trim_admit_fail ||
        get_index_ptr(current_context) != (uintptr_t)&current)
        return 2;

    reply.context = current_context;
    reply.retval = 0;
    reply.trim_sent = htobe64(11);
    reply.trim_drop = htobe64(12);
    reply.trim_admit_fail = htobe64(13);
    vl_api_sonic_ext_trim_counters_get_reply_t_handler(&reply);

    if (!vat_main.result_ready || vat_main.retval ||
        current.trim_sent != 11 || current.trim_drop != 12 ||
        current.trim_admit_fail != 13 || get_index_ptr(current_context))
        return 3;

    vat_main.result_ready = 0;
    reply.context = VPP_INVALID_CTX_INDEX;
    vl_api_sonic_ext_trim_counters_get_reply_t_handler(&reply);
    if (vat_main.result_ready)
        return 4;

    int request = 0;
    old_context = store_ptr(&request);
    release_index(old_context);
    current_context = store_ptr(&request);
    vl_api_sonic_ext_trim_global_set_reply_t global = {0};
    vl_api_sonic_ext_trim_dscp_map_set_reply_t map = {0};
    vl_api_sonic_ext_trim_queue_set_reply_t queue = {0};
    global.context = map.context = queue.context = old_context;
    vat_main.retval = 123;
    vl_api_sonic_ext_trim_global_set_reply_t_handler(&global);
    vl_api_sonic_ext_trim_dscp_map_set_reply_t_handler(&map);
    vl_api_sonic_ext_trim_queue_set_reply_t_handler(&queue);
    if (vat_main.result_ready || vat_main.retval != 123 ||
        get_index_ptr(current_context) != (uintptr_t)&request)
        return 5;

    global.context = current_context;
    global.retval = htonl((uint32_t)-17);
    vl_api_sonic_ext_trim_global_set_reply_t_handler(&global);
    if (!vat_main.result_ready || vat_main.retval != -17 ||
        get_index_ptr(current_context))
        return 6;

    vat_main.result_ready = 0;
    map.context = store_ptr(&request);
    vl_api_sonic_ext_trim_dscp_map_set_reply_t_handler(&map);
    if (!vat_main.result_ready || vat_main.retval || get_index_ptr(map.context))
        return 7;

    vat_main.result_ready = 0;
    queue.context = store_ptr(&request);
    queue.retval = htonl((uint32_t)-5);
    vl_api_sonic_ext_trim_queue_set_reply_t_handler(&queue);
    if (!vat_main.result_ready || vat_main.retval != -5 || get_index_ptr(queue.context))
        return 8;

    vat_main.result_ready = 0;
    vl_api_sonic_ext_trim_queue_set_reply_t_handler(&queue);
    global.context = map.context = queue.context = VPP_INVALID_CTX_INDEX;
    vl_api_sonic_ext_trim_global_set_reply_t_handler(&global);
    vl_api_sonic_ext_trim_dscp_map_set_reply_t_handler(&map);
    vl_api_sonic_ext_trim_queue_set_reply_t_handler(&queue);
    if (vat_main.result_ready)
        return 9;

    /*
     * A MAC age request times out, and its reply, a success, arrives while
     * the next request is pending: it completes nothing.
     */
    int mac_age_request = 0;
    vl_api_bridge_domain_set_mac_age_reply_t mac_age = {0};

    old_context = store_ptr(&mac_age_request);
    if (finish_tagged_request(old_context, -99) != -99 || get_index_ptr(old_context))
        return 10;

    current_context = store_ptr(&mac_age_request);
    mac_age.context = old_context;
    vat_main.retval = 123;
    vat_main.result_ready = 0;
    vl_api_bridge_domain_set_mac_age_reply_t_handler(&mac_age);
    if (vat_main.result_ready || vat_main.retval != 123 ||
        get_index_ptr(current_context) != (uintptr_t)&mac_age_request)
        return 11;

    /* WR() ended on another request's reply: the pending request fails,
     * whatever that reply's result */
    if (finish_tagged_request(current_context, 0) != -EAGAIN || get_index_ptr(current_context))
        return 12;
    current_context = store_ptr(&mac_age_request);
    if (finish_tagged_request(current_context, VNET_API_ERROR_TUNNEL_EXIST) != -EAGAIN ||
        get_index_ptr(current_context))
        return 12;

    /* The request's own reply completes it, with VPP's result */
    current_context = store_ptr(&mac_age_request);
    mac_age.context = current_context;
    mac_age.retval = htonl((uint32_t)-3);
    vl_api_bridge_domain_set_mac_age_reply_t_handler(&mac_age);
    if (!vat_main.result_ready || vat_main.retval != -3 || get_index_ptr(current_context) ||
        finish_tagged_request(current_context, vat_main.retval) != -3)
        return 13;

    /*
     * l2-protection SET and DEL are tagged the same way: replies to a request
     * that timed out complete nothing, and each request's own reply completes
     * it with VPP's result.
     */
    int protection_request = 0;
    vl_api_sonic_ext_l2_protection_set_reply_t prot_set = {0};
    vl_api_sonic_ext_l2_protection_del_reply_t prot_del = {0};

    old_context = store_ptr(&protection_request);
    if (finish_tagged_request(old_context, -99) != -99 || get_index_ptr(old_context))
        return 16;

    current_context = store_ptr(&protection_request);
    prot_set.context = prot_del.context = old_context;
    vat_main.retval = 123;
    vat_main.result_ready = 0;
    vl_api_sonic_ext_l2_protection_set_reply_t_handler(&prot_set);
    vl_api_sonic_ext_l2_protection_del_reply_t_handler(&prot_del);
    if (vat_main.result_ready || vat_main.retval != 123 ||
        get_index_ptr(current_context) != (uintptr_t)&protection_request)
        return 17;

    prot_set.context = current_context;
    prot_set.retval = htonl((uint32_t)-7);
    vl_api_sonic_ext_l2_protection_set_reply_t_handler(&prot_set);
    if (!vat_main.result_ready || vat_main.retval != -7 || get_index_ptr(current_context) ||
        finish_tagged_request(current_context, vat_main.retval) != -7)
        return 18;

    vat_main.result_ready = 0;
    current_context = store_ptr(&protection_request);
    prot_del.context = current_context;
    prot_del.retval = htonl((uint32_t)-6);
    vl_api_sonic_ext_l2_protection_del_reply_t_handler(&prot_del);
    if (!vat_main.result_ready || vat_main.retval != -6 || get_index_ptr(current_context) ||
        finish_tagged_request(current_context, vat_main.retval) != -6)
        return 19;

    /*
     * sflow drop monitoring: the reply carries only a status, which must reach
     * the waiting caller byte-swapped and sign-extended so that
     * SwitchVpp::sflowDropMonitoringSet() can tell success from failure.
     */
    vl_api_sflow_drop_monitoring_set_reply_t drop = {0};
    vat_main.retval = 123;
    vat_main.result_ready = 0;
    drop.retval = htonl((uint32_t)-11);
    vl_api_sflow_drop_monitoring_set_reply_t_handler(&drop);
    if (!vat_main.result_ready || vat_main.retval != -11)
        return 14;

    vat_main.result_ready = 0;
    drop.retval = 0;
    vl_api_sflow_drop_monitoring_set_reply_t_handler(&drop);
    if (!vat_main.result_ready || vat_main.retval)
        return 15;

    int rc = test_subinterface_cache();
    if (rc)
        return rc;
    rc = test_protection_requests();
    if (rc)
        return rc;
    rc = test_classify_table_requests();
    if (rc)
        return rc;
    rc = test_vxlan_tunnel_requests();
    if (rc)
        return rc;
    rc = test_feature_queries();
    if (rc)
        return rc;
    rc = test_bridge_requests();
    if (rc)
        return rc;
    rc = test_l2_table_requests();
    if (rc)
        return rc;
    return test_foreign_replies();
}
