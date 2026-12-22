AM_CXXFLAGS = $(SAIINC) -I$(top_srcdir)/meta -I$(top_srcdir)/vslib -I$(top_srcdir)/lib -I/usr/include/libnl3

bin_PROGRAMS = tests

LDADD_GTEST = -L/usr/src/gtest -lgtest -lgtest_main

tests_SOURCES = main.cpp \
				TestBuffer.cpp \
				TestContextConfigContainer.cpp \
				TestCorePortIndexMap.cpp \
				TestCorePortIndexMapContainer.cpp \
				TestCorePortIndexMapFileParser.cpp \
				TestEventPayloadNetLinkMsg.cpp \
				TestEventPayloadPacket.cpp \
				TestEventPayloadPlatformEvent.cpp \
				TestEventQueue.cpp \
				TestFdbInfo.cpp \
				TestSaiAttrWrap.cpp \
				TestLaneMap.cpp \
				TestLaneMapContainer.cpp \
				TestLaneMapFileParser.cpp \
				TestPortConfigFileParser.cpp \
				TestMACsecAttr.cpp \
				TestMACsecEgressFilter.cpp \
				TestMACsecForwarder.cpp \
				TestMACsecIngressFilter.cpp \
				TestMACsecFilterStateGuard.cpp \
				TestNetMsgRegistrar.cpp \
				TestRealObjectIdManager.cpp \
				TestResourceLimiter.cpp \
				TestResourceLimiterContainer.cpp \
				TestResourceLimiterParser.cpp \
				TestSaiUnittests.cpp \
				TestSelectableFd.cpp \
				TestSignal.cpp \
				TestSwitchConfigContainer.cpp \
				TestTrafficForwarder.cpp \
				TestHostInterfaceInfo.cpp \
				TestTrafficFilterPipes.cpp \
				TestSwitchConfig.cpp \
				TestSwitchContainer.cpp \
				TestSwitch.cpp \
				TestSwitchMLNX2700.cpp \
				TestSwitchMicas48CON2SFP.cpp \
				TestSwitchNokiaVS.cpp \
				TestSwitchNvdaMBF2H536C.cpp \
				TestSwitchBCM56971B0.cpp \
				TestSwitchBCM56850.cpp \
				TestSwitchBCM81724.cpp \
				TestSwitchStateBaseMACsec.cpp \
				TestMACsecManager.cpp \
				TestSwitchStateBase.cpp \
				TestSai.cpp \
				TestVirtualSwitchSaiInterface.cpp \
				TestTAM.cpp

if USE_VPP
tests_SOURCES += TestSwitchVpp.cpp TestSwitchVppRif.cpp TestVppInterfaceRegistry.cpp \
				TestVppTransaction.cpp \
				TestSwitchVppRoute.cpp \
				TestSwitchVppSRv6.cpp \
				TestSwitchVppPbh.cpp \
				TestSwitchVppTrim.cpp \
				TestSwitchVppSflow.cpp \
				TestSwitchVppFdb.cpp \
				TestSwitchVppIpIp.cpp \
				TestSwitchVppMpls.cpp \
				MockVppXlate.cpp MockVppXlate.h \
				TestSwitchVppAclRules.cpp TestVppAclInheritance.cpp \
				SwitchVppAclTest.h TestSwitchVppAcl.cpp TestSwitchVppAclFeatures.cpp \
				SwitchVppTestHarness.cpp SwitchVppTestHarness.h TestSwitchVppNat.cpp \
				TestSwitchVppNbr.cpp TestSwitchVppDebugCounter.cpp TestSwitchVppMirror.cpp \
				TestSwitchVppBfd.cpp TestSwitchVppMACsec.cpp
VPP_TEST_WRAPS = vpp_sonic_ext_feature_get vpp_sonic_ext_copp_neighbor_miss_bind \
				vpp_sonic_ext_copp_dhcp_bind vpp_iface_loopback_set_action \
				vpp_sonic_ext_tunnel_encap_ttl_set \
				vpp_sonic_ext_subnet_decap_supported vpp_sonic_ext_subnet_decap_add_del \
				vpp_ipip_tunnel_add vpp_ipip_tunnel_del vpp_get_swif_name vpp_sw_interface_find_by_ip \
				vpp_my_sid_entry_add_del vpp_sidlist_add vpp_sidlist_del \
				vpp_sr_steer_add_del vpp_sr_set_encap_source \
				sw_interface_set_unnumbered \
				ip_route_add_del_get_stats vpp_route_stats_query vpp_route_stats_dump_all \
				vpp_intf_stats_query create_bvi_interface delete_bvi_interface \
				create_sub_interface create_vlan_sub_interface delete_sub_interface configure_lcp_interface \
				l2fib_add_del l2fib_flush_all l2fib_flush_int l2fib_flush_bd \
				l2fib_add_del_by_index vpp_vxlan_tunnel_add_del \
				set_sw_interface_l2_bridge_by_index set_sw_interface_l2_bridge_shg_by_index \
				set_l2_interface_flags_by_index \
				sw_interface_set_mac_by_index interface_ip_address_add_del \
				ip6_nbr_add_del \
				set_sw_interface_l2_bridge interface_set_state refresh_interfaces_list \
				vpp_set_mac_event_cb vpp_l2fib_dump vpp_bfd_session_dump vpp_ip_flow_hash_set set_interface_vrf \
				bfd_udp_add bfd_udp_del bfd_udp_set_tos \
				get_interface_vrf ip_vrf_add ip_vrf_del interface_ip_address_del_all \
				init_vpp_client vpp_wait_for_events vpp_drain_events vpp_sync_for_events vpp_ev_dequeue \
				interface_set_promiscuous set_l2_interface_vlan_tag_rewrite set_bridge_domain_flags \
				sw_interface_set_ip_directed_broadcast ip4_nbr_add_del \
				sw_interface_ip6_enable_disable sw_interface_set_mac \
				bridge_domain_get_member_count vpp_bridge_domain_add_del vpp_bridge_domain_set_mac_age \
				vpp_get_swif_idx_by_name vpp_add_node_next vpp_lcp_ethertype_enable \
				vpp_sonic_ext_copp_ifout_bind \
				vpp_classify_set_interface_l2_tables \
				vpp_classify_set_interface_l2_tables_by_index \
				vpp_classify_table_create vpp_classify_table_delete \
				vpp_classify_session_add vpp_classify_session_del \
				ip_route_add_del ip6_mroute_local_add_del vpp_sonic_ext_copp_ip2me_addr_add_del \
				sw_interface_set_mtu sw_interface_set_mtu_all get_interface_state interface_get_state \
				sw_interface_set_mpls_enable get_interface_mpls_enabled mpls_table_add_del mpls_route_add_del \
				vpp_sonic_ext_trim_global_set vpp_sonic_ext_trim_queue_set \
				vpp_sonic_ext_trim_dscp_map_set \
				vpp_pbh_profile_add_del vpp_pbh_table_add_replace vpp_pbh_table_del \
				vpp_pbh_interface_attach_detach vpp_rule_stats_query \
				vpp_acl_interface_set_acl_list vpp_acl_interface_get_acl_list \
				vpp_acl_add_replace vpp_acl_del \
				vpp_sonic_ext_ip2me_enable_disable vpp_sonic_ext_egress_mirror_enable_disable \
				vpp_nat44_ed_supported vpp_nat44_ed_enable_disable \
				vpp_nat44_forwarding_enable_disable vpp_nat44_ed_output_interface_add_del \
				vpp_nat44_static_mapping_add_del vpp_nat44_user_sessions_dump \
				vpp_sflow_drop_monitoring_set vpp_sflow_drop_policer_set vpp_drop_reason_stats_dump \
				sw_interface_feature_enable_disable \
				vpp_span_enable_disable vpp_gre_tunnel_add_del \
				vpp_sonic_ext_mirror_encap_fixup_enable_disable \
				interface_set_state_by_index get_sw_if_idx \
				vpp_macsec_port_add_del vpp_macsec_sc_add_del \
				vpp_macsec_sc_set_encoding_an vpp_macsec_sa_add_del \
				vpp_macsec_sa_set_xpn vpp_macsec_sa_get_stats vpp_macsec_sa_clear_stats
tests_LDFLAGS = $(foreach symbol,$(VPP_TEST_WRAPS),-Wl,--wrap=$(symbol))

check_PROGRAMS = sai_vpp_xlate_tests
sai_vpp_xlate_tests_SOURCES = TestSaiVppXlate.c
sai_vpp_xlate_tests_CFLAGS = $(SAIINC) -I$(top_srcdir)/lib -I/usr/include/vpp_plugins \
							-ffunction-sections -fdata-sections
# Mock the API socket and inspect the locks at each real cache mutation.
sai_vpp_xlate_tests_LDFLAGS = -Wl,--gc-sections \
							-Wl,--wrap=_hash_set3 -Wl,--wrap=_hash_unset \
							-Wl,--wrap=vl_socket_client_msg_alloc \
							-Wl,--wrap=vl_socket_client_write -Wl,--wrap=vl_socket_client_read
sai_vpp_xlate_tests_LDADD = $(VPP_LIBS) -lpthread
endif

tests_CXXFLAGS = $(DBGFLAGS) $(AM_CXXFLAGS) $(CXXFLAGS_COMMON) -fno-access-control
tests_LDADD = $(LDADD_GTEST) $(top_srcdir)/vslib/libSaiVS.a -lhiredis -lswsscommon -lnl-genl-3 -lnl-nf-3 -lnl-route-3 -lnl-3 \
			  -lpthread -L$(top_srcdir)/meta/.libs -lsaimetadata -lsaimeta -lzmq $(CODE_COVERAGE_LIBS) $(VPP_LIBS)

TESTS = tests

if USE_VPP
# Exercise the real SwitchVpp object store and setters without a VPP daemon.
# Keep these boundary mocks in a separate executable from the other VS tests.
bin_PROGRAMS += vpp_acl_binding_tests
vpp_acl_binding_tests_SOURCES = main.cpp TestSwitchVppAclBinding.cpp
vpp_acl_binding_tests_CXXFLAGS = $(tests_CXXFLAGS)
vpp_acl_binding_tests_LDADD = $(tests_LDADD)
vpp_acl_binding_tests_LDFLAGS = \
	-Wl,--wrap=_ZN5saivs9SwitchVpp17vpp_dp_initializeEv \
	-Wl,--wrap=vpp_set_mac_event_cb \
	-Wl,--wrap=vpp_acl_add_replace \
	-Wl,--wrap=vpp_acl_interface_bind \
	-Wl,--wrap=vpp_acl_interface_unbind \
	-Wl,--wrap=vpp_acl_interface_set_acl_list \
	-Wl,--wrap=vpp_acl_interface_get_acl_list \
	-Wl,--wrap=vpp_tunterm_acl_interface_add_del \
	-Wl,--wrap=vpp_pbh_interface_attach_detach \
	-Wl,--wrap=vpp_sonic_ext_feature_get
TESTS += vpp_acl_binding_tests
TESTS += sai_vpp_xlate_tests
endif
