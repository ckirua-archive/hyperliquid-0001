# Development and verification

## Toolchain

The project deliberately requires GCC 16 or newer with the C++26 reflection
feature exposed by `-freflection`. There is no C++23 fallback.

Required libraries:

- Boost.System
- OpenSSL
- nlohmann-json
- msgpack-cxx
- libsecp256k1
- POSIX threads

Use the pinned Debian/GCC environment in `engine/Dockerfile.release` when the host
packages do not provide the required compiler or compatible dependencies.

## Native Debug build

```bash
cmake -S engine -B engine/build-cxx26 -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER=g++-16
cmake --build engine/build-cxx26 --parallel
ctest --test-dir engine/build-cxx26 --output-on-failure
```

Contract tests are assertion-based executables. CMake undefines `NDEBUG` for
the testing build so their assertions remain active.

## Sanitizers

AddressSanitizer and UndefinedBehaviorSanitizer:

```bash
cmake -S engine -B engine/build-asan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER=g++-16 \
  -DENABLE_SANITIZERS=ON
cmake --build engine/build-asan --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir engine/build-asan --output-on-failure
```

ThreadSanitizer is a separate configuration because it cannot be combined with
AddressSanitizer:

```bash
cmake -S engine -B engine/build-tsan -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER=g++-16 \
  -DENABLE_THREAD_SANITIZER=ON
cmake --build engine/build-tsan --parallel
TSAN_OPTIONS=halt_on_error=1 \
ctest --test-dir engine/build-tsan --output-on-failure
```

CMake rejects configurations that enable both sanitizer modes.

## Local end-to-end rehearsal

```bash
python3 -m pip install -e ./sdk/python
python3 scripts/local_engine_rehearsal.py \
  --engine ./engine/build-cxx26/central-engine
```

This is the preferred smoke test after changes to startup, configuration,
client protocol, signing, idempotency, or runtime wiring. It launches the real
binary on loopback and exercises authentication, ping, dry-run submission, and
cached retry.

## Source organization

Implementation files are grouped by responsibility:

- `engine/src/app`: executable composition and socket sessions.
- `src/engine`: generic client admission.
- `src/exchange`: action representation, signing, and upstream transports.
- `src/orders`: account/order lifecycle and reconciliation.
- `src/protocol`: client command parsing and identity admission.
- `src/runtime`: configuration and operations.

Public headers remain in `include/` to preserve the existing include API.
When adding a `.cpp` file, place it in the matching subsystem and add that exact
path to the relevant target in `engine/CMakeLists.txt`. Avoid creating a second
implementation for a responsibility already owned by another subsystem.

## Test organization

`tests/` contains deterministic contract executables rather than one monolithic
test binary. Suites cover:

- Authentication, rate limiting, backpressure, concurrency, and reentrancy.
- Action hashing, signer identity, and live-order gates.
- Command parsing and client response contracts.
- WebSocket lifecycle, response fidelity, deadlines, reconnect, and shutdown.
- Request/client-order identity and idempotency.
- Order state, subscriptions, gateway adaptation, and reconciliation.
- Runtime configuration, health, metrics, and redaction.

A behavioral change should update the existing contract suite that owns that
boundary. Add a new test executable only when no existing suite represents the
observable contract.

## Benchmarks

`engine-benchmark` is built with the project and registered as a short CTest
smoke benchmark. Run a larger sample directly when investigating performance:

```bash
./engine/build-cxx26/engine-benchmark 10000
```

Do not treat a benchmark result from a Debug or sanitizer build as a release
latency measurement.

## Reproducible release build

Reproducibility mode requires a fixed `SOURCE_DATE_EPOCH` and normalizes source
and build paths:

```bash
export SOURCE_DATE_EPOCH=1767225600
python3 scripts/verify_reproducible_build.py \
  --source . \
  --artifact-dir /tmp/central-engine-artifacts
```

The script performs clean builds and compares the resulting binary hashes. The
CI workflow runs it inside the pinned release image.

## CI gates

`.github/workflows/release-gates.yml` runs Release, ASan/UBSan, TSan, and
reproducibility jobs. `.github/workflows/testnet-smoke.yml` is manual-only and
requires a protected environment, typed confirmation, and a separate live
opt-in secret.

The testnet smoke submits at most one bounded order and attempts cancellation
when an exchange order ID is returned. Its uploaded artifact is redacted and
contains hashed correlation IDs rather than credentials or request bodies.