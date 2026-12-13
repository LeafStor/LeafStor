# SPDX-License-Identifier: Apache-2.0
CC ?= cc
CPPFLAGS ?=
CFLAGS ?= -O2 -g
WARNINGS = -Wall -Wextra -Wpedantic -Werror -Wconversion -Wshadow -Wstrict-prototypes
CORE = src/block.c
TESTS = tests/sim.c tests/test_block.c
HEADERS = include/leafstor/block.h tests/sim.h
OBJECT = src/object.c src/object_alloc.c src/object_format.c
OBJECT_HEADERS = include/leafstor/object.h src/object_format.h src/object_alloc.h
SPDK_APP = app/spdk_image.c app/object_image.c
CHECKS = build/test_block build/test_format build/test_object
SANITIZERS = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
SPDK_PACKAGES = spdk_event spdk_event_bdev spdk_event_accel spdk_event_sock \
	spdk_event_iobuf spdk_event_keyring spdk_sock_posix spdk_bdev_aio spdk_env_dpdk

.PHONY: all test sanitize spdk cost-experiments cost-experiment-tests clean
all: $(CHECKS)

build:
	mkdir -p build

build/test_block build/test_block_sanitize: $(CORE) $(TESTS) $(HEADERS)
build/test_format build/test_format_sanitize: src/object_format.c tests/test_format.c \
	include/leafstor/block.h $(OBJECT_HEADERS)
build/test_object build/test_object_sanitize: $(CORE) $(OBJECT) tests/sim.c \
	tests/test_object.c $(HEADERS) $(OBJECT_HEADERS)

$(addsuffix _sanitize,$(CHECKS)): CFLAGS = -O1 -g $(SANITIZERS)
$(CHECKS) $(addsuffix _sanitize,$(CHECKS)): | build
	$(CC) $(CPPFLAGS) -Iinclude -Isrc -Itests -std=c17 $(CFLAGS) $(WARNINGS) \
		$(filter %.c,$^) -o $@

test: $(CHECKS)
	@set -e; for test in $^; do ./$$test; done

sanitize: $(addsuffix _sanitize,$(CHECKS))
	@set -e; for test in $^; do ASAN_OPTIONS=detect_leaks=1 ./$$test; done

# Isolated buffered-POSIX experiment harnesses. No adapter is added to the
# production core, and these targets require neither SPDK nor a block device.
COST_IMAGE = experiments/bench_image.c
COST_FILES = experiments/bench_files.c
COST_HEADERS = experiments/bench_image.h experiments/bench_files.h
cost-experiments: build/object-cost build/object-churn
cost-experiment-tests: build/test_bench_image build/test_bench_files
	@set -e; for test in $^; do ./$$test; done

build/object-cost: $(CORE) $(OBJECT) $(COST_IMAGE) $(COST_FILES) \
	experiments/object_cost.c $(HEADERS) $(OBJECT_HEADERS) $(COST_HEADERS)
build/object-churn: $(CORE) $(OBJECT) $(COST_IMAGE) experiments/object_churn.c \
	$(HEADERS) $(OBJECT_HEADERS) experiments/bench_image.h
build/test_bench_image: $(CORE) $(COST_IMAGE) experiments/test_bench_image.c \
	include/leafstor/block.h experiments/bench_image.h
build/test_bench_files: src/object_format.c $(COST_FILES) \
	experiments/test_bench_files.c $(OBJECT_HEADERS) experiments/bench_files.h

build/object-cost build/object-churn build/test_bench_image build/test_bench_files: | build
	$(CC) $(CPPFLAGS) -Iinclude -Isrc -Iexperiments -std=c17 $(CFLAGS) $(WARNINGS) \
		$(filter %.c,$^) -o $@

# SPDK constructors must survive static linking. Keep system libraries outside
# whole-archive, following https://spdk.io/doc/pkgconfig.html.
spdk: $(CORE) $(OBJECT) $(SPDK_APP) app/object_image.h $(OBJECT_HEADERS) \
	include/leafstor/block.h config/spdk-version.env | build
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
			$(CORE) $(OBJECT) $(SPDK_APP) -o build/leafstor-spdk-image -pthread \
			-Wl,--whole-archive -Wl,-Bstatic \
			$$(pkg-config --libs $(SPDK_PACKAGES)) \
			-Wl,-Bdynamic -Wl,--no-whole-archive \
			$$(pkg-config --libs --static spdk_syslibs)

clean:
	rm -f $(CHECKS) $(addsuffix _sanitize,$(CHECKS)) build/leafstor-spdk-image
	rm -f build/object-cost build/object-churn build/test_bench_image build/test_bench_files
