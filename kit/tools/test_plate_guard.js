'use strict';
var assert = require('assert');
var pm = require('../../apps/plate_guard/plate_matcher');

// 1. Normalization
assert.strictEqual(pm.normalizePlate('  dgr 471-aj '), 'DGR471AJ');
assert.strictEqual(pm.normalizePlate('PL sg·4097x'), 'PLSG4097X');
assert.strictEqual(pm.normalizePlate('wó-12345'), 'WO12345');

// 2. Polish format validation
assert.strictEqual(pm.isValidPolishPlateFormat('DGR471AJ'), true);
assert.strictEqual(pm.isValidPolishPlateFormat('SG4097X'), true);
assert.strictEqual(pm.isValidPolishPlateFormat('WA12345'), true);
assert.strictEqual(pm.isValidPolishPlateFormat('W1TEST'), true);
assert.strictEqual(pm.isValidPolishPlateFormat('1234567'), false);
assert.strictEqual(pm.isValidPolishPlateFormat('AB'), false);
assert.strictEqual(pm.isValidPolishPlateFormat('AAAAAAA'), false);

// 3. Database loading (TSV & Seed), ignoring unprefixed 'plate' header
var db = new pm.PlateDatabase();
var count = db.loadTsv([
    'plate',
    '# plate\tbrand\tmodel\tcolor\tcounty\tprovince\tcameraSet\tupdatedAt',
    'SG4097X\tBMW\t330i\tGranatowy\tBytom\tSlaskie\tVideorapid 2a\t2026-12-11T23:35:33+01:00',
    'DGR471AJ\tSkoda\tSuperb\tCzarny\tWroclaw\tDolnoslaskie\tVideorapid 2a\t2026-12-11T23:36:12+01:00',
    'WO1085B\tKia\tStinger\tSzary\tOstrow Maz.\tMazowieckie\t\t2026-12-10T10:00:00+01:00'
].join('\n'));
assert.strictEqual(count, 3);

// Exact match
var hit1 = db.lookup('SG 4097X');
assert(hit1 && hit1.matched && hit1.matchType === 'exact');
assert.strictEqual(hit1.record.brand, 'BMW');

// Polish suffix O -> 0 normalization even in exact mode
var hitO0 = db.lookup('WO 1O85B', { matchMode: 'exact' });
assert(hitO0 && hitO0.matched && hitO0.matchType === 'exact-o0');
assert.strictEqual(hitO0.record.plate, 'WO1085B');

// Fuzzy mode: O/0, B/8, I/1, Z/2, S/5
var hitFuzzy1 = db.lookup('SG4097X'.replace('0', 'O').replace('4', '4'), { matchMode: 'fuzzy' });
assert(hitFuzzy1 && hitFuzzy1.matched && hitFuzzy1.record.plate === 'SG4097X');

var hitFuzzy2 = db.lookup('WO1O858', { matchMode: 'fuzzy' });
assert(hitFuzzy2 && hitFuzzy2.matched && hitFuzzy2.record.plate === 'WO1085B');
assert.strictEqual(hitFuzzy2.edits, 2);

// Exact mode rejects fuzzy confusion (8 vs B)
assert.strictEqual(db.lookup('WO10858', { matchMode: 'exact' }), null);

// Too many edits (>2) rejected
assert.strictEqual(db.lookup('W01O858', { matchMode: 'fuzzy', maxEdits: 2 }), null);

// Seed map loading
var dbSeed = new pm.PlateDatabase();
dbSeed.loadSeedMap({
    'WY2761L': 'Volkswagen|Passat|Czarny|Warszawa|Mazowieckie'
});
var hitSeed = dbSeed.lookup('WY 2761I', { matchMode: 'fuzzy' });
assert(hitSeed && hitSeed.matched && hitSeed.record.model === 'Passat');

// 4. Multi-frame confirmation + cooldown
var tracker = new pm.ConfirmationTracker({ confirmFrames: 2, windowMs: 2000, cooldownMs: 60000 });
var r1 = tracker.observe('SG4097X', 1000, 'front');
assert.strictEqual(r1.confirmed, false);
assert.strictEqual(r1.count, 1);

// Gap > windowMs resets window
var r2 = tracker.observe('SG4097X', 4000, 'front');
assert.strictEqual(r2.confirmed, false);
assert.strictEqual(r2.count, 1);

// Second frame within window confirms alert
var r3 = tracker.observe('SG4097X', 4500, 'front');
assert.strictEqual(r3.confirmed, true);
assert.strictEqual(r3.count, 2);

// Immediate subsequent sightings suppressed by cooldown
var r4 = tracker.observe('SG4097X', 5000, 'front');
assert.strictEqual(r4.confirmed, false);
assert.strictEqual(r4.cooldown, true);

// After cooldown expires, can confirm again
var r5 = tracker.observe('SG4097X', 70000, 'rear');
assert.strictEqual(r5.confirmed, false);
var r6 = tracker.observe('SG4097X', 70500, 'rear');
assert.strictEqual(r6.confirmed, true);
assert.strictEqual(r6.camera, 'rear');

if (typeof print === 'function') print('test_plate_guard.js: ALL PASSED');
else console.log('test_plate_guard.js: ALL PASSED');
