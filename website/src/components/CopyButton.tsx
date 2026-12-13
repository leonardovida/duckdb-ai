import {useEffect, useRef, useState} from 'react';
import styles from './CopyButton.module.css';

export default function CopyButton({sql, label}: {sql: string; label: string}) {
  const [message, setMessage] = useState('');
  const timer = useRef<ReturnType<typeof setTimeout> | null>(null);
  useEffect(
    () => () => {
      if (timer.current) clearTimeout(timer.current);
    },
    [],
  );

  async function copy() {
    try {
      await navigator.clipboard.writeText(sql);
      setMessage('Copied');
    } catch {
      setMessage('Select the SQL to copy it');
    }
    if (timer.current) clearTimeout(timer.current);
    timer.current = setTimeout(() => setMessage(''), 2400);
  }

  return (
    <button className={styles.copy} type="button" aria-label={label} title={label} onClick={copy}>
      <svg
        aria-hidden="true"
        width="17"
        height="17"
        viewBox="0 0 20 20"
        fill="none"
        stroke="currentColor"
        strokeWidth="1.7"
      >
        {message === 'Copied' ? (
          <path d="M3 10l5 5L17 5" />
        ) : (
          <>
            <rect x="7" y="7" width="10" height="11" rx="2" />
            <path d="M4 13a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2h7a2 2 0 0 1 2 2" />
          </>
        )}
      </svg>
      <span role="status">{message}</span>
    </button>
  );
}
