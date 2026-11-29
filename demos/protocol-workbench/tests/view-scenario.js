// Loaded only by the isolated browser test server.
import { createWorkbench } from '/src/model.js';
import { createView } from '/src/view.js';

const check = (value, message) => { if (!value) throw new Error(message); };
const root = document.querySelector('#app');
const writes = [];
const read = {name:'device.getInfo', adapter:'test', callable:true, sideEffect:'read'};
const write = {...read, name:'settings.set', sideEffect:'write'};
const stub = async (cmd, args) => {
  if (cmd === 'connect_host') {
    if (args.url) throw {code:'connection_failed',message:'test host unreachable',delivery:'not_sent'};
    return {connectionId:'actual-test-connection',hostInfo:{mode:'foreground'}};
  }
  if (cmd === 'disconnect_host') return null;
  const r = args.request, meta = r.method === write.name ? write : read;
  if (r.op === 'devices') return {ok:true,result:{devices:[{endpointId:'A',model:'Fixture',addressable:true,online:true,
    bindings:[{adapter:'test',deviceId:'local-1',online:true,transport:'hid'}]}]}};
  if (r.op === 'methods') return {ok:true,result:{methods:[read,write]}};
  if (r.op === 'describe') return {ok:true,result:{...meta,schemaFormat:'json-schema',
    requestSchema:{type:'object'}, responseSchema:{type:'object'}, permission:'fixture'}};
  writes.push(r);
  return {ok:false,error:{code:'timeout',message:'no ACK',delivery:'unknown',retryable:false}};
};
let view;
const app = createWorkbench(stub, section => view?.render(section));
const get = selector => { const element = root.querySelector(selector); check(element, selector); return element; };
const click = selector => get(selector).click();
const settle = () => new Promise(resolve => setTimeout(resolve, 0));
try {
  view = createView(root, app);
  await app.connect();
  check(!writes.length && get('.host-summary').textContent.includes('前台进程'), 'live connection and no fabricated calls');
  const search = get('#method-search');
  search.value = 'settings'; search.dispatchEvent(new Event('input', {bubbles:true}));
  check(root.querySelectorAll('[data-method]').length === 1, 'method filtering');
  click('[data-method="settings.set"]'); await settle();
  click('[data-editor="schema"]');
  check(get('.schema-details').textContent.includes('请求 Schema'), 'method contract');
  click('[data-editor="params"]');
  const input = get('#params');
  input.value = '{'; input.dispatchEvent(new Event('input',{bubbles:true}));
  check(get('[data-action=send]').disabled, 'invalid syntax cannot be submitted');
  input.value = '{}'; input.dispatchEvent(new Event('input',{bubbles:true}));
  click('[data-action=send]');
  check(get('#confirm-dialog').open && !writes.length, 'confirmation before write');
  click('[data-action=cancel-write]');
  check(!writes.length, 'cancel sends nothing');
  click('[data-action=send]'); click('[data-action=confirm-write]'); await settle();
  check(writes.length === 1 && get('.error-detail').textContent.includes('结果未知'), 'single unknown write');
  click('[data-output=history]'); click('[data-record]');
  check(get('.history-context').textContent.includes('settings.set'), 'history inspection');
  click('[data-action=open-connect]'); click('[name=mode][value=remote]');
  get('#host-url').value = 'ws://127.0.0.1:65530'; get('#connection-form').requestSubmit(); await settle();
  check(get('.error-banner').textContent.includes('connection_failed') && root.querySelectorAll('.device-card').length === 0, 'connection failure');
  click('[data-action=open-connect]'); click('[name=mode][value=local]');
  get('#connection-form').requestSubmit(); await settle();
  check(get('.workspace-title').textContent === 'Fixture' && writes.length === 1, 'reconnect without replay');
  document.documentElement.dataset.testResult = 'passed';
} catch (error) {
  document.documentElement.dataset.testResult = 'failed';
  document.body.textContent = error.stack || String(error);
}
