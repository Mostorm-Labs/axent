import { defineConfig } from 'vite';

export default defineConfig({
  clearScreen: false,
  server: { host: '127.0.0.1', port: 1420, strictPort: true,
    fs: { allow: ['.', '../../adapters/axdp/api_catalog.json'] },
    watch: { ignored: ['**/src-tauri/**', '**/.native-build/**'] } },
  build: { target: ['safari16', 'chrome105'] },
});
