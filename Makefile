# SPDX-License-Identifier: Apache-2.0
CARGO ?= cargo
export CARGO_TARGET_DIR ?= target

.PHONY: all test check spdk image-test backend-test clean
all:
	$(CARGO) build --locked

test:
	$(CARGO) test --locked

check:
	$(CARGO) fmt --all --check
	$(CARGO) clippy --locked --all-targets -- -D warnings

spdk:
	@test -n "$(SPDK_DIR)" || { echo 'Set SPDK_DIR to the pinned SPDK source build.' >&2; exit 1; }
	SPDK="$(SPDK_DIR)" PKG_CONFIG_PATH="$(SPDK_DIR)/build/lib/pkgconfig:$${PKG_CONFIG_PATH:-}" \
		$(CARGO) build --locked -p leafstor-ironspdk

image-test: all
	bash scripts/spdk-smoke.sh "$(CARGO_TARGET_DIR)/debug/leafstor-image"
	bash scripts/object-smoke.sh "$(CARGO_TARGET_DIR)/debug/leafstor-image"

backend-test: all spdk
	python3 scripts/backend-compat.py "$(CARGO_TARGET_DIR)/debug/leafstor-image" "$(CARGO_TARGET_DIR)/debug/leafstor-spdk-image"

clean:
	$(CARGO) clean
