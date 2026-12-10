# Developer commands for the CMake presets and the local Colours guest.

PRESET ?= debug
BUILD_DIR := build/$(PRESET)

.DEFAULT_GOAL := help
.PHONY: codex-login help configure build test test-all fmt fmt-check cpp-lint doc-lint sql-lint clean

help:
	@printf '%s\n' \
	  'centurion developer commands (PRESET=debug|asan|tsan|release, default debug):' \
	  '  configure  Configure the preset (re-run after changing presets or toolchains)' \
	  '  build      Build all targets' \
	  '  test       Build, run unit and docs tests, verify test discovery' \
	  '  test-all   Full pre-PR gate: test + fmt-check + doc-lint + sql-lint' \
	  '  fmt        Format first-party sources in place' \
	  '  fmt-check  Fail if first-party sources are not formatted' \
	  '  cpp-lint   Advisory clang-tidy over first-party sources' \
	  '  doc-lint   Doxygen documentation lint (gate)' \
	  '  sql-lint   SQLFluff (sqlite dialect) over migrations/ (gate)' \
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
test-all: test fmt-check doc-lint sql-lint
	scripts/test-codex-guest-login.sh
	python3 scripts/test-attempt-output.py

fmt: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format

fmt-check: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format-check

cpp-lint: build
	cmake --build --preset $(PRESET) --target tidy

doc-lint:
	doxygen Doxyfile.lint

SQLFLUFF ?= sqlfluff

sql-lint:
	$(SQLFLUFF) lint migrations

clean:
	rm -rf $(BUILD_DIR)

codex-login:
	@scripts/codex-guest-login.sh "$${CODEX_GUEST:-centurion-colours-codex}"
