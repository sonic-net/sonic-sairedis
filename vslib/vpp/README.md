This directory source code is merged here from
https://github.com/sonic-net/sonic-platform-vpp/tree/main/saivpp/src and is
UNCHECKED for ay bugs or completeness

TODO for future is to gradually bring it back to vslib/ directory
with slow refactoring to standard

## Route updates

A forwarding IPv4 or IPv6 route that moves to another next hop or ECMP next
hop group gets its VPP paths replaced in one step (an add with
`is_multipath=0`), without withdrawing the route first, and keeps its VPP
counters. This keeps prefix-route dual-ToR mux switching hitless, including
when the neighbor has `NO_HOST_ROUTE`, and keeps an ECMP route such as the
default route forwarding while it loses next hops. A failed replacement
leaves the committed route and its statistics index intact. A set that
changes neither the packet action nor a forwarding route's next hop, like the
`PACKET_ACTION=FORWARD` orchagent sets before each default route next hop
change, leaves VPP alone. Packet action changes still delete the route and
add it again.

The VPP-enabled unit tests cover these updates:

```bash
./unittest/vslib/tests --gtest_filter='*SwitchVppRouteTest*'
```
