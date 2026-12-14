'use strict';
/**
 * Polish license plate normalization, format validation, O(1) skeleton fuzzy matching,
 * and multi-frame confirmation + cooldown tracking.
 *
 * Compatible with Node 8 (MGU head unit) and JavaScriptCore (local tests).
 */

var PL_MAP = {
    'Ą': 'A', 'Ć': 'C', 'Ę': 'E', 'Ł': 'L', 'Ń': 'N', 'Ó': 'O', 'Ś': 'S', 'Ź': 'Z', 'Ż': 'Z',
    'ą': 'A', 'ć': 'C', 'ę': 'E', 'ł': 'L', 'ń': 'N', 'ó': 'O', 'ś': 'S', 'ź': 'Z', 'ż': 'Z'
};

// Map visually confusable OCR characters to a single canonical token for O(1) candidate lookup.
var SKELETON_MAP = {
    '0': '0', 'O': '0', 'D': '0', 'Q': '0',
    '1': '1', 'I': '1', 'L': '1',
    '8': '8', 'B': '8',
    '2': '2', 'Z': '2',
    '5': '5', 'S': '5',
    '6': '6', 'G': '6'
};

function normalizePlate(raw) {
    if (raw == null) return '';
    var s = String(raw).trim();
    var out = '';
    for (var i = 0; i < s.length; i++) {
        var ch = s.charAt(i);
        if (PL_MAP[ch]) ch = PL_MAP[ch];
        else ch = ch.toUpperCase();
        var code = ch.charCodeAt(0);
        if ((code >= 65 && code <= 90) || (code >= 48 && code <= 57)) {
            out += ch;
        }
    }
    return out;
}

function isValidPolishPlateFormat(plate) {
    var p = normalizePlate(plate);
    if (p.length < 4 || p.length > 8) return false;
    var first = p.charCodeAt(0);
    if (first < 65 || first > 90) return false;

    var digits = 0;
    var letters = 0;
    var run = 1;
    var maxRun = 1;
    for (var i = 0; i < p.length; i++) {
        var c = p.charCodeAt(i);
        if (c >= 48 && c <= 57) digits++;
        else letters++;
        if (i > 0 && p.charAt(i) === p.charAt(i - 1)) {
            run++;
            if (run > maxRun) maxRun = run;
        } else {
            run = 1;
        }
    }
    if (digits < 1 || letters < 2) return false;
    if (maxRun >= 5) return false;
    // Standard / personalized / diplomatic / police Polish formats start with letters
    // or L + digit (personalized), and never have digits at position 0.
    return /^[A-Z][A-Z0-9]{3,7}$/.test(p);
}

function canonicalSkeleton(plate) {
    var p = normalizePlate(plate);
    var out = '';
    for (var i = 0; i < p.length; i++) {
        var ch = p.charAt(i);
        out += SKELETON_MAP[ch] || ch;
    }
    return out;
}

function suffixZeroVariant(plate) {
    if (plate.length <= 2) return plate;
    return plate.slice(0, 2) + plate.slice(2).replace(/O/g, '0');
}

function countDiffs(a, b) {
    if (a.length !== b.length) return 999;
    var diffs = 0;
    for (var i = 0; i < a.length; i++) {
        if (a.charAt(i) !== b.charAt(i)) diffs++;
    }
    return diffs;
}

function PlateDatabase() {
    this.byPlate = new Map();
    this.bySkeleton = new Map();
    this.count = 0;
}

PlateDatabase.prototype.clear = function () {
    this.byPlate.clear();
    this.bySkeleton.clear();
    this.count = 0;
};

PlateDatabase.prototype.add = function (record) {
    if (!record || !record.plate) return;
    var plate = normalizePlate(record.plate);
    if (plate.length < 4 || plate.length > 9) return;
    var item = {
        plate: plate,
        brand: record.brand || '',
        model: record.model || '',
        color: record.color || '',
        county: record.county || '',
        province: record.province || '',
        cameraSet: record.cameraSet || '',
        updatedAt: record.updatedAt || ''
    };
    if (!this.byPlate.has(plate)) {
        this.count++;
    }
    this.byPlate.set(plate, item);

    var skel = canonicalSkeleton(plate);
    var bucket = this.bySkeleton.get(skel);
    if (!bucket) {
        this.bySkeleton.set(skel, [item]);
    } else {
        var replaced = false;
        for (var i = 0; i < bucket.length; i++) {
            if (bucket[i].plate === plate) {
                bucket[i] = item;
                replaced = true;
                break;
            }
        }
        if (!replaced) bucket.push(item);
    }
};

var HEADER_TOKENS = { PLATE: 1, REGISTRATION: 1, TABLICA: 1, NRREJ: 1, NUMER: 1 };

PlateDatabase.prototype.loadTsv = function (tsvText) {
    this.clear();
    if (!tsvText) return 0;
    var lines = String(tsvText).split(/\r?\n/);
    for (var i = 0; i < lines.length; i++) {
        var line = lines[i];
        if (!line || line.charAt(0) === '#') continue;
        var cols = line.split('\t');
        if (!cols[0]) continue;
        if (HEADER_TOKENS[normalizePlate(cols[0])]) continue;
        this.add({
            plate: cols[0],
            brand: cols[1] || '',
            model: cols[2] || '',
            color: cols[3] || '',
            county: cols[4] || '',
            province: cols[5] || '',
            cameraSet: cols[6] || '',
            updatedAt: cols[7] || ''
        });
    }
    return this.count;
};

PlateDatabase.prototype.loadSeedMap = function (seedObj) {
    this.clear();
    if (!seedObj || typeof seedObj !== 'object') return 0;
    var keys = Object.keys(seedObj);
    for (var i = 0; i < keys.length; i++) {
        var plate = keys[i];
        var val = seedObj[plate];
        if (typeof val === 'string') {
            var parts = val.split('|');
            this.add({
                plate: plate,
                brand: parts[0] || '',
                model: parts[1] || '',
                color: parts[2] || '',
                county: parts[3] || '',
                province: parts[4] || ''
            });
        } else if (val && typeof val === 'object') {
            this.add({
                plate: plate,
                brand: val.brand || val.b || '',
                model: val.model || val.m || '',
                color: val.color || val.c || '',
                county: val.county || val.r || '',
                province: val.province || val.p || ''
            });
        }
    }
    return this.count;
};

PlateDatabase.prototype.toTsv = function () {
    var lines = ['# plate\tbrand\tmodel\tcolor\tcounty\tprovince\tcameraSet\tupdatedAt'];
    this.byPlate.forEach(function (r) {
        lines.push([
            r.plate, r.brand, r.model, r.color, r.county, r.province, r.cameraSet, r.updatedAt
        ].join('\t'));
    });
    return lines.join('\n') + '\n';
};

PlateDatabase.prototype.lookup = function (rawPlate, opts) {
    opts = opts || {};
    var norm = normalizePlate(rawPlate);
    if (!norm || (opts.validateFormat !== false && !isValidPolishPlateFormat(norm))) {
        return null;
    }

    // 1. Exact normalized match
    var exact = this.byPlate.get(norm);
    if (exact) {
        return {
            matched: true,
            matchType: 'exact',
            edits: 0,
            score: 1.0,
            query: norm,
            record: exact
        };
    }

    // 2. Polish suffix O -> 0 normalization (Polish plates never use O in distinguishing suffix)
    var zeroVar = suffixZeroVariant(norm);
    if (zeroVar !== norm) {
        var zHit = this.byPlate.get(zeroVar);
        if (zHit) {
            return {
                matched: true,
                matchType: 'exact-o0',
                edits: 0,
                score: 0.98,
                query: norm,
                record: zHit
            };
        }
    }

    if (opts.matchMode === 'exact') {
        return null;
    }

    // 3. O(1) skeleton fuzzy lookup (bounded by maxEdits, default 2 for length >= 6 else 1)
    var maxEdits = typeof opts.maxEdits === 'number'
        ? opts.maxEdits
        : (norm.length >= 6 ? 2 : 1);
    var skel = canonicalSkeleton(norm);
    var bucket = this.bySkeleton.get(skel);
    if (!bucket || !bucket.length) return null;

    var best = null;
    var bestEdits = 999;
    for (var i = 0; i < bucket.length; i++) {
        var cand = bucket[i];
        var edits = countDiffs(norm, cand.plate);
        if (edits <= maxEdits && edits < bestEdits) {
            best = cand;
            bestEdits = edits;
        }
    }
    if (!best) return null;

    return {
        matched: true,
        matchType: bestEdits <= 1 ? 'fuzzy-1' : 'fuzzy-2',
        edits: bestEdits,
        score: bestEdits === 1 ? 0.85 : 0.70,
        query: norm,
        record: best
    };
};

function ConfirmationTracker(opts) {
    opts = opts || {};
    this.confirmFrames = Math.max(1, Number(opts.confirmFrames) || 2);
    this.windowMs = Math.max(500, Number(opts.windowMs) || 2500);
    this.cooldownMs = Math.max(1000, Number(opts.cooldownMs) || 90000);
    this.sightings = new Map();
    this.lastAlertAt = new Map();
}

ConfirmationTracker.prototype.configure = function (opts) {
    if (!opts) return;
    if (opts.confirmFrames != null) this.confirmFrames = Math.max(1, Number(opts.confirmFrames) || 2);
    if (opts.windowMs != null) this.windowMs = Math.max(500, Number(opts.windowMs) || 2500);
    if (opts.cooldownMs != null) this.cooldownMs = Math.max(1000, Number(opts.cooldownMs) || 90000);
};

ConfirmationTracker.prototype.observe = function (plateKey, nowMs, camera) {
    var key = normalizePlate(plateKey);
    if (!key) return { confirmed: false, count: 0, cooldown: false };
    var now = typeof nowMs === 'number' ? nowMs : Date.now();
    var prevAlert = this.lastAlertAt.get(key);
    if (prevAlert != null && (now - prevAlert) < this.cooldownMs) {
        return { confirmed: false, count: 0, cooldown: true, remainingMs: this.cooldownMs - (now - prevAlert) };
    }

    var list = this.sightings.get(key) || [];
    var kept = [];
    for (var i = 0; i < list.length; i++) {
        if (now - list[i].at <= this.windowMs) kept.push(list[i]);
    }
    kept.push({ at: now, camera: camera || 'front' });
    this.sightings.set(key, kept);

    if (kept.length >= this.confirmFrames) {
        this.sightings.delete(key);
        this.lastAlertAt.set(key, now);
        return { confirmed: true, count: kept.length, cooldown: false, camera: camera || 'front' };
    }
    return { confirmed: false, count: kept.length, cooldown: false };
};

module.exports = {
    normalizePlate: normalizePlate,
    isValidPolishPlateFormat: isValidPolishPlateFormat,
    canonicalSkeleton: canonicalSkeleton,
    PlateDatabase: PlateDatabase,
    ConfirmationTracker: ConfirmationTracker
};
