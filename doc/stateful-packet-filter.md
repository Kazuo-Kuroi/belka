# Stateful Packet Filter

S-PF filters IPv4 and IPv6 traffic handled by Belka's IP stack. It covers
host traffic in both families and forwarded IPv4 traffic. TCP and UDP
state tracking is opt-in per rule. S-PF starts disabled at every boot.

## Check, load, and inspect a policy

Save a complete ruleset in a file such as `/etc/spf.conf`. Run these
commands on Belka. Loading, inspecting, and disabling the active policy
require root.

```sh
/sbin/spfctl check /etc/spf.conf
/sbin/spfctl load /etc/spf.conf
/sbin/spfctl status
```

`check` validates the file without applying it. For a remote host, use the
console for the first load so you can recover if the policy blocks your
session. To remove the active policy, run `/sbin/spfctl disable`.

A successful load replaces the policy for both address families at once.
It resets counters and carries states whose opening packets still pass
with `keep state`. A rejected load preserves the active policy and
its state. A saved file must be loaded again after boot.

`status` reports the fallback verdict count and the count for each rule.
Rule numbers follow the order of the `pass` and `block` lines. A stateful
reply counts against the rule that opened the state. Traffic that crosses
two hooks can contribute two verdicts.

## Rule syntax

The first directive is `default pass` or `default block`. Put optional
state settings next, then up to 1,024 rules. Put each directive on one
line. Blank lines and comments beginning with `#` are ignored.

```text
pass|block [in|out] [log] [quick] [on interface] [inet|inet6]
           [proto protocol] [from addresses [port ports]]
           [to addresses [port ports]] [icmp-type number] [fragment] [keep state]
```

Supply clauses in the order shown. The last matching rule wins, and
`quick` stops evaluation at that matching rule. The default action applies
when no rule matches, subject to the fragment rule below.

- `on lo0` covers traffic Belka sends to itself, including its own
  interface addresses. Both its outgoing and incoming hooks must pass.
- `on external` covers all physical and virtual network interfaces.
  Use a name such as `on vionet0` to match one interface. IPv4 takes its
  configured interface name. Name an IPv6 link with
  `netcfg name6 muxid interface` after linking it and before attaching
  or starting autoconfiguration. Forwarded IPv4 packets are checked
  against the incoming and outgoing interface names at their respective hooks.
- Use numeric addresses or CIDR prefixes, or `any`. Omit `inet` and
  `inet6` for a rule that can apply to both families. A numeric address
  or an ICMP protocol name also selects its address family.
- Use `tcp`, `udp`, `icmp`, `icmp6`, or a numeric IP protocol. TCP
  and UDP ports and ICMP types are numeric. Port intervals are inclusive,
  such as `8000-8080` or `8000:8080`.
- Address and port selectors accept comma-separated brace lists such as
  `{192.0.2.0/24,198.51.100.5}` and `{22,443,8000-8080}`. Each
  list can hold up to 32 entries, with a shared budget of 4,096 selectors
  across the file. All addresses in one rule use the same address family.
  Prefix a selector with `!` to match outside the address, port, range
  or entire list. A negated port selector still requires a transport header.
- `log` sends the deciding rule's verdict to syslog as `kern.notice`.
  With the shipped syslog policy, entries go to `/var/adm/messages`.
  The entire filter can emit eight entries per one-second window. Packets passed
  through existing states update the rule counters.
- Add `keep state` to a TCP or UDP pass rule to permit valid packets in
  both directions at the hooks that opened the state. Other hooks still
  need rules of their own. TCP state starts at the opening SYN.

## Examples

Each example beginning with a default action is a complete policy.
Replace the example addresses with addresses from your network.

### Block an inbound service

This policy blocks inbound Telnet on external interfaces. It also shows
how to make one rule take precedence over a later exception. Here
`192.0.2.25` stays blocked from SSH even though the final rule allows SSH
from its subnet. SSH from outside that subnet is blocked by the middle
rule.

```spf
default pass
block in on external proto tcp to any port 23
block in quick on external inet proto tcp from 192.0.2.25 to any port 22
block in on external proto tcp to any port 22
pass in on external inet proto tcp from 192.0.2.0/24 to any port 22
```

### Log service attempts from outside trusted addresses

```spf
default pass
state-limit 8192
syn-evict on
block in log quick on vionet0 inet proto tcp from !{192.0.2.0/24,198.51.100.5} to any port {22,8000-8080}
```

### Default-deny host with stateful HTTPS, DNS, and SSH

This host can initiate HTTPS and query the configured IPv4 DNS resolver.
IPv4 SSH is allowed from the example management subnet. Return TCP and
UDP traffic uses state. The explicit ICMP rules allow error delivery and
the IPv6 control traffic used for router and neighbor discovery.

```spf
default block
pass on lo0
pass out on external proto tcp to any port 443 keep state
pass out on external inet proto udp to 192.0.2.53 port 53 keep state
pass out on external inet proto tcp to 192.0.2.53 port 53 keep state
pass in on external inet proto tcp from 192.0.2.0/24 to any port 22 keep state

# IPv4 errors, including fragmentation needed.
pass in on external proto icmp icmp-type 3
pass in on external proto icmp icmp-type 11
pass in on external proto icmp icmp-type 12

# IPv6 errors and control traffic, including Packet Too Big.
pass on external proto icmp6 icmp-type 1
pass on external proto icmp6 icmp-type 2
pass on external proto icmp6 icmp-type 3
pass on external proto icmp6 icmp-type 4
pass out on external proto icmp6 icmp-type 133
pass in on external proto icmp6 from fe80::/10 icmp-type 134
pass on external proto icmp6 icmp-type 135
pass on external proto icmp6 icmp-type 136
```

Point your DNS rules at the addresses the host actually queries. If the
host uses DHCPv4, add both of these rules to the policy before loading it.
They allow discovery and renewal, including broadcasts.

```spf
pass out on external inet proto udp from any port 68 to any port 67
pass in on external inet proto udp from any port 67 to any port 68
```

### Forward IPv4 HTTPS between two networks

This policy permits forwarding from the client network
`192.0.2.0/24` to HTTPS servers on `198.51.100.0/24`.
Omitting `in` and `out` lets the stateful rule authorize both forwarding
hooks. The reverse path must traverse the same attachments in reverse
order for replies to use that state.

```spf
default block
pass on lo0
pass on external inet proto tcp from 192.0.2.0/24 to 198.51.100.0/24 port 443 keep state
```

Configure the interfaces and routes first, give the server network a
return route, then load the policy and enable forwarding with
`/sbin/netcfg forwarding on`. Add policy for the router's own management
and control traffic as needed. This example requires routed connectivity
between the networks. S-PF does not provide NAT.

## Fragments and state limits

Host ingress rules see reassembled datagrams. Unassembled IPv4
fragments, including transit fragments, require an explicit `pass` rule
with `fragment`, even under `default pass`. Fragment rules can match IP
fields such as addresses and protocol, so a fragment exception grants
access independently of any port rule. TCP and UDP state does not
authorize unassembled fragments. ARP and raw link-layer traffic are
outside S-PF.

UDP state expires after 60 seconds of inactivity. TCP state expires
after 30 seconds during the handshake, 24 hours once established,
15 minutes after one FIN, or two minutes after both. A valid reset
expires the flow immediately. `state-limit` defaults to 4,096 entries
per address family and accepts powers of two between 512 and 16,384.
Each hash set holds four entries. With `syn-evict on` (the default),
a full set can replace its half-open TCP entry nearest expiration.
With `syn-evict off`, a full set refuses new states until something
expires. Established TCP and UDP states are never eviction candidates.
When a reload shrinks the table, established TCP and UDP states are
carried before half-open states. TCP simultaneous open and data-bearing
SYNs require ordinary pass rules.

See [spfctl(8)](../usr/sbin/spfctl/spfctl.8) for the command and rule
reference.
