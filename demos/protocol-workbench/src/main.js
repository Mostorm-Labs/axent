import { invoke } from '@tauri-apps/api/core';
import { createWorkbench } from './model.js';
import { createView } from './view.js';
import './style.css';

let view;
const app = createWorkbench(invoke, part => view?.render(part));
view = createView(document.getElementById('app'), app);
void app.connect();
function checkVisibleHost() {
  if (!document.hidden) void app.checkConnection();
}
document.addEventListener('visibilitychange', checkVisibleHost);
window.addEventListener('focus', checkVisibleHost);
const heartbeat = setInterval(checkVisibleHost, 10000);
window.addEventListener('pagehide', () => clearInterval(heartbeat), {once:true});
