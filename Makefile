CC ?= cc
CFLAGS ?= -O2

# `make run` settings (override on the command line, e.g. `make run PORT=9090`)
PORT ?= 8080
BIND ?= 127.0.0.1
PCAP ?= proxy-test.pcap
CAPTURE_FILTER = tcp port $(PORT) and host 127.0.0.1

.PHONY: all test testE bench run clean

all: proxy

proxy: proxy.c
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Werror -pthread $< -o $@

test: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 -m unittest discover -s tests -v

testE: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 -m unittest -v tests/test_proxy_extra.py

bench: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 tests/bench.py bench_results.json

# Starts the proxy together with a packet capture:
#   sudo tcpdump -i any -nn -s0 -w proxy-test.pcap 'tcp port 8080 and host 127.0.0.1'
# tcpdump is started first (as a background job of this recipe); the proxy runs in the
# foreground. Press Ctrl+C to stop both. The capture is then closed and proxy-test.pcap
# is handed back to the current user. Read it with:
#   tcpdump -nn -tttt -S -r proxy-test.pcap
run: proxy
	@sudo -v
	@sudo tcpdump -i any -nn -s0 -w $(PCAP) '$(CAPTURE_FILTER)' & \
	tcpdump_pid=$$!; \
	trap 'sudo kill -TERM $$tcpdump_pid 2>/dev/null; wait $$tcpdump_pid 2>/dev/null; \
	      sudo chown "$$(id -u):$$(id -g)" $(PCAP) 2>/dev/null; \
	      echo; echo "Capture saved to $(PCAP). Inspect it with: tcpdump -nn -tttt -S -r $(PCAP)"' EXIT; \
	trap 'exit 0' INT TERM; \
	sleep 1; \
	./proxy $(PORT) $(BIND); \
	true

clean:
	rm -f proxy
	rm -f proxy-test.pcap bench_results.json
