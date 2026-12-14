CC ?= cc
CFLAGS ?= -O2

.PHONY: all test clean

all: proxy

proxy: proxy.c
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic -Werror -pthread $< -o $@

test: proxy
	PROXY_BIN="$(CURDIR)/proxy" python3 -m unittest discover -s tests -v

clean:
	rm -f proxy