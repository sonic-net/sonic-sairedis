/* Exercise private reply handlers without opening a live VPP API socket. */
#undef NDEBUG
#include "../../vslib/vpp/vppxlate/SaiVppXlate.c"

static void *request_message;
static int request_bytes;
static u8 route_request[1024];
static int reply_status;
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
    request_bytes = nbytes;
    assert(request_message != NULL);
    return request_message;
}

int __wrap_vl_socket_client_write(void)
{
    return 0;
}

int __wrap_vl_socket_client_read(int wait)
{
    uint16_t msg_id = 0;
    assert(request_message != NULL);
    assert(request_bytes >= (int)sizeof(msg_id));
    memcpy(&msg_id, request_message, sizeof(msg_id));
    msg_id = ntohs(msg_id);
    if (msg_id == VL_API_IP_ROUTE_ADD_DEL + ip_msg_id_base) {
        assert(request_bytes >= (int)sizeof(vl_api_ip_route_add_del_t));
        assert(request_bytes <= (int)sizeof(route_request));
        memcpy(route_request, request_message, (size_t)request_bytes);
        const vl_api_ip_route_add_del_t *route_req = request_message;
        vl_api_ip_route_add_del_reply_t reply = {0};
        reply.context = route_req->context;
        reply.stats_index = htonl(7);
        vl_api_ip_route_add_del_reply_t_handler(&reply);
    } else if (msg_id == VL_API_CREATE_SUBIF) {
        const vl_api_create_subif_t *subif_req = request_message;
        vl_api_create_subif_reply_t reply = {0};
        reply.context = subif_req->context;
        reply.retval = htonl((uint32_t)reply_status);
        reply.sw_if_index = htonl(139);
        vl_api_create_subif_reply_t_handler(&reply);
    } else {
        assert(msg_id == VL_API_DELETE_SUBIF);
        vl_api_delete_subif_reply_t reply = {0};
        reply.retval = htonl((uint32_t)reply_status);
        vl_api_delete_subif_reply_t_handler(&reply);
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

static void set_address(vpp_ip_addr_t *addr, int family, const char *text)
{
    addr->sa_family = family;
    if (family == AF_INET)
        assert(inet_pton(AF_INET, text, &addr->addr.ip4.sin_addr) == 1);
    else
        assert(inet_pton(AF_INET6, text, &addr->addr.ip6.sin6_addr) == 1);
}

/*
 * A table lookup path carries no interface and no next hop address, only the
 * table to look the packet up in again; VPP builds an ip4/ip6-lookup-in-table
 * path from that. A normal path next to it keeps table 0.
 */
static int test_table_lookup_route(int family, const char *prefix, const char *next_hop)
{
    memset(route_request, 0, sizeof(route_request));
    socket_client_main_t socket = {0};
    socket.socket_enable = 1;
    vat_main.socket_client_main = &socket;
    /* Keep IP message ids clear of the interface ones the read stub also answers. */
    ip_msg_id_base = 1000;

    vpp_ip_route_t *route = calloc(1, sizeof(*route) + 2 * sizeof(vpp_ip_nexthop_t));
    assert(route != NULL);
    set_address(&route->prefix_addr, family, prefix);
    route->prefix_len = family == AF_INET ? 24 : 64;
    route->vrf_id = 5;
    route->nexthop_cnt = 2;

    vpp_ip_nexthop_t *lookup = &route->nexthop[0];
    set_address(&lookup->addr, family, next_hop);
    lookup->sw_if_index = 9;
    lookup->type = VPP_NEXTHOP_TABLE_LOOKUP;
    lookup->nh_table_id = 12;
    lookup->weight = 1;

    vpp_ip_nexthop_t *normal = &route->nexthop[1];
    set_address(&normal->addr, family, next_hop);
    normal->sw_if_index = 3;
    normal->type = VPP_NEXTHOP_NORMAL;
    normal->nh_table_id = 12;
    normal->weight = 1;

    uint32_t stats_index = 0;
    int rc = ip_route_add_del_get_stats(route, true, &stats_index);
    free(route);
    vec_free(socket.socket_tx_buffer);
    vat_main.socket_client_main = NULL;
    ip_msg_id_base = 0;
    if (rc || stats_index != 7)
        return 20;

    vl_api_ip_route_add_del_t *mp = (vl_api_ip_route_add_del_t *)route_request;
    vl_api_fib_path_t *paths = mp->route.paths;
    const u32 proto = family == AF_INET ? FIB_API_PATH_NH_PROTO_IP4 : FIB_API_PATH_NH_PROTO_IP6;
    vl_api_address_union_t zero = {0};

    if (!mp->is_add || mp->route.n_paths != 2 || ntohl(mp->route.table_id) != 5)
        return 21;
    if (ntohl(paths[0].type) != FIB_API_PATH_TYPE_NORMAL ||
        ntohl(paths[0].sw_if_index) != (u32)~0 ||
        memcmp(&paths[0].nh.address, &zero, sizeof(zero)) ||
        ntohl(paths[0].proto) != proto ||
        ntohl(paths[0].table_id) != 12)
        return 22;
    if (ntohl(paths[1].type) != FIB_API_PATH_TYPE_NORMAL ||
        ntohl(paths[1].sw_if_index) != 3 ||
        !memcmp(&paths[1].nh.address, &zero, sizeof(zero)) ||
        ntohl(paths[1].proto) != proto ||
        paths[1].table_id != 0)
        return 23;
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

    int rc = test_subinterface_cache();
    if (rc)
        return rc;
    rc = test_table_lookup_route(AF_INET, "203.0.113.0", "192.0.2.1");
    if (rc)
        return rc;
    return test_table_lookup_route(AF_INET6, "2001:db8:44::", "2001:db8::1");
}
