import fs from 'node:fs/promises';
import path from 'node:path';
import type {LoadContext, Plugin} from '@docusaurus/types';
import {createSlugger} from '@docusaurus/utils';

// The sidebar is the source of truth for both in-browser search and llms.txt.
type SidebarItem = string | {type: string; link?: {type: string; id?: string}; items?: SidebarItem[]};
type Options = {docsDir: string; sidebar: SidebarItem[]; summary: string};
type Page = {id: string; url: string; title: string; description: string; body: string};
export type SearchItem = {title: string; section: string; url: string; text: string; summary?: string};

function collectIds(items: SidebarItem[]): string[] {
  return items.flatMap((item) => {
    if (typeof item === 'string') return [item];
    const id = item.link?.type === 'doc' && item.link.id;
    return [...(id ? [id] : []), ...collectIds(item.items ?? [])];
  });
}

function frontMatterValue(frontMatter: string, key: string): string {
  const match = frontMatter.match(new RegExp(`^${key}:\\s*(.+)$`, 'm'));
  return (
    match?.[1]
      .trim()
      .replace(/^"(.*)"$/, '$1')
      .replace(/\\"/g, '"') ?? ''
  );
}

async function readPage(docsDir: string, id: string, base: string): Promise<Page> {
  const source = await fs.readFile(path.join(docsDir, `${id}.md`), 'utf8');
  const match = source.match(/^---\n([\s\S]*?)\n---\n/);
  const frontMatter = match?.[1] ?? '';
  const body = source.slice(match?.[0].length ?? 0).trim();
  const slug = frontMatterValue(frontMatter, 'slug');
  const route = slug === '/' ? '' : slug || `/${id.replace(/\/index$/, '')}`;
  return {
    id,
    url: `${base}docs${route}`,
    title: body.match(/^# (.+)$/m)?.[1].trim() ?? frontMatterValue(frontMatter, 'title'),
    description: frontMatterValue(frontMatter, 'description'),
    body,
  };
}

function sections(page: Page): SearchItem[] {
  const entries: SearchItem[] = [
    {
      title: page.title,
      section: page.id.startsWith('cookbooks/') ? 'Cookbooks' : 'Docs',
      url: page.url,
      text: page.description,
    },
  ];
  const slugger = createSlugger();
  // Keep the code, but a comment in it is not a heading.
  const prose = page.body.replace(/^```[^\n]*\n([\s\S]*?)^```/gm, (_, code: string) =>
    code.replace(/^#/gm, ' '),
  );
  const headings = [...prose.matchAll(/^#{1,4} (.+)$/gm)];
  for (const [i, match] of headings.entries()) {
    const title = match[1].replace(/`/g, '');
    const hash = slugger.slug(title);
    const body = prose.slice(match.index! + match[0].length, headings[i + 1]?.index);
    const text = body
      .replace(/\[([^\]]+)\]\([^)]+\)/g, '$1')
      .replace(/[`*|\s]+/g, ' ')
      .trim();
    if (!i) {
      entries[0].text += ' ' + text;
    } else if (hash) {
      entries.push({title, section: page.title, url: `${page.url}#${hash}`, text});
    }
  }
  // Some functions share a reference section. Index each signature and
  // its synopsis using the same links readers see in the overview table.
  if (page.id === 'functions') {
    for (const match of prose.matchAll(/^\| \[`([^`]+)`\]\((#[^)]+)\) \| [^|]+ \| (.+) \|$/gm)) {
      const [, title, anchor, text] = match;
      const url = page.url + anchor;
      const name = title.split('(')[0];
      const entry = entries.find((item) => item.url === url && item.title.split('(')[0] === name);
      const summary = text.replace(/`/g, '');
      if (entry) {
        entry.summary = summary;
      } else {
        entries.push({title, section: page.title, url, text: '', summary});
      }
    }
    for (const match of prose.matchAll(/^\| `(duckdb_ai_\w+)` \| `[^`]+` \| (.+) \|$/gm)) {
      entries.push({
        title: match[1],
        text: '',
        summary: match[2].replace(/\[([^\]]+)\]\([^)]+\)/g, '$1').replace(/`/g, ''),
        section: 'Settings',
        url: page.url + '#' + match[1],
      });
    }
  }
  if (page.id === 'provider-guides') {
    // Include aliases, environment variable names and default models from
    // the provider matrix, even if they only occur in fenced SQL examples.
    for (const match of prose.matchAll(/^\| \[`([a-z0-9_]+)`\]\((#[^)]+)\)(.+)$/gm)) {
      const entry = entries.find((item) => item.url === page.url + match[2]);
      if (entry) entry.text += ' ' + match[1] + ' ' + match[3];
    }
  }
  return entries;
}

export default function docsIndex(context: LoadContext, rawOptions: unknown): Plugin {
  const {docsDir, sidebar, summary} = rawOptions as Options;
  const root = path.resolve(context.siteDir, docsDir);
  const {url, title} = context.siteConfig;
  const ids = collectIds(sidebar);
  const siteUrl = url + context.baseUrl;

  let pages: Page[] = [];
  return {
    name: 'docs-index',
    configureWebpack: () => ({module: {rules: [{test: /\.sql$/, type: 'asset/source'}]}}),
    getPathsToWatch: () => [path.join(root, '**/*.md')],
    async loadContent() {
      pages = await Promise.all(ids.map((id) => readPage(root, id, context.baseUrl)));
      return pages;
    },
    async contentLoaded({actions}) {
      await actions.createData('search.json', pages.flatMap(sections));
    },
    async postBuild({outDir}) {
      // Fail a release if Markdown and the rendered heading IDs ever disagree.
      for (const page of pages) {
        const file = page.url.slice(context.baseUrl.length) + '.html';
        const html = await fs.readFile(path.join(outDir, file), 'utf8');
        const anchors = new Set([...html.matchAll(/\sid="?([^"\s>]+)/g)].map((match) => match[1]));
        for (const item of sections(page)) {
          const hash = item.url.split('#')[1];
          if (hash && !anchors.has(hash)) throw new Error(`Invalid search link ${item.url}`);
        }
      }
      // Publish the license notices alongside the self-hosted web fonts.
      const fonts = ['dm-sans', 'jetbrains-mono', 'space-grotesk'];
      const notices = await Promise.all(
        fonts.map((font) =>
          fs.readFile(require.resolve(`@fontsource-variable/${font}/LICENSE`), 'utf8'),
        ),
      );
      await fs.writeFile(path.join(outDir, 'font-licenses.txt'), notices.join('\n'));
      const intro = [`# ${title}`, '', `> ${summary}`, ''];
      const index = [
        ...intro,
        `Full text of every page: ${siteUrl}llms-full.txt`,
        '',
        '## Docs',
        '',
        ...pages.map((page) => `- [${page.title}](${url}${page.url}) ${page.description}`),
        '',
        '## Source',
        '',
        '- [GitHub repository](https://github.com/leonardovida/duckdb-ai)',
        '- [Changelog](https://github.com/leonardovida/duckdb-ai/blob/main/CHANGELOG.md)',
        '- [DuckDB community extension page](https://duckdb.org/community_extensions/extensions/ai)',
        '',
      ];
      const routes = new Map(pages.map((p) => [p.id, url + p.url]));
      const full = [...intro];
      for (const page of pages) {
        const text = page.body.replace(/\]\(([\w./-]+)\.md(#[^)]*)?\)/g, (original, relative, hash) => {
          const target = routes.get(path.posix.join(path.posix.dirname(page.id), relative));
          return target ? `](${target}${hash ?? ''})` : original;
        });
        full.push(`<!-- Source: ${url}${page.url} -->`, '', text, '');
      }
      await fs.writeFile(path.join(outDir, 'llms.txt'), index.join('\n'));
      await fs.writeFile(path.join(outDir, 'llms-full.txt'), full.join('\n'));
    },
  };
}
