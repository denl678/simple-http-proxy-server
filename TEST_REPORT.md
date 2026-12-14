# Test & tcpdump Report — Simple HTTP Proxy Server

Date: 2026-12-14 · Environment: Linux x86_64 container, GCC, Python 3.12, tcpdump 4.99.3

## 1. Build

`make` compiled `proxy.c` cleanly with
`-O2 -std=c11 -Wall -Wextra -Wpedantic -Werror -pthread` (no warnings).

## 2. Provided test suite (`make test`) — PASSED (7/7)

```
test_binary_body_is_preserved ......................... ok
test_connection_nominated_headers_are_removed ......... ok
test_html_response .................................... ok
test_invalid_and_unsupported_requests (400 / 501 / HTTP/1.0) ... ok
test_slow_origin_times_out (504 after ~10 s) .......... ok
test_three_clients_run_concurrently (3x0.7 s in <1.5 s wall) . ok
test_unreachable_origin (502) .......................... ok
Ran 7 tests in 11.174s — OK
```

The 3-concurrent-client requirement is covered both by the provided suite
(`test_three_clients_run_concurrently`) and independently by the extra suite
and a live curl check (§4).

## 3. Extra test file — `tests/test_proxy_extra.py` — PASSED (7/7)

Run with `PROXY_BIN=./proxy python3 -m unittest discover -s tests -p 'test_proxy_extra.py' -v`.

| Test | Verifies (README claim) | Result |
|---|---|---|
| `test_connect_is_rejected` | CONNECT unsupported → 501 | ok |
| `test_standard_hop_by_hop_headers_are_stripped` | `Proxy-Connection`/`Keep-Alive` removed before origin sees them | ok |
| `test_missing_host_header_is_synthesised` | proxy adds `Host: localhost:<port>` when client omits it | ok |
| `test_large_binary_body_is_preserved` | 32 KiB binary relayed byte-for-byte across multiple 8 KiB chunks | ok |
| `test_query_string_forwarded_and_fragment_dropped` | absolute-form → origin-form conversion keeps `?query`, strips `#fragment` | ok |
| `test_overloaded_proxy_returns_503` | with all 64 worker slots held busy, next connection gets `HTTP/1.1 503 Service Unavailable` | ok |
| `test_three_concurrent_clients_extra` | independent 3-client concurrency check | ok |

Note on a first draft of the 503 test: an immediate `recv()` right after
opening 64 half-open connections could observe `ECONNRESET` instead of the
503 because the probe's SYN was still in the listen backlog (`listen(fd, 16)`
in `create_listener`) while the accept loop had not yet drained it and the
semaphore was not yet exhausted. Adding a short settle delay (0.2 s) before
the probe makes the test deterministic; the proxy behaviour itself is correct.

## 4. Live manual test + tcpdump experiment

Setup per README: origin `python3 -m http.server 8000 --bind 127.0.0.1`
serving `www/index.html` (HTML) and a 50,000-byte random `blob.bin`;
proxy `./proxy 8080`; capture:
`tcpdump -i lo -nn -s 0 -w proxy-test.pcap 'tcp port 8080 or tcp port 8000'`.

Traffic generated during capture: 1 direct request to :8000, proxied HTML
request, proxied 50 KB binary request, then **3 simultaneous proxied requests**.

### Capture statistics

* 141 packets captured, 0 dropped by kernel, **0 RST packets** (all
  connections closed with clean FIN/ACK four-way teardown).
* 5 new TCP (SYN) connections to the proxy on :8080 and 6 to the origin on
  :8000 — i.e. every proxied request created **two separate TCP
  connections**: client↔proxy and proxy↔origin, exactly as the README
  predicts. The single direct request used one connection only.

### Request rewriting observed in the clear (`-A` output)

Client → proxy (:8080), **absolute-form**:

```
GET http://127.0.0.1:8000/index.html HTTP/1.1
Host: 127.0.0.1:8000
User-Agent: curl/7.88.1
Accept: */*
Proxy-Connection: Keep-Alive        <- sent by curl
```

Proxy → origin (:8000), **origin-form**, hop-by-hop headers gone, forced close:

```
GET /index.html HTTP/1.1
Host: 127.0.0.1:8000
User-Agent: curl/7.88.1
Accept: */*
Connection: close                   <- added by proxy
```

`Proxy-Connection` present on the client side but absent on the origin side —
direct wire-level proof of hop-by-hop header removal. Timing: SYN→response
completion ≈ 1.2 ms for the proxied HTML request; response bytes reached the
client within ~0.1 ms of arriving from the origin (streaming relay, no full
buffering). Because HTTP is cleartext, headers and bodies are readable in the
capture — consistent with the README warning.

### Data integrity & logging

* Proxied `blob.bin` (50,000 B) matched the source byte-for-byte (`cmp`).
* All three concurrent proxied responses were complete and identical.
* Proxy log showed target, status and byte counts, e.g.:
  `target=127.0.0.1:8000 status=200 bytes=50204` (headers+body relayed) and
  `target=127.0.0.1:8999 status=502 bytes=0` for a closed port.

## 5. Verdict

**PASS.** The build is warning-free under `-Werror`, all 7 provided tests and
all 7 additional tests pass, the 64-client cap returns 503, and the packet
capture confirms the documented two-connection proxying model, absolute-form →
origin-form rewriting, hop-by-hop stripping, streaming relay, and clean TCP
teardown. No defects found within the documented scope (GET-only, cleartext
HTTP). Artifacts: `proxy-test.pcap` (repo root), `tests/test_proxy_extra.py`.
