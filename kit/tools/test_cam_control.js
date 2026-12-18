'use strict';
var assert = require('assert');
var cc = require('../../apps/plate_guard/cam_control');
var ps = require('../../apps/plate_guard/power_state');

// 1. State predicates
assert.strictEqual(cc.isFactoryView({ application: 'TOPREARVIEW', mode: 'BIRDSEYE_VIEW', perspective: 1 }), true);
assert.strictEqual(cc.isFactoryView({ application: 'RFK', mode: 'RFK_REARVIEW', perspective: 2 }), true);
assert.strictEqual(cc.isFactoryView({ application: 'DR_ACTIVE', mode: 'MODE_MOSAIK', perspective: 5 }), false);
assert.strictEqual(cc.isNotReady({ application: 'SIGNAL_UNFILLED', perspective: 255 }), true);
assert.strictEqual(cc.isOff({ application: 'OFF', mode: 'FIXED_CAMERA', perspective: 0 }), true);

// 2. Polite yielding & ICAM -> XView3D fallback simulation
var calls = [];
var ecuState = { application: 'OFF', mode: 'FIXED_CAMERA', perspective: 0 };

var builders = {
    buildAndInitTypedProxy: function (iface) {
        if (iface.indexOf('ICAM2Proxy') >= 0) {
            return Promise.resolve({
                currentState: {
                    getValue: function () { return Promise.resolve(ecuState); }
                },
                clientAttach: function (a) {
                    calls.push(['attach', a.type]);
                    return Promise.resolve({ cookie: 42 });
                },
                changeState: function (a) {
                    calls.push(['changeState', a.desiredState.perspective]);
                    return Promise.resolve();
                },
                clientDetach: function (a) {
                    calls.push(['detach', a.cookie]);
                    return Promise.resolve();
                }
            });
        }
        return Promise.resolve({
            CurrentState: {
                getValue: function () { return Promise.resolve(ecuState); }
            },
            changePerspective: function (a) {
                calls.push(['xv', a.xView3DState.perspective]);
                return Promise.resolve();
            }
        });
    }
};

var simNow = 10000;
var ctrl = new cc.CameraController({
    someipBuilders: builders,
    cameraMode: 'front_rear',
    cycleIntervalMs: 1800,
    settleMs: 350,
    now: function () { return simNow; },
    setTimer: function () { return { id: 1 }; },
    clearTimer: function () {}
});

ctrl.start().then(function () {
    assert.strictEqual(ctrl.status().state, 'REQUESTING_ICAM');
    assert.strictEqual(ctrl.status().activeCam, 'front');
    assert.strictEqual(calls[0][0], 'attach');
    assert.strictEqual(calls[1][1], 1); // Starts on perspective 1 (front) in P+T mode

    // ECU confirms perspective 1; settles after settleMs then cycles to perspective 2 (rear)
    ecuState = { application: 'DR_ACTIVE', mode: 'MODE_MOSAIK', perspective: 1 };
    simNow += 400;
    return ctrl.tick();
}).then(function () {
    assert.strictEqual(ctrl.status().state, 'ACTIVE');
    assert.strictEqual(ctrl.status().switchPending, false);
    assert.strictEqual(ctrl.status().activeCam, 'front');

    simNow += 1850;
    return ctrl.tick();
}).then(function () {
    assert.strictEqual(ctrl.status().activeCam, 'rear');
    assert.strictEqual(ctrl.status().state, 'REQUESTING_ICAM');
    assert.strictEqual(calls[calls.length - 1][1], 2); // Cycled to rear (p2)

    // Test adaptive cycleIntervalMs clamping
    ctrl.setCycleIntervalMs(3200);
    assert.strictEqual(ctrl.cycleIntervalMs, 3200);
    ctrl.setCycleIntervalMs(100);
    assert.strictEqual(ctrl.cycleIntervalMs, 2100);

    // Parking view appears -> must yield & detach immediately!
    ecuState = { application: 'TOPREARVIEW', mode: 'BIRDSEYE_VIEW', perspective: 1 };
    return ctrl.tick();
}).then(function () {
    assert.strictEqual(ctrl.status().state, 'YIELDING_PARKING');
    assert.strictEqual(calls[calls.length - 1][0], 'detach');

    // Back to OFF, ICAM ignores 3 times -> XView3D fallback kicks in
    ecuState = { application: 'OFF', mode: 'FIXED_CAMERA', perspective: 0 };
    return ctrl.tick();
}).then(function () { return ctrl.tick(); })
  .then(function () { return ctrl.tick(); })
  .then(function () {
    assert.strictEqual(ctrl.status().via, 'XView3D');
    assert.strictEqual(calls[calls.length - 1][0], 'xv');
    assert.strictEqual(calls[calls.length - 1][1], 7);

    // ECU applies perspective 7 -> status ACTIVE
    ecuState = { application: 'DR_ACTIVE', mode: 'MODE_MOSAIK', perspective: 7 };
    return ctrl.tick();
}).then(function () {
    assert.strictEqual(ctrl.status().state, 'ACTIVE');
    return ctrl.stop();
}).then(function () {
    // On stop, XView3D restores OFF
    assert.strictEqual(calls[calls.length - 1][0], 'xv');
    assert.strictEqual(calls[calls.length - 1][1], 0);

    // 3. Fallback to native signalsProxy when oap-sdk fails + diagnostic errors reported
    var nativeCalls = [];
    var ctrlNative = new cc.CameraController({
        someipBuilders: {
            buildAndInitTypedProxy: function () { return Promise.reject(new Error('sdk unavailable')); }
        },
        signalsProxy: function (iface) {
            if (iface.indexOf('XView3D') >= 0) {
                return Promise.resolve({
                    getValue: function (prop) {
                        nativeCalls.push(['getValue', prop]);
                        return Promise.resolve({ application: 'OFF', mode: 'FIXED_CAMERA', perspective: 0 });
                    },
                    callMethod: function (m, a) {
                        nativeCalls.push(['callMethod', m, a.xView3DState.perspective]);
                        return Promise.resolve();
                    }
                });
            }
            return Promise.reject(new Error('waitUntilAvailable(ICAM2Proxy) timed out'));
        },
        cameraMode: 'front_only',
        setTimer: function () { return { id: 2 }; },
        clearTimer: function () {}
    });
    return ctrlNative.start().then(function () {
        var st = ctrlNative.status();
        assert.strictEqual(st.icamLink, 'err');
        assert(st.icamErr.indexOf('sdk:') >= 0 && st.icamErr.indexOf('not offered') >= 0);
        assert.strictEqual(st.xvLink, 'ok');
        assert(st.xvErr.indexOf('ok (native') === 0);
        assert.strictEqual(st.state, 'REQUESTING_XVIEW3D');
        assert.strictEqual(nativeCalls[0][0], 'getValue');
        assert.strictEqual(nativeCalls[1][1], 'changePerspective');
    });
}).then(function () {
    // 4. PowerController + ignition PWF state + 3-minute stationary timeout + immediate camera release
    var pNow = 100000;
    var pwr = new ps.PowerController({ now: function () { return pNow; } });
    // Boots in STANDBY before ignition
    assert.strictEqual(pwr.evaluate().active, false);
    assert.strictEqual(pwr.evaluate().mode, 'STANDBY');

    // WOHNEN (5) = living without ignition -> remains STANDBY
    pwr.updateCondition({ statusConditionVehicle: 5 });
    assert.strictEqual(pwr.evaluate().active, false);
    assert.strictEqual(pwr.evaluate().reason, 'postoj (WOHNEN)');

    // Garage manual preview while WOHNEN -> ACTIVE for 3 min (180 s)
    pwr.startManualPreview();
    var mEv = pwr.evaluate();
    assert.strictEqual(mEv.active, true);
    assert.strictEqual(mEv.manualActive, true);
    assert.strictEqual(mEv.manualRemainingSec, 180);

    pNow += 181000; // > 3 minutes stationary -> auto timeout to STANDBY
    var mExp = pwr.evaluate();
    assert.strictEqual(mExp.active, false);
    assert.strictEqual(mExp.mode, 'STANDBY');
    assert.strictEqual(mExp.reason, 'limit 3 min');

    // Car enters FAHREN (10) -> ACTIVE; then Ignition OFF (12 -> 5) -> immediate release of ICAM2Proxy!
    pwr.updateCondition('FAHREN');
    assert.strictEqual(pwr.evaluate().active, true);

    var pCalls = [];
    var pState = { application: 'DR_ACTIVE', mode: 'MODE_MOSAIK', perspective: 1 };
    var pBuilders = {
        buildAndInitTypedProxy: function (iface) {
            if (iface.indexOf('ICAM2Proxy') >= 0) {
                return Promise.resolve({
                    currentState: { getValue: function () { return Promise.resolve(pState); } },
                    clientAttach: function () { pCalls.push('attach'); return Promise.resolve({ cookie: 77 }); },
                    changeState: function (a) { pCalls.push('chg:' + a.desiredState.perspective); return Promise.resolve(); },
                    clientDetach: function (a) { pCalls.push('detach:' + a.cookie); return Promise.resolve(); }
                });
            }
            return Promise.resolve({
                CurrentState: { getValue: function () { return Promise.resolve(pState); } },
                changePerspective: function () { return Promise.resolve(); }
            });
        }
    };
    var pCtrl = new cc.CameraController({
        someipBuilders: pBuilders,
        enabled: false,
        now: function () { return pNow; },
        setTimer: function () { return { id: 3 }; },
        clearTimer: function () {}
    });
    return pCtrl.start().then(function () {
        // Initially disabled -> did NOT attach
        assert.strictEqual(pCtrl.status().state, 'STANDBY');
        assert.strictEqual(pCalls.length, 0);

        // Drive ON -> acquire camera cookie + set perspective
        pState = { application: 'OFF', mode: 'FIXED_CAMERA', perspective: 0 };
        return pCtrl.setEnabled(pwr.evaluate().active);
    }).then(function () {
        assert(pCalls.indexOf('attach') >= 0, 'expected attach in ' + JSON.stringify(pCalls));

        // Ignition OFF (FAHRBEREITSCHAFT_BEENDEN = 12) -> immediately release camera (clientDetach)
        pwr.updateCondition(12);
        var offEv = pwr.evaluate();
        assert.strictEqual(offEv.active, false);
        return pCtrl.setEnabled(offEv.active);
    }).then(function () {
        assert.strictEqual(pCalls[pCalls.length - 1], 'detach:77');

        // Fallback test when VehicleCondition signal unavailable (speed > 3 km/h -> active -> 15s grace -> STANDBY)
        var fbNow = 500000;
        var fb = new ps.PowerController({ now: function () { return fbNow; } });
        fb.updateSpeed({ speedVehicleCentreOfGravity: Math.round(25 / 0.015625) });
        assert.strictEqual(fb.evaluate().active, true);
        assert.strictEqual(fb.evaluate().fallbackUsed, true);
        fb.updateSpeed({ speedVehicleCentreOfGravity: 0 });
        fbNow += 5000;
        assert.strictEqual(fb.evaluate().active, true); // within 15s grace
        fbNow += 11000;
        assert.strictEqual(fb.evaluate().active, false);
        assert.strictEqual(fb.evaluate().reason, 'brak ruchu');

        if (typeof print === 'function') print('test_cam_control.js: ALL PASSED');
        else console.log('test_cam_control.js: ALL PASSED');
    });
}).catch(function (e) {
    if (typeof print === 'function') print('FAIL: ' + (e && e.stack || e));
    else console.error(e);
    if (typeof process !== 'undefined') process.exit(1);
});
