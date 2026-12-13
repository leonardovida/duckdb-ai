import {useState} from 'react';
import Link from '@docusaurus/Link';
import CodeBlock from '@theme/CodeBlock';
import styles from './ModelComparison.module.css';

// Each candidate has one prediction for each of the same 100 examples.
// Keep the chart and its reproducible, offline DuckDB query in sync.
const models = [
  {name: 'Compact', correct: 87, cents: 30},
  {name: 'Standard', correct: 94, cents: 120},
  {name: 'Large', correct: 97, cents: 480},
];

function selectionSql(minimum: number) {
  const values = models
    .map(({name, correct, cents}) => `('${name}', ${correct}, ${cents})`)
    .join(',\n    ');
  return `-- Synthetic predictions. Requires ai 0.11.0 or later.
CREATE OR REPLACE TEMP VIEW demo_predictions AS
WITH candidates AS (
  SELECT * FROM (VALUES
    ${values}
  ) AS t(model, correct_count, cents_per_thousand)
)
SELECT i AS sample_id, 'demo' AS provider, model,
       1 AS batch_size, i % 2 = 0 AS actual,
       IF((i < correct_count) = (i % 2 = 0), 0.9, 0.1) AS probability,
       cents_per_thousand / 100000 AS cost_usd
FROM candidates CROSS JOIN range(100) AS cases(i);

SELECT model, accuracy, cost_per_correct_usd, selected
FROM ai_select_model('demo_predictions', min_accuracy := ${(minimum / 100).toFixed(2)})
ORDER BY cost_per_correct_usd;`;
}

export default function ModelComparison() {
  const [minimum, setMinimum] = useState(90);
  const winner = models
    .filter(({correct}) => correct >= minimum)
    .sort((a, b) => a.cents / a.correct - b.cents / b.correct)[0];

  return (
    <section className={styles.comparison} aria-labelledby="model-heading">
      <div>
        <h2 id="model-heading">Compare cost and accuracy</h2>
        <p>
          Set a minimum accuracy for 100 sample decisions. See which model costs the least per correct
          answer. The predictions and prices are synthetic. No API calls are made.
        </p>
        <Link to="/docs/cookbooks/automatic-evals">Compare models on your own data</Link>
      </div>
      <div className={styles.controls}>
        <label htmlFor="accuracy">
          Minimum accuracy <strong>{minimum}%</strong>
        </label>
        <input
          id="accuracy"
          type="range"
          min="80"
          max="100"
          step="1"
          value={minimum}
          aria-valuetext={`${minimum}%`}
          onChange={(e) => setMinimum(Number(e.target.value))}
        />
        <table aria-label="Synthetic model comparison">
          <thead>
            <tr>
              <th>Model</th>
              <th>Accuracy</th>
              <th>USD / 1k calls</th>
            </tr>
          </thead>
          <tbody>
            {models.map((model) => (
              <tr key={model.name} className={model === winner ? styles.winner : ''}>
                <th scope="row">{model.name}</th>
                <td>{model.correct}%</td>
                <td>${(model.cents / 100).toFixed(2)}</td>
              </tr>
            ))}
          </tbody>
        </table>
        <p role="status" className={styles.verdict}>
          {winner ? (
            <>
              <b>{winner.name}</b> is the lowest-cost fit at $
              {(winner.cents / winner.correct).toFixed(2)} per 1,000 correct answers.
            </>
          ) : (
            'No model meets this target. Lower the minimum to see eligible models.'
          )}
        </p>
      </div>
      <details className={styles.source}>
        <summary>Reproduce this comparison in SQL</summary>
        <p>
          Run locally after loading <code>ai</code> 0.11.0 or later. The slider updates{' '}
          <code>min_accuracy</code> in the query.{' '}
          <Link to="/docs/functions#ai_select_modelprediction_table-">How selection works</Link>
        </p>
        <CodeBlock language="sql">{selectionSql(minimum)}</CodeBlock>
      </details>
    </section>
  );
}
