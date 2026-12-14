# Developer commands for the CMake presets and the local Colours guest.

PRESET ?= debug
BUILD_DIR := build/$(PRESET)

.DEFAULT_GOAL := help
.PHONY: codex-login help configure build test test-all fmt fmt-check cpp-lint doc-lint sql-lint live-check-claude clean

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
	  '  live-check-claude OUT=<dir>  After a Claude Code upgrade: calls the model, owner go-ahead only' \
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
# first suite exists so the full gate covers them. The translator's run test is
# required here: CENTURION_REQUIRE_RUN=1 makes a missing binary or fake claude a
# failure. It runs only in this target, never in `make test`, so it runs against
# the asan binary only with `make test-all PRESET=asan` (ADR-0090 section 12).
test-all: test fmt-check doc-lint sql-lint
	scripts/test-codex-guest-login.sh
	python3 scripts/test-attempt-output.py
	CENTURION_BIN=$(CURDIR)/$(BUILD_DIR)/bin/centurion CENTURION_REQUIRE_RUN=1 \
	  python3 plugins/centurion/skills/author-workflow/translate/test_js2lua.py

fmt: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format

fmt-check: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format-check

cpp-lint: build
	cmake --build --preset $(PRESET) --target tidy

doc-lint:
	doxygen Doxyfile.lint

SQLFLUFF ?= sqlfluff

# Calls the model: only on the owner's go-ahead, after a Claude Code upgrade (proposal 0020). OUT is outside the checkout.
live-check-claude: build
	@test -n "$(OUT)" || { echo "usage: make live-check-claude OUT=<dir outside the checkout>"; exit 2; }
	scripts/live-check-claude/run.sh "$(OUT)"

# Runs inside migrations/, beside its .sqlfluff: SQLFluff takes the templater only from the current directory's config.
sql-lint:
	cd migrations && $(SQLFLUFF) lint .

clean:
	rm -rf $(BUILD_DIR)

codex-login:
	@scripts/codex-guest-login.sh "$${CODEX_GUEST:-centurion-colours-codex}"
