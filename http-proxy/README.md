# Simple HTTP Proxy Server

A teaching proxy written in C using POSIX TCP sockets. It forwards unencrypted HTTP GET requests from a client to the HTTP origin named in the absolute-form request target, then relays the response bytes back to the client.

## Build and run

On WSL Ubuntu 24.04:

```sh
sudo apt update
sudo apt install build-essential python3 tcpdump
make
make test
./proxy 8080
```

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

Start a controlled origin in one terminal:

```sh
mkdir -p www
printf '<h1>Proxy test</h1>\n' > www/index.html
python3 -m http.server 8000 --bind 127.0.0.1 --directory www
```

Start the proxy in another terminal, then request the page and a binary asset:

```sh
./proxy 8080
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/index.html
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/favicon.ico -o /tmp/favicon.ico
```

The second request returns 404 unless the asset exists; put a local image in `www/` and request its actual path to verify binary transfer. For an unreachable-target check, request a closed local port:

```sh
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8999/
```

Expected outcomes: successful requests relay the origin status and body; a refused origin connection produces 502; a slow origin that sends no response within the timeout produces 504. `make test` automates normal HTML/binary transfers, hop-by-hop header removal, malformed and unsupported requests, unreachable targets, a delayed origin, and three concurrent clients.

## tcpdump experiment

Install tcpdump if needed, identify interfaces with `ip -br address`, and capture the local test ports (use `-i any` in WSL; local connections may appear on loopback):

```sh
sudo tcpdump -i any -nn -s 0 -w proxy-test.pcap 'tcp port 8080 or tcp port 8000'
```

Run one direct request and one proxied request while capturing:

```sh
curl --noproxy "*" http://127.0.0.1:8000/index.html -o /dev/null
curl --noproxy "" -x http://127.0.0.1:8080 http://127.0.0.1:8000/index.html -o /dev/null
```

Stop tcpdump with Ctrl+C. Inspect the capture with:

```sh
tcpdump -nn -r proxy-test.pcap
tcpdump -nn -A -r proxy-test.pcap 'tcp port 8080 or tcp port 8000'
```

Expected interpretation: direct access has one TCP connection between client and origin. Proxied access has two separate TCP connections: client-to-proxy and proxy-to-origin. The client sends an absolute-form request target to the proxy; the proxy sends origin-form to the origin. HTTP is unencrypted, so request headers and response content may be visible in the capture. Record the observed connection setup, request/response timing, and byte counts; do not treat capture-file packet sizes as application payload bytes without accounting for TCP/IP headers and retransmissions.

## Test evidence from this implementation session

The proxy was compiled with GCC using `-std=c11 -Wall -Wextra -Wpedantic -Werror -pthread`. Local tests passed for HTML and binary relaying, 400/501 responses, unreachable-origin 502, three concurrent delayed requests (about 0.7 seconds wall time for three 0.7-second handlers), and a slow-origin 504 after about 10 seconds. Request logs included target, status, and byte count. No packet capture was produced in this session because tcpdump was not available. Repeat the test and tcpdump procedure in the WSL environment and use those observations in the course report; do not present the local timing observations as a direct-versus-proxy measurement.

## Limitations

Only GET over cleartext HTTP is implemented. Request bodies, upgrades, HTTPS, persistent client connections, full RFC header validation, authentication, destination allowlists, and distributed deployment hardening are out of scope. An upstream timeout after response bytes have already been relayed results in the connection closing; the client may observe a truncated body. The project is intended for controlled course experiments, not production use.