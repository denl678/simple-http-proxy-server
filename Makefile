CC ?= cc
CFLAGS ?= -O2

SHELL := /bin/bash

PCAP ?= proxy-test.pcap

.PHONY: all proxytest test testE inspect clean

all: proxy

proxy: proxy.c
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Werror -pthread $< -o $@

# Starts ./proxy 8080 and, as soon as the subprocess is up, starts
#   sudo tcpdump -i any -nn -s0 -w proxy-test.pcap 'tcp port 8080 or tcp port 8000'
# so the capture begins when the './proxy' subprocess begins. The filter keeps
# both legs of every proxied request (client-to-proxy on :8080 and
# proxy-to-origin on :8000). Run your curl requests in another terminal (see
# README "Manual tests").
# Stop both with Ctrl+C, then read the log with:
#   tcpdump -nn -tttt -S -r proxy-test.pcap
proxytest: proxy
	@echo "proxy + tcpdump running; send requests from another terminal, e.g."
	@echo "  curl --noproxy \"\" -v -x http://127.0.0.1:8080 http://127.0.0.1:8000/index.html"
	@echo "Stop with Ctrl+C, then inspect: tcpdump -nn -tttt -S -r $(PCAP)"
	@( ./proxy 8080 & \
	   PROXY_PID=$$!; \
	   for i in $$(seq 1 50); do \
	     if echo > /dev/tcp/127.0.0.1/8080 2>/dev/null; then break; fi; \
	     sleep 0.1; \
	   done; \
	   sudo tcpdump -i any -nn -s0 -w $(PCAP) 'tcp port 8080 or tcp port 8000' & \
	   TCPDUMP_PID=$$!; \
	   trap 'kill $$TCPDUMP_PID 2>/dev/null; kill $$PROXY_PID 2>/dev/null' INT TERM EXIT; \
	   wait $$PROXY_PID )

# Readable dump of the capture produced by 'make proxytest'.
inspect:
	tcpdump -nn -tttt -S -r $(PCAP)

test: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 -m unittest discover -s tests -v

testE: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 -m unittest -v tests/test_proxy_extra.py

clean:
	rm -f proxy