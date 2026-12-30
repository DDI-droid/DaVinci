#!/usr/bin/env bash
# Builds, restarts or removes, as root, a home behind a real router, miniupnpd: the main node and an iPad in it, and the place outside where the iPad goes.
set -euo pipefail

NAMESPACES=(far-router far-node far-home far-away)
FILES=/run/far-router
OUTSIDE=${WAN:-11.7.0.1} # Miniupnpd maps nothing on an address that is private or meant for documentation.
TRANSLATED=64:ff9b::b07:1 # 11.7.0.1 as an IPv6-only network names it.

link() {
    ip link add "$2" netns "$1" type veth peer name net netns "$3"
    ip -n "$3" addr add "$4" dev net
    ip -n "$3" addr add "$5" dev net
    ip -n "$1" link set "$2" up
    ip -n "$3" link set net up
    ip -n "$3" route add default via "$6" dev net
    ip -n "$3" -6 route add default via "$7" dev net
}

# Lets everything out, and in only what belongs to that or was mapped; the home's own traffic to the address outside it turns round, as many routers do.
rules() {
    ip netns exec far-router nft -f - <<RULES
flush ruleset
table inet filter {
    chain miniupnpd { }
    chain prerouting_miniupnpd { }
    chain postrouting_miniupnpd { }
    # Nothing outside carries a home's own addresses. At home it counts who asks for a port, and who looks for a router that speaks UPnP.
    chain arriving {
        type filter hook prerouting priority -300;
        iifname "wan" ip daddr 10.0.0.0/8 drop
        iifname "lan" udp dport 5351 counter
        iifname "lan" udp dport 1900 counter
        $([ "${PCP:-yes}" = yes ] || echo 'meta nfproto ipv6 udp dport 5351 drop')
    }
    chain input {
        type filter hook input priority 0;
        iifname "wan" meta l4proto udp drop
    }
    chain forward {
        type filter hook forward priority 0; policy drop;
        ct state established,related accept
        iifname "lan" accept
        iifname "wan" ip6 daddr $TRANSLATED accept
        $([ "${FORWARDS:-no}" = no ] || echo 'iifname "wan" ip daddr 10.7.0.2 udp dport 7700-7701 accept')
        jump miniupnpd
    }
    chain prerouting {
        type nat hook prerouting priority -100;
        jump prerouting_miniupnpd
        iifname "lan" ip daddr $OUTSIDE meta l4proto udp dnat ip to 10.7.0.2
        $([ "${FORWARDS:-no}" = no ] || echo "iifname \"wan\" ip daddr $OUTSIDE udp dport 7700-7701 dnat ip to 10.7.0.2")
    }
    chain postrouting {
        type nat hook postrouting priority 100;
        jump postrouting_miniupnpd
        oifname "wan" ip saddr 10.7.0.0/24 masquerade
        iifname "lan" oifname "lan" ct status dnat masquerade
    }
}
RULES
}

# PCP=no leaves the router with UPnP only, which SECURE=no lets a machine ask for another too, MAPS=no with neither, and FORWARDS=yes with two ports forwarded by hand; LEASE is the most seconds it gives a port away for, and WAN its IPv4 address outside.
settings() {
    cat <<CONF
ext_ifname=wan
listening_ip=lan
enable_pcp_pmp=${PCP:-yes}
enable_upnp=yes
system_uptime=no
secure_mode=${SECURE:-yes}
uuid=5b7b0e3e-6d4c-4c43-9d51-0f1d2f3a4b5c
min_lifetime=1
max_lifetime=${LEASE:-86400}
CONF
}

start() { [ "${MAPS:-yes}" = no ] || ip netns exec far-router miniupnpd -f "$FILES/conf" -P "$FILES/pid"; }

# One kind of address outside, so what comes in shows which way it took: IPv4, or with AWAY=6 IPv6, or with AWAY=translated IPv6 that leads to a home with IPv4 only.
place_outside() {
    if [ "$1" = 4 ]; then
        ip -n far-away addr del 2001:db8:11::2/64 dev net
        return
    fi
    ip -n far-away addr del "${OUTSIDE%.*}.2/24" dev net
    [ "$1" = translated ] || return 0
    # What the network translates leads to the main node, which names neither this address nor any other of IPv6.
    ip -n far-node addr del 2001:db8:7::2/64 dev net
    ip -n far-node addr add fe80::2/64 dev net
    ip -n far-node addr add "$TRANSLATED" dev lo
    ip -n far-router -6 route add "$TRANSLATED" via fe80::2 dev lan
}

stop() {
    [ -f "$FILES/pid" ] || return 0
    local pid
    pid=$(cat "$FILES/pid")
    kill "$pid" 2>/dev/null || true
    kill -CONT "$pid" 2>/dev/null || true
    while kill -0 "$pid" 2>/dev/null; do sleep 0.05; done
    rm -f "$FILES/pid"
}

up() {
    mkdir -p "$FILES"
    settings > "$FILES/conf"
    for ns in "${NAMESPACES[@]}"; do
        ip netns add "$ns"
        ip netns exec "$ns" sysctl -qw net.ipv6.conf.all.accept_dad=0 net.ipv6.conf.default.accept_dad=0
        ip -n "$ns" link set lo up
    done
    ip netns exec far-router sysctl -qw net.ipv4.ip_forward=1 net.ipv6.conf.all.forwarding=1
    ip -n far-router link add lan type bridge
    ip -n far-router link set lan up
    ip -n far-router addr add 10.7.0.1/24 dev lan
    ip -n far-router addr add fe80::1/64 dev lan
    ip -n far-router addr add 2001:db8:7::1/64 dev lan
    link far-router node far-node 10.7.0.2/24 2001:db8:7::2/64 10.7.0.1 fe80::1
    link far-router home far-home 10.7.0.3/24 2001:db8:7::3/64 10.7.0.1 fe80::1
    ip -n far-router link add wan type bridge
    ip -n far-router link set wan up
    link far-router away far-away "${OUTSIDE%.*}.2/24" 2001:db8:11::2/64 "$OUTSIDE" 2001:db8:11::1
    ip -n far-router link set away master wan
    ip -n far-router link set node master lan
    ip -n far-router link set home master lan
    ip -n far-router addr add "$OUTSIDE/24" dev wan
    ip -n far-router addr add 2001:db8:11::1/64 dev wan
    place_outside "${AWAY:-4}"
    rules
    start
}

# The iPad's machine in the home goes to another network with everything on it running: carry <the router's side there> <address> <router>
carry() {
    ip -n far-router link set home master "$1"
    ip -n far-home addr flush dev net scope global
    ip -n far-home addr add "$2/24" dev net
    ip -n far-home route add default via "$3" dev net
}

# The way home through the router is the quicker one: the main node's direct answers take 5 ms longer.
detour() {
    local tc="ip netns exec far-node tc"
    $tc qdisc add dev net root handle 1: prio bands 3 priomap 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0
    $tc qdisc add dev net parent 1:3 netem delay 5ms
    $tc filter add dev net parent 1: protocol ip prio 1 u32 match ip dst 10.7.0.1/32 flowid 1:1
    $tc filter add dev net parent 1: protocol ip prio 2 u32 match ip dst 10.7.0.0/24 flowid 1:3
}

# A cable of their own between the main node's machine and the iPad's, two links in one, so twice as fast as their cards at home.
fast_cable() {
    local at n
    for at in node:1 home:2; do
        ip -n "far-${at%:*}" link add fast type bond mode balance-rr miimon 50
        ip -n "far-${at%:*}" addr add "10.9.0.${at#*:}/24" dev fast
    done
    for n in 1 2; do
        ip link add "fast$n" netns far-node type veth peer name "fast$n" netns far-home
        ip -n far-node link set "fast$n" master fast
        ip -n far-home link set "fast$n" master fast
    done
    ip -n far-node link set fast up
    ip -n far-home link set fast up
}

# Its links at the main node's end, up or down.
cable_is() {
    ip -n far-node link set fast1 "$1"
    ip -n far-node link set fast2 "$1"
}

down() {
    stop
    for ns in "${NAMESPACES[@]}"; do ip netns del "$ns" 2>/dev/null || true; done
    rm -rf "$FILES"
}

case "${1:-}" in
    up) down; up ;;
    down) down ;;
    # As after a power cut: it has forgotten every port.
    restart) stop; rules; start ;;
    # It goes on sending every port where it did, and answers no one who asks.
    silence) kill -STOP "$(cat "$FILES/pid")" ;;
    leave) carry wan "${OUTSIDE%.*}.3" "$OUTSIDE" ;;
    return) carry lan 10.7.0.3 10.7.0.1 ;;
    # At home it gets another address.
    renew) carry lan 10.7.0.4 10.7.0.1 ;;
    detour) detour ;;
    plug) if ip -n far-node link show fast > /dev/null 2>&1; then cable_is up; else fast_cable; fi ;;
    unplug) cable_is down ;;
    # The iPad's machine loses its network at home and has it back.
    cut) ip -n far-router link set home down ;;
    mend) ip -n far-router link set home up ;;
    *) echo "usage: $0 up|down|restart|silence|leave|return|renew|detour|plug|unplug|cut|mend" >&2; exit 2 ;;
esac
