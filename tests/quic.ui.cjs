const { chromium } = require('playwright');
const { pathToFileURL } = require('node:url');
const fs = require('node:fs');
const path = require('node:path');
const assert = require('node:assert/strict');

(async () => {
  const browser = await chromium.launch({ headless: true, executablePath: process.env.BROWSER_EXECUTABLE || undefined });
  try {
    const page = await browser.newPage({ viewport: { width: 1920, height: 1080 } });
    const errors = [];
    page.on('pageerror', err => errors.push(err.message));
    await page.route('https://**/*', route => route.abort());
    await page.clock.install({ time: new Date('2026-01-01T00:00:00Z') });
    await page.goto(pathToFileURL(path.resolve('app/index.html')).href);
    await page.clock.pauseAt(new Date('2026-01-01T00:00:01Z'));

    const preview = path.resolve('artifacts', require('../package.json').version, 'preview');
    fs.mkdirSync(preview, { recursive: true });

    // 1. Verify Help page with new QUIC row fits cleanly above footer
    await page.evaluate(() => document.querySelector('[data-page="help"]').click());
    const helpBounds = await page.evaluate(() => ({
      bottom: document.querySelector('#page-help .help-panel').getBoundingClientRect().bottom,
      footer: document.querySelector('footer').getBoundingClientRect().top
    }));
    assert.ok(helpBounds.bottom < helpBounds.footer, 'Help panel must fit above footer');

    // 2. Open QUIC page without NaCl -> transitions to unavailable after boot timeout
    await page.evaluate(() => document.querySelector('[data-page="quic"]').click());
    assert.match(await page.locator('#quic-status').textContent(), /Loading ARM NaCl/);
    await page.clock.runFor(6500);
    assert.match(await page.locator('#quic-status').textContent(), /Samsung TVs only/);
    assert.equal(await page.locator('#quic-run-all').isDisabled(), true);

    // 3. Install synthetic NaCl engine mock to verify full QUIC vs TCP+TLS flow
    await page.evaluate(() => {
      var listeners = [];
      window.quicCalls = [];
      window.quicAborts = 0;
      window.quicPending = null;
      var state = { status: 'ready', caCount: 147, error: '' };
      window.NetQuicEngine.ensureReady = function () { listeners.forEach(function (fn) { fn(state); }); };
      window.NetQuicEngine.getState = function () { return state; };
      window.NetQuicEngine.subscribe = function (fn) { listeners.push(fn); };
      window.NetQuicEngine.abort = function () { window.quicAborts += 1; window.quicPending = null; };
      window.NetQuicEngine.run = function (spec, onProgress, onDone) {
        window.quicCalls.push(spec);
        var active = true;
        window.quicPending = { spec: spec, onProgress: onProgress, onDone: onDone };
        var t1 = setTimeout(function () {
          if (!active) return;
          if (spec.kind === 'speed' && onProgress) {
            onProgress({ body_bytes: 2097152, xfer_ms: 1500, mbps: 11.18 });
          }
        }, 10);
        var t2 = setTimeout(function () {
          if (!active) return;
          if (window.quicManualMode) return;
          if (spec.kind === 'speed') {
            onDone({
              id: spec.id, ok: true, host: spec.host, ip: '151.101.2.132', port: 443,
              verify_tls: 1, cert_verified: true, cert_flags: 0, cert_subject: 'CN=speed.edgecompute.app',
              quic_version: '0x00000001', alpn: 'h3', http_status: 200,
              body_bytes: 6291456, dns_ms: 12, hs_ms: 142, xfer_ms: 4800, mbps: 10.48,
              rtt_ms: 36, rtt_min_ms: 28, pkts_sent: 120, pkts_lost: 1, err: ''
            });
          } else if (spec.kind === 'tcptls' && spec.numChunks > 1) {
            onDone({
              id: spec.id, ok: true, host: spec.host, ip: '151.101.2.132', port: 443,
              verify_tls: 1, cert_verified: true, cert_flags: 0, cert_subject: 'CN=speed.edgecompute.app',
              quic_version: 'TCP+TLS', alpn: 'http/1.1', cipher: 'TLSv1.3/TLS1-3-AES-128-GCM-SHA256',
              http_status: 200, body_bytes: 6291456, dns_ms: 10, tcp_ms: 38, hs_ms: 215,
              xfer_ms: 3600, mbps: 13.98, rtt_ms: 38, err: ''
            });
          } else if (spec.host === 'quic.nginx.org' && spec.kind === 'quic') {
            // Simulate UDP/QUIC timeout while TCP+TLS succeeds -> "TLS only"
            onDone({
              id: spec.id, ok: false, host: spec.host, ip: '18.193.151.235', port: 443,
              quic_version: '0x00000001', alpn: '', http_status: 0, body_bytes: 0,
              hs_ms: 0, rtt_ms: 0, mbps: 0, err: 'test timeout'
            });
          } else if (spec.kind === 'quic') {
            onDone({
              id: spec.id, ok: true, host: spec.host, ip: '104.16.124.96', port: 443,
              verify_tls: 1, cert_verified: true, cert_flags: 0, cert_subject: 'CN=' + spec.host,
              quic_version: '0x00000001', alpn: 'h3', http_status: spec.path === '/generate_204' ? 204 : 200,
              body_bytes: 216, dns_ms: 15, hs_ms: 158, xfer_ms: 30, mbps: 0.05,
              rtt_ms: 41, rtt_min_ms: 25, pkts_sent: 5, pkts_lost: 0, err: ''
            });
          } else {
            onDone({
              id: spec.id, ok: true, host: spec.host, ip: '104.16.124.96', port: 443,
              verify_tls: 1, cert_verified: true, cert_flags: 0, cert_subject: 'CN=' + spec.host,
              quic_version: 'TCP+TLS', alpn: 'http/1.1', cipher: 'TLSv1.3/TLS1-3-AES-128-GCM-SHA256',
              http_status: spec.path === '/generate_204' ? 204 : 200,
              body_bytes: 216, dns_ms: 10, tcp_ms: 39, hs_ms: 224, xfer_ms: 35, mbps: 0.05,
              rtt_ms: 39, err: ''
            });
          }
        }, 30);
        return {
          cancel: function () {
            active = false;
            clearTimeout(t1);
            clearTimeout(t2);
            window.quicAborts += 1;
          }
        };
      };
      window.NetQuic.render();
    });

    assert.match(await page.locator('#quic-status').textContent(), /147 CA roots/);
    assert.equal(await page.locator('#quic-run-all').isDisabled(), false);

    // 4. Run full QUIC + TCP/TLS test
    await page.evaluate(() => document.getElementById('quic-run-all').click());
    await page.clock.runFor(6000);
    assert.equal(await page.locator('#quic-status').textContent(), 'Done');
    assert.match(await page.locator('#quic-speed-h3-val').textContent(), /^10/);
    assert.match(await page.locator('#quic-speed-tls-val').textContent(), /^14/);
    assert.match(await page.locator('#quic-summary').textContent(), /QUIC 7\/8.*TCP\+TLS 8\/8/);
    assert.equal(await page.locator('#quic-domain-0 .quic-badge').textContent(), 'H3 OK');
    assert.equal(await page.locator('#quic-domain-7 .quic-badge').textContent(), 'TLS only');

    // Focus domain card updates detail telemetry in #quic-note
    await page.evaluate(() => document.getElementById('quic-domain-0').focus());
    assert.match(await page.locator('#quic-note').textContent(), /QUIC 0x00000001\/h3.*TCP\+TLS/);

    // Check layout bounds in English
    const enBounds = await page.evaluate(() => ({
      noteBottom: document.getElementById('quic-note').getBoundingClientRect().bottom,
      footerTop: document.querySelector('footer').getBoundingClientRect().top
    }));
    assert.ok(enBounds.noteBottom < enBounds.footerTop, 'QUIC page must fit cleanly above footer (EN)');
    await page.screenshot({ path: path.join(preview, 'quic.png') });

    // 5. Test custom domain validation, IME, execution, and non-persistence
    await page.locator('#quic-address').fill('bad|domain');
    await page.evaluate(() => document.getElementById('quic-custom-test').click());
    assert.match(await page.locator('#quic-custom-result').textContent(), /valid domain/);

    await page.evaluate(() => document.getElementById('quic-edit').click());
    await page.locator('#quic-address').fill('custom.example.org');
    await page.evaluate(() => document.getElementById('quic-address').dispatchEvent(new KeyboardEvent('keydown', { bubbles: true, keyCode: 65376 })));
    assert.equal(await page.evaluate(() => document.activeElement.id), 'quic-custom-test');
    await page.keyboard.press('Enter');
    await page.clock.runFor(1000);
    assert.match(await page.locator('#quic-custom-result').textContent(), /H3 200.*TLS 200/);
    assert.equal(await page.evaluate(() => (localStorage.getItem('netscope-settings') || '').includes('custom.example.org')), false);

    // 6. Test Stop / Return cancellation mid-run
    await page.evaluate(() => { window.quicManualMode = true; document.getElementById('quic-run-speed').click(); });
    await page.clock.runFor(5);
    assert.equal(await page.evaluate(() => window.NetQuic.running()), true);
    const abortsBefore = await page.evaluate(() => window.quicAborts);
    await page.keyboard.press('Escape');
    assert.equal(await page.evaluate(() => window.NetQuic.running()), false);
    assert.ok(await page.evaluate(b => window.quicAborts > b, abortsBefore), 'Stopping must abort native engine');
    assert.equal(await page.locator('#quic-status').textContent(), 'Stopped');

    // 7. Switch to Russian and verify localization + layout bounds
    await page.evaluate(() => document.querySelector('[data-page="settings"]').click());
    await page.evaluate(() => document.getElementById('setting-language').click());
    await page.evaluate(() => document.querySelector('[data-page="quic"]').click());
    assert.equal(await page.locator('#page-title').textContent(), 'Проверка QUIC / HTTP/3');
    assert.equal(await page.locator('#quic-domain-7 .quic-badge').textContent(), 'Только TLS');
    assert.match(await page.locator('#quic-summary').textContent(), /Домены: QUIC 7\/8/);
    const ruBounds = await page.evaluate(() => ({
      noteBottom: document.getElementById('quic-note').getBoundingClientRect().bottom,
      footerTop: document.querySelector('footer').getBoundingClientRect().top
    }));
    assert.ok(ruBounds.noteBottom < ruBounds.footerTop, 'QUIC page must fit cleanly above footer (RU)');
    await page.screenshot({ path: path.join(preview, 'quic-ru.png') });

    assert.deepEqual(errors, []);
    console.log('Checked QUIC engine fallback, speed comparison, 8 domains, TLS-only badge, custom domain, IME, Stop/Abort, EN/RU localization and layout bounds.');
  } finally {
    await browser.close();
  }
})().catch(err => {
  console.error(err);
  process.exitCode = 1;
});
