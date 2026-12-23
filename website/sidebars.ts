import type {SidebarsConfig} from '@docusaurus/plugin-content-docs';

const sidebars: SidebarsConfig = {
  docsSidebar: [
    'index',
    'installation',
    'choose-a-function',
    'choose-your-setup',
    'provider-guides',
    'troubleshooting',
    'functions',
    {
      type: 'category',
      label: 'Cookbooks',
      link: {type: 'doc', id: 'cookbooks/index'},
      items: [
        'cookbooks/support-ticket-data',
        {
          type: 'category',
          label: 'Text and decisions',
          items: [
            'cookbooks/support-ticket-enrichment',
            'cookbooks/structured-triage-records',
            'cookbooks/jev-decisions',
            'cookbooks/decision-routing',
            'cookbooks/chain-ai-steps',
            'cookbooks/messy-document-intake',
          ],
        },
        {
          type: 'category',
          label: 'Models and evals',
          items: [
            'cookbooks/evaluate-before-batch',
            'cookbooks/automatic-evals',
            'cookbooks/trace-evaluations',
            'cookbooks/batch-planning',
          ],
        },
        {
          type: 'category',
          label: 'Search and SQL',
          items: [
            'cookbooks/customer-chat',
            'cookbooks/support-ticket-similarity',
            'cookbooks/lance-semantic-search',
            'cookbooks/sql-assistant',
          ],
        },
        {
          type: 'category',
          label: 'Production pipelines',
          items: [
            'cookbooks/production-batch-enrichment',
            'cookbooks/resumable-enrichment',
            'cookbooks/source-database-enrichment',
            'cookbooks/audited-lakehouse-output',
            'cookbooks/usage-cost-observability',
          ],
        },
      ],
    },
    'agent-guide',
    'best-practices',
    'runtime-behavior',
    'evaluation-architecture',
    'security-data-flow',
    'quack-server',
  ],
};

export default sidebars;
