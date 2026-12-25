CC      ?= cc
CFLAGS  ?= -O2 -g
WARN     = -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes
PREFIX  ?= /usr/local
SRC      = src/main.c src/term.c src/docker.c src/usage.c src/util.c
HDR      = src/term.h src/docker.h src/usage.h src/util.h src/dckit.h

dcdocker: $(SRC) $(HDR)
	$(CC) -std=c11 -D_GNU_SOURCE $(WARN) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

# One file that runs on any Linux of the same architecture.
static: $(SRC) $(HDR)
	$(CC) -std=c11 -D_GNU_SOURCE $(WARN) -Os -s -static -o dcdocker-static $(SRC)

# Build with memory and undefined-behaviour checks, for testing.
debug: $(SRC) $(HDR)
	$(CC) -std=c11 -D_GNU_SOURCE $(WARN) -Og -g -fsanitize=address,undefined \
		-fno-omit-frame-pointer -o dcdocker-debug $(SRC)

test: debug
	python3 tests/test_dcdocker.py ./dcdocker-debug

# Against a real daemon. Refuses to run if it has containers or volumes.
test-real: debug
	python3 tests/test_real.py ./dcdocker-debug

install: dcdocker
	install -Dm755 dcdocker $(DESTDIR)$(PREFIX)/bin/dcdocker

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dcdocker

clean:
	rm -f dcdocker dcdocker-static dcdocker-debug

.PHONY: static debug test test-real install uninstall clean
