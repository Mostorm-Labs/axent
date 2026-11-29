import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const demo = fileURLToPath(new URL('../', import.meta.url));

test('offline callback index matches both delegates, including overloads and SDK emission sites', () => {
  execFileSync(process.execPath, ['scripts/audit-axdp-callbacks.mjs', '--check'], {cwd:demo});
  const catalog = JSON.parse(readFileSync(new URL('../src/axdp-callbacks.json', import.meta.url)));
  const key = row => row.owner + '.' + row.signature;
  assert.equal(new Set(catalog.map(key)).size, catalog.length);
  const sample = name => catalog.find(row => row.name === name);
  assert.equal(catalog.filter(row => row.name === 'onGetTestResult').length, 2);
  assert.equal(sample('onRebootDevice').emitters.length, 0); // The SDK only has a commented-out call.
  assert.ok(sample('onGetPromptToneVolume').emitters.some(s => s.includes('message_recv_handler.cpp:')));
  assert.ok(sample('onHumanInterfaceEvent').emitters.some(s => s.includes('human_interface_handler.cpp:')));
});
