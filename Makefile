# Host build: compiles the payload for your PC so the logic (scanner, copy engine, FTP/HTTP
# clients, web server) can be run and tested against a simulated console.
#
#   make            build build/copili-host
#   make asan       same, with AddressSanitizer + UBSan
#   make tsan       same, with ThreadSanitizer
#   make web        regenerate src/web_index.c from web/index.html
#   make test       run the end-to-end test-suite (needs python3)
#
# The real console build is Makefile.ps4 (needs the PS4 payload SDK).

CC      ?= cc
SRCS    := $(wildcard src/*.c)
HDRS    := $(wildcard src/*.h)
WARN    := -Wall -Wextra -Wno-unused-parameter
HOSTFL  := -std=gnu11 -g -DPKGBK_HOST -pthread $(WARN)

all: build/copili-host

src/web_index.c: web/index.html tools/embed.py
	python3 tools/embed.py web/index.html $@

web: src/web_index.c

build/copili-host: $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(HOSTFL) -O2 -o $@ $(SRCS)

build/copili-asan: $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(HOSTFL) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ $(SRCS)

build/copili-tsan: $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(HOSTFL) -O1 -fsanitize=thread -fno-omit-frame-pointer -o $@ $(SRCS)

asan: build/copili-asan

tsan: build/copili-tsan

test: build/copili-host
	python3 tests/run_tests.py build/copili-host

clean:
	rm -rf build

.PHONY: all web asan tsan test clean
