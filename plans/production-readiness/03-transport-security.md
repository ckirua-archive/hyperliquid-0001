# Transport and Authentication Hardening Plan

## Objective

Make the central engine safe to expose as a centralized order service by establishing an authenticated, stable principal before any application message is parsed or admitted. The conservative production default is:

1. **Envoy (or an equivalently reviewed reverse proxy) terminates public TLS and requires mTLS.** TLS 1.3 is preferred, TLS 1.2 is the minimum, and the proxy validates the full client chain, validity period, revocation data, and an exact principal-bearing URI SAN.
2. **The engine is not publicly routable.** The proxy reaches it through `/run/central-engine/client.sock`, owned by `central-engine-proxy:central-engine`, mode `0660`. The engine verifies the accepted Unix peer UID with `SO_PEERCRED` before trusting a proxy-injected principal header.
3. **The proxy strips all inbound identity headers and writes exactly one canonical header** from the verified certificate: `X-Central-Principal`. The engine validates the value and authenticates during the HTTP WebSocket upgrade, before `Engine::attach`.
4. **mTLS is the steady-state client credential.** A bounded compatibility mode also accepts independently revocable, per-principal bearer credentials at the engine upgrade boundary. The existing global shared token is migration-only, never authorizes live order submission, and is removed after migration.
5. **The engine remains responsible for upstream TLS validation.** Hyperliquid WebSocket TLS must perform hostname verification as well as CA-chain verification and SNI.

This keeps certificate parsing, public cipher policy, denial-of-service controls, and Internet-facing handshakes in a purpose-built proxy while retaining an in-process authorization boundary that cannot be bypassed by sending a forged header over a public socket.

## Current repository evidence

- The client listener is plaintext `websocket::stream<tcp::socket>` and accepts the WebSocket upgrade without inspecting its HTTP request (`src/app/main.cpp:Session`, lines 340-361). The listener binds a supplied TCP endpoint (`src/app/main.cpp:Listener`, lines 543-560).
- The bind endpoint is hard-coded to IPv4 wildcard, while only the port is configurable by positional argument (`src/app/main.cpp:main`, lines 611-617 and 964-976). The health endpoint, by contrast, is explicitly loopback-only (`src/app/main.cpp:main`, lines 980-995).
- A connection-local monotonically increasing `ClientId` is assigned by `Listener` and passed into `Session` (`src/app/main.cpp:Listener::on_accept`, lines 581-607). It is later used as request-deduplication and client-order ownership identity (`src/app/main.cpp:main`, lines 780-807 and 916-951), so reconnecting changes the effective owner.
- The engine stores one global `shared_token`; every attached client begins unauthenticated and an `{"op":"auth"}` message compares its token in constant time (`include/engine.hpp:EngineConfig`, lines 25-44; `include/engine.hpp:Engine::receive`, lines 164-203; `include/engine.hpp:Engine::constant_time_equal`, lines 252-265). A client record contains only a rate bucket, sender, and authentication boolean (`include/engine.hpp:Engine::Client`, lines 606-614).
- `HL_CLIENT_TOKEN` is read directly from the process environment and copied into `EngineConfig` (`src/app/main.cpp:main`, lines 611-617 and 964-973). The systemd unit loads a general environment file and passes only a port to the process (`deploy/central-engine.service`, lines 7-19).
- Inbound messages already have a 64 KiB WebSocket limit, text-only enforcement, and bounded outbound queue of 256 messages/4 MiB (`src/app/main.cpp:Session::run`, lines 353-390; `src/app/main.cpp:Session::on_read`, lines 419-441). Beast's suggested server timeout is used, but there is no explicit origin policy or separate upgrade/authentication deadline in this path (`src/app/main.cpp:Session::run`, lines 353-361).
- The upstream WebSocket creates a TLS client context, loads default roots, and enables peer-chain verification (`src/exchange/hyperliquid_ws.cpp:HyperliquidWebSocketGateway::Impl`, lines 329-344). It sets SNI before TLS handshake, but it does **not** install `asio::ssl::host_name_verification` for the configured host (`src/exchange/hyperliquid_ws.cpp:HyperliquidWebSocketGateway::Impl::start_resolution`, lines 576-645).
- The HTTP transport demonstrates the required complete client-side TLS sequence: trusted roots, `verify_peer`, SNI, and `host_name_verification(endpoint.host)` before handshake (`src/exchange/hyperliquid_http.cpp:post_json`, lines 275-297). Its endpoint parser already requires HTTPS and rejects malformed host/port forms (`src/exchange/hyperliquid_http.cpp:parse_endpoint`, lines 41-125).
- Upstream WebSocket request deadlines apply to pending submissions, and reconnect uses bounded exponential backoff (`src/exchange/hyperliquid_ws.cpp:HyperliquidWebSocketGateway::Impl::timeout_pending`, lines 419-469). They do not independently bound DNS, TCP, or TLS handshakes (`src/exchange/hyperliquid_ws.cpp:HyperliquidWebSocketGateway::Impl::start_resolution`, lines 576-645).
- The service already applies useful sandboxing and resource limits, but its address-family allowance includes Internet TCP and it does not declare credentials, runtime socket directories, or network egress policy (`deploy/central-engine.service`, lines 21-33).

## Scope

- Upstream Hyperliquid WebSocket server-identity validation in T-owned gateway files, plus a no-regression contract for the existing HTTPS chain/hostname/SNI validation.
- Public client TLS termination architecture and the trusted proxy-to-engine hop.
- Configurable client bind address, including a production-safe default and explicit development compatibility.
- Stable authenticated `principal_id` creation and propagation into `Engine` and private handlers.
- mTLS, per-principal fallback credentials, credential/certificate reload and revocation behavior.
- Upgrade, origin, time, message, header, connection, and queue limits.
- Secret delivery and process/network isolation.
- A compatibility migration that does not interrupt already migrated clients and does not let a legacy global credential place a production order.

## Explicit non-goals

- Designing durable idempotency storage, normalized exchange outcomes, risk limits, signing/HSM policy, reconciliation, or active-writer election. This plan supplies authenticated `principal_id` to those workstreams.
- Inventing an application-layer authorization/role model beyond `can_submit_orders`; the risk/authorization workstream owns per-principal trading permissions.
- Terminating public TLS in both proxy and engine in production. Direct in-process TLS is supported only as a documented alternative for constrained deployments, not the default.
- Certificate issuance or operating a general-purpose CA. The deployment consumes certificates issued by the organization's existing PKI.
- Changing Hyperliquid's endpoint hostnames or disabling system trust verification for test convenience.

## Target architecture and control ownership

### Recommended request path

```text
client certificate + WebSocket
        |
        v
Envoy public listener :443
  - TLS/mTLS, certificate chain/SAN/revocation
  - handshake/header/connection limits
  - exact Host/path/origin policy
  - strips X-Central-Principal
  - injects verified principal
        |
        v
Unix socket /run/central-engine/client.sock
  - filesystem ACL + engine SO_PEERCRED check
        |
        v
Session upgrade authentication
  - validates canonical principal or bearer fallback
  - creates AuthenticatedConnection
        |
        v
Engine (principal-aware admission and handlers)
        |
        v
Hyperliquid HTTPS/WSS
  - chain + hostname + SNI, bounded operations
```

### Transport-owned contracts and runtime handoff

W1-T owns only the reusable authenticated identity/engine producer contract, and T owns the upstream Hyperliquid TLS/gateway files assigned by the shared ownership ledger. W8-I later owns `include/engine.hpp` and the runtime/public cutover; I alone composes the contracts into the runtime and `src/app/main.cpp`. The requirements below do not transfer file ownership:

- T validates `central::PrincipalId`, binds it immutably to `AuthenticatedConnection`, authenticates before `Engine::attach`, and makes durable use of `ClientId` a type error at the engine boundary.
- T validates per-principal bearer credentials in constant time when compatibility mode is enabled; it never accepts an empty credential or global-token substitution.
- T performs upstream chain, hostname, and SNI verification with bounded operations. TLS identity failures fail closed and never reach signing/submission.
- T atomically reloads engine-side authentication material, retains the last-known-good generation on reload error, and fails startup if no valid generation exists.
- **I handoff:** parse transport configuration and fail startup on an unsafe or ambiguous bind; on Unix sockets require the configured proxy UID from `SO_PEERCRED`, and on direct TCP development mode never trust forwarded identity headers.
- **I handoff:** parse the WebSocket HTTP upgrade with a bounded request object, invoke T's authenticator before attaching or parsing application JSON, and propagate the immutable principal through private handlers and every durability, risk, audit, signing, and outcome call.
- **I handoff:** enforce the 64 KiB aggregate inbound message bound, text-only frames, bounded outbound queues, authenticated-session lifetime, idle/pong deadlines, exact Origin policy, and per-principal rate/backpressure limits. Missing Origin remains allowed for native clients; configured browser origins require exact matches, with wildcards, suffix matching, `null`, userinfo, and normalization tricks rejected.

### Reverse-proxy controls — P handoff

P is the sole owner of proxy configuration and deployment assets. T supplies the security contract and reviews its consumption; the P-owned proxy MUST implement this Internet-facing protocol policy:

- Public server certificate/key and TLS termination; minimum TLS 1.2, TLS 1.3 preferred, no renegotiation, no compression, reviewed cipher suites, ALPN `http/1.1` for WebSocket, and a 5-second TLS handshake deadline.
- Require and validate client certificates against the configured CA bundle, validity period, EKU `clientAuth`, URI SAN shape, and locally refreshed CRL. OCSP may supplement but never replace fail-closed local revocation data.
- Derive the principal only from one exact URI SAN: `spiffe://trading.example/principal/<percent-encoded-id>`. Reject missing, duplicate, ambiguous, wildcard, DNS-only, or multiple principal SANs. Percent-decode once, then apply the canonical `central::PrincipalId` validator.
- Strip `X-Central-Principal`, `X-Forwarded-Client-Cert`, and all equivalent identity headers from clients; inject one canonical value after verification.
- Require exact WebSocket path `/v1/orders`, exact configured Host/SNI names, HTTP/1.1 GET upgrade, and supported WebSocket version. Reject ordinary HTTP bodies on this listener.
- Cap request headers at 8 KiB total/32 fields, handshake at 5 seconds, unauthenticated concurrent connections per source, global connections, and connection/read rates. Use 429/503 before upgrade when capacity is exhausted.
- Connect only to the engine Unix socket. It must not expose a fallback cleartext engine port.

### systemd, firewall, and deployment controls — P handoff

P is the sole editor of `deploy/**` and implements the following transport requirements; T does not edit or claim the proxy unit, systemd unit, firewall, monitoring, or other deployment assets:
- Create `/run/central-engine` with `RuntimeDirectory=central-engine`, mode `0750`; socket ownership grants only the proxy group access. Run proxy and engine as distinct, non-login users.
- Deliver secret material through systemd credentials (`LoadCredentialEncrypted=` in production): bearer credential digest registry/pepper to the engine, and TLS private key to the proxy. Environment variables contain paths and non-secret policy only.
- Retain `NoNewPrivileges`, `ProtectSystem=strict`, `ProtectHome`, memory/task limits, and add `PrivateDevices=true`, `ProtectKernelTunables=true`, `ProtectKernelModules=true`, `ProtectControlGroups=true`, `RestrictSUIDSGID=true`, `LockPersonality=true`, `SystemCallArchitectures=native`, and a reviewed syscall filter.
- Network policy permits proxy ingress on 443 and proxy-to-engine Unix socket only. Engine egress is limited to DNS resolvers and Hyperliquid TCP/443 addresses through a host firewall/egress proxy; health remains loopback-only. The engine has no public ingress rule. Because Hyperliquid IPs may change, policy is updated from authenticated DNS out of band; it must not silently broaden to arbitrary Internet egress.
- File permissions are `0400` for private keys/peppers, `0444` only for public certificates/CA bundles, and `0750` for containing directories. Secret values, certificate subject details beyond stable credential ID, and bearer material never enter command lines, environment, logs, metrics, core dumps, or error responses.

### TLS termination alternatives

| Choice | Security/operations assessment | Decision |
|---|---|---|
| Reverse proxy terminates mTLS, trusted identity over UID-checked Unix socket | Mature TLS policy and rotation; isolates public parsing; engine retains a narrow authentication boundary | **Recommended production default** |
| Engine terminates TLS/mTLS directly | Fewer hops, but expands C++ TLS/certificate parsing and reload surface; appropriate only where no proxy can be operated | Supported alternative, must implement all proxy controls in-process |
| Cloud load balancer terminates TLS and forwards a principal header over TCP | Header trust and network ownership are difficult to prove; LB/client-cert features vary | Rejected unless the hop is additionally mTLS-authenticated and the engine verifies a signed short-lived identity assertion |
| Plaintext public WebSocket or TLS with a global bearer token | Shared blast radius, no stable identity, credential exposed to every client | Prohibited |

## Concrete interfaces and data models

### Identity types

T defines the single canonical validated, non-alias identity type in `include/authenticated_connection.hpp`, with no dependency on certificate libraries:

```cpp
namespace central {
using ClientId = std::uint64_t;  // transport-local connection only

class PrincipalId {
 public:
  static constexpr std::size_t max_size = 128;
  static std::expected<PrincipalId, PrincipalError> parse(std::string_view);
  std::string_view value() const noexcept;
};

enum class AuthMethod { proxy_mtls, bearer, legacy_read_only };

struct AuthenticatedConnection {
  ClientId connection_id;
  PrincipalId principal_id;
  AuthMethod method;
  std::string credential_id;       // non-secret, <= 64 bytes
  std::chrono::system_clock::time_point authenticated_at;
  std::chrono::system_clock::time_point reauthenticate_at;
  bool can_submit_orders;
};
}
```

`central::PrincipalId::parse` enforces the shared canonical contract: 1–128 printable bytes in a validated class type, never a `std::string` alias. It preserves the exact accepted bytes and rejects values outside the canonical validator; no payload, proxy, or consumer may introduce a second grammar, wider bound, case folding, or percent-escape normalization rule. Certificate provisioning owns uniqueness.

`ClientId` remains useful only for socket lifecycle, per-connection buffers, and response routing. Durable request identity is `(principal_id, request_id)` and durable client-order ownership is `(principal_id, client_order_id)`. `request_id` and `client_order_id` are each 1–128 printable bytes in every interface; D enforces the same 128-byte maximum in SQLite constraints.

### Upgrade authenticator

```cpp
struct UpgradeRequest {
  std::string_view target;
  std::string_view host;
  std::optional<std::string_view> origin;
  std::optional<std::string_view> authorization;
  std::optional<std::string_view> forwarded_principal;
  PeerCredentials peer;  // Unix pid/uid/gid, or explicit non-Unix marker
};

struct AuthFailure {
  enum Code { unauthorized, forbidden, expired, revoked,
              invalid_principal, untrusted_forwarder, unavailable } code;
  unsigned http_status;  // 401, 403, or 503; no credential detail
};

class ClientAuthenticator {
 public:
  std::expected<central::AuthenticatedConnection, AuthFailure>
  authenticate(central::ClientId, const UpgradeRequest&) const noexcept;
  ReloadResult reload();
};
```

Authentication precedence is non-downgradable:

1. On the configured Unix socket from the exact proxy UID, a forwarded principal is required in steady-state `proxy_mtls` mode and maps to `AuthMethod::proxy_mtls`.
2. A bearer credential is accepted only when `auth_mode=transition` or `auth_mode=bearer`, and resolves through a registry entry to one principal and credential ID.
3. The global legacy token is accepted only in `auth_mode=transition`, maps to an explicitly configured `legacy_principal_id`, and sets `can_submit_orders=false` regardless of request contents.
4. A forwarded identity on TCP, wrong peer UID, multiple identity headers, multiple Authorization headers, conflicting mTLS/bearer identities, or malformed credentials is rejected; there is no fallback to a weaker method after a stronger method is present but invalid.

The bearer registry contains `{credential_id, principal_id, SHA-256(token), not_before, expires_at, status}` for randomly generated 256-bit tokens. The file never contains plaintext tokens. Compare fixed-size digests in constant time. Cap the registry at 10,000 entries and reject duplicate credential IDs, principals rejected by the canonical validator, overlapping duplicate token digests, expired-only initial configurations, or files writable by group/other. If offline token guessing becomes plausible, use an HMAC-SHA-256 digest with a separately delivered 256-bit pepper; do not use a slow password KDF for high-entropy machine tokens.

### Engine API cutover

Replace boolean/message authentication with authenticated attach:

```cpp
using AsyncPrivateHandler =
  std::function<void(const AuthenticatedConnection&,
                     std::string_view,
                     PrivateCompletion)>;

void attach(AuthenticatedConnection auth, Send send);
void receive(ClientId connection_id, std::string_view message);
```

In W1, T defines the authenticated attach contract: `Engine::Client` stores the immutable `AuthenticatedConnection`, and `{"op":"auth"}` cannot replace an attached principal; during the migration release that operation receives `{"error":"authentication_at_upgrade_required"}`. **W8-I handoff:** after migration evidence is green, I alone reopens `include/engine.hpp` and the public runtime declarations to delete `EngineConfig::shared_token`, transition/global-token and old auth-message support, and `Client::authenticated`; the old auth operation then becomes unknown. When composing the boundary in `src/app/main.cpp`, I binds `const central::PrincipalId& principal_id = auth.principal_id`; every deduplication, ownership, risk, audit, durable reserve, and `hyperliquid::NormalizedOrderOutcome` call uses that identity. Any attempt to use `connection_id` as durable ownership must be a compile-time type mismatch, not a convention. T supplies the W1 contract and migration/removal requirements; I preserves the migration tests and acceptance and performs the cutover. T does not make a later edit to `include/engine.hpp`.

**Consumers:** D consumes `central::PrincipalId` for durable request and client-order keys and applies the canonical 1–128 printable-byte bounds in APIs and SQL; R consumes it for policy lookup and server-side decisions; S and audit consume it for attribution. T does not define their storage schemas.

### Configuration

**I handoff:** consume T's validated authentication configuration through one startup path rather than duplicating positional/environment parsing in `src/app/main.cpp`:

- `HL_CLIENT_LISTEN=unix:/run/central-engine/client.sock` — production default.
- `HL_CLIENT_BIND_ADDRESS=127.0.0.1` and `HL_CLIENT_PORT=8080` — explicit TCP compatibility mode. Accept literal IPv4/IPv6 or a resolvable configured name; reject wildcard `0.0.0.0`/`::` unless `HL_ALLOW_PUBLIC_PLAINTEXT_BIND=true`, which is forbidden in production service files.
- `HL_CLIENT_AUTH_MODE=proxy_mtls|transition|bearer`; default `proxy_mtls`.
- `HL_TRUSTED_PROXY_UID=<numeric uid>` required for proxy mode.
- `HL_ALLOWED_ORIGINS=<comma-separated exact https origins>`; empty means any present Origin is rejected, missing Origin allowed.
- `HL_HANDSHAKE_TIMEOUT_MS=5000`, `HL_IDLE_TIMEOUT_MS=60000`, `HL_PONG_TIMEOUT_MS=10000`, `HL_MAX_SESSION_MS=86400000`; validate bounded ranges.
- Credential paths come from `$CREDENTIALS_DIRECTORY`, not secret values in `HL_*` variables.

Invalid address, port, mode, timeout, origin, UID, socket parent, credential permissions, or credential contents prevents the listener from starting and keeps readiness false.

## Failure behavior

- **Client TLS/certificate failure:** proxy returns a generic TLS/HTTP failure before upgrade; engine sees no connection and performs no parse, risk check, signing, or submission.
- **Upgrade authentication failure:** return a minimal 401 for absent/invalid credentials (with `WWW-Authenticate: Bearer` only in bearer-enabled modes), 403 for a valid but forbidden/revoked identity, or 503 when authentication material is unavailable. Close immediately; do not call `Engine::attach`. Do not reveal whether a principal, certificate serial, or token exists.
- **Origin/path/Host/size/time failure:** reject before upgrade with 400/403/408/413 as appropriate. Once upgraded, oversized messages close with WebSocket 1009, binary messages with 1003, policy/auth/session expiry with 1008, and idle timeout with 1001.
- **Credential reload failure:** reject the new generation, keep the complete prior immutable generation, emit a counter and credential-file path only. Initial-load failure is fatal. An explicit revocation reload immediately closes sessions carrying the revoked `credential_id`; normal expiry prevents new connections and closes existing sessions no later than `reauthenticate_at`.
- **Upstream wrong hostname, untrusted/expired chain, missing SNI setup, or handshake timeout:** classify as TLS/timeout, mark upstream unavailable, make readiness false through the readiness workstream, and do not sign or submit on that connection. Reconnect with existing bounded backoff; never disable verification. A provably pre-write failure is rejected with its exact transport/timeout reason; a transport failure at or after `write_started` yields canonical `indeterminate`, is never blindly resent, and flows to durable reconciliation.
- **Proxy/engine socket failure (I/P handoff):** the P-owned proxy returns 503 and does not fall back to another cleartext port. I's runtime composition removes only a stale socket it owns and fails if the path is a symlink, wrong type, or wrong owner.

## Ordered implementation slices

Slices are ordered by producer availability and serialized ownership; a handoff is not permission for T to edit the consumer's files.

1. **W1-T — authenticated identity and engine-boundary contract.** Add `include/authenticated_connection.hpp`, `include/client_auth.hpp`, and `src/app/client_auth.cpp` with canonical `central::PrincipalId`, immutable authenticated connection context, validation, digest registry, atomic reload, peer-UID check, and failure mapping. Update the Wave-1 authenticated attach contract in `include/engine.hpp` and T-owned focused auth/engine tests. This producer lands before I consumes it, supplies the migration and eventual-removal requirements, does not edit `src/app/main.cpp`, and never reopens `include/engine.hpp` after W1.
2. **T — upstream WebSocket server identity and gateway lifecycle.** In the exact Hyperliquid WebSocket header/source and T-owned gateway test files assigned by the shared ledger, install `asio::ssl::host_name_verification(config.endpoint.host)` on every new `WsStream` before `async_handshake`; preserve SNI and `verify_peer`. Add bounded DNS/TCP/TLS/WebSocket-handshake timers and an upstream read-message maximum. Treat `src/exchange/hyperliquid_http.cpp` only as the behavioral reference and do not weaken or claim it. Satisfy the focused wrong-host/CA/SNI/deadline/no-replay contracts below.
3. **W8-I handoff — runtime composition and public cutover, after T and all other contract producers land.** I alone edits `src/app/main.cpp`, `include/engine.hpp`, and the shared runtime/integration/public files in its serialized wave. It composes `ClientAuthenticator`, bounded request-aware upgrade, Unix listener/peer credentials, validated TCP compatibility configuration, immutable principal propagation, and handshake/origin/session limits; it migrates all callers to the frozen durability/risk/response/readiness contracts. Once migration evidence satisfies the handoff below, I also deletes transition/global-token support and old auth-message parsing from the engine/public declarations and preserves the migration acceptance in I-owned integration tests. T supplies the W1 behavior, removal requirements, and negative-test manifest but does not edit I-owned files.
4. **P handoff — proxy and deployment, after the runtime contract is settled.** P alone adds the versioned proxy configuration and owns `deploy/**`, including mTLS/SAN mapping, header stripping, limits, runtime socket directory, systemd credentials and sandboxing, proxy unit, firewall/egress policy, monitoring, and readiness ordering. T and the other workstreams review their requirements; they do not edit P-owned assets.
5. **Serialized compatibility removal.** T may delete legacy token/transition support only from its T-owned identity/authentication implementation files; it does not reopen `include/engine.hpp` or any W8-I public cutover file after W1. W8-I alone deletes the engine/public transition and global-token declarations, old auth-message support, obsolete composition, and callers after migration evidence, while preserving the migration tests and acceptance as its handoff. P removes legacy credentials, endpoint, and network rules from deployment assets. Each owner preserves no deprecated alias or fallback.
6. **B handoff — final build registration only after sources and tests settle.** T gives B an exact add/delete manifest. B alone edits `CMakeLists.txt`; no transport slice edits build integration files.

## File-impact table

| File/artifact | Required change | Serialized owner/handoff | Ownership rule |
|---|---|---|---|
| `include/authenticated_connection.hpp`, `include/client_auth.hpp`, `src/app/client_auth.cpp` | Canonical identity/connection types; upgrade authenticator, registry/reload, peer validation | T / Wave 1 | T-owned producer contract |
| `include/engine.hpp` | W1 authenticated attach, immutable connection context, and principal-aware contract; post-migration deletion of legacy auth/transition/global-token public declarations | W1-T producer, then W8-I public cutover | T never reopens the file after W1; W8-I alone performs the later removal |
| `tests/client_auth_contracts.cpp`, `tests/identity_binding_contracts.cpp`, `tests/engine_async_contracts.cpp` | Focused W1 authentication, identity-binding, and engine-boundary producer contracts | W1-T | T supplies the contract and handoff requirements; these are not W8-I cutover files |
| `include/hyperliquid_ws.hpp`, `src/exchange/hyperliquid_ws.cpp`, `tests/exchange_response_contracts.cpp`, `tests/exchange_gateway_contracts.cpp`, `tests/websocket_lifecycle_contracts.cpp`, `tests/websocket_reconnect_contracts.cpp` | Hostname verifier, stage deadlines, read cap, TLS failure classification, parser/callback/lifecycle/no-replay proofs | T / gateway wave | T-owned; one consolidated edit |
| `src/exchange/hyperliquid_http.cpp` | Retain existing SNI + chain + hostname behavior as a reference | No transport edit expected | Not claimed by this slice |
| `src/app/main.cpp`, shared runtime/public integration files, and W8-I integration tests | Listener/socket/configuration, bounded request-aware upgrade, authentication composition, principal propagation, time/origin/session limits, public compatibility removal, and preserved migration acceptance | W8-I handoff | I is sole editor in the integration/public-cutover wave |
| Proxy configuration, systemd unit, firewall, monitoring, and all `deploy/**` | Public mTLS, SAN mapping, identity-header stripping, socket/credential/hardening/resource/network policy | P handoff | P is sole deployment editor |
| `CMakeLists.txt` | Register settled T sources/tests from T's manifest and remove obsolete entries | B handoff | B is sole build-integration editor |

## Tests and observable contracts by owner

### Upstream TLS tests

- A trusted test CA signs a server certificate for `wrong.example`; connecting with endpoint host `expected.example` and successful DNS/TCP routing fails in TLS **before WebSocket upgrade or any write**.
- An untrusted self-signed certificate, an expired certificate, and a chain missing an intermediate each fail closed. No callback reports an accepted submission.
- A valid certificate for the configured DNS name succeeds, and the TLS server observes SNI equal to that exact configured host.
- Omitting or breaking SNI setup produces a TLS-category failure; no code path retries with SNI or verification disabled.
- DNS, TCP, TLS, and WebSocket upgrade stalls each end at their configured deadline, release transport resources, and produce the exact proven pre-write rejection; the tests also prove that a failure at or after `write_started` yields `indeterminate` and is never replayed.
- HTTP regression: valid host succeeds; trusted wrong-host certificate fails, proving `src/exchange/hyperliquid_http.cpp:post_json` retains chain + SNI + hostname verification.

### Client certificate, authentication, and migration tests (T auth boundary and requirements; P proxy; W8-I integration/cutover)

- No client certificate, untrusted CA, expired/not-yet-valid certificate, wrong EKU, revoked serial, missing principal URI SAN, two principal URI SANs, wildcard/oversized/malformed principal, and a valid cert after CA removal all fail before engine attachment.
- A valid mTLS certificate maps exactly to the expected `principal_id`; certificate serial/connection number never becomes durable identity.
- A client-supplied `X-Central-Principal` is stripped by the proxy. Direct TCP submission of that header and Unix submission by the wrong UID are rejected as `untrusted_forwarder`.
- Conflicting forwarded principal and bearer principal fail without downgrade. Duplicate Authorization or identity headers fail.
- Two different per-principal tokens resolve to their own principals. Wrong, truncated, empty, expired, disabled, and revoked tokens all return the same external unauthorized shape and never invoke a private handler.
- **W8-I migration handoff:** an `{"op":"auth"}` message cannot change an attached connection's principal. Reconnects authenticated as the same principal produce the same durable request/client-order ownership keys despite new `ClientId` values.
- **W8-I migration handoff:** before cutover, a legacy global token in transition mode can maintain connectivity/read-only or dry-run behavior but receives a stable forbidden response for place/cancel; it can never reach risk, signer, nonce allocation, or upstream submission. After cutover, I-owned integration tests prove the token, transition mode, and old auth message are rejected because their public/runtime support is absent.

### Handshake, origin, time, and size tests (T contract; I/P consumers)

- Wrong Host/path/method/version, disallowed or malformed Origin, wildcard lookalike origin, >8 KiB/33-field headers, and upgrade slower than 5 seconds fail before attachment.
- Missing Origin succeeds for a valid native mTLS client; an exact configured HTTPS Origin succeeds; suffix/scheme/port variations fail.
- A fragmented text message whose aggregate exceeds 64 KiB closes 1009 without allocating an unbounded buffer or calling `Engine::receive`; a binary message closes 1003.
- No pong by the deadline, idle timeout, max session lifetime, and credential expiry close with the specified codes and detach exactly once.
- Connection and handshake limits return 429/503 at the proxy and do not increase engine client metrics.

### Rotation and deployment tests (T registry; P deployment; I end-to-end)

- Loading a valid new registry/trust generation is atomic under concurrent handshakes: each connection sees wholly old or wholly new data, never a mixture.
- A malformed, insecurely permissioned, oversized, or partially written reload retains last-known-good credentials; the same defect on initial startup prevents readiness.
- During CA/token overlap both generations authenticate. Revocation closes sessions for only the revoked credential ID; retiring the old generation blocks new old-credential connections while new credentials continue without restart.
- Server certificate/key reload presents the new certificate to new connections while existing WebSockets drain normally; a mismatched key/certificate retains the old context.
- Deployment smoke test proves port 8080 is not externally reachable, `/run/central-engine/client.sock` rejects an unrelated UID, proxy 443 accepts a valid mTLS client, and health remains reachable only on loopback.

Each named owner must preserve these exact negative cases and assert observable boundaries—whether attachment, private handler, signer, and upstream write occurred—not source text or log wording. T hands I, P, and B the relevant test/file manifests without editing their files.

## Rollout, zero-downtime credential migration, and rollback

I executes runtime composition/cutover and P executes every proxy, systemd, firewall, and deployment step below; T supplies authentication and upstream-gateway producers plus the behavioral requirements, but does not edit I/P assets.

1. **Inventory and issue identities.** Assign every client a unique principal and certificate; issue a second per-principal bearer credential only where mTLS rollout is temporarily impossible. Record owner and expiry. If multiple clients currently share `HL_CLIENT_TOKEN`, they must receive distinct principals before live trading; the shared token cannot recover that identity.
2. **Deploy dark proxy and dual-capable engine.** Install proxy, Unix socket, authenticator, and hostname verification with `auth_mode=transition`. Keep the existing endpoint available during this deployment, but force all global-token sessions to `legacy_read_only`; live order enablement remains blocked. New endpoint health and mTLS handshakes are exercised without moving traffic.
3. **Migrate clients individually.** Clients prefer the new mTLS endpoint, reconnect with their stable principal, and verify read/dry-run responses. Existing old connections are not forcibly dropped. Track successful authenticated principal/credential IDs and failure counts without logging secrets.
4. **Enable production orders only for strong identities.** `can_submit_orders=true` requires proxy-mTLS or an explicitly allowed per-principal credential plus risk policy. Legacy sessions remain connected/read-only, so migration is zero-downtime but not an authorization downgrade.
5. **Rotate once before cutover.** Add the replacement client CA/certificates or tokens alongside old material, reload atomically, move clients, wait at least the maximum 24-hour session lifetime, then revoke/retire old material. Rotate the proxy server certificate by atomic context reload; existing WebSockets continue, new connections see the new certificate.
6. **Close legacy admission.** After every client has authenticated uniquely and the overlap window has elapsed, set `auth_mode=proxy_mtls` (or explicitly approved `bearer` for constrained principals), remove the legacy secret from systemd credentials/environment, and reject startup if `HL_CLIENT_TOKEN` is present. Remove old endpoint/network rules last.
7. **W8-I clean cutover.** In the following release, after the migration tests and evidence above are green, I alone deletes transition/global-token code and old auth-message parsing from `include/engine.hpp` and the runtime/public cutover declarations and callers. I preserves the migration acceptance in its integration tests; T supplies requirements and evidence but performs no later edit to W8-I-owned files. Preserve no alias or hidden flag that re-enables the removed path.

**Rollback:** During steps 2-5, restore the previous proxy route and last-known-good immutable auth/config generation; the old certificate/token remains valid only because overlap has not ended. Keep legacy access read-only even during rollback—never restore global-token order authority. After retirement, rollback means issuing a new per-principal credential from the current CA/registry and atomically adding it; do not resurrect revoked keys or removed global secrets. If the new engine binary must be rolled back, first stop live-order enablement and drain; an old binary that keys ownership by `ClientId` is incompatible with production durable state and must not be restarted as an active writer.

## Acceptance criteria

- Production deployment exposes only proxy TLS on 443; the engine listens on the UID-protected Unix socket by default, and TCP bind address/port are explicit validated compatibility settings.
- A principal is authenticated during WebSocket upgrade and is immutable for the connection. Engine private handlers receive `AuthenticatedConnection`; durable request and client-order identities use `principal_id`, never `ClientId`.
- The global shared token cannot authorize a live order in any migration phase; as a W8-I handoff, I-owned integration tests prove it and all transition/old-auth public support are absent after cutover.
- Upstream HTTPS and WebSocket both require CA-chain verification, exact hostname verification, and SNI. Wrong-host, untrusted, and expired certificate tests fail before application data is written.
- W1-T owns the initial authenticated identity/engine contract and T owns upstream gateway TLS files; W8-I alone owns the later `include/engine.hpp`/runtime/public cutover and post-migration compatibility removal, P owns proxy/systemd/firewall/deployment assets, and B owns final build registration. Identity headers cannot be trusted over a public/plain TCP path.
- Origin, Host/path, handshake, idle/pong, header, frame/message, session, connection, and queue limits have deterministic failure behavior and negative tests.
- Client CA/certificate, server certificate, and per-principal token rotation use atomic overlapping generations without listener restart; explicit revocation closes affected sessions.
- Initial invalid auth/transport configuration prevents readiness; failed reload retains last-known-good state and never silently weakens verification.
- Migration and rollback preserve connectivity for migrated clients without restoring shared-token write authority or starting two active writers for one Hyperliquid account.

## Dependencies

- **Identity/durability:** adopts `central::PrincipalId`, keys durable request identity as `(principal_id, request_id)` and client-order ownership as `(principal_id, client_order_id)`, and enforces 1–128 printable bytes for both identifiers in memory and SQL.
- **Risk controls:** defines which authenticated principals have `can_submit_orders` and applies server-side limits after durable reserve and before signing.
- **Response/state:** records the same `central::PrincipalId` on canonical `hyperliquid::NormalizedOrderOutcome` values used for durable state and client responses.
- **Readiness/recovery:** includes validated auth config, proxy listener/socket state, durable store, signer identity, upstream TLS connectivity, and successful initial reconciliation before readiness.
- **Operations/deployment:** O supplies PKI/CRL lifecycle, alerting, and single-active-writer operational requirements; P alone packages Envoy and edits systemd, firewall/egress, monitoring, and all other deployment assets.

The canonical order flow remains: authenticate principal → parse → durable reserve → server risk decision → sign → submit → normalize response → durably record outcome → respond. Transport must not introduce a path around that ordering.

## Risks and resolved/open decisions

| Risk/decision | Conservative resolution |
|---|---|
| Trusting a proxy-injected header | Trust it only over a filesystem-protected Unix socket after `SO_PEERCRED` UID verification; strip it at the proxy. TCP header trust is prohibited. |
| Multiple certificate SANs or normalization collisions | Require exactly one principal URI SAN and the single canonical `central::PrincipalId` validator; no alternate normalization, case folding, or wildcard mapping. |
| Certificate revocation freshness | Use locally refreshed CRLs with monitored expiry and fail new handshakes closed when revocation data is stale; emergency registry revocation closes matching sessions. |
| Long-lived WebSockets surviving rotation | Maximum 24-hour session lifetime plus credential-specific forced close; ordinary overlap lets connections drain. |
| Bearer credential theft | Limit bearer mode to named constrained clients, store only keyed/fixed digests, deliver pepper separately, use short expiry, and migrate to mTLS. |
| Local proxy compromise | Distinct UID, strict sandbox, no signer/durable-store access, UID-checked Unix socket, and minimal injected identity. Proxy compromise remains a trusted-boundary event requiring credential revocation and host isolation. |
| DNS-based egress allowlisting drift | Update firewall destinations out of band with atomic last-known-good sets; never disable TLS hostname validation even when IP policy passes. |
| Serialized integration handoffs | W1-T lands the identity/authenticator contract and W5-T the gateway producer; T never later reopens `include/engine.hpp`. W8-I performs the sole `main.cpp`/runtime/public cutover, including post-migration transition/global-token deletion and preservation of its integration acceptance; P performs the sole deployment edit; B performs the sole CMake edit. No parallel ownership or shared-file conflict is accepted. |
| Direct in-process TLS demand | It is an explicitly non-default deployment profile and must duplicate every mTLS, SAN, revocation, timeout, rotation, and negative-test control before approval. |
| Legacy clients cannot be uniquely identified | Keep them read-only/dry-run during transition; there is no safe technical way to infer distinct principals from one shared secret. |
