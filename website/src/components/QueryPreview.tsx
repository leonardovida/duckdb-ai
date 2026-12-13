import {useId, useRef, useState, type KeyboardEvent} from 'react';
import {Highlight, themes} from 'prism-react-renderer';
import Link from '@docusaurus/Link';
import classify from './classify.sql';
import decide from './decide.sql';
import evaluate from './evaluate.sql';
import CopyButton from './CopyButton';
import styles from './QueryPreview.module.css';

const queries = [
  {
    name: 'Classify',
    sql: classify,
    headers: ['message', 'team'],
    rows: [
      ['I was charged twice.', 'billing'],
      ['I cannot sign in.', 'support'],
    ],
    setup: 'Ollama + llama3.2',
    link: '/docs#first-query',
  },
  {
    name: 'Decide',
    sql: decide,
    headers: ['message', 'probability'],
    rows: [
      ['Please refund me.', '0.98'],
      ['Update my email.', '0.02'],
    ],
    setup: 'Ollama + nimble · ai 0.10+',
    link: '/docs/provider-guides#decision-models',
  },
  {
    name: 'Evaluate',
    sql: evaluate,
    headers: ['actual', 'expected', 'passed'],
    rows: [
      ['Billing', 'billing', 'true'],
      ['support', 'billing', 'false'],
    ],
    setup: 'No model needed · ai 0.11+',
    link: '/docs/choose-a-function#which-evaluation-tool-do-i-need',
  },
];

export default function QueryPreview() {
  const prefix = useId();
  const [index, setIndex] = useState(0);
  const tabs = useRef<(HTMLButtonElement | null)[]>([]);
  const current = queries[index];
  function navigate(event: KeyboardEvent) {
    const count = queries.length;
    const target = new Map([
      ['ArrowLeft', (index + count - 1) % count],
      ['ArrowRight', (index + 1) % count],
      ['Home', 0],
      ['End', count - 1],
    ]).get(event.key);
    if (target === undefined) return;
    event.preventDefault();
    setIndex(target);
    tabs.current[target]?.focus();
  }

  return (
    <section className={styles.example} aria-label="SQL examples">
      <div className={styles.toolbar}>
        <div className={styles.tabs} role="tablist" aria-label="Choose a query" onKeyDown={navigate}>
          {queries.map(({name}, i) => (
            <button
              type="button"
              role="tab"
              key={name}
              id={`${prefix}-tab-${i}`}
              ref={(node) => {
                tabs.current[i] = node;
              }}
              aria-controls={`${prefix}-panel`}
              aria-selected={i === index}
              tabIndex={i === index ? 0 : -1}
              onClick={() => setIndex(i)}
            >
              {name}
            </button>
          ))}
        </div>
        <CopyButton key={index} sql={current.sql} label="Copy example SQL" />
      </div>
      <div id={`${prefix}-panel`} role="tabpanel" aria-labelledby={`${prefix}-tab-${index}`}>
        <Highlight code={current.sql.trimEnd()} language="sql" theme={themes.nightOwl}>
          {({tokens, getLineProps, getTokenProps}) => (
            <pre className={styles.code} tabIndex={0} aria-label="Example SQL">
              <code>
                {tokens.map((line, i) => (
                  <span key={i} {...getLineProps({line})}>
                    {line.map((token, key) => (
                      <span key={key} {...getTokenProps({token})} />
                    ))}
                    {i < tokens.length - 1 ? '\n' : ''}
                  </span>
                ))}
              </code>
            </pre>
          )}
        </Highlight>
        <div className={styles.output}>
          <div className={styles.legend}>
            <strong>Example result</strong>
            <Link to={current.link}>{current.setup}</Link>
          </div>
          <table aria-label={`${current.name} example result`}>
            <thead>
              <tr>
                {current.headers.map((h) => (
                  <th scope="col" key={h}>
                    {h}
                  </th>
                ))}
              </tr>
            </thead>
            <tbody>
              {current.rows.map((row) => (
                <tr key={row[0]}>
                  {row.map((value, i) => (
                    <td key={i}>
                      {index === 0 && i === 1 ? <span className={styles.label}>{value}</span> : value}
                    </td>
                  ))}
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      </div>
    </section>
  );
}
