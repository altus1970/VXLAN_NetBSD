NetBSD if_vxlan Kernel Module & vxlanctl

A NetBSD VXLAN (RFC 7348) kernel module (if_vxlan.kmod) and userland configuration utility (vxlanctl) supporting IPv4 and IPv6 underlays, Layer 2 bridging via bridge(4), 802.1Q VLAN trunking via vlan(4), and encrypted transport over WireGuard (wg(4)).

Overview & Architecture

Interface Attachment: vxlanN interfaces attach via ether_ifattach(), allowing them to participate in bridge(4) domains or host vlan(4) subinterfaces just like standard Ethernet interfaces.

Underlay Socket Handling: Each vxlanN instance binds sc_src:sc_port (default UDP port 4789). vxlan_sock_open() automatically selects AF_INET or AF_INET6 based on the underlay addresses passed to vxlanctl.

One VNI per Interface: Because each vxlanN binds its own socket on sc_src:sc_port, two vxlanN interfaces on the same host cannot share the same local IP and UDP port 4789 simultaneously (a second interface requires an alternate port, such as 4790, via vxlanctl).

802.1Q Pass-Through: vxlan_encap() and vxlan_work() pass inner Ethernet frames straight through without rejecting ETHERTYPE_VLAN (0x8100). Because if_vxlan does not set IFCAP_VLAN_HWTAGGING, NetBSD's vlan(4) inserts and strips the 4-byte 0x8100 header directly in the mbuf before handing frames to vxlan_start().

Packet Validation: vxlan_work() and vxlan_peer_matches() validate that incoming outer UDP packets match sc_dst, have the RFC 7348 I flag set, have reserved bits zeroed, and match sc_vni.

How This Maps to Commercial VXLAN Models

Design

VNIs on the Wire

Inner 802.1Q Tag

MAC Table Separation

NetBSD if_vxlan Support

VLAN-based (1:1)

One VNI per VLAN

Stripped by default

One table per VLAN/VNI

One vxlanN per VNI (requires distinct UDP ports per interface on the same IP)

VLAN bundle (N:1)

One shared VNI

Preserved inside VXLAN

One shared table

Supported now by stacking vlan(4) or bridging a trunk port onto vxlan0

VLAN-aware bundle

One VNI per VLAN

Stripped in data plane

Separate table per VLAN

Requires shared UDP 4789 VNI demuxing

Practical Use Cases

1. NetBSD-to-OpenBSD LAN Layer 2 Link (IPv4 Underlay)

Point NetBSD (10.10.0.247) at OpenBSD 8.0 (<OPENBSD_IP>) using VNI 5:

NetBSD (10.10.0.247):

./vxlanctl vxlan0 10.10.0.247 <OPENBSD_IP> 5
ifconfig vxlan0 10.1.1.2/24 up


OpenBSD 8.0 (<OPENBSD_IP>):

ifconfig vxlan0 create
ifconfig vxlan0 tunnel <OPENBSD_IP> 10.10.0.247 vnetid 5 mtu 1450
ifconfig vxlan0 10.1.1.1/24 up


2. IPv6 Underlay Carrying IPv4 Overlay Traffic

Pass two IPv6 underlay addresses to vxlanctl. vxlan_sock_open() automatically opens an AF_INET6 UDP socket and lowers if_mtu to 1430:

./vxlanctl vxlan0 2001:db8::247 2001:db8::246 5
ifconfig vxlan0 10.1.1.2/24 up


3. Bridging a VLAN Segment Across a Layer 3 Hop

Because vxlan0 attaches via ether_ifattach(), you can add it directly to a bridge(4) interface on each NetBSD host to extend a VLAN across routers without Layer 2 adjacency:

ifconfig bridge0 create
brconfig bridge0 add vlan20 add vxlan0 up


4. Trunking Multiple 802.1Q VLANs Inside One VNI

You can carry multiple 802.1Q-tagged VLANs inside a single VNI (5) with no code changes by leaving vxlan0 unnumbered as a pure Layer 2 trunk and stacking vlan(4) subinterfaces on top.

Host A (10.10.0.247):

# 1. Bring up vxlan0 as an unnumbered L2 trunk on VNI 5
ifconfig vxlan0 create
./vxlanctl vxlan0 10.10.0.247 10.10.0.246 5
ifconfig vxlan0 mtu 1450 up

# 2. Stack VLAN 100 and VLAN 200 (MTU 1446 accounts for the 4-byte 0x8100 tag)
ifconfig vlan100 create
ifconfig vlan100 vlan 100 vlanif vxlan0
ifconfig vlan100 mtu 1446 inet 10.100.1.2/24 up

ifconfig vlan200 create
ifconfig vlan200 vlan 200 vlanif vxlan0
ifconfig vlan200 mtu 1446 inet 10.200.1.2/24 up


Host B (10.10.0.246):

ifconfig vxlan0 create
./vxlanctl vxlan0 10.10.0.246 10.10.0.247 5
ifconfig vxlan0 mtu 1450 up

ifconfig vlan100 create
ifconfig vlan100 vlan 100 vlanif vxlan0
ifconfig vlan100 mtu 1446 inet 10.100.1.1/24 up

ifconfig vlan200 create
ifconfig vlan200 vlan 200 vlanif vxlan0
ifconfig vlan200 mtu 1446 inet 10.200.1.1/24 up


Verify both VLANs inside VNI 5:

ping -c 3 10.100.1.1
ping -c 3 10.200.1.1
tcpdump -eni vlan10 -c 6 udp port 4789


Notes:

On an IPv6 underlay (vxlan0 MTU 1430), set the inner vlan(4) subinterfaces to MTU 1426.

OpenBSD 8.0 uses parent vxlan0 vnetid 100 for vlan(4), though OpenBSD's vxlan(4) may filter inner 0x8100 tags unless bridging/trunking is permitted. Between two NetBSD hosts running if_vxlan, both tags pass straight through.

5. Transparent L2 Pseudowire (re0 <-> bridge0 <-> vxlan0)

Bridging a physical NIC (re0) directly to vxlan0 on both NetBSD hosts carries all 0x8100 VLAN tags from the wire across VNI 5, acting like a Layer 2 pseudowire (similar to Q-in-Q, using the 24-bit VNI instead of an 0x88a8 S-TAG).

Leave both re0 and vxlan0 unnumbered, and keep the underlay IP on a separate interface (such as vlan10):

Host A (10.10.0.247):

ifconfig vxlan0 create
./vxlanctl vxlan0 10.10.0.247 10.10.0.246 5
ifconfig vxlan0 mtu 1450 up
ifconfig re0 up

ifconfig bridge0 create
brconfig bridge0 add re0 add vxlan0 up


Host B (10.10.0.246):

ifconfig vxlan0 create
./vxlanctl vxlan0 10.10.0.246 10.10.0.247 5
ifconfig vxlan0 mtu 1450 up
ifconfig re0 up

ifconfig bridge0 create
brconfig bridge0 add re0 add vxlan0 up


Operational Caveats:

MTU: On a standard 1500-byte underlay, hosts connected to re0 should use MTU 1450 (untagged) or 1446 (4-byte 0x8100 tagged). Full 1500-byte inner frames require jumbo frames on the underlay path (~1554 bytes for IPv4, ~1574 bytes for IPv6).

Loop Prevention: Never add the underlay interface (vlan10) into bridge0. If both re0 ports plug into the same physical switch fabric on the same VLANs, isolate those switch ports to prevent L2 loops.

Hardware VLAN Offload: If the bridged NIC has vlan-hwfilter or vlan-hwtagging enabled and strips incoming 0x8100 tags into mbuf metadata (M_VLANTAG), vxlan_encap() will not see the tag in the frame body. Disable VLAN hardware offload on the bridged port if tagged frames arrive untagged on the far side.

NIC Selection & Hardware Considerations

The choice of physical NIC matters most on the underlay interface carrying outer UDP port 4789 traffic, where jumbo frame support prevents fragmentation.

Attribute

wm(4) (Intel Gigabit)

tlp(4) (DEC Tulip 10/100)

fxp(4) (Intel i8255x 10/100)

Link Speed

1 Gb/s (and newer variants)

10 / 100 Mb/s

10 / 100 Mb/s

802.1Q +4-Byte Tag

Supported

Supported

Supported

Jumbo MTU (Underlay)

Supported on most chips (except e.g. i82542, i82081H, 82567V)

Not supported

Not supported

VLAN Tag Offload Quirk

Can strip 0x8100 to M_VLANTAG if enabled

Software (stays inline)

Software (stays inline)

Best Split: Use wm0 on the underlay (where 1 Gb/s and 1600/9000 jumbo MTU avoid outer fragmentation) and fxp0, tlp0, or re0 on the bridged inner port.

Using wm0 as a Bridged Inner Port: Disable vlan-hwtagging and vlan-hwfilter (check ifconfig wm0) so 0x8100 tags remain inline inside the Ethernet frame.

Security & VXLAN Over WireGuard (wg0)

Leaving re0, vxlan0, and bridge0 unnumbered (and disabling IPv6 link-local auto-configuration) isolates the NetBSD host's IP stack from the bridged tenant LAN. However, raw VXLAN provides no encryption or cryptographic authentication—on a shared or campus network, UDP port 4789 carries cleartext Ethernet frames and is vulnerable to on-path outer IP spoofing and forwarded L2 control-plane traffic (STP BPDUs, LLDP, CDP, broadcast storms).

Wrapping VXLAN inside WireGuard (wg0) encrypts and authenticates all outer UDP 4789 traffic while keeping the bridged segment transparent. (This also works when pairing NetBSD with a remote OpenBSD 8.0 wg0 host.)

1. Configure wg0 on Both NetBSD Hosts

Generate keys on each host:

umask 077
wg-keygen > /etc/wg0.key
wg-keygen --pub < /etc/wg0.key > /etc/wg0.pub


Exchange public keys and bring up wg0 on UDP port 51820:

Box A (10.10.0.247):

ifconfig wg0 create 192.168.99.1/30
wgconfig wg0 set private-key /etc/wg0.key
wgconfig wg0 set listen-port 51820
wgconfig wg0 add peer boxB <BOX_B_PUBKEY> \
    --endpoint=10.10.0.246:51820 \
    --allowed-ips=192.168.99.2/32
ifconfig wg0 mtu 1420 up


Box B (10.10.0.246):

ifconfig wg0 create 192.168.99.2/30
wgconfig wg0 set private-key /etc/wg0.key
wgconfig wg0 set listen-port 51820
wgconfig wg0 add peer boxA <BOX_A_PUBKEY> \
    --endpoint=10.10.0.247:51820 \
    --allowed-ips=192.168.99.1/32
ifconfig wg0 mtu 1420 up


Verify the tunnel with ping -c 3 192.168.99.2 from Box A before starting VXLAN.

2. Bind vxlan0 to wg0 and Bridge re0

Disable automatic IPv6 link-local addresses so the transport host does not announce an fe80:: address onto the tenant switches:

Box A:

sysctl -w net.inet6.ip6.auto_linklocal=0

ifconfig vxlan0 create
./vxlanctl vxlan0 192.168.99.1 192.168.99.2 5
ifconfig vxlan0 mtu 1370 up
ifconfig re0 up

ifconfig bridge0 create
brconfig bridge0 add re0 add vxlan0 up


Box B:

sysctl -w net.inet6.ip6.auto_linklocal=0

ifconfig vxlan0 create
./vxlanctl vxlan0 192.168.99.2 192.168.99.1 5
ifconfig vxlan0 mtu 1370 up
ifconfig re0 up

ifconfig bridge0 create
brconfig bridge0 add re0 add vxlan0 up


WireGuard + VXLAN MTU Budget

Standard 1500-byte underlay: WireGuard over IPv4 adds 80 bytes (wg0 MTU 1420), and if_vxlan adds 50 bytes (20 IPv4 + 8 UDP + 8 VXLAN + 14 inner Ethernet), leaving 1370 bytes for untagged payloads or 1366 bytes for 0x8100-tagged frames.

Jumbo underlay (1600+ bytes): Bump wg0 to 1520 and vxlan0 to 1470 (or 1504 on a 1634+ byte underlay) to carry full 1500-byte tagged frames without fragmentation.

Firewalling: Because vxlanctl binds 192.168.99.1 / 192.168.99.2, the campus wire only sees encrypted WireGuard traffic on UDP 51820. Use npf to restrict UDP 4789 strictly to wg0 (or to the two peer IPs if running unencrypted).

Persisting if_vxlan.kmod Across Reboots

Install if_vxlan.kmod into NetBSD's versioned module directory under /stand and enable boot-time loading via /etc/modules.conf (loaded by /etc/rc.d/modules before securelevel is raised):

MODDIR="/stand/$(uname -m)/$(uname -r)/modules/if_vxlan"
mkdir -p "$MODDIR"
install -m 0555 if_vxlan.kmod "$MODDIR/if_vxlan.kmod"

echo 'modules=YES' >> /etc/rc.conf
echo 'if_vxlan' >> /etc/modules.conf


Verify that modload(8) resolves the module by bare name before rebooting:

ifconfig vxlan0 destroy
modunload if_vxlan
modload if_vxlan
modstat if_vxlan


Upgrade Note: Because the module path includes $(uname -r), upgrading NetBSD to a new kernel release requires rebuilding if_vxlan.kmod against the new kernel headers and reinstalling it into the corresponding /stand/<machine>/<version>/modules/if_vxlan/ directory.

