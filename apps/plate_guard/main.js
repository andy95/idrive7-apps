'use strict';
/**
 * Plate Guard - Offline skaner tablic rejestracyjnych (ALPR/OCR) z kamer przod/tyl
 * dla BMW iDrive 7 (MGU), porownujacy odczyty z lokalna baza plates.tsv / seed.pack.
 *
 * Etap 1:
 *  - Sterowanie ECU kamer (ICAM2Proxy + fallback XView3D) z ustepowaniem PDC/360
 *  - Polaczenie IPC z natywnym daemonem AVB + Intel MSDK (/run/plate-guard/ctl.sock)
 *  - Zrzut diagnostyczny klatek PNG + logowanie dokladnej rozdzielczosci, FPS i tagow SEI
 */
const fs = require('fs');
const net = require('net');
const path = require('path');
const mgu = require('./kit/mgu');
const G = require('./kit/gauges');
const { withAlpha } = require('./kit/canvas');
const { makeLayer, dropLayer } = require('./kit/record');
const Car = require('./kit/car');
const pack = require('./kit/pack');
const signalsLib = require('./kit/signals');
const {
    PlateDatabase,
    ConfirmationTracker,
    normalizePlate,
    isValidPolishPlateFormat
} = require('./plate_matcher');
const { CameraController } = require('./cam_control');
const { parsePgmBuffer, drawPgmRle, buildDemoPreview } = require('./preview_pgm');

const W = 1600, H = 520;
const GO = '#2fd27a';
const WARN = '#f59e0b';
const CRIT = '#ef4444';
const M_CYAN = '#00a3e0';
const DAEMON_SOCK = '/run/plate-guard/ctl.sock';
const BOOT_LOG_FILE = '/tmp/plate-guard-boot.log';
const DAEMON_BIN_FILE = '/var/opt/plate-guard-daemon/current/plate-guard-daemon';

function drawCrashScreen(cv, t, err, stage) {
    cv.clear('#0d0505');
    cv.roundRect(20, 20, W - 40, 70, 8, '#770000');
    cv.text('BLAD KRYTYCZNY (CRASH) W IDRIVE - PLATE GUARD', 40, 64, 26, '#ffffff', { font: 'bold' });

    cv.roundRect(20, 106, W - 40, 394, 8, withAlpha('#ffffff', 0.05));
    cv.strokeRoundRect(20, 106, W - 40, 394, 8, 2, '#ff3333');

    cv.text('ETAP WYSTAPIENIA BLEDU: ' + (stage || 'STARTUP / RENDER'), 40, 145, 20, WARN, { font: 'bold' });
    const errMsg = String(err && err.message ? err.message : err);
    cv.text('KOMUNIKAT BLEDU:', 40, 185, 18, '#aaaaaa', { font: 'bold' });
    cv.roundRect(40, 200, W - 80, 50, 6, '#220000');
    cv.text(errMsg.slice(0, 110), 55, 234, 20, '#ff6666', { font: 'bold' });

    cv.text('STACK TRACE (SLAD BLEDU):', 40, 280, 18, '#aaaaaa', { font: 'bold' });
    const stack = (err && err.stack ? err.stack.split('\n') : [errMsg]).slice(0, 7);
    stack.forEach((line, i) => {
        cv.text(line.trim().slice(0, 130), 50, 312 + i * 24, 16, '#dddddd');
    });

    cv.text('APLIKACJA NIE ZOSTALA ZAMKNIETA. Zrob zdjecie bledu do diagnostyki.', 40, 485, 17, GO, { font: 'bold' });
}

function fmtTime(ts) {
    const d = new Date(ts || Date.now());
    const pad = (n) => (n < 10 ? '0' : '') + n;
    return pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
}

function getSomeipInfo() {
    var errs = [];
    try {
        var sdk = require('oap-sdk');
        if (sdk && sdk.someipBuilders && typeof sdk.someipBuilders.buildAndInitTypedProxy === 'function') {
            return { builders: sdk.someipBuilders, error: '' };
        }
        errs.push('oap-sdk.someipBuilders missing');
    } catch (e) {
        errs.push('oap-sdk: ' + String(e && e.message || e));
    }
    try {
        var direct = require('oap-sdk/src/someip/someipBuilders');
        if (direct && typeof direct.buildAndInitTypedProxy === 'function') {
            return { builders: direct, error: '' };
        }
    } catch (e2) {
        errs.push('direct: ' + String(e2 && e2.message || e2));
    }
    return { builders: null, error: errs.join('; ').slice(0, 60) };
}

function createService(bg) {
    const { log, settings, dataDir } = bg;
    const db = new PlateDatabase();
    const tracker = new ConfirmationTracker({
        confirmFrames: settings.get('confirmFrames') || 2,
        cooldownMs: (settings.get('cooldownSec') || 90) * 1000
    });

    const state = {
        dbSource: 'brak',
        dbSyncedAt: '-',
        dbSha: '-',
        daemonConnected: false,
        daemonStatus: 'Oczekuje na daemon plate-guard-daemon',
        avbUp: false,
        msdkUp: false,
        cameraState: 'STANDBY',
        streamWidth: 0,
        streamHeight: 0,
        spsWidth: 0,
        spsHeight: 0,
        streamFps: 0,
        lastApp: -1,
        lastMode: -1,
        lastPersp: -1,
        lastSeiHex: '',
        perspCounts: {},
        packets: 0,
        gaps: 0,
        decodedFrames: 0,
        frontFrames: 0,
        rearFrames: 0,
        otherCamFrames: 0,
        capturing: false,
        capturedCount: 0,
        captureDir: '/var/opt/plate-guard/captures',
        previewPath: '/run/plate-guard/preview.pgm',
        previewSeq: 0,
        previewW: 0,
        previewH: 0,
        previewSplitRatio: 1.0,
        previewReadErr: '',
        lastError: '',
        bootLogLines: [],
        daemonBinExists: false,
        daemonSockExists: false,
        icamStatus: {
            state: 'IDLE', ecu: '-', via: 'ICAM2Proxy', perspective: 5,
            icamLink: 'idle', xvLink: 'idle', icamErr: 'init', xvErr: 'init'
        },
        lastScannedPlate: '--',
        lastScannedCam: '-',
        lastScannedAt: 0,
        activeAlert: null,
        activeAlertUntil: 0,
        history: [],
        demoIndex: 0
    };

    const dbTsvFile = path.join(dataDir, 'plates.tsv');
    const dbMetaFile = path.join(dataDir, 'meta.json');
    const historyFile = path.join(dataDir, 'history.json');

    function loadDatabase() {
        try { fs.mkdirSync(dataDir, { recursive: true }); } catch (e) { /* ok */ }
        try {
            if (fs.existsSync(dbTsvFile)) {
                const count = db.loadTsv(fs.readFileSync(dbTsvFile, 'utf8'));
                if (count > 0) {
                    state.dbSource = 'lokalna (plates.tsv)';
                    if (fs.existsSync(dbMetaFile)) {
                        const meta = JSON.parse(fs.readFileSync(dbMetaFile, 'utf8'));
                        state.dbSyncedAt = meta.syncedAt || '-';
                        state.dbSha = (meta.sha256 || '').slice(0, 12) || '-';
                    }
                    log.info('Loaded plates.tsv from dataDir: ' + count);
                    return;
                }
            }
        } catch (e) {
            log.warn('loadDatabase dataDir failed: ' + (e && e.message || e));
        }

        try {
            const seed = pack.open(path.join(__dirname, 'seed'));
            if (seed.has('plates.json')) {
                const map = seed.json('plates.json');
                const count = db.loadSeedMap(map);
                const meta = seed.has('meta.json') ? seed.json('meta.json') : {};
                state.dbSource = seed.packed ? 'wbudowana (seed.pack)' : 'wbudowana (seed)';
                state.dbSyncedAt = meta.syncedAt || '-';
                state.dbSha = (meta.sha256 || '').slice(0, 12) || '-';
                log.info('Loaded seed database: ' + count + ' plates');
            }
        } catch (e) {
            log.warn('loadDatabase seed failed: ' + (e && e.message || e));
        }
    }

    function loadHistory() {
        try {
            if (fs.existsSync(historyFile)) {
                const parsed = JSON.parse(fs.readFileSync(historyFile, 'utf8'));
                if (Array.isArray(parsed)) state.history = parsed.slice(0, 30);
            }
        } catch (e) {
            log.warn('loadHistory failed: ' + (e && e.message || e));
        }
    }

    function saveHistory() {
        try {
            fs.mkdirSync(dataDir, { recursive: true });
            const tmp = historyFile + '.' + process.pid + '.tmp';
            fs.writeFileSync(tmp, JSON.stringify(state.history.slice(0, 30), null, 2), 'utf8');
            fs.renameSync(tmp, historyFile);
        } catch (e) {
            log.warn('saveHistory failed: ' + (e && e.message || e));
        }
    }

    function syncTrackerSettings() {
        tracker.configure({
            confirmFrames: settings.get('confirmFrames') || 2,
            cooldownMs: (settings.get('cooldownSec') || 90) * 1000
        });
    }

    function processOcrReading(rawPlate, camera, speedKmh, opts) {
        opts = opts || {};
        const norm = normalizePlate(rawPlate);
        state.lastScannedPlate = norm || '--';
        state.lastScannedCam = camera || 'front';
        state.lastScannedAt = Date.now();

        if (!isValidPolishPlateFormat(norm)) return null;
        const match = db.lookup(norm, {
            matchMode: settings.get('matchMode') || 'fuzzy'
        });
        if (!match) return null;

        const now = Date.now();
        let confirmed = true;
        if (!opts.force) {
            const track = tracker.observe(match.record.plate, now, camera);
            confirmed = track.confirmed;
        }
        if (!confirmed) return { match, confirmed: false };

        const alertEntry = {
            plate: match.record.plate,
            ocrRaw: norm,
            matchType: match.matchType,
            score: match.score,
            brand: match.record.brand,
            model: match.record.model,
            color: match.record.color,
            county: match.record.county,
            province: match.record.province,
            camera: camera || 'front',
            speedKmh: G.isNum(speedKmh) ? Math.round(speedKmh) : 0,
            at: now
        };
        state.activeAlert = alertEntry;
        state.activeAlertUntil = now + 9000;
        state.history.unshift(alertEntry);
        if (state.history.length > 30) state.history.length = 30;
        saveHistory();
        log.info('ALERT HIT [' + alertEntry.camera + ']: ' + alertEntry.plate + ' (' + alertEntry.brand + ' ' + alertEntry.model + ')');
        return { match, confirmed: true, alert: alertEntry };
    }

    let daemonSock = null;
    let daemonTimer = null;
    let lastPreviewSent = null;
    function sendToDaemon(obj) {
        if (!daemonSock || daemonSock.destroyed || !state.daemonConnected) return false;
        try {
            daemonSock.write(JSON.stringify(obj) + '\n');
            return true;
        } catch (e) {
            return false;
        }
    }

    function refreshBootDiag() {
        try { state.daemonBinExists = fs.existsSync(DAEMON_BIN_FILE); } catch (e) { state.daemonBinExists = false; }
        try { state.daemonSockExists = fs.existsSync(DAEMON_SOCK); } catch (e) { state.daemonSockExists = false; }
        try {
            if (!fs.existsSync(BOOT_LOG_FILE)) {
                state.bootLogLines = ['(brak pliku ' + BOOT_LOG_FILE + ')'];
                return;
            }
            const raw = fs.readFileSync(BOOT_LOG_FILE, 'utf8');
            const lines = raw.split(/\r?\n/)
                .map((s) => s.replace(/[^\x20-\x7E]/g, '?').trim())
                .filter(Boolean);
            state.bootLogLines = lines.length ? lines.slice(-5) : ['(plik logu pusty)'];
        } catch (e) {
            state.bootLogLines = ['(blad odczytu logu: ' + String(e && e.message || e).slice(0, 48) + ')'];
        }
    }

    function connectDaemon() {
        refreshBootDiag();
        if (daemonSock && !daemonSock.destroyed) {
            return;
        }
        if (!state.daemonSockExists) {
            state.daemonConnected = false;
            return;
        }
        try {
            const sock = net.createConnection(DAEMON_SOCK);
            let buf = '';
            daemonSock = sock;
            sock.setEncoding('utf8');
            sock.on('connect', () => {
                state.daemonConnected = true;
                state.daemonStatus = 'Polaczono z daemonem AVB/MSDK';
                sendToDaemon({ op: 'mode', cameraMode: settings.get('cameraMode') || 'front_rear' });
                if (lastPreviewSent) {
                    sendToDaemon({ op: 'preview', enabled: !!lastPreviewSent.enabled, intervalMs: lastPreviewSent.intervalMs || 900 });
                }
            });
            sock.on('data', (chunk) => {
                buf += chunk;
                let nl;
                while ((nl = buf.indexOf('\n')) >= 0) {
                    const line = buf.slice(0, nl).trim();
                    buf = buf.slice(nl + 1);
                    if (!line) continue;
                    try {
                        const msg = JSON.parse(line);
                        if (msg.type === 'status') {
                            state.daemonConnected = true;
                            state.avbUp = !!msg.avbUp;
                            state.msdkUp = !!msg.msdkUp;
                            state.cameraState = msg.cameraState || state.cameraState;
                            state.streamWidth = Number(msg.width) || 0;
                            state.streamHeight = Number(msg.height) || 0;
                            state.spsWidth = Number(msg.spsWidth) || 0;
                            state.spsHeight = Number(msg.spsHeight) || 0;
                            state.streamFps = Number(msg.fps) || 0;
                            state.lastApp = msg.lastApp != null ? msg.lastApp : -1;
                            state.lastMode = msg.lastMode != null ? msg.lastMode : -1;
                            state.lastPersp = msg.lastPersp != null ? msg.lastPersp : -1;
                            state.lastSeiHex = msg.lastSeiHex || '';
                            state.perspCounts = msg.perspCounts || {};
                            state.packets = Number(msg.packets) || 0;
                            state.gaps = Number(msg.gaps) || 0;
                            state.decodedFrames = Number(msg.decodedFrames) || 0;
                            state.frontFrames = Number(msg.frontFrames) || 0;
                            state.rearFrames = Number(msg.rearFrames) || 0;
                            state.otherCamFrames = Number(msg.otherCamFrames) || 0;
                            state.capturing = !!msg.capturing;
                            state.capturedCount = Number(msg.capturedCount) || 0;
                            if (msg.captureDir) state.captureDir = msg.captureDir;
                            if (msg.previewPath) state.previewPath = msg.previewPath;
                            if (msg.previewSeq != null) state.previewSeq = Number(msg.previewSeq) || 0;
                            if (msg.previewW != null) state.previewW = Number(msg.previewW) || 0;
                            if (msg.previewH != null) state.previewH = Number(msg.previewH) || 0;
                            if (msg.previewSplitRatio != null) state.previewSplitRatio = Number(msg.previewSplitRatio) || 1.0;
                            state.lastError = msg.lastError || '';
                        } else if (msg.type === 'ocr' && msg.plate) {
                            processOcrReading(msg.plate, msg.camera || 'front', msg.speedKmh);
                        }
                    } catch (ignore) { /* ignore malformed line */ }
                }
            });
            const cleanup = () => {
                if (daemonSock === sock) daemonSock = null;
                state.daemonConnected = false;
            };
            sock.on('error', cleanup);
            sock.on('close', cleanup);
        } catch (e) {
            state.daemonConnected = false;
        }
    }

    const someipInfo = getSomeipInfo();
    const camCtrl = new CameraController({
        log: (m) => log.info(m),
        someipBuilders: someipInfo.builders,
        sdkError: someipInfo.error,
        signalsProxy: signalsLib && typeof signalsLib.proxy === 'function'
            ? (iface, inst) => signalsLib.proxy(iface, inst)
            : null,
        cameraMode: settings.get('cameraMode') || 'front_rear',
        enabled: settings.get('bgScan') !== false,
        onChange: (st) => { state.icamStatus = st; }
    });

    function startDaemonsLater() {
        setTimeout(() => {
            connectDaemon();
            daemonTimer = setInterval(connectDaemon, 5000);
            if (daemonTimer.unref) daemonTimer.unref();
            camCtrl.start().catch((e) => log.warn('camCtrl start: ' + (e && e.message || e)));
        }, 2000);
    }

    loadDatabase();
    loadHistory();
    settings.onChange((k, val) => {
        if (k === 'confirmFrames' || k === 'cooldownSec') syncTrackerSettings();
        if (k === 'cameraMode') {
            camCtrl.setMode(val || 'front_rear');
            sendToDaemon({ op: 'mode', cameraMode: val || 'front_rear' });
        }
        if (k === 'bgScan') {
            camCtrl.setEnabled(val !== false);
        }
    });

    return {
        db,
        state,
        camCtrl,
        loadDatabase,
        connectDaemon,
        processOcrReading,
        startDaemonsLater,
        requestCapture(count) {
            return sendToDaemon({
                op: 'capture',
                count: count || 6,
                tag: settings.get('cameraMode') || 'front_rear'
            });
        },
        setPreviewEnabled(enabled, intervalMs) {
            const iv = intervalMs || 900;
            if (lastPreviewSent && lastPreviewSent.enabled === !!enabled && lastPreviewSent.intervalMs === iv) {
                return true;
            }
            lastPreviewSent = { enabled: !!enabled, intervalMs: iv };
            return sendToDaemon({ op: 'preview', enabled: !!enabled, intervalMs: iv });
        },
        requestSnapshot() {
            return sendToDaemon({ op: 'snapshot' });
        },
        triggerDemoAlert(speedKmh) {
            const samples = ['WA4821K', 'PO8042X', 'WPR5190A', 'WX1001T'];
            let chosen = samples[state.demoIndex % samples.length];
            state.demoIndex++;
            if (!db.lookup(chosen, { matchMode: 'exact' }) && db.count > 0) {
                const it = db.byPlate.keys().next();
                if (!it.done) chosen = it.value;
            }
            const ocrSim = (settings.get('matchMode') === 'fuzzy' && chosen.indexOf('0') >= 0)
                ? chosen.replace('0', 'O')
                : chosen;
            const mode = settings.get('cameraMode') || 'front_rear';
            const cam = mode === 'front_only' ? 'front' : (mode === 'rear_only' ? 'rear' : (state.demoIndex % 2 === 0 ? 'rear' : 'front'));
            return processOcrReading(ocrSim, cam, speedKmh, { force: true });
        }
    };
}

async function background(bg) {
    const svc = createService(bg);
    svc.startDaemonsLater();
    return svc;
}

mgu.run({
    background,
    async start(ctx) {
        const { ui, settings, log } = ctx;
        let fatalError = null;
        let fatalStage = '';

        try {
            const svc = ctx.background || await background(ctx);
            const car = new Car(ctx, ['speed']);
            const TABS = ['MONITOR', 'PODGLAD', 'HISTORIA', 'BAZA I OPCJE'];
            let activeTab = 0;
            let lastDemoTick = 0;

            // Preview state for PODGLAD tab
            let previewPaused = false;
            let snapshotWaitSeq = -1;
            let previewData = null;
            let previewLayer = null;
            let previewLayerKey = '';
            let demoPreviewStep = 0;
            let lastDemoPreviewAt = 0;
            let lastDaemonPreviewAttemptAt = 0;

            function dropCurrentPreviewLayer() {
                if (!previewLayer) return;
                try { dropLayer(previewLayer); } catch (ignore) { /* ok */ }
                try {
                    if (ctx.display && ctx.display.gpu) {
                        ctx.display.gpu.dropLayer(previewLayer.layerId);
                    }
                } catch (ignore) { /* ok */ }
                previewLayer = null;
                previewLayerKey = '';
            }

            function ensurePreviewLayer(pgm, isDemo, seqValue) {
                if (!pgm || pgm.width <= 0 || pgm.height <= 0) return;
                const boxMaxW = 920;
                const boxMaxH = 332;
                const scale = Math.min(boxMaxW / pgm.width, boxMaxH / pgm.height);
                const dstW = Math.max(16, Math.round(pgm.width * scale));
                const dstH = Math.max(16, Math.round(pgm.height * scale));
                const seq = seqValue != null ? seqValue : (pgm.meta && pgm.meta.seq ? pgm.meta.seq : 0);
                const key = (isDemo ? 'demo:' : 'live:') + seq + ':' + dstW + 'x' + dstH;
                if (key === previewLayerKey && previewLayer) return;

                dropCurrentPreviewLayer();
                let rects = 0;
                previewLayer = makeLayer(dstW, dstH, (lc) => {
                    rects = drawPgmRle(lc, pgm, dstW, dstH);
                }, 1);
                previewLayerKey = key;
                previewData = {
                    seq,
                    at: Date.now(),
                    pgm,
                    dstW,
                    dstH,
                    rects,
                    isDemo: !!isDemo
                };
            }

            function readLivePreviewFile() {
                const st = svc.state;
                if (!st.previewPath) {
                    st.previewReadErr = 'Brak sciezki previewPath';
                    return false;
                }
                try {
                    if (!fs.existsSync(st.previewPath)) {
                        st.previewReadErr = 'Brak pliku ' + st.previewPath;
                        return false;
                    }
                    const buf = fs.readFileSync(st.previewPath);
                    const parsed = parsePgmBuffer(buf);
                    if (!parsed) {
                        st.previewReadErr = 'Nieprawidlowy format PGM (' + buf.length + ' B)';
                        return false;
                    }
                    const seq = (parsed.meta && parsed.meta.seq) || st.previewSeq || 1;
                    if (snapshotWaitSeq >= 0 && seq > snapshotWaitSeq) {
                        snapshotWaitSeq = -1;
                    }
                    st.previewReadErr = '';
                    ensurePreviewLayer(parsed, false, seq);
                    return true;
                } catch (e) {
                    st.previewReadErr = 'Blad odczytu PGM: ' + String(e && e.message || e).slice(0, 64);
                    return false;
                }
            }

            function refreshPreviewIfNeeded(isDemo) {
                if (activeTab !== 1) {
                    if (svc.state.daemonConnected) svc.setPreviewEnabled(false, 900);
                    return;
                }
                const st = svc.state;
                const now = Date.now();
                const explicitDemo = settings.get('demo') === 'on';
                if (st.daemonConnected || (!explicitDemo && !isDemo)) {
                    if (st.daemonConnected) svc.setPreviewEnabled(!previewPaused, 900);
                    const wantSnapshot = snapshotWaitSeq >= 0 && st.previewSeq > snapshotWaitSeq;
                    const wantLive = !previewPaused && (now - lastDaemonPreviewAttemptAt > 650) &&
                        (!previewData || previewData.isDemo || st.previewSeq !== previewData.seq);
                    if (wantSnapshot || wantLive || (!previewData && now - lastDaemonPreviewAttemptAt > 900)) {
                        lastDaemonPreviewAttemptAt = now;
                        readLivePreviewFile();
                    }
                    return;
                }

                if (isDemo) {
                    const wantDemo = !previewData || (!previewPaused && now - lastDemoPreviewAt > 1400);
                    if (wantDemo) {
                        lastDemoPreviewAt = now;
                        demoPreviewStep++;
                        const camMode = settings.get('cameraMode') || 'front_rear';
                        const demoPgm = buildDemoPreview(camMode, demoPreviewStep);
                        st.previewReadErr = '';
                        ensurePreviewLayer(demoPgm, true, demoPgm.meta.seq);
                    }
                }
            }

            function togglePreviewPause() {
                previewPaused = !previewPaused;
                if (svc.state.daemonConnected) {
                    svc.setPreviewEnabled(activeTab === 1 && !previewPaused, 900);
                }
                updateBarButtons();
            }

            function triggerPreviewSnapshot() {
                const st = svc.state;
                if (settings.get('demo') === 'on') {
                    demoPreviewStep++;
                    lastDemoPreviewAt = Date.now();
                    const camMode = settings.get('cameraMode') || 'front_rear';
                    const demoPgm = buildDemoPreview(camMode, demoPreviewStep);
                    st.previewReadErr = '';
                    ensurePreviewLayer(demoPgm, true, demoPgm.meta.seq);
                    return;
                }
                if (!st.daemonConnected && st.daemonSockExists) {
                    svc.connectDaemon();
                }
                if (st.daemonConnected) {
                    const curSeq = previewData && !previewData.isDemo ? previewData.seq : 0;
                    snapshotWaitSeq = Math.max(st.previewSeq || 0, curSeq);
                    svc.requestSnapshot();
                    readLivePreviewFile();
                    return;
                }
                readLivePreviewFile();
            }

            function cycleCameraMode() {
                const order = ['front_rear', 'front_only', 'rear_only'];
                const cur = settings.get('cameraMode') || 'front_rear';
                const next = order[(order.indexOf(cur) + 1) % order.length];
                settings.set('cameraMode', next);
                if (!svc.state.daemonConnected && previewPaused) {
                    demoPreviewStep++;
                    const demoPgm = buildDemoPreview(next, demoPreviewStep);
                    ensurePreviewLayer(demoPgm, true, demoPgm.meta.seq);
                }
            }

            function updateBarButtons() {
                if (activeTab === 0) {
                    ui.text('BTN_ACTION', svc.state.daemonConnected ? 'Zrzut diag. (6 kl.)' : 'Test alertu');
                } else if (activeTab === 1) {
                    ui.text('BTN_ACTION', previewPaused ? 'Wznow na zywo' : 'Zamroz klatke');
                } else if (activeTab === 2) {
                    ui.text('BTN_ACTION', 'Wyczysc liste');
                } else {
                    ui.text('BTN_ACTION', 'Przeladuj baze');
                }
            }

            const flipNext = () => { activeTab = (activeTab + 1) % TABS.length; updateBarButtons(); render(); };
            const flipPrev = () => { activeTab = (activeTab + TABS.length - 1) % TABS.length; updateBarButtons(); render(); };
            ui.onClick('BTN_PAGE', flipNext);
            ui.onClick('BTN_PREV', flipPrev);
            ctx.onTab((i) => {
                if (i >= 0 && i < TABS.length && i !== activeTab) {
                    activeTab = i;
                    updateBarButtons();
                    render();
                }
            });

            ui.onClick('BTN_ACTION', () => {
                const speed = car.data().speed || 48;
                if (activeTab === 0) {
                    if (svc.state.daemonConnected) svc.requestCapture(6);
                    else svc.triggerDemoAlert(speed);
                } else if (activeTab === 1) {
                    togglePreviewPause();
                } else if (activeTab === 2) {
                    svc.state.history = [];
                    svc.state.activeAlert = null;
                    try {
                        fs.writeFileSync(path.join(ctx.dataDir, 'history.json'), '[]', 'utf8');
                    } catch (ignore) { /* ok */ }
                } else {
                    svc.loadDatabase();
                }
                render();
            });

            ctx.onTap((x, y) => {
                // On Tab 0 (MONITOR), tapping the diagnostic capture status card triggers 6-frame PNG capture
                if (activeTab === 0 && x >= 36 && x <= 800 && y >= 318 && y <= 490) {
                    if (svc.state.daemonConnected) svc.requestCapture(6);
                    else svc.triggerDemoAlert(car.data().speed || 48);
                    render();
                } else if (activeTab === 1 && x >= 34 && x <= 962 && y >= 112 && y <= 454) {
                    // On Tab 1 (PODGLAD), tapping the preview frame grabs one fresh frame
                    triggerPreviewSnapshot();
                    render();
                }
            });

            function renderTab1_Monitor(cv, t, isDemo, speed) {
                const topY = 48;
                const leftW = 800;
                const h = 456;
                const st = svc.state;
                const camMode = settings.get('cameraMode') || 'front_rear';

                G.panel(cv, t, 16, topY, leftW, h, 'DIAGNOSTYKA STRUMIENIA KAMER (ETAP 1)');

                const daemonCol = st.daemonConnected ? (st.packets > 0 ? GO : M_CYAN) : (isDemo ? M_CYAN : WARN);
                const daemonTxt = st.daemonConnected
                    ? (st.packets > 0 ? 'AKTYWNY STRUMIEN AVB + MSDK' : 'POLACZONO (OCZEKUJE NA AVB)')
                    : (isDemo ? 'SYMULACJA DEMO (BRAK DAEMONA)' : 'BRAK DAEMONA plate-guard-daemon');

                cv.roundRect(36, topY + 54, leftW - 40, 82, 8, withAlpha(daemonCol, 0.14));
                cv.strokeRoundRect(36, topY + 54, leftW - 40, 82, 8, 1.5, daemonCol);
                cv.text('DAEMON AVB:', 54, topY + 80, 18, t.dim, { font: 'bold' });
                cv.text(daemonTxt, 195, topY + 80, 20, daemonCol, { font: 'bold' });
                cv.text('ECU: ' + st.icamStatus.state + ' (' + st.icamStatus.ecu + ', ' + st.icamStatus.via + ') | ' + Math.round(speed) + ' km/h', 54, topY + 105, 16, t.text);
                cv.text('ICAM: ' + (st.icamStatus.icamErr || st.icamStatus.icamLink || '-') + '  |  XV: ' + (st.icamStatus.xvErr || st.icamStatus.xvLink || '-'),
                    54, topY + 127, 14, (st.icamStatus.icamLink === 'ok' || st.icamStatus.xvLink === 'ok') ? GO : WARN);

                // Telemetry boxes: Resolution / FPS and SEI / Perspectives
                const cardW = (leftW - 56) / 2;
                const resStr = st.streamWidth > 0 ? (st.streamWidth + 'x' + st.streamHeight) : (isDemo ? '1280x480' : '--');
                const fpsStr = st.streamFps > 0 ? (st.streamFps.toFixed(1) + ' fps') : (isDemo ? '29.8 fps' : '0.0 fps');
                const perspKeys = Object.keys(st.perspCounts || {});
                const perspSummary = perspKeys.length
                    ? perspKeys.map((k) => 'p' + k + ':' + st.perspCounts[k]).join(' ')
                    : (st.lastPersp >= 0 ? ('p' + st.lastPersp) : (isDemo ? 'p5:120 p6:118' : 'brak tagow'));

                cv.roundRect(36, topY + 148, cardW, 108, 8, withAlpha('#ffffff', 0.04));
                cv.strokeRoundRect(36, topY + 148, cardW, 108, 8, 1.5, withAlpha(M_CYAN, 0.6));
                cv.text('ROZDZIELCZOSC I FPS', 52, topY + 178, 17, t.dim, { font: 'bold' });
                cv.text(resStr + ' @ ' + fpsStr, 52, topY + 216, 26, GO, { font: 'num' });
                cv.text('SPS: ' + (st.spsWidth || 0) + 'x' + (st.spsHeight || 0) + ' | Pakiety: ' + st.packets + ' (luki ' + st.gaps + ')', 52, topY + 242, 15, t.dim);

                const rxCard = 36 + cardW + 16;
                cv.roundRect(rxCard, topY + 148, cardW, 108, 8, withAlpha('#ffffff', 0.04));
                cv.strokeRoundRect(rxCard, topY + 148, cardW, 108, 8, 1.5, withAlpha(M_CYAN, 0.6));
                cv.text('TAGI SEI / PERSPEKTYWY', rxCard + 16, topY + 178, 17, t.dim, { font: 'bold' });
                cv.text(perspSummary.slice(0, 26), rxCard + 16, topY + 216, 22, M_CYAN, { font: 'bold' });
                cv.text('Tryb: ' + camMode + ' | Dekod: ' + st.decodedFrames + ' (P:' + st.frontFrames + ' T:' + st.rearFrames + ')', rxCard + 16, topY + 242, 15, t.dim);

                // Diagnostic capture & OCR status box (or daemon boot log when daemon is down)
                const scanY = topY + 270;
                const showBootLog = !st.daemonConnected && !isDemo;
                cv.roundRect(36, scanY, leftW - 40, 170, 8, withAlpha('#ffffff', 0.04));
                cv.strokeRoundRect(36, scanY, leftW - 40, 170, 8, 1,
                    withAlpha(showBootLog ? WARN : (st.capturing ? CRIT : '#ffffff'), (showBootLog || st.capturing) ? 0.8 : 0.14));
                if (showBootLog) {
                    cv.text('LOG STARTU DAEMONA (' + BOOT_LOG_FILE + ')', 54, scanY + 28, 16, WARN, { font: 'bold' });
                    cv.text('binarka: ' + (st.daemonBinExists ? 'TAK' : 'NIE') + '  |  socket: ' + (st.daemonSockExists ? 'TAK' : 'NIE'),
                        54, scanY + 52, 15, st.daemonBinExists ? M_CYAN : CRIT, { font: 'bold' });
                    const blines = (st.bootLogLines && st.bootLogLines.length) ? st.bootLogLines.slice(-4) : ['(oczekuje na log...)'];
                    blines.forEach((ln, idx) => {
                        cv.text(ln.slice(0, 74), 54, scanY + 78 + idx * 23, 14, idx === blines.length - 1 ? '#ffffff' : t.text);
                    });
                } else {
                    cv.text('ZRZUT DIAGNOSTYCZNY KLATEK + OSTATNI OCR', 54, scanY + 30, 17, t.dim, { font: 'bold' });
                    cv.text(st.capturing ? 'ZAPISUJE KLATKI PNG...' : ('Zapisane zrzuty: ' + st.capturedCount + '  (Kliknij dolny przycisk / kafelek)'),
                        54, scanY + 64, 21, st.capturing ? CRIT : GO, { font: 'bold' });
                    cv.text('Folder: ' + st.captureDir, 54, scanY + 94, 16, t.dim);
                    cv.text('SEI hex: ' + (st.lastSeiHex ? st.lastSeiHex.slice(0, 48) : (st.lastError || '--')), 54, scanY + 122, 15, st.lastError ? WARN : t.dim);
                    cv.text('Ostatni OCR: ' + (st.lastScannedPlate || '--') + ' [' + String(st.lastScannedCam || '-').toUpperCase() + ']',
                        54, scanY + 152, 18, M_CYAN, { font: 'bold' });
                }

                // Right panel: active alert or ready card
                const rx = 836;
                const rw = 748;
                G.panel(cv, t, rx, topY, rw, h, 'OSTATNI ALERT / TEST BAZY');

                const alert = st.activeAlert || st.history[0];
                const isFresh = alert && Date.now() < st.activeAlertUntil;
                if (alert) {
                    const acol = isFresh ? CRIT : WARN;
                    cv.roundRect(rx + 22, topY + 62, rw - 44, 240, 10, withAlpha(acol, isFresh ? 0.22 : 0.10));
                    cv.strokeRoundRect(rx + 22, topY + 62, rw - 44, 240, 10, 2.5, acol);

                    cv.text(isFresh ? 'WYKRYTO POJAZD Z BAZY!' : 'OSTATNIE ZDARZENIE (' + fmtTime(alert.at) + ')', rx + 42, topY + 98, 22, acol, { font: 'bold' });
                    cv.text(alert.plate, rx + 42, topY + 168, 58, '#ffffff', { font: 'bold' });
                    cv.text((alert.brand + ' ' + alert.model).trim() || 'Pojazd z bazy lokalnej', rx + 42, topY + 216, 26, t.text, { font: 'bold' });
                    cv.text('Kolor: ' + (alert.color || '-') + '  |  Rejon: ' + (alert.county || alert.province || '-'), rx + 42, topY + 252, 20, t.dim);
                    cv.text('Kamera: ' + (alert.camera === 'rear' ? 'TYL' : 'PRZOD') + '  |  Dopasowanie: ' + alert.matchType + ' (' + Math.round((alert.score || 1) * 100) + '%)', rx + 42, topY + 284, 18, M_CYAN);
                } else {
                    cv.roundRect(rx + 22, topY + 62, rw - 44, 240, 10, withAlpha(GO, 0.10));
                    cv.strokeRoundRect(rx + 22, topY + 62, rw - 44, 240, 10, 1.5, withAlpha(GO, 0.5));
                    cv.text('GOTOWY DO TESTU W AUCIE', rx + rw / 2, topY + 148, 28, GO, { align: 'center', font: 'bold' });
                    cv.text('Etap 1 zbiera zrzuty 1280x480 / 640x480 i tagi SEI.', rx + rw / 2, topY + 194, 19, t.dim, { align: 'center' });
                    cv.text('OCR na zywo w C++ dojdzie w Etapie 2.', rx + rw / 2, topY + 226, 18, M_CYAN, { align: 'center' });
                }

                cv.text('BEZPIECZENSTWO I REGULY:', rx + 24, topY + 338, 18, t.dim, { font: 'bold' });
                cv.text('- Ustepowanie PDC/360: AKTYWNE | Limit CPU daemona: 35%', rx + 24, topY + 370, 19, t.text);
                cv.text('- Tryb OCR: ' + ((settings.get('matchMode') || 'fuzzy') === 'fuzzy' ? 'Fuzzy (0/O, 1/I, 8/B, 2/Z, 5/S)' : 'Tylko dokladne') + ' | Potw: ' + (settings.get('confirmFrames') || 2) + ' kl.', rx + 24, topY + 402, 19, t.text);
                cv.text('- Baza: ' + svc.db.count + ' wpisow (' + st.dbSource + ')', rx + 24, topY + 434, 19, t.text);
            }

            function renderTab_Preview(cv, t, isDemo, speed) {
                const topY = 48;
                const leftW = 964;
                const h = 456;
                const st = svc.state;
                const camMode = settings.get('cameraMode') || 'front_rear';
                const pMeta = previewData && previewData.pgm && previewData.pgm.meta ? previewData.pgm.meta : null;

                G.panel(cv, t, 16, topY, leftW, h, 'PODGLAD KLATKI Y (GRAYSCALE)');

                // Status badge & frame info strip above image
                let badgeTxt = 'OCZEKUJE';
                let badgeCol = WARN;
                if (previewPaused) {
                    badgeTxt = 'PAUZA - KLATKA ZAMROZONA';
                    badgeCol = CRIT;
                } else if (st.daemonConnected && previewData && !previewData.isDemo) {
                    badgeTxt = 'NA ZYWO (~1 s)';
                    badgeCol = GO;
                } else if (!st.daemonConnected && isDemo) {
                    badgeTxt = 'DEMO SYMULACJA';
                    badgeCol = M_CYAN;
                }
                cv.roundRect(36, topY + 46, 250, 24, 6, withAlpha(badgeCol, 0.22));
                cv.strokeRoundRect(36, topY + 46, 250, 24, 6, 1, badgeCol);
                cv.text(badgeTxt, 161, topY + 63, 14, badgeCol, { align: 'center', font: 'bold' });

                const frameSeq = previewData ? previewData.seq : 0;
                const srcW = (pMeta && pMeta.srcW) || st.streamWidth || st.spsWidth || 0;
                const srcH = (pMeta && pMeta.srcH) || st.streamHeight || st.spsHeight || 0;
                const prevW = previewData ? previewData.pgm.width : st.previewW;
                const prevH = previewData ? previewData.pgm.height : st.previewH;
                const headMeta = previewData
                    ? ('Klatka #' + frameSeq + ' | ' + (srcW || '?') + 'x' + (srcH || '?') + ' -> ' + prevW + 'x' + prevH + ' | ' + fmtTime(previewData.at))
                    : 'Brak zdekodowanej klatki (otworz w trakcie jazdy lub w trybie DEMO)';
                cv.text(headMeta, 298, topY + 63, 15, t.text);

                // Frame viewport (exact 8:3 slot 920x332 centered)
                const frameX = 38;
                const frameY = topY + 76;
                const frameW = 920;
                const frameH = 332;
                cv.roundRect(frameX, frameY, frameW, frameH, 6, '#05080c');
                cv.strokeRoundRect(frameX, frameY, frameW, frameH, 6, 1.5, previewPaused ? WARN : withAlpha(M_CYAN, 0.55));

                if (previewLayer && previewData) {
                    const drawX = frameX + Math.round((frameW - previewData.dstW) / 2);
                    const drawY = frameY + Math.round((frameH - previewData.dstH) / 2);
                    cv.blit(previewLayer, drawX, drawY);
                    cv.strokeRoundRect(drawX, drawY, previewData.dstW, previewData.dstH, 2, 1, withAlpha('#ffffff', 0.25));
                    // 50% centerline ticks outside top/bottom edges to spot side-by-side split halves immediately
                    const midX = drawX + Math.round(previewData.dstW / 2);
                    cv.fillRect(midX - 1, Math.max(frameY, drawY - 6), 2, 6, WARN);
                    cv.fillRect(midX - 1, drawY + previewData.dstH, 2, 6, WARN);
                } else {
                    const msg = st.daemonConnected
                        ? (st.avbUp ? (st.previewReadErr || 'OCZEKIWANIE NA PIERWSZA KLATKE H.264 / MSDK...') : 'AVB NIEAKTYWNE - SPRAWDZ KAMERY / ZAPIS')
                        : 'DAEMON plate-guard-daemon NIEPOLACZONY';
                    cv.text(msg.slice(0, 72), frameX + frameW / 2, frameY + 95, 18, WARN, { align: 'center', font: 'bold' });
                    if (st.daemonConnected && st.previewReadErr) {
                        cv.text('Sciezka: ' + (st.previewPath || '-'), frameX + frameW / 2, frameY + 132, 15, t.dim, { align: 'center' });
                    }
                    if (!st.daemonConnected) {
                        cv.text('binarka: ' + (st.daemonBinExists ? 'TAK' : 'NIE') + '  |  socket: ' + (st.daemonSockExists ? 'TAK' : 'NIE'),
                            frameX + frameW / 2, frameY + 130, 16, st.daemonBinExists ? M_CYAN : CRIT, { align: 'center', font: 'bold' });
                        const blines = (st.bootLogLines && st.bootLogLines.length) ? st.bootLogLines.slice(-4) : [];
                        blines.forEach((ln, idx) => {
                            cv.text(ln.slice(0, 82), frameX + 26, frameY + 178 + idx * 28, 15, t.text);
                        });
                    }
                }

                // Bottom action buttons (work via touch & iDrive controller on MGU GPU path; BTN_ACTION works everywhere)
                const btnY = topY + 415;
                const btnH = 34;
                const modeShort = camMode === 'front_only' ? 'Tryb: Przod' : (camMode === 'rear_only' ? 'Tryb: Tyl' : 'Tryb: P+T (p5)');
                G.button(cv, t, 38, btnY, 185, btnH, 'Zlap klatke', () => { triggerPreviewSnapshot(); render(); }, {
                    key: 'pg_snap', primary: !previewPaused
                });
                G.button(cv, t, 235, btnY, 215, btnH, previewPaused ? 'Wznow na zywo' : 'Pauza (zdjecie)', () => { togglePreviewPause(); render(); }, {
                    key: 'pg_pause', primary: previewPaused, color: previewPaused ? WARN : M_CYAN
                });
                G.button(cv, t, 462, btnY, 235, btnH, modeShort, () => { cycleCameraMode(); render(); }, {
                    key: 'pg_mode', color: M_CYAN
                });
                G.button(cv, t, 709, btnY, 249, btnH, st.capturing ? 'Zapis PNG...' : 'Zrzut 6 PNG', () => {
                    if (st.daemonConnected) svc.requestCapture(6);
                    render();
                }, { key: 'pg_png6', busy: st.capturing });
                if (!cv.own) {
                    cv.text('Dolny przycisk: ' + (previewPaused ? 'Wznow na zywo' : 'Zamroz klatke') + ' | Dotyk obrazu: zlap klatke', 498, btnY + 23, 15, t.dim, { align: 'center' });
                }

                // Right panel: Live telemetry for phone photo inspection
                const rx = 994;
                const rw = 590;
                G.panel(cv, t, rx, topY, rw, h, 'METRYKI NA ZYWO I UKLAD');

                const liveFps = (st.streamFps > 0 ? st.streamFps : (pMeta && pMeta.fps ? pMeta.fps : (isDemo ? 29.8 : 0)));
                const resStr = srcW > 0 ? (srcW + 'x' + srcH) : '--';

                // Card 1: Resolution & FPS
                cv.roundRect(rx + 20, topY + 48, rw - 40, 72, 8, withAlpha('#ffffff', 0.04));
                cv.strokeRoundRect(rx + 20, topY + 48, rw - 40, 72, 8, 1.5, withAlpha(GO, 0.55));
                cv.text('ROZDZIELCZOSC KLATKI I FPS', rx + 36, topY + 72, 14, t.dim, { font: 'bold' });
                cv.text(resStr + ' @ ' + liveFps.toFixed(1) + ' fps', rx + 36, topY + 108, 28, GO, { font: 'num' });

                // Card 2: AVB + MSDK + ECU (with separate ICAM2Proxy / XView3D link details)
                const avbCol = st.daemonConnected ? (st.avbUp ? GO : WARN) : (isDemo ? M_CYAN : CRIT);
                const avbState = st.daemonConnected ? (st.avbUp ? 'OK' : 'BRAK') : (isDemo ? 'DEMO' : 'OFF');
                const msdkCol = st.daemonConnected ? (st.msdkUp ? GO : WARN) : (isDemo ? M_CYAN : CRIT);
                const msdkState = st.daemonConnected ? (st.msdkUp ? 'OK' : 'BRAK') : (isDemo ? 'DEMO' : 'OFF');
                const icamCol = st.icamStatus.icamLink === 'ok' ? GO : WARN;
                const xvCol = st.icamStatus.xvLink === 'ok' ? GO : WARN;
                cv.roundRect(rx + 20, topY + 128, rw - 40, 122, 8, withAlpha('#ffffff', 0.04));
                cv.text('AVB: ' + avbState + ' (pkt ' + st.packets + ') | MSDK: ' + msdkState + ' (' + st.decodedFrames + ' | P:' + st.frontFrames + ' T:' + st.rearFrames + ')',
                    rx + 36, topY + 153, 14, st.daemonConnected ? (st.avbUp && st.msdkUp ? GO : WARN) : avbCol, { font: 'bold' });
                cv.text('ECU: ' + st.icamStatus.state + ' (' + st.icamStatus.ecu + ', p' + st.icamStatus.perspective + ', ' + Math.round(speed) + ' km/h)',
                    rx + 36, topY + 178, 14, t.text);
                cv.text('ICAM2Proxy: ' + String(st.icamStatus.icamErr || st.icamStatus.icamLink || '-').slice(0, 44),
                    rx + 36, topY + 204, 14, icamCol);
                cv.text('XView3D:    ' + String(st.icamStatus.xvErr || st.icamStatus.xvLink || '-').slice(0, 44),
                    rx + 36, topY + 229, 14, xvCol);

                // Card 3: SEI tags & hex
                const perspKeys = Object.keys(st.perspCounts || {});
                const perspMapStr = perspKeys.length
                    ? perspKeys.map((k) => 'p' + k + ':' + st.perspCounts[k]).join(' ')
                    : (pMeta && pMeta.persp >= 0 ? ('p' + pMeta.persp) : 'brak');
                const seiApp = pMeta && pMeta.app >= 0 ? pMeta.app : st.lastApp;
                const seiPersp = pMeta && pMeta.persp >= 0 ? pMeta.persp : st.lastPersp;
                const seiHex = (pMeta && pMeta.sei) || st.lastSeiHex || '';

                cv.roundRect(rx + 20, topY + 258, rw - 40, 94, 8, withAlpha('#ffffff', 0.04));
                cv.text('SEI app=' + seiApp + ' m=' + (st.lastMode != null ? st.lastMode : -1) + ' persp=' + seiPersp + ' | ' + perspMapStr.slice(0, 22), rx + 36, topY + 283, 15, M_CYAN, { font: 'bold' });
                cv.text('SEI(1/2): ' + (seiHex ? seiHex.slice(0, 44) : '--'), rx + 36, topY + 311, 14, t.text);
                cv.text('SEI(2/2): ' + (seiHex.length > 44 ? seiHex.slice(44, 88) : (st.lastError ? st.lastError.slice(0, 44) : '--')), rx + 36, topY + 337, 14, st.lastError && !seiHex ? WARN : t.dim);

                // Card 4: Auto analysis of front_rear layout
                const splitRatio = (pMeta && pMeta.splitRatio) || st.previewSplitRatio || 1.0;
                let verdict = 'OCZEKIWANIE NA ANALIZE UKLADU...';
                let verdictSub = 'Przelaczaj tryb P+T / Przod / Tyl i obserwuj obraz.';
                let verdictCol = M_CYAN;

                if (srcW > 0 && srcH > 0) {
                    if (perspKeys.length >= 2) {
                        verdict = 'NAPRZEMIENNE KLATKI (' + perspKeys.join('/') + ')';
                        verdictSub = 'Rozne perspektywy w SEI | ' + resStr + ' | split=' + splitRatio.toFixed(1);
                        verdictCol = GO;
                    } else if (srcW >= srcH * 2 && splitRatio >= 2.2) {
                        verdict = 'PRAWDOP. PODZIAL 2x POLOWKI (L+P)';
                        verdictSub = 'Wyrazny szew w 50% obrazu (x' + splitRatio.toFixed(1) + ') dla ' + resStr;
                        verdictCol = WARN;
                    } else if (srcW >= srcH * 2) {
                        verdict = 'PELNY KADR 8:3 (' + resStr + ')';
                        verdictSub = 'Brak ostrego szwu w 50% (split=' + splitRatio.toFixed(1) + ')';
                        verdictCol = GO;
                    } else {
                        verdict = 'POJEDYNCZY KADR 4:3 (' + resStr + ')';
                        verdictSub = 'Perspektywa ' + seiPersp + ' | tryb ' + camMode;
                        verdictCol = M_CYAN;
                    }
                }
                cv.roundRect(rx + 20, topY + 360, rw - 40, 84, 8, withAlpha(verdictCol, 0.14));
                cv.strokeRoundRect(rx + 20, topY + 360, rw - 40, 84, 8, 1.5, verdictCol);
                cv.text('ANALIZA UKLADU (' + camMode + '):', rx + 36, topY + 385, 14, t.dim, { font: 'bold' });
                cv.text(verdict, rx + 36, topY + 412, 18, verdictCol, { font: 'bold' });
                cv.text(verdictSub.slice(0, 56), rx + 36, topY + 436, 14, t.text);
            }

            function renderTab2_History(cv, t) {
                const topY = 48;
                const h = 456;
                G.panel(cv, t, 16, topY, W - 32, h, 'HISTORIA OSTATNICH WYKRYC (MAX 30)');

                const rows = svc.state.history.slice(0, 7);
                if (!rows.length) {
                    cv.text('Brak zapisanych wykryc w historii.', W / 2, topY + 230, 26, t.dim, { align: 'center' });
                    return;
                }

                cv.text('CZAS', 44, topY + 76, 17, t.dim, { font: 'bold' });
                cv.text('TABLICA', 170, topY + 76, 17, t.dim, { font: 'bold' });
                cv.text('POJAZD', 370, topY + 76, 17, t.dim, { font: 'bold' });
                cv.text('KOLOR / REJON', 760, topY + 76, 17, t.dim, { font: 'bold' });
                cv.text('KAMERA', 1200, topY + 76, 17, t.dim, { font: 'bold' });
                cv.text('TRYB', 1390, topY + 76, 17, t.dim, { font: 'bold' });

                rows.forEach((r, idx) => {
                    const y = topY + 92 + idx * 50;
                    cv.roundRect(36, y, W - 72, 42, 6, withAlpha('#ffffff', idx === 0 ? 0.09 : 0.04));
                    cv.text(fmtTime(r.at), 48, y + 28, 20, t.dim, { font: 'num' });
                    cv.text(r.plate, 170, y + 28, 22, idx === 0 ? CRIT : '#ffffff', { font: 'bold' });
                    cv.text((((r.brand || '') + ' ' + (r.model || '')).trim() || 'Pojazd z bazy').slice(0, 24), 370, y + 28, 20, t.text);
                    cv.text(((r.color || '-') + ' | ' + (r.county || r.province || '-')).slice(0, 28), 760, y + 28, 19, t.dim);
                    cv.text(r.camera === 'rear' ? 'TYL' : 'PRZOD', 1200, y + 28, 19, M_CYAN, { font: 'bold' });
                    cv.text(r.matchType || 'exact', 1390, y + 28, 18, GO);
                });
            }

            function renderTab3_Database(cv, t) {
                const topY = 48;
                const h = 456;
                const st = svc.state;
                G.panel(cv, t, 16, topY, 770, h, 'BAZA TABLIC REJESTRACYJNYCH (OFFLINE)');

                cv.text('LICZBA AKTYWNYCH POJAZDOW:', 40, topY + 90, 19, t.dim, { font: 'bold' });
                cv.text(String(svc.db.count), 40, topY + 150, 56, GO, { font: 'num' });
                cv.text('Zrodlo: ' + st.dbSource, 40, topY + 195, 21, t.text);
                cv.text('Ostatnia aktualizacja: ' + st.dbSyncedAt, 40, topY + 230, 20, t.dim);
                cv.text('Suma kontrolna SHA-256: ' + st.dbSha, 40, topY + 265, 19, t.dim);
                cv.text('Format: lokalny plik plates.tsv lub wbudowany seed.pack.', 40, topY + 320, 19, M_CYAN);
                cv.text('Etap 4 doda opcjonalne pobieranie wlasnego pliku URL po Wi-Fi.', 40, topY + 355, 18, t.dim);

                G.panel(cv, t, 810, topY, 774, h, 'USTAWIENIA DETEKCJI I ALERTOW');
                const camMode = settings.get('cameraMode') || 'front_rear';
                const camTxt = camMode === 'front_only' ? 'Tylko Przod (1280x480)' : (camMode === 'rear_only' ? 'Tylko Tyl (1280x480)' : 'Przod + Tyl (persp 5)');
                const items = [
                    ['Tryb kamer', camTxt],
                    ['Dopasowanie OCR', (settings.get('matchMode') || 'fuzzy') === 'fuzzy' ? 'Fuzzy (0/O, 1/I, 8/B)' : 'Tylko dokladne'],
                    ['Potwierdzenie', (settings.get('confirmFrames') || 2) + ' klatki'],
                    ['Cooldown alertu', (settings.get('cooldownSec') || 90) + ' s'],
                    ['Alert dzwiekowy', settings.get('soundAlert') !== false ? 'WLACZONY' : 'WYLACZONY'],
                    ['Nakladka overlay', settings.get('overlayAlert') !== false ? 'WLACZONA' : 'WYLACZONA']
                ];
                items.forEach((it, idx) => {
                    const y = topY + 80 + idx * 54;
                    cv.roundRect(834, y, 726, 44, 6, withAlpha('#ffffff', 0.04));
                    cv.text(it[0], 852, y + 29, 20, t.dim);
                    cv.text(it[1], 1542, y + 29, 20, t.text, { align: 'right', font: 'bold' });
                });
                cv.text('Zmiana opcji przez przycisk "Ustawienia" na dolnym pasku.', 834, topY + 425, 18, t.dim);
            }

            async function render() {
                if (fatalError) {
                    const cv = ctx.canvas(W, H);
                    drawCrashScreen(cv, ctx.theme(), fatalError, fatalStage);
                    return ui.image('MAIN_GFX', cv);
                }
                try {
                    const t = ctx.theme();
                    const cv = ctx.canvas(W, H).clear(t.bg);
                    const d = car.data();
                    const hasRealContext = svc.state.daemonConnected || svc.state.daemonBinExists || svc.state.daemonSockExists ||
                        svc.state.icamStatus.icamLink === 'ok' || svc.state.icamStatus.xvLink === 'ok';
                    const isDemo = settings.get('demo') === 'on' ||
                        (settings.get('demo') === 'auto' && d.demo && !car.carPresent() && !hasRealContext);
                    const speed = G.isNum(d.speed) ? d.speed : (isDemo ? 54 : 0);

                    if (isDemo && !svc.state.daemonConnected && Date.now() - lastDemoTick > 4500) {
                        lastDemoTick = Date.now();
                        const keys = Array.from(svc.db.byPlate.keys());
                        const pick = keys.length
                            ? keys[Math.floor(lastDemoTick / 4500) % keys.length]
                            : 'WA4821K';
                        svc.processOcrReading(pick, 'front', speed);
                    }

                    refreshPreviewIfNeeded(isDemo);

                    const badges = [];
                    if (isDemo) badges.push({ text: 'DEMO', color: 'accent' });
                    if (svc.state.daemonConnected) badges.push({ text: svc.state.packets > 0 ? 'AVB LIVE' : 'DAEMON OK', color: svc.state.packets > 0 ? GO : M_CYAN });
                    badges.push({ text: svc.db.count + ' AUT', color: GO });
                    if (svc.state.activeAlert && Date.now() < svc.state.activeAlertUntil) {
                        badges.push({ text: 'ALERT: ' + svc.state.activeAlert.plate, color: CRIT });
                    }

                    updateBarButtons();
                    G.frame(cv, t, TABS, activeTab, badges);
                    if (activeTab === 0) renderTab1_Monitor(cv, t, isDemo, speed);
                    else if (activeTab === 1) renderTab_Preview(cv, t, isDemo, speed);
                    else if (activeTab === 2) renderTab2_History(cv, t);
                    else renderTab3_Database(cv, t);

                    return ui.image('MAIN_GFX', cv);
                } catch (renderErr) {
                    fatalError = renderErr;
                    fatalStage = 'PETLA RENDEROWANIA (RENDER LOOP)';
                    log.error('FATAL RENDER ERROR: ' + (renderErr && renderErr.stack || renderErr));
                    const cv = ctx.canvas(W, H);
                    drawCrashScreen(cv, ctx.theme(), fatalError, fatalStage);
                    return ui.image('MAIN_GFX', cv);
                }
            }

            ctx.loop('MAIN', 6, render);
            updateBarButtons();
            render().then(() => log.info('Plate Guard first frame rendered')).catch((e) => {
                fatalError = e;
                fatalStage = 'FIRST RENDER';
                log.error('first render error', e);
            });
        } catch (startErr) {
            fatalError = startErr;
            fatalStage = 'INICJALIZACJA (STARTUP)';
            log.error('FATAL STARTUP CRASH: ' + (startErr && startErr.stack || startErr));
            const emergencyRender = () => {
                const cv = ctx.canvas(W, H);
                drawCrashScreen(cv, ctx.theme(), fatalError, fatalStage);
                return ui.image('MAIN_GFX', cv);
            };
            ctx.loop('MAIN', 2, emergencyRender);
            emergencyRender().catch((e) => log.error('emergency render error: ' + e));
        }
    }
});
