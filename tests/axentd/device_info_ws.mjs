// Exercise the daemon with an independent AXTP WebSocket peer (Node 22+).
import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import { once } from 'node:events';
import { createInterface } from 'node:readline';
import { setTimeout as delay } from 'node:timers/promises';

const daemon = process.argv[2];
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
