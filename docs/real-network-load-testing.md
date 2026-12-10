# Real-network load testing

Use two disposable hosts on the same LAN or in the same cloud region. For an
Internet test, the exposer must have a publicly routable UDP address and an
inbound firewall rule; the current examples do not automatically traverse NAT
or client-isolated Wi-Fi. Do not expose the test port publicly without unique
per-test keys.

## Prepare both hosts

Build the same commit with examples enabled on an exposer and a puller host:

```sh
cmake -B build -G Ninja -DRGTP_BUILD_EXAMPLES=ON -DRGTP_CRYPTO_BACKEND=libsodium
cmake --build build --parallel
```

On the exposer, create a payload and two random 32-byte keys. Transfer keys to
authorised pullers only through an existing secure channel.

```sh
dd if=/dev/urandom of=payload-1g.bin bs=1M count=1024 status=progress
openssl rand -out aead.key 32
openssl rand -out manifest.key 32
sha256sum payload-1g.bin
```

Measure the independent network ceiling first:

```sh
# Exposer host
iperf3 -s
# Puller host
iperf3 -c EXPOSER_IP -P 4 -t 30
```

## Run one verified transfer

On the exposer:

```sh
./build/udp_expose_file payload-1g.bin aead.key manifest.key 9000
```

Copy the displayed Exposure ID and, on the puller, run:

```sh
./build/udp_pull_file EXPOSER_IP:9000 EXPOSURE_ID output-1g.bin aead.key manifest.key
sha256sum output-1g.bin
```

The input and output SHA-256 digests must match. Record elapsed time, reported
goodput, CPU, RSS, packet loss, and the `iperf3` ceiling.

## Exercise concurrency and loss

Run 4, then 16, then 64 authorised pullers against the same exposure. Give
each a distinct output path and collect exit code, elapsed time, digest, CPU,
and RSS. A run passes only when every output digest matches.

On an isolated Linux test interface, introduce controlled impairment:

```sh
sudo tc qdisc replace dev eth0 root netem delay 25ms 5ms loss 1%
# Run the transfer matrix.
sudo tc qdisc del dev eth0 root
```

Repeat at 0%, 0.1%, 1%, and 3% loss and 0 ms, 25 ms, and 100 ms added
latency. Never use `tc netem` on a production interface.

## Release criteria

For payloads of 1 MiB, 64 MiB, and 1 GiB, retain goodput, completion-time
p50/p95/p99, CPU, peak RSS, NAK/retransmission counts, failures, and digest
failures. Promote only with zero digest failures and no crashes or sanitizer
findings, at acceptable performance relative to the `iperf3` baseline.
