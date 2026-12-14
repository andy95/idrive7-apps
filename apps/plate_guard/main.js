'use strict';
/**
 * Plate Guard - Offline skaner tablic rejestracyjnych (ALPR/OCR) z kamer przod/tyl
 * dla BMW iDrive 7 (MGU), porownujacy odczyty z lokalna baza nieoznakowany.pl.
 *
 * Etap 0: Szkielet aplikacji HMI (1600x520), autostart/background hook, lokalna baza
 * offline (seed.pack + dataDir/plates.tsv), silnik normalizacji/fuzzy matchingu,
 * historia wykryc i bezpieczny tryb demo.
 */
const fs = require('fs');
const net = require('net');
const path = require('path');
const mgu = require('./kit/mgu');
const G = require('./kit/gauges');
const { withAlpha } = require('./kit/canvas');
const Car = require('./kit/car');
const pack = require('./kit/pack');
const {
    PlateDatabase,
    ConfirmationTracker,
    normalizePlate,
    isValidPolishPlateFormat
} = require('./plate_matcher');

const W = 1600, H = 520;
const GO = '#2fd27a';
const WARN = '#f59e0b';
const CRIT = '#ef4444';
const BLUE = '#0066b1';
const M_CYAN = '#00a3e0';
const DAEMON_SOCK = '/run/plate-guard/ctl.sock';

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
        daemonStatus: 'Oczekuje na instalacje daemona AVB/OCR (Etap 1)',
        cameraState: 'STANDBY',
        frontFps: 0,
        rearFps: 0,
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
        // 1. Prefer user-updated TSV in persistent dataDir
        try {
            if (fs.existsSync(dbTsvFile)) {
                const count = db.loadTsv(fs.readFileSync(dbTsvFile, 'utf8'));
                if (count > 0) {
                    state.dbSource = 'lokalna (aktualizowana)';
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

        // 2. Fallback to bundled offline seed (seed.pack or seed/ folder)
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
    function connectDaemon() {
        if (daemonSock || !fs.existsSync(DAEMON_SOCK)) {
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
                state.daemonStatus = 'Polaczono z daemonem AVB/OCR';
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
                            state.cameraState = msg.cameraState || state.cameraState;
                            state.frontFps = Number(msg.frontFps) || 0;
                            state.rearFps = Number(msg.rearFps) || 0;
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

    function startDaemonsLater() {
        setTimeout(() => {
            connectDaemon();
            daemonTimer = setInterval(connectDaemon, 5000);
            if (daemonTimer.unref) daemonTimer.unref();
        }, 2000);
    }

    loadDatabase();
    loadHistory();
    settings.onChange((k) => {
        if (k === 'confirmFrames' || k === 'cooldownSec') syncTrackerSettings();
    });

    return {
        db,
        state,
        loadDatabase,
        processOcrReading,
        startDaemonsLater,
        triggerDemoAlert(speedKmh) {
            const samples = ['WA4821K', 'PO8042X', 'WPR5190A', 'WX1001T'];
            let chosen = samples[state.demoIndex % samples.length];
            state.demoIndex++;
            if (!db.lookup(chosen, { matchMode: 'exact' }) && db.count > 0) {
                const it = db.byPlate.keys().next();
                if (!it.done) chosen = it.value;
            }
            // Simulate fuzzy OCR read (e.g. 0 -> O) when fuzzy mode is enabled
            const ocrSim = (settings.get('matchMode') === 'fuzzy' && chosen.indexOf('0') >= 0)
                ? chosen.replace('0', 'O')
                : chosen;
            const cam = (settings.get('cameraMode') === 'front_only') ? 'front' : (state.demoIndex % 2 === 0 ? 'rear' : 'front');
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
            const TABS = ['MONITOR', 'HISTORIA', 'BAZA I OPCJE'];
            let activeTab = 0;
            let lastDemoTick = 0;

            function updateBarButtons() {
                if (activeTab === 0) ui.text('BTN_ACTION', 'Test alertu');
                else if (activeTab === 1) ui.text('BTN_ACTION', 'Wyczysc liste');
                else ui.text('BTN_ACTION', 'Przeladuj baze');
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
                    svc.triggerDemoAlert(speed);
                } else if (activeTab === 1) {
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

            function renderTab1_Monitor(cv, t, isDemo, speed) {
                const topY = 48;
                const leftW = 800;
                const h = 456;
                const st = svc.state;
                const camMode = settings.get('cameraMode') || 'front_rear';

                G.panel(cv, t, 16, topY, leftW, h, 'STATUS SKANOWANIA KAMER (OFFLINE ALPR)');

                const camLabel = camMode === 'front_only' ? 'TYLKO PRZOD (1280x480)' : 'PRZOD + TYL (640x480)';
                const daemonCol = st.daemonConnected ? GO : (isDemo ? M_CYAN : WARN);
                const daemonTxt = st.daemonConnected ? 'AKTYWNY (AVB + MSDK)' : (isDemo ? 'SYMULACJA DEMO (ETAP 0)' : 'BRAK DAEMONA (ETAP 1)');

                cv.roundRect(36, topY + 62, leftW - 40, 74, 8, withAlpha(daemonCol, 0.14));
                cv.strokeRoundRect(36, topY + 62, leftW - 40, 74, 8, 1.5, daemonCol);
                cv.text('SILNIK OCR:', 54, topY + 92, 18, t.dim, { font: 'bold' });
                cv.text(daemonTxt, 180, topY + 92, 22, daemonCol, { font: 'bold' });
                cv.text('TRYB: ' + camLabel + '   |   PREDKOSC: ' + Math.round(speed) + ' km/h', 54, topY + 122, 18, t.text);

                // Camera cards
                const cardW = (leftW - 56) / 2;
                const fFps = st.daemonConnected ? st.frontFps : (isDemo ? 3.0 : 0);
                const rFps = st.daemonConnected ? st.rearFps : (isDemo && camMode !== 'front_only' ? 3.0 : 0);
                const cams = [
                    { name: 'KAMERA PRZOD', active: fFps > 0, fps: fFps, res: camMode === 'front_only' ? '1280x480' : '640x480' },
                    { name: 'KAMERA TYL', active: camMode !== 'front_only' && rFps > 0, fps: rFps, res: camMode === 'front_only' ? 'WYLACZONA' : '640x480' }
                ];
                cams.forEach((c, idx) => {
                    const cx = 36 + idx * (cardW + 16);
                    const cy = topY + 152;
                    const col = c.active ? GO : t.dim;
                    cv.roundRect(cx, cy, cardW, 108, 8, withAlpha('#ffffff', 0.04));
                    cv.strokeRoundRect(cx, cy, cardW, 108, 8, 1.5, withAlpha(col, 0.6));
                    cv.text(c.name, cx + 18, cy + 32, 19, t.text, { font: 'bold' });
                    cv.text(c.active ? c.fps.toFixed(1) + ' fps' : 'STANDBY', cx + 18, cy + 72, 30, col, { font: 'num' });
                    cv.text(c.res, cx + cardW - 18, cy + 72, 18, t.dim, { align: 'right' });
                });

                // Last scanned plate box
                const scanY = topY + 278;
                cv.roundRect(36, scanY, leftW - 40, 158, 8, withAlpha('#ffffff', 0.04));
                cv.strokeRoundRect(36, scanY, leftW - 40, 158, 8, 1, withAlpha('#ffffff', 0.14));
                cv.text('OSTATNI ODCZYT OCR:', 54, scanY + 34, 18, t.dim, { font: 'bold' });
                cv.text(st.lastScannedPlate || '--', 54, scanY + 96, 54, M_CYAN, { font: 'num' });
                cv.text('KAMERA: ' + String(st.lastScannedCam || '-').toUpperCase(), 54, scanY + 136, 18, t.dim);
                cv.text('BAZA: ' + svc.db.count + ' POJAZDOW (' + st.dbSource + ')', leftW - 24, scanY + 136, 18, t.text, { align: 'right' });

                // Right panel: active alert or ready card
                const rx = 836;
                const rw = 748;
                G.panel(cv, t, rx, topY, rw, h, 'OSTATNI ALERT NIEOZNAKOWANY');

                const alert = st.activeAlert || st.history[0];
                const isFresh = alert && Date.now() < st.activeAlertUntil;
                if (alert) {
                    const acol = isFresh ? CRIT : WARN;
                    cv.roundRect(rx + 22, topY + 62, rw - 44, 240, 10, withAlpha(acol, isFresh ? 0.22 : 0.10));
                    cv.strokeRoundRect(rx + 22, topY + 62, rw - 44, 240, 10, 2.5, acol);

                    cv.text(isFresh ? 'WYKRYTO NIEOZNAKOWANY RADIOWOZ!' : 'OSTATNIE ZDARZENIE (' + fmtTime(alert.at) + ')', rx + 42, topY + 98, 22, acol, { font: 'bold' });
                    cv.text(alert.plate, rx + 42, topY + 168, 62, '#ffffff', { font: 'num' });
                    cv.text((alert.brand + ' ' + alert.model).trim() || 'Nieznany model', rx + 42, topY + 216, 28, t.text, { font: 'bold' });
                    cv.text('Kolor: ' + (alert.color || '-') + '  |  Rejon: ' + (alert.county || alert.province || '-'), rx + 42, topY + 252, 20, t.dim);
                    cv.text('Kamera: ' + (alert.camera === 'rear' ? 'TYL' : 'PRZOD') + '  |  Dopasowanie: ' + alert.matchType + ' (' + Math.round((alert.score || 1) * 100) + '%)', rx + 42, topY + 284, 18, M_CYAN);
                } else {
                    cv.roundRect(rx + 22, topY + 62, rw - 44, 240, 10, withAlpha(GO, 0.10));
                    cv.strokeRoundRect(rx + 22, topY + 62, rw - 44, 240, 10, 1.5, withAlpha(GO, 0.5));
                    cv.text('BRAK WYKRYC W TEJ SESJI', rx + rw / 2, topY + 150, 30, GO, { align: 'center', font: 'bold' });
                    cv.text('Nacisnij dolny przycisk "Test alertu", aby przetestowac baze i UI', rx + rw / 2, topY + 196, 19, t.dim, { align: 'center' });
                }

                cv.text('REGULY OCHRONY:', rx + 24, topY + 338, 18, t.dim, { font: 'bold' });
                cv.text('• Potwierdzenie: min. ' + (settings.get('confirmFrames') || 2) + ' klatki | Cooldown: ' + (settings.get('cooldownSec') || 90) + ' s', rx + 24, topY + 370, 19, t.text);
                cv.text('• Tryb OCR: ' + ((settings.get('matchMode') || 'fuzzy') === 'fuzzy' ? 'Fuzzy (0/O, 1/I, 8/B, 2/Z, 5/S)' : 'Tylko dokladne'), rx + 24, topY + 402, 19, t.text);
                cv.text('• Autostart: ' + (settings.get('bgScan') !== false ? 'WLACZONY' : 'WYLACZONY') + '  |  Audio: ' + (settings.get('soundAlert') !== false ? 'TAK' : 'NIE'), rx + 24, topY + 434, 19, t.text);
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
                    cv.text(((r.brand || '') + ' ' + (r.model || '')).trim().slice(0, 24), 370, y + 28, 20, t.text);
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
                const items = [
                    ['Tryb kamer', (settings.get('cameraMode') || 'front_rear') === 'front_only' ? 'Tylko Przod (1280x480)' : 'Przod + Tyl (640x480)'],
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
                    const isDemo = settings.get('demo') === 'on' || (settings.get('demo') === 'auto' && d.demo && !car.carPresent());
                    const speed = G.isNum(d.speed) ? d.speed : (isDemo ? 54 : 0);

                    if (isDemo && Date.now() - lastDemoTick > 4500) {
                        lastDemoTick = Date.now();
                        const demoReads = ['KR7A219', 'WA99412', 'SG4097X', 'PO312XY'];
                        const pick = demoReads[Math.floor(lastDemoTick / 4500) % demoReads.length];
                        svc.processOcrReading(pick, 'front', speed);
                    }

                    const badges = [];
                    if (isDemo) badges.push({ text: 'DEMO', color: 'accent' });
                    badges.push({ text: svc.db.count + ' AUT', color: GO });
                    if (svc.state.activeAlert && Date.now() < svc.state.activeAlertUntil) {
                        badges.push({ text: 'ALERT: ' + svc.state.activeAlert.plate, color: CRIT });
                    }

                    G.frame(cv, t, TABS, activeTab, badges);
                    if (activeTab === 0) renderTab1_Monitor(cv, t, isDemo, speed);
                    else if (activeTab === 1) renderTab2_History(cv, t);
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
