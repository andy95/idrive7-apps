'use strict';
/**
 * ID7 OAP overlay audio alert route (CommandControl + MediaPlayer OapGenericOverlay).
 * Plays boosted BMW kling.wav (or bundled alert_chime.wav fallback) cleanly over radio/CarPlay.
 * Compatible with Node 8 (MGU) and JavaScriptCore (unit tests).
 */
var fs = require('fs');
var path = require('path');
var crypto = require('crypto');

var BMW_CHIME = '/usr/share/pal/sounds/bmw/kling.wav';
var FALLBACK_CHIME = path.join(__dirname, 'alert_chime.wav');

function delay(ms) {
    return new Promise(function (resolve) { setTimeout(resolve, ms); });
}

function boostWav(wav) {
    if (!Buffer.isBuffer(wav) || wav.length < 44) throw new Error('Invalid wav buffer');
    if (wav.toString('ascii', 0, 4) !== 'RIFF' || wav.toString('ascii', 8, 12) !== 'WAVE') {
        throw new Error('Unknown chime format');
    }
    var pcm = false;
    var i = 12;
    while (i + 8 <= wav.length) {
        var type = wav.toString('ascii', i, i + 4);
        var size = wav.readUInt32LE(i + 4);
        var start = i + 8;
        var end = start + size;
        if (end > wav.length) break;
        if (type === 'fmt ' && size >= 16) {
            pcm = (wav.readUInt16LE(start) === 1 && wav.readUInt16LE(start + 14) === 16);
        }
        if (type === 'data' && pcm && size % 2 === 0) {
            var copy = Buffer.from(wav);
            var peak = 1;
            var j;
            for (j = start; j < end; j += 2) {
                peak = Math.max(peak, Math.abs(copy.readInt16LE(j)));
            }
            var gain = Math.min(Math.pow(10, 1.5 / 20), 32767 / peak);
            for (j = start; j < end; j += 2) {
                copy.writeInt16LE(Math.round(copy.readInt16LE(j) * gain), j);
            }
            return copy;
        }
        i = end + (size % 2);
    }
    throw new Error('Unsupported chime samples');
}

function createAudioAlerter(opts) {
    opts = opts || {};
    var log = opts.log || function () {};
    var getSomeipBuilders = opts.getSomeipBuilders || function () { return null; };
    var getSharedDir = opts.getSharedDir || null;
    var lastAt = 0;
    var inFlight = false;
    var cooldownMs = Number(opts.cooldownMs) || 3500;

    function playViaOverlay(filePath) {
        var builders = getSomeipBuilders();
        if (!builders || typeof builders.buildAndInitTypedProxy !== 'function') {
            return Promise.resolve({ ok: false, reason: 'no_someip_builders' });
        }
        var route = null;
        var player = null;
        var connId = null;

        return builders.buildAndInitTypedProxy('org.genivi.am.commandinterface.CommandControl', '1', 5000)
            .then(function (r) {
                route = r;
                return builders.buildAndInitTypedProxy('de.bmw.infotainment.entertainment.mediaplayer.MediaPlayer', 'OapGenericOverlay', 5000);
            })
            .then(function (p) {
                player = p;
                return route.connect({ sourceID: 1048, sinkID: 1024 });
            })
            .then(function (res) {
                if (!res || res.amError !== 'E_OK' || typeof res.mainConnectionID !== 'number') {
                    throw new Error('Notification audio route unavailable');
                }
                connId = res.mainConnectionID;
                return delay(220).then(function () {
                    return player.playFile({ path: filePath, languageCode: 7695972 });
                });
            })
            .then(function (playback) {
                if (!playback || playback.EntError !== 'OK') {
                    throw new Error('playFile error: ' + String(playback && playback.EntError));
                }
                return delay(1350).then(function () { return { ok: true }; });
            })
            .then(function (out) {
                var cleanup = connId !== null && route
                    ? route.disconnect({ mainConnectionID: connId }).catch(function () {})
                    : Promise.resolve();
                return cleanup.then(function () { return out; });
            }, function (err) {
                var cleanup = connId !== null && route
                    ? route.disconnect({ mainConnectionID: connId }).catch(function () {})
                    : Promise.resolve();
                return cleanup.then(function () { throw err; });
            })
            .then(function (out) {
                return Promise.all([route, player].filter(Boolean).map(function (px) {
                    return px.shutdown ? px.shutdown().catch(function () {}) : Promise.resolve();
                })).then(function () { return out; });
            }, function (err) {
                return Promise.all([route, player].filter(Boolean).map(function (px) {
                    return px.shutdown ? px.shutdown().catch(function () {}) : Promise.resolve();
                })).then(function () {
                    log('audio alert failed: ' + String(err && err.message || err));
                    return { ok: false, reason: String(err && err.message || err) };
                });
            });
    }

    function play() {
        var now = Date.now();
        if (inFlight || (now - lastAt < cooldownMs)) {
            return Promise.resolve({ ok: false, skipped: true });
        }
        inFlight = true;
        lastAt = now;

        var tempFile = null;
        var chosenFile = fs.existsSync(BMW_CHIME) ? BMW_CHIME : FALLBACK_CHIME;
        try {
            if (typeof getSharedDir === 'function') {
                var dir = getSharedDir();
                if (dir) {
                    try { fs.mkdirSync(dir, 493); } catch (e) { if (e.code !== 'EEXIST') throw e; }
                    var raw = fs.existsSync(BMW_CHIME) ? fs.readFileSync(BMW_CHIME) : fs.readFileSync(FALLBACK_CHIME);
                    var boosted = boostWav(raw);
                    tempFile = path.join(dir, 'pg-alert-' + crypto.randomBytes(6).toString('hex') + '.wav');
                    var fd = fs.openSync(tempFile, 'wx', 420);
                    try {
                        fs.writeFileSync(fd, boosted);
                        fs.fchmodSync(fd, 420);
                        chosenFile = tempFile;
                    } finally {
                        fs.closeSync(fd);
                    }
                }
            }
        } catch (prepErr) {
            tempFile = null;
        }

        return playViaOverlay(chosenFile).then(function (res) {
            if (tempFile) { try { fs.unlinkSync(tempFile); } catch (ignore) {} }
            inFlight = false;
            return res;
        }, function (err) {
            if (tempFile) { try { fs.unlinkSync(tempFile); } catch (ignore) {} }
            inFlight = false;
            return { ok: false, reason: String(err && err.message || err) };
        });
    }

    return { play: play };
}

module.exports = {
    boostWav: boostWav,
    createAudioAlerter: createAudioAlerter,
    BMW_CHIME: BMW_CHIME,
    FALLBACK_CHIME: FALLBACK_CHIME
};
