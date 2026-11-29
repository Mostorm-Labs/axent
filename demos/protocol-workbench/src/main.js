import { invoke } from '@tauri-apps/api/core';
import { createWorkbench } from './model.js';
import { createView } from './view.js';
import catalog from '../../../adapters/axdp/api_catalog.json';
import callbacks from './axdp-callbacks.json';
import './style.css';
import './sdk-catalog.css';

let view;
const app = createWorkbench(invoke, part => view?.render(part), catalog.apis);
view = createView(document.getElementById('app'), app, {...catalog, callbacks});
void app.connect();
function checkVisibleHost() {
  if (!document.hidden) void app.checkConnection();
}
document.addEventListener('visibilitychange', checkVisibleHost);
window.addEventListener('focus', checkVisibleHost);
const heartbeat = setInterval(checkVisibleHost, 10000);
window.addEventListener('pagehide', () => clearInterval(heartbeat), {once:true});
