// Tauri externalBin expects a target-triple suffix at build time and strips
// it in the installed bundle. Build both executables from this checkout.
import { spawnSync } from 'node:child_process';
import { copyFileSync, mkdirSync, readFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const project = resolve(dirname(fileURLToPath(import.meta.url)), '..');
function run(program, args, capture = false) {
  const result = spawnSync(program, args, { cwd: project, encoding: 'utf8', stdio: capture ? 'pipe' : 'inherit' });
  if (result.error) throw result.error;
  if (result.status !== 0) throw new Error(program + ' failed' + (result.stderr ? ': ' + result.stderr : ''));
  return result.stdout;
}
const host = run('rustc', ['-vV'], true).match(/^host: (\S+)$/m)?.[1];
if (!host) throw new Error('rustc did not report a host triple');
const requested = process.env.TAURI_ENV_TARGET_TRIPLE || process.env.CARGO_BUILD_TARGET || host;
if (requested !== host) throw new Error('Build the native tools on the target architecture (' + requested + ')');
const build = join(project, '.native-build', host);
const output = join(build, 'bin');
const binaries = join(project, 'src-tauri', 'binaries');
const extension = process.platform === 'win32' ? '.exe' : '';
const config = ['-S', join(project, 'native'), '-B', build, '-DCMAKE_BUILD_TYPE=Release',
  '-DBUILD_SHARED_LIBS=OFF', '-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=' + output,
  '-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE=' + output];
if (process.platform === 'darwin') {
  const tauri = JSON.parse(readFileSync(join(project, 'src-tauri', 'tauri.conf.json'), 'utf8'));
  config.push('-DCMAKE_OSX_DEPLOYMENT_TARGET=' + tauri.bundle.macOS.minimumSystemVersion);
}
run('cmake', config);
run('cmake', ['--build', build, '--config', 'Release', '--parallel', '6', '--target', 'axent-workbench-client', 'axentd']);
mkdirSync(binaries, { recursive: true });
for (const executable of ['axent-workbench-client', 'axentd']) {
  copyFileSync(join(output, executable + extension), join(binaries, executable + '-' + host + extension));
}
