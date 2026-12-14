'use strict';
/**
 * Polite ICAM2Proxy + XView3D camera controller for BMW iDrive 7 (MGU).
 *
 * - Delays initial connection until UI & TASU IPC settle.
 * - Reads current ECU state before every request.
 * - Immediately yields (releases/pauses) whenever factory parking, reversing,
 *   wide-view, 360 surround, or crash recording views are active.
 * - Falls back to XView3D.changePerspective (DR_ACTIVE/MOSAIK/7) if ICAM2Proxy
 *   leaves the ECU at OFF after repeated tries.
 *
 * Compatible with Node 8 (MGU) and JavaScriptCore (unit tests).
 */

var VIEWS = {
    front_rear: 5,
    front_only: 1,
    rear_only: 2
};

var CAM_WIRE = {
    CLIENT_INDIRECT: 1,
    OFF: 0,
    DR_STANDBY: 50,
    DR_ACTIVE: 51,
    MODE_MOSAIK: 50
};

var XV_APP = {
    OFF: 0, TOPREARVIEW: 1, SIDEVIEW: 2, RFK: 3, OFFROAD: 20,
    DR_STANDBY: 50, DR_ACTIVE: 51, DR_CRASH: 52, REMOTE360: 60, SIGNAL_UNFILLED: 255
};

var XV_MODE = {
    AUTOMATIC_CAMERA: 0, FIXED_CAMERA: 1, MODE_MOSAIK: 50, SIGNAL_UNFILLED: 255
};

function isObj(s) {
    return !!(s && typeof s === 'object');
}

function isNotReady(s) {
    if (!isObj(s)) return true;
    return /^(SIGNAL_UNFILLED|255)$/.test(String(s.application)) || Number(s.perspective) === 255;
}

function isFactoryView(s) {
    if (!isObj(s)) return false;
    return /^(TOPREARVIEW|SIDEVIEW|RFK|OFFROAD|REMOTE360|DR_CRASH|1|2|3|20|52|60)$/.test(String(s.application));
}

function isOff(s) {
    return isObj(s) && /^(OFF|0)$/.test(String(s.application));
}

function isDrActive(s) {
    return isObj(s) && /^(DR_ACTIVE|DR_STANDBY|51|50)$/.test(String(s.application));
}

function formatCamState(s) {
    if (!isObj(s)) return String(s || '-');
    return String(s.application) + '/' + String(s.mode) + '/' + String(s.perspective);
}

function wireVal(v, map) {
    return /^\d+$/.test(String(v)) ? Number(v) : map[v];
}

function CameraController(opts) {
    opts = opts || {};
    this.log = opts.log || function () {};
    this.someipBuilders = opts.someipBuilders || null;
    this.setTimer = opts.setTimer || function (fn, ms) { return setTimeout(fn, ms); };
    this.clearTimer = opts.clearTimer || function (t) { clearTimeout(t); };
    this.now = opts.now || function () { return Date.now(); };
    this.onChange = opts.onChange || function () {};

    this.mode = opts.cameraMode || 'front_rear';
    this.enabled = opts.enabled !== false;
    this.px = { icam: null, xv: null };
    this.link = { icam: 'idle', xv: 'idle' };
    this.cookie = null;
    this.icamTries = 0;
    this.useXv = false;
    this.xvOwned = false;
    this.xvPrev = null;
    this.stateText = 'IDLE';
    this.ecuText = '-';
    this.pollTimer = null;
    this.stopped = false;
    this.busy = false;
    this.useWireNumbers = false;
}

CameraController.prototype.wantPerspective = function () {
    return VIEWS[this.mode] || 5;
};

CameraController.prototype.setMode = function (mode) {
    if (this.mode === mode) return;
    this.mode = mode;
    this.icamTries = 0;
    if (this.enabled && !this.stopped) this.tick();
};

CameraController.prototype.setEnabled = function (on) {
    var next = !!on;
    if (this.enabled === next) return;
    this.enabled = next;
    if (!next) {
        this.release();
    } else if (!this.stopped) {
        this.tick();
    }
};

CameraController.prototype.status = function () {
    return {
        state: this.stateText,
        ecu: this.ecuText,
        mode: this.mode,
        perspective: this.wantPerspective(),
        via: this.useXv ? 'XView3D' : 'ICAM2Proxy',
        icamLink: this.link.icam,
        xvLink: this.link.xv
    };
};

CameraController.prototype._notify = function () {
    try { this.onChange(this.status()); } catch (e) { /* ignore */ }
};

CameraController.prototype._connectProxy = function (key, iface) {
    var self = this;
    if (!self.someipBuilders || !self.someipBuilders.buildAndInitTypedProxy) {
        self.link[key] = 'no_sdk';
        return Promise.resolve(null);
    }
    self.link[key] = 'connecting';
    return Promise.resolve().then(function () {
        return self.someipBuilders.buildAndInitTypedProxy(iface, '1', 10000);
    }).then(function (p) {
        self.px[key] = p;
        self.link[key] = 'ok';
        self.log('cam_control: connected ' + iface);
        self._notify();
        return p;
    }, function (e) {
        self.link[key] = 'err';
        self.log('cam_control: ' + iface + ' unavailable: ' + String(e && e.message || e));
        self._notify();
        return null;
    });
};

CameraController.prototype.start = function () {
    var self = this;
    self.stopped = false;
    return Promise.all([
        self._connectProxy('icam', 'de.bmw.infotainment.video.cameraproxy.ICAM2Proxy'),
        self._connectProxy('xv', 'de.bmw.dass.XView3D')
    ]).then(function () {
        if (self.stopped) return null;
        return self.tick();
    });
};

CameraController.prototype._icamCall = function (method, args) {
    var p = this.px.icam;
    if (!p) return Promise.reject(new Error('ICAM2Proxy not connected'));
    if (typeof p[method] === 'function') return p[method](args);
    if (p._someIpProxy && typeof p._someIpProxy.callMethod === 'function') {
        return p._someIpProxy.callMethod(method, args, 10000);
    }
    return Promise.reject(new Error('ICAM2Proxy has no ' + method));
};

CameraController.prototype._readState = function () {
    var self = this;
    var readOne = function (p, prop) {
        if (!p || !p[prop] || typeof p[prop].getValue !== 'function') return Promise.resolve(null);
        return Promise.resolve().then(function () {
            return p[prop].getValue();
        }).catch(function () { return null; });
    };
    return Promise.all([
        readOne(self.px.xv, 'CurrentState'),
        readOne(self.px.icam, 'currentState')
    ]).then(function (res) {
        return res[0] || res[1] || null;
    });
};

CameraController.prototype._releaseIcam = function () {
    var self = this;
    if (self.cookie === null) return Promise.resolve();
    var c = self.cookie;
    self.cookie = null;
    return self._icamCall('clientDetach', { cookie: c }).catch(function () { /* ignore */ });
};

CameraController.prototype._releaseXv = function () {
    var self = this;
    if (!self.xvOwned || !self.px.xv) {
        self.xvOwned = false;
        return Promise.resolve();
    }
    var restore = self.xvPrev || { application: 'OFF', mode: 'FIXED_CAMERA', perspective: 0 };
    self.xvOwned = false;
    return self._xvRequest(restore).catch(function () { /* ignore */ });
};

CameraController.prototype._xvRequest = function (st) {
    var p = this.px.xv;
    if (!p) return Promise.reject(new Error('XView3D not connected'));
    var call = function (arg) {
        if (typeof p.changePerspective === 'function') return p.changePerspective(arg);
        if (p._someIpProxy && typeof p._someIpProxy.callMethod === 'function') {
            return p._someIpProxy.callMethod('changePerspective', arg, 10000);
        }
        return Promise.reject(new Error('XView3D has no changePerspective'));
    };
    var byNum = {
        xView3DState: {
            application: wireVal(st.application, XV_APP),
            mode: wireVal(st.mode, XV_MODE),
            perspective: Number(st.perspective) || 0
        }
    };
    if (this.useWireNumbers) return call(byNum);
    var self = this;
    return call({ xView3DState: st }).catch(function () {
        self.useWireNumbers = true;
        return call(byNum);
    });
};

CameraController.prototype._requestIcamView = function (view) {
    var self = this;
    var ensureAttach = self.cookie !== null
        ? Promise.resolve(self.cookie)
        : self._icamCall('clientAttach', { type: self.useWireNumbers ? CAM_WIRE.CLIENT_INDIRECT : 'CLIENT_INDIRECT' })
            .catch(function () {
                self.useWireNumbers = true;
                return self._icamCall('clientAttach', { type: CAM_WIRE.CLIENT_INDIRECT });
            })
            .then(function (r) {
                self.cookie = r && typeof r === 'object' ? r.cookie : r;
                return self.cookie;
            });

    return ensureAttach.then(function (cookie) {
        var reqName = { cookie: cookie, desiredState: { application: 'DR_ACTIVE', mode: 'MODE_MOSAIK', perspective: view } };
        var reqNum = { cookie: cookie, desiredState: { application: CAM_WIRE.DR_ACTIVE, mode: CAM_WIRE.MODE_MOSAIK, perspective: view } };
        return self._icamCall('changeState', self.useWireNumbers ? reqNum : reqName).catch(function () {
            self.useWireNumbers = true;
            return self._icamCall('changeState', reqNum);
        });
    });
};

CameraController.prototype._schedule = function (ms) {
    var self = this;
    if (self.pollTimer) self.clearTimer(self.pollTimer);
    if (self.stopped) return;
    self.pollTimer = self.setTimer(function () {
        self.pollTimer = null;
        self.tick();
    }, ms);
    if (self.pollTimer && self.pollTimer.unref) self.pollTimer.unref();
};

CameraController.prototype.tick = function () {
    var self = this;
    if (self.stopped || self.busy) return Promise.resolve();
    if (!self.enabled) {
        self.stateText = 'DISABLED';
        self._notify();
        return Promise.resolve();
    }
    if (!self.px.icam && !self.px.xv) {
        self.stateText = 'NO_CAMERA_SERVICE';
        self._notify();
        self._schedule(15000);
        return Promise.resolve();
    }

    self.busy = true;
    var want = self.wantPerspective();

    return self._readState().then(function (s) {
        self.ecuText = formatCamState(s);

        if (isNotReady(s)) {
            self.stateText = 'ECU_INIT';
            self._schedule(3000);
            return null;
        }

        if (isFactoryView(s)) {
            self.stateText = 'YIELDING_PARKING';
            return self._releaseIcam().then(function () {
                self.xvOwned = false;
                self._schedule(2000);
            });
        }

        // Check if requested perspective is already active
        var activePersp = isDrActive(s) ? Number(s.perspective) : -1;
        var okPersp = (want === 5 && (activePersp === 5 || activePersp === 6 || activePersp === 9 || activePersp === 10 || activePersp === 7))
            || (want === 1 && activePersp === 1)
            || (want === 2 && activePersp === 2)
            || (self.useXv && (activePersp === 7 || activePersp === 9 || activePersp === 10));

        if (okPersp) {
            self.stateText = 'ACTIVE';
            self.icamTries = 0;
            self._schedule(5000);
            return null;
        }

        // Not active yet -> request via ICAM2Proxy or fallback XView3D
        if (!self.useXv && self.px.icam) {
            if (isOff(s) && self.icamTries >= 3 && self.px.xv) {
                self.useXv = true;
                self.log('cam_control: ICAM2Proxy left ECU at OFF, switching to XView3D fallback');
            } else {
                self.icamTries++;
                self.stateText = 'REQUESTING_ICAM';
                return self._requestIcamView(want).then(function () {
                    self._schedule(3000);
                }, function (e) {
                    self.log('cam_control: ICAM request failed: ' + String(e && e.message || e));
                    self._schedule(5000);
                });
            }
        }

        if (self.useXv && self.px.xv && isOff(s)) {
            self.xvPrev = s;
            self.xvOwned = true;
            self.stateText = 'REQUESTING_XVIEW3D';
            return self._xvRequest({ application: 'DR_ACTIVE', mode: 'MODE_MOSAIK', perspective: 7 }).then(function () {
                self._schedule(3000);
            }, function () {
                self._schedule(5000);
            });
        }

        self.stateText = 'WAITING_ECU';
        self._schedule(5000);
        return null;
    }).then(function () {
        self.busy = false;
        self._notify();
    }, function () {
        self.busy = false;
        self._schedule(5000);
    });
};

CameraController.prototype.release = function () {
    var self = this;
    if (self.pollTimer) {
        self.clearTimer(self.pollTimer);
        self.pollTimer = null;
    }
    self.stateText = 'RELEASED';
    self._notify();
    return self._releaseIcam().then(function () {
        return self._releaseXv();
    });
};

CameraController.prototype.stop = function () {
    this.stopped = true;
    return this.release();
};

module.exports = {
    CameraController: CameraController,
    VIEWS: VIEWS,
    isFactoryView: isFactoryView,
    isNotReady: isNotReady,
    isOff: isOff,
    isDrActive: isDrActive
};
