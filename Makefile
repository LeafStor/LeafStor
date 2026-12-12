# SPDX-License-Identifier: Apache-2.0
CC ?= cc
CPPFLAGS ?=
CFLAGS ?= -O2 -g
WARNINGS = -Wall -Wextra -Wpedantic -Werror -Wconversion -Wshadow -Wstrict-prototypes
CORE = src/block.c
TESTS = tests/sim.c tests/test_block.c
HEADERS = include/leafstor/block.h tests/sim.h
SPDK_PACKAGES = spdk_event spdk_event_bdev spdk_event_accel spdk_event_sock \
	spdk_event_iobuf spdk_event_keyring spdk_sock_posix spdk_bdev_aio spdk_env_dpdk

.PHONY: all test sanitize spdk clean
all: build/test_block

build:
	mkdir -p build

build/test_block: $(CORE) $(TESTS) $(HEADERS) | build
	$(CC) $(CPPFLAGS) -Iinclude -Itests -std=c17 $(CFLAGS) $(WARNINGS) $(CORE) $(TESTS) -o $@

test: build/test_block
	./build/test_block

build/test_block_sanitize: $(CORE) $(TESTS) $(HEADERS) | build
	$(CC) $(CPPFLAGS) -Iinclude -Itests -std=c17 -O1 -g $(WARNINGS) \
		-fsanitize=address,undefined -fno-omit-frame-pointer $(CORE) $(TESTS) -o $@

sanitize: build/test_block_sanitize
	ASAN_OPTIONS=detect_leaks=1 ./build/test_block_sanitize

# SPDK constructors must survive static linking. Keep system libraries outside
# whole-archive, following https://spdk.io/doc/pkgconfig.html.
spdk: $(CORE) app/spdk_image.c include/leafstor/block.h config/spdk-version.env | build
	@set -eu; \
		test -n "$(SPDK_DIR)" || { echo 'Set SPDK_DIR to the pinned SPDK source build.' >&2; exit 1; }; \
		. ./config/spdk-version.env; \
		test "$$(git -C "$(SPDK_DIR)" rev-parse HEAD)" = "$$SPDK_COMMIT" || \
			{ echo 'SPDK revision does not match config/spdk-version.env.' >&2; exit 1; }; \
		export PKG_CONFIG_PATH="$(SPDK_DIR)/build/lib/pkgconfig:$${PKG_CONFIG_PATH:-}"; \
		pkg-config --exists $(SPDK_PACKAGES) spdk_syslibs; \
		$(CC) $(CPPFLAGS) -Iinclude -isystem "$(SPDK_DIR)" -isystem "$(SPDK_DIR)/build/include" \
			-std=c17 $(CFLAGS) $(WARNINGS) \
			$$(pkg-config --cflags $(SPDK_PACKAGES)) \
			$(CORE) app/spdk_image.c -o build/leafstor-spdk-image -pthread \
			-Wl,--whole-archive -Wl,-Bstatic \
			$$(pkg-config --libs $(SPDK_PACKAGES)) \
			-Wl,-Bdynamic -Wl,--no-whole-archive \
			$$(pkg-config --libs --static spdk_syslibs)

clean:
	rm -f build/test_block build/test_block_sanitize build/leafstor-spdk-image
