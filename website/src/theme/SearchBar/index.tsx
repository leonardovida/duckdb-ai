import {useCallback, useEffect, useRef, useState, type KeyboardEvent} from 'react';
import Link from '@docusaurus/Link';
import type {SearchItem} from '../../../plugins/docs-index';
import styles from './styles.module.css';

function normalize(value: string) {
  return value
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, ' ')
    .trim();
}

function rank(item: SearchItem, term: string, words: string[]) {
  const name = normalize(item.title.split('(')[0]);
  if (name === term) return 100;
  if (name.startsWith(term)) return 80;
  if (name.includes(term)) return 70;
  const title = normalize(item.title);
  if (title.includes(term)) return 60;
  const remaining = words.filter((word) => !title.includes(word));
  if (!remaining.length) return 50;
  const body = normalize([item.section, item.summary, item.text].join(' '));
  // An error message or a longer name: the section that quotes it comes before those that only have its words.
  if (words.length > 1 && body.includes(term)) return 40;
  if (!remaining.every((word) => body.includes(word))) return 0;
  return 10 + words.length - remaining.length;
}

function search(items: SearchItem[], query: string) {
  const term = normalize(query);
  if (!term) return items.filter(({url}) => !url.includes('#')).slice(0, 6);
  const words = term.split(' ');
  return items
    .map((item) => ({item, score: rank(item, term, words)}))
    .filter(({score}) => score > 0)
    .sort((a, b) => b.score - a.score)
    .slice(0, 12)
    .map(({item}) => item);
}

function Magnifier() {
  return (
    <svg
      width="18"
      height="18"
      viewBox="0 0 20 20"
      fill="none"
      stroke="currentColor"
      strokeWidth="1.8"
      aria-hidden="true"
    >
      <circle cx="8.5" cy="8.5" r="6.2" />
      <path d="M13 13l5 5" />
    </svg>
  );
}

export default function SearchBar() {
  const dialog = useRef<HTMLDialogElement>(null);
  const input = useRef<HTMLInputElement>(null);
  const [modifier, setModifier] = useState('Ctrl');
  useEffect(() => {
    if (/Mac|iPhone|iPad/.test(navigator.platform)) setModifier('⌘');
  }, []);
  const [query, setQuery] = useState('');
  const [index, setIndex] = useState<SearchItem[]>();
  const [error, setError] = useState(false);
  const [selected, setSelected] = useState(0);
  const results = index ? search(index, query) : [];

  const open = useCallback(() => {
    if (!dialog.current || dialog.current.open) return;
    dialog.current.showModal();
    input.current?.focus();
    setSelected(0);
    setQuery('');
    setError(false);
    if (!index) {
      import('@generated/docs-index/default/search.json')
        .then((data) => setIndex(data.default))
        .catch(() => setError(true));
    }
  }, [index]);

  useEffect(() => {
    const shortcut = (event: globalThis.KeyboardEvent) => {
      if ((event.metaKey || event.ctrlKey) && event.key.toLowerCase() === 'k') {
        event.preventDefault();
        open();
      }
    };
    document.addEventListener('keydown', shortcut);
    return () => document.removeEventListener('keydown', shortcut);
  }, [open]);

  useEffect(() => {
    if (dialog.current?.open) {
      document.getElementById(`search-hit-${selected}`)?.scrollIntoView({block: 'nearest'});
    }
  }, [selected, query]);

  function navigate(event: KeyboardEvent) {
    if (!results.length) return;
    if (event.key === 'Enter') {
      event.preventDefault();
      document.getElementById(`search-hit-${selected}`)?.click();
    } else if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
      event.preventDefault();
      const direction = event.key === 'ArrowDown' ? 1 : -1;
      setSelected((selected + direction + results.length) % results.length);
    }
  }

  return (
    <>
      <button
        className={styles.trigger}
        aria-label={`Search docs ${modifier} K`}
        aria-haspopup="dialog"
        aria-keyshortcuts="Control+k Meta+k"
        type="button"
        onClick={open}
      >
        <Magnifier />
        <span>Search docs</span>
        <kbd>{modifier} K</kbd>
      </button>
      <dialog
        ref={dialog}
        className={styles.dialog}
        aria-label="Search DuckDB AI documentation"
        onClick={(event) => {
          if (event.target === dialog.current) dialog.current.close();
        }}
      >
        <div>
          <div className={styles.bar}>
            <Magnifier />
            <input
              ref={input}
              value={query}
              autoComplete="off"
              spellCheck={false}
              role="combobox"
              aria-label="Search functions, providers and guides"
              aria-expanded="true"
              maxLength={128}
              aria-controls="search-results"
              aria-autocomplete="list"
              aria-activedescendant={results.length ? `search-hit-${selected}` : undefined}
              placeholder="Search functions, providers and guides"
              onKeyDown={navigate}
              onChange={(event) => {
                setQuery(event.target.value);
                setSelected(0);
              }}
            />
            <button type="button" aria-label="Esc, close search" onClick={() => dialog.current?.close()}>
              Esc
            </button>
          </div>
          <div className={styles.results} id="search-results" role="listbox" aria-label="Search results">
            {results.map((item, i) => (
              <Link
                id={`search-hit-${i}`}
                key={item.url + item.title}
                to={item.url}
                role="option"
                aria-selected={selected === i}
                tabIndex={-1}
                onClick={() => dialog.current?.close()}
              >
                <span>{item.title}</span>
                <small>{item.summary ?? item.section}</small>
              </Link>
            ))}
          </div>
          <p className={styles.hint} role="status">
            {error
              ? 'Search could not load. Close and reopen to retry.'
              : !index
                ? 'Loading the search index…'
                : !results.length
                  ? 'No matches. Try a function name, provider or task.'
                  : 'Use ↑ and ↓ to browse, Enter to open and Esc to close.'}
          </p>
        </div>
      </dialog>
    </>
  );
}
