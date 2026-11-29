import test from 'node:test';
import assert from 'node:assert/strict';
import { existsSync } from 'node:fs';
import { mkdtemp, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { createServer } from 'vite';

const chrome = [process.env.CHROME_BIN, '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
  '/usr/bin/google-chrome', '/usr/bin/chromium',
  join(process.env.PROGRAMFILES || '', 'Google/Chrome/Application/chrome.exe')].find(path => path && existsSync(path));
test('rendered workbench filters, validates, confirms writes and recovers without replay', {skip:!chrome, timeout:45000}, async () => {
  const temp = await mkdtemp(join(tmpdir(), 'axent-ui-'));
  let server;
  try {
    server = await createServer({root:fileURLToPath(new URL('../', import.meta.url)),configFile:false,
      cacheDir:join(temp,'deps'), logLevel:'error', server:{host:'127.0.0.1',port:0,hmr:false},
      plugins:[{name:'isolated-workbench-test',configureServer(s) {
        s.middlewares.use('/__workbench_test', (_req,res) => {
          res.setHeader('Content-Type','text/html; charset=utf-8');
          res.end('<!doctype html><div id="app"></div><script type="module" src="/tests/view-scenario.js"></script>');
        });
      }}]});
    await server.listen();
    const port = server.httpServer.address().port;
    const {stdout} = await promisify(execFile)(chrome, ['--headless','--disable-gpu','--disable-background-networking',
      '--no-first-run','--no-default-browser-check', '--user-data-dir=' + join(temp,'profile'), '--dump-dom',
      '--virtual-time-budget=4000', 'http://127.0.0.1:' + port + '/__workbench_test'],
      {timeout:30000,maxBuffer:2*1024*1024});
    assert.ok(stdout.includes('data-test-result="passed"'), stdout.slice(-1600));
  } finally { await server?.close(); await rm(temp, {recursive:true,force:true,maxRetries:5,retryDelay:100}); }
});
