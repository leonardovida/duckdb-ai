import type {SidebarsConfig} from '@docusaurus/plugin-content-docs';

// This runs in Node.js - Don't use client-side code here (browser APIs, JSX...)

/**
 * Creating a sidebar enables you to:
 - create an ordered group of docs
 - render a sidebar for each doc of that group
 - provide next/previous navigation

 The sidebars can be generated from the filesystem, or explicitly defined here.

 Create as many sidebars as you want.
 */
const sidebars: SidebarsConfig = {
  docsSidebar: [
    'index',
    'agent-guide',
    {
      type: 'category',
      label: 'Cookbooks',
      link: {
        type: 'doc',
        id: 'cookbooks/index',
      },
      items: [
        'cookbooks/support-ticket-data',
        'cookbooks/chain-ai-steps',
        'cookbooks/trace-evaluations',
        'cookbooks/automatic-evals',
        'cookbooks/evaluate-before-batch',
        'cookbooks/batch-planning',
        'cookbooks/production-batch-enrichment',
        'cookbooks/resumable-enrichment',
        'cookbooks/source-database-enrichment',
        'cookbooks/audited-lakehouse-output',
        'cookbooks/usage-cost-observability',
        'cookbooks/messy-document-intake',
        'cookbooks/support-ticket-enrichment',
        'cookbooks/support-ticket-similarity',
        'cookbooks/lance-semantic-search',
        'cookbooks/structured-triage-records',
        'cookbooks/jev-decisions',
        'cookbooks/decision-routing',
        'cookbooks/sql-assistant',
      ],
    },
    'functions',
    'provider-guides',
    'best-practices',
    'runtime-behavior',
    'evaluation-architecture',
    'security-data-flow',
    'quack-server',
  ],
};

export default sidebars;
