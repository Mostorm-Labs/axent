// Exercise the daemon with an independent AXTP WebSocket peer (Node 22+).
import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import { once } from 'node:events';
import http from 'node:http';
import {randomBytes} from 'node:crypto';
import { createInterface } from 'node:readline';
import { setTimeout as delay } from 'node:timers/promises';

async function rejectOrigin(port, origin) {
    const upgrade = http.request({host:'127.0.0.1', port, headers:{
        'Upgrade':'websocket', 'Connection':'Upgrade', 'Sec-WebSocket-Version':'13',
        'Sec-WebSocket-Key':randomBytes(16).toString('base64'), 'Origin':origin
    }});
    const accepted = once(upgrade, 'upgrade', {signal: AbortSignal.timeout(2000)});
    upgrade.end();
    const [, peer, head] = await accepted;
    try {
        let frame = head;
        while (frame.length < 4) frame = Buffer.concat([frame, (await once(peer, 'data', {signal: AbortSignal.timeout(2000)}))[0]]);
        assert.equal(frame[0] & 15, 8, 'Origin peer must not receive an AXTP Hello');
        assert.equal(frame.readUInt16BE(2), 1008);
    } finally {
        peer.destroy();
    }
}

const daemon = process.argv[2];
for (const args of [
    ['--on-demand'], ['--system-service'], ['--allow-device-writes'],
    ['--control', 'axtp-ws', '--on-demand', '--system-service'],
    ['--control', 'axtp-ws', '--system-service', '--foreground'],
    ['--control', 'axtp-ws', '--idle-timeout-ms', '-1'],
    ['--control', 'axtp-ws', '--session-idle-ms', '500abc'],
]) {
    assert.equal(spawnSync(daemon, args, {timeout: 1500}).status, 1, args.join(' '));
}
const common = ['--control', 'axtp-ws', '--port', '0', '--idle-timeout-ms', '80',
                '--session-idle-ms', '30'];
assert.equal(spawnSync(daemon, [...common, '--on-demand'], {timeout: 4000}).status,
             0, 'on-demand daemon should exit after continuous idle grace');
for (const mode of ['--system-service', '--foreground']) {
    const explicit = spawn(daemon, [...common, mode]);
    const ended = once(explicit, 'exit');
    const watchdog = setTimeout(() => explicit.kill('SIGKILL'), 5000);
    try {
        let listening = false;
        for await (const line of createInterface({input: explicit.stdout})) {
            if (line.includes('axentd listening on')) {
                listening = true;
                break;
            }
        }
        assert.ok(listening, mode + ' should start');
        await delay(250);
        assert.equal(explicit.exitCode, null, mode + ' should remain alive beyond idle grace');
    } finally {
        explicit.kill();
        await ended;
        clearTimeout(watchdog);
    }
}
const child = spawn(daemon, ['--foreground', '--control', 'axtp-ws', '--port', '0']);
const closed = once(child, 'close');
const stderr = [];
child.stderr.on('data', chunk => stderr.push(chunk));
let socket;
const timeout = setTimeout(() => child.kill('SIGKILL'), 12000);
try {
    let address;
    for await (const line of createInterface({ input: child.stdout })) {
        const match = line.match(/axentd listening on (127\.0\.0\.1:\d+)$/);
        if (match) {
            address = match[1];
            break;
        }
    }
    assert.ok(address, 'missing loopback AXTP listener: ' + stderr.join(''));
    const port = Number(address.split(':')[1]);
    await rejectOrigin(port, 'http://' + address);
    await rejectOrigin(port, 'null');
    await rejectOrigin(port, 'ws://not-local.invalid:' + port);
    socket = new WebSocket('ws://' + address);
    const received = [];
    socket.addEventListener('message', event => received.push(JSON.parse(event.data)));
    async function next() {
        const deadline = Date.now() + 3000;
        while (!received.length) {
            assert.ok(Date.now() < deadline, 'AXTP response timed out');
            await delay(5);
        }
        return received.shift();
    }

    const hello = await next();
    assert.equal(hello.op, 0);
    socket.send(JSON.stringify({ sid: '', op: 2, d: { randomSeed: 31 } }));
    const identified = await next();
    assert.equal(identified.op, 3);
    assert.ok(identified.sid);
    const duplicate = spawnSync(daemon, ['--control', 'axtp-ws', '--on-demand', '--port',
        address.split(':')[1], '--idle-timeout-ms', '80'], {timeout: 3000});
    assert.equal(duplicate.status, 2, 'a second daemon must not acquire the live endpoint');
    const route = { src: 'endpoint/test-client', dst: 'endpoint/mock-primary' };
    async function call(id, method, params, m) {
        socket.send(JSON.stringify({ sid: identified.sid, op: 7, m, d: { id, method, params } }));
        const response = await next();
        assert.equal(response.op, 8);
        assert.equal(response.sid, identified.sid);
        assert.equal(response.d.id, id);
        if (m) assert.deepEqual(response.m, { src: m.dst, dst: m.src });
        return response.d;
    }

    const info = await call(1, 'device.getInfo', {}, route);
    assert.deepEqual(info.status, { ok: true, code: 0 });
    assert.equal(info.result.product.model, 'MockCam');
    assert.ok(info.result.identity.deviceId);
    const invalid = await call(2, 'device.getInfo', {includeCapabilitySummary: 'no'}, route);
    assert.equal(invalid.status.code, 0x000a);
    const missing = await call(3, 'device.getInfo', {}, {...route, dst: 'absent'});
    assert.equal(missing.status.code, 0x000c);
    const unrouted = await call(4, 'device.getInfo', {});
    assert.equal(unrouted.status.code, 0x000a);
    const unregistered = await call(5, 'device.info', {}, route);
    assert.equal(unregistered.status.code, 0x0036);
    const conflicting = await call(6, 'device.getInfo', {deviceId: 'other-device'}, route);
    assert.equal(conflicting.status.code, 0x000a);
    const host = await call(7, 'axent.getHostInfo', {});
    assert.equal(host.status.code, 0, 'local discovery must identify the daemon before accessing a device');
    assert.equal(host.result.service, 'axentd');
    assert.equal(host.result.apiVersion, 1);
    assert.equal(host.result.deviceRoutingVersion, 1);
    assert.equal(host.result.mode, 'foreground');
    assert.equal(typeof host.result.instanceId, 'string');
    assert.ok(host.result.instanceId.length);
    assert.deepEqual((await call(8, 'axent.getHostInfo', {})).result, host.result);
    assert.equal((await call(9, 'axent.getHostInfo', {x: 1})).status.code, 0x000a);
    const listed = await call(10, 'axent.listDevices', {});
    assert.equal(listed.status.code, 0, 'device inventory method must be registered');
    const device = listed.result.devices.find(item => item.endpointId === route.dst);
    assert.equal(device.adapter, 'mock');
    assert.equal(device.online, true);
    assert.equal(device.bindingSource, 'mock_fixture');
    const methods = await call(11, 'axent.listMethods', {target: route.dst});
    const detail = methods.result.methods.find(item => item.name === 'device.getInfo');
    assert.equal(detail.callable, true);
    assert.equal(detail.protocolId, 0x0101);
    const described = await call(12, 'axent.describeMethod', {method: 'device.getInfo', target: route.dst});
    assert.equal(described.result.name, detail.name);
    assert.equal(described.result.requestSchemaName, detail.requestSchemaName);
    assert.equal(described.result.requestSchema.name, detail.requestSchemaName);
    const wrapper = {method:'device.getInfo', params:{}, timeoutMs:1000};
    const routed = await call(13, 'axent.call', wrapper, route);
    assert.equal(routed.result.ok, true);
    assert.deepEqual(routed.result.result, info.result);
    const bad = await call(14, 'axent.call', {...wrapper, params:{includeCapabilitySummary:'invalid'}}, route);
    assert.equal(bad.result.error.code, 'invalid_argument');
    assert.equal(bad.result.error.delivery, 'not_sent');
    const unsupported = await call(15, 'axent.call', {...wrapper, method:'not.registered'}, route);
    assert.equal(unsupported.result.error.code, 'not_supported');
    const restricted = await call(16, 'axent.call', {...wrapper, method:'firmware.update'}, route);
    assert.equal(restricted.result.error.code, 'forbidden');
    assert.equal(restricted.result.error.delivery, 'not_sent');
    const malformed = await call(17, 'axent.call', {...wrapper, timeoutMs:0}, route);
    assert.equal(malformed.status.code, 0x000a);
    assert.equal((await call(170, 'axent.call', {...wrapper, timeoutMs:60001}, route)).status.code, 0x000a);
    assert.equal((await call(171, 'axent.call', {...wrapper, timeoutMs:60000}, route)).result.ok, true);
    assert.equal((await call(18, 'axent.listDevices', {}, route)).status.code, 0x000a);
    assert.equal((await call(19, 'axent.describeMethod', {method:'missing'})).status.code, 0x0003);
    await delay(100);
    assert.deepEqual(received, [], 'duplicate response');

    const external = spawnSync(daemon, ['--control', 'axtp-ws', '--bind', '0.0.0.0', '--port', '0'], {timeout: 1000});
    assert.equal(external.status, 1, 'non-loopback binding must be rejected before startup');
} finally {
    socket?.close();
    child.kill();
    await closed;
    clearTimeout(timeout);
}

// Browsers identify their Origin in the WS upgrade. A write-enabled endpoint
// closes such peers before Hello while still accepting native clients.
const writer = spawn(daemon, ['--control', 'axtp-ws', '--allow-device-writes', '--port', '0']);
const writerClosed = once(writer, 'close');
const writerWatchdog = setTimeout(() => writer.kill('SIGKILL'), 5000);
try {
    let port;
    for await (const line of createInterface({input: writer.stdout})) {
        const match = line.match(/listening on 127\.0\.0\.1:(\d+)$/);
        if (match) { port = Number(match[1]); break; }
    }
    assert.ok(port);
    await rejectOrigin(port, 'https://untrusted.invalid');
    const native = new WebSocket('ws://127.0.0.1:' + port);
    assert.equal(JSON.parse((await once(native, 'message'))[0].data).op, 0);
    native.close();
} finally {
    writer.kill();
    await writerClosed;
    clearTimeout(writerWatchdog);
}
