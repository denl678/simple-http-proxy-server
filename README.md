# Simple HTTP Proxy Server

A teaching proxy written in C using POSIX TCP sockets. It forwards unencrypted HTTP GET requests from a client to the HTTP origin named in the absolute-form request target, then relays the response bytes back to the client.

## Build and run

On WSL Ubuntu 24.04:

```sh
sudo apt update
sudo apt install build-essential python3 tcpdump netcat-openbsd
make
make test
./proxy 8080
```

Makefile targets: `make` (build), `make test` (full automated suite, including three concurrent clients), `make testE` (extra tests only), `make proxytest` (`./proxy 8080` plus a tcpdump capture that starts as soon as the proxy subprocess begins; see *tcpdump experiment*), `make inspect` (readable dump of `proxy-test.pcap`), `make clean`.

By default the listener is bound only to `127.0.0.1`. To test from another computer or VM on a trusted lab network, explicitly bind an appropriate interface, for example:

```sh
./proxy 8080 0.0.0.0
```

Do not expose this educational proxy to an untrusted network. It does not authenticate clients or restrict destination hosts. Stop it with Ctrl+C.

## Supported behavior and design

- Accepts HTTP/1.0 or HTTP/1.1 GET with an absolute `http://host[:port]/path` target. HTTPS and CONNECT are not supported.
- Resolves the target host and connects to the specified port (default 80). Converts the request target to origin-form and supplies a Host header if one was absent.
- Removes standard hop-by-hop request headers and headers named by the client's Connection header, then asks the origin to close its connection. Other end-to-end request headers are forwarded.
- Streams the response unchanged in 8 KiB chunks, so binary response bodies are supported. It does not buffer the complete response.
- Message framing is determined by the origin's HTTP response framing (for example Content-Length or chunked transfer coding), with TCP EOF as the final termination signal. The proxy closes the client connection when the origin closes. Persistent client connections and pipelining are not supported.
- Request headers are limited to 65,536 bytes. Response bodies have no configured size limit. Each accepted client is handled by a detached thread, with up to 64 active clients; additional connections receive 503.
- Client/header and origin I/O have a 10-second timeout; each origin TCP connection attempt has a 5-second timeout. DNS resolution uses the system resolver and is not covered by the connect timeout.
- Logs include local timestamp, destination host and port, response status (or generated error status), and bytes relayed to the client.

## Manual tests

The `www/` directory is already prepared with `index.html`, `blob.bin` (a 50,000-byte random binary) and `image.png`. Start a controlled origin in one terminal:

```sh
python3 -m http.server 8000 --bind 127.0.0.1 --directory www
```

Tip: to watch the tcpdump capture live, right after you send a request to the proxy open `sudo tcpdump -i any -nn -tttt -S 'tcp port 8080 or tcp port 8000'` from another terminal — packets appear as they are sent instead of only after the capture file is closed. Alternatively use `make proxytest` (see below), which starts `./proxy` and tcpdump together.

Start the proxy in another terminal (`make proxytest` also works — it launches `./proxy 8080` and starts `sudo tcpdump -i any -nn -s0 -w proxy-test.pcap 'tcp port 8080 or tcp port 8000'` as soon as the proxy subprocess begins), then request the page, the binary blob, and the image:

```sh
./proxy 8080
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/index.html
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/blob.bin -o /tmp/blob.bin && cmp www/blob.bin /tmp/blob.bin && echo BINARY-OK
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/image.png -o /tmp/image.png && cmp www/image.png /tmp/image.png && file /tmp/image.png && echo IMAGE-OK
```

Expected: 200 responses whose bodies match `www/` byte-for-byte (`cmp` prints nothing and the `*-OK` markers appear); `file` should still identify `/tmp/image.png` as PNG image data.

Bad-request scenarios (the proxy must reject these before contacting the origin):

```sh
# Method not supported -> 501 Not Implemented
curl --noproxy "" -v -x http://127.0.0.1:8080 -X POST http://127.0.0.1:8000/index.html

# CONNECT (used for HTTPS tunneling) -> 501 Not Implemented
printf 'CONNECT example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n' | nc 127.0.0.1 8080   # curl cannot send CONNECT; use nc
openssl s_client -connect 127.0.0.1:8080 </dev/null   # HTTPS via this proxy fails: CONNECT is rejected

# Relative-form target (not absolute-form) -> 400 Bad Request
printf 'GET /index.html HTTP/1.1\r\nHost: 127.0.0.1:8000\r\n\r\n' | nc 127.0.0.1 8080

# Malformed request line / wrong version token -> 400 Bad Request
printf 'GET http://127.0.0.1:8000/index.html FTP/1.0\r\n\r\n' | nc 127.0.0.1 8080
printf 'GARBAGE\r\n\r\n' | nc 127.0.0.1 8080
```

For an unreachable-target check, request a closed local port:

```sh
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8999/
```

Expected outcomes: successful requests relay the origin status and body; a refused origin connection produces 502; a slow origin that sends no response within the timeout produces 504; unsupported methods (POST/CONNECT, hence HTTPS) produce 501; relative-form targets and bad request lines/versions produce 400. `make test` automates normal HTML/binary transfers, hop-by-hop header removal, malformed and unsupported requests, unreachable targets, a delayed origin, and three concurrent clients.

## tcpdump experiment

Install tcpdump if needed and identify interfaces with `ip -br address` (use `-i any` in WSL; local connections may appear on loopback). The simplest way is the Makefile target, which starts `./proxy 8080` and begins the capture as soon as the proxy subprocess is up:

```sh
make proxytest
# equivalent to, run automatically after ./proxy starts:
# sudo tcpdump -i any -nn -s0 -w proxy-test.pcap 'tcp port 8080 or tcp port 8000'
```

In another terminal (with the origin from *Manual tests* running), send proxied requests while capturing — an HTML page, a binary blob, an image, and the bad-request scenarios:

```sh
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/index.html -o /dev/null
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/blob.bin -o /tmp/blob.bin && cmp www/blob.bin /tmp/blob.bin && echo BINARY-OK
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/image.png -o /tmp/image.png && cmp www/image.png /tmp/image.png && echo IMAGE-OK
curl --noproxy "" -s -o /dev/null -w '%{http_code}\n' --max-time 5 -x http://127.0.0.1:8080 -X POST http://127.0.0.1:8000/index.html   # expect 501
printf 'GET /index.html HTTP/1.1\r\nHost: 127.0.0.1:8000\r\n\r\n' | nc 127.0.0.1 8080    # relative-form -> expect 400
printf 'GET http://127.0.0.1:8000/index.html FTP/1.0\r\n\r\n' | nc 127.0.0.1 8080         # wrong version -> expect 400
```

If you want to see packets immediately after each request instead of waiting for the file, open `sudo tcpdump -i any -nn -tttt -S 'tcp port 8080 or tcp port 8000'` in another terminal while the proxy is running.

Stop the capture (and the proxy) with Ctrl+C. To see the log, inspect the capture with:

```sh
tcpdump -nn -tttt -S -r proxy-test.pcap
```

Expected interpretation: every proxied request shows two separate TCP connections: client-to-proxy (:8080) and proxy-to-origin (:8000). The client sends an absolute-form request target to the proxy; the proxy sends origin-form to the origin. Rejected requests (501/400) show only the client-to-proxy connection — no second connection to the origin appears, confirming the proxy rejects them before forwarding. HTTP is unencrypted, so request headers and response content may be visible in the capture. Record the observed connection setup, request/response timing, and byte counts; do not treat capture-file packet sizes as application payload bytes without accounting for TCP/IP headers and retransmissions.

## Test evidence from this implementation session

The proxy was compiled with GCC using `-std=c11 -Wall -Wextra -Wpedantic -Werror -pthread`. Local tests passed for HTML and binary relaying, 400/501 responses, unreachable-origin 502, three concurrent delayed requests (about 0.7 seconds wall time for three 0.7-second handlers), and a slow-origin 504 after about 10 seconds. Request logs included target, status, and byte count. No packet capture was produced in this session because tcpdump was not available. Repeat the test and tcpdump procedure in the WSL environment and use those observations in the course report; do not present the local timing observations as a direct-versus-proxy measurement.

## Limitations

Only GET over cleartext HTTP is implemented. Request bodies, upgrades, HTTPS, persistent client connections, full RFC header validation, authentication, destination allowlists, and distributed deployment hardening are out of scope. An upstream timeout after response bytes have already been relayed results in the connection closing; the client may observe a truncated body. The project is intended for controlled course experiments, not production use.