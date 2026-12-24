(function (root) {
    'use strict';
    var status = 'idle'; /* idle | loading | ready | unavailable | error */
    var caCount = 0;
    var lastError = '';
    var embed = null;
    var hostNode = null;
    var bootTimer = null;
    var activeJob = null;
    var listeners = [];
    var naclReady = false;
    var caRequested = false;
    var seq = 0;

    function notify() {
        var snap = getState();
        var i;
        for (i = 0; i < listeners.length; i += 1) {
            try { listeners[i](snap); } catch (err) { /* ignore listener errors */ }
        }
    }

    function getState() {
        return { status: status, caCount: caCount, error: lastError };
    }

    function clearBootTimer() {
        if (bootTimer) {
            root.clearTimeout(bootTimer);
            bootTimer = null;
        }
    }

    function failActive(errText) {
        if (!activeJob) { return; }
        var job = activeJob;
        activeJob = null;
        root.clearTimeout(job.timer);
        if (job.onDone) {
            job.onDone({
                id: job.id,
                ok: false,
                err: errText || 'engine error',
                http_status: 0,
                body_bytes: 0,
                hs_ms: 0,
                rtt_ms: 0,
                mbps: 0
            });
        }
    }

    function setEngineState(nextStatus, errText) {
        status = nextStatus;
        lastError = errText || '';
        clearBootTimer();
        notify();
        if (nextStatus === 'unavailable' || nextStatus === 'error') {
            failActive(lastError || 'QUIC engine unavailable');
        }
    }

    function loadCaBundle() {
        if (caRequested || !embed) { return; }
        caRequested = true;
        try {
            var xhr = new root.XMLHttpRequest();
            xhr.open('GET', 'nacl/ca-roots.pem', true);
            xhr.onreadystatechange = function () {
                if (xhr.readyState !== 4) { return; }
                if (xhr.responseText && xhr.responseText.length > 1000 && embed && typeof embed.postMessage === 'function') {
                    embed.postMessage('CA:' + xhr.responseText);
                } else {
                    setEngineState('error', 'CA bundle load failed');
                }
            };
            xhr.onerror = function () {
                setEngineState('error', 'CA bundle load failed');
            };
            xhr.send();
        } catch (err) {
            setEngineState('error', 'CA bundle load failed');
        }
    }

    function handleMessage(raw) {
        var msg = String(raw || '');
        if (msg === 'READY') {
            naclReady = true;
            loadCaBundle();
            return;
        }
        if (msg.indexOf('CA_LOADED:') === 0) {
            var parts = msg.split(':');
            caCount = parseInt(parts[1], 10) || 0;
            if (caCount > 0) {
                setEngineState('ready', '');
            } else {
                setEngineState('error', 'No CA certificates loaded');
            }
            return;
        }
        if (msg.indexOf('PROGRESS:') === 0) {
            if (!activeJob || !activeJob.onProgress) { return; }
            try {
                var prog = JSON.parse(msg.substr(9));
                if (prog && prog.id === activeJob.id) {
                    activeJob.onProgress(prog);
                }
            } catch (err) { /* ignore malformed progress */ }
            return;
        }
        if (msg.indexOf('RESULT:') === 0) {
            if (!activeJob) { return; }
            var parsed = null;
            try { parsed = JSON.parse(msg.substr(7)); } catch (err) { parsed = null; }
            if (!parsed || parsed.id !== activeJob.id) { return; }
            var job = activeJob;
            activeJob = null;
            root.clearTimeout(job.timer);
            if (job.onDone) { job.onDone(parsed); }
        }
    }

    function ensureReady() {
        if (status === 'ready' || status === 'loading') { return; }
        status = 'loading';
        lastError = '';
        naclReady = false;
        caRequested = false;
        notify();

        if (!root.document) {
            setEngineState('unavailable', 'No DOM');
            return;
        }
        if (!hostNode) {
            hostNode = root.document.getElementById('quic-nacl-host');
            if (!hostNode) {
                hostNode = root.document.createElement('div');
                hostNode.id = 'quic-nacl-host';
                hostNode.className = 'nacl-host';
                root.document.body.appendChild(hostNode);
            }
            hostNode.addEventListener('message', function (ev) {
                handleMessage(ev && ev.data);
            }, true);
            hostNode.addEventListener('error', function () {
                var err = embed && embed.lastError ? String(embed.lastError) : 'NaCl load failed';
                setEngineState('unavailable', err);
            }, true);
            hostNode.addEventListener('crash', function () {
                var err = embed && embed.lastError ? String(embed.lastError) : 'NaCl module crashed';
                setEngineState('error', err);
            }, true);
        }
        if (embed && embed.parentNode) {
            embed.parentNode.removeChild(embed);
            embed = null;
        }
        embed = root.document.createElement('embed');
        embed.id = 'quic-nacl-module';
        embed.width = 0;
        embed.height = 0;
        embed.src = 'nacl/quic_client.nmf';
        embed.type = 'application/x-nacl';
        hostNode.appendChild(embed);

        clearBootTimer();
        bootTimer = root.setTimeout(function () {
            if (status === 'loading') {
                setEngineState('unavailable', naclReady ? 'CA initialization timed out' : 'NaCl plugin not supported');
            }
        }, 6000);
    }

    function sanitizeField(val) {
        return String(val === undefined || val === null ? '' : val).replace(/[\r\n|]/g, '');
    }

    function buildCommand(spec) {
        var id = sanitizeField(spec.id);
        var host = sanitizeField(spec.host);
        var ip = sanitizeField(spec.ip || '');
        var port = spec.port ? parseInt(spec.port, 10) : 443;
        var path = sanitizeField(spec.path || '/');
        var verify = spec.verify === 0 ? 0 : 1;
        var sni = sanitizeField(spec.sni || spec.host);
        var cipher = spec.cipher ? parseInt(spec.cipher, 10) : 0;
        var timeoutMs = spec.timeoutMs ? parseInt(spec.timeoutMs, 10) : 10000;
        var durationMs = spec.durationMs ? parseInt(spec.durationMs, 10) : 0;

        if (spec.kind === 'speed') {
            var chunks = spec.numChunks ? parseInt(spec.numChunks, 10) : 4;
            return 'SPEED:' + [id, host, ip, port, path, verify, sni, chunks, durationMs, timeoutMs, cipher].join('|');
        }
        if (spec.kind === 'stream') {
            var chunkBytes = spec.chunkBytes ? parseInt(spec.chunkBytes, 10) : 2097152;
            var sChunks = spec.numChunks ? parseInt(spec.numChunks, 10) : 5;
            return 'STREAM:' + [id, host, ip, port, path, verify, sni, chunkBytes, sChunks, timeoutMs, cipher].join('|');
        }
        if (spec.kind === 'tcptls') {
            var tChunkBytes = spec.chunkBytes ? parseInt(spec.chunkBytes, 10) : 0;
            var tNumChunks = spec.numChunks ? parseInt(spec.numChunks, 10) : 0;
            return 'TCPTLS:' + [id, host, ip, port, path, verify, sni, tChunkBytes, tNumChunks, cipher, timeoutMs, durationMs].join('|');
        }
        return 'TEST:' + [id, host, ip, port, path, verify, sni, timeoutMs, cipher].join('|');
    }

    function abort() {
        if (activeJob) {
            root.clearTimeout(activeJob.timer);
            activeJob = null;
        }
        if (embed && typeof embed.postMessage === 'function') {
            try { embed.postMessage('ABORT'); } catch (err) { /* ignore */ }
        }
    }

    function run(spec, onProgress, onDone) {
        abort();
        seq += 1;
        var jobId = (spec.id || 'q') + '_' + seq;
        var wireSpec = {
            kind: spec.kind || 'quic',
            id: jobId,
            host: spec.host,
            ip: spec.ip || '',
            port: spec.port || 443,
            path: spec.path || '/',
            verify: spec.verify === 0 ? 0 : 1,
            sni: spec.sni || spec.host,
            chunkBytes: spec.chunkBytes || 0,
            numChunks: spec.numChunks || 0,
            durationMs: spec.durationMs || 0,
            timeoutMs: spec.timeoutMs || 10000,
            cipher: spec.cipher || 0
        };
        if (status !== 'ready' || !embed || typeof embed.postMessage !== 'function') {
            var immediateTimer = root.setTimeout(function () {
                if (onDone) {
                    onDone({
                        id: jobId,
                        ok: false,
                        err: lastError || 'QUIC engine unavailable',
                        http_status: 0,
                        body_bytes: 0,
                        hs_ms: 0,
                        rtt_ms: 0,
                        mbps: 0
                    });
                }
            }, 0);
            return { cancel: function () { root.clearTimeout(immediateTimer); } };
        }

        var watchdogMs = Math.max(wireSpec.timeoutMs + 4000, (wireSpec.durationMs || 0) + 8000);
        var job = {
            id: jobId,
            onProgress: onProgress,
            onDone: onDone,
            timer: null
        };
        activeJob = job;
        job.timer = root.setTimeout(function () {
            if (activeJob !== job) { return; }
            abort();
            if (onDone) {
                onDone({
                    id: jobId,
                    ok: false,
                    err: 'test timeout',
                    http_status: 0,
                    body_bytes: 0,
                    hs_ms: 0,
                    rtt_ms: 0,
                    mbps: 0
                });
            }
        }, watchdogMs);

        try {
            embed.postMessage(buildCommand(wireSpec));
        } catch (err) {
            abort();
            if (onDone) {
                onDone({
                    id: jobId,
                    ok: false,
                    err: 'NaCl postMessage failed',
                    http_status: 0,
                    body_bytes: 0,
                    hs_ms: 0,
                    rtt_ms: 0,
                    mbps: 0
                });
            }
        }

        return {
            cancel: function () {
                if (activeJob === job) {
                    abort();
                }
            }
        };
    }

    function parseTarget(raw) {
        if (typeof raw !== 'string') { return null; }
        var trimmed = raw.replace(/^\s+|\s+$/g, '');
        if (!trimmed || /[\s\\|{}\x00-\x1f]/.test(trimmed)) { return null; }
        var withScheme = trimmed;
        if (!/^[a-z][a-z0-9+.-]*:\/\//i.test(withScheme)) {
            if (/^[a-z][a-z0-9+.-]*:/i.test(withScheme) && !/^[^\/:]+:\d+(?:\/|$)/.test(withScheme)) {
                return null;
            }
            withScheme = 'https://' + withScheme;
        }
        if (!/^https:\/\//i.test(withScheme)) { return null; }
        var rest = withScheme.slice(8);
        var slash = rest.indexOf('/');
        var query = rest.indexOf('?');
        var hash = rest.indexOf('#');
        var cut = rest.length;
        if (slash >= 0 && slash < cut) { cut = slash; }
        if (query >= 0 && query < cut) { cut = query; }
        if (hash >= 0 && hash < cut) { cut = hash; }
        var authority = rest.slice(0, cut);
        if (!authority || authority.indexOf('@') >= 0) { return null; }
        var host = authority;
        var port = 443;
        var colon = authority.lastIndexOf(':');
        if (colon >= 0) {
            var portStr = authority.slice(colon + 1);
            if (!/^\d{1,5}$/.test(portStr)) { return null; }
            port = parseInt(portStr, 10);
            if (port < 1 || port > 65535) { return null; }
            host = authority.slice(0, colon);
        }
        if (!host || host.length > 253 || host.indexOf('..') >= 0 || host.charAt(0) === '.' || host.charAt(host.length - 1) === '.') {
            return null;
        }
        if (!/^[a-z0-9.-]+$/i.test(host) || host.indexOf('.') < 0) { return null; }
        var tail = rest.slice(cut);
        var hashIdx = tail.indexOf('#');
        if (hashIdx >= 0) { tail = tail.slice(0, hashIdx); }
        var path = tail ? (tail.charAt(0) === '/' ? tail : '/' + tail) : '/';
        if (path.length > 3500) { return null; }
        return {
            host: host.toLowerCase(),
            port: port,
            path: path,
            sni: host.toLowerCase(),
            display: host.toLowerCase() + (port !== 443 ? ':' + port : '') + (path !== '/' ? path : '')
        };
    }

    function subscribe(fn) {
        if (typeof fn === 'function' && listeners.indexOf(fn) < 0) {
            listeners.push(fn);
        }
    }

    root.NetQuicEngine = {
        ensureReady: ensureReady,
        getState: getState,
        subscribe: subscribe,
        run: run,
        abort: abort,
        parseTarget: parseTarget,
        buildCommand: buildCommand,
        _handleMessage: handleMessage
    };
}(this));
