// Rebuild the offline callback reference from the pinned SDK's delegates and
// actual invocation sites. Overloads in these two delegates differ by arity.
import { readFileSync, readdirSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('../../../', import.meta.url));
const catalogPath = resolve(root, 'demos/protocol-workbench/src/axdp-callbacks.json');
const sdk = 'third_party/axdp';
function source(path) {
  const text = readFileSync(resolve(root, path), 'utf8');
  return text.replace(/\/\*[\s\S]*?\*\/|\/\/[^\n]*|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'/g,
    (token) => token.replace(/[^\n]/g, ' '));
}
const lineOf = (text, index) => text.slice(0, index).split('\n').length;

function argumentCount(text, open) {
  let depth = 1, count = 0;
  for (let i = open + 1; i < text.length; ++i) {
    if (text[i] === '(') depth++;
    if (text[i] === ')' && --depth === 0) return text.slice(open + 1, i).trim() ? count + 1 : 0;
    if (text[i] === ',' && depth === 1) count++;
  }
  throw new Error('Unclosed SDK call at ' + open);
}

const entries = new Map();
for (const [header, owner] of [['axdp_api.h', 'EventCallbackDelegate'], ['axdp_api_ex.h', 'EventCallbackDelegateEx']]) {
  const path = sdk + '/include/' + header;
  const text = source(path);
  const start = text.indexOf('class AXDP_API ' + owner);
  const end = text.indexOf('class AXDP_API DeviceAccessor', start);
  if (start < 0 || end <= start) throw new Error('Missing ' + owner + ' in ' + path);
  const scope = text.slice(start, end);
  for (const match of scope.matchAll(/\bvirtual\s+void\s+(on\w+)\s*\(([^()]*)\)/g)) {
    const [signature, name] = match;
    const id = name + '/' + argumentCount(signature, signature.indexOf('('));
    if (entries.has(id)) throw new Error('Overload needs type resolution: ' + id);
    entries.set(id, {name, owner, signature:signature.replace(/^virtual\s+/, '').replace(/\s+/g, ' '),
      declaration:path + ':' + lineOf(text, start + match.index), emitters:[]});
  }
}

for (const file of readdirSync(resolve(root, sdk, 'src')).filter(f => f.endsWith('.cpp')).sort()) {
  const path = sdk + '/src/' + file;
  const text = source(path);
  for (const match of text.matchAll(/->\s*(on\w+)\s*\(/g)) {
    const name = match[1];
    const id = name + '/' + argumentCount(text, match.index + match[0].length - 1);
    const row = entries.get(id);
    if (row) row.emitters.push(path + ':' + lineOf(text, match.index));
  }
}
const encoded = '[\n' + [...entries.values()].map(row => '  ' + JSON.stringify(row)).join(',\n') + '\n]\n';
if (process.argv.includes('--check')) {
  if (readFileSync(catalogPath, 'utf8') !== encoded) throw new Error('Rebuild the AXDP callback catalog');
} else {
  writeFileSync(catalogPath, encoded);
}
