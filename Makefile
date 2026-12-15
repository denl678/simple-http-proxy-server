CC ?= cc
CFLAGS ?= -O2

.PHONY: all test testE clean

all: proxy

proxy: proxy.c
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Werror -pthread $< -o $@

test: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 -m unittest -v tests/test_proxy.py

testE: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 -m unittest -v tests/test_proxy_extra.py

clean:
	rm -f proxy
	rm -f proxy-test.pcap