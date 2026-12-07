# Developer commands for the CMake presets and the local Colours guest.

PRESET ?= debug
BUILD_DIR := build/$(PRESET)
CODEX_GUEST := centurion-colours-codex
GUEST_CA := /home/node/codex-ca-bundle.pem

.DEFAULT_GOAL := help
.PHONY: codex-login help configure build test test-all fmt fmt-check cpp-lint doc-lint clean

help:
	@printf '%s\n' \
	  'centurion developer commands (PRESET=debug|asan|tsan|release, default debug):' \
	  '  configure  Configure the preset (re-run after changing presets or toolchains)' \
	  '  build      Build all targets' \
	  '  test       Build, run unit and docs tests, verify test discovery' \
	  '  test-all   Full pre-PR gate: test + fmt-check + doc-lint' \
	  '  fmt        Format first-party sources in place' \
	  '  fmt-check  Fail if first-party sources are not formatted' \
	  '  cpp-lint   Advisory clang-tidy over first-party sources' \
	  '  doc-lint   Doxygen documentation lint (gate)' \
	  '  codex-login  Sign in to Codex in the running Colours guest' \
	  '  clean      Remove the preset build directory'

$(BUILD_DIR)/build.ninja:
	cmake --preset $(PRESET)

configure:
	cmake --preset $(PRESET)

build: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET)

test: build
	ctest --preset $(PRESET) -L unit
	ctest --preset $(PRESET) -L docs
	scripts/check-test-discovery.sh $(PRESET)

# Integration suites are labelled "integration"; add their run here once the
# first suite exists so the full gate covers them.
test-all: test fmt-check doc-lint

fmt: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format

fmt-check: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format-check

cpp-lint: build
	cmake --build --preset $(PRESET) --target tidy

doc-lint:
	doxygen Doxyfile.lint

clean:
	rm -rf $(BUILD_DIR)

codex-login:
	@docker exec $(CODEX_GUEST) node -e 'require("node:fs").writeFileSync(process.argv[1], require("node:tls").rootCertificates.join("\n") + "\n", {mode: 0o600})' $(GUEST_CA)
	@docker exec $(CODEX_GUEST) codex login status || \
	  docker exec -it -e SSL_CERT_FILE=$(GUEST_CA) -e CODEX_CA_CERTIFICATE=$(GUEST_CA) \
	    $(CODEX_GUEST) codex login --device-auth
