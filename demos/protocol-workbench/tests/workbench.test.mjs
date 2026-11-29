import test from 'node:test';
import assert from 'node:assert/strict';
import { createWorkbench, validateDraft } from '../src/model.js';

const device = id => ({ endpointId: id, online: true, addressable: true, bindings: [{ adapter: 'a', online: true }] });
const method = (name, sideEffect = 'read') => ({ name, adapter: 'a', sideEffect, callable: true });
const descriptor = m => ({ ...m, requestSchema: { type: 'object', maxProperties: 0 }, schemaFormat: 'json-schema' });
function deferred() {
  let resolve;
  const promise = new Promise(done => { resolve = done; });
  return { promise, resolve };
}
function rig(respond) {
  const calls = [];
  const invoke = async (cmd, args) => {
    calls.push({ cmd, args });
    if (cmd === 'connect_host') return { connectionId: 'live' };
    if (cmd === 'disconnect_host') return null;
    return { ok: true, result: await respond(args.request) };
  };
  return { app: createWorkbench(invoke), calls };
}

test('the selected live device supplies its methods and contract; connecting never issues a device call', async () => {
  const m = method('device.getInfo');
  const { app, calls } = rig(r => ({
    devices: { devices: [device('A')] }, methods: { methods: [method('setting.set', 'write'), m] },
    describe: descriptor(m),
  }[r.op]));
  await app.connect();
  assert.equal(app.state.target, 'A');
  assert.equal(app.state.method, 'device.getInfo');
  assert.deepEqual(calls.map(c => c.args.request?.op).filter(Boolean), ['devices', 'methods', 'describe']);
  assert.equal(app.state.history.length, 0);
});

test('a late describe cannot overwrite the method chosen on another device', async () => {
  const slow = deferred(), requested = deferred();
  const { app } = rig(r => {
    if (r.op === 'devices') return { devices: [device('A'), device('B')] };
    if (r.op === 'methods') return { methods: [method(r.target + '.info')] };
    if (r.target === 'A') { requested.resolve(); return slow.promise; }
    return descriptor(method('B.info'));
  });
  const first = app.connect();
  await requested.promise;
  await app.selectDevice('B');
  slow.resolve(descriptor(method('A.info')));
  await first;
  assert.equal(app.state.descriptor.name, 'B.info');
});

test('one endpoint with AXTP and AXDP blocks ambiguous calls and forwards the selected adapter', async () => {
  const target = 'endpoint/conference-unit', info = 'device.getInfo';
  const catalogs = {
    axtp: [info, 'stream.flowControl.get'],
    axdp: [info, 'axdp.getPromptToneVolume'],
  };
  const names = () => app.state.methods.map(row => row.name).sort();
  const { app, calls } = rig(r => {
    if (r.op === 'devices') return {devices:[{
      ...device(target), bindings:Object.keys(catalogs).map(adapter => ({adapter, online:true})),
    }]};
    assert.equal(r.target, target);
    if (r.op === 'methods') {
      const providers = r.adapter ? [r.adapter] : Object.keys(catalogs);
      return {methods:providers.flatMap(adapter => catalogs[adapter].map(name => ({
        ...method(name), adapter, selected:Boolean(r.adapter) || name !== info,
      })))};
    }
    if (r.op === 'describe' && !r.adapter && r.method === info)
      return {name:info, callable:false, ambiguous:true, candidates:['axtp', 'axdp']};
    assert.ok(catalogs[r.adapter]?.includes(r.method), 'target must provide this method through the requested adapter');
    if (r.op === 'describe') return descriptor({...method(r.method), adapter:r.adapter});
    assert.equal(r.op, 'call');
    return {via:r.adapter};
  });
  await app.connect();
  assert.deepEqual(names(), ['axdp.getPromptToneVolume', info, 'stream.flowControl.get']);
  assert.equal(app.state.method, info);
  assert.deepEqual(app.state.descriptor.candidates, ['axtp', 'axdp']);
  assert.equal(app.prepareCall(), null);
  await app.send(app.prepareCall(), true);
  assert.equal(calls.filter(c => c.args.request?.op === 'call').length, 0);

  await app.selectAdapter('axdp');
  assert.deepEqual(names(), [info, 'axdp.getPromptToneVolume'].sort());
  await app.send(app.prepareCall());
  const selected = calls.slice(-3).map(c => c.args.request);
  assert.deepEqual(selected.map(r => [r.op, r.target, r.adapter]), [
    ['methods', target, 'axdp'], ['describe', target, 'axdp'], ['call', target, 'axdp'],
  ]);
  assert.equal(selected[1].method, info);
  assert.equal(selected[2].method, info);
  assert.equal(app.state.result.result.via, 'axdp');
  await app.selectAdapter('axtp');
  assert.deepEqual(names(), [info, 'stream.flowControl.get']);
  assert.equal(app.state.descriptor.adapter, 'axtp');
  assert.equal(app.state.history.length, 1);
});

test('write confirmation binds the draft, target and adapter; an uncertain write is recorded once', async () => {
  const write = method('settings.set', 'write');
  const { app, calls } = rig(r => {
    if (r.op === 'devices') return { devices: [device('A')] };
    if (r.op === 'methods') return { methods: [write] };
    if (r.op === 'describe') return { ...write, requestSchema: { type: 'object' }, schemaFormat: 'json-schema' };
    throw { code: 'timeout', delivery: 'unknown', retryable: false };
  });
  await app.connect();
  assert.equal(app.prepareCall().needsConfirmation, true);
  await app.send(app.prepareCall(), false);
  const old = app.prepareCall();
  app.setDraft('{"x":1}');
  await app.send(old, true);
  assert.equal(calls.filter(c => c.args.request?.op === 'call').length, 0);
  await app.selectAdapter('a');
  await app.send(app.prepareCall(), true);
  const actual = calls.filter(c => c.args.request?.op === 'call');
  assert.equal(actual.length, 1);
  assert.equal(actual[0].args.request.adapter, 'a');
  assert.equal(app.state.history[0].error.delivery, 'unknown');
});

test('AXTP boolean and required fields are checked before submission', () => {
  const d = { schemaFormat: 'axtp-object-v1', requestSchema: {name:'P',definitions:{P:{fields:[
    {name:'enabled', type:'bool', required:true},
  ]}}}};
  assert.equal(validateDraft('{"enabled":false}', '5000', d).ok, true);
  for (const body of ['{}', '{"enabled":"true"}', '[]', 'not json'])
    assert.equal(validateDraft(body, '5000', d).ok, false);
  assert.equal(validateDraft('{"enabled":true}', '60001', d).ok, false);
  assert.equal(validateDraft('{"a":1,"a":2}', '5000', null).ok, false);
  assert.equal(validateDraft('{"a":9007199254740993}', '5000', null).ok, false);
});

test('a previous device reply remains in its own history entry after a target switch', async () => {
  const slow = deferred(), sent = deferred();
  const read = method('sensor.read');
  const {app} = rig(r => {
    if (r.op === 'devices') return {devices:[device('A'),device('B')]};
    if (r.op === 'methods') return {methods:[read]};
    if (r.op === 'describe') return descriptor(read);
    if (r.target === 'A') { sent.resolve(); return slow.promise; }
    return {device:'B'};
  });
  await app.connect();
  const pending = app.send(app.prepareCall());
  await sent.promise;
  await app.selectDevice('B');
  await app.send(app.prepareCall());
  slow.resolve({device:'A'}); await pending;
  assert.equal(app.state.result.result.device, 'B');
  assert.equal(app.state.history[1].result.device, 'A');
});

test('losing a host preserves the original write outcome; an unavailable device keeps its host', async () => {
  const write = method('settings.set', 'write');
  let failure = {code:'unavailable', delivery:'not_sent', retryable:true};
  let writes = 0, closes = 0;
  const app = createWorkbench(async (cmd, {request}) => {
    if (cmd === 'connect_host') return {connectionId:'host'};
    if (cmd === 'disconnect_host') { ++closes; return; }
    if (request.op === 'devices') return {ok:true,result:{devices:[device('A')]}};
    if (request.op === 'methods') return {ok:true,result:{methods:[write]}};
    if (request.op === 'describe') return {ok:true,result:descriptor(write)};
    ++writes;
    return {ok:false,error:failure};
  });
  await app.connect();
  await app.send(app.prepareCall(), true);
  assert.equal(app.state.status, 'connected');
  failure = {code:'connection_closed', delivery:'unknown', retryable:false, message:'helper stopped'};
  await app.send(app.prepareCall(), true);
  assert.equal(app.state.connectionId, null);
  assert.equal(app.state.status, 'disconnected');
  assert.equal(app.state.devices.length, 0);
  assert.deepEqual(app.state.result.error, failure);
  assert.equal(closes, 1);
  await app.connect();
  assert.equal(app.state.status, 'connected');
  assert.equal(writes, 2);
});
