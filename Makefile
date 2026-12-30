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
	  '  live-check-claude OUT=<dir>  After a Claude Code upgrade: calls the model and costs money; run deliberately' \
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
# first suite exists so the full gate covers them. The translator's run tests, the
# comparison check's and the model-free layers of the skills' evals are required here:
# CENTURION_REQUIRE_RUN=1 makes a missing binary or fake claude a failure. They run only in this target, never in
# `make test`, so it runs against the asan binary only with `make test-all PRESET=asan`. None calls a model.
# Every step runs even when one before it fails, quick checks first, and the
# steps that failed are listed at the end. Only a failed build stops it.
test-all: build
	@failed=""; \
	step() { name=$$1; shift; echo "== $$name"; "$$@" || failed="$$failed $$name"; }; \
	step fmt-check $(MAKE) --no-print-directory fmt-check; \
	step doc-lint $(MAKE) --no-print-directory doc-lint; \
	step sql-lint $(MAKE) --no-print-directory sql-lint; \
	step unit ctest --preset $(PRESET) -L unit; \
	step docs ctest --preset $(PRESET) -L docs; \
	step discovery scripts/check-test-discovery.sh $(PRESET); \
	step codex-guest-login scripts/test-codex-guest-login.sh; \
	step attempt-output python3 scripts/test-attempt-output.py; \
	export CENTURION_BIN=$(CURDIR)/$(BUILD_DIR)/bin/centurion CENTURION_REQUIRE_RUN=1; \
	step js2lua python3 plugins/centurion/skills/author-workflow/translate/test_js2lua.py; \
	step compare python3 plugins/centurion/skills/author-workflow/translate/test_compare.py; \
	step author-workflow-evals python3 -m unittest discover -s evals/author_workflow -t . -p 'test_*.py'; \
	step update-workflow-evals python3 -m unittest discover -s evals/update_workflow -t . -p 'test_*.py'; \
	if [ -n "$$failed" ]; then echo "test-all: failed:$$failed" >&2; exit 1; fi; \
	echo "test-all: every step passed"

fmt: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format

fmt-check: $(BUILD_DIR)/build.ninja
	cmake --build --preset $(PRESET) --target format-check

cpp-lint: build
	cmake --build --preset $(PRESET) --target tidy

doc-lint:
	doxygen Doxyfile.lint

SQLFLUFF ?= sqlfluff

# After a Claude Code upgrade. Calls the model and costs money; run deliberately. OUT is outside the checkout.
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
