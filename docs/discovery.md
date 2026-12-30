# LAN discovery

Beam uses multicast DNS (mDNS) on the local network. macOS uses Bonjour.
Linux uses the Avahi daemon with its DNS-SD compatibility library and native
client library. Android uses a native responder while receiving. Desktop builds
can omit discovery with `-DBEAM_ENABLE_DISCOVERY=OFF`. They can still open saved
peers and use numeric routes.

## LAN hostnames

Run these on the receiver, or use **Devices → LAN settings** on desktop and
**Settings** on Android.

```sh
beam hostname
beam hostname set studio.local
beam hostname clear
```

The first command shows the generated name and any alias. The second adds or
replaces the alias. The third removes only the alias. A desktop receiver checks
for changes every two seconds. On Android, stop receiving before saving settings.
Choose one label of 1–63 ASCII letters, digits or internal hyphens followed by
`.local`. Names are case insensitive. A trailing dot is accepted.

Beam stores a random generated name in the private state directory, independent
of the certificate. Pairing shares that name over the authenticated channel.
Renaming an alias keeps the generated name available. If another device already
uses the alias, choose a different alias. A peer that manually saved the old
alias needs an address edit.

On a sender that already trusts `laptop`, choose a one-time override or save a route.

```sh
beam send photo.jpg laptop --endpoint studio.local:4269
beam peer laptop --endpoint studio.local:4269
beam check laptop
```

Beam looks up IPv4 and IPv6 addresses on demand, keeps the requested port and
checks the peer's certificate on each connection. A failed lookup can use the
saved fallback. A one-time override replaces both saved routes. Numeric VPN
addresses work as manual endpoints. Multicast names normally stay on the local
link. Ordinary DNS domains are outside this feature.

Anyone on the link can see advertised names and correlate a persistent name
across networks. Avoid personal details in aliases. Disable Beam advertising with
`--no-discovery`, `discovery = false` or Android Settings. The OS may still
advertise its own machine name independently.

## CLI behavior

`beam devices` browses for three seconds and prints names, numeric endpoints,
hostnames, and interface indices. `--timeout SECONDS` accepts 1-60 seconds. Ctrl-C
returns 130; argument errors return 2; daemon failures return 1. An empty result
returns 0. Devices are grouped by service name and interface, so a receiver reachable
on multiple interfaces can appear more than once. Names are display labels and may
change when the daemon handles a collision.

`beam receive ... --name Laptop` advertises only after the QUIC port is bound and
the receive directory and credentials have passed the existing transfer checks.
Names must be 1-63 printable ASCII bytes without leading/trailing spaces; the
default is `Beam`. Registration gets three seconds to complete. A daemon failure
warns on stderr without preventing direct transfer. `--no-discovery` disables
advertisement and cannot be combined with `--name`. Each listener owns its records and withdraws them on
shutdown. Continuous reception registers again after each transfer. Force-killing a process
can leave cached records until the daemon withdraws them or they expire. Even
normal withdrawal allows a one-second mDNS cache grace period
([RFC 6762 section 10.1](https://www.rfc-editor.org/rfc/rfc6762#section-10.1)).
The desktop live test checks withdrawal within a bounded five-second window;
stale discovery records never restore trust or keep a stopped receiver open.

Copy a discovered endpoint into the existing `beam send HOST:PORT FILE ...` command.
In dedicated-CA mode, all certificate flags and verification still apply. Set `--server-name` to the
independently provisioned certificate name if its SAN does not contain the endpoint
IP or name. Never treat the advertised name or hostname as verified identity. For a paired peer, use `beam peer NAME --endpoint HOST:PORT` or
`beam send FILE NAME --endpoint HOST:PORT`; the saved certificate remains authoritative.
See [pairing](pairing.md) for setup.

## Records and bounds

- Service type: `_beam._udp`, domain: `local.`; SRV port is the bound QUIC UDP port.
- TXT: `v=4`, indicating support for the existing `beam/4` transfer protocol. Unknown
  TXT keys are ignored; missing, duplicate, unsupported, or malformed versions are
  rejected. TXT data is limited to 512 bytes.
- No file names, paths, certificates, fingerprints, secrets, or transfer contents
  are advertised. Each hostname has its own address records. One service points to the generated name.
- Browse at most 128 service/interface pairs with at most 16 addresses each. Invalid
  records, control characters, non-ASCII/overlong service names, non-local hostnames,
  zero ports, and unresolved services are omitted. Results beyond the bounds are
  ignored, so a busy or hostile LAN can yield an incomplete list.
- Query A and AAAA records asynchronously on the announcing interface; do not use
  blocking system hostname resolution. Deduplicate address additions and honor
  service/address removals. IPv6 link-local endpoints carry the numeric scope ID
  (`[fe80::1%12]:4269`). Unspecified, multicast, and limited-broadcast addresses are omitted.
- Browse uses one total deadline, not a renewed timeout per service. Stop tokens
  and cancellation predicates run on the application thread. Backend callback
  exceptions do not cross the C API. Resource ownership includes pending operations
  and all failure paths.

Discovery is unauthenticated. Any local machine can spoof a record or a name. It
does not add a CA, approve a peer, weaken TLS, or make a discovered service trusted.
Receivers authenticate using explicitly [paired certificates](pairing.md) or the
dedicated private CA described in [TLS setup](tls.md).
Advertising reveals that a Beam receiver is running, its label, host, and port to
other devices on the link. Use `--no-discovery` when that visibility is unwanted.

## Verification and troubleshooting

`make check` includes a pipe-backed daemon substitute that drives actual DNS-SD
callbacks and the event loop without multicast or a running daemon. Transfer tests
use `--no-discovery`, keeping localhost QUIC validation independent of discovery.
`make discovery-test` additionally runs real registration/browse/address/withdrawal
checks and verified QUIC transfers using both names and a fallback IP.
Run `build/beam-mobile-mdns-tests --live` after a desktop test build to check the
mobile backend against the local daemon. This test runs on the host. Physical
Android tests must also check multicast filtering, power management and roaming. Linux CI installs
Avahi development packages, starts the daemon, and runs this target.

If the list is empty, check that a receiver is running, both devices are on the
same multicast-capable link, and UDP 5353 is allowed. Guest Wi-Fi isolation, VPN
interface policies, containers, and restricted execution environments can prevent
mDNS traffic. Allow the receiver's QUIC UDP port separately. On Linux, check
`systemctl status avahi-daemon`. Direct IP transfers remain available when mDNS is
unavailable.

The backend follows the [Bonjour DNS-SD API](https://developer.apple.com/library/archive/documentation/Networking/Conceptual/dns_discovery_api/Introduction.html)
and the [Avahi compatibility API](https://github.com/avahi/avahi/blob/master/avahi-compat-libdns_sd/dns_sd.h).
