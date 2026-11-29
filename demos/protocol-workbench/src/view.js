import { createElement, Activity, Braces, Cable, Check, ChevronDown, ChevronRight, CircleAlert,
  CircleCheck, Clock3, Copy, Cpu, FileCode2, History, Layers3, ListFilter, Monitor, Play,
  Plug, Radio, RefreshCw, Search, SlidersHorizontal, SquareTerminal, X } from 'lucide';
import { bindings, deviceKey, deviceName, requestFields, validateDraft } from './model.js';

import {escape} from './html.js';
import {createSdkCatalog} from './sdk-catalog.js';

const icons = { Activity, Braces, Cable, Check, ChevronDown, ChevronRight, CircleAlert,
  CircleCheck, Clock3, Copy, Cpu, FileCode2, History, Layers3, ListFilter, Monitor, Play,
  Plug, Radio, RefreshCw, Search, SlidersHorizontal, SquareTerminal, X };
const icon = name => `<i data-icon="${name}" aria-hidden="true"></i>`;
const pretty = value => JSON.stringify(value, null, 2);
const effects = {read:'只读', write:'写入', maintenance:'维护', unspecified:'未声明'};
const effect = value => effects[value] ?? '未声明';
const tag = value => `<span class="effect-tag effect-${escape(value)}">${escape(effect(value))}</span>`;
const button = (action, label, glyph, disabled = false) =>
  `<button type="button" class="icon-button" data-action="${action}" aria-label="${label}" title="${label}" ${disabled ? 'disabled' : ''}>${icon(glyph)}</button>`;
function mountIcons(root) {
  for (const placeholder of root.querySelectorAll('[data-icon]')) {
    const name = placeholder.dataset.icon;
    placeholder.replaceWith(createElement(icons[name], {width:16,height:16,'stroke-width':1.7,
      'aria-hidden':true,focusable:false,class:'icon icon-' + name}));
  }
}
function jsonCode(text) {
  return text.split(/("(?:\\.|[^"\\])*"\s*:|"(?:\\.|[^"\\])*"|\b(?:true|false|null)\b|-?\b\d+(?:\.\d+)?(?:[eE][-+]?\d+)?\b)/g)
    .map((part, index) => {
      if (!(index % 2)) return escape(part);
      const type = part.endsWith(':') ? 'key' : part.startsWith('"') ? 'string' :
                   /^-?\d/.test(part) ? 'number' : 'literal';
      return `<span class="json-${type}">${escape(part)}</span>`;
    }).join('');
}
const enable = value => value ? '' : 'disabled';
const statusText = {connecting:'连接中', connected:'已连接', error:'连接失败', disconnected:'未连接'};
const deliveryText = {unknown:'结果未知', not_sent:'未下发', completed:'已完成'};
const localDescription = new Map([
  ['Read the simulated device health.', '读取模拟设备的健康状态。'],
  ['Read the simulated device serial number and model.', '读取模拟设备的序列号与型号。'],
  ['Read the simulated stream\'s pause state and dropped-frame count.', '读取模拟数据流的暂停状态和丢帧数。'],
  ['Return the current endpoint main device identity, product, hardware, OS, software, AXTP runtime, and optional capability summary.',
   '读取目标设备的身份、产品与运行时信息，可附带能力摘要。'],
]);
function emptyState(title, details = '', glyph = 'SquareTerminal') {
  return `<div class="empty-state">${icon(glyph)}<strong>${escape(title)}</strong>${details ? '<p>' + escape(details) + '</p>' : ''}</div>`;
}
function problem(error) {
  return `<div class="error-banner" role="alert">${icon('CircleAlert')}<div><strong>${escape(error.code)}</strong>
    <span>${escape(error.message)}</span></div></div>`;
}

export function createView(root, app, catalog = {apis:[],callbacks:[]}) {
  const state = app.state;
  let query = '', editorTab = 'params', outputTab = 'result', inspected = null, confirmation = null;
  let selectionKey = '', lastCallId = 0, lastCopied = 0;
  root.innerHTML = `<div class="app-shell">
    <header class="topbar"><div class="brand"><img class="brand-mark" src="/axent-mark.png" alt=""><span class="brand-name">Axent</span></div>
      <span class="brand-divider" aria-hidden="true"></span><div class="top-nav">${icon('SquareTerminal')}<span>协议工作台</span></div>
      <button class="sdk-nav" data-action="open-sdk" aria-haspopup="dialog">${icon('FileCode2')} AXDP 接口目录</button>
      <div class="connection-actions"></div></header>
    <div class="app-body"><aside class="device-sidebar" aria-label="设备浏览器"></aside>
      <main class="workspace"><header class="workspace-header"></header>
        <div class="workspace-notice"></div><div class="request-grid">
          <section class="panel method-panel" aria-label="方法目录"></section>
          <section class="panel editor-panel" aria-label="请求编辑器"></section>
        </div><section class="panel output-panel" aria-label="调用结果与记录"></section>
      </main></div></div>
    <dialog class="dialog connection-dialog" id="connection-dialog" aria-labelledby="connection-title">
      <form id="connection-form"><div class="dialog-header"><h2 id="connection-title">连接主机</h2>
        ${button('close-connect','关闭连接设置','X')}</div>
        <fieldset class="connection-mode"><legend>连接方式</legend>
          <label><input type="radio" name="mode" value="local" checked>本地主机</label>
          <label><input type="radio" name="mode" value="remote">指定地址</label></fieldset>
        <div class="local-address">${icon('Monitor')}<div>本机 axentd<small>使用本地客户端配置</small></div></div>
        <label class="url-field" hidden>WebSocket 地址<input id="host-url" type="url" name="url" placeholder="ws://127.0.0.1:6061" pattern="ws://.+" autocomplete="off"></label>
        <div class="dialog-footer"><button type="button" class="secondary-button disconnect-button" data-action="disconnect">断开连接</button>
          <button type="submit" class="primary-button">${icon('Plug')}连接</button></div></form></dialog>
    <dialog class="dialog confirm-dialog" id="confirm-dialog" aria-labelledby="confirm-title">
      <form method="dialog"><div class="dialog-header"><h2 id="confirm-title">确认设备操作</h2>
        ${button('cancel-write','取消','X')}</div><div class="confirm-content"></div>
        <div class="dialog-footer"><button type="button" class="secondary-button" data-action="cancel-write" autofocus>取消</button>
        <button type="button" class="primary-button" data-action="confirm-write">确认发送</button></div></form></dialog>
    <div class="sr-only" id="announcement" role="status" aria-live="polite"></div>`;
  const el = selector => root.querySelector(selector);
  const sdkCatalog = createSdkCatalog(root, catalog, app);
  const device = () => state.devices.find(row => deviceKey(row) === state.deviceKey);
  function updateTop() {
    const label = statusText[state.status];
    el('.connection-actions').innerHTML = `<span class="connection-status status-${state.status}"
      title="${escape(state.url || '本机 axentd')}"><i class="status-dot"></i>${label}</span>
      <button class="connect-button" data-action="open-connect">${icon('Plug')}<span>连接设置</span></button>`;
  }
  function updateSidebar() {
    const selected = device();
    const list = state.devices.map(row => {
      const active = deviceKey(row) === state.deviceKey;
      return `<button type="button" class="device-card ${active ? 'is-active' : ''}" data-device="${escape(deviceKey(row))}"
        aria-pressed="${active}"><span class="device-icon">${icon('Cpu')}</span><span class="device-card-text">
        <strong>${escape(deviceName(row))}</strong><code>${escape(row.deviceId || row.endpointId || '未分配 Endpoint')}</code></span>
        <i class="status-dot ${row.online ? 'online' : 'offline'}" title="${row.online ? '在线' : '离线'}"></i></button>`;
    }).join('');
    const links = bindings(selected).map(binding => `<li class="binding-item"><span class="binding-icon">${icon('Cable')}</span>
      <div class="binding-info"><strong>${escape(binding.adapter)}</strong><small>${escape(binding.transport || binding.deviceId)}</small></div>
      <span class="binding-state ${binding.online ? 'online' : 'offline'}"><i class="status-dot"></i>${binding.online ? '在线' : '离线'}</span></li>`).join('');
    const mode = {on_demand:'按需进程', foreground:'前台进程', service:'系统服务'}[state.hostInfo?.mode];
    const connected = state.status === 'connected';
    el('.device-sidebar').innerHTML = `<div class="section-heading sidebar-heading"><h2>设备列表</h2>
      <span class="count-badge">${state.devices.length}</span>${button('refresh','刷新设备','RefreshCw',!state.connectionId || state.loading === 'devices')}</div>
      <div class="device-list">${list || '<p class="sidebar-empty">' + (state.loading === 'devices' ? '正在读取设备…' :
        !state.connectionId ? '连接主机后显示设备' : '当前没有设备') + '</p>'}</div>
      ${selected ? `<section class="bindings-section"><div class="section-heading"><h3>协议绑定</h3>
        <span class="count-badge">${bindings(selected).length}</span></div><ul class="binding-list">${links}</ul></section>` : ''}
      <div class="host-summary"><span class="host-icon">${icon('Monitor')}</span><div>
        <strong>${escape(connected ? state.url || '本机 axentd' : statusText[state.status])}</strong>
        <small>${escape(connected ? mode || 'AXTP over WebSocket' : state.url || '本机 axentd')}</small></div></div>`;
  }
  function updateHeading() {
    const row = device();
    const names = [...new Set(bindings(row).filter(b => b.online).map(b => b.adapter))];
    el('.workspace-header').innerHTML = `<div class="workspace-heading"><div class="workspace-eyebrow">当前目标</div>
      <h1 class="workspace-title">${escape(row ? deviceName(row) : state.status === 'connecting' ? '正在连接主机' : '设备工作台')}</h1>
      <div class="endpoint-label">${icon('Radio')}<code>${escape(row ? row.endpointId || '尚无可寻址的 Endpoint' : state.url || '本机 axentd')}</code>
      ${row?.scanStale ? '<span class="stale-tag">目录待更新</span>' : ''}</div></div>
      <label class="adapter-control"><span>适配器</span><span class="select-wrap">${icon('Layers3')}
      <select id="adapter-select" aria-label="选择适配器" ${enable(names.length)}><option value="">自动选择</option>
      ${names.map(n => `<option value="${escape(n)}" ${n === state.adapter ? 'selected' : ''}>${escape(n)}</option>`).join('')}</select>${icon('ChevronDown')}</span></label>`;
    el('.workspace-notice').innerHTML = state.error ? problem(state.error) +
      (!state.connectionId ? '<button class="secondary-button" data-action="reconnect">重新连接</button>' : '') : '';
  }
  function updateMethodList() {
    const list = el('.method-list');
    const needle = query.toLowerCase().trim();
    const methods = state.methods.filter(m => m.name.toLowerCase().includes(needle));
    list.innerHTML = methods.map(m => `<button type="button" data-method="${escape(m.name)}"
      class="method-row ${m.name === state.method ? 'is-active' : ''}" aria-pressed="${m.name === state.method}">
      <span class="method-icon">${icon(m.sideEffect === 'read' ? 'Braces' : 'SlidersHorizontal')}</span>
      <span class="method-row-text"><code>${escape(m.name)}</code><span class="method-row-meta">${escape(m.adapter || '—')}<i>·</i>${effect(m.sideEffect)}</span></span>
      ${m.name === state.method ? icon('ChevronRight') : ''}</button>`).join('') ||
      emptyState(needle ? '无匹配方法' : state.loading === 'methods' ? '正在加载方法…' : '暂无方法',
                 needle ? '试试其他方法名' : '', 'ListFilter');
    mountIcons(list);
  }
  function updateMethods() {
    el('.method-panel').innerHTML = `<div class="panel-header"><h2 class="panel-title">${icon('ListFilter')}方法目录</h2>
      <span class="count-badge">${state.methods.length}</span></div><label class="method-search">${icon('Search')}
      <input id="method-search" type="search" aria-label="搜索方法" placeholder="搜索方法…" value="${escape(query)}"></label>
      <div class="method-list"></div>`;
    updateMethodList();
  }
  function contractMarkup(desc) {
    if (!desc) return '';
    const fields = requestFields(desc);
    return `<div class="contract-content"><dl class="contract-meta">
      <div><dt>适配器</dt><dd>${escape(desc.adapter || state.adapter || '自动选择')}</dd></div>
      <div><dt>权限</dt><dd>${escape(desc.permission || '未声明')}</dd></div>
      <div><dt>幂等</dt><dd>${desc.idempotent == null ? '未声明' : desc.idempotent ? '是' : '否'}</dd></div></dl>
      ${fields.length ? `<ul class="contract-fields">${fields.map(f => `<li><code>${escape(f.name)}</code>
        <small>${escape(f.type)} · ${f.required ? '必填' : '可选'}</small></li>`).join('')}</ul>` : ''}
      ${[['请求 Schema', desc.requestSchema], ['返回 Schema', desc.responseSchema]].filter(([,s]) => s).map(([title,s]) =>
          `<details class="schema-details"><summary>${title}</summary><pre class="json-output">${jsonCode(pretty(s))}</pre></details>`).join('')}</div>`;
  }
  function updateEditor() {
    const desc = state.descriptor;
    const selected = state.methods.find(m => m.name === state.method);
    const description = desc?.description || '';
    const chosen = desc?.adapter || state.adapter || (selected?.selected ? selected.adapter : '');
    let content;
    if (!state.method || !desc) {
      content = emptyState(state.loading ? '正在读取方法…' : '请选择方法', '', 'FileCode2');
    } else if (desc.ambiguous) {
      content = `<div class="ambiguous-state">${icon('Layers3')}<p>此方法有多个可用绑定，请选择适配器。</p>
        ${(desc.candidates || []).map(a => `<button class="secondary-button" data-adapter="${escape(a)}">${escape(a)}</button>`).join('')}</div>`;
    } else if (editorTab === 'schema') {
      content = contractMarkup(desc);
    } else {
      content = `<div class="params-area"><div class="code-toolbar"><label for="params">JSON 参数</label>
        <button type="button" class="text-button" data-action="format">${icon('Braces')}格式化</button></div>
        <div class="code-editor"><div class="editor-gutter" aria-hidden="true"></div><div class="editor-source">
          <pre class="editor-highlight" aria-hidden="true"></pre>
          <textarea class="json-editor" id="params" spellcheck="false" autocomplete="off" autocapitalize="off"
            aria-describedby="validation">${escape(state.draft)}</textarea></div></div></div>`;
    }
    el('.editor-panel').innerHTML = `<div class="panel-header"><h2 class="panel-title">${icon('SquareTerminal')}请求编辑器</h2>
      ${chosen ? `<span class="adapter-tag">${icon('Layers3')}${escape(chosen)}</span>` : ''}</div>
      ${state.method ? `<div class="method-heading"><div class="method-name"><code>${escape(state.method)}</code>${tag((desc || selected)?.sideEffect)}</div>
      ${description ? '<p class="method-description">' + escape(localDescription.get(description) || description) + '</p>' : ''}</div>
      <div class="editor-tabs" aria-label="请求视图"><button data-editor="params" aria-pressed="${editorTab === 'params'}" class="${editorTab === 'params' ? 'is-active' : ''}">
      ${icon('Braces')}请求参数</button><button data-editor="schema" aria-pressed="${editorTab === 'schema'}" class="${editorTab === 'schema' ? 'is-active' : ''}">
      ${icon('FileCode2')}方法契约</button></div>` : ''}
      ${content}<div class="editor-footer"><span class="validation" id="validation"></span>
      <label class="timeout-field">${icon('Clock3')}<span>超时</span><input id="request-timeout" type="number" min="1" max="60000" step="1"
      value="${escape(state.timeout)}" aria-label="请求超时（毫秒）"><span>ms</span></label>
      <button type="button" data-action="send" class="send-button"></button></div>`;
    updateInputs();
  }
  function updateInputs() {
    const field = el('#params');
    if (field) {
      el('.editor-gutter').textContent = state.draft.split('\n').map((_, i) => i + 1).join('\n');
      el('.editor-highlight').innerHTML = jsonCode(state.draft) + '\n';
    }
    const validation = app.validateCurrentDraft();
    const message = el('#validation'), ready = Boolean(state.descriptor);
    if (message) {
      const denied = ready && !state.descriptor.callable;
      message.className = 'validation ' + (!ready ? 'muted' : !validation.ok || denied ? 'invalid' : 'valid');
      message.innerHTML = !ready ? '' : icon(validation.ok && !denied ? 'CircleCheck' : 'CircleAlert') +
        `<span>${escape(denied ? '当前不可调用' : validation.ok ? '参数校验通过' : validation.message)}</span>`;
      mountIcons(message);
    }
    const send = el('.send-button');
    if (send) {
      send.disabled = !app.prepareCall(validation);
      send.innerHTML = icon('Play') + (state.pending ? '请求中…' : '发送请求');
      mountIcons(send);
    }
  }
  function currentRecord() { return inspected ? state.history.find(r => r.id === inspected) : state.result; }
  function updateOutput() {
    const record = currentRecord();
    let meta = '', content;
    if (outputTab === 'history') {
      content = state.history.length ? `<div class="history-list">${state.history.map(r => `<button data-record="${r.id}" class="history-row">
        <time>${new Date(r.time).toLocaleTimeString('zh-CN', {hour12:false})}</time><code>${escape(r.request.method === 'axdp.exchange' && r.request.params?.api || r.request.method)}</code>
        <span>${escape(r.request.target)}</span><span class="result-status status-${r.status}">${r.status === 'pending' ? '进行中' : r.status === 'success' ? '成功' : '失败'}</span>
        <small>${r.elapsed == null ? '…' : r.elapsed + ' ms'}</small>${icon('ChevronRight')}</button>`).join('')}</div>` :
        emptyState('暂无调用记录', '发送请求后可在这里回看。', 'History');
    } else if (!record) {
      content = emptyState('等待请求', '发送请求后，设备响应将在这里显示。', 'SquareTerminal');
    } else {
      meta = `<div class="output-meta"><span class="result-status status-${record.status}"><i class="status-dot"></i>
        ${record.status === 'success' ? '成功' : record.status === 'pending' ? '进行中' : '失败'}</span>
        ${record.elapsed == null ? '' : `<span class="response-time">${icon('Clock3')}${record.elapsed} ms</span>`}
        ${record.status !== 'pending' ? button('copy','复制响应','Copy') : ''}</div>`;
      content = record.status === 'pending' ? emptyState('等待设备响应…', '', 'Activity') :
        `<div class="response-body">${inspected || record.request.target !== state.target ? `<div class="history-context"><code>${escape(record.request.method)}</code>
        <span>${escape(record.request.target)} · ${escape(record.request.adapter || '自动选择')}</span></div>` : ''}
        ${record.error ? `<div class="error-detail"><strong>${escape(record.error.code)}</strong>
        <span>${escape(deliveryText[record.error.delivery] || record.error.delivery)}</span>
        ${record.error.delivery === 'unknown' ? '<span>请读取设备状态确认结果</span>' : ''}
        ${record.request.target === state.target && record.request.method === state.method &&
          Array.isArray(record.error.candidates) ? record.error.candidates.filter(a =>
            bindings(device()).some(b => b.adapter === a && b.online)).map(a =>
            `<button class="secondary-button" data-adapter="${escape(a)}">选择 ${escape(a)}</button>`).join('') : ''}</div>` : ''}
        <pre class="json-output" tabindex="0">${jsonCode(pretty(record.error ? {error:record.error} : record.result))}</pre></div>`;
    }
    el('.output-panel').innerHTML = `<div class="panel-header output-header"><div class="output-tabs">
      <button data-output="result" aria-pressed="${outputTab === 'result'}" class="${outputTab === 'result' ? 'is-active' : ''}">${icon('SquareTerminal')}响应结果</button>
      <button data-output="history" aria-pressed="${outputTab === 'history'}" class="${outputTab === 'history' ? 'is-active' : ''}">${icon('History')}调用记录
      <span class="count-badge">${state.history.length}</span></button></div>${meta}</div>${content}`;
    mountIcons(el('.output-panel'));
  }
  function render(part = 'all') {
    sdkCatalog.updateTarget();
    const key = [state.connectionId,state.deviceKey,state.adapter,state.method].join('\u0000');
    if (part === 'input') return updateInputs();
    if (state.result?.id && state.result.id !== lastCallId) {
      lastCallId = state.result.id; inspected = null; outputTab = 'result';
    }
    if (part === 'call') { updateInputs(); updateOutput(); return; }
    if (key !== selectionKey) { selectionKey = key; inspected = null; editorTab = 'params'; }
    updateTop(); updateSidebar(); updateHeading(); updateMethods(); updateEditor(); updateOutput(); mountIcons(root);
  }
  function connectDialog() {
    const form = el('#connection-form');
    form.elements.mode.value = state.url ? 'remote' : 'local';
    form.elements.url.value = state.url || '';
    el('.disconnect-button').disabled = !state.connectionId && state.status !== 'connecting';
    toggleMode(); el('#connection-dialog').showModal();
  }
  function toggleMode() {
    const remote = el('#connection-form').elements.mode.value === 'remote';
    el('.local-address').hidden = remote;
    el('.url-field').hidden = !remote;
    el('#host-url').disabled = !remote;
    el('#host-url').required = remote;
  }
  root.addEventListener('input', event => {
    if (event.target.id === 'params') app.setDraft(event.target.value);
    if (event.target.id === 'request-timeout') app.setTimeout(event.target.value);
    if (event.target.id === 'method-search') { query = event.target.value; updateMethodList(); }
  });
  root.addEventListener('scroll', event => {
    if (event.target.id === 'params') {
      el('.editor-gutter').scrollTop = event.target.scrollTop;
      el('.editor-highlight').scrollTop = event.target.scrollTop;
      el('.editor-highlight').scrollLeft = event.target.scrollLeft;
    }
  }, true);
  root.addEventListener('change', event => {
    if (event.target.id === 'adapter-select') { query = ''; app.selectAdapter(event.target.value); }
    if (event.target.name === 'mode') toggleMode();
  });
  el('#connection-form').addEventListener('submit', event => {
    event.preventDefault();
    const form = event.currentTarget;
    const url = form.elements.mode.value === 'remote' ? form.elements.url.value.trim() : null;
    el('#connection-dialog').close();
    app.connect(url);
  });
  el('#confirm-dialog').addEventListener('close', () => { confirmation = null; });
  root.addEventListener('click', event => {
    const b = event.target.closest('button');
    if (!b || b.disabled) return;
    const data = b.dataset;
    if ('device' in data) { query = ''; app.selectDevice(data.device); return; }
    if ('method' in data) { app.selectMethod(data.method); return; }
    if ('adapter' in data) { query = ''; app.selectAdapter(data.adapter); return; }
    if ('editor' in data) { editorTab = data.editor; updateEditor(); mountIcons(el('.editor-panel')); return; }
    if ('output' in data) { outputTab = data.output; inspected = null; updateOutput(); return; }
    if ('record' in data) { inspected = Number(data.record); outputTab = 'result'; updateOutput(); return; }
    switch (data.action) {
      case 'open-sdk': sdkCatalog.open(); break;
      case 'open-connect': connectDialog(); break;
      case 'reconnect': app.connect(state.url); break;
      case 'close-connect': el('#connection-dialog').close(); break;
      case 'disconnect': el('#connection-dialog').close(); app.disconnect(); break;
      case 'refresh': app.refresh(); break;
      case 'format': {
        const parsed = validateDraft(state.draft, '5000', null);
        if (parsed.ok) { app.setDraft(pretty(parsed.params)); el('#params').value = state.draft; }
        else el('#params').focus();
        break;
      }
      case 'send': {
        const ticket = app.prepareCall();
        if (!ticket) return;
        if (!ticket.needsConfirmation) { app.send(ticket); return; }
        confirmation = ticket;
        el('.confirm-content').innerHTML = `<p>此操作可能更改设备状态。</p><dl><dt>目标</dt><dd>${escape(ticket.request.target)}</dd>
          <dt>方法</dt><dd>${escape(ticket.request.method)}</dd><dt>适配器</dt><dd>${escape(ticket.request.adapter || '自动选择')}</dd></dl>
          <pre class="json-output">${jsonCode(pretty(ticket.request.params))}</pre>`;
        el('#confirm-dialog').showModal(); break;
      }
      case 'cancel-write': el('#confirm-dialog').close(); break;
      case 'confirm-write': {
        const ticket = confirmation; confirmation = null;
        el('#confirm-dialog').close(); app.send(ticket, true); break;
      }
      case 'copy': {
        const record = currentRecord();
        if (!record) return;
        const text = pretty(record.error ? {error:record.error} : record.result);
        const copy = async () => {
          if (navigator.clipboard) {
            try { await navigator.clipboard.writeText(text); return; } catch { /* Use the selected code below. */ }
          }
          const code = el('.response-body .json-output'), range = document.createRange();
          range.selectNodeContents(code);
          const selection = window.getSelection();
          selection.removeAllRanges();
          selection.addRange(range);
          if (!document.execCommand('copy')) throw Error('clipboard unavailable');
        };
        copy().then(() => {
          el('#announcement').textContent = '响应已复制';
          b.title = '响应已复制'; b.innerHTML = icon('Check'); mountIcons(b);
          const id = ++lastCopied;
          setTimeout(() => { if (id === lastCopied && b.isConnected) updateOutput(); }, 1200);
        }).catch(() => { el('#announcement').textContent = '复制失败，请选中响应文本复制'; });
        break;
      }
    }
  });
  render();
  return {render};
}
