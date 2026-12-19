#!/usr/bin/env bash
# Builds or removes N3's network as root: the main node on a public address, and two machines each behind a NAT that lets in only what was asked for.
set -euo pipefail

NAMESPACES=(n3-main n3-wan n3-natx n3-naty n3-x n3-y)

link() {
    ip link add "$2" netns "$1" type veth peer name "$4" netns "$3"
    ip -n "$1" addr add "$5" dev "$2"
    ip -n "$3" addr add "$6" dev "$4"
    ip -n "$1" link set "$2" up
    ip -n "$3" link set "$4" up
}

nat() {
    local ns=$1 wan=$2 gateway=$3
    ip netns exec "$ns" sysctl -qw net.ipv4.ip_forward=1
    ip -n "$ns" route add default via "$gateway"
    ip netns exec "$ns" iptables -t nat -A POSTROUTING -o "$wan" -j MASQUERADE
    ip netns exec "$ns" iptables -A FORWARD -i "$wan" -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT
    ip netns exec "$ns" iptables -A FORWARD -i "$wan" -j DROP
    ip netns exec "$ns" iptables -A INPUT -i "$wan" -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT
    ip netns exec "$ns" iptables -A INPUT -i "$wan" -j DROP
}

up() {
    for ns in "${NAMESPACES[@]}"; do
        ip netns add "$ns"
        ip -n "$ns" link set lo up
    done
    link n3-wan wan-main n3-main main-wan 203.0.113.1/24 203.0.113.2/24
    link n3-wan wan-natx n3-natx natx-wan 198.51.100.1/24 198.51.100.2/24
    link n3-wan wan-naty n3-naty naty-wan 192.0.2.1/24 192.0.2.2/24
    link n3-natx natx-lan n3-x x-lan 10.0.1.1/24 10.0.1.2/24
    link n3-naty naty-lan n3-y y-lan 10.0.2.1/24 10.0.2.2/24
    ip netns exec n3-wan sysctl -qw net.ipv4.ip_forward=1
    ip -n n3-main route add default via 203.0.113.1
    ip -n n3-x route add default via 10.0.1.1
    ip -n n3-y route add default via 10.0.2.1
    nat n3-natx natx-wan 198.51.100.1
    nat n3-naty naty-wan 192.0.2.1
}

down() {
    for ns in "${NAMESPACES[@]}"; do ip netns del "$ns" 2>/dev/null || true; done
}

case "${1:-}" in
    up) down; up ;;
    down) down ;;
    *) echo "usage: $0 up|down" >&2; exit 2 ;;
esac
