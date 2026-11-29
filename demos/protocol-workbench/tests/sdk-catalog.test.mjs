import assert from 'node:assert/strict';
import test from 'node:test';
import {createWorkbench} from '../src/model.js';

const device = (id, adapter) => ({endpointId:id, model:id, addressable:true, online:true,
  bindings:[{adapter, deviceId:id, online:true}]});
const exchange = {name:'axdp.exchange', adapter:'axdp', callable:true, sideEffect:'write',
  schemaFormat:'json-schema', requestSchema:{type:'object'}};

async function fixture(descriptor = exchange, apis = []) {
  const requests = [];
  const app = createWorkbench(async (cmd, args) => {
    if (cmd === 'connect_host') return {connectionId:'local'};
    if (cmd === 'disconnect_host') return;
    const r = args.request;
    requests.push(r);
    const inventory = [device('usb-1','axdp'),device('simulation','mock')];
    if (r.op === 'devices') return {ok:true,result:{devices:inventory}};
    if (r.op === 'methods') return {ok:true,result:{methods:r.adapter === 'axdp' ? [descriptor] : []}};
    if (r.op === 'describe') return {ok:true,result:descriptor};
    return {ok:true,result:{payloadHex:'0000'}};
  }, undefined, apis);
  await app.connect();
  return {app,requests};
}

test('an SDK draft is bound to the inspected AXDP device and its writable live contract', async () => {
  const {app,requests} = await fixture();
  assert.equal(typeof app.inspectAxdpExchange, 'function');
  const context = await app.inspectAxdpExchange();
  const params = {api:'DeviceAccessor.setPromptToneVolume(int32_t)', args:{volume:31}};
  assert.equal(requests.filter(r => r.op === 'call').length, 0);
  assert.equal(app.stageAxdpExchange(context, params), true);
  const ticket = app.prepareCall();
  assert.equal(ticket.needsConfirmation, true);
  assert.deepEqual(ticket.request, {op:'call', target:'usb-1', adapter:'axdp',
    method:'axdp.exchange',params,timeoutMs:5000});
  await app.send(ticket);
  assert.equal(requests.filter(r => r.op === 'call').length, 0);
  await app.send(ticket,true);
  assert.equal(app.state.result.result.payloadHex, '0000');
  await app.selectDevice('simulation');
  assert.equal(app.stageAxdpExchange(context,params), false);
});

test('a read-only host or mock binding cannot stage an SDK exchange', async () => {
  const {app,requests} = await fixture({...exchange,callable:false});
  assert.equal(typeof app.inspectAxdpExchange, 'function');
  assert.equal(app.stageAxdpExchange(await app.inspectAxdpExchange(), {api:'x',args:{}}),false);
  await app.selectDevice('simulation');
  const count = requests.length;
  assert.equal(app.stageAxdpExchange(await app.inspectAxdpExchange(), {api:'x',args:{}}),false);
  assert.equal(requests.length, count);
});

test('editing an exchange draft keeps SDK argument types, derived lengths and hex frames checked', async () => {
  const spec = {id:'readSetting', parameters:[{name:'buf',kind:'hex',type:'const uint8_t*',maxBytes:3},
    {name:'len',kind:'length',derivedFrom:'buf'},{name:'on',kind:'boolean'},
    {name:'mac',kind:'decimal',maximum:281474976710655}]};
  const wire = {type:'object',required:['command','payloadHex'],additionalProperties:false,
    properties:{command:{type:'integer',minimum:0,maximum:65535},payloadHex:{type:'string'}}};
  const named = {type:'object',required:['api','args'],additionalProperties:false,
    properties:{api:{type:'string'},args:{type:'object'}}};
  const {app} = await fixture({...exchange,requestSchema:{type:'object',oneOf:[wire,named]}}, [spec]);
  const good = {api:'readSetting',args:{buf:'ff',on:true,mac:'281474976710655'}};
  assert.ok(app.stageAxdpExchange(await app.inspectAxdpExchange(),good));
  for (const bad of [{},{command:4,payloadHex:'xyz'},{command:90000,payloadHex:'00'},
    {...good,args:{...good.args,len:1}},{...good,args:{...good.args,mac:'281474976710656'}},
    {...good,args:{...good.args,on:'true'}},{...good,args:{mac:'0',on:true}}]) {
    app.setDraft(JSON.stringify(bad));
    assert.equal(app.prepareCall(),null,JSON.stringify(bad));
  }
  for (const valid of [good,{command:4,payloadHex:'00'}]) {
    app.setDraft(JSON.stringify(valid));
    assert.ok(app.prepareCall());
  }
});
