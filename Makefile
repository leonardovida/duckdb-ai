PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=ai
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# DuckDB 2.0 otherwise labels even a release checkout as a dev build. That
# makes INSTALL look for httpfs and quack under a commit-specific URL.
# Only infer an exact release tag and respect explicit CI or developer overrides.
ifneq ($(wildcard $(DUCKDB_SRCDIR)/.git),)
OVERRIDE_GIT_DESCRIBE ?= $(shell git -C "$(DUCKDB_SRCDIR)" tag --points-at HEAD --list 'v[0-9]*' | grep -E '^v[0-9]+[.][0-9]+[.][0-9]+$$' | head -n 1)
endif

# The generic `test/*` filter also selects DuckDB's built-in tests because the
# unittest runner reports those with the same prefix. Keep this extension's test
# target scoped to its SQLLogic suite.
TESTS_BASE_DIRECTORY = "test/sql/"

# The shared tidy target's src/.*/ filter skips C++ files directly inside src/.
# Keep its configure step, then analyze this extension's actual source files.
# libcurl requires long ABI types; keep them and explicit printf diagnostic casts.
.PHONY: tidy-check-ai
tidy-check-ai: tidy-check
	cd build/tidy && python3 ../../duckdb/scripts/run-clang-tidy.py '$(PROJ_DIR)src/' -header-filter '$(PROJ_DIR)src/' -quiet -checks=-google-runtime-int ${TIDY_THREAD_PARAMETER} ${TIDY_BINARY_PARAMETER} ${TIDY_PERFORM_CHECKS}

# Deterministic smoke suites against local mock providers; CI runs this target after `make release`.
# Suites run in parallel. Run some of them with `make smoke SMOKE="quickstart spend"`.
.PHONY: smoke
smoke:
	python3 test/smoke/run_all.py $(SMOKE)
