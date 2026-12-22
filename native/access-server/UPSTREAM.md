# Upstream provenance

The initial `native/access-server` source was imported from
`fiber-net-gateway/fiber-gateway-cpp/apps/access-server` at revision
`0fda7764bf94944aca4b674ab5ab311184703118`.

The application is maintained in this repository after the import. The reusable Fiber runtime,
HTTP, JSON/script, Nacos, CAT, and Prometheus modules are consumed from the pinned
`third_party/fiber-gateway-cpp` submodule. Updating that submodule gitlink is independent of this
historical application import revision.

The current reusable Fiber dependency is pinned at
`f332acfaf7924e07059875aa7d0bfd80f47a6670` (upstream `master`, fetched 2026-12-22). The pinned
revision carries one repository-owned compatibility patch — the glibc 2.17 regex-cache
`thread_local` destructor removal (`native/patches/0001`, see `native/patches/README.md`); the
historical TLS dynamic-credential lifetime defect
([upstream issue #41](https://github.com/fiber-net-gateway/fiber-gateway-cpp/issues/41)),
briefly patched against `f832d5458d3bfca1cefa45a4c7a6cb1cd0662f23`, is fixed upstream in `90ed153`.
The repository-owned regression
`ProxyExecutorTest.StreamsChunkedUpstreamWhoseFramingArrivesSeparatelyFromPayload` still guards
the HTTP/1 chunked split-framing fix from the application side.
The reviewed update range from the previous pin is
`f5777285829fe51134293b14c5225eb661373b2e..f332acfaf7924e07059875aa7d0bfd80f47a6670` (seven
commits, six non-merge, fast-forward, fetched 2026-12-22). Its library core is `d7ae2dd1`, which
exposes connection and TLS metadata on `HttpExchange`. `include/fiber/http/HttpConnectionInfo.h` adds
`HttpConnectionInfo` — local and remote socket addresses, a process-wide monotonic `connection_id`,
the transport kind, and the negotiated TLS version, cipher suite, SNI, and ALPN — and `HttpExchange`
gains `connection_info()`, `local_addr()`, `is_tls()`, `tls_info()`, `connection_id()`,
`connection_requests()`, and `stream_id()`. All three server protocols fill it before the handler
runs: HTTP/1 numbers the requests of a connection and ends the connection when the TLS strings cannot
be copied into the exchange pool (an allocation failure only), HTTP/2 numbers peer request streams,
and HTTP/3 numbers request streams per connection and supplies the TLS fields once the handshake has
progressed far enough. `TcpTransport` and `TlsTransport` resolve the local socket address with one
`getsockname()` per accepted connection, and `HttpTransport` adds the `local_addr()`, `is_tls()`, and
`tls_info()` virtuals with inert defaults, so existing transports compile unchanged.
`tls_protocol_version_name()` and `tls_cipher_suite_name()` return the nginx `$ssl_protocol` /
`$ssl_cipher` spellings ("TLSv1.3", "TLS_AES_256_GCM_SHA384"). `http_script` adds the constants
`$conn.local_addr`, `$conn.local_port`, `$conn.id`, `$conn.requests`, `$conn.stream_id`,
`$conn.transport`, `$tls.version`, `$tls.cipher`, `$tls.sni`, `$tls.alpn`, `$tls.session_resumed`,
and `$tls.early_data`; the `$tls.*` constants are `null` on plaintext listeners. access-server builds its own
`ScriptConnectionInfo` in `ScriptExecutionContext` because it attaches the request body, so it mirrors the
rule of upstream's two-argument `ScriptExchangeCtx` constructor: transport security decides `$conn.tls`, and
`$conn.scheme` is the request's `:scheme` or, for HTTP/1.x which has none, `https` or `http` by the serving
transport. Before this pin that rule read only `:scheme`, which reported an empty scheme and `tls=false` for
every HTTP/1.x request, TLS listener included;
`AccessRequestHandlerTest.DerivesConnectionSchemeAndTlsFromTheServingTransport` covers both listeners. The
remaining commits (`75476c1b`, `bb83dca9`, `c4b397dd`, merged as PR #59) add static-file serving with a
thread-pool file I/O path to the `lite_nginx` application; that code belongs to the `lite_nginx` target and is
not linked into access-server. No other access-server source needed adapting: the rest of the product reads
the exchange through unchanged accessors and names none of the new constants. `native/patches/0001` still
applies unchanged because the range does not touch `src/script/std/RegexCache.cpp`.
The reviewed update range from the previous pin is
`676fe1f41440fadded2df5be6503d8c25de6f9da..f5777285829fe51134293b14c5225eb661373b2e` (one
non-merge commit, fast-forward, fetched 2026-12-11). `f5777285` adds the script constant
`$req.host` and its validator `fiber::http::http_normalize_host` (`include/fiber/http/HttpHost.h`,
`src/http/HttpHost.cpp`, collected by the recursive source glob): nginx `ngx_http_validate_host`
semantics extended with port validation (decimal digits in 0–65535), RFC 3986 reg-name / IP-literal
character validation, and empty-literal rejection. `$req.host` is the lower-cased, port-less request
Host with one trailing dot removed, cached at its first use; a missing or invalid Host yields an
empty string. It removes no API and changes no existing behavior: the `ExchangeConstExtension`
change only adds a constant, and `native/patches/0001` still applies unchanged because the commit
does not touch `src/script/std/RegexCache.cpp`. access-server adopts it as an additive script
constant, covered through the real handler and proxy executor by
`AccessRequestHandlerTest.ExposesNormalizedReqHostToRouteScripts` and
`ProxyExecutorTest.ForwardsNormalizedReqHostAsUpstreamHost`; configurations that do not name
`$req.host` compile and behave as before. Project matching keeps the repository-owned `HostMatcher`
validator: it is the Java `HostMatchNameFetcher.validateHost` port required by the Java
compatibility baseline, and `http_normalize_host` is strictly stricter than it on malformed Host
values (non-numeric or out-of-range ports, characters outside the reg-name set, malformed IP-literal
brackets) while both agree on every well-formed Host. The two validators are therefore not
interchangeable for routing; `AccessRequestHandlerTest.KeepsJavaHostValidationWhenReqHostIsRejected`
records the difference.
The reviewed update range from the previous pin is
`f7f04ea121d0aebe5a17c0e566646a6c8dd15627..676fe1f41440fadded2df5be6503d8c25de6f9da` (fifty-one
non-merge commits, fast-forward, fetched 2026-12-07). Its behavioral core is three clusters.
HTTP/2 inbound compliance (PR #57, `90ae8aa7`/`1ee05e5c`): HPACK decode callbacks return an explicit
`DecodeStatus` instead of side-channel `IoErr` flags, inbound connection errors funnel through one
`InboundResult` action (continue / GOAWAY with code / immediate close), stream-level header
semantic rejection is deferred to header-block completion so the HPACK dynamic table stays
synchronized across rejected blocks and CONTINUATION frames (RFC 9113 §4.3), indexed-header
validation flags are precomputed into the HPACK tables, and Huffman literal decode no longer
double-scans. QUIC robustness, distilled from the quic-interop-runner matrix (PR #58): the client
handshake PTO stays armed against silent servers with a raised probe budget (backoff capped
exponential), an anti-deadlock PTO arms on an empty Handshake space, and client ACK-only Initial
datagrams are padded to the RFC 9000 §14.1 minimum; in-flight bytes are released when
packet-number spaces are discarded and requeued PTO frames keep their packet numbers;
unconfirmed 1-RTT packets are dropped after authentication (RFC 9001 §5.7) so a lost Finished can
still retransmit; PING stays the only datagram-breaking PTO probe frame; a consumed MTU-probe
`MessageTooLarge` no longer escalates to a connection close; UDP GSO falls back to individual
datagrams on `EIO`, and dual-stack datagrams to v4-mapped peers send `IP_PKTINFO`/`IP_TOS` keyed
by the effective transmission family, restoring ECN and explicit source addresses.
`QuicUdpEndpoint` keeps `EndpointOptions`/`ServerAdmissionOptions` but loses the legacy `Options`
aggregate, the per-endpoint I/O batch and wakeup budget fields (now static constants), and
server-side `preferred_address` advertisement (client-side parsing remains). `e65dd91a` turns
`AddressResolveResult`/`EndpointResolveResult` into plain value types with inline storage (sixteen
records, 256-byte canonical name), deleting `init()`/`release()`/`valid()` and the resolver
result-option knobs; access-server adapted exactly one site — `AccessDnsService::resolve` drops
the removed `AddressResolveResult::init()` allocation gate. The qlog machinery (`QuicQlog*`,
`Http3ServerOptions::qlog`) exists only under `FIBER_ENABLE_QLOG` and the quic-interop-runner
binaries only under `FIBER_BUILD_QUIC_INTEROP` (both off in this build), and the additive TLS
surfaces — `TlsClientParam::cipher_suites` preference, NSS keylog callbacks on both param types,
HTTP/3 keylog forwarding — default to inert; access-server sets none of them, so online listeners
keep their TLS behavior. `native/patches/0001` still applies unchanged and stays bound to the new
pin.
The reviewed update range from the previous pin is
`913c898beac1db28464d8fcb992b349c3cc08374..f7f04ea121d0aebe5a17c0e566646a6c8dd15627` (three
non-merge commits, fast-forward). It lands two HTTP shutdown/timeout fixes and unified header size
limits across all three HTTP versions: `9f3a3d9c` (upstream issue #54) adds
`Http3ServerOptions::header_timeout` (default `10s`, covering frame headers, skipped unknown
frames, and HEADERS decoding so half-open HTTP/3 streams cannot stall idle reclamation or graceful
shutdown) and removes the unused `Http3ServerOptions::body_timeout` in favor of caller-supplied
`HttpExchange::read_body()` timeouts; `7c5859cf` (upstream issue #52) fixes an HTTP/2
`State::Closing` deadlock when the connection send window is exhausted on EOF or connection-error
GOAWAY by withdrawing queued unencoded sends and rejecting new stream sends after outbound close;
and `f7f04ea1` unifies default header limits across HTTP/1, HTTP/2, and HTTP/3 to 32 KiB per
header field/line and 136 KiB per header list/section (`include/fiber/http/HttpHeaderLimits.h`),
renaming the HTTP/2 and HTTP/3 limit knobs to `max_header_field_size` and `max_header_list_size`,
switching `Http1HeaderParseBuffer` growth to fixed `large_size` chunks (8 KiB init + 4 × 32 KiB)
with `MessageTooLarge` mapping on `HeaderTooLarge`, advertising `SETTINGS_MAX_HEADER_LIST_SIZE` /
`SETTINGS_MAX_FIELD_SECTION_SIZE`, and enforcing RFC 9113 layered HPACK discard +
`RST_STREAM`/`GOAWAY(ENHANCE_YOUR_CALM)` on HTTP/2 and `H3_EXCESSIVE_LOAD` on HTTP/3.
`AccessServer` stages its HTTP/1, HTTP/2, and HTTP/3 endpoints with default header limits and
timeouts without referencing the removed/renamed fields, so online listeners inherit the 10s
HTTP/3 header timeout and unified 32 KiB / 136 KiB header caps automatically; no access-server
source adaptation was needed, and `native/patches/0001` still applies unchanged and stays bound to
the new pin.
The reviewed update range from the previous pin is
`aae472c775ba801c8e0f5ae1b36b3e2697ae9dd6..913c898beac1db28464d8fcb992b349c3cc08374` (fifteen
non-merge commits, fast-forward). Its behavioral core is three library improvements: script GC and
text conversion become `noexcept` and zero-copy (`0ecb59f1`: `Allocator`, `JsValue`, `GcHeap`, and
GC APIs are marked `noexcept`, throwing `gc_string_to_utf8(..., std::string &)` overloads are
removed in favor of `noexcept` `gc_string_utf8_view`, and `node_as_text`/`node_json_to_string` in
`fiber/script/std/NodeText.h` return a borrowed `std::string_view` backed by `NodeTextScratch`);
CAT collector transport fixes queue desync on batched partial writes when priority frames arrive
and changes `CatClientOptions::collector_write_timeout` from `1000ms` to `0` by default — waiting
for socket writability under backpressure without disconnecting, matching the official CAT Java/C
clients, while positive timeouts remain accepted (`7475ed3d`); and `http_script`'s
`HttpClientFuncs` replaces `std::string` staging with `IoBuf`/`IoBufChain` plus additive
`form_encoded_size`/`form_encode_into` helpers in `fiber/common/util/UrlForm.h` (`5af9c8f8`). The
remaining commits add upstream CI/Docker/README assets, pass `-fexperimental-library` for libc++
`jthread`/`stop_token` in `cmake/SelectToolchain.cmake` (`643c2829`), guard `__has_feature` for
GCC in `tests/support/AllocFailure.h` (`442d5616`), sequence compression test calls (`855b4bb6`),
and ignore `.openidea` (`913c898b`). Access-server adapted its three `node_as_text` sites:
`EdgeFunctionLibrary` (`set_header_fn`, `add_header_fn`, `add_cookie_fn` use `NodeTextScratch`
with no `std::string` staging, and `send_two_fn` mirrors upstream `ResponseFuncs`),
`AccessScriptRuntime::evaluate_template` appends the returned view into `output`, and
`EdgeFunctionLibraryTest` drops the removed fallback; `AccessServerConfig` does not override
`collector_write_timeout`, so online CAT senders inherit the `0` default automatically, and
`native/patches/0001` still applies unchanged and stays bound to the new pin.
The reviewed update range from the previous pin is
`47d847858fcdc26054bf12f55c65d44807781d0d..aae472c775ba801c8e0f5ae1b36b3e2697ae9dd6` (ten
non-merge commits, fast-forward). Its behavioral core is QUIC version 2 (RFC 9369) and QUIC
version negotiation including compatible version negotiation (RFC 9368): wire-version constants
(initial salt, HKDF labels, Retry integrity statics, and permuted long-header type bits) move into
`QuicVersionSpec` (`include/fiber/quic/QuicVersion.h`, `035baaea`/`b25b6be1`); endpoints now
advertise and admit `{v1, v2}` by default (`QuicUdpEndpoint::Options::supported_versions`,
`Http3ServerOptions::quic_supported_versions`) with RFC 9368 incompatible version negotiation,
`version_information` (`0x11`) downgrade validation, version-bound address validation tokens and
client cache keys (`b1406d4a`/`d3d836b7`), and single mid-handshake compatible version upgrades
without an extra round trip (`1095e563`/`af848254`/`84559b7f`/`3bbde9a1`, enabled by default with
`compatible_version_negotiation = true` and `Http3ClientConnection`'s `[v2, v1]` preference
starting from v1). The remaining commits add `Set-Cookie` and duplicate response field-line
encoding coverage across QPACK/HPACK/h3/h1/gzip (`362b7c20`) and refresh the upstream READMEs
(`aae472c7`). `AccessServer` stages `Http3Endpoint` without narrowing `quic_supported_versions`,
so HTTP/3 listeners now accept both QUIC v1 and v2 with compatible version negotiation out of the
box; the signature change on `quic_create_address_token`/`quic_validate_address_token` is unused
here, no access-server source adaptation was needed, and `native/patches/0001` still applies
unchanged and stays bound to the new pin.
The reviewed update range from the previous pin is
`8277303c0a664fe88f9a2b9ab345312dc90c36f3..47d847858fcdc26054bf12f55c65d44807781d0d` — not a
fast-forward: upstream rewrote `master` in full (the two pins share no common ancestor) to redact
internal hostnames from the history, so the old-lineage hashes cited in the paragraphs below are
superseded by content-equivalent commits on the rewritten line. The tree difference between the
two pins is exactly one line — `feature/fiber-lib-h3-fin-strand.md` names
`lingxi-manager.internal.example.com` where it named the internal production hostname. No library
source, public header, or build change; access-server needed no adaptation, and
`native/patches/0001` still applies unchanged and stays bound to the new pin.
The reviewed update range from the previous pin is
`34dc642614bf00366a610b073874a4505c831239..8277303c0a664fe88f9a2b9ab345312dc90c36f3` (a single
non-merge commit, fast-forward). `8277303c` is an internal `http_script` cleanup: the
`$conn.remote_addr` constant now renders through `IpAddress::to_string_view` into a
`kMaxTextLen` buffer instead of the hand-rolled `inet_ntop` family/byte selection, and an
unrenderable address still yields `null`. No public header change; access-server needed no
adaptation.
The reviewed update range from the previous pin is
`625f0b469db78b2527498dbd1e79e343234f2b97..34dc6426` (fifteen non-merge commits, fast-forward).
Its behavioral core is the noexcept JSON codec rework (`fd96c61b`): `json::OutputSink` and
`json::Generator` are `noexcept` end to end, allocation failure surfaces as a `Result` error
instead of a propagating `bad_alloc`, and the codec grew streaming primitives
(`json::StringSink`, `string_begin`/`string_end`, `bytes_written`, a `MAX_STACK = 128` container
nesting bound). `Base64` moves to a two-phase allocation-free API
(`base64_encoded_size`/`base64_encode_into`, `base64_decoded_size`/`base64_decode_into`,
replacing the removed `std::string` overloads); access-server adapted its two decode sites —
the route base64 body (`ProjectConfigCompiler`) and the validator payload
(`NativeValidatorProtocol`) now precheck `base64_decoded_size`, so an oversize response body is
rejected before its decoded bytes are allocated — and its four local `OutputSink` subclasses
collapse onto upstream `json::StringSink`, except the frame-capped `AccessControlProtocol` sink,
which keeps its cap and gains the `bad_alloc`-returns-`false` guard. `d9a03dd2` moves the
no-content response rule (HEAD, 204, 304) into `HttpExchange`: body writes on such responses are
discarded at the exchange layer, HTTP/2 no longer sends DATA frames on a HEAD response, and the
built-in error pages answer HEAD like GET; access-server had no own no-content handling and
needed no change. `339c6cb1` defaults QUIC endpoint UDP sockets to no `SO_REUSEADDR`; the h3
listener opts into `reuse_port` explicitly and the boss-mode socket handoff is unaffected. The
`http_script` commits bound `req.readJson`/`req.readBinary`/`proxyPass` bodies by a GC heap
limit (`e2794218`, `8664a7a0`, `112406fd`), encode large JSON responses into `IoBufChain` as
they are produced (`bb55be5e`, `22ee426a`), decode query strings without throwing (`6d61431a`),
and answer HEAD/204/304 from scripts (`ce394e1e`) — all inside the edge-function engine, with no
console, wire, or publication change. The remaining commits are codec internals made noexcept
(`Utf`, `JsonLex`, `JsonDecode`, `JsonPath`, `ab26ad3c` unfinished-token rejection, `0655a82d`
ending the held-token rescan per chunk), allocation-free websocket handshake (`89aeb863`) and
script host functions (`83347a6e`), and OOM-injection test support (`tests/support/AllocFailure.h`).
The reviewed update range from the previous pin is
`4a5f12b8b374045975e21410e3987447a550043e..625f0b469db78b2527498dbd1e79e343234f2b97` (seven
non-merge commits, fast-forward). Its behavioral core is the script constant model rework
(`03ea19bf`): request constants (`$header`/`$query`/`$cookie`/`$path`) are no longer prepared and
bound per package — `ConstPackage` compiles (type, normalized name, precomputed hash) into each
constant's callable, `ScriptExchangeCtx` resolves values against request state at first access
and memoizes them in a pool-backed open-addressing table, and one ctx can serve scripts compiled
against different packages (including a mid-request configuration-generation swap).
`prepare_constants`/`bind_*` disappear in favor of `set_path_vars` + `resolve_constant`, and
`$path.<name>` compiles only when the name is declared to the compile scope's path-variable span.
The repository's edge-function library (this change set) composes that model directly:
`RouteScriptExtension` with an empty path-variable span and HTTP directives disabled yields the
untruncated `$header`/`$query`/`$cookie` reads of the v1 execution contract. `625f0b46` fixes the
defect that rebind exposed: `set_path_vars()` now resets the whole constant memo (unlinking
single entries would break the linear-probe chains), so when several candidate patterns capture
the same variable name, each candidate's condition observes its own capture instead of a value
memoized from an earlier candidate — `AccessRequestHandlerTest.PathVarConditionSeesEachCandidatesOwnCapture`
is unsealed to guard it (previously `GTEST_SKIP`ed against the old pin). `e06e4ab0` reworks
`encode_set_cookie` around an injected allocator returning a `string_view` (the removed
`std::string&` overload could throw `bad_alloc` inside the `noexcept` host function); access-server
adapted in one place: `EdgeFunctionLibrary`'s `ctx.addCookie` encodes into a 4096-byte stack
buffer per RFC 6265 6.1, refuses oversize cookies (the script observes `false`), mirroring
upstream's `add_cookie_fn`. The remaining commits are additive or internal: `a0b39c18` adds a
zero-allocation `to_string_view` to `IpAddress`/`SocketAddress`, `e24161a1`/`2f65e513` scope
clang-tidy runs, and `7ee40abe` records the dynamic-constant design doc.
The reviewed update range from the previous pin is
`f28838ff6f6a2e9ee0ca685fb84e346c087952d9..4a5f12b8b374045975e21410e3987447a550043e` (a single
test-only commit, fast-forward): `TlsStreamFdTest`'s `heap_in_use()` now gates `mallinfo2` on
`__GLIBC_PREREQ(2, 33)` and falls back to `mallinfo` on older glibc — the 32-bit counters only
wrap past 2 GiB in use, far beyond the deltas the trickled-handshake test inspects, and the
probe still vetoes allocators invisible to glibc (jemalloc, ASan) by skipping. `fiber_tests`
therefore compiles again on glibc < 2.33 hosts, where the
`TrickledHandshakeRecordStaysInOneWireBuffer` probe now also runs instead of being unreachable.
No library source or public header changes; access-server needed no adaptation.
The reviewed update range from the previous pin is
`56534432cd695653206b759ac33b7603783f2226..f28838ff6f6a2e9ee0ca685fb84e346c087952d9` (five
non-merge commits, fast-forward). Its behavioral core is the linear-time regex engine `d5047f4a`
(PR #50): an in-tree port of RE2's architecture with no external dependency — parser/simplifier,
Pike VM, BitState, OnePass, lazy DFA with a non-failing degraded path, `RegexSet`, a multi-literal
`LiteralSet`, a streaming `Scanner`, UTF-8 and byte modes, RE2 syntax minus lookaround,
backreferences, and `\p{...}`; patterns are capped at 64 KiB and resource exhaustion surfaces as
an error rather than a silent non-match (WAF-oriented; OWASP CRS is the acceptance corpus). The
script stdlib registers the two functions that previously had a reserved placeholder:
`strings.match(text, pattern)` and `strings.findAll(text, pattern)`, backed by a per-thread
128-entry LRU compile cache and per-thread scratch, so route scripts gain them automatically
through `StdLibrary` with no per-call compile cost in the hot path.
The second core is the `HttpBodySpec` rework (PR #48, `a42b6705`/`8c1826c3`/`af5a35b7`):
`Chunked` is folded into `Stream` — unknown-length content that HTTP/1 frames with chunked
transfer coding (close-delimited only when answering an HTTP/1.0 request) and HTTP/2/3 delimit by
end of stream — and the new `Raw` kind carries tunnel bytes that are not HTTP content (after an
HTTP/1 101 or a 2xx answering CONNECT). Inbound h2/h3 CONNECT requests now surface
`request_body_spec() == Raw()`, and a 101/2xx-CONNECT response must use `Raw`: `Stream()` on a
1xx status is rejected (`must_not_have_body`), and `Raw()` on anything but a tunnel-opening
status is rejected on h1 and h2/h3 alike.
Access-server adapted to the new API in three sites: `select_proxy_request_body_spec` returns
`Stream()` where it returned `Chunked()` (identical HTTP/1-upstream chunked wire framing, the
same rename upstream applied to `proxy_core::detect_request_body`); the WebSocket handshake
response (101 upgrade / extended-CONNECT 2xx) sends `Raw()` instead of `Stream()` so the tunnel
bytes stay out of HTTP content framing; and the test fixtures/port assertions follow
(`ProxyExecutorTest`'s fake upstream 101 uses `Raw()`, its chunked-response fixture uses
`Stream()`, `script_body_supported` coverage gains the `Raw` rejection). Everything else in the
range is internal to the pinned modules (h1 exchange-IO tunnel validation, h2/h3 CONNECT raw
plumbing, gzip writer raw exclusion, script `http.request` CONNECT handling) or additive test
coverage (`c09d9b16`).
The reviewed update range from the previous pin is
`47e71f6cb34b01d20ff866dc3c274be16a368fe1..56534432cd695653206b759ac33b7603783f2226` (eight
non-merge commits, fast-forward). Its behavioral core is two memory bounds on slow peers, a TLS
read-path optimization, and two QUIC wire fixes. Buffered body pipes now coalesce trickled reads
(`d36d2fc3`): each read used to stay pinned in its own read-sized block while buffered bytes stayed
below `low_water`, so an upstream or client trickling 5-byte reads held ~400 MB per pipe (~640 MB
for TLS-sized slices); sparse nodes are now copied into a uniquely owned tail buffer, bounding
pinned storage at 16x the buffered bytes plus one coalesce buffer. access-server's default
(non-`flush`) proxy request and response pipes run in buffered mode, so this applies to ordinary
proxied bodies. The TLS handshake now reads into the same inbound buffer as the connected phase
(`a4967a17`): a handshake record split over K segments previously pinned K x 32 KiB before
authenticating anything (one peer could hold ~512 MiB of address space per connection within the
handshake timeout). `StreamFd::read_would_block()` and `ensure_read_observation()` (additive
`detail` API) let both TLS phases skip reads a short read proved would only return EAGAIN
(`a037892e`), and TLS connections observe half-closes from the handshake on. QUIC FIN-only STREAM
frames now carry an explicit LEN=0 (`783b233c`; an omitted LEN swallowed any following frames or
padding), and GSO is enabled only after `getsockopt(SOL_UDP, UDP_SEGMENT)` succeeds on the running
kernel (`56534432`): a binary built with the header but run on a pre-4.18 kernel previously sent
each GSO buffer as one oversized datagram, stalling HTTP/3. The remaining commits make `run_tidy.sh`
pick the clang-tidy release matching the toolchain and record the clang-tidy 22 findings. Public
headers move +54/-16, all under `net/detail` and either additive or private `TlsStreamFd` members.
Access-server needed no source adaptation for this update.
The reviewed update range from the previous pin is
`512ef8a73a653d951ea80d9f3ccc095545577319..47e71f6cb34b01d20ff866dc3c274be16a368fe1`. Its
behavioral core is a pair of HTTP/1 data-plane fixes. The header parse buffer now tracks view
lifetime per storage (`193d189f`): a head larger than the initial arena that forced a grow freed
the storage still backing parsed header/method/URI views — a use-after-free reachable from one
crafted request — and a line ending exactly at the arena boundary aborted the process at a
non-NDEBUG assertion (deterministic remote DoS); the removed `retain_prefix` API is replaced by
`note_view`/`pin_viewed_storage`, both unused by access-server. The post-response unread-body
drain on HTTP/1 server connections is now bounded by `header_timeout` instead of waiting forever
(`73d22ebf`) — the exact window access-server's early-response paths (route-level 404/502, script
errors) leave open on a stalled client. The script engine eliminates its int64 UB with Java-parity
semantics (`2a778af0`: `INT64_MIN % -1` SIGFPE-killed the process from a one-line config script;
`math.floor`/`substring`/`repeat` now saturate like Java's `(long)double` through the new
`script/Numeric.h` helper) and bounds `http.request` response bodies at `maxResponseSize`
(default 8 MiB) plus a 16-run informational-response cap, both surfaced as catchable script
errors (`a6cbe76e`). QUIC stream teardown now derives its terminal `IoErr` from the close source
(`ba4cb2e6`, `cae1351a`: peer close/stateless reset → ConnReset, idle timeout → TimedOut, local →
Canceled) so parked and late IO report one label; access-server's canceled/failed classification
keys on its own `when_any` ordering rather than these codes, so only the error codes carried in
stage events become more accurate. The h3 client no longer aborts the whole request when a write
fails on a peer STOP_SENDING (`47e71f6c`): writes reject with BrokenPipe while the response stays
readable — the upstream half of the fix behind this repo's `Http3EarlyResponseCancelTest` flake
(the write path previously discarded an already-arrived head). The residual ~6% race was in this
repo's test, which tore the exchange down before its detached reader was joined; the test now
joins the reader with a `WaitGroup` before the exchange leaves scope (300 consecutive runs green;
the pre-fix pin flaked ~15/100, the intermediate pin ~6-7/100). The range also lands a TLS
reassembly fix for handshake headers split across records (`3ec85182`), Prometheus dynamic
series with strict family LRU behind an additive registry API (PR #44, `cafbb05b`; access-server
uses plain series), response-trailer ordering assertions (`bf4efc4e`), QUIC crypto-input
buffer-chain perf (`0689d1af`), and QUIC congestion/teardown test coverage. Public headers move
+80/−5 with the one removal unused here; `QuicStream::close`/`QuicStreamRecvQueue::stop_receiving`
gained defaulted terminal-error parameters. Access-server needed no source adaptation for this
update.
The reviewed update range from the previous pin is
`feb9ae15600b5293623d6db3337db2066d595d23..512ef8a73a653d951ea80d9f3ccc095545577319`. Its
behavioral core is the HTTP/3 early-response cancellation code change
(`fix(http3): stop unread request bodies with H3_NO_ERROR`): when a handler finishes with a
complete response and an unread request body remains, the STOP_SENDING now carries
`H3_NO_ERROR` (256) instead of `H3_REQUEST_CANCELLED` (268), per RFC 9114 §4.1 semantics of
preserving the complete response; the aborted-response path still resets the send direction with
`H3_REQUEST_CANCELLED`. The range also lands QUIC transport fixes (Version Negotiation parsing
without the fixed bit, in-flight packet tracking across congestion resets, handshake failure on
out-of-order CRYPTO below an already-fed level, rejection of a QUIC ServerHello without
supported_versions), QUIC performance rework (crypto input through buffer chains, connection-ID
hash caching, intrusive output-frame lists with IoBuf-owned payloads), script GC heap
statistics, and a repo-wide clang-tidy rollout (infrastructure plus per-module batches; no
intended behavior change). Interop verification on this pin: Chrome QUIC receives
STOP_SENDING(256) and resets with 256 within ~3ms, but the fetch/XHR hang itself persists —
Chrome never surfaces the early response while the reset upload is unfinished, independent of
the app error code. Access-server needed no source adaptation.
The previous reviewed range from its predecessor pin is
`f2e330bc16fbb6cf7499b824de9931b0ece60a13..feb9ae15600b5293623d6db3337db2066d595d23`. It fixes
the CAT client's write-only collector transport — the root cause of the 2026-10-02 CAT blackout
on 172.28.2.111, where a collector disconnect under benchmark load went unnoticed for hours
while every local counter stayed green. Collector connections now keep read and terminal
callbacks armed even with an empty send queue: peer EOF (including a write-half-close), read
errors, and terminal events fail the connection and wake the reconnect controller, which
reconnects with exponential backoff that only resets after a connection survives
`reconnect_max_delay` (a collector that accepts and immediately closes can no longer keep the
client on an immediate-retry loop). Unsolicited collector bytes are drained with a fixed
per-turn read budget; intentional shutdown and Router-driven switches detach the callbacks
before closing and do not count as failures. New counters `connection_failures`,
`read_failures`, and `peer_closes` land in `CatClientStats` and the heartbeat detail
(access-server does not yet export them to `/metrics`). Known boundary, recorded upstream: the
subscriptions detect peer closure, not a silently forwarding black hole; periodic connection
rotation remains a possible future hardening. Access-server needed no source adaptation — the
change is internal to the CAT module and additive to its stats.
The previous reviewed range from its predecessor pin is
`fab35402f3a5ddf4b78ade82d187a9d89972b244..f2e330bc16fbb6cf7499b824de9931b0ece60a13`. It lands
the HTTP/2 send-lifetime fix for the coroutine-destruction assert on in-flight response-body
writes (`0f71cc77`, with its root-cause report) and then rebuilds the H2 outbound path on top of
it: sends are queued from the stream when an operation arms (`b3c35ebd`), reduced to shared
frame-encoder operations with DATA sends shared per connection (`6cdf3fad`, `aa3db2a8`),
withdrawn when close abandons them (`02e17bde`), encoded on the pump into the in-flight chain
(`9f832500`) with the DATA end flag kept past encoding (`c213c158`), H2 I/O is driven from
transport readiness (`760f320f`) and inbound is pumped before outbound (`f2e330bc`). The range
also reworks the TLS data path: `TlsStreamFd` seals batches of records per write (`8b95cae0`,
`72f49378`) and TLS 1.3 records without staging the plaintext (`be3f3097`), frames connected-phase
records off one contiguous wire buffer and opens them in place (`c55b263`, `a4612e5d`), counts
buffered plaintext as read readiness (`b41a6e3c`), releases unflushed output when closing
(`b34e2b0d`), and drains its sealed output on its own (`03e290ee`) — the write side becomes
self-draining, so no transport keeps a reference to a caller's chain past `try_writev` and
`abandon_pending_io` disappears. `TlsCredential` becomes a refcounted handle with copy/move
semantics (`f76f3f68`); `TlsServerHandshakeConfig::add_credential(TlsCredential)` takes the
handle by value (the handshake holds its own reference — the replacement for the removed
`shared_ptr` owning overload) and `add_borrowed_credential(const &)` is the explicit borrow.
Handshake engine state is held by value (`90ea37b4`, `23a73445`), the handshake-phase split by
role (`06c8569f`), and the engine headers leave the public include tree. The readiness API
folds: `has_pending_read`/`has_pending_write` are removed in favor of pure-virtual
`read_ready()`/`write_ready()` on `HttpTransport` (`1e57f2fd`, `4efc4af2`). QUIC stops using a
peer stream the attach callback retired (`d4bdde31`) and releases the handshake engine after the
handshake (`64d163fc`); dead `ServerHttp2Push` is deleted (`645899ea`).
Access-server adapted to the handle model: `UpstreamTlsClientIdentity` holds its
`net::TlsCredential` by value instead of `unique_ptr`, and `TlsCertificateStore` (plus the
rotation test callback) stages the selected credential via `add_credential(*selected)` — the
handshake keeps the material alive past snapshot reclamation exactly as the aliasing
`shared_ptr` overload did, while the snapshot itself remains reclaimable. Static-credential
tests pass `&*credential` to `configure_ctx`. The suspended-handshake rotation regression no
longer includes the engine header that left the public tree; it encodes its ClientHello through
the public codec (`tls_encode_client_hello` + `TlsKeyExchange` + a hand-built plaintext record)
and observes material lifetime through the kept handle's `use_count()` instead of an aliasing
`weak_ptr`.
The previous reviewed range from its predecessor pin is
`270035b7707b8d3825e31eca2d1c67d1da1ef640..fab35402f3a5ddf4b78ade82d187a9d89972b244`. It adds
mutable request-phase accessors on `HttpExchange` (non-const `request_headers()`,
`request_header_refs()`, `uri()`) with the documented contract — pool-copying `set()`/`add()`
only, protocol-control names frozen, first-wins refs maintained by the caller — which
access-server uses to rewrite the Host header to the cluster-stripped form in test mode, and
caches an `accept-encoding` request-header ref used by gzip negotiation as an absent
short-circuit.
The complete reviewed range from the original import pin is
`0fda7764bf94944aca4b674ab5ab311184703118..270035b7707b8d3825e31eca2d1c67d1da1ef640`.
It removes the obsolete upstream `apps/access-server`, adds Nacos hostname and bounded service
status APIs, system resolver/multi-nameserver support, client TLS identities and HTTP/1 pool
affinity, a cancellable Happy Eyeballs connector, and a reusable public HTTP gzip response writer
shared by lite-nginx and repository-owned access-server. The script exchange now permits a request
local response-writer decorator. The complete range also validates and scans DNS record sections
without materializing unrelated records beyond the configured retention limit, coalesces
overlapping Prometheus collections onto one stable shard-snapshot generation, and moves
Fiber-internal HTTP, QUIC, DNS, and script implementation headers out of the public include tree.
An earlier reviewed delta splits TLS context material (certificate chain, private key, trust store)
from per-connection policy: `TlsContext` becomes role-neutral and is created by a synchronous
factory, connection policy moves to `TlsClientConnectionOptions`/`TlsServerConnectionOptions`, and
SSL objects are created from handshake parameters with credential references held for the
connection lifetime. Access-server was migrated to the new TLS APIs in the same change; no wire
contract changes were required. The delta also replaces the script engine's libm `pow`/`fmod` uses
with self-contained correctly-rounded equivalents so `fiber_lib` references no libm symbol newer
than GLIBC_2.2.5. The latest reviewed delta moves TLS policy out of the TLS parameter objects and
into the transports that drive handshakes: `TlsClientParam`/`TlsServerParam` become borrowed
handshake-time views (client identity material under `TlsClientSecurity`, `string_view` names,
span-based ALPN, no handshake timeout), `HttpServerOptions` moves to its own public header with
`tls` now an `HttpServerTlsOptions` value, and HTTP/1 client connections take an optional
`HttpClientTlsOptions` instead of an always-present `TlsClientParam`. Servers and clients now
advertise their own fixed ALPN protocol sets, `TlsTransport` receives its TLS param at
`handshake()` rather than `create()`, and `TlsTransportKind`, `TlsNewSessionOps`, the ClientHello
address/transport fields, and `TlsServerHandshakeConfig::select_alpn` are removed. The tip commit
adds a process-wide `TrustStore::system_default()` cache used to fall back to system trust roots
when verifying clients. The latest reviewed delta rewrites the HTTP server stack around a
`Server`/`Endpoint` lifecycle: endpoints (`Http1Endpoint`, `Http2Endpoint` with optional HTTP/1
negotiation over TLS, `Http3Endpoint` sharing the TCP listener's port with server-side GOAWAY
drain) are staged on a `Server` before one `start()` and torn down via `stop()`/`stop_and_wait()`,
and the legacy `HttpServer`/`Http3Server` trio is deleted. On the client side it adds multiplexed
HTTP/2 connection pools with a reuse fast path and surfaced dial failures, a protocol-agnostic
`ClientHttpExchange` entry point, and per-`connect()` client parameters: connect options move out
of connection state, `HttpClientTlsOptions` names become borrowed `string_view`s, and the shared
pool grouping components are renamed `HttpConnectionGroupKey`/`HttpConnectionPoolAffinity`.
HTTP/2 server connections are sharded into per-loop workers with keepalive collapsed to one
`read_timeout` and idle h2 server connections retired. Access-server was adapted to the rewritten
server lifecycle, per-call connect parameters, and renames in the same change (runtime listener
staging via `http::Server` + typed endpoints, proxy upstream dialing, and test/benchmark fixtures);
no wire contract changes were required. The latest reviewed delta (from pin
`dfa5676c0a4e186767372ea5d2e1dd5573ba925a`) lands the four defects formerly patched under
`native/patches/` directly upstream with their root-cause reports and Fiber-side regression
tests: HTTP/1 chunked bodies whose framing spans transport reads (`09dd0ef`), the HTTP/3
terminal FIN stranded behind inflight body extents — including a superset that re-queues
stranded send work on stream ACKs and keepalive backlog (`3ccecc4`) — the HTTP/2 terminal-only
body write not consuming the borrowed chain's completion marker (`d968408`), and QUIC awaiter
resumes made retraction-safe against hard coroutine destruction by moving them to the
cancellable local defer queue (`1e30624`). The delta also scopes the h2 drain test's options
and adds an all-protocol benchmark retest. Access-server needed no source adaptation for this
update: every change is either internal to the pinned modules or additive
(`ChunkedBodyParser::payload_remaining`). The latest reviewed delta (from pin
`e9a804053b14c206ed4a4fcd3b89e9a6789387a2`) hardens the QUIC and HTTP gate machinery and
splits the HTTP/3 connection along its roles. Idle HTTP/3 server sessions are retired with a
GOAWAY after a new default-off `Http3ServerOptions::idle_connection_timeout` — a policy
distinct from QUIC liveness, since a session always holds four long-lived control streams, so
only the HTTP/3 layer can tell it has no work — and the QUIC keepalive interval is capped at
half the negotiated idle timeout in both directions. Both stream gates fix the same departure
defect: a waiter signaled with credit or capacity that departs before its posted resume runs
now frees its slot through `detach_waiter()`, waking the remainder instead of letting
successors sleep to their deadlines (QUIC stream credit and HTTP/2 capacity alike), awaiter
completion becomes irreversible so a completed waiter can never be parked again, and the HTTP
connection registries read the next node before the drain callback, so an HTTP/1 connection
whose `request_drain()` tears the session down synchronously can no longer leave the shutdown
traversal reading freed memory. QUIC connection state is funneled through one
`transition_state` (two close paths previously forgot to wake handshake waiters, parking
coroutines until their own timeout or a destructor assertion), the handshake wait queue moves
into `QuicHandshakeGate`, local-stream admission moves out of `QuicConnection` into
`QuicLocalStreamGate` behind a pure attach-status query (`None`/`Busy`/`Canceled`) with new
connection Ops hooks (`on_active_request_count_change`, and `on_capacity_change` widened to
stream attach and detach in both directions), idle-timeout closes go through `enter_closed()`,
and state observers dispatch after transition bookkeeping. In the core, `IntrusiveList`
becomes a sentinel-anchored self-unlinking ring whose hooks unlink themselves on destruction,
the five hand-kept park/resume awaiters consolidate into one `WaitAwaiter` primitive, and the
shared `Http3Connection` class is deleted in favor of the server owner and client impl
embedding one private `Http3ControlStreams` component. The delta also hardens the upstream
test harness (detached pool handlers and the idle h2 client close watcher are awaited before
teardown) and records the drain use-after-free and an ASan sweep in its defect-report docs.
Access-server needed no source adaptation for this update: every change is internal to the
pinned modules or additive, and the only public-header addition it does not yet configure is
the default-off idle retirement option. The latest reviewed delta (from pin
`7e6930fc6b432c9f5575d969d14d249a2587dc0d`) flips that default on:
`Http3ServerOptions::idle_connection_timeout` now defaults to 70 seconds, so sessions sitting
with no request running are retired with a GOAWAY out of the box (zero still disables it),
matching the HTTP/2 endpoint's idle retirement. Access-server stages its HTTP/3 endpoint
without configuring the option, so idle HTTP/3 sessions are retired after 70 seconds by
default; no source adaptation was needed. The latest reviewed delta (from pin
`7da6926ee410fcd6ccdd9b50c44c5638cbc61eb8`) rewrites `HttpConnectionGroupKey` around a single
`make(host, port, scheme, optional pinned IP)` factory — `from_name`/`from_ip`/`HostKind` are
gone, and an IP literal combined with Https is rejected because SNI cannot carry a literal
(RFC 6066 §3). Access-server adapted in three product decisions: static https upstreams that
resolve to an address literal compile to a pinned dial under a synthetic DNS-shaped name
(`<ip-with-dashes>.<port>.ip.invalid`, RFC 2606 reserved TLD) with the literal address pinned
into the key; Nacos instances registered as a 443 address literal dial pinned under the
sanitized service name (instances with no DNS-valid name are skipped and counted by the new
`invalid_upstream` discovery event); and script URL targets build the key from the URL host.
A pinned HTTPS dial (either form) carries no name context to authenticate the peer with, so
the handshake sends no SNI and skips peer verification — Java-gateway parity, recorded here as
an accepted security trade-off (named https upstreams keep their verification modes:
default LEGACY_INSECURE, optional SYSTEM_CA/CUSTOM_CA). The delta also removes
`HttpConnectionPoolAffinity`/`UpstreamTlsTransportProfile` pool isolation: connections are now
pooled under the base key, so during the window where a pool still holds leases created under
an older TLS profile generation, requests may reuse a connection negotiated with the previous
TLS parameters. The window is bounded by pool draining and self-heals on the next dial; an
upstream follow-up is planned to restore a discriminator. zlib 1.3.2's deflate core moves
in-tree (`src/compression/`, compiled into `fiber_lib`, with the streaming
`fiber/compression/GzipEncoder.h` public header), removing
`fiber_prepare_zlib_target()`/`FIBER_ZLIB_SOURCE_DIR`/`ZLIB::ZLIBSTATIC`; repository gzip
encoding now uses the streaming encoder and tests verify round-trips through the
`FiberZlibReference` reference objects. `http_script::HttpUpstreamConnection` gains a
`host_header()` pure virtual that access-server implements with the URL-target authority.
The remaining delta items are internal to the pinned modules: persistent epoll in
edge-triggered mode, nginx-style posted-next continuation scheduling, TLS record padding
across nodes, HTTP/1 header timeouts counted from the first byte, idle upstream connections
closed by the peer dropped from the pool, and the QUIC endpoint error-teardown lifecycle. The
latest reviewed delta (from pin `0c56be5fc9e9e106a45b219e49739fedfbaf31b1`) implements the
Efd/RWFd single-loop fd-ownership refactor (`feature/efd_rwfd_refactor.md`): a fd is operated by
exactly one current event loop at any moment, readiness subscriptions fire only on
`Unknown/Blocked → Ready` transitions, RWFd `read`/`write` lambdas always execute and record the
I/O result instead of being readiness-gated, and EventLoop's stop-notification subsystem
(`StopEntry`, `register_stop`/`unregister_stop`) is removed in favor of the close-before-stop
fd-ownership contract — `AcceptFd::close()` defers the waiter wake through a DeferEntry owned by
the awaiter, arming paths refuse a stopping loop with `Canceled`, and the post-stop poller check
asserts no fd remains registered. Loop handover becomes an explicit public protocol:
`TcpStream`/`TlsTcpStream`/`HttpTransport`/`Http1ClientConnection` gain
`detach_for_handover()`/`adopt_loop()` plus `read_ready()`/`write_ready()` and idle
state observation, and the HTTP/1 pool's cross-thread remote return moves from per-entry
`NotifyEntry` posts to a steal-journey state object carried by the returned lease.
`HttpExchange::ResponseChannelClosedAwaiter` is re-derived from the shared `WaitAwaiter` (its
`completed()` query is gone); since `WaitAwaiter::complete()` settles `completed()` at the io
fire instant while the resume is only queued, `when_any` could observe two completed
alternatives at resume time — the delta's follow-up fix `518a7ee` relaxes the winner scan to
the lowest completed index (matching `find_ready`'s arm-time order), which aborts the
WebSocket-over-H2 relay tests otherwise. Access-server adapted in one place:
`ProxyExecutor::execute` now orders the relay task ahead of the channel-closed watch in its
`when_any`, because the lowest-index tie-break must let a finished relay (which closes the
response channel in the same stack) be recorded `Completed` instead of `Canceled`; a lone
channel close still records `Canceled`. The range also moves the poller event batch and its
dispatch cursor into `Poller` (`Poller::wait` takes only a deadline, `dispatch()` consumes the
batch; a Fiber-internal breaking change — access-server does not use the Poller API). No
application source was synchronized back from
upstream as part of this dependency update; the historical import revision above remains
unchanged.

The 2026-09-27 delta replaces BoringSSL's TLS protocol engines with Fiber's in-tree TLS 1.2/1.3
record, handshake, certificate, and ticket engines, including QUIC integration; BoringSSL remains
the crypto provider. It adds P-384 ECDHE, AEAD record bounds checks, per-message handshake limits,
a ten-certificate chain cap, alert interoperability fixes, and TLS fuzz/interop harnesses.
`TlsClientHelloView` moves to `fiber::tls`. Server session tickets now require an explicit
`TlsTicketService`; access-server does not configure one, so downstream connections use full
handshakes without ticket resumption. Existing TLS version and verification policy remain selected
by the product configuration; interoperability must be checked independently of unit tests.

`IoBufChain` resolves its node cache through the current EventLoop instead of storing a pool
pointer. Metrics collection and body piping no longer accept a node pool. All product chain use
and destruction remain on the owning request/collection loop. `HttpTransport` now exposes
append-only `readv` and consuming `writev`; transport test doubles were migrated with bounded
partial reads. `Task::operator co_await` becomes rvalue-only, EventLoopGroup storage is private,
DNS cache upserts take caller time, HTTP/3 attach/header send share a deadline, and route-pattern
errors become returned values. Access-server now checks the matcher insertion result, preserving
its existing invalid-path rejection before snapshot publication.

Dynamic server certificate selection now returns an aliasing shared pointer to the immutable
identity and supplies it to the owning `add_credential` overload that upstream added for issue #41
(`90ed153`); upstream holds that owner in net-layer handshake staging rather than the copied engine
config. The worker hazard still
protects snapshot lookup; the handshake config independently pins just the selected identity after
snapshot reclamation. This adds reference-count operations per handshake, no extra control-block
allocation, PEM parsing, or per-request overhead. Config destruction releases the owner on success,
failure, and cancellation; QUIC releases it at the handshake done-transition. Regression coverage also
stalls a handshake while rotation reclaims the old snapshot, then verifies release after peer close.
The CMake integration supplies Fiber's test support directory to its embedded Nacos and Prometheus
tests. Production script-corpus differential verification and final cutover gates remain unfinished;
this dependency upgrade does not claim production compatibility.

The import preserves upstream source, tests, fixtures, documentation, scripts, and the example
environment file. Repository-integration changes replace upstream-relative test-support includes,
wire the application into `native/CMakeLists.txt`, and update build paths in the copied docs.

The Java compatibility baseline remains `ploto-gateway` revision
`22c2bf543b96b52c0ccecd4ceb07d4911c502f45`. Preserve `LICENSE.upstream` and update this file when
intentionally synchronizing application code from upstream.
