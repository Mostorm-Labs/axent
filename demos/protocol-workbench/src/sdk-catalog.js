import {escape} from './html.js';
import {byteLength, parseField} from './sdk-input.js';

const families = ['alpha', 'beta'];
const titleCase = name => name.charAt(0).toUpperCase() + name.slice(1);
const hexCode = word => '0x' + word.toString(16).toUpperCase().padStart(4, '0');
const wirePayload = {name:'payloadHex', type:'bytes', kind:'hex', maxBytes:16384};
function fieldMarkup(param, index) {
  const fieldId = 'sdk-arg-' + index;
  const label = '<label for="' + fieldId + '"><code>' + escape(param.name) + '</code>' +
    '<small>' + escape(param.type) + '</small></label>';
  const attrs = 'id="' + fieldId + '" name="' + escape(param.name) + '" data-arg="' + index + '"';
  let control, hint = param.note || '';
  switch (param.kind) {
    case 'length':
      control = '<output id="' + fieldId + '" data-length="' + index + '"></output>';
      hint = [hint, '按 ' + param.derivedFrom + ' 的字节数计算'].filter(Boolean).join(' · ');
      break;
    case 'opaque':
      control = '<span id="' + fieldId + '">SDK 上下文</span>';
      break;
    case 'enum':
      control = '<select ' + attrs + '><option value="">选择枚举值</option>' +
        (param.options || []).map(o => '<option value="' + escape(o.value) + '">' + escape(o.name) +
          ' (' + escape(o.value) + ')</option>').join('') + '</select>';
      break;
    case 'boolean':
      control = '<select ' + attrs + '><option value="">选择布尔值</option><option>true</option><option>false</option></select>';
      break;
    case 'hex':
    case 'text':
      control = '<textarea rows="2" spellcheck="false" ' + attrs + ' placeholder="' +
        (param.kind === 'hex' ? '十六进制字节，例如 00ff' : 'UTF-8 文本') + '"></textarea>';
      if (param.maxBytes != null) hint = [hint, '最多 ' + param.maxBytes + ' 字节'].filter(Boolean).join(' · ');
      break;
    default:
      control = '<input type="text" inputmode="numeric" autocomplete="off" ' + attrs +
        ' placeholder="' + (param.kind === 'decimal' ? 'uint64 十进制字符串' : '整数') + '">';
      if (param.minimum != null && param.maximum != null)
        hint = [hint, param.minimum + ' … ' + param.maximum].filter(Boolean).join(' · ');
  }
  return '<div class="sdk-param">' + label + control + (hint ? '<p>' + escape(hint) + '</p>' : '') + '</div>';
}

export function createSdkCatalog(root, catalog, app) {
  root.insertAdjacentHTML('beforeend', `<dialog id="sdk-dialog" class="dialog sdk-dialog" aria-labelledby="sdk-title">
    <header class="sdk-head"><div><span class="sdk-eyebrow">AXDP SDK</span><h2 id="sdk-title">接口目录</h2></div>
      <button type="button" class="secondary-button" data-sdk-close>关闭</button></header>
    <div class="sdk-body"><aside class="sdk-nav-pane" aria-label="SDK 接口列表">
      <div class="sdk-switch"><button data-sdk-tab="apis">调用接口</button><button data-sdk-tab="commands">命令码</button><button data-sdk-tab="callbacks">回调</button></div>
      <label class="sdk-search"><span class="sr-only">搜索 SDK 接口</span>
        <input id="sdk-search" type="search" autocomplete="off" placeholder="搜索名称、类型或参数…"></label>
      <div class="sdk-list-meta"><span id="sdk-count"></span><select id="sdk-family" aria-label="按设备族筛选">
        <option value="">全部实现</option><option value="alpha">Alpha 可调用</option><option value="beta">Beta 可调用</option>
        <option value="reference">仅供查阅</option></select></div>
      <div id="sdk-entries"></div></aside><section id="sdk-detail" aria-label="SDK 接口详情"></section></div>
    <footer class="sdk-foot"><div><strong id="sdk-target"></strong><p id="sdk-validation" aria-live="polite"></p></div>
      <button type="button" id="sdk-load" class="primary-button">载入请求编辑器</button></footer></dialog>`);
  const dialog = root.querySelector('#sdk-dialog');
  const el = selector => dialog.querySelector(selector);
  let tab = 'apis', shown = [], selected, values = {}, context, targetKey, inspectGeneration = 0;
  const isApi = () => tab === 'apis';
  const isWire = () => tab === 'commands';
  const commonRequests = new Set(catalog.apis.flatMap(api => families.map(f => api.families[f])
    .filter(info => info.callable && info.commandSymbol).map(info => info.commandSymbol)));
  const nameCounts = new Map();
  for (const entry of [...catalog.apis, ...catalog.callbacks]) {
    const key = entry.owner + '.' + entry.name;
    nameCounts.set(key, (nameCounts.get(key) || 0) + 1);
  }
  function list() {
    const needle = el('#sdk-search').value.trim().toLowerCase();
    const filter = isApi() ? el('#sdk-family').value : '';
    const entries = catalog[tab] || [];
    shown = entries.filter(entry => {
      if (isWire()) return [entry.name, entry.family, hexCode(entry.command), entry.command, ...entry.apiIds]
        .join(' ').toLowerCase().includes(needle);
      if (filter === 'reference' && families.some(f => entry.families[f].callable)) return false;
      if (families.includes(filter) && !entry.families[filter].callable) return false;
      return (entry.signature + ' ' + entry.name + ' ' + entry.owner).toLowerCase().includes(needle);
    });
    if (!shown.includes(selected)) {
      selected = shown.find(entry => entry.name === 'getDeviceInfo' && isApi()) || shown[0];
      values = {};
    }
    el('#sdk-count').textContent = shown.length + ' / ' + entries.length;
    el('#sdk-family').hidden = !isApi();
    for (const button of dialog.querySelectorAll('[data-sdk-tab]'))
      button.setAttribute('aria-pressed', String(button.dataset.sdkTab === tab));
    el('#sdk-entries').innerHTML = shown.map((entry,i) => {
      const overloaded = nameCounts.get(entry.owner + '.' + entry.name) > 1;
      const subtitle = isWire() ? titleCase(entry.family) + ' · ' + hexCode(entry.command)
        : overloaded ? entry.signature.slice(entry.signature.indexOf('(')) : entry.owner;
      return '<button type="button" data-sdk-entry="' + i + '" aria-pressed="' + (entry === selected) +
        '"><code>' + escape(entry.name) + '</code><small>' + escape(subtitle) + '</small></button>';
    }).join('') || '<p class="sdk-empty">没有匹配项</p>';
    el('#sdk-entries [aria-pressed=true]')?.scrollIntoView({block:'nearest'});
    detail();
  }
  function detail() {
    const entry = selected;
    let html = '';
    if (entry) {
      const owner = isWire() ? 'UniCmd · ' + titleCase(entry.family) : entry.owner;
      const signature = isWire() ? hexCode(entry.command) + ' · ' + entry.command : entry.signature;
      html = '<header class="sdk-signature"><small>' + escape(owner) + '</small><h3>' + escape(entry.name) +
        '</h3><pre>' + escape(signature) + '</pre></header>';
      if (isApi()) {
        const params = entry.parameters;
        html += '<div class="sdk-families">' + families.map(f => {
          const info = entry.families[f];
          const command = info.command == null ? '' : '<code class="sdk-command">0x' +
            info.command.toString(16).toUpperCase().padStart(4,'0') + ' ' + escape(info.commandSymbol) + '</code>';
          return '<section class="' + (info.callable ? 'sdk-available' : '') + '"><h4>' + titleCase(f) +
            '<small>' + (info.callable ? '可编码' : '仅查阅') + '</small></h4><p>' +
            escape(info.reason || (info.callable ? 'SDK 支持单帧调用' : '需要专用流程')) + '</p>' + command + '</section>';
        }).join('') + '</div>';
        if (entry.note) html += '<p class="sdk-note">' + escape(entry.note) + '</p>';
        html += '<div class="sdk-params-head"><h4 class="sdk-heading">输入参数</h4>' +
          (entry.exampleArgs && params.length ? '<button type="button" class="text-button" data-sdk-example>填入示例</button>' : '') +
          '</div><div class="sdk-fields">' +
          (params.length ? params.map(fieldMarkup).join('') : '<p class="sdk-empty">此接口无需输入参数。</p>') + '</div>';
        html += '<details class="schema-details"><summary>请求预览</summary><pre id="sdk-preview" class="json-output"></pre></details>';
      } else if (isWire()) {
        html += '<h4 class="sdk-heading">关联接口</h4>';
        html += entry.apiIds.length ? entry.apiIds.map(id => '<button class="text-button sdk-api-link" data-sdk-api-id="' +
          escape(id) + '">' + escape(id) + '</button>').join('') : '<p class="sdk-note">SDK 未提供对应的公开输入签名。</p>';
        if (entry.note) html += '<p class="sdk-note">' + escape(entry.note) + '</p>';
        if (entry.family === 'common' && commonRequests.has(entry.name)) {
          html += '<p class="sdk-note">原始交换需要按设备协议填写载荷，返回与本次命令匹配的响应。</p>';
          html += values.raw ? '<div class="sdk-fields">' + fieldMarkup(wirePayload, 0) +
            '</div><details class="schema-details"><summary>请求预览</summary><pre id="sdk-preview"></pre></details>' :
            '<button type="button" class="secondary-button" data-sdk-raw>填写原始载荷</button>';
        }
      } else {
        html += '<p class="sdk-note">SDK 回调由设备或 SDK 触发，不能作为设备命令发送。</p>';
        if (!entry.emitters?.length) html += '<p class="sdk-note">此版本仅查到回调声明。</p>';
      }
      const sources = [entry.declaration, ...(isApi() ? families.map(f=>entry.families[f].source) : entry.emitters || [])];
      html += '<details class="schema-details sdk-sources"><summary>核对源码</summary>' +
        [...new Set(sources.filter(Boolean))].map(s => '<code>' + escape(s) + '</code>').join('') + '</details>';
    } else html = '<p class="sdk-empty">请调整搜索条件。</p>';
    el('#sdk-detail').innerHTML = html;
    for (const control of dialog.querySelectorAll('[data-arg]')) control.value = values[control.name] ?? '';
    validate();
  }
  function validate() {
    const entry = selected, api = isApi() && entry;
    const load = el('#sdk-load');
    load.hidden = !isApi() && !isWire();
    let message = '', params = null;
    if (api) {
      for (const output of dialog.querySelectorAll('[data-length]')) {
        const param = entry.parameters[Number(output.dataset.length)];
        const source = entry.parameters.find(p => p.name === param.derivedFrom);
        const text = values[param.derivedFrom] ?? '';
        const count = source?.kind === 'hex' ? (/^(?:[0-9a-f]{2})*$/i.test(text) ? text.length / 2 : null) : byteLength(text);
        output.textContent = count === null ? '—' : count + ' 字节';
      }
      try {
        const args = {};
        for (const p of entry.parameters) if (p.kind !== 'length') args[p.name] = parseField(p, values[p.name]);
        params = {api:entry.id, args};
      } catch (e) { message = e.message; }
      el('#sdk-preview').textContent = params ? JSON.stringify(params, null, 2) : message;
      if (!families.some(f => entry.families[f].callable)) message = '此接口需要专用 SDK 流程，仅供查阅';
    } else if (isWire() && entry && values.raw) {
      try { params = {command:entry.command, payloadHex:parseField(wirePayload, values.payloadHex)}; }
      catch (e) { message = e.message; }
      el('#sdk-preview').textContent = params ? JSON.stringify(params, null, 2) : message;
    }
    if (params && !message) message = context?.reason || '';
    el('#sdk-validation').textContent = message;
    el('#sdk-target').textContent = tab === 'callbacks' ? 'SDK 回调' : (app.state.target ? '当前目标 · ' + app.state.target : '离线查阅');
    load.disabled = !params || !!message || !context?.descriptor || !!app.state.loading || app.state.pending;
    return load.disabled ? null : params;
  }
  function updateTarget() {
    if (!dialog.open) return;
    const key = JSON.stringify([app.state.connectionId, app.state.target, app.state.deviceKey,
      app.state.devices, app.state.status, Boolean(app.state.loading)]);
    if (targetKey === key) { validate(); return; }
    targetKey = key;
    context = {reason:'正在查询设备的 AXDP 绑定…'};
    const token = ++inspectGeneration;
    validate();
    if (app.state.loading) return;
    app.inspectAxdpExchange().then(current => {
      if (token === inspectGeneration && dialog.open) { context = current; validate(); }
    });
  }
  dialog.addEventListener('input', e => {
    if (e.target.id === 'sdk-search' || e.target.id === 'sdk-family') { list(); return; }
    if (e.target.matches('[data-arg]')) { values[e.target.name] = e.target.value; validate(); }
  });
  dialog.addEventListener('click', event => {
    const button = event.target.closest('button');
    if (!button || button.disabled) return;
    if (button.hasAttribute('data-sdk-close')) { dialog.close(); return; }
    if (button.hasAttribute('data-sdk-raw')) { values = {raw:true}; detail(); el('[data-arg]')?.focus(); return; }
    if (button.hasAttribute('data-sdk-api-id')) {
      tab = 'apis'; selected = catalog.apis.find(api => api.id === button.dataset.sdkApiId); values = {};
      el('#sdk-search').value = selected?.name || ''; el('#sdk-family').value = ''; list(); return;
    }
    if (button.hasAttribute('data-sdk-example')) {
      values = Object.fromEntries(Object.entries(selected.exampleArgs).map(([key, value]) => [key, String(value)]));
      detail();
      return;
    }
    if (button.dataset.sdkTab) {
      tab = button.dataset.sdkTab;
      el('#sdk-search').value = '';
      selected = null; list();
    } else if (button.hasAttribute('data-sdk-entry')) {
      const entry = shown[Number(button.dataset.sdkEntry)];
      if (entry !== selected) {
        selected = entry; values = {};
        for (const b of dialog.querySelectorAll('[data-sdk-entry]'))
          b.setAttribute('aria-pressed', String(b === button));
        detail();
        el('#sdk-detail').scrollTop = 0;
      }
    } else if (button.id === 'sdk-load') {
      const params = validate();
      if (params && app.stageAxdpExchange(context, params)) dialog.close();
      else el('#sdk-validation').textContent = '设备或方法契约已更改，请核对连接与参数';
    }
  });
  return {updateTarget, open() {
    if (!dialog.open) dialog.showModal();
    targetKey = null; list(); updateTarget();
    el('#sdk-search').focus();
  }};
}
