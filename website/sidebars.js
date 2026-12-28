// @ts-check
/** @type {import('@docusaurus/plugin-content-docs').SidebarsConfig} */
const sidebars = {
  docs: [
    'getting-started',
    'features',
    'studio',
    {
      type: 'category',
      label: 'Concepts',
      collapsed: false,
      items: ['architecture', 'protocols', 'methods', 'nodesets'],
    },
    {
      type: 'category',
      label: 'Gateway',
      collapsed: false,
      items: ['bridges', 'connectors', 'connector-reference', 'plc-writes', 'siemens-s7', 'beckhoff-ads', 'omron-fins', 'mitsubishi-melsec', 'keyence-kv', 'panasonic-fp', 'saia-pcd', 'unitronics', 'allen-bradley-cip', 'allen-bradley-pccc', 'bacnet', 'sparkplug', 'edge-fleet', 'pubsub'],
    },
    {
      type: 'category',
      label: 'Reference',
      collapsed: false,
      items: ['configuration', 'config-reference', 'rest-api', 'security'],
    },
    {
      type: 'category',
      label: 'Deployment',
      collapsed: false,
      items: [
        'deployment/docker',
        'deployment/docker-compose',
        'deployment/laptop-lab',
        'deployment/kubernetes',
        'deployment/helm',
        'deployment/production',
      ],
    },
    'connector-modules',
    'development',
    {
      type: 'category',
      label: 'Roadmap',
      collapsed: false,
      items: ['industrial-protocols', 'files-and-euromap', 'robots', 'mobile-robots'],
    },
  ],
};

module.exports = sidebars;
