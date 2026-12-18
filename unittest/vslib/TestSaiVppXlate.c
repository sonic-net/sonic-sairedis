/* Exercise private reply handlers without opening a live VPP API socket. */
#undef NDEBUG
#include "../../vslib/vpp/vppxlate/SaiVppXlate.c"

static void *request_message;
static int reply_status;
static int fail_route_batch;
static unsigned int n_route_batches;
static struct {
    u8 n_paths;
    bool is_add;
    u32 first_path;
} route_batches[3];
static int check_cache_locks;
static unsigned int cache_updates;
static unsigned int unlocked_cache_updates;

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
    assert(request != NULL);
    if (ntohs(request->_vl_msg_id) == VL_API_CREATE_SUBIF) {
        vl_api_create_subif_reply_t reply = {0};
        reply.context = request->context;
        reply.retval = htonl((uint32_t)reply_status);
        reply.sw_if_index = htonl(139);
        vl_api_create_subif_reply_t_handler(&reply);
    } else if (ntohs(request->_vl_msg_id) == VL_API_DELETE_SUBIF) {
        vl_api_delete_subif_reply_t reply = {0};
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_delete_subif_reply_t_handler(&reply);
    } else if (ntohs(request->_vl_msg_id) == l2_msg_id_base + VL_API_BVI_CREATE) {
        vl_api_bvi_create_t *create = request_message;
        vl_api_bvi_create_reply_t reply = {0};
        reply.context = create->context;
        reply.retval = (i32) htonl((uint32_t)reply_status);
        reply.sw_if_index = htonl(149);
        vl_api_bvi_create_reply_t_handler(&reply);
    } else if (ntohs(request->_vl_msg_id) == ip_msg_id_base + VL_API_IP_ROUTE_ADD_DEL) {
        vl_api_ip_route_add_del_t *route = request_message;
        assert(route->is_multipath);
        assert(n_route_batches < ARRAY_LEN(route_batches));
        route_batches[n_route_batches].n_paths = route->route.n_paths;
        route_batches[n_route_batches].is_add = route->is_add;
        u32 first;
        memcpy(&first, route->route.paths[0].nh.address.ip4, sizeof(first));
        route_batches[n_route_batches].first_path = ntohl(first);
        vl_api_ip_route_add_del_reply_t reply = {0};
        reply.context = route->context;
        reply.stats_index = htonl(57);
        if (++n_route_batches == 2 && fail_route_batch) {
            reply.retval = htonl((uint32_t)-EINVAL);
        }
        vl_api_ip_route_add_del_reply_t_handler(&reply);
    } else {
        assert(ntohs(request->_vl_msg_id) == l2_msg_id_base + VL_API_BVI_DELETE);
        vl_api_bvi_delete_t *del = request_message;
        assert(ntohl(del->sw_if_index) == 149);
        vl_api_bvi_delete_reply_t reply = {0};
        reply.context = del->context;
        reply.retval = (i32) htonl((uint32_t)reply_status);
        vl_api_bvi_delete_reply_t_handler(&reply);
    }
    free(request_message);
    request_message = NULL;
    return 0;
}

void saivpp_log_info(const char *func, const char *fmt, ...)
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

static void test_route_path_batches(void)
{
    const unsigned int path_count = UINT8_MAX + 5;
    vpp_ip_route_t *route = calloc(1, sizeof(*route) + path_count * sizeof(route->nexthop[0]));
    assert(route != NULL);
    route->prefix_addr.sa_family = AF_INET;
    route->prefix_len = 24;
    route->nexthop_cnt = path_count;
    route->is_multipath = true;
    for (unsigned int i = 0; i < path_count; ++i) {
        route->nexthop[i].addr.sa_family = AF_INET;
        route->nexthop[i].addr.addr.ip4.sin_addr.s_addr = htonl(i + 1);
        route->nexthop[i].weight = 1;
    }

    uint32_t stats_index;
    ip_msg_id_base = 2000;
    assert(ip_route_add_del_get_stats(route, true, &stats_index) == 0);
    assert(stats_index == 57 && n_route_batches == 2);
    assert(route_batches[0].n_paths == UINT8_MAX && route_batches[0].first_path == 1);
    assert(route_batches[1].n_paths == 5 && route_batches[1].first_path == UINT8_MAX + 1);
    assert(route_batches[0].is_add && route_batches[1].is_add);

    fail_route_batch = 1;
    n_route_batches = 0;
    assert(ip_route_add_del_get_stats(route, true, &stats_index) == -EINVAL);
    assert(stats_index == UINT32_MAX && n_route_batches == 3);
    assert(route_batches[2].n_paths == UINT8_MAX && route_batches[2].first_path == 1);
    assert(!route_batches[2].is_add);

    free(route);
}

static void test_inner_src_mac_rule_encoding(void)
{
    vpp_acl_rule_t input = {
        .action = VPP_ACL_ACTION_API_PERMIT,
        .rewrite_inner_src_mac = true,
        .tunnel_vni = 0x12345,
        .tunnel_vni_mask = 0xfffff0,
        .inner_src_mac = {0x02, 0, 0, 0, 0, 1},
    };
    vl_api_acl_rule_t base = {0};
    vl_api_sonic_acl_ext_t ext = {0};

    assert(vpp_acl_rule_has_ext(&input));
    assert(vpp_acl_rule_encode(&vat_main, 0, &input, &base, &ext) == 0);
    assert(base.is_permit == ACL_ACTION_API_PERMIT);
    assert(ntohl(ext.flags) == SONIC_ACL_EXT_SET_INNER_SRC_MAC);
    assert(ntohl(ext.tunnel_vni) == input.tunnel_vni);
    assert(ntohl(ext.tunnel_vni_mask) == input.tunnel_vni_mask);
    assert(memcmp(ext.inner_src_mac, input.inner_src_mac, sizeof(ext.inner_src_mac)) == 0);
}

static int test_interface_cache(void)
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

    l2_msg_id_base = 1000;
    uint8_t mac[6] = {0x02, 0, 0, 0, 0, 1};
    assert(create_bvi_interface(mac, 4096) == -5);
    assert(get_swif_idx(&vat_main, "bvi4096") == UINT32_MAX);

    reply_status = 0;
    assert(create_bvi_interface(mac, 4096) == 0);
    assert(get_swif_idx(&vat_main, "bvi4096") == 149);
    assert(strcmp((char *)hash_get(interface_name_by_sw_index, 149)[0], "bvi4096") == 0);

    reply_status = -5;
    assert(delete_bvi_interface("bvi4096") == -5);
    assert(get_swif_idx(&vat_main, "bvi4096") == 149);

    reply_status = 0;
    assert(delete_bvi_interface("bvi4096") == 0);
    assert(get_swif_idx(&vat_main, "bvi4096") == UINT32_MAX);
    assert(hash_get(interface_name_by_sw_index, 149) == NULL);
    assert(count_unlocked_cache_locks() == 2);

    check_cache_locks = 0;
    test_route_path_batches();
    test_inner_src_mac_rule_encoding();
    hash_free(vat_main.sw_if_index_by_interface_name);
    hash_free(interface_name_by_sw_index);
    vec_free(parent);
    if (unlocked_cache_updates) {
        fprintf(stderr, "%u of %u interface cache updates were not protected by both locks\n",
                unlocked_cache_updates, cache_updates);
        return 10;
    }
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

    /* WR() ended on another request's reply: the pending request fails */
    if (finish_tagged_request(current_context, 0) != -EAGAIN || get_index_ptr(current_context))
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

    return test_interface_cache();
}
