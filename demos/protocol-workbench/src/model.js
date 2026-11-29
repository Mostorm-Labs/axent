import {validateExchange} from './sdk-input.js';

const object = value => value !== null && typeof value === 'object' && !Array.isArray(value);
const own = (value, key) => Object.prototype.hasOwnProperty.call(value, key);
const pretty = value => JSON.stringify(value, null, 2);
const now = () => globalThis.performance.now();

export function deviceKey(row) {
  return row.endpointId || JSON.stringify([row.adapter, row.deviceId]);
}
export function bindings(row) {
  return row?.bindings ?? (row?.adapter ? [row] : []);
}
export function deviceName(row) {
  return row?.model || bindings(row).find(b => b.model)?.model || row?.endpointId || row?.deviceId || '未命名设备';
}
export function distinctMethods(rows) {
  const byName = new Map();
  for (const row of rows) {
    if (!byName.has(row.name) || row.selected) byName.set(row.name, row);
  }
  return [...byName.values()];
}
export function errorOf(cause, fallback = 'bridge_error') {
  const value = typeof cause === 'string' ? { message: cause } : (cause || {});
  return { ...value, code: value.code || fallback, message: value.message || '宿主未返回错误说明' };
}
function requestFields(desc) {
  const schema = desc?.requestSchema;
  if (!schema) return [];
  if (desc.schemaFormat === 'axtp-object-v1') {
    return schema.definitions?.[schema.name]?.fields ?? [];
  }
  return Object.entries(schema.properties ?? {}).map(([name, field]) => ({
    ...field, name, required: schema.required?.includes(name) ?? false,
  }));
}
export { requestFields };
function initialDraft(desc) {
  const fields = requestFields(desc).filter(field => own(field, 'default'));
  const defaults = Object.fromEntries(fields.map(field => [field.name, field.default]));
  return Object.keys(defaults).length ? pretty(defaults) : '{}';
}

function validateValue(value, field, path, definitions) {
  const type = field.type;
  const fail = message => { throw new Error(path + ' ' + message); };
  if (Array.isArray(field.oneOf)) {
    const matches = field.oneOf.filter(alternative => {
      try { validateValue(value, alternative, path, definitions); return true; }
      catch { return false; }
    });
    if (matches.length !== 1) fail('须符合契约中的一种参数格式');
  }
  if (Array.isArray(field.enum) && !field.enum.some(option => JSON.stringify(option) === JSON.stringify(value))) {
    fail('不在可选值中');
  }
  if (field.codecSupported === false) fail('不受当前编解码器支持');
  if (value === null && field.nullable) return;
  if (type === 'string' && typeof value !== 'string') fail('应为字符串');
  if (['bool', 'boolean'].includes(type) && typeof value !== 'boolean') fail('应为布尔值');
  if (type === 'number' && !(typeof value === 'number' && Number.isFinite(value))) fail('应为数字');
  if (type === 'integer' || /^(u?int)(8|16|32|64)?$/.test(type || '')) {
    if (!Number.isSafeInteger(value)) fail('应为可精确表示的整数');
    const [, bits] = /(?:int)(8|16|32|64)$/.exec(type) || [];
    if (bits) {
      const unsigned = type.startsWith('u');
      const max = 2 ** (Number(bits) - (unsigned ? 0 : 1));
      if (value < (unsigned ? 0 : -max) || value >= max) fail('超出整数范围');
    }
  }
  if (typeof value === 'number' &&
      (value < (field.min ?? field.minimum ?? -Infinity) || value > (field.max ?? field.maximum ?? Infinity))) fail('超出允许范围');
  if (typeof value === 'string') {
    const length = definitions ? new TextEncoder().encode(value).length : [...value].length;
    if (length < (field.minLength ?? 0) || length > (field.maxLength ?? Infinity)) fail('长度超出允许范围');
    if (field.canonicalUint64Decimal && (!/^(?:0|[1-9]\d{0,19})$/.test(value) || BigInt(value) > 18446744073709551615n))
      fail('应为 uint64 范围内的十进制字符串');
  }
  if (type === 'array') {
    if (!Array.isArray(value)) fail('应为数组');
    const item = field.items || (field.array && {type: field.array.itemSchema || field.array.itemType});
    if (item) value.forEach((entry, i) => validateValue(entry, item, path + '[' + i + ']', definitions));
  }
  const definition = definitions?.[field.schema || type];
  if (type !== 'object' && !definition) return;
  if (!object(value)) fail('应为 JSON 对象');
  const schema = definition || field;
  const fields = schema.fields
    ? schema.fields.map(child => [child.name, child, child.required])
    : Object.entries(schema.properties || {}).map(([key, child]) => [key, child, schema.required?.includes(key)]);
  if (Object.keys(value).length > (schema.maxProperties ?? Infinity)) fail('的属性过多');
  for (const [key, child, required] of fields) {
    if (!own(value, key)) {
      if (required) fail('缺少必填字段 ' + key);
    } else {
      validateValue(value[key], child, path + '.' + key, definitions);
    }
  }
  if (schema.additionalProperties === false) {
    for (const name of Object.keys(value)) if (!fields.some(([key]) => key === name)) fail('包含未定义字段 ' + name);
  }
}
export function validateDraft(text, timeout, desc) {
  try {
    if (!/^\d+$/.test(String(timeout)) || Number(timeout) < 1 || Number(timeout) > 60000)
      throw new Error('超时应为 1–60000 毫秒的整数');
    let params;
    try { params = JSON.parse(text); } catch { throw new Error('JSON 语法错误'); }
    if (!object(params)) throw new Error('参数必须是 JSON 对象');
    // JSON.parse collapses duplicate keys and rounds large integers. Refuse
    // ambiguous input before constructing a device write from the parsed value.
    const keys = [];
    for (const [token] of text.matchAll(/"(?:\\.|[^"\\])*"\s*:?|[{}\[\]]/g)) {
      if (token === '{') keys.push(new Set());
      else if (token === '[') keys.push(null);
      else if (token === '}' || token === ']') keys.pop();
      else if (token.endsWith(':')) {
        const key = JSON.parse(token.slice(0, -1));
        if (keys.at(-1).has(key)) throw new Error('JSON 字段重复：' + key);
        keys.at(-1).add(key);
      }
    }
    const values = [params];
    while (values.length) {
      const value = values.pop();
      if (typeof value === 'number' && (!Number.isFinite(value) || (Number.isInteger(value) && !Number.isSafeInteger(value))))
        throw new Error('数值超出浏览器的精确范围');
      if (value !== null && typeof value === 'object') for (const child of Object.values(value)) values.push(child);
    }
    if (desc && (!object(desc.requestSchema) || !['axtp-object-v1','json-schema'].includes(desc.schemaFormat)))
      throw new Error('未收到有效的请求契约');
    if (desc?.requestSchema) {
      const s = desc.requestSchema;
      if (desc.schemaFormat === 'axtp-object-v1') {
        if (!s.definitions || !own(s.definitions, s.name)) throw new Error('请求契约缺少定义');
        validateValue(params, {type:s.name}, 'params', s.definitions);
      }
      else validateValue(params, s, 'params');
    }
    return {ok:true, params, timeoutMs:Number(timeout)};
  } catch (error) { return {ok:false, message:error.message}; }
}

export function createWorkbench(invoke, notify = () => {}, apis = []) {
  const sdkApis = new Map(apis.map(api => [api.id, api]));
  const state = {
    connectionId:null, url:null, status:'disconnected', hostInfo:null, error:null,
    devices:[], deviceKey:'', target:'', methods:[], method:'', adapter:'', descriptor:null,
    loading:'', draft:'{}', timeout:'5000', history:[], result:null, pending:false,
  };
  let hostGeneration = 0, inventoryGeneration = 0, selectionGeneration = 0, sequence = 0, probing = null;
  function resetSelection() {
    ++selectionGeneration;
    Object.assign(state, {methods:[], method:'', descriptor:null, draft:'{}', result:null, pending:false, error:null});
  }
  function resetHost(status, url) {
    ++inventoryGeneration;
    resetSelection();
    Object.assign(state, {connectionId:null, hostInfo:null, url, status, devices:[], deviceKey:'', target:'', adapter:'', loading:''});
    notify('all');
  }
  async function request(payload) {
    const connectionId = state.connectionId;
    try {
      const response = await invoke('request', {connectionId, request:payload});
      if (!response?.ok) throw response?.error || Error('宿主没有返回结果');
      return response.result;
    } catch (cause) {
      const error = errorOf(cause);
      if (connectionId && state.connectionId === connectionId &&
          ['not_connected', 'connection_closed', 'stale_connection', 'idle_shutdown'].includes(error.code)) {
        const record = state.result;
        ++hostGeneration;
        ++inventoryGeneration;
        resetSelection();
        Object.assign(state, {connectionId:null, hostInfo:null, status:'disconnected', loading:'', devices:[],
                              deviceKey:'', target:'', adapter:'', result:record, error});
        void discard(connectionId);
        notify('all');
      }
      throw cause;
    }
  }
  async function discard(id) {
    if (id) await invoke('disconnect_host', {connectionId:id}).catch(() => {});
  }
  async function connect(url = null) {
    const ticket = ++hostGeneration;
    const previous = state.connectionId;
    resetHost('connecting', url);
    await discard(previous);
    if (ticket !== hostGeneration) return;
    try {
      const host = await invoke('connect_host', {url});
      if (ticket !== hostGeneration) { await discard(host.connectionId); return; }
      state.connectionId = host.connectionId;
      state.hostInfo = host.hostInfo || null;
      state.status = 'connected';
      await refresh();
    } catch (cause) {
      if (ticket !== hostGeneration) return;
      state.status = 'error'; state.error = errorOf(cause, 'connection_failed'); notify('all');
    }
  }
  async function disconnect() {
    const old = state.connectionId;
    ++hostGeneration;
    resetHost('disconnected', null);
    await discard(old);
  }
  async function checkConnection() {
    const id = state.connectionId;
    if (!id || state.loading || state.pending || probing === id) return;
    probing = id;
    // Only test the host's cached directory. A device error or a read timeout
    // alone does not retire the host, and this probe never enters call history.
    try { await request({op:'devices'}); } catch { /* request retires a definitively lost session. */ }
    finally { if (probing === id) probing = null; }
  }
  async function refresh() {
    if (!state.connectionId) return;
    const ticket = ++inventoryGeneration;
    state.loading = 'devices'; state.error = null; notify('all');
    try {
      const data = await request({op:'devices'});
      if (ticket !== inventoryGeneration) return;
      state.devices = data.devices || [];
      const selected = state.devices.find(d => deviceKey(d) === state.deviceKey)
        || state.devices.find(d => d.addressable && d.online) || state.devices[0];
      await selectDevice(selected ? deviceKey(selected) : '', true);
    } catch (cause) {
      if (ticket !== inventoryGeneration) return;
      state.loading = ''; state.error = errorOf(cause); notify('all');
    }
  }
  async function selectDevice(key, preserve = false) {
    const row = state.devices.find(d => deviceKey(d) === key);
    const keep = preserve && state.deviceKey === key;
    if (!keep || !bindings(row).some(b => b.adapter === state.adapter && b.online)) state.adapter = '';
    state.deviceKey = key; state.target = row?.endpointId || '';
    await loadMethods(row, keep);
  }
  async function selectAdapter(name) {
    const row = state.devices.find(d => deviceKey(d) === state.deviceKey);
    if (name && !bindings(row).some(b => b.adapter === name && b.online)) return;
    state.adapter = name;
    await loadMethods(row, false, state.method);
  }
  async function loadMethods(row, keep, preferredMethod = '') {
    const prior = keep ? {method:state.method, draft:state.draft} : {method:preferredMethod};
    resetSelection();
    const token = selectionGeneration;
    if (!row?.online || !row.addressable || !state.target) { state.loading = ''; notify('all'); return; }
    state.loading = 'methods'; notify('all');
    try {
      const data = await request({op:'methods', target:state.target, ...(state.adapter && {adapter:state.adapter})});
      if (token !== selectionGeneration) return;
      state.methods = distinctMethods(data.methods || []);
      const first = state.methods.find(m => m.name === prior?.method) ||
        state.methods.find(m => m.name === 'device.getInfo' && m.callable) ||
        state.methods.find(m => m.sideEffect === 'read' && m.callable) || state.methods[0];
      await selectMethod(first?.name || '', first && first.name === prior?.method ? prior.draft : undefined);
    } catch (cause) {
      if (token !== selectionGeneration) return;
      state.loading = ''; state.error = errorOf(cause); notify('all');
    }
  }
  async function selectMethod(name, retainedDraft) {
    const ticket = ++selectionGeneration;
    Object.assign(state, {method:name, descriptor:null, draft:'{}', pending:false, result:null, error:null,
                          loading:name ? 'describe' : ''});
    notify('all');
    if (!name) return;
    try {
      const desc = await request({op:'describe', target:state.target, method:name, ...(state.adapter && {adapter:state.adapter})});
      if (ticket !== selectionGeneration) return;
      state.descriptor = desc; state.draft = retainedDraft ?? initialDraft(desc);
    } catch (cause) {
      if (ticket !== selectionGeneration) return;
      state.error = errorOf(cause);
    }
    state.loading = ''; notify('all');
  }
  async function inspectAxdpExchange() {
    const connectionId = state.connectionId, target = state.target;
    const row = state.devices.find(d => deviceKey(d) === state.deviceKey);
    if (!connectionId || !target || !row?.online || !row.addressable ||
        !bindings(row).some(b => b.adapter === 'axdp' && b.online))
      return {reason:'选择具有在线 AXDP 绑定的设备后可载入请求'};
    const route = {target, adapter:'axdp'};
    const changed = () => state.connectionId !== connectionId || state.target !== target;
    try {
      const {methods} = await request({op:'methods', ...route});
      if (changed()) return {reason:'目标已切换'};
      if (!methods?.some(m => m.name === 'axdp.exchange' && m.adapter === 'axdp'))
        return {reason:'此 Host 尚未为该设备注册 axdp.exchange'};
      const descriptor = await request({op:'describe', method:'axdp.exchange', ...route});
      if (changed()) return {reason:'目标已切换'};
      if (descriptor?.name !== 'axdp.exchange' || descriptor.adapter !== 'axdp' || descriptor.ambiguous ||
          !descriptor.callable || descriptor.sideEffect !== 'write')
        return {reason:'此 Host 未开放 AXDP 透传写权限'};
      return {connectionId, target, methods, descriptor};
    } catch (error) {
      return {reason:errorOf(error).message};
    }
  }
  function stageAxdpExchange(context, params) {
    if (!context?.descriptor || context.connectionId !== state.connectionId || context.target !== state.target ||
        state.pending || state.loading) return false;
    const draft = pretty(params);
    if (!validateDraft(draft, state.timeout, context.descriptor).ok) return false;
    resetSelection();
    Object.assign(state, {adapter:'axdp', methods:distinctMethods(context.methods), method:'axdp.exchange',
                          descriptor:context.descriptor, draft});
    notify('all');
    return true;
  }
  function validateCurrentDraft() {
    const validation = validateDraft(state.draft, state.timeout, state.descriptor);
    if (validation.ok && state.method === 'axdp.exchange' && state.descriptor?.adapter === 'axdp') {
      try { validateExchange(validation.params, sdkApis); }
      catch (error) { return {ok:false, message:error.message}; }
    }
    return validation;
  }
  function prepareCall(validation = validateCurrentDraft()) {
    const desc = state.descriptor;
    if (state.pending || state.loading || !state.connectionId || desc?.callable !== true || desc.ambiguous || !validation.ok) return null;
    return { generation:selectionGeneration, id:state.connectionId, draft:state.draft, needsConfirmation:desc.sideEffect !== 'read',
             request:{op:'call', target:state.target, method:state.method, params:validation.params,
                      timeoutMs:validation.timeoutMs, ...(state.adapter && {adapter:state.adapter})} };
  }
  async function send(ticket, confirmed = false) {
    const current = prepareCall();
    if (!ticket || !current || ticket.generation !== selectionGeneration || ticket.id !== state.connectionId ||
        ticket.draft !== state.draft || ticket.request.timeoutMs !== Number(state.timeout) ||
        (current.needsConfirmation && !confirmed)) return;
    const record = { id:++sequence, request:current.request, url:state.url, time:Date.now(), status:'pending' };
    state.pending = true; state.result = record;
    state.history.unshift(record); state.history.length = Math.min(100, state.history.length);
    notify('call');
    const start = now();
    try { record.result = await request(current.request); record.status = 'success'; }
    catch (cause) {
      record.error = errorOf(cause);
      if (!record.error.delivery) Object.assign(record.error, {delivery:'unknown', retryable:false});
      record.status = 'error';
    }
    record.elapsed = Math.round(now() - start);
    if (ticket.generation === selectionGeneration) state.pending = false;
    notify('call');
    // An unconfirmed device result is not proof that the host was lost. Ask
    // the cached directory once; never replay the original operation.
    if (record.error?.code === 'unconfirmed_response' && state.connectionId === current.id) void checkConnection();
  }
  return {state, connect, disconnect, checkConnection, refresh, selectDevice, selectAdapter, selectMethod,
          inspectAxdpExchange, stageAxdpExchange, validateCurrentDraft, prepareCall, send,
          setDraft(text) { state.draft = text; notify('input'); },
          setTimeout(value) { state.timeout = value; notify('input'); }};
}
