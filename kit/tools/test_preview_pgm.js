'use strict';
var assert = require('assert');
var pv = require('../../apps/plate_guard/preview_pgm');

// 1. Parse valid P5 PGM with metadata comment
var pixels = Buffer.alloc(8 * 4);
for (var y = 0; y < 4; y++) {
    for (var x = 0; x < 8; x++) {
        pixels[y * 8 + x] = x < 4 ? 32 : 224;
    }
}
var header = Buffer.from(
    'P5\n# seq=12 src=1280x480 crop=520,195,240,90 fps=29.80 app=51 persp=5 mode=front_rear cam=rear zoom=1 split=18.50 box=540,250,196,44 ocr=WA3911L conf=0.91 sei=0513aabb\n8 4\n255\n',
    'utf8'
);
var parsed = pv.parsePgmBuffer(Buffer.concat([header, pixels]));
assert(parsed !== null);
assert.strictEqual(parsed.width, 8);
assert.strictEqual(parsed.height, 4);
assert.strictEqual(parsed.meta.seq, 12);
assert.strictEqual(parsed.meta.srcW, 1280);
assert.strictEqual(parsed.meta.srcH, 480);
assert.strictEqual(parsed.meta.cropX, 520);
assert.strictEqual(parsed.meta.cropW, 240);
assert.strictEqual(parsed.meta.cam, 'rear');
assert.strictEqual(parsed.meta.zoom, true);
assert(parsed.meta.box && parsed.meta.box.x === 540 && parsed.meta.box.w === 196);
assert.strictEqual(parsed.meta.ocr, 'WA3911L');
assert.strictEqual(parsed.meta.persp, 5);
assert.strictEqual(parsed.meta.splitRatio, 18.5);
assert.strictEqual(parsed.meta.sei, '0513aabb');
assert.strictEqual(parsed.pixels.length, 32);

// 2. RLE fillRect emission collapses identical adjacent grayscale runs
var calls = [];
var mockCv = {
    fillRect: function (x, y, w, h, c) {
        calls.push({ x: x, y: y, w: w, h: h, c: c });
    }
};
var nRects = pv.drawPgmRle(mockCv, parsed, 80, 40);
assert.strictEqual(nRects, 8); // 4 rows * 2 runs per row
assert.strictEqual(calls.length, 8);
assert.strictEqual(calls[0].w, 40);
assert.strictEqual(calls[1].x, 40);
assert.strictEqual(calls[1].w, 40);

// 3. Reject truncated PGM buffer safely
assert.strictEqual(pv.parsePgmBuffer(Buffer.concat([header, pixels.slice(0, 10)])), null);

// 4. Demo generator produces valid 240x90 frame with zoom & box support
var demo = pv.buildDemoPreview('front_rear', 3, { cam: 'front', zoom: true });
assert.strictEqual(demo.width, 240);
assert.strictEqual(demo.height, 90);
assert.strictEqual(demo.pixels.length, 240 * 90);
assert.strictEqual(demo.meta.cam, 'front');
assert.strictEqual(demo.meta.zoom, true);
assert(demo.meta.box && demo.meta.box.w === 160);

console.log('test_preview_pgm.js: ALL PASSED');
