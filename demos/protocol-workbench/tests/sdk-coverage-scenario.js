// Visit each declaration, including overloads and family-specific restrictions.
import {createWorkbench} from '/src/model.js';
import {createView} from '/src/view.js';
import catalog from '../../../adapters/axdp/api_catalog.json';
import callbacks from '/src/axdp-callbacks.json';

const root = document.querySelector('#app');
const get = selector => root.querySelector(selector);
const check = (ok, name) => { if (!ok) throw Error(name); };
try {
  const app = createWorkbench(() => { throw Error('Offline inspection invoked the host'); });
  const {apis, commands} = catalog;
  createView(root, app, {apis, commands, callbacks});
  get('[data-action=open-sdk]').click();
  check(get('#sdk-detail').textContent.includes('getDeviceInfo'), 'first API is a device lookup');
  for (const [tab, entries] of Object.entries({apis,callbacks})) {
    get('[data-sdk-tab="' + tab + '"]').click();
    const buttons = [...root.querySelectorAll('[data-sdk-entry]')];
    check(buttons.length === entries.length, 'missing entries: ' + tab);
    for (const [i,entry] of entries.entries()) {
      if (!entries.some((other,j)=>i !== j && other.owner === entry.owner && other.name === entry.name)) continue;
      check(buttons[i].textContent.includes(entry.signature.slice(entry.signature.indexOf('('))), 'overloads indistinguishable: ' + entry.signature);
    }
    entries.forEach((entry,i) => {
      buttons[i].click();
      const text = get('#sdk-detail').textContent;
      check(text.includes(entry.signature) && text.includes(entry.declaration), 'missing declaration: ' + entry.signature);
      if (tab === 'callbacks') return;
      for (const family of Object.values(entry.families)) {
        check(text.includes(family.reason) && text.includes(family.source), entry.id + ' family');
        if (family.command != null) check(text.includes(family.commandSymbol), entry.id + ' opcode');
      }
      if (entry.exampleArgs) {
        if (entry.parameters.length) get('[data-sdk-example]').click();
        const example = JSON.parse(get('#sdk-preview').textContent);
        check(example.api === entry.id && JSON.stringify(example.args) === JSON.stringify(entry.exampleArgs),
          entry.id + ' example inputs');
      }
      check(get('#sdk-load').disabled, entry.id + ' offline');
    });
  }
  get('[data-sdk-tab="commands"]').click();
  const wireButtons = [...root.querySelectorAll('[data-sdk-entry]')];
  check(commands.length > 0 && commands.length === wireButtons.length, 'wire command coverage');
  for (const [i,entry] of commands.entries()) {
    wireButtons[i].click();
    const text = get('#sdk-detail').textContent;
    check(text.includes(entry.name) && text.includes(entry.declaration), entry.name + ' declaration missing');
    check(entry.apiIds.every(id => text.includes(id)), entry.name + ' parameter signatures');
    check(!get('#sdk-preview') && get('#sdk-load').disabled, entry.name + ' no implied empty payload');
  }
  const i = commands.findIndex(row => row.name === 'CommonGetPromptToneVolume');
  wireButtons[commands.findIndex(row => row.name === 'CommonAudioRecordData')].click();
  check(!get('[data-sdk-raw]'), 'an unsolicited stream has no send template');
  wireButtons[i].click();
  get('[data-sdk-raw]').click();
  const preview = JSON.parse(get('#sdk-preview').textContent);
  check(preview.command === 0x217 && preview.payloadHex === '', 'raw opcode after explicit choice');
  get('[data-sdk-api-id]').click();
  check(get('#sdk-detail').textContent.includes('getPromptToneVolume()'), 'navigate to SDK signature');
  document.documentElement.dataset.testResult = 'passed';
} catch (error) {
  document.documentElement.dataset.testResult = 'failed';
  document.body.textContent = error.stack || String(error);
}
