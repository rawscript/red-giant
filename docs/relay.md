# Provider-neutral UDP relay

RGTP uses direct UDP by default. When endpoints cannot establish a direct path
(for example, carrier-grade NAT or Wi-Fi client isolation), deploy the included
relay on any host that can reach the exposer over UDP.

The relay is provider-neutral: it is a native executable with no cloud SDK,
account, DNS, or vendor-specific control plane. It does not decrypt RGTP data.

## Start a relay

Build examples, then run:

```text
udp_relay 9000 exposer.example.net:9000 manifest.key
```

`manifest.key` must be the exact 32-byte manifest authentication key used by
the exposure. The relay verifies an initial `Pull_Request` before allocating a
session. Keep this key readable only by the relay service account.

The puller uses the relay address as its server address. No change is needed to
the exposer, and direct UDP behaviour is unchanged when a relay is not used.

## Routing model

Each authenticated puller source address receives a dedicated upstream UDP
socket. Replies from the exposer return to that socket and are forwarded only
to the matching puller. Concurrent pullers of the same exposure therefore do
not collapse into a global “last client” mapping.

Sessions expire after 90 seconds without traffic. The relay has a fixed bound
of 128 concurrent sessions; raise that bound only after capacity testing.

## Security boundary

RGTP’s end-to-end AEAD and Merkle verification remain authoritative. The relay
can observe packet metadata and traffic volume but not plaintext. It accepts
only authenticated first pull requests, forwards later packets only for the
registered source endpoint, and forwards only to its configured upstream.

This relay is an explicit fallback, not a general-purpose TURN implementation
or a global peer-discovery service. Direct connectivity and the existing STUN
address-discovery helper remain preferred. A shared automatic rendezvous
service needs a separate authenticated control-plane deployment; it must not
infer peer identity from unauthenticated UDP source addresses.

## Authenticated rendezvous

`udp_rendezvous <port> <manifest-key-file>` is the companion discovery
service for `rgtp_rendezvous_register`. Both peers register the same 16-byte
room ID, use different roles (1 and 2), and authenticate with the shared
manifest key. Once both registrations exist, each receives the other peer’s
IPv4 UDP endpoint. Applications should send direct keepalives immediately,
then fall back to `udp_relay` if a direct path still cannot be established.
