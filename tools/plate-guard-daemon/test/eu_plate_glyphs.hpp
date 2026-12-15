#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace pgtest {

struct Seg2D {
    float x0, y0, x1, y1; // normalized coords: x in [0, 1], y in [0, 1] (top=0, bot=1)
};

// Distance squared from point (px, py) to segment (x0,y0)-(x1,y1)
inline float distToSeg(float px, float py, const Seg2D &s) {
    float vx = s.x1 - s.x0;
    float vy = s.y1 - s.y0;
    float wx = px - s.x0;
    float wy = py - s.y0;
    float len2 = vx * vx + vy * vy;
    float t = (len2 > 1e-6f) ? ((wx * vx + wy * vy) / len2) : 0.0f;
    t = std::max(0.0f, std::min(1.0f, t));
    float dx = px - (s.x0 + t * vx);
    float dy = py - (s.y0 + t * vy);
    return std::sqrt(dx * dx + dy * dy);
}

// Helper to append a polygonal approximation of a quadratic Bezier curve
inline void addQuad(std::vector<Seg2D> &segs, float x0, float y0, float cx, float cy, float x1, float y1, int steps = 5) {
    float px = x0, py = y0;
    for (int i = 1; i <= steps; i++) {
        float t = static_cast<float>(i) / steps;
        float u = 1.0f - t;
        float nx = u * u * x0 + 2 * u * t * cx + t * t * x1;
        float ny = u * u * y0 + 2 * u * t * cy + t * t * y1;
        segs.push_back({px, py, nx, ny});
        px = nx; py = ny;
    }
}

// Parametric EU / Polish plate strokes in [0..1] x [0..1]
inline std::vector<Seg2D> glyphStrokes(char ch, int variant = 0) {
    std::vector<Seg2D> s;
    const float L = 0.14f, R = 0.86f, CX = 0.50f;
    const float T = 0.09f, B = 0.91f, CY = 0.50f;

    switch (ch) {
        case '0': // Condensed rounded stadium
            addQuad(s, CX, T, L, T, L, 0.30f);
            s.push_back({L, 0.30f, L, 0.70f});
            addQuad(s, L, 0.70f, L, B, CX, B);
            addQuad(s, CX, B, R, B, R, 0.70f);
            s.push_back({R, 0.70f, R, 0.30f});
            addQuad(s, R, 0.30f, R, T, CX, T);
            if (variant == 1) { s.push_back({R - 0.14f, 0.25f, L + 0.14f, 0.75f}); } // subtle German/PL zero tick option
            break;
        case 'O': // Slightly fuller rounded O
            addQuad(s, CX, T, 0.08f, T, 0.08f, CY);
            addQuad(s, 0.08f, CY, 0.08f, B, CX, B);
            addQuad(s, CX, B, 0.92f, B, 0.92f, CY);
            addQuad(s, 0.92f, CY, 0.92f, T, CX, T);
            break;
        case 'Q':
            addQuad(s, CX, T, 0.08f, T, 0.08f, CY);
            addQuad(s, 0.08f, CY, 0.08f, B, CX, B);
            addQuad(s, CX, B, 0.90f, B, 0.90f, CY);
            addQuad(s, 0.90f, CY, 0.90f, T, CX, T);
            s.push_back({0.58f, 0.70f, 0.92f, 0.96f});
            break;
        case '1':
            s.push_back({0.60f, T, 0.60f, B});
            s.push_back({0.25f, 0.27f, 0.60f, T});
            if (variant % 2 == 0) s.push_back({0.30f, B, 0.84f, B});
            break;
        case 'I':
            s.push_back({CX, T, CX, B});
            if (variant % 2 == 1) {
                s.push_back({0.28f, T, 0.72f, T});
                s.push_back({0.28f, B, 0.72f, B});
            }
            break;
        case '2':
            addQuad(s, L, 0.28f, L, T, CX, T);
            addQuad(s, CX, T, R, T, R, 0.28f);
            addQuad(s, R, 0.28f, R, 0.48f, L, B);
            s.push_back({L, B, R, B});
            break;
        case 'Z':
            s.push_back({L, T, R, T});
            s.push_back({R, T, L, B});
            s.push_back({L, B, R, B});
            break;
        case '3':
            if (variant % 2 == 0) {
                addQuad(s, L + 0.04f, 0.24f, L + 0.08f, T, CX, T);
            } else {
                s.push_back({L + 0.06f, T, R - 0.06f, T});
                s.push_back({R - 0.06f, T, CX, 0.44f});
            }
            addQuad(s, CX, T, R, T, R, 0.28f);
            addQuad(s, R, 0.28f, R, 0.45f, 0.46f, 0.46f);
            addQuad(s, 0.46f, 0.46f, R, 0.48f, R, 0.70f);
            addQuad(s, R, 0.70f, R, B, CX, B);
            addQuad(s, CX, B, L, B, L, 0.74f);
            break;
        case '4':
            s.push_back({0.68f, T, 0.68f, B});
            s.push_back({0.68f, T, L, 0.65f});
            s.push_back({L, 0.65f, R + 0.04f, 0.65f});
            break;
        case '5':
            s.push_back({R, T, L + 0.04f, T});
            s.push_back({L + 0.04f, T, L + 0.02f, 0.44f});
            addQuad(s, L + 0.02f, 0.44f, CX, 0.38f, R, 0.56f);
            addQuad(s, R, 0.56f, R, B, CX, B);
            addQuad(s, CX, B, L, B, L, 0.76f);
            break;
        case 'S':
            addQuad(s, R - 0.04f, 0.22f, R, T, CX, T);
            addQuad(s, CX, T, L, T, L, 0.26f);
            addQuad(s, L, 0.26f, L, 0.44f, CX, 0.48f);
            addQuad(s, CX, 0.48f, R, 0.52f, R, 0.72f);
            addQuad(s, R, 0.72f, R, B, CX, B);
            addQuad(s, CX, B, L, B, L + 0.02f, 0.76f);
            break;
        case '6':
            addQuad(s, R - 0.04f, 0.20f, CX, T, L, 0.34f);
            s.push_back({L, 0.34f, L, 0.70f});
            addQuad(s, L, 0.70f, L, B, CX, B);
            addQuad(s, CX, B, R, B, R, 0.66f);
            addQuad(s, R, 0.66f, R, 0.44f, L, 0.52f);
            break;
        case '7':
            s.push_back({L, T, R, T});
            s.push_back({R, T, 0.32f, B});
            if (variant % 2 == 1) s.push_back({0.38f, 0.52f, 0.74f, 0.52f});
            break;
        case '8':
            addQuad(s, CX, T, L + 0.03f, T, L + 0.03f, 0.27f);
            addQuad(s, L + 0.03f, 0.27f, L + 0.03f, 0.45f, CX, 0.47f);
            addQuad(s, CX, 0.47f, R - 0.03f, 0.45f, R - 0.03f, 0.27f);
            addQuad(s, R - 0.03f, 0.27f, R - 0.03f, T, CX, T);
            addQuad(s, CX, 0.47f, L, 0.50f, L, 0.72f);
            addQuad(s, L, 0.72f, L, B, CX, B);
            addQuad(s, CX, B, R, B, R, 0.72f);
            addQuad(s, R, 0.72f, R, 0.50f, CX, 0.47f);
            break;
        case 'B':
            s.push_back({L, T, L, B});
            s.push_back({L, T, 0.60f, T});
            addQuad(s, 0.60f, T, R - 0.02f, T, R - 0.02f, 0.27f);
            addQuad(s, R - 0.02f, 0.27f, R - 0.02f, 0.47f, 0.58f, 0.47f);
            s.push_back({L, 0.47f, 0.60f, 0.47f});
            addQuad(s, 0.60f, 0.47f, R, 0.47f, R, 0.70f);
            addQuad(s, R, 0.70f, R, B, 0.60f, B);
            s.push_back({0.60f, B, L, B});
            break;
        case '9':
            addQuad(s, L + 0.04f, 0.80f, CX, B, R, 0.66f);
            s.push_back({R, 0.66f, R, 0.30f});
            addQuad(s, R, 0.30f, R, T, CX, T);
            addQuad(s, CX, T, L, T, L, 0.34f);
            addQuad(s, L, 0.34f, L, 0.56f, R, 0.48f);
            break;
        case 'A':
            s.push_back({L, B, CX, T});
            s.push_back({CX, T, R, B});
            s.push_back({0.26f, 0.64f, 0.74f, 0.64f});
            break;
        case 'C':
            addQuad(s, R, 0.26f, R, T, CX, T);
            addQuad(s, CX, T, L, T, L, CY);
            addQuad(s, L, CY, L, B, CX, B);
            addQuad(s, CX, B, R, B, R, 0.74f);
            break;
        case 'D':
            s.push_back({L, T, L, B});
            s.push_back({L, T, 0.52f, T});
            addQuad(s, 0.52f, T, R, T, R, CY);
            addQuad(s, R, CY, R, B, 0.52f, B);
            s.push_back({0.52f, B, L, B});
            break;
        case 'E':
            s.push_back({L, T, L, B});
            s.push_back({L, T, R, T});
            s.push_back({L, 0.48f, R - 0.08f, 0.48f});
            s.push_back({L, B, R, B});
            break;
        case 'F':
            s.push_back({L, T, L, B});
            s.push_back({L, T, R, T});
            s.push_back({L, 0.48f, R - 0.08f, 0.48f});
            break;
        case 'G':
            addQuad(s, R - 0.02f, 0.26f, R, T, CX, T);
            addQuad(s, CX, T, L, T, L, CY);
            addQuad(s, L, CY, L, B, CX, B);
            addQuad(s, CX, B, R, B, R, 0.60f);
            s.push_back({R, 0.60f, R, 0.52f});
            s.push_back({CX, 0.52f, R, 0.52f});
            break;
        case 'H':
            s.push_back({L, T, L, B});
            s.push_back({R, T, R, B});
            s.push_back({L, 0.48f, R, 0.48f});
            break;
        case 'J':
            s.push_back({R - 0.06f, T, R - 0.06f, 0.72f});
            addQuad(s, R - 0.06f, 0.72f, R - 0.06f, B, CX, B);
            addQuad(s, CX, B, L, B, L, 0.74f);
            break;
        case 'K':
            s.push_back({L, T, L, B});
            s.push_back({R, T, L + 0.05f, 0.56f});
            s.push_back({0.36f, 0.44f, R, B});
            break;
        case 'L':
            s.push_back({L, T, L, B});
            s.push_back({L, B, R, B});
            break;
        case 'M':
            s.push_back({L, B, L, T});
            s.push_back({L, T, CX, 0.64f});
            s.push_back({CX, 0.64f, R, T});
            s.push_back({R, T, R, B});
            break;
        case 'N':
            s.push_back({L, B, L, T});
            s.push_back({L, T, R, B});
            s.push_back({R, B, R, T});
            break;
        case 'P':
            s.push_back({L, T, L, B});
            s.push_back({L, T, 0.58f, T});
            addQuad(s, 0.58f, T, R, T, R, 0.30f);
            addQuad(s, R, 0.30f, R, 0.52f, 0.58f, 0.52f);
            s.push_back({0.58f, 0.52f, L, 0.52f});
            break;
        case 'R':
            s.push_back({L, T, L, B});
            s.push_back({L, T, 0.58f, T});
            addQuad(s, 0.58f, T, R, T, R, 0.30f);
            addQuad(s, R, 0.30f, R, 0.50f, 0.58f, 0.50f);
            s.push_back({0.58f, 0.50f, L, 0.50f});
            s.push_back({0.52f, 0.50f, R, B});
            break;
        case 'T':
            s.push_back({0.06f, T, 0.94f, T});
            s.push_back({CX, T, CX, B});
            break;
        case 'U':
            s.push_back({L, T, L, 0.68f});
            addQuad(s, L, 0.68f, L, B, CX, B);
            addQuad(s, CX, B, R, B, R, 0.68f);
            s.push_back({R, 0.68f, R, T});
            break;
        case 'V':
            s.push_back({0.10f, T, CX, B});
            s.push_back({CX, B, 0.90f, T});
            break;
        case 'W':
            s.push_back({0.08f, T, 0.28f, B});
            s.push_back({0.28f, B, CX, 0.32f});
            s.push_back({CX, 0.32f, 0.72f, B});
            s.push_back({0.72f, B, 0.92f, T});
            break;
        case 'X':
            s.push_back({L, T, R, B});
            s.push_back({R, T, L, B});
            break;
        case 'Y':
            s.push_back({0.10f, T, CX, 0.52f});
            s.push_back({0.90f, T, CX, 0.52f});
            s.push_back({CX, 0.52f, CX, B});
            break;
        default:
            break;
    }
    return s;
}

// Rasterizes a dark-ink-on-bright-bg glyph patch tightly bounded around the ink strokes.
inline std::vector<uint8_t> renderGlyphGray(char ch, int w, int h, float strokeFrac = 0.085f, int variant = 0) {
    std::vector<Seg2D> segs = glyphStrokes(ch, variant);
    std::vector<uint8_t> img(static_cast<size_t>(w) * h, 240);
    if (segs.empty() || w < 2 || h < 4) return img;

    // Normalize width for narrow '1'/'I' vs wide 'M'/'W' when caller inspects tight width
    const float rad = strokeFrac;
    const float soft = rad * 0.45f;
    for (int y = 0; y < h; y++) {
        float py = (y + 0.5f) / static_cast<float>(h);
        for (int x = 0; x < w; x++) {
            float px = (x + 0.5f) / static_cast<float>(w);
            float dMin = 1e9f;
            for (const auto &sg : segs) dMin = std::min(dMin, distToSeg(px, py, sg));
            float ink = 0.0f;
            if (dMin <= rad) ink = 1.0f;
            else if (dMin < rad + soft) ink = 1.0f - (dMin - rad) / soft;
            float val = 238.0f - ink * 214.0f;
            img[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(std::max(0.0f, std::min(255.0f, val)));
        }
    }
    return img;
}

// Renders a full Polish/EU license plate (blue strip + white reflective plate + characters)
// into an existing 8-bit grayscale frame at (plateX, plateY, plateW, plateH).
inline void stampPlateIntoFrame(std::vector<uint8_t> &frame,
                                int frameW,
                                int frameH,
                                int plateX,
                                int plateY,
                                int plateW,
                                int plateH,
                                const std::string &plateText,
                                uint8_t bgLuma = 238,
                                uint8_t inkLuma = 24,
                                float glareGradient = 0.0f) {
    if (plateW < 30 || plateH < 10 || plateText.empty()) return;

    // 1. Dark plate frame border + bright plate background + EU blue band (left ~9% darker)
    const int euW = std::max(3, (plateW * 9) / 100);
    for (int py = 0; py < plateH; py++) {
        int fy = plateY + py;
        if (fy < 0 || fy >= frameH) continue;
        for (int px = 0; px < plateW; px++) {
            int fx = plateX + px;
            if (fx < 0 || fx >= frameW) continue;
            bool border = (px == 0 || px == plateW - 1 || py == 0 || py == plateH - 1);
            float gShift = (static_cast<float>(px) / plateW - 0.5f) * glareGradient;
            uint8_t val = border ? static_cast<uint8_t>(inkLuma) :
                (px < euW ? static_cast<uint8_t>(75) :
                 static_cast<uint8_t>(std::max(0.0f, std::min(255.0f, bgLuma + gShift))));
            frame[static_cast<size_t>(fy) * frameW + fx] = val;
        }
    }

    // 2. Place characters cleanly inside [euW + pad .. plateW - pad]
    const int innerX0 = euW + std::max(2, plateW / 38);
    const int innerW = plateW - innerX0 - std::max(2, plateW / 38);
    const int n = static_cast<int>(plateText.size());
    const int charH = std::max(8, (plateH * 72) / 100);
    const int charY = plateY + (plateH - charH) / 2;

    float slotW = static_cast<float>(innerW) / n;
    for (int i = 0; i < n; i++) {
        char ch = plateText[i];
        int cw = std::max(3, static_cast<int>(std::lround(slotW * ((ch == '1' || ch == 'I') ? 0.42f : 0.72f))));
        int cx = plateX + innerX0 + static_cast<int>(std::lround((i + 0.5f) * slotW - cw * 0.5f));
        auto glyph = renderGlyphGray(ch, cw, charH, 0.088f, 0);
        for (int gy = 0; gy < charH; gy++) {
            int fy = charY + gy;
            if (fy < 0 || fy >= frameH) continue;
            for (int gx = 0; gx < cw; gx++) {
                int fx = cx + gx;
                if (fx < 0 || fx >= frameW) continue;
                float ink = std::max(0.0f, (238.0f - glyph[gy * cw + gx]) / 214.0f);
                if (ink > 0.05f) {
                    float bg = frame[static_cast<size_t>(fy) * frameW + fx];
                    float v = bg * (1.0f - ink) + inkLuma * ink;
                    frame[static_cast<size_t>(fy) * frameW + fx] = static_cast<uint8_t>(std::max(0.0f, std::min(255.0f, v)));
                }
            }
        }
    }
}

} // namespace pgtest
