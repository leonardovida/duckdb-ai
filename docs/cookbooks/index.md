---
title: "DuckDB AI cookbooks"
sidebar_label: "Cookbooks"
description: "Find a SQL recipe for labeling, evaluation, trace review, retrieval or a production batch. See which steps call a model."
---

# Cookbooks

Choose a task below. Many examples share the [sample support tickets](support-ticket-data.md).
For a first query without a model, start with the [quickstart](../index.md).
Check [your installed version](../installation.md#check-the-installed-api)
and [provider setup](../provider-guides.md) before running inference.

## Work with text and decisions

| Recipe | What you'll learn |
| --- | --- |
| [Label and summarize tickets](support-ticket-enrichment.md) | Use classification, filters, translation and redaction on actual columns. |
| [Extract a typed record](structured-triage-records.md) | Turn a JSON Schema into fields you can join and filter. |
| [Ask several questions per row](jev-decisions.md) | Get labels, scores and probabilities from a decision model. |
| [Route uncertain decisions](decision-routing.md) | Set a threshold and keep ambiguous rows for fallback or review. |
| [Chain AI steps](chain-ai-steps.md) | Branch with SQL and skip rows that failed an earlier step. |
| [Normalize messy documents](messy-document-intake.md) | Read JSON, Avro and Excel before extracting fields. |

## Compare models and evaluate agents

| Recipe | What you'll learn |
| --- | --- |
| [Evaluate a prompt manually](evaluate-before-batch.md) | Compare errors and cost per correct answer on a labeled sample. |
| [Choose a model automatically](automatic-evals.md) | Preview calls, test a finalist on a holdout and serve the winner with `ai_auto`. |
| [Build evals from traces](trace-evaluations.md) | Import OpenTelemetry exports, sample failures and review draft answers. |
| [Plan decision batches](batch-planning.md) | Estimate requests locally and compare quality before packing rows together. |

The last three workflows require 0.11.0 or later. To compare agent outcomes
you've already recorded, [run a report without inference](../choose-a-function.md#compare-saved-outcomes-locally).

## Search and query your data

| Recipe | What you'll learn |
| --- | --- |
| [Find similar tickets](support-ticket-similarity.md) | Embed once, save vectors and rank with cosine similarity. |
| [Search a Lance index](lance-semantic-search.md) | Persist, index and rerank a larger embedding collection. |
| [Build a chatbot for your customers](customer-chat.md) | Keep conversations, answer with sources, stream text and limit each customer. |
| [Generate read-only SQL](sql-assistant.md) | Limit schema context and review generated SQL before execution. |

## Run a production pipeline

| Recipe | What you'll learn |
| --- | --- |
| [Enrich Parquet or S3 data](production-batch-enrichment.md) | Bound the input and persist both successful and failed rows. |
| [Resume a local job](resumable-enrichment.md) | Checkpoint work across restarts and retry failures. |
| [Read from Postgres or MySQL](source-database-enrichment.md) | Attach a read-only source and write to a staging table. |
| [Write audited lakehouse output](audited-lakehouse-output.md) | Keep run metadata, outputs, rejects and usage together. |
| [Monitor cost and failures](usage-cost-observability.md) | Save usage events for latency, retries and spending reports. |

For an asynchronous provider job, see [OpenAI Batch](../functions.md#asynchronous-openai-batches).
Read [security and data flow](../security-data-flow.md) before sending sensitive data.
