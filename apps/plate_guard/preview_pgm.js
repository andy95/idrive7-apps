'use strict';

// Prebuilt 64-level grayscale palette (matches luma >> 2 -> 4-step grayscale).
const GRAY_PALETTE = [];
for (let i = 0; i < 64; i++) {
    const v = Math.min(255, i * 4 + 2);
    GRAY_PALETTE.push([v, v, v, 255]);
}

function parseMetaComment(line) {
    const meta = {
        seq: 0,
        srcW: 0,
        srcH: 0,
        cropX: 0,
        cropY: 0,
        cropW: 0,
        cropH: 0,
        fps: 0,
        app: -1,
        persp: -1,
        mode: '',
        cam: '',
        zoom: false,
        splitRatio: 1.0,
        box: null,
        ocr: '',
        conf: 0,
        sei: ''
    };
    const parts = line.replace(/^#\s*/, '').trim().split(/\s+/);
    for (const p of parts) {
        const eq = p.indexOf('=');
        if (eq <= 0) continue;
        const k = p.slice(0, eq);
        const v = p.slice(eq + 1);
        if (k === 'seq') meta.seq = Number(v) || 0;
        else if (k === 'src') {
            const m = /^(\d+)x(\d+)$/.exec(v);
            if (m) { meta.srcW = Number(m[1]) || 0; meta.srcH = Number(m[2]) || 0; }
        } else if (k === 'crop') {
            const m = /^(\d+),(\d+),(\d+),(\d+)$/.exec(v);
            if (m) {
                meta.cropX = Number(m[1]) || 0;
                meta.cropY = Number(m[2]) || 0;
                meta.cropW = Number(m[3]) || 0;
                meta.cropH = Number(m[4]) || 0;
            }
        } else if (k === 'fps') meta.fps = Number(v) || 0;
        else if (k === 'app') meta.app = Number(v);
        else if (k === 'persp') meta.persp = Number(v);
        else if (k === 'mode') meta.mode = v === '-' ? '' : v;
        else if (k === 'cam') meta.cam = v === '-' ? '' : v;
        else if (k === 'zoom') meta.zoom = v === '1' || v === 'true';
        else if (k === 'split') meta.splitRatio = Number(v) || 1.0;
        else if (k === 'box') {
            const m = /^(\d+),(\d+),(\d+),(\d+)$/.exec(v);
            if (m) {
                meta.box = {
                    x: Number(m[1]) || 0,
                    y: Number(m[2]) || 0,
                    w: Number(m[3]) || 0,
                    h: Number(m[4]) || 0
                };
            }
        } else if (k === 'ocr') meta.ocr = v === '-' ? '' : v;
        else if (k === 'conf') meta.conf = Number(v) || 0;
        else if (k === 'sei') meta.sei = v === '-' ? '' : v;
    }
    return meta;
}

function emptyMeta() {
    return parseMetaComment('');
}

/**
 * Parse binary PGM (P5) with optional `# key=val ...` metadata comment line.
 * Returns `{ width, height, maxVal, pixels, meta }` or `null`.
 */
function parsePgmBuffer(buf) {
    if (!Buffer.isBuffer(buf) || buf.length < 10) return null;
    if (buf[0] !== 0x50 || buf[1] !== 0x35) return null; // "P5"

    let pos = 2;
    const n = buf.length;
    const meta = emptyMeta();
    const tokens = [];

    while (pos < n && tokens.length < 3) {
        const c = buf[pos];
        if (c === 0x20 || c === 0x09 || c === 0x0A || c === 0x0D) {
            pos++;
            continue;
        }
        if (c === 0x23) { // '#' comment line
            let end = pos;
            while (end < n && buf[end] !== 0x0A && buf[end] !== 0x0D) end++;
            const comment = buf.slice(pos, end).toString('utf8');
            Object.assign(meta, parseMetaComment(comment));
            pos = end;
            continue;
        }
        let end = pos;
        while (end < n) {
            const ch = buf[end];
            if (ch === 0x20 || ch === 0x09 || ch === 0x0A || ch === 0x0D || ch === 0x23) break;
            end++;
        }
        tokens.push(buf.slice(pos, end).toString('ascii'));
        pos = end;
    }

    if (tokens.length < 3) return null;
    const width = Number(tokens[0]);
    const height = Number(tokens[1]);
    const maxVal = Number(tokens[2]);
    if (!Number.isFinite(width) || !Number.isFinite(height) || width <= 0 || height <= 0 || width > 1024 || height > 1024) {
        return null;
    }
    if (!Number.isFinite(maxVal) || maxVal <= 0 || maxVal > 255) return null;

    // P5 spec: single whitespace byte separates maxVal from binary raster data
    if (pos >= n) return null;
    const ws = buf[pos];
    if (ws !== 0x20 && ws !== 0x09 && ws !== 0x0A && ws !== 0x0D) return null;
    pos++;
    if (ws === 0x0D && pos < n && buf[pos] === 0x0A) pos++;

    const needed = width * height;
    if (pos + needed > n) return null;
    const pixels = buf.subarray(pos, pos + needed);

    return { width, height, maxVal, pixels, meta };
}

/**
 * Draw grayscale PGM frame onto a Canvas/Recorder using horizontal 64-level RLE fillRects.
 * Returns total number of rectangles emitted.
 */
function drawPgmRle(cv, pgm, dstW, dstH) {
    if (!pgm || !pgm.pixels || pgm.width <= 0 || pgm.height <= 0) return 0;
    const sw = pgm.width;
    const sh = pgm.height;
    const px = pgm.pixels;
    let rects = 0;

    for (let sy = 0; sy < sh; sy++) {
        const y0 = Math.round((sy * dstH) / sh);
        const y1 = Math.round(((sy + 1) * dstH) / sh);
        const rh = Math.max(1, y1 - y0);
        const rowOff = sy * sw;

        let sx = 0;
        while (sx < sw) {
            const bucket = px[rowOff + sx] >> 2;
            let sxEnd = sx + 1;
            while (sxEnd < sw && (px[rowOff + sxEnd] >> 2) === bucket) sxEnd++;

            const x0 = Math.round((sx * dstW) / sw);
            const x1 = Math.round((sxEnd * dstW) / sw);
            const rw = Math.max(1, x1 - x0);
            cv.fillRect(x0, y0, rw, rh, GRAY_PALETTE[bucket]);
            rects++;
            sx = sxEnd;
        }
    }
    return rects;
}

/**
 * Generate a synthetic grayscale test frame (for DEMO mode when daemon/cameras are offline).
 */
function buildDemoPreview(cameraMode, step, opts) {
    opts = opts || {};
    const sw = 240;
    const sh = 90;
    const pixels = Buffer.alloc(sw * sh);
    const forcedCam = opts.cam === 'rear' ? true : (opts.cam === 'front' ? false : null);
    const isRear = forcedCam !== null
        ? forcedCam
        : (cameraMode === 'rear_only' || (cameraMode === 'front_rear' && (step % 2 === 1)));
    const zoom = !!opts.zoom;

    if (zoom) {
        // 1:1 zoomed plate view centered around simulated vehicle plate
        for (let y = 0; y < sh; y++) {
            for (let x = 0; x < sw; x++) {
                let v = isRear ? 64 : 50;
                if (y >= 24 && y <= 66 && x >= 38 && x <= 202) {
                    v = 238; // crisp bright plate rectangle
                    if (x < 56) v = 86; // EU strip
                    const relX = x - 62;
                    if (y >= 32 && y <= 58 && relX >= 0 && (relX % 19) < 9 && relX < 134) v = 24;
                }
                pixels[y * sw + x] = v;
            }
        }
    } else {
        for (let y = 0; y < sh; y++) {
            for (let x = 0; x < sw; x++) {
                let val = 28;
                if (y < 28) {
                    val = 145 - Math.round(y * 1.4);
                } else if (y < 40) {
                    val = 58 + (((x * 7 + step * 3) % 19) > 9 ? 14 : -8);
                } else {
                    val = 46 + Math.round((y - 40) * 0.65);
                    const centerDist = Math.abs(x - 120);
                    const halfLane = 22 + (y - 40) * 1.65;
                    if (Math.abs(centerDist - halfLane) < 2.2) val = 175;
                    if (centerDist < 1.5 && ((y + step * 4) % 14) < 7) val = 195;
                }
                pixels[y * sw + x] = Math.max(0, Math.min(255, val));
            }
        }

        const vx0 = 90, vx1 = 150, vy0 = 28, vy1 = 68;
        for (let y = vy0; y < vy1; y++) {
            for (let x = vx0; x < vx1; x++) {
                let v = isRear ? 74 : 52;
                if (y >= 31 && y <= 43 && x >= 97 && x <= 143) v = 26;
                if (y >= 46 && y <= 52 && ((x >= 93 && x <= 103) || (x >= 137 && x <= 147))) v = 220;
                if (y >= 54 && y <= 61 && x >= 108 && x <= 132) v = 242;
                pixels[y * sw + x] = v;
            }
        }
        const charXs = [110, 114, 118, 121, 124, 127, 130];
        for (const cx of charXs) {
            if (cx < sw && 56 < sh && 59 < sh) {
                for (let py = 56; py <= 59; py++) pixels[py * sw + cx] = 30;
            }
        }
    }

    const demoPlate = isRear ? 'PO8042X' : 'WA4821K';
    return {
        width: sw,
        height: sh,
        maxVal: 255,
        pixels,
        meta: {
            seq: step + 1,
            srcW: 1280,
            srcH: 480,
            cropX: zoom ? 520 : 0,
            cropY: zoom ? 195 : 0,
            cropW: zoom ? 240 : 1280,
            cropH: zoom ? 90 : 480,
            fps: 29.8,
            app: 51,
            persp: isRear ? 2 : 1,
            mode: cameraMode || 'front_rear',
            cam: isRear ? 'rear' : 'front',
            zoom: zoom,
            splitRatio: 1.04,
            box: { x: 560, y: 286, w: 160, h: 42 },
            ocr: demoPlate,
            conf: 0.91,
            sei: isRear ? 'demo_rear_frame' : 'demo_front_frame'
        }
    };
}

module.exports = {
    GRAY_PALETTE,
    parsePgmBuffer,
    drawPgmRle,
    buildDemoPreview
};
