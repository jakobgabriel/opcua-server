// @ts-check
const path = require('path');
const {themes: prismThemes} = require('prism-react-renderer');

const repo = 'https://github.com/jakobgabriel/opcua-server';

/** @type {import('@docusaurus/types').Config} */
const config = {
  title: 'opcua-server',
  tagline: 'OPC UA server with a built-in gateway to MQTT, Sparkplug B, WebSocket and REST',
  favicon: 'img/favicon.svg',
  url: 'https://jakobgabriel.github.io',
  baseUrl: process.env.DOCS_BASE_URL || '/opcua-server/',
  organizationName: 'jakobgabriel',
  projectName: 'opcua-server',
  trailingSlash: false,

  onBrokenLinks: 'throw',
  onBrokenAnchors: 'throw',
  markdown: {
    // docs/ is plain Markdown that must also read well on GitHub: no MDX.
    format: 'md',
    mermaid: true,
    hooks: {onBrokenMarkdownLinks: 'throw', onBrokenMarkdownImages: 'throw'},
  },
  i18n: {defaultLocale: 'en', locales: ['en']},
  themes: [
    '@docusaurus/theme-mermaid',
    [
      require.resolve('@easyops-cn/docusaurus-search-local'),
      /** @type {import('@easyops-cn/docusaurus-search-local').PluginOptions} */
      ({hashed: true, docsDir: '../docs', docsRouteBasePath: '/docs', indexBlog: false, highlightSearchTermsOnTargetPage: true}),
    ],
  ],

  presets: [
    [
      'classic',
      /** @type {import('@docusaurus/preset-classic').Options} */
      ({
        docs: {
          path: '../docs',
          routeBasePath: 'docs',
          sidebarPath: './sidebars.js',
          exclude: ['slides/**'],
          editUrl: ({docPath}) => `${repo}/edit/main/docs/${docPath}`,
          beforeDefaultRemarkPlugins: [
            [
              require('./src/remark/repo-links'),
              {repoRoot: path.resolve(__dirname, '..'), blobBase: `${repo}/blob/main`, treeBase: `${repo}/tree/main`},
            ],
          ],
        },
        blog: false,
        theme: {customCss: './src/css/custom.css'},
      }),
    ],
  ],

  themeConfig:
    /** @type {import('@docusaurus/preset-classic').ThemeConfig} */
    ({
      colorMode: {respectPrefersColorScheme: true},
      navbar: {
        title: 'opcua-server',
        logo: {alt: 'opcua-server', src: 'img/logo.svg'},
        items: [
          {type: 'docSidebar', sidebarId: 'docs', position: 'left', label: 'Docs'},
          {to: '/docs/deployment/kubernetes', label: 'Deploy', position: 'left'},
          {to: '/docs/rest-api', label: 'API', position: 'left'},
          {href: repo, label: 'GitHub', position: 'right'},
        ],
      },
      footer: {
        style: 'dark',
        links: [
          {
            title: 'Docs',
            items: [
              {label: 'Getting started', to: '/docs'},
              {label: 'Features', to: '/docs/features'},
              {label: 'Configuration', to: '/docs/config-reference'},
            ],
          },
          {
            title: 'Deploy',
            items: [
              {label: 'Docker', to: '/docs/deployment/docker'},
              {label: 'Kubernetes', to: '/docs/deployment/kubernetes'},
              {label: 'Helm', to: '/docs/deployment/helm'},
            ],
          },
          {
            title: 'Project',
            items: [
              {label: 'GitHub', href: repo},
              {label: 'open62541', href: 'https://www.open62541.org'},
            ],
          },
        ],
        copyright: 'Apache-2.0. Built on open62541 (MPL-2.0).',
      },
      prism: {
        theme: prismThemes.github,
        darkTheme: prismThemes.dracula,
        additionalLanguages: ['bash', 'json', 'yaml', 'c', 'cmake', 'docker'],
      },
      mermaid: {theme: {light: 'neutral', dark: 'dark'}},
    }),
};

module.exports = config;
