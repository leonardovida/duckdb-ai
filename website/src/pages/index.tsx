import type {ReactNode} from 'react';
import Link from '@docusaurus/Link';
import Layout from '@theme/Layout';
import Heading from '@theme/Heading';
import useDocusaurusContext from '@docusaurus/useDocusaurusContext';

import CopyButton from '../components/CopyButton';
import QueryPreview from '../components/QueryPreview';
import ModelComparison from '../components/ModelComparison';
import Pond from '../components/Pond';
import styles from './index.module.css';

const install = 'INSTALL ai FROM community;\nLOAD ai;';
const guides = [
  [
    'Extract typed fields',
    'Turn a document into a SQL record with a JSON Schema.',
    'structured-triage-records',
  ],
  [
    'Route uncertain answers',
    'Send low-confidence decisions to a reviewer or a fallback model.',
    'decision-routing',
  ],
  [
    'Find similar tickets',
    'Save embeddings once and rank matches with cosine similarity.',
    'support-ticket-similarity',
  ],
  [
    'Turn traces into evals',
    'Sample common questions and review reference answers.',
    'trace-evaluations',
  ],
  ['Plan a batch', 'Estimate requests and compare quality before grouping rows.', 'batch-planning'],
  ['Resume a long job', 'Checkpoint good rows and retry only what failed.', 'resumable-enrichment'],
];

export default function Home(): ReactNode {
  const {siteConfig} = useDocusaurusContext();
  const version = String(siteConfig.customFields?.extensionVersion);
  return (
    <Layout title="AI functions for DuckDB SQL" description={siteConfig.tagline}>
      <main className={styles.home}>
        <header className={styles.hero}>
          <Pond />
          <div className={styles.wrap}>
            <div className={styles.intro}>
              <Heading as="h1">
                Run AI models <br />
                in DuckDB SQL
              </Heading>
              <p>
                Classify rows, extract typed fields and compare models on your own examples. Run locally
                or use a hosted API.
              </p>
              <div className={styles.actions}>
                <Link className={styles.primary} to="/docs">
                  Get started
                </Link>
                <Link className={styles.secondary} to="/docs/functions">
                  SQL reference
                </Link>
              </div>
            </div>
            <QueryPreview />
          </div>
        </header>
        <div className={styles.wrap}>
          <section className={styles.install} aria-labelledby="install-title">
            <div>
              <Heading as="h2" id="install-title">
                Install in DuckDB
              </Heading>
              <p>
                Use the CLI or a Python connection.
                <br />{' '}
                <Link to="/docs#preview-a-request-without-a-model">Try a query without an API key.</Link>
              </p>
            </div>
            <div>
              <div className={styles.command}>
                <pre>
                  <code>
                    <b>INSTALL</b> ai <b>FROM</b> community;{'\n'}
                    <b>LOAD</b> ai;
                  </code>
                </pre>
                <CopyButton sql={install} label="Copy installation SQL" />
              </div>
              <p className={styles.version}>
                <Link to="https://github.com/leonardovida/duckdb-ai/blob/main/CHANGELOG.md">
                  Source v{version}
                </Link>
                {' · '}Community builds can lag.{' '}
                <Link to="/docs/installation#check-the-installed-api">Check your version</Link>
              </p>
            </div>
          </section>
          <ModelComparison />
        </div>
        <section className={styles.guides} aria-labelledby="guide-title">
          <div className={styles.wrap}>
            <div className={styles.guideHead}>
              <Heading as="h2" id="guide-title">
                SQL cookbooks
              </Heading>
              <Link to="/docs/cookbooks">All cookbooks</Link>
            </div>
            <div className={styles.recipes}>
              {guides.map(([title, detail, slug]) => (
                <Link key={slug} to={`/docs/cookbooks/${slug}`}>
                  <h3>{title}</h3>
                  <span>{detail}</span>
                </Link>
              ))}
            </div>
          </div>
        </section>
      </main>
    </Layout>
  );
}
