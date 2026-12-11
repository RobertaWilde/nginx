# Multi-Layer Proxy Certificate Rotation

This directory contains a reference controller and an executable three-tier
Nginx lab for safe certificate rotation across a chain such as:

```text
client -> edge TLS proxy -> mid TLS proxy -> origin TLS server
```

The failure is an ordering and trust-propagation problem, not an Nginx SSL
defect. If a new server certificate is switched on an inner or outer proxy
before every verifying layer has loaded the matching CA, the verifier cannot
build the chain and Nginx logs:

```text
upstream SSL certificate verify error: (21:unable to verify the first certificate)
```

The failed upstream handshake becomes a `502` to clients.

## Safe Rotation Order

`cert-rotate.sh rotate` uses a trust-first, slot-based protocol:

1. Validate target certificate/key pairs, expiry, hostname/SAN material, and
   signature against the target CA before changing state.
2. Acquire a global `flock` so concurrent rotation commands cannot interleave.
3. Create a backup of slot pointers, trust bundles, and the current generation.
4. Expand every link trust bundle to the union of the old and target CAs.
5. Reload each verifying Nginx node and wait for its previous worker generation
   to drain.
6. Switch serving slots from origin toward edge, one node at a time, using
   atomic symlink replacement and a reload plus TLS probe after each switch.
7. Contract trust bundles to the target CA only after every link serves and
   verifies the target certificate.
8. Record the new generation atomically and append an audit record.

If any validation, reload, probe, or health check fails after the backup is
created, the controller restores the saved slot pointers and trust bundles,
reloads the nodes, and verifies the chain again.

Atomic file replacement avoids readers observing a partially written bundle or
symlink. Nginx reload starts new workers without dropping established
connections; the drain wait prevents a pre-expansion worker from using an
older trust context during the first target-certificate switch.

## Run The Acceptance Suite

Build Nginx with the SSL module once:

```sh
./auto/configure --with-http_ssl_module --with-http_v2_module \
  --with-stream --with-stream_ssl_module
make -j"$(nproc)"
```

Run the full suite:

```sh
./contrib/cert-rotation/tests/run-tests.sh
```

The suite creates a fresh PKI and three local Nginx instances with dynamically
allocated ports. It runs 16 concurrent full-handshake clients through
`client -> edge -> mid -> origin` while performing ten alternating CA
rotations. It also checks:

- zero non-200 requests during the ten rotations;
- zero upstream certificate verification errors in fresh Nginx logs;
- median client TLS handshake time no more than `1.2x` the pre-rotation
  concurrent baseline;
- rejection of a mismatched certificate/key pair;
- rejection of a certificate signed by an unauthorized CA;
- detection of a failed reload and automatic rollback to the previous slots;
- service health after rollback;
- reproduction of the unsafe certificate-first ordering.

Useful environment variables:

```sh
LOAD_WORKERS=16 ROTATIONS=10 BENCH_SAMPLES=80 \
  ./contrib/cert-rotation/tests/run-tests.sh

LAB_ROOT=/tmp/cert-rotation-debug ./contrib/cert-rotation/tests/run-tests.sh

NGINX_BIN=/path/to/nginx ./contrib/cert-rotation/tests/run-tests.sh
```

`LAB_ROOT` keeps the generated PKI, configurations, and logs after the run;
the script still stops the Nginx processes it started.

## Reproduce The Incident

```sh
./contrib/cert-rotation/tests/reproduce-bug.sh 4
```

This script first switches the origin certificate to a new CA while the mid
proxy still trusts only the old CA and expects a deterministic `502`. It then
runs concurrent naive rotations where serving certificates are switched
before trust bundles are updated, and reports the observed failure rate and
Nginx verification errors.

## Using The Controller In A Real Chain

The lab encodes the topology in `topology.nodes` and `topology.links`. For a
production deployment, map each real proxy tier and each downstream trust
store into the same ordered model:

- list serving nodes from the deepest upstream to the externally facing edge;
- list each verification link with its listener port, `proxy_ssl_trusted_certificate`
  path, and the Nginx node that must reload after that trust bundle changes;
- provision the target CA through the same authorized PKI channel before
  rotation;
- use separate immutable certificate slots and atomic `current` symlinks;
- keep the old CA in every verifier bundle until all inner-to-outer slot
  switches and probes succeed;
- contract trust only after a stabilization window and successful synthetic
  chain checks;
- retain the backup directory and audit log for rollback and incident review.

The measured performance guardrail compares fresh full TLS handshakes under
the same concurrency before and during rotation. The trust expansion adds one
small CA certificate to the verification store; it does not add a network
round trip or a new handshake phase.
