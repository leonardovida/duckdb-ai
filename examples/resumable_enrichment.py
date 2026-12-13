#!/usr/bin/env python3
"""Process one bounded batch from CSV (source_id, prompt) into a local DuckDB file."""

import argparse
import hashlib
import json
import os
import subprocess
from pathlib import Path


def literal(value):
    return "'" + str(value).replace("'", "''") + "'"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duckdb", default="duckdb", help="DuckDB shell with ai available")
    parser.add_argument("--database", type=Path, required=True)
    parser.add_argument("--input", type=Path, required=True, help="CSV with unique source_id and prompt strings")
    parser.add_argument("--provider", required=True)
    parser.add_argument("--model", required=True)
    parser.add_argument("--base-url", default="", help="Optional provider endpoint override, never credentials")
    parser.add_argument(
        "--config-version", required=True, help="Change when result-affecting policy or model revision changes"
    )
    parser.add_argument(
        "--reuse-exact-prompts",
        action="store_true",
        help="Opt in to durable reuse of successful exact prompts across source IDs",
    )
    parser.add_argument(
        "--cache-namespace",
        default="",
        help="Required namespace for --reuse-exact-prompts; isolates durable prompt results",
    )
    parser.add_argument("--dry-run", action="store_true", help="Preview bounded work without provider calls")
    parser.add_argument("--batch-size", type=int, default=100)
    args = parser.parse_args()
    if args.batch_size < 1 or not args.config_version.strip():
        parser.error("batch-size must be positive and config-version must be nonempty")
    if not args.provider.strip() or not args.model.strip():
        parser.error("provider and model must be nonempty")
    if args.reuse_exact_prompts and not args.cache_namespace.strip():
        parser.error("cache-namespace must be nonempty when reuse-exact-prompts is enabled")
    if args.cache_namespace.strip() and not args.reuse_exact_prompts:
        parser.error("cache-namespace requires reuse-exact-prompts")
    # Include fixed generation settings if this example is adapted to add any.
    config_values = [args.provider, args.model, args.base_url, args.config_version]
    if args.reuse_exact_prompts:
        config_values.append(args.cache_namespace)
    config = json.dumps(config_values, ensure_ascii=False)
    fingerprint = hashlib.sha256(config.encode()).hexdigest()
    endpoint = f", base_url := {literal(args.base_url)}" if args.base_url else ""
    cache_ddl = cache_join = cache_write = cache_report = ""
    cached_response = "NULL::VARCHAR"
    representative = "source_id"
    if args.reuse_exact_prompts:
        namespace = literal(args.cache_namespace)
        cache_ddl = """
CREATE TABLE IF NOT EXISTS enrichment_prompt_cache (
    cache_namespace VARCHAR, prompt_hash VARCHAR, prompt VARCHAR,
    config_hash VARCHAR, config_version VARCHAR, response VARCHAR NOT NULL,
    cached_at TIMESTAMPTZ,
    PRIMARY KEY (cache_namespace, prompt_hash, config_hash)
);
"""
        cache_join = f"""
LEFT JOIN enrichment_prompt_cache c
  ON c.cache_namespace = {namespace} AND c.config_hash = {literal(fingerprint)}
 AND c.prompt_hash = i.prompt_hash AND c.prompt = i.prompt
"""
        cached_response = "c.response"
        # Pick one owner only within the bounded batch. Keep independent source IDs in default mode.
        representative = "min(source_id) OVER (PARTITION BY prompt_hash, prompt)"
        cache_write = f"""
INSERT OR REPLACE INTO enrichment_prompt_cache
SELECT {namespace}, prompt_hash, prompt, {literal(fingerprint)}, {literal(args.config_version)},
       result.response, current_timestamp
FROM provider_results
WHERE result.error IS NULL AND result.response IS NOT NULL;
"""
        cache_report = ", countif(cached_response IS NOT NULL) AS durable_cache_hits"

    if args.dry_run:
        work = """
SELECT source_id, prompt_hash, attempts,
       CASE WHEN cached_response IS NOT NULL THEN 'durable-cache-hit'
            WHEN owner_id != source_id THEN 'shared-in-batch'
            ELSE 'provider-call' END AS planned_action
FROM pending ORDER BY attempts, source_id;
SELECT count(*) AS planned_rows, countif(cached_response IS NOT NULL) AS durable_cache_hits,
       countif(cached_response IS NULL AND source_id = owner_id) AS provider_calls
FROM pending;
ROLLBACK;
"""
    else:
        work = f"""
CREATE TEMP TABLE provider_results AS
SELECT source_id, prompt_hash, prompt,
       ai_try_complete(prompt, provider := {literal(args.provider)},
                       model := {literal(args.model)}, retry_count := 0{endpoint}) AS result
FROM pending WHERE cached_response IS NULL AND source_id = owner_id;
CREATE TEMP TABLE batch_results AS
SELECT p.*, coalesce(p.cached_response, r.result.response) AS response, r.result.error AS error
FROM pending p LEFT JOIN provider_results r ON r.source_id = p.owner_id;
INSERT OR REPLACE INTO enrichment_results
SELECT source_id, prompt_hash, {literal(fingerprint)}, {literal(args.config_version)},
       prompt, response, error, attempts, current_timestamp
FROM batch_results;
{cache_write}
INSERT INTO enrichment_batch_usage (
    config_hash, completed_at, provider_events, request_attempts, failures,
    cache_hits, known_total_tokens, unknown_token_events
)
SELECT {literal(fingerprint)}, current_timestamp, provider_events, request_attempts, failures,
       cache_hits + (SELECT count(*) FROM batch_results WHERE cached_response IS NOT NULL),
       known_total_tokens, unknown_token_events
FROM ai_usage_totals()
WHERE EXISTS (SELECT 1 FROM batch_results);
COMMIT;
SELECT count(*) AS attempted, countif(error IS NULL) AS succeeded,
       countif(error IS NOT NULL) AS failed{cache_report}
FROM batch_results;
"""
    sql = f"""
LOAD ai;
CREATE TEMP TABLE job_input AS
SELECT source_id, prompt, sha256(prompt) AS prompt_hash
FROM read_csv({literal(args.input.resolve())}, header=true,
               types={{source_id: 'VARCHAR', prompt: 'VARCHAR'}});
SELECT CASE WHEN count(*) != count(DISTINCT source_id)
                 OR count(*) FILTER (WHERE source_id IS NULL OR prompt IS NULL OR trim(source_id) = '') > 0
            THEN error('input requires unique nonempty source_id and non-null prompt')
            ELSE 'input validated' END FROM job_input;
BEGIN TRANSACTION;
CREATE TABLE IF NOT EXISTS enrichment_results (
    source_id VARCHAR, prompt_hash VARCHAR, config_hash VARCHAR,
    config_version VARCHAR, prompt VARCHAR, response VARCHAR, error VARCHAR,
    attempts BIGINT, completed_at TIMESTAMPTZ,
    PRIMARY KEY (source_id, prompt_hash, config_hash)
);
CREATE TABLE IF NOT EXISTS enrichment_batch_usage (
    config_hash VARCHAR, completed_at TIMESTAMPTZ, provider_events UBIGINT,
    request_attempts UBIGINT, failures UBIGINT, cache_hits UBIGINT,
    known_total_tokens UBIGINT, unknown_token_events UBIGINT
);
{cache_ddl}
CREATE TEMP TABLE pending AS
SELECT *, {representative} AS owner_id FROM (
    SELECT i.*, coalesce(r.attempts, 0) + 1 AS attempts, {cached_response} AS cached_response
    FROM job_input i LEFT JOIN enrichment_results r
      ON i.source_id = r.source_id AND i.prompt_hash = r.prompt_hash
     AND r.config_hash = {literal(fingerprint)}
    {cache_join}
    WHERE r.source_id IS NULL OR r.error IS NOT NULL
    ORDER BY coalesce(r.attempts, 0), i.source_id
    LIMIT {args.batch_size}
);
{work}
"""
    # A preview of a new job should not leave even an empty database file behind.
    database = ":memory:" if args.dry_run and not args.database.exists() else str(args.database.resolve())
    subprocess.run([args.duckdb, "-init", os.devnull, "-batch", "-bail", database], input=sql, text=True, check=True)


if __name__ == "__main__":
    main()
