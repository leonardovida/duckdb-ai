# Repository Instructions

This repository contains the `ai` DuckDB extension (repository name duckdb-ai). Keep changes scoped,
source-backed, and validated against the local DuckDB extension tooling.

## Project Layout

- `src/` contains the C++ extension implementation and public headers. See the
  source map below.
- `test/sql/` contains deterministic SQLLogic coverage.
- `test/smoke/` covers mock HTTP provider behavior without
  external network calls. `run_all.py` runs the suites in parallel.
- `docs/` is the Docusaurus docs source.
- `website/` contains the Docusaurus site configuration and frontend.
- `duckdb/` and `extension-ci-tools/` are submodules/vendor tooling; avoid
  editing them unless the task explicitly requires it.
- `local-docs/` is an ignored local research corpus and should stay out of git.

## Source Map

| To change | Edit |
| --- | --- |
| SQL functions, binding, settings, secrets, jobs per row | `src/duckdb_ai_extension.cpp` |
| Function descriptions and examples in `duckdb_functions()` | `src/duckdb_ai_function_docs.cpp` |
| HTTP, retries, caching, usage events, request and response bodies | `src/duckdb_ai_provider.cpp` |
| Provider names, aliases, environment variables, default URLs and models | `src/duckdb_ai_provider_catalog.cpp` |
| Model prices and `ai_model_catalog()` | `src/duckdb_ai_model_prices.cpp` |
| JSON parsing and JSON Schema validation | `src/duckdb_ai_json.cpp` |
| Which parts of a `response_schema` each provider receives | `src/duckdb_ai_response_schema.cpp` |
| `ai_enrich`: which rows to call, batches, saving | `src/duckdb_ai_enrich.cpp` (a new row function also needs an entry in `EnrichTasks()`) |
| `ai_enrich` jobs that run in the background | `src/duckdb_ai_enrich_jobs.cpp` |
| `ai_chat` messages, `ai_chat_stream` and answers read with `ai_chat_read` | `src/duckdb_ai_chat.cpp` |
| Query plans: which rows are left when the model is called | `src/duckdb_ai_optimizer.cpp` |
| Work that goes on after its statement, and its connections | `src/duckdb_ai_background.cpp` |
| Tenants, `ai_lock_tenant` and helper connections | `src/duckdb_ai_tenants.cpp` |
| `ai_eval`, `ai_auto` and graders | `src/duckdb_ai_evals.cpp` |
| SQL macros and tables for prompts, traces, jobs and model selection | `src/include/duckdb_ai_{registry,traces,jobs,selection}.hpp` |

## Build And Test

Use the repo Makefile from the root. A fresh checkout or worktree first needs
`git submodule update --init --recursive`.

```sh
GEN=ninja make release
GEN=ninja make test
GEN=ninja make smoke
```

For a fast loop after the first build:

```sh
cmake --build build/release                        # rebuild only what changed
make smoke SMOKE="error_messages quickstart"       # run some suites
python3 test/smoke/run_all.py --list               # suite names
./build/release/duckdb -c "FROM ai_config()"       # ai is linked in, no INSTALL
```

The DuckDB 2.0 shell detects coding agents and changes its output format. Set
`DUCKDB_AGENT_MODE=0` when a script parses the output.

On a pull request CI only runs `make test` and `make smoke` on Linux. The format
check, clang-tidy, the sanitizers and the macOS and Windows builds run once a day
on `main`, so run `make format-check` and `make tidy-check-ai` before you push.

The formatter gate uses DuckDB's formatter. Since DuckDB 2.0 it installs its pinned
tools (clang-format 11, black, cmake-format) into a virtualenv on first use:

```sh
GEN=ninja make format-check
GEN=ninja make format-fix
```

`cmake-format` 0.6 fails on Python 3.15. Use an older Python for that step.

For docs changes, also run from `website/` (after `npm ci`):

```sh
npm run typecheck
npm run build
```

## Implementation Guidance

- Prefer DuckDB extension patterns already used in `src/duckdb_ai_extension.cpp`
  and `src/duckdb_ai_provider.cpp`.
- Keep SQL function names, argument order, named options, table result schemas,
  and usage-log fields stable unless the task explicitly changes the public API.
- Keep provider credentials out of SQL arguments. Use environment variables or
  `TYPE duckdb_ai` DuckDB secrets.
- Keep deterministic tests free of live network calls. Use
  `ai_completion_request_json(...)` and mock-provider tests for request-shape and provider
  behavior.
- Only run live Ollama or remote-provider smoke tests when the task explicitly
  asks for them or provides credentials/context.
- If Linux container validation is needed on this machine, prefer a copy under
  `/Users/leov/Documents/...` and set `CMAKE_BUILD_PARALLEL_LEVEL=1` to avoid
  local Docker/Colima memory pressure.

## Common Changes

**Add a SQL function.** Register it in `LoadInternal`, add its description to
`duckdb_ai_function_docs.cpp` (loading fails without one), document it in
`docs/functions.md` (the `docs_coverage` smoke checks this), add SQL or smoke
coverage, and refresh the snapshot with
`scripts/preview_community_docs.sh --update`.

**Add a named option.** Add it to `AiOptions()` and store it in
`ApplyCompletionValueOption`. Binding, table functions and error messages read
the same list. Document it under "Named options" in `docs/functions.md`.

**Add a provider.** Add one row to the provider table in
`duckdb_ai_provider_catalog.cpp`. If it rejects parts of JSON Schema, add its
rules to `duckdb_ai_response_schema.cpp`. Add it to `docs/provider-guides.md` and the
credential table in `docs/best-practices.md`.

**Run work per row.** Use `PrepareProviderJobs`. It handles NULL inputs,
per-row models, secrets, `on_error` and cancellation.

**Write an error.** Say what is wrong and what to do next, and name the option
or variable. Report a caught exception with `duckdb_ai::ErrorMessage(ex)`,
because `ex.what()` returns JSON.

**Add a smoke suite.** Name it `test/smoke/<name>_smoke.py` and list it in
`run_all.py`. It must set its own environment and pass when run alone.

## Documentation Guidance

- Document public SQL functions in `docs/functions.md` using DuckDB-style
  reference sections: overview table, description, example, and result shape.
- Keep `README.md` as the high-level usage entry point and link to deeper docs
  instead of duplicating the full function reference.
- When adding a Docusaurus page, wire it through `website/sidebars.ts` and run
  the website typecheck/build.
