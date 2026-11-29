// Loaded by the browser fixture, with the same view and model as Tauri.
import {createWorkbench} from '/src/model.js';
import {createView} from '/src/view.js';

const root = document.querySelector('#app');
const get = selector => { const el = root.querySelector(selector); if (!el) throw Error(selector); return el; };
const click = selector => get(selector).click();
const change = (selector,value) => {
  const el = get(selector); el.value = value; el.dispatchEvent(new Event('input', {bubbles:true}));
};
const check = (ok, hint) => {if (!ok) throw Error(hint);};
const settle = () => new Promise(res => setTimeout(res,0));
const item = {id:'DeviceAccessor.fixture(EnableState,const uint8_t*,size_t,uint64_t)', name:'fixture',
  owner:'DeviceAccessor', signature:'int fixture(EnableState state, const uint8_t* buf, size_t len, uint64_t id)',
  parameters:[{name:'state', type:'EnableState', kind:'enum', options:[{name:'Enabled',value:1},{name:'Disabled',value:0}]},
    {name:'buf',type:'const uint8_t*',kind:'hex',maxBytes:3}, {name:'len',type:'size_t',kind:'length',derivedFrom:'buf'},
    {name:'id',type:'uint64_t',kind:'decimal'}],
  declaration:'third_party/mock.h:3', families:{alpha:{callable:true,source:'alpha.cpp:1'},
    beta:{callable:false,source:'beta.cpp:2',reason:'No handler'}}};
const unavailable = {...item,id:'stub()',name:'stub', signature:'int stub()',parameters:[],
  families:{alpha:{callable:false,reason:'TODO'},beta:{callable:false,reason:'Unsupported'}}};
const catalog = {apis:[item,unavailable],callbacks:[{name:'onFixture',owner:'Delegate',
  signature:'void onFixture(bool ok)',declaration:'mock.h:2',emitters:['src/example.cpp:23']}]};
const operation = {name:'axdp.exchange',adapter:'axdp',sideEffect:'write',callable:true,
  schemaFormat:'json-schema',requestSchema:{type:'object'}};
const calls = [];
let view;
const app = createWorkbench(async (command,{request}) => {
  if (command === 'connect_host') return {connectionId:'catalog-test'};
  if (request.op === 'devices') return {ok:true,result:{devices:[{endpointId:'D',model:'D',
    online:true,addressable:true,bindings:[{adapter:'axdp',online:true}]}]}};
  if (request.op === 'methods') return {ok:true,result:{methods:[operation]}};
  if (request.op === 'describe') return {ok:true,result:operation};
  calls.push(request);
  return {ok:true,result:{payloadHex:'03'}};
},part => view?.render(part));

try {
  view = createView(root,app,catalog);
  click('[data-action=open-sdk]'); await settle();
  check(get('#sdk-dialog').open && get('#sdk-load').disabled, 'offline catalog');
  change('#sdk-search','stub'); click('[data-sdk-entry]');
  check(get('#sdk-detail').textContent.includes('Unsupported'), 'per-family stub reason');
  click('[data-sdk-tab=callbacks]');
  change('#sdk-search','onFixture');
  check(get('#sdk-detail').textContent.includes('src/example.cpp:23') && get('#sdk-load').disabled,'callback reference');
  click('[data-sdk-tab=apis]');
  change('#sdk-search','fixture'); click('[data-sdk-entry]');
  change('[name="state"]','1'); change('[name="id"]','18446744073709551615'); change('[name="buf"]','oops');
  check(get('#sdk-validation').textContent.includes('十六进制'), 'hex error');
  change('[name="buf"]','00010203'); check(get('#sdk-validation').textContent.includes('3'), 'length limit');
  change('[name="buf"]','0001'); check(get('#sdk-preview').textContent.includes('18446744073709551615'), 'uint64 precision');
  check(!root.querySelector('input[name=len]'), 'byte lengths derived in SDK');
  await app.connect(); await settle(); click('#sdk-load'); await settle();
  check(!get('#sdk-dialog').open && !calls.length, 'staging did not send');
  click('[data-action=send]'); check(get('#confirm-dialog').open && !calls.length,'write confirmation');
  click('[data-action=confirm-write]'); await settle();
  const req = calls[0];
  check(req.adapter === 'axdp' && req.method === 'axdp.exchange' && req.params.api === item.id, 'pinned route');
  check(req.params.args.buf === '0001' && req.params.args.state === 1 &&
    req.params.args.id === '18446744073709551615' && !('len' in req.params.args), 'typed arguments');
  document.documentElement.dataset.testResult = 'passed';
} catch (error) {
  document.documentElement.dataset.testResult = 'failed';
  document.body.textContent = error.stack || String(error);
}
