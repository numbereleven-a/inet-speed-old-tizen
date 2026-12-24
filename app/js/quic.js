(function (root) {
    'use strict';

    var SPEED_TARGET = {
        id: 'fastly-speed',
        name: 'Fastly · HowFastly',
        host: 'speed.edgecompute.app',
        port: 443,
        path: '/down?bytes=1048576'
    };

    var DOMAINS = [
        { id: 'cloudflare', name: 'Cloudflare', host: 'www.cloudflare.com', port: 443, path: '/cdn-cgi/trace' },
        { id: 'cf_quic', name: 'Cloudflare QUIC', host: 'cloudflare-quic.com', port: 443, path: '/' },
        { id: 'google', name: 'Google', host: 'www.google.com', port: 443, path: '/generate_204' },
        { id: 'youtube', name: 'YouTube', host: 'www.youtube.com', port: 443, path: '/generate_204' },
        { id: 'yt_api', name: 'YouTube API', host: 'youtubei.googleapis.com', port: 443, path: '/generate_204' },
        { id: 'yandex', name: 'Yandex', host: 'yandex.ru', port: 443, path: '/favicon.ico' },
        { id: 'fastly', name: 'Fastly', host: 'speed.edgecompute.app', port: 443, path: '/down?bytes=65536' },
        { id: 'nginx', name: 'NGINX QUIC', host: 'quic.nginx.org', port: 443, path: '/' }
    ];

    var t = null;
    var getConfig = null;
    var beforeStart = null;
    var compareTcp = true;
    var current = null;
    var gapTimer = null;
    var cooldownTimer = null;
    var detailTarget = null;
    var statusKey = 'quicReady';
    var statusParams = null;
    var statusRaw = '';
    var customTarget = null;
    var addressError = false;

    /* Stored results keyed by target.id -> { quic: {...}, tls: {...} } */
    var results = {};
    var speedResults = { quic: null, tls: null };
    var cooldowns = {};

    function el(id) { return document.getElementById('quic-' + id); }
    function clock() { return root.performance && root.performance.now ? root.performance.now() : Date.now(); }
    function left(id) { return Math.max(0, Math.ceil(((cooldowns[id] || 0) - clock()) / 1000)); }
    function fmtNum(v) { return v < 10 ? v.toFixed(1) : Math.round(v).toString(); }
    function domainName(item) { return item.id === 'yandex' ? t('siteYandex') : item.name; }

    function setStatus(key, params) {
        statusKey = key;
        statusParams = params || null;
        statusRaw = '';
    }

    function setStatusRaw(text) {
        statusKey = '';
        statusParams = null;
        statusRaw = text;
    }

    function startCooldown(id) {
        cooldowns[id] = clock() + 30000;
        if (!cooldownTimer) {
            cooldownTimer = root.setInterval(tickCooldowns, 1000);
        }
    }

    function tickCooldowns() {
        var keys = Object.keys(cooldowns);
        var i;
        for (i = 0; i < keys.length; i += 1) {
            if (!left(keys[i])) { delete cooldowns[keys[i]]; }
        }
        render();
        if (!Object.keys(cooldowns).length) {
            root.clearInterval(cooldownTimer);
            cooldownTimer = null;
        }
    }

    function shortError(res) {
        var e = res && res.err ? String(res.err) : '';
        if (/timeout/i.test(e)) { return t('quicErrTimeout'); }
        if (/HostResolver|DNS/i.test(e)) { return t('quicErrDns'); }
        if (/cert|verify|CA/i.test(e) || (res && res.cert_flags)) { return t('quicErrTls'); }
        if (/TCP Connect/i.test(e)) { return t('quicErrTcp'); }
        if (/unavailable|not supported/i.test(e)) { return t('quicUnavailableShort'); }
        return t('failedShort');
    }

    function renderSpeedCard(kind) {
        var r = speedResults[kind];
        var valEl = el(kind === 'quic' ? 'speed-h3-val' : 'speed-tls-val');
        var metaEl = el(kind === 'quic' ? 'speed-h3-meta' : 'speed-tls-meta');
        var btn = el(kind === 'quic' ? 'speed-h3' : 'speed-tls');
        var wait = left('speed:' + kind);
        var value = '—';
        var color = '';
        var meta = t(kind === 'quic' ? 'quicSpeedH3Hint' : 'quicSpeedTlsHint');

        if (r) {
            if (r.running) {
                value = r.mbps > 0 ? fmtNum(r.mbps) : '…';
                color = 'warning';
                meta = t('downloading') + ' · ' + fmtNum((r.body_bytes || 0) / 1048576) + ' ' + t('unitMiB');
            } else if (r.ok && r.mbps > 0) {
                value = fmtNum(r.mbps);
                color = 'good';
                meta = 'HS ' + Math.round(r.hs_ms) + ' ' + t('unitMs') +
                    ' · ' + (kind === 'quic' ? 'RTT ' : 'TCP ') + Math.round(r.rtt_ms) + ' ' + t('unitMs') +
                    ' · ' + fmtNum(r.body_bytes / 1048576) + ' ' + t('unitMiB') +
                    (r.cert_verified ? ' · X.509 OK' : '');
            } else if (r.stopped) {
                color = 'warning';
                meta = t('stopped');
            } else {
                color = 'bad';
                meta = shortError(r);
            }
        }
        if (wait) { meta += ' · ' + t('retryAfter', { seconds: wait }); }
        valEl.innerHTML = value + ' <small>' + t('unitMbps') + '</small>';
        valEl.className = 'quic-speed-val ' + color;
        metaEl.textContent = meta;
        btn.disabled = !!current || root.NetQuicEngine.getState().status !== 'ready';
    }

    function domainBadge(rec) {
        if (!rec) { return { text: t('notTested'), cls: '' }; }
        if ((rec.quic && rec.quic.running) || (rec.tls && rec.tls.running)) {
            return { text: t('testing'), cls: 'warning' };
        }
        if (rec.quic && rec.quic.stopped) { return { text: t('stopped'), cls: '' }; }
        if (rec.quic && rec.quic.ok) { return { text: 'H3 OK', cls: 'good' }; }
        if (rec.quic && !rec.quic.ok && rec.tls && rec.tls.ok) { return { text: t('quicTlsOnly'), cls: 'warning' }; }
        if (rec.quic && !rec.quic.ok) { return { text: t('quicBlockedFail'), cls: 'bad' }; }
        if (rec.tls && rec.tls.ok) { return { text: 'TLS OK', cls: 'good' }; }
        return { text: t('notTested'), cls: '' };
    }

    function formatDomainLine(item) {
        var rec = results[item.id];
        var wait = left(item.id);
        if (!rec) { return wait ? t('retryAfter', { seconds: wait }) : t('notTested'); }
        var parts = [];
        if (rec.quic) {
            if (rec.quic.running) {
                parts.push('QUIC: ' + t('testing'));
            } else if (rec.quic.stopped) {
                parts.push('QUIC: ' + t('stoppedShort'));
            } else if (rec.quic.ok) {
                parts.push('H3 ' + rec.quic.http_status + ' · HS ' + Math.round(rec.quic.hs_ms) + ' · RTT ' + Math.round(rec.quic.rtt_ms) + ' ' + t('unitMs'));
            } else {
                parts.push('QUIC: ' + shortError(rec.quic));
            }
        }
        if (rec.tls) {
            if (rec.tls.running) {
                parts.push('TLS: ' + t('testing'));
            } else if (rec.tls.stopped) {
                parts.push('TLS: ' + t('stoppedShort'));
            } else if (rec.tls.ok) {
                parts.push('TLS ' + rec.tls.http_status + ' · HS ' + Math.round(rec.tls.hs_ms) + ' ' + t('unitMs'));
            } else {
                parts.push('TLS: ' + shortError(rec.tls));
            }
        }
        if (wait) { parts.push(t('retryAfter', { seconds: wait })); }
        return parts.join('  |  ') || t('notTested');
    }

    function formatDetailNote(target) {
        if (!target) { return t('quicNote'); }
        if (target === 'speed:quic' || target === 'speed:tls') {
            var kind = target === 'speed:quic' ? 'quic' : 'tls';
            var sr = speedResults[kind];
            if (!sr || sr.running || sr.stopped) { return t('quicNote'); }
            if (!sr.ok) { return SPEED_TARGET.host + ' (' + (kind === 'quic' ? 'QUIC' : 'TCP+TLS') + '): ' + (sr.err || t('failedShort')); }
            return SPEED_TARGET.host + (sr.ip ? ' (' + sr.ip + ')' : '') + ' · ' +
                (kind === 'quic' ? ('QUIC ' + sr.quic_version + '/' + (sr.alpn || 'h3')) : ('TCP+TLS ' + (sr.cipher || ''))) +
                ' · HTTP ' + sr.http_status + ' · ' + fmtNum(sr.mbps) + ' ' + t('unitMbps') +
                ' · HS ' + Math.round(sr.hs_ms) + ' ' + t('unitMs') +
                ' · RTT ' + Math.round(sr.rtt_ms) + ' ' + t('unitMs') +
                (kind === 'quic' ? (' · pkts ' + sr.pkts_sent + '/' + sr.pkts_lost + ' lost') : '') +
                (sr.cert_subject ? (' · ' + sr.cert_subject) : '');
        }
        var rec = results[target.id];
        if (!rec || (!rec.quic && !rec.tls)) { return t('quicNote'); }
        var pieces = [domainName(target) + ' (' + ((rec.quic && rec.quic.ip) || (rec.tls && rec.tls.ip) || target.host) + ')'];
        if (rec.quic && !rec.quic.running && !rec.quic.stopped) {
            if (rec.quic.ok) {
                pieces.push('QUIC ' + rec.quic.quic_version + '/' + (rec.quic.alpn || 'h3') +
                    ' · HTTP ' + rec.quic.http_status +
                    ' · DNS ' + Math.round(rec.quic.dns_ms || 0) +
                    ' · HS ' + Math.round(rec.quic.hs_ms) +
                    ' · RTT ' + Math.round(rec.quic.rtt_ms) + ' ' + t('unitMs') +
                    ' · pkts ' + (rec.quic.pkts_sent || 0) + '/' + (rec.quic.pkts_lost || 0) +
                    (rec.quic.cert_verified ? ' · X.509 OK' : ''));
            } else {
                pieces.push('QUIC: ' + (rec.quic.err || t('failedShort')));
            }
        }
        if (rec.tls && !rec.tls.running && !rec.tls.stopped) {
            if (rec.tls.ok) {
                pieces.push('TCP+TLS · HTTP ' + rec.tls.http_status +
                    ' · TCP ' + Math.round(rec.tls.tcp_ms || rec.tls.rtt_ms || 0) +
                    ' · HS ' + Math.round(rec.tls.hs_ms) + ' ' + t('unitMs') +
                    (rec.tls.cipher ? (' · ' + rec.tls.cipher) : ''));
            } else {
                pieces.push('TCP+TLS: ' + (rec.tls.err || t('failedShort')));
            }
        }
        return pieces.join('  |  ');
    }

    function renderSummary() {
        var qOk = 0, qTotal = 0, tOk = 0, tTotal = 0, i;
        for (i = 0; i < DOMAINS.length; i += 1) {
            var rec = results[DOMAINS[i].id];
            if (!rec) { continue; }
            if (rec.quic && !rec.quic.running && !rec.quic.stopped) { qTotal += 1; if (rec.quic.ok) { qOk += 1; } }
            if (rec.tls && !rec.tls.running && !rec.tls.stopped) { tTotal += 1; if (rec.tls.ok) { tOk += 1; } }
        }
        var spQ = speedResults.quic && speedResults.quic.ok ? speedResults.quic : null;
        var spT = speedResults.tls && speedResults.tls.ok ? speedResults.tls : null;
        var segments = [];
        if (spQ || spT) {
            segments.push(t('quicSumSpeed', {
                quic: spQ ? fmtNum(spQ.mbps) : '—',
                tls: spT ? fmtNum(spT.mbps) : '—',
                unit: t('unitMbps')
            }));
            if (spQ && spT) {
                segments.push(t('quicSumHs', {
                    quic: Math.round(spQ.hs_ms),
                    tls: Math.round(spT.hs_ms),
                    unit: t('unitMs')
                }));
            }
        }
        if (qTotal > 0 || tTotal > 0) {
            segments.push(t('quicSumDomains', {
                qOk: qOk,
                qTotal: qTotal,
                tPart: tTotal > 0 ? (' · TCP+TLS ' + tOk + '/' + tTotal) : ''
            }));
        }
        el('summary').textContent = segments.length ? segments.join('  ·  ') : t('quicSummaryIdle');
    }

    function render() {
        if (!t) { return; }
        var eng = root.NetQuicEngine.getState();
        var ready = eng.status === 'ready';
        var busy = !!current;

        if (busy && statusRaw) {
            el('status').textContent = statusRaw;
        } else if (busy && statusKey) {
            el('status').textContent = t(statusKey, statusParams);
        } else if (eng.status === 'loading') {
            el('status').textContent = t('quicEngineLoading');
        } else if (eng.status === 'unavailable') {
            el('status').textContent = t('quicEngineUnavailable');
        } else if (eng.status === 'error') {
            el('status').textContent = t('quicEngineError') + (eng.error ? ' · ' + eng.error : '');
        } else if (statusRaw) {
            el('status').textContent = statusRaw;
        } else if (statusKey === 'quicReady' && ready) {
            el('status').textContent = t('quicEngineReady', { count: eng.caCount });
        } else if (statusKey) {
            el('status').textContent = t(statusKey, statusParams);
        } else {
            el('status').textContent = t('quicReady');
        }

        el('run-all').disabled = busy || !ready;
        el('run-speed').disabled = busy || !ready;
        el('compare').disabled = busy;
        el('compare').classList[compareTcp ? 'add' : 'remove']('selected');
        el('custom-test').disabled = busy || !ready;
        el('address').disabled = busy;
        el('edit').disabled = busy;

        renderSpeedCard('quic');
        renderSpeedCard('tls');
        renderSummary();

        DOMAINS.forEach(function (item, idx) {
            var btn = el('domain-' + idx);
            if (!btn) { return; }
            var badge = domainBadge(results[item.id]);
            btn.querySelector('strong').textContent = domainName(item);
            btn.querySelector('small').textContent = item.host;
            var bEl = btn.querySelector('.quic-badge');
            bEl.textContent = badge.text;
            bEl.className = 'quic-badge ' + badge.cls;
            btn.querySelector('.quic-result').textContent = formatDomainLine(item);
            btn.disabled = busy || !ready;
        });

        el('custom-result').textContent = addressError
            ? t('quicAddressError')
            : (customTarget ? formatDomainLine(customTarget) : '');
        el('note').textContent = formatDetailNote(detailTarget);
    }

    function stop() {
        var old = current;
        current = null;
        root.clearTimeout(gapTimer);
        gapTimer = null;
        if (old && old.control) { old.control.cancel(); }
        root.NetQuicEngine.abort();
        if (old && old.active) {
            if (old.active.kind === 'speed') {
                if (speedResults[old.active.proto] && speedResults[old.active.proto].running) {
                    speedResults[old.active.proto] = { stopped: true };
                }
            } else if (old.active.target) {
                var rec = results[old.active.target.id];
                if (rec) {
                    if (rec.quic && rec.quic.running) { rec.quic = { stopped: true }; }
                    if (rec.tls && rec.tls.running) { rec.tls = { stopped: true }; }
                }
            }
        }
        if (old) { setStatus('quicStopped'); }
        render();
    }

    function enqueueAndRun(jobs) {
        if (current || !jobs.length) { return; }
        if (root.NetQuicEngine.getState().status !== 'ready') { render(); return; }
        if (beforeStart) { beforeStart(); }

        var cfg = getConfig ? getConfig() : { timeoutMs: 3000, durationMs: 10000, budgetMiB: 32 };
        var probeTimeout = Math.max(4000, cfg.timeoutMs);
        var speedChunks = Math.min(Math.max(4, Math.floor(cfg.budgetMiB / 2)), 8);
        var speedDuration = Math.max(6000, cfg.durationMs);
        var speedTimeout = speedDuration + 8000;

        var jobState = { jobs: jobs, index: 0, control: null, active: null };
        current = jobState;
        el('stop').focus();

        function next() {
            if (current !== jobState) { return; }
            if (jobState.index >= jobState.jobs.length) {
                current = null;
                setStatus('done');
                render();
                el('stop').focus();
                return;
            }
            var step = jobState.jobs[jobState.index];
            jobState.index += 1;
            jobState.active = step;

            if (step.kind === 'speed') {
                var cdKey = 'speed:' + step.proto;
                if (left(cdKey)) {
                    gapTimer = root.setTimeout(next, 0);
                    return;
                }
                speedResults[step.proto] = { running: true, mbps: 0, body_bytes: 0 };
                setStatusRaw(t('quicRunningStep', {
                    index: jobState.index,
                    count: jobState.jobs.length,
                    name: SPEED_TARGET.name + ' (' + (step.proto === 'quic' ? 'QUIC/H3' : 'TCP+TLS') + ')'
                }));
                render();

                var spec = step.proto === 'quic'
                    ? {
                        kind: 'speed',
                        id: 'sp_h3',
                        host: SPEED_TARGET.host,
                        port: SPEED_TARGET.port,
                        path: SPEED_TARGET.path,
                        sni: SPEED_TARGET.host,
                        verify: 1,
                        numChunks: speedChunks,
                        durationMs: speedDuration,
                        timeoutMs: speedTimeout
                    }
                    : {
                        kind: 'tcptls',
                        id: 'sp_tls',
                        host: SPEED_TARGET.host,
                        port: SPEED_TARGET.port,
                        path: SPEED_TARGET.path,
                        sni: SPEED_TARGET.host,
                        verify: 1,
                        chunkBytes: 0,
                        numChunks: speedChunks,
                        durationMs: speedDuration,
                        timeoutMs: speedTimeout
                    };

                jobState.control = root.NetQuicEngine.run(spec, function (prog) {
                    if (current !== jobState) { return; }
                    speedResults[step.proto] = {
                        running: true,
                        mbps: prog.mbps || 0,
                        body_bytes: prog.body_bytes || 0
                    };
                    renderSpeedCard(step.proto);
                }, function (res) {
                    if (current !== jobState) { return; }
                    jobState.control = null;
                    speedResults[step.proto] = res;
                    if (!res.ok) { startCooldown(cdKey); }
                    render();
                    gapTimer = root.setTimeout(next, 200);
                });
                return;
            }

            /* Domain check (QUIC or TCP+TLS) */
            var target = step.target;
            if (left(target.id)) {
                gapTimer = root.setTimeout(next, 0);
                return;
            }
            if (!results[target.id]) { results[target.id] = {}; }
            results[target.id][step.proto] = { running: true };
            setStatusRaw(t('quicRunningStep', {
                index: jobState.index,
                count: jobState.jobs.length,
                name: domainName(target) + ' (' + (step.proto === 'quic' ? 'QUIC/H3' : 'TCP+TLS') + ')'
            }));
            render();

            var dSpec = step.proto === 'quic'
                ? {
                    kind: 'quic',
                    id: 'd_h3_' + target.id,
                    host: target.host,
                    port: target.port || 443,
                    path: target.path || '/',
                    sni: target.sni || target.host,
                    verify: 1,
                    timeoutMs: probeTimeout
                }
                : {
                    kind: 'tcptls',
                    id: 'd_tls_' + target.id,
                    host: target.host,
                    port: target.port || 443,
                    path: target.path || '/',
                    sni: target.sni || target.host,
                    verify: 1,
                    chunkBytes: 0,
                    numChunks: 1,
                    timeoutMs: probeTimeout
                };

            jobState.control = root.NetQuicEngine.run(dSpec, null, function (res) {
                if (current !== jobState) { return; }
                jobState.control = null;
                results[target.id][step.proto] = res;
                if (step.proto === 'quic' && !res.ok && !compareTcp) {
                    startCooldown(target.id);
                } else if (step.proto === 'tls' && results[target.id].quic && !results[target.id].quic.ok && !res.ok) {
                    startCooldown(target.id);
                }
                render();
                gapTimer = root.setTimeout(next, 160);
            });
        }

        render();
        gapTimer = root.setTimeout(next, 0);
    }

    function jobsForDomain(target) {
        var list = [{ kind: 'domain', proto: 'quic', target: target }];
        if (compareTcp) {
            list.push({ kind: 'domain', proto: 'tls', target: target });
        }
        return list;
    }

    function runCustom() {
        var parsed = root.NetQuicEngine.parseTarget(el('address').value);
        if (!parsed) {
            customTarget = null;
            detailTarget = null;
            addressError = true;
            render();
            return;
        }
        addressError = false;
        customTarget = {
            id: 'custom:' + parsed.display,
            name: parsed.host,
            host: parsed.host,
            port: parsed.port,
            path: parsed.path,
            sni: parsed.sni
        };
        detailTarget = customTarget;
        enqueueAndRun(jobsForDomain(customTarget));
    }

    root.NetQuic = {
        init: function (translate, configGetter, prepare) {
            t = translate;
            getConfig = configGetter;
            beforeStart = prepare;

            var listEl = el('domains');
            DOMAINS.forEach(function (item, idx) {
                var btn = document.createElement('button');
                btn.id = 'quic-domain-' + idx;
                btn.className = 'quic-domain';
                var head = document.createElement('span');
                head.className = 'quic-domain-head';
                var title = document.createElement('strong');
                var host = document.createElement('small');
                var badge = document.createElement('span');
                badge.className = 'quic-badge';
                head.appendChild(title);
                head.appendChild(host);
                head.appendChild(badge);
                var resLine = document.createElement('span');
                resLine.className = 'quic-result';
                btn.appendChild(head);
                btn.appendChild(resLine);
                btn.onfocus = function () { detailTarget = item; render(); };
                btn.onclick = function () {
                    detailTarget = item;
                    if (!left(item.id)) { results[item.id] = {}; }
                    enqueueAndRun(jobsForDomain(item));
                };
                listEl.appendChild(btn);
            });

            el('run-all').onfocus = function () { detailTarget = null; render(); };
            el('run-all').onclick = function () {
                var jobs = [{ kind: 'speed', proto: 'quic' }];
                if (compareTcp) { jobs.push({ kind: 'speed', proto: 'tls' }); }
                DOMAINS.forEach(function (item) {
                    if (!left(item.id)) { results[item.id] = {}; }
                    jobs = jobs.concat(jobsForDomain(item));
                });
                enqueueAndRun(jobs);
            };
            el('run-speed').onfocus = function () { detailTarget = null; render(); };
            el('run-speed').onclick = function () {
                var jobs = [{ kind: 'speed', proto: 'quic' }];
                if (compareTcp) { jobs.push({ kind: 'speed', proto: 'tls' }); }
                enqueueAndRun(jobs);
            };
            el('speed-h3').onfocus = function () { detailTarget = 'speed:quic'; render(); };
            el('speed-h3').onclick = function () {
                detailTarget = 'speed:quic';
                enqueueAndRun([{ kind: 'speed', proto: 'quic' }]);
            };
            el('speed-tls').onfocus = function () { detailTarget = 'speed:tls'; render(); };
            el('speed-tls').onclick = function () {
                detailTarget = 'speed:tls';
                enqueueAndRun([{ kind: 'speed', proto: 'tls' }]);
            };
            el('compare').onclick = function () {
                compareTcp = !compareTcp;
                render();
            };
            el('stop').onclick = stop;
            el('edit').onclick = function () { el('address').focus(); };
            el('address').oninput = function () {
                if (!customTarget && !addressError) { return; }
                customTarget = null;
                detailTarget = null;
                addressError = false;
                render();
            };
            el('custom-test').onfocus = function () { detailTarget = customTarget; render(); };
            el('custom-test').onclick = runCustom;

            root.NetQuicEngine.subscribe(function () {
                render();
            });
            render();
        },
        activate: function () {
            root.NetQuicEngine.ensureReady();
            render();
        },
        render: render,
        stop: stop,
        running: function () { return !!current; },
        getResults: function () {
            return { speed: speedResults, domains: results, custom: customTarget ? results[customTarget.id] : null };
        }
    };
}(this));
