'use strict';
/**
 * Power / Ignition / PWF state tracker for BMW iDrive 7 (MGU).
 *
 * Uses verified SOME/IP signals:
 * - de.bmw.infrastructure.VehicleCondition -> statusConditionVehicle
 *   (1=PARKEN_BN_NIO, 2=PARKEN_BN_IO, 3=STANDFUNKTIONEN, 5=WOHNEN,
 *    7=PRUEFEN_ANALYSE_DIAGNOSE, 8=FAHRBEREITSCHAFT_HERSTELLEN,
 *    10=FAHREN, 12=FAHRBEREITSCHAFT_BEENDEN)
 * - de.bmw.infotainment.lifecycle.lifecycle.Lifecycle -> powerStateDetailed
 * - de.bmw.infotainment.vehicle.Vehicle2 -> statusCarSpeed2 (km/h fallback)
 *
 * Compatible with Node 8 (MGU) and JavaScriptCore (unit tests).
 */

var CONDITIONS = {
    PARKEN_BN_NIO: 1,
    PARKEN_BN_IO: 2,
    STANDFUNKTIONEN_KUNDE_NICHT_IM_FZG: 3,
    WOHNEN: 5,
    PRUEFEN_ANALYSE_DIAGNOSE: 7,
    FAHRBEREITSCHAFT_HERSTELLEN: 8,
    FAHREN: 10,
    FAHRBEREITSCHAFT_BEENDEN: 12
};

var CONDITION_LABELS = {
    1: 'PARKEN_BN_NIO',
    2: 'PARKEN_BN_IO',
    3: 'STANDFUNKTIONEN',
    5: 'WOHNEN',
    7: 'DIAGNOSE',
    8: 'HERSTELLEN',
    10: 'FAHREN',
    12: 'BEENDEN'
};

var MANUAL_PREVIEW_TIMEOUT_MS = 180000; // 3 minutes stationary garage timeout
var FALLBACK_STOP_GRACE_MS = 15000;     // when VehicleCondition unavailable, keep active briefly at red lights
var MOVING_KMH = 3;

function parseConditionValue(raw) {
    if (raw && typeof raw === 'object' && raw.statusConditionVehicle !== undefined) {
        raw = raw.statusConditionVehicle;
    }
    if (typeof raw === 'number') {
        return (raw >= 1 && raw <= 12) ? raw : null;
    }
    if (typeof raw === 'string') {
        var trimmed = raw.trim();
        if (/^\d+$/.test(trimmed)) {
            var n = Number(trimmed);
            return (n >= 1 && n <= 12) ? n : null;
        }
        return CONDITIONS[trimmed] || null;
    }
    return null;
}

function parseSpeedKmh(raw) {
    if (raw && typeof raw === 'object' && raw.speedVehicleCentreOfGravity !== undefined) {
        raw = raw.speedVehicleCentreOfGravity;
    }
    if (typeof raw !== 'number' || !isFinite(raw) || raw === 65535 || raw < 0) return null;
    return raw * 0.015625;
}

function isLifecycleShutdown(raw) {
    if (raw == null) return false;
    var s = typeof raw === 'object' ? JSON.stringify(raw) : String(raw);
    return /SHUTDOWN|SLEEP|SUSPEND|POWER_DOWN|DEEP_SLEEP/i.test(s);
}

function PowerController(opts) {
    opts = opts || {};
    this.now = opts.now || function () { return Date.now(); };
    this.manualTimeoutMs = Number(opts.manualTimeoutMs) || MANUAL_PREVIEW_TIMEOUT_MS;
    this.fallbackStopGraceMs = Number(opts.fallbackStopGraceMs) || FALLBACK_STOP_GRACE_MS;

    this.condition = null;
    this.conditionAvailable = false;
    this.conditionAt = 0;

    this.lifecycleRaw = null;
    this.lifecycleShutdown = false;

    this.speedKmh = null;
    this.speedAt = 0;
    this.lastMovingAt = 0;

    this.bgScanEnabled = opts.bgScanEnabled !== false;
    this.uiVisible = !!opts.uiVisible;

    this.wasDrivingReady = false;
    this.manualUntil = 0;
    this.lastReason = 'init';
}

PowerController.prototype.setConditionAvailable = function (avail) {
    this.conditionAvailable = !!avail;
};

PowerController.prototype.updateCondition = function (raw) {
    var val = parseConditionValue(raw);
    if (val === null) return false;
    this.condition = val;
    this.conditionAvailable = true;
    this.conditionAt = this.now();
    // Exiting FAHREN/HERSTELLEN automatically clears any stale manual garage timer
    var nowDriving = (val === CONDITIONS.FAHREN || val === CONDITIONS.FAHRBEREITSCHAFT_HERSTELLEN);
    if (this.wasDrivingReady && !nowDriving && !(this.speedKmh !== null && this.speedKmh > MOVING_KMH)) {
        this.manualUntil = 0;
    }
    this.wasDrivingReady = nowDriving;
    return true;
};

PowerController.prototype.updateLifecycle = function (raw) {
    this.lifecycleRaw = raw;
    this.lifecycleShutdown = isLifecycleShutdown(raw);
    if (this.lifecycleShutdown) {
        this.manualUntil = 0;
    }
};

PowerController.prototype.updateSpeed = function (kmhOrSignal) {
    var kmh = (typeof kmhOrSignal === 'number') ? kmhOrSignal : parseSpeedKmh(kmhOrSignal);
    if (kmh === null || !isFinite(kmh)) return false;
    this.speedKmh = kmh;
    this.speedAt = this.now();
    if (kmh > MOVING_KMH) {
        this.lastMovingAt = this.speedAt;
        this.wasDrivingReady = true;
    }
    return true;
};

PowerController.prototype.setBgScan = function (on) {
    this.bgScanEnabled = !!on;
};

PowerController.prototype.setUiVisible = function (on) {
    this.uiVisible = !!on;
};

PowerController.prototype.startManualPreview = function () {
    var n = this.now();
    this.manualUntil = n + this.manualTimeoutMs;
    return this.manualUntil;
};

PowerController.prototype.stopManualPreview = function (reason) {
    this.manualUntil = 0;
    if (reason) this.lastReason = reason;
};

PowerController.prototype.evaluate = function () {
    var nowMs = this.now();
    var moving = this.speedKmh !== null && this.speedKmh > MOVING_KMH;

    if (this.lifecycleShutdown) {
        this.manualUntil = 0;
        this.lastReason = 'wylaczanie MGU';
        return {
            active: false,
            mode: 'STANDBY',
            reason: 'wylaczanie MGU',
            drivingReady: false,
            moving: moving,
            manualActive: false,
            manualRemainingSec: 0,
            condition: this.condition,
            conditionLabel: this.condition ? (CONDITION_LABELS[this.condition] || String(this.condition)) : 'BRAK',
            fallbackUsed: false
        };
    }

    var hasCondition = this.condition !== null;
    var drivingByCond = hasCondition &&
        (this.condition === CONDITIONS.FAHREN || this.condition === CONDITIONS.FAHRBEREITSCHAFT_HERSTELLEN);
    var fallbackActive = !hasCondition && !this.conditionAvailable && this.lastMovingAt > 0 &&
        (moving || (nowMs - this.lastMovingAt) < this.fallbackStopGraceMs);
    var drivingReady = drivingByCond || moving || fallbackActive;

    var manualRemainingMs = (!drivingReady && this.manualUntil > 0) ? (this.manualUntil - nowMs) : 0;
    if (!drivingReady && this.manualUntil > 0 && manualRemainingMs <= 0) {
        this.manualUntil = 0;
        this.lastReason = 'limit 3 min';
        manualRemainingMs = 0;
    }
    var manualActive = !drivingReady && manualRemainingMs > 0;

    var active = false;
    var reason = 'zaplon OFF';

    if (drivingReady) {
        if (!this.bgScanEnabled && !this.uiVisible && !manualActive) {
            active = false;
            reason = 'skan w tle wyl.';
        } else {
            active = true;
            if (this.condition === CONDITIONS.FAHRBEREITSCHAFT_HERSTELLEN) reason = 'rozruch PWF';
            else if (this.condition === CONDITIONS.FAHREN) reason = 'jazda (FAHREN)';
            else if (moving) reason = 'jazda (' + Math.round(this.speedKmh) + ' km/h)';
            else reason = 'podtrzymanie ruchu';
        }
    } else if (manualActive) {
        active = true;
        var remSec = Math.max(1, Math.ceil(manualRemainingMs / 1000));
        reason = 'garaz ' + remSec + 's';
    } else {
        active = false;
        if (this.lastReason === 'limit 3 min' && this.manualUntil === 0) {
            reason = 'limit 3 min';
        } else if (hasCondition) {
            if (this.condition === CONDITIONS.WOHNEN) reason = 'postoj (WOHNEN)';
            else if (this.condition === CONDITIONS.PRUEFEN_ANALYSE_DIAGNOSE) reason = 'zaplon diag';
            else if (this.condition === CONDITIONS.FAHRBEREITSCHAFT_BEENDEN) reason = 'zaplon OFF';
            else reason = 'zaplon OFF';
        } else {
            reason = this.conditionAvailable ? 'oczekiwanie na zaplon' : 'brak ruchu';
        }
    }

    if (active) {
        this.lastReason = reason;
    } else if (reason !== 'limit 3 min') {
        this.lastReason = reason;
    }

    return {
        active: active,
        mode: active ? 'ACTIVE' : 'STANDBY',
        reason: reason,
        drivingReady: drivingReady,
        moving: moving,
        manualActive: manualActive,
        manualRemainingSec: manualActive ? Math.max(1, Math.ceil(manualRemainingMs / 1000)) : 0,
        condition: this.condition,
        conditionLabel: this.condition ? (CONDITION_LABELS[this.condition] || String(this.condition)) : (this.conditionAvailable ? 'OCZEKUJE' : 'BRAK'),
        fallbackUsed: fallbackActive
    };
};

module.exports = {
    PowerController: PowerController,
    CONDITIONS: CONDITIONS,
    CONDITION_LABELS: CONDITION_LABELS,
    MANUAL_PREVIEW_TIMEOUT_MS: MANUAL_PREVIEW_TIMEOUT_MS,
    FALLBACK_STOP_GRACE_MS: FALLBACK_STOP_GRACE_MS,
    MOVING_KMH: MOVING_KMH,
    parseConditionValue: parseConditionValue,
    parseSpeedKmh: parseSpeedKmh,
    isLifecycleShutdown: isLifecycleShutdown
};
