import {readFileSync} from 'node:fs';
import {resolve} from 'node:path';
import {themes as prismThemes} from 'prism-react-renderer';
import type {Config} from '@docusaurus/types';
import type * as Preset from '@docusaurus/preset-classic';

import docsIndex from './plugins/docs-index';
import sidebars from './sidebars';
import referenceTables from './plugins/reference-tables';

const repository = 'https://github.com/leonardovida/duckdb-ai';
const siteDescription =
  'Run AI models in DuckDB SQL. Classify rows, extract typed fields, search with embeddings and choose a model with your own evals. Use local models or hosted APIs.';
const extensionVersion = readFileSync(resolve(__dirname, '../extension_config.cmake'), 'utf8').match(
  /^\s*EXTENSION_VERSION\s+([\w.-]+)/m,
)?.[1];
if (!extensionVersion) throw new Error('Missing EXTENSION_VERSION in extension_config.cmake');

const config: Config = {
  title: 'DuckDB AI',
  tagline: siteDescription,
  favicon: 'img/duck.svg',
  customFields: {extensionVersion},
  future: {v4: true},
  url: 'https://leonardovida.github.io',
  baseUrl: '/duckdb-ai/',
  organizationName: 'leonardovida',
  projectName: 'duckdb-ai',
  trailingSlash: false,
  onBrokenLinks: 'throw',
  onBrokenAnchors: 'throw',
  markdown: {hooks: {onBrokenMarkdownLinks: 'throw', onBrokenMarkdownImages: 'throw'}},
  i18n: {defaultLocale: 'en', locales: ['en']},
  headTags: [
    {
      tagName: 'script',
      attributes: {type: 'application/ld+json'},
      innerHTML: JSON.stringify({
        '@context': 'https://schema.org',
        '@type': 'SoftwareSourceCode',
        name: 'duckdb-ai',
        alternateName: 'DuckDB AI extension',
        description: siteDescription,
        url: 'https://leonardovida.github.io/duckdb-ai/',
        codeRepository: repository,
        programmingLanguage: ['SQL', 'C++'],
        runtimePlatform: 'DuckDB',
        license: 'https://opensource.org/licenses/MIT',
      }),
    },
  ],
  plugins: [[docsIndex, {docsDir: '../docs', sidebar: sidebars.docsSidebar, summary: siteDescription}]],
  presets: [
    [
      'classic',
      {
        docs: {
          path: '../docs',
          routeBasePath: 'docs',
          sidebarPath: './sidebars.ts',
          remarkPlugins: [referenceTables],
          editUrl: ({docPath}) => `${repository}/edit/main/docs/${docPath}`,
        },
        blog: false,
        theme: {customCss: './src/css/custom.css'},
      } satisfies Preset.Options,
    ],
  ],
  themeConfig: {
    image: 'img/preview.png',
    metadata: [
      {property: 'og:site_name', content: 'DuckDB AI'},
      {name: 'twitter:card', content: 'summary_large_image'},
    ],
    colorMode: {respectPrefersColorScheme: true},
    navbar: {
      title: 'DuckDB AI',
      logo: {src: 'img/duck.svg', width: 38, height: 32, alt: ''},
      items: [
        {to: '/docs', label: 'Get started', activeBaseRegex: '/docs/?$'},
        {to: '/docs/functions', label: 'SQL reference'},
        {to: '/docs/provider-guides', label: 'Providers'},
        {to: '/docs/cookbooks', label: 'Cookbooks'},
        {type: 'search', position: 'right'},
        {href: repository, label: 'GitHub', position: 'right'},
      ],
    },
    footer: {
      style: 'dark',
      links: [
        {
          title: 'DuckDB AI',
          items: [
            {label: 'Get started', to: '/docs'},
            {label: 'Install and upgrade', to: '/docs/installation'},
            {label: 'Provider setup', to: '/docs/provider-guides'},
            {label: 'SQL reference', to: '/docs/functions'},
          ],
        },
        {
          title: 'Workflows',
          items: [
            {label: 'Cookbooks', to: '/docs/cookbooks'},
            {label: 'Automatic evals', to: '/docs/cookbooks/automatic-evals'},
            {label: 'Trace review', to: '/docs/cookbooks/trace-evaluations'},
            {label: 'Security and data flow', to: '/docs/security-data-flow'},
          ],
        },
        {
          title: 'Project',
          items: [
            {label: 'GitHub', href: repository},
            {label: 'Releases', href: `${repository}/releases`},
            {label: 'Coding agents', to: '/docs/agent-guide'},
            {label: 'Plain-text docs', href: 'https://leonardovida.github.io/duckdb-ai/llms.txt'},
            {label: 'Font licenses', href: 'https://leonardovida.github.io/duckdb-ai/font-licenses.txt'},
          ],
        },
      ],
      copyright: `© ${new Date().getFullYear()} DuckDB AI contributors. MIT license.`,
    },
    prism: {
      theme: {
        ...prismThemes.github,
        styles: [
          ...prismThemes.github.styles,
          {
            types: [
              'number',
              'boolean',
              'variable',
              'constant',
              'property',
              'regex',
              'url',
              'symbol',
              'entity',
              'inserted',
            ],
            style: {color: '#006764'},
          },
          {types: ['function', 'deleted', 'tag', 'string', 'attr-value'], style: {color: '#a71a47'}},
          {types: ['comment', 'prolog', 'doctype', 'cdata'], style: {color: '#536477'}},
          {types: ['atrule', 'attr-name'], style: {color: '#105499'}},
        ],
      },
      darkTheme: prismThemes.nightOwl,
      additionalLanguages: ['sql'],
    },
  } satisfies Preset.ThemeConfig,
};

export default config;
