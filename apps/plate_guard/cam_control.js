'use strict';
/**
 * Polite ICAM2Proxy + XView3D camera controller for BMW iDrive 7 (MGU).
 *
 * - Connects sequentially in separate event-loop ticks (avoiding native someip futex deadlocks).
 * - Tries oap-sdk someipBuilders first and falls back to native signals.proxy (someip.buildProxy).
 * - Automatically retries missing services if camera ECUs finish booting after the app starts.
 * - Immediately yields whenever factory parking, reversing, wide-view, 360 surround,
 *   or crash recording views are active.
 * - Reports separate connection status and error reason for ICAM2Proxy and XView3D.
 *
 * Compatible with Node 8 (MGU) and JavaScriptCore (unit tests).
 */

var VIEWS = {
    front_rear: 5,
    front_only: 1,
    rear_only: 2,
    all_cams: 7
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

function shortErr(e) {
    var msg = String(e && e.message ? e.message : (e || 'error'));
    if (/waitUntilAvailable\(.*timed out/i.test(msg)) return 'not offered (timeout)';
    if (/no SOME\/IP config/i.test(msg)) return 'no SOME/IP config';
    return msg.replace(/\s+/g, ' ').slice(0, 72);
}

function nextTickPromise(fn) {
    return new Promise(function (resolve, reject) {
        var run = function () {
            try {
                Promise.resolve(fn()).then(resolve, reject);
            } catch (err) {
                reject(err);
            }
        };
        if (typeof setImmediate === 'function') setImmediate(run);
        else setTimeout(run, 0);
    });
}

function CameraController(opts) {
    opts = opts || {};
    this.log = opts.log || function () {};
    this.someipBuilders = opts.someipBuilders || null;
    this.signalsProxy = typeof opts.signalsProxy === 'function' ? opts.signalsProxy : null;
    this.sdkError = opts.sdkError || '';
    this.setTimer = opts.setTimer || function (fn, ms) { return setTimeout(fn, ms); };
    this.clearTimer = opts.clearTimer || function (t) { clearTimeout(t); };
    this.now = opts.now || function () { return Date.now(); };
    this.onChange = opts.onChange || function () {};

    this.mode = opts.cameraMode || 'front_rear';
    this.enabled = opts.enabled !== false;
    this.px = { icam: null, xv: null, cam: null };
    this.link = { icam: 'idle', xv: 'idle', cam: 'idle' };
    this.linkErr = { icam: 'init', xv: 'init', cam: 'init' };
    this.cookie = null;
    this.icamTries = 0;
    this.xvTries = 0;
    this.useXv = false;
    this.xvOwned = false;
    this.xvPrev = null;
    this.stateText = 'IDLE';
    this.ecuText = '-';
    this.pollTimer = null;
    this.stopped = false;
    this.busy = false;
    this.connecting = false;
    this.lastConnectAt = 0;
    this.useWireNumbers = false;
    this.cycleIntervalMs = Number(opts.cycleIntervalMs) || 2100;
    this.settleMs = Number(opts.settleMs) || 350;
    this.cycleCam = this.mode === 'rear_only' ? 'rear' : 'front';
    this.activeCam = this.mode === 'rear_only' ? 'rear' : (this.mode === 'all_cams' ? 'all' : 'front');
    this.lastSwitchAt = 0;
    this.dwellStartAt = 0;
    this.switchPending = false;
    this.cycleCount = 0;
}

CameraController.prototype.setCycleIntervalMs = function (ms) {
    var clamped = Math.max(2100, Math.min(6000, Math.round(Number(ms) || 2100)));
    this.cycleIntervalMs = clamped;
};

CameraController.prototype.wantPerspective = function () {
    if (this.mode === 'front_only') return VIEWS.front_only;
    if (this.mode === 'rear_only') return VIEWS.rear_only;
    if (this.mode === 'all_cams') return VIEWS.all_cams;
    if (this.mode === 'front_rear') return this.cycleCam === 'rear' ? VIEWS.rear_only : VIEWS.front_only;
    return VIEWS[this.mode] || VIEWS.front_only;
};

CameraController.prototype.wantCamera = function () {
    if (this.mode === 'front_only') return 'front';
    if (this.mode === 'rear_only') return 'rear';
    if (this.mode === 'all_cams') return 'all';
    return this.cycleCam === 'rear' ? 'rear' : 'front';
};

CameraController.prototype.setMode = function (mode) {
    if (this.mode === mode) return;
    this.mode = mode;
    this.icamTries = 0;
    this.xvTries = 0;
    this.cycleCam = mode === 'rear_only' ? 'rear' : 'front';
    this.activeCam = this.wantCamera();
    this.lastSwitchAt = 0;
    this.dwellStartAt = 0;
    this.switchPending = true;
    this._notify();
    if (this.enabled && !this.stopped) this.tick();
};

CameraController.prototype.setEnabled = function (on) {
    var next = !!on;
    if (this.enabled === next) return Promise.resolve();
    this.enabled = next;
    if (!next) {
        return this.release();
    } else if (!this.stopped) {
        return this.tick();
    }
    return Promise.resolve();
};

CameraController.prototype.status = function () {
    return {
        state: this.stateText,
        ecu: this.ecuText,
        mode: this.mode,
        activeCam: this.activeCam,
        switchPending: !!this.switchPending,
        cycleCount: this.cycleCount,
        perspective: this.wantPerspective(),
        via: this.useXv ? 'XView3D' : 'ICAM2Proxy',
        icamLink: this.link.icam,
        xvLink: this.link.xv,
        icamErr: this.linkErr.icam,
        xvErr: this.linkErr.xv
    };
};

CameraController.prototype._notify = function () {
    try { this.onChange(this.status()); } catch (e) { /* ignore */ }
};

CameraController.prototype._connectOne = function (key, iface) {
    var self = this;
    if (self.px[key]) return Promise.resolve(self.px[key]);

    var hasSdk = !!(self.someipBuilders && typeof self.someipBuilders.buildAndInitTypedProxy === 'function');
    var hasNative = !!self.signalsProxy;

    if (!hasSdk && !hasNative) {
        self.link[key] = 'no_sdk';
        self.linkErr[key] = self.sdkError ? ('no_sdk: ' + self.sdkError) : 'no_sdk (oap-sdk/someip unavailable)';
        self._notify();
        return Promise.resolve(null);
    }

    self.link[key] = 'connecting';
    self.linkErr[key] = 'connecting...';

    var trySdk = function () {
        return nextTickPromise(function () {
            return self.someipBuilders.buildAndInitTypedProxy(iface, '1', 10000);
        }).then(function (p) {
            self.px[key] = p;
            self.link[key] = 'ok';
            self.linkErr[key] = 'ok (sdk)';
            self.log('cam_control: connected ' + iface + ' via oap-sdk');
            self._notify();
            return p;
        });
    };

    var tryNative = function (sdkErrMsg) {
        return nextTickPromise(function () {
            return self.signalsProxy(iface, '1');
        }).then(function (p) {
            if (!p) throw new Error('native proxy returned null');
            self.px[key] = p;
            self.link[key] = 'ok';
            self.linkErr[key] = sdkErrMsg ? ('ok (native; sdk=' + sdkErrMsg + ')') : 'ok (native)';
            self.log('cam_control: connected ' + iface + ' via native someip');
            self._notify();
            return p;
        });
    };

    if (hasSdk) {
        return trySdk().catch(function (sdkErr) {
            var sdkMsg = shortErr(sdkErr);
            self.log('cam_control: sdk ' + iface + ' failed: ' + sdkMsg);
            if (!hasNative) {
                self.link[key] = 'err';
                self.linkErr[key] = 'sdk: ' + sdkMsg;
                self._notify();
                return null;
            }
            return tryNative(sdkMsg).catch(function (natErr) {
                var natMsg = shortErr(natErr);
                self.link[key] = 'err';
                self.linkErr[key] = 'sdk:' + sdkMsg + ' | nat:' + natMsg;
                self.log('cam_control: native ' + iface + ' failed: ' + natMsg);
                self._notify();
                return null;
            });
        });
    }

    return tryNative('').catch(function (natErr) {
        var natMsg = shortErr(natErr);
        self.link[key] = 'err';
        self.linkErr[key] = 'nat: ' + natMsg;
        self.log('cam_control: native ' + iface + ' failed: ' + natMsg);
        self._notify();
        return null;
    });
};

CameraController.prototype._connectMissing = function () {
    var self = this;
    if (self.connecting) return Promise.resolve();
    self.connecting = true;
    self.lastConnectAt = self.now();
    // Connect one proxy at a time sequentially (native someip.node deadlocks on concurrent buildProxy calls)
    return self._connectOne('icam', 'de.bmw.infotainment.video.cameraproxy.ICAM2Proxy')
        .then(function () {
            if (self.stopped) return null;
            return self._connectOne('xv', 'de.bmw.dass.XView3D');
        })
        .then(function () {
            if (self.stopped) return null;
            if (!self.px.cam && !self.px.icam) {
                return self._connectOne('cam', 'de.bmw.infotainment.video.cameraproxy.CameraProxy');
            }
            return null;
        })
        .then(function () {
            self.connecting = false;
        }, function () {
            self.connecting = false;
        });
};

CameraController.prototype.start = function () {
    var self = this;
    self.stopped = false;
    return self._connectMissing().then(function () {
        if (self.stopped) return null;
        return self.tick();
    });
};

CameraController.prototype._callMethodOn = function (p, method, args) {
    if (!p) return Promise.reject(new Error('proxy not connected'));
    if (typeof p[method] === 'function') return p[method](args);
    if (p._someIpProxy && typeof p._someIpProxy.callMethod === 'function') {
        return p._someIpProxy.callMethod(method, args, 10000);
    }
    if (typeof p.callMethod === 'function') {
        return p.callMethod(method, args, 10000);
    }
    return Promise.reject(new Error('proxy has no ' + method));
};

CameraController.prototype._icamCall = function (method, args) {
    if (this.px.cam) return this._callMethodOn(this.px.cam, method, args);
    if (this.px.icam) return this._callMethodOn(this.px.icam, method, args);
    return Promise.reject(new Error('ICAM2Proxy not connected'));
};

CameraController.prototype._readState = function () {
    var self = this;
    var readOne = function (p, prop) {
        if (!p) return Promise.resolve(null);
        if (p[prop] && typeof p[prop].getValue === 'function') {
            return Promise.resolve().then(function () {
                return p[prop].getValue();
            }).catch(function () { return null; });
        }
        if (typeof p.getValue === 'function') {
            return Promise.resolve().then(function () {
                return p.getValue(prop, 5000);
            }).catch(function () { return null; });
        }
        return Promise.resolve(null);
    };
    return Promise.all([
        readOne(self.px.xv, 'CurrentState'),
        readOne(self.px.icam, 'currentState')
    ]).then(function (res) {
        if (isFactoryView(res[0])) return res[0];
        if (isFactoryView(res[1])) return res[1];
        if (!self.useXv && res[1]) return res[1];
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
    var self = this;
    var p = self.px.xv;
    if (!p) return Promise.reject(new Error('XView3D not connected'));
    var byNum = {
        xView3DState: {
            application: wireVal(st.application, XV_APP),
            mode: wireVal(st.mode, XV_MODE),
            perspective: Number(st.perspective) || 0
        }
    };
    if (self.useWireNumbers) return self._callMethodOn(p, 'changePerspective', byNum);
    return self._callMethodOn(p, 'changePerspective', { xView3DState: st }).catch(function () {
        self.useWireNumbers = true;
        return self._callMethodOn(p, 'changePerspective', byNum);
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
        if (!self.enabled || self.stopped) {
            return self._releaseIcam();
        }
        var reqName = { cookie: cookie, desiredState: { application: 'DR_ACTIVE', mode: 'MODE_MOSAIK', perspective: view } };
        var reqNum = { cookie: cookie, desiredState: { application: CAM_WIRE.DR_ACTIVE, mode: CAM_WIRE.MODE_MOSAIK, perspective: view } };
        return self._icamCall('changeState', self.useWireNumbers ? reqNum : reqName).catch(function () {
            self.useWireNumbers = true;
            return self._icamCall('changeState', reqNum);
        }).then(function (res) {
            if (!self.enabled || self.stopped) return self._releaseIcam();
            return res;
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
        self.stateText = 'STANDBY';
        self.switchPending = false;
        self._notify();
        return Promise.resolve();
    }

    var missingAny = !self.px.icam || !self.px.xv;
    var retryDue = missingAny && !self.connecting && (self.now() - self.lastConnectAt >= 15000);
    var ensureConn = retryDue ? self._connectMissing() : Promise.resolve();

    self.busy = true;
    var nowMs = self.now();
    if (!self.useXv && self.mode === 'front_rear' && self.stateText === 'ACTIVE' &&
        self.dwellStartAt > 0 && (nowMs - self.dwellStartAt >= self.cycleIntervalMs)) {
        self.cycleCam = self.cycleCam === 'front' ? 'rear' : 'front';
        self.activeCam = self.cycleCam;
        self.cycleCount++;
        self.lastSwitchAt = nowMs;
        self.dwellStartAt = 0;
        self.switchPending = true;
    }
    var want = self.wantPerspective();
    self.activeCam = self.wantCamera();

    return ensureConn.then(function () {
        if (!self.px.icam && !self.px.xv) {
            self.stateText = 'NO_CAMERA_SERVICE';
            self._notify();
            self._schedule(15000);
            return null;
        }
        return self._readState().then(function (s) {
            self.ecuText = formatCamState(s);
            if (!self.enabled || self.stopped) {
                return self.release();
            }

            if (isNotReady(s)) {
                self.stateText = 'ECU_INIT';
                self.switchPending = true;
                self._schedule(3000);
                return null;
            }

            if (isFactoryView(s)) {
                self.stateText = 'YIELDING_PARKING';
                self.switchPending = true;
                return self._releaseIcam().then(function () {
                    self.xvOwned = false;
                    self._schedule(2000);
                });
            }

            // Check if requested perspective is already active
            var activePersp = isDrActive(s) ? Number(s.perspective) : -1;
            var okPersp = (want === 1 && activePersp === 1)
                || (want === 2 && activePersp === 2)
                || (want === 7 && (activePersp === 7 || activePersp === 9 || activePersp === 10 || activePersp === 5 || activePersp === 6))
                || (want === 5 && (activePersp === 5 || activePersp === 6 || activePersp === 9 || activePersp === 10 || activePersp === 7))
                || (self.useXv && (activePersp === 7 || activePersp === 9 || activePersp === 10 || activePersp === 5 || activePersp === 6));

            if (okPersp) {
                var checkNow = self.now();
                if (self.lastSwitchAt === 0) self.lastSwitchAt = checkNow;
                var sinceSwitch = checkNow - self.lastSwitchAt;
                self.switchPending = sinceSwitch < self.settleMs;
                self.stateText = 'ACTIVE';
                self.icamTries = 0;
                if (self.switchPending) {
                    self.dwellStartAt = 0;
                    self._schedule(Math.max(120, self.settleMs - sinceSwitch + 20));
                } else {
                    if (self.dwellStartAt === 0) self.dwellStartAt = checkNow;
                    var settledElapsed = checkNow - self.dwellStartAt;
                    if (!self.useXv && self.mode === 'front_rear') {
                        self._schedule(Math.max(200, self.cycleIntervalMs - settledElapsed));
                    } else {
                        self._schedule(5000);
                    }
                }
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
                    self.switchPending = true;
                    self.lastSwitchAt = self.now();
                    self.dwellStartAt = 0;
                    self._notify();
                    return self._requestIcamView(want).then(function () {
                        self._schedule(self.mode === 'front_rear' ? Math.max(250, self.settleMs) : 1500);
                    }, function (e) {
                        self.linkErr.icam = 'req err: ' + shortErr(e);
                        self.log('cam_control: ICAM request failed: ' + shortErr(e));
                        if (self.icamTries >= 2 && self.px.xv) self.useXv = true;
                        self._schedule(5000);
                    });
                }
            }

            if ((self.useXv || !self.px.icam) && self.px.xv && isOff(s)) {
                self.useXv = true;
                self.xvPrev = s;
                self.xvOwned = true;
                self.xvTries++;
                var xvApp = (self.xvTries % 2 === 0) ? 'DR_STANDBY' : 'DR_ACTIVE';
                var xvPersp = (self.mode === 'front_rear' || self.mode === 'all_cams' || want === 5 || want === 7) ? 7 : want;
                self.stateText = 'REQUESTING_XVIEW3D';
                self.switchPending = true;
                self.lastSwitchAt = self.now();
                self.dwellStartAt = 0;
                self._notify();
                return self._xvRequest({ application: xvApp, mode: 'MODE_MOSAIK', perspective: xvPersp }).then(function () {
                    self._schedule(3000);
                }, function (e) {
                    self.linkErr.xv = 'req err: ' + shortErr(e);
                    self._schedule(5000);
                });
            }

            self.stateText = 'WAITING_ECU';
            self._schedule(5000);
            return null;
        });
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
    self.switchPending = false;
    self.dwellStartAt = 0;
    self.lastSwitchAt = 0;
    self.stateText = self.enabled ? 'RELEASED' : 'STANDBY';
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
