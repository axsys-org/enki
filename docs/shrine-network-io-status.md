# Shrine Network I/O Device — Implementation Status & Remaining Work

This document tracks the Enki runtime implementation of the Shrine Network I/O Device specification across Phases 0A–3 (landed on this branch) and details what remains to complete the full specification.

______________________________________________________________________

## Completed (Phases 0A–3)

### Phase 0A — Opaque Handles

- Replaced the legacy wormhole kind with a fifth PLAN value kind: opaque handles (`PL_TAG_HANDLE = 0x81` / `PL_K_HANDLE`) in normal form.
- Fail-closed on serialization, hashing, persistence (Silo/snapshots), and bytecode/SLJIT compilation (`A34`).

### Phase 0B — Monotonic Clock, Generalized Async Waits, Scoped Capabilities & Policy

- **Primops**:
  - `MonoNow` (opset 83, index 168, argc 1) — monotonic nanoseconds via `pkg/axsys/src/clock.c`.
  - `SleepMs` (opset 83, index 169, argc 1) — non-binding millisecond timer wait.
- **Runtime primitives** (`pkg/enki/src/actor.c`, `pkg/enki/include/enki/actor.h`):
  - Generalized non-binding async wait state (`ER_WAIT_ASYNC`) with refcounted completion queue, monotonic deadlines, live cancellation, and resource revocation wakeup.
  - Actor-owned resource scopes (`er_resource_new_owned`), scheduler-scoped shared capabilities (`er_resource_new_shared`), atomic `SendCaps` ownership transfer, `CloseHandle`, and administrative `er_resource_revoke` (`A18`, `A19`).
- **Network authority & TLS capability provisioning** (`pkg/enki/src/net_policy.c`, `pkg/enki/include/enki/net.h`):
  - `er_net_bind_authority` (TCP IP-prefix/port/cleartext/UDP rules + Unix path-prefix/max-permissions rules).
  - `er_net_egress_authority` (scheme/host/wildcard/IP-prefix/port rules + loopback/private/metadata SSRF guards, retainable across background threads with live revocation checks).
  - `er_net_tls_credential` (private keys never exposed to PLAN, securely wiped on close/drop) and `er_net_tls_trust_store`.

### Phase 1 — Network ABI, Generic Byte Streams & Live Cancellation

- **Primops** (opset 83, indices 170–176):
  - `NetInfo` (170), `NetStreamRead` (171), `NetStreamWrite` (172), `NetStreamFinish` (173), `NetStreamStop` (174), `NetStreamAbort` (175), `CancelWait` (176).
- **Capabilities** (`pkg/enki/src/net_abi.c`, `pkg/enki/src/net_stream.c`):
  - 22-kind `io-error` vocabulary, canonical byte-array bars (`0x01`-terminated nats), `wait-options` deadlines, and lock-free global buffer quota accounting (`er_net_buffered_bytes`).
  - Independent read/write stream caps with ring-buffer backpressure, fixed-length framing validation, atomic cancellation vs. commitment races (`A17`), repeatable EOF (`A16`), and a deterministic fake stream backend (`tests/unit/test_enki_phase1.c`).
  - Fail-closed in sandbox (`rplan_no_resources`) and WASM (`A29`).

### Phase 2 — Inbound HTTP/1.1 Server (Unix, TCP, Direct TLS & mTLS)

- **Dependency**: `libwebsockets` 4.4.5 wired via Nix (`flake.nix`, `nix/mkenki.nix`, `Makefile`).
- **Primops** (opset 83, indices 177–181):
  - `NetHttpListen` (177), `NetHttpAccept` (178), `NetHttpReply` (179), `NetHttpAbort` (180), `NetHttpClose` (181).
- **Capabilities** (`pkg/enki/src/net_http.c`, `tests/unit/test_enki_phase2.c`):
  - Dedicated LWS I/O owner thread; TCP & Unix domain socket listeners with authority/Host validation, strict RFC 9110/9112 framing checks (conflicting CL/TE, invalid CTLs, header/target/body limits, `A04`–`A06`).
  - Direct TLS & mTLS (`%required(trust-store)`) with `peer-info.tls` (SNI, ALPN, peer SHA-256 fingerprint, verified status).
  - Streaming request RX with backpressure and native incoming `Transfer-Encoding: chunked` decoding (`A07`), fixed & chunked response TX (`A08`–`A11`), single-commit reply semantics (`A10`), `immediate`/`drain` shutdown with bounded timeout (`A20`), incoming `%websocket` upgrade offer parsing, and independent body streams across `CloseHandle(exchange)`.

### Phase 3 — Outbound HTTP/1.1 Client, Verified Client TLS & SSRF Defense

- **Primops** (opset 83, indices 182–183, plus `NetHttpAbort(%outgoing)` on 180):
  - `NetHttpOpen` (182), `NetHttpAwait` (183).
  - `NetInfo` native feature set now advertises `http1`, `unix`, `direct-tls`, and `verified-client-tls` (`0` on WASM).
- **Capabilities** (`pkg/enki/src/net_http_client.c`, `tests/unit/test_enki_phase3.c`):
  - Dedicated non-blocking `poll()` client hub + off-loop DNS resolver threads.
  - Two-stage egress & SSRF defense: pre-DNS host/scheme/port check + per-resolved-IP check after `getaddrinfo` and again immediately before `connect()` (`A02`, `A15`). No automatic redirect following.
  - Always-verified OpenSSL client TLS (`SSL_VERIFY_PEER`, no skip-verify flag) with `%system` or `%provided(trust-store)` CAs, optional mTLS `client-credential`, ALPN `http/1.1`, and `X509_VERIFY_PARAM_set1_host` / `set1_ip` bound to the URL's original host/IP (`A14`).
  - Full-duplex concurrent request upload (`%none`, `%fixed(n)`, `%streamed` chunked) and early final response delivery (`A12`, e.g., early `413` while upload is still open).
  - Internal `1xx` consumption, duplicate response header preservation & hop-by-hop stripping (`A04`), `404`/`302` as normal response data (`A13`), `HEAD`/`204`/`304`, chunked response decoding with RX backpressure, distinct `%eof`/`%truncated`/`%peer-reset` (`A16`), retryable precommit `NetHttpAwait` timeouts, and end-to-end Phase 3 client ↔ Phase 2 HTTPS+mTLS server interop.

______________________________________________________________________

## Remaining Work

### Phase 4 — WebSocket Message Channels over HTTP/1.1 (`P1`)

- **Primops to add** (opset 83, indices 184–189):
  - `NetChannelOpen` `(egress-authority, url, ws-client-options) -> async result[ws-open]`
  - `NetChannelUpgrade` `(exchange, ws-accept-options) -> result[channel]`
  - `NetChannelSend` `(channel, message, wait-options) -> async result[unit]`
  - `NetChannelRecv` `(channel, wait-options) -> async result[channel-event]`
  - `NetChannelClose` `(channel, ws-close, wait-options) -> async result[unit]`
  - `NetChannelAbort` `(channel) -> result[unit]`
- **Runtime work**:
  - Server-side upgrade path on `net_http.c` (consuming the pending `%websocket` offer already parsed in Phase 2, atomic single-commit vs. `NetHttpReply` (`A10`), subprotocol/limit validation, LWS upgrade transition).
  - Client-side `ws://` / `wss://` handshake reusing Phase 3 egress/SSRF validation and verified OpenSSL TLS (`ws-client-options` embeds `client-options`).
  - RFC 6455 message framing, masking, ping/pong/control frame handling, strict UTF-8 validation for `%text` (no lossy conversion), `max-message-bytes` enforcement before buffering (`A21`, `A22`), close code/reason validation (`<= 123` bytes UTF-8, `A23`), concurrent send/recv with duplicate same-direction `%busy` (`A24`), and message-count quota for empty messages (`A25`).
  - Advertise `websocket1` in `NetInfo` on native builds.
  - Add `tests/unit/test_enki_phase4.c` covering `A21`–`A25` plus `A26` under `GC_STRESS`/`YIELD_STRESS`.

### Phase 5 — HTTP/2 & P2 Optional HTTP Additions (`P2`)

- **HTTP/2 transport** (`http2` and RFC 8441 `websocket2` feature bits):
  - Enable ALPN `h2` on inbound TLS listeners and outbound HTTPS connections (plus optional explicit `h2c` over Unix if desired).
  - Parallel multiplexed exchanges on a single connection with per-stream reset isolation and no app-level head-of-line serialization (`A28`).
  - Optional compatible outbound connection pooling (strictly keyed by scheme, normalized authority, TLS trust/client credential, and live egress policy so pooling never widens authority).
- **P2 optional HTTP primops** (`http-inform`, `http-trailers` feature bits):
  - `NetHttpInform` `(exchange, status, headers) -> result[unit]` (bounded pre-commit `1xx` emission, excluding `100`/`101`).
  - `NetHttpTrailers` `(read-stream, wait-options) -> async result[headers]` (valid after receive EOF; immutable on repeat calls).
  - `NetHttpFinishWithTrailers` `(write-stream, headers, wait-options) -> async result[unit]` (validates framing compatibility & rejects forbidden headers, `A30`).

### Phase 6 — HTTP/3 & WebTransport (`P3`)

- **HTTP/3 & QUIC** (`http3`, `websocket3`, `webtransport` feature bits):
  - UDP bind support in listener startup (enforcing `bind-authority` `allow_udp` + required TLS).
  - RFC 9114 HTTP/3 and RFC 9220 Extended CONNECT WebSocket over HTTP/3.
- **WebTransport primops**:
  - `NetSessionOpen`, `NetSessionAccept`, `NetSessionStreamOpen`, `NetSessionStreamAccept`, `NetDatagramSend`, `NetDatagramRecv`, `NetDatagramMax`, `NetSessionAwaitClose`, `NetSessionClose`, `NetSessionAbort`.
  - Unidirectional/bidirectional stream admission & flow-control credit (`A31`), bounded lossy datagram queues (`A32`), and child stream termination on session close (`A33`).

### Integration, Hardening & Userland Follow-ups

- **Reverse-proxy interop (`A27`)**: Automated integration test running an Enki Unix-socket listener behind Caddy (`reverse_proxy unix//...`) verifying dynamic HTTP, streaming bodies, and (after Phase 4) WebSockets.
- **Load, fairness & fuzzing (`A35`)**:
  - Sustained load tests with adversarially slow peers validating global 64 MiB buffer cap, scheduler fairness, and latency budgets.
  - LibFuzzer targets (`tests/fuzz/`) for HTTP/1.1 response/request header parsing, chunked transfer decoding, and (after Phase 4) WebSocket frame decoding.
- **Linux sanitizer CI**: Run full ASan and TSan suites on Linux CI (macOS 26 + Nix LLVM 21 currently blocks ASan/TSan runtime startup before `main()`).
- **Inbound listener polish**:
  - Enforce `headers_timeout_ns` / `handshake_timeout_ns` / `idle_timeout_ns` / `accept_timeout_ns` timers on idle LWS server connections (limits are parsed and validated; active socket-level timeouts can be tightened via LWS `lws_set_timeout`).
  - `Expect: 100-continue` emission on first `NetStreamRead` (currently `Expect` validation rejects unsupported values with `417`).
- **Shrine/Goo userland layer**:
  - Branded capability wrappers, `http-fetch` (concurrent upload + await + bounded read-all), `http-respond` (fixed-length reply helper), and supervisor templates for HTTP/WebSocket handler actors.
