# RGTP protocol status

This document describes the current implementation state, not a compatibility
guarantee or production certification.

## Implemented transfer path

- Direct UDP exposure and pull of immutable datasets.
- Required-by-default AEAD encryption with a 32-byte caller-supplied
  `aead_key`; plaintext requires an explicit `RGTP_ENCRYPTION_DISABLED`.
- A separate 32-byte `manifest_auth_key` for pull-request, NAK, manifest, and
  rendezvous authentication. Neither key is sent in RGTP packets.
- Per-chunk AEAD verification and Merkle-proof verification before the original
  bytes are returned to the application.
- Optional systematic Reed-Solomon FEC. The exposer creates parity over the
  authenticated wire records; the puller reconstructs missing records, then
  applies the same AEAD and Merkle checks before delivery.
- Receiver-driven pull windows. A zero `window_size` uses the public default
  of 64.
- Surface statistics for transfer bytes/chunks, authentication failures,
  malformed packets, FEC recoveries, NAKs, authenticated pull requests,
  exposure mismatches, manifests, loss estimate, RTT, and pull pressure.

## Connectivity options

Direct UDP is the normal path. `udp_rendezvous` and
`rgtp_rendezvous_register()` provide authenticated endpoint exchange for two
peers sharing a room ID and manifest key. `udp_relay` is a provider-neutral,
opt-in UDP forwarding example that authenticates the first pull request before
allocating a per-client upstream session.

Neither service is automatic NAT traversal, a TURN replacement, or an
identity/control-plane system. Deploy and secure those services yourself; use
direct UDP where possible and fall back to a relay only when direct
connectivity cannot be established.

## Evidence and boundaries

The repository CI builds the library/examples across its configured platform
matrix and exercises CTest, fuzz targets, raw Ethernet on Linux, and the Node
API/dependency audit. The FEC regression test verifies recovery of a lost,
authenticated chunk and guards against duplicate recovery from later parity.

CI does not prove Internet reachability, performance, scale, NAT behaviour,
or suitability for mission/safety-critical use. Before release, run the
[real-network load-test plan](real-network-load-testing.md) with the exact
hosts, routers, firewall rules, keys, payloads, and concurrency planned for
deployment. Record digest verification, completion latency, goodput, CPU/RSS,
packet loss, and failures.

## Operational rules

- Generate unique random 32-byte keys per test or exposure; do not use example
  or repository fixture keys in a deployment.
- Distribute keys and exposure IDs through an existing secure channel.
- Restrict exposed UDP and service ports with firewall rules.
- Treat a pull timeout as an ambiguous network symptom. Inspect the published
  counters before changing protocol parameters.
- Keep a direct-UDP baseline alongside relay/rendezvous tests so fallback
  overhead and failures are visible.
