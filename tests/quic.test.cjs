const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');

function createHarness() {
  const posted = [];
  const listeners = {};
  let time = 0;
  let seq = 0;
  const timers = new Map();
  function schedule(fn, delay) {
    const id = ++seq;
    timers.set(id, { at: time + delay, fn });
    return id;
  }
  function advance(ms) {
    const end = time + ms;
    while (true) {
      let next;
      for (const [id, t] of timers) {
        if (t.at <= end && (!next || t.at < next[1].at)) next = [id, t];
      }
      if (!next) break;
      time = next[1].at;
      timers.delete(next[0]);
      next[1].fn();
    }
    time = end;
  }
  const fakeHost = {
    id: 'quic-nacl-host',
    children: [],
    addEventListener(type, fn) { (listeners[type] = listeners[type] || []).push(fn); },
    appendChild(child) { child.parentNode = fakeHost; fakeHost.children.push(child); },
    removeChild(child) { fakeHost.children = fakeHost.children.filter(c => c !== child); }
  };
  const context = {
    document: {
      getElementById(id) { return id === 'quic-nacl-host' ? fakeHost : null; },
      createElement(tag) {
        if (tag === 'embed') {
          return {
            postMessage(msg) { posted.push(msg); }
          };
        }
        return fakeHost;
      },
      body: { appendChild() {} }
    },
    XMLHttpRequest: class {
      open(m, url) { this.url = url; }
      send() {
        this.readyState = 4;
        this.status = 200;
        this.responseText = '-----BEGIN CERTIFICATE-----\n' + 'A'.repeat(1200) + '\n-----END CERTIFICATE-----';
        if (this.onreadystatechange) this.onreadystatechange();
      }
    },
    setTimeout: (fn, d) => schedule(fn, d),
    clearTimeout: id => timers.delete(id)
  };
  vm.runInNewContext(fs.readFileSync(path.join(__dirname, '../app/js/quic-engine.js'), 'utf8'), context);
  return { engine: context.NetQuicEngine, posted, listeners, advance };
}

test('parseTarget validates domains, ports, paths, and rejects unsafe inputs', () => {
  const { engine } = createHarness();
  assert.deepEqual({ ...engine.parseTarget('Example.COM') }, {
    host: 'example.com', port: 443, path: '/', sni: 'example.com', display: 'example.com'
  });
  assert.deepEqual({ ...engine.parseTarget('https://quic.example.org:8443/test?a=1#frag') }, {
    host: 'quic.example.org', port: 8443, path: '/test?a=1', sni: 'quic.example.org', display: 'quic.example.org:8443/test?a=1'
  });
  assert.deepEqual({ ...engine.parseTarget('edge.example.com:443/cdn-cgi/trace') }, {
    host: 'edge.example.com', port: 443, path: '/cdn-cgi/trace', sni: 'edge.example.com', display: 'edge.example.com/cdn-cgi/trace'
  });
  for (const bad of ['', '   ', 'http://example.com', 'javascript:alert(1)', 'https://user:pass@example.com', 'bad|pipe.com', 'no_dot', 'a..b.com', 'example.com:99999', 'a b.com']) {
    assert.equal(engine.parseTarget(bad), null, 'Should reject: ' + bad);
  }
});

test('buildCommand formats TEST, SPEED, and TCPTLS commands and strips wire delimiters', () => {
  const { engine } = createHarness();
  assert.equal(
    engine.buildCommand({ kind: 'quic', id: 'q1', host: 'www.google.com', port: 443, path: '/generate_204', verify: 1, sni: 'www.google.com', timeoutMs: 5000 }),
    'TEST:q1|www.google.com||443|/generate_204|1|www.google.com|5000|0'
  );
  assert.equal(
    engine.buildCommand({ kind: 'speed', id: 's1', host: 'speed.edgecompute.app', port: 443, path: '/down?bytes=1048576', verify: 1, numChunks: 6, durationMs: 10000, timeoutMs: 18000 }),
    'SPEED:s1|speed.edgecompute.app||443|/down?bytes=1048576|1|speed.edgecompute.app|6|10000|18000|0'
  );
  assert.equal(
    engine.buildCommand({ kind: 'tcptls', id: 't1', host: 'a|b.com', port: 443, path: '/p\r\nx', verify: 1, chunkBytes: 0, numChunks: 4, timeoutMs: 15000, durationMs: 10000 }),
    'TCPTLS:t1|ab.com||443|/px|1|ab.com|0|4|0|15000|10000'
  );
});

test('NaCl lifecycle loads CA bundle, dispatches progress/results, handles abort and watchdog timeout', () => {
  const h = createHarness();
  const states = [];
  h.engine.subscribe(s => states.push(s.status));
  h.engine.ensureReady();
  assert.equal(h.engine.getState().status, 'loading');
  h.engine._handleMessage('READY');
  assert.ok(h.posted.some(m => m.startsWith('CA:-----BEGIN CERTIFICATE-----')));
  h.engine._handleMessage('CA_LOADED:147:rc=0');
  assert.equal(h.engine.getState().status, 'ready');
  assert.equal(h.engine.getState().caCount, 147);

  const progEvents = [];
  let doneResult = null;
  h.engine.run({ kind: 'speed', id: 'sp', host: 'speed.edgecompute.app', path: '/down?bytes=1048576', numChunks: 4, durationMs: 6000, timeoutMs: 12000 },
    p => progEvents.push(p),
    r => { doneResult = r; });

  const cmd = h.posted[h.posted.length - 1];
  assert.ok(cmd.startsWith('SPEED:sp_1|'));
  h.engine._handleMessage('PROGRESS:{"id":"sp_1","proto":"quic","body_bytes":1048576,"xfer_ms":900,"mbps":9.32,"chunks_done":1,"num_chunks":4}');
  assert.equal(progEvents.length, 1);
  assert.equal(progEvents[0].mbps, 9.32);

  h.engine._handleMessage('RESULT:{"id":"sp_1","ok":true,"http_status":200,"body_bytes":4194304,"hs_ms":140,"rtt_ms":38,"mbps":10.2}');
  assert.equal(doneResult.ok, true);
  assert.equal(doneResult.mbps, 10.2);

  // Watchdog timeout fires if NaCl stops replying
  let timedOut = null;
  h.engine.run({ kind: 'quic', id: 'hang', host: 'example.com', timeoutMs: 3000 }, null, r => { timedOut = r; });
  h.advance(10000);
  assert.equal(timedOut.ok, false);
  assert.equal(timedOut.err, 'test timeout');
  assert.equal(h.posted[h.posted.length - 1], 'ABORT');

  // Explicit cancel sends ABORT and ignores late RESULT
  let cancelledResult = null;
  const ctrl = h.engine.run({ kind: 'quic', id: 'c1', host: 'example.com', timeoutMs: 5000 }, null, r => { cancelledResult = r; });
  ctrl.cancel();
  assert.equal(h.posted[h.posted.length - 1], 'ABORT');
  h.engine._handleMessage('RESULT:{"id":"c1_3","ok":true}');
  assert.equal(cancelledResult, null);
});

test('boot timeout marks engine unavailable in environments without NaCl', () => {
  const h = createHarness();
  h.engine.ensureReady();
  h.advance(7000);
  assert.equal(h.engine.getState().status, 'unavailable');
});
