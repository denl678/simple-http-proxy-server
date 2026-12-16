# Simple HTTP Proxy Server

A teaching proxy written in C using POSIX TCP sockets. It forwards unencrypted HTTP GET requests from a client to the HTTP origin named in the absolute-form request target, then relays the response bytes back to the client.

## Build and run

On WSL Ubuntu 24.04:

```sh
sudo apt update
sudo apt install build-essential python3 tcpdump
make
make test
```

Two ways to start the proxy:

```sh
make run        # proxy on 127.0.0.1:8080 + packet capture (proxy-test.pcap), see "tcpdump experiment"
./proxy 8080    # proxy only, no capture
```

`make run` first starts `sudo tcpdump -i any -nn -s0 -w proxy-test.pcap 'tcp port 8080 and host 127.0.0.1'` in the background (sudo asks for your password once) and then runs `./proxy 8080` in the foreground. Press Ctrl+C once: the proxy stops, tcpdump is closed cleanly and `proxy-test.pcap` is handed back to your user. `make run PORT=9090 BIND=0.0.0.0` changes the port / bind address (the capture filter follows `PORT`).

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

`www/` already contains the test files (`index.html`, `blob.bin`, `testImage.png`). Start a controlled origin in one terminal:

```sh
python3 -m http.server 8000 --bind 127.0.0.1 --directory www
```

Start the proxy in another terminal (`make run`, or `./proxy 8080`) and send the requests below from a third terminal. Every request goes through the proxy (`-x http://127.0.0.1:8080`); `--noproxy ""` stops curl from bypassing it for localhost. Screenshots of every test are in `docs/screenshots/`, named after the HTTP status code they show.

### 200 OK: HTML, binary and image transfer

```sh
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/index.html
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/blob.bin
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/testImage.png
```

> **Note on the binary and image requests:** curl refuses to print binary data to the terminal. For `blob.bin` and `testImage.png` it shows `Warning: Binary output can mess up your terminal ...` followed by `client returned ERROR on write of ... bytes` and `closing connection`. This is curl protecting the terminal, **not a proxy error**: the proxy log still shows `status=200` with the full byte count (50203 and 113293 bytes, i.e. body plus response headers). To receive the data intact, save it and compare it with the source:
>
> ```sh
> curl --noproxy "" -x http://127.0.0.1:8080 http://127.0.0.1:8000/blob.bin -o /tmp/blob.bin && cmp www/blob.bin /tmp/blob.bin
> curl --noproxy "" -x http://127.0.0.1:8080 http://127.0.0.1:8000/testImage.png -o /tmp/testImage.png && cmp www/testImage.png /tmp/testImage.png
> ```

### 400 Bad Request: malformed requests

```sh
printf 'GET /index.html HTTP/1.1\r\nHost: 127.0.0.1:8000\r\n\r\n' | nc 127.0.0.1 8080          # relative-form target
printf 'GET http://127.0.0.1:8000/index.html FTP/1.0\r\n\r\n' | nc 127.0.0.1 8080                # wrong protocol version
printf 'GARBAGE\r\n\r\n' | nc 127.0.0.1 8080                                                 # not an HTTP request line
```

### 501 Not Implemented: unsupported method, CONNECT / HTTPS

```sh
curl --noproxy "" -v -x http://127.0.0.1:8080 -X POST http://127.0.0.1:8000/index.html
printf 'CONNECT example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n' | nc 127.0.0.1 8080
```

### 502 Bad Gateway: unreachable target

Nothing listens on port 8777, so the proxy's connection attempt is refused:

```sh
curl --noproxy "" -v -x http://127.0.0.1:8080 http://127.0.0.1:8777/
```

### 504 Gateway Timeout: two different timeouts

1. **Origin accepts the connection but never responds** (10-second I/O timeout). `nc` plays a silent origin on port 9001 for 12 seconds:

   ```sh
   (sleep 12 >/dev/null 2>&1 & exec nc -l 127.0.0.1 9001) & \
   time curl --noproxy "" -s -o /dev/null -w 'code=%{http_code}\n' -x http://127.0.0.1:8080 http://127.0.0.1:9001/
   ```

2. **connect() timeout** (5 seconds). The address `10.255.255.1` is expected to silently drop the SYN, so the TCP handshake never completes (the result depends on your routing; on a host with no route to it you may get an immediate 502 instead):

   ```sh
   time curl --noproxy "" -s -o /dev/null -w 'code=%{http_code}\n' -x http://127.0.0.1:8080 http://10.255.255.1:9002/
   ```

Expected outcomes: successful requests relay the origin status and body; requests the proxy rejects (400, 501) get the error response immediately and **no connection to any origin is opened**; a refused origin connection produces 502; a silent origin produces 504 after about 10 s and a dropped SYN produces 504 after about 5 s. The proxy log (`target=... status=... bytes=...`) and the origin log must agree with this: after all the tests above, the origin on port 8000 has logged only the three successful `GET` requests (see `docs/screenshots/log_origin_port8000.png`); the 400, 501, 502 and 504 requests never reach it because the proxy filters or fails them itself. `make test` automates normal HTML/binary transfers, hop-by-hop header removal, malformed and unsupported requests, unreachable targets, a delayed origin, and three concurrent clients.

### Direct-versus-proxy measurement (optional)

`make bench` (or `PROXY_BIN=./proxy python3 tests/bench.py`) starts its own origin and proxy, fetches 20 B / 50 kB / 113 kB / 5 MiB objects directly and through the proxy, and measures 1 to 50 simultaneous clients. Results are written to `bench_results.json` (median and p95 latency, requests per second).

## tcpdump experiment

Install tcpdump if needed (`sudo apt install tcpdump`). `make run` starts the capture together with the proxy; it is equivalent to running

```sh
sudo tcpdump -i any -nn -s0 -w proxy-test.pcap 'tcp port 8080 and host 127.0.0.1'
```

(`-i any` because in WSL local connections may appear on loopback). The filter records the **client-to-proxy** connection on port 8080. Every request in the manual tests above is sent through the proxy; there is no direct (proxy-bypassing) request in this experiment.

While the capture is running, send the requests from the manual tests (HTML, binary, image, and the error scenarios). Stop everything with Ctrl+C, then read the capture with:

```sh
tcpdump -nn -tttt -S -r proxy-test.pcap
```

To watch the packets live, right after you send a request to the proxy, open **another terminal** and run:

```sh
sudo tcpdump -i any -nn -tttt -S 'tcp port 8080 and host 127.0.0.1'
```

Expected interpretation: every request is one TCP connection between client and proxy: three-way handshake (`S`, `S.`, `.`), a `P.` segment carrying `GET http://127.0.0.1:8000/...` (absolute-form target), a `P.` segment with the `HTTP/1.x <status>` line and then the body in 8192-byte segments for large files, and a clean `F.`/`F.`/`.` teardown with no `R` (reset) flags. Error responses (400, 501, 502, 504) are short `HTTP/1.1 <code> ...` segments of about 66-70 bytes; the 504 cases show the long gaps (about 10.2 s and 5.0 s) between request and response. HTTP is unencrypted, so request headers and response content are readable in the capture. Record the observed connection setup, request/response timing, and byte counts; do not treat capture-file packet sizes as application payload bytes without accounting for TCP/IP headers and retransmissions.

> The tcpdump screenshots in `docs/screenshots/tcpdump_*_of_3.png` are only excerpts: the full output (151 packets captured, 0 dropped by the kernel) was too long to fit on screen. The complete capture showed no anomalies.

## Test evidence from this implementation session

The proxy was compiled with GCC using `-std=c11 -Wall -Wextra -Wpedantic -Werror -pthread`. Local tests passed for HTML and binary relaying, 400/501 responses, unreachable-origin 502, three concurrent delayed requests (about 0.7 seconds wall time for three 0.7-second handlers), and a slow-origin 504 after about 10 seconds. Request logs included target, status, and byte count. No packet capture was produced in this session because tcpdump was not available. Repeat the test and tcpdump procedure in the WSL environment and use those observations in the course report; do not present the local timing observations as a direct-versus-proxy measurement.

## Limitations

Only GET over cleartext HTTP is implemented. Request bodies, upgrades, HTTPS, persistent client connections, full RFC header validation, authentication, destination allowlists, and distributed deployment hardening are out of scope. An upstream timeout after response bytes have already been relayed results in the connection closing; the client may observe a truncated body. The project is intended for controlled course experiments, not production use.
