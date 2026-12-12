// Rewrites relative links in docs/ that do not point to another page (a .md
// file) into links to the file on GitHub: configs, scripts, manifests. The
// Markdown then works the same on GitHub and in the site.
const path = require('path');

function walk(node, fn) {
  fn(node);
  if (node.children) node.children.forEach((c) => walk(c, fn));
}

module.exports = function repoLinks(options) {
  const {repoRoot, blobBase, treeBase} = options;
  return (tree, file) => {
    const dir = path.dirname(file.path);
    walk(tree, (node) => {
      if (node.type !== 'link' || !node.url) return;
      const url = node.url;
      if (/^[a-z][a-z0-9+.-]*:/i.test(url) || url.startsWith('#') || url.startsWith('/')) return;
      const [target] = url.split('#');
      if (/\.mdx?$/.test(target)) return;
      const abs = path.resolve(dir, target);
      const rel = path.relative(repoRoot, abs).split(path.sep).join('/');
      if (rel.startsWith('..')) return;
      const isDir = target.endsWith('/') || !path.extname(target);
      node.url = `${isDir ? treeBase : blobBase}/${rel}`;
    });
  };
};
