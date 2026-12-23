#include <SDL.h>
#include <SDL_ttf.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <iomanip>
#include <queue>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

static const int UI_W = 640;
static const int UI_H = 480;
static const int CANVAS_W = 256;
static const int CANVAS_H = 192;
static const int CANVAS_PIXELS = CANVAS_W * CANVAS_H;
static const int MAX_FRAMES = 99;
static const int MAX_UNDO = 24;

static const char* PROJECTS_DIR = "projects";
static const char* SOUNDS_DIR = "sounds";
static const char* AUTOSAVE_PATH = "projects/autosave.flp";
static const char* BACKUP_CLEAR_PATH = "projects/backup_before_clear.flp";
static const char* GALLERY_CONF_PATH = "gallery.conf";
static const char* SCREENSHOTS_DIR = "/data/screenshots";

static const int AUDIO_RATE = 8000;
static const int MAX_BGM_SAMPLES = AUDIO_RATE * 60; // 60 s @ 8 kHz
static const int MAX_SE_SAMPLES = AUDIO_RATE * 3;   // 3 s @ 8 kHz
static const int MAX_SE_SLOTS = 8;                  // SE1..SE8 (8-bit mask per frame)

// Indexed pixel values inside a Frame:
// 0 = paper (white or black depending on paperDark)
// 1 = primary ink (black on white paper, white on black paper)
// 2 = Flipnote red
// 3 = Flipnote blue
// 4 = Flipnote green
using FrameData = std::array<uint8_t, CANVAS_PIXELS>;

enum ToolType {
    TOOL_PEN = 0,
    TOOL_ERASER = 1,
    TOOL_FILL = 2,
    TOOL_LINE = 3,
    TOOL_RECT = 4
};

enum PatternType {
    PAT_SOLID = 0,
    PAT_CHECK = 1,  // 50% checkerboard
    PAT_DOTS = 2,   // 25% stipple
    PAT_STRIPE = 3  // diagonal hatch
};

static const int BRUSH_RADII[4] = { 0, 1, 3, 6 }; // 1px, 3px, 7px, 13px
static const int NUM_FPS = 7;
static const int FPS_OPTIONS[NUM_FPS] = { 1, 2, 4, 6, 8, 12, 15 };

static uint32_t paletteARGB(uint8_t idx, bool paperDark) {
    if (!paperDark) {
        switch (idx) {
            case 0: return 0xFFF7F5EEu; // warm Flipnote paper
            case 1: return 0xFF16161Cu; // crisp black ink
            case 2: return 0xFFE8242Cu; // Flipnote red
            case 3: return 0xFF1E57F0u; // Flipnote blue
            case 4: return 0xFF18A849u; // Flipnote green
            default: return 0xFFF7F5EEu;
        }
    } else {
        switch (idx) {
            case 0: return 0xFF16161Cu; // black paper
            case 1: return 0xFFF7F5EEu; // white ink
            case 2: return 0xFFFF3D45u; // bright Flipnote red
            case 3: return 0xFF427BFFu; // bright Flipnote blue
            case 4: return 0xFF2ED468u; // bright Flipnote green
            default: return 0xFF16161Cu;
        }
    }
}

static SDL_Color argbToColor(uint32_t c) {
    return SDL_Color{
        (Uint8)((c >> 16) & 0xFF),
        (Uint8)((c >> 8) & 0xFF),
        (Uint8)(c & 0xFF),
        (Uint8)((c >> 24) & 0xFF)
    };
}

static uint32_t blendARGB(uint32_t bg, uint32_t fg, int alpha255) {
    int br = (bg >> 16) & 0xFF, bgc = (bg >> 8) & 0xFF, bb = bg & 0xFF;
    int fr = (fg >> 16) & 0xFF, fgc = (fg >> 8) & 0xFF, fb = fg & 0xFF;
    int inv = 255 - alpha255;
    int r = (br * inv + fr * alpha255) / 255;
    int g = (bgc * inv + fgc * alpha255) / 255;
    int b = (bb * inv + fb * alpha255) / 255;
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static bool patternMatches(int x, int y, PatternType pat) {
    switch (pat) {
        case PAT_SOLID:  return true;
        case PAT_CHECK:  return ((x + y) & 1) == 0;
        case PAT_DOTS:   return ((x & 1) == 0) && ((y & 1) == 0);
        case PAT_STRIPE: return ((x + y) % 3) == 0;
    }
    return true;
}

static void putCanvasPixel(FrameData& f, int x, int y, uint8_t ink, PatternType pat, bool erase) {
    if (x < 0 || x >= CANVAS_W || y < 0 || y >= CANVAS_H) return;
    if (erase) {
        f[y * CANVAS_W + x] = 0;
    } else if (patternMatches(x, y, pat)) {
        f[y * CANVAS_W + x] = ink;
    }
}

static void drawBrushDisc(FrameData& f, int cx, int cy, int radius, uint8_t ink, PatternType pat, bool erase) {
    if (radius <= 0) {
        putCanvasPixel(f, cx, cy, ink, pat, erase);
        return;
    }
    int r2 = radius * radius;
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            if (dx * dx + dy * dy <= r2) {
                putCanvasPixel(f, cx + dx, cy + dy, ink, pat, erase);
            }
        }
    }
}

static void drawBrushLine(FrameData& f, int x0, int y0, int x1, int y1, int radius, uint8_t ink, PatternType pat, bool erase) {
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (true) {
        drawBrushDisc(f, x0, y0, radius, ink, pat, erase);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void drawRectShape(FrameData& f, int x0, int y0, int x1, int y1, int radius, uint8_t ink, PatternType pat) {
    int minX = std::min(x0, x1), maxX = std::max(x0, x1);
    int minY = std::min(y0, y1), maxY = std::max(y0, y1);
    drawBrushLine(f, minX, minY, maxX, minY, radius, ink, pat, false);
    drawBrushLine(f, maxX, minY, maxX, maxY, radius, ink, pat, false);
    drawBrushLine(f, maxX, maxY, minX, maxY, radius, ink, pat, false);
    drawBrushLine(f, minX, maxY, minX, minY, radius, ink, pat, false);
}

static void floodFill(FrameData& f, int sx, int sy, uint8_t ink, PatternType pat) {
    if (sx < 0 || sx >= CANVAS_W || sy < 0 || sy >= CANVAS_H) return;
    uint8_t target = f[sy * CANVAS_W + sx];
    if (pat == PAT_SOLID && target == ink) return;

    std::vector<uint8_t> visited(CANVAS_PIXELS, 0);
    std::queue<int> q;
    int startIdx = sy * CANVAS_W + sx;
    visited[startIdx] = 1;
    q.push(startIdx);

    while (!q.empty()) {
        int idx = q.front();
        q.pop();
        int x = idx % CANVAS_W;
        int y = idx / CANVAS_W;
        if (patternMatches(x, y, pat)) {
            f[idx] = ink;
        }
        const int nx[4] = { x - 1, x + 1, x, x };
        const int ny[4] = { y, y, y - 1, y + 1 };
        for (int k = 0; k < 4; ++k) {
            int xx = nx[k], yy = ny[k];
            if (xx < 0 || xx >= CANVAS_W || yy < 0 || yy >= CANVAS_H) continue;
            int nIdx = yy * CANVAS_W + xx;
            if (!visited[nIdx] && f[nIdx] == target) {
                visited[nIdx] = 1;
                q.push(nIdx);
            }
        }
    }
}

static void flipHorizontal(FrameData& f) {
    for (int y = 0; y < CANVAS_H; ++y) {
        for (int x = 0; x < CANVAS_W / 2; ++x) {
            std::swap(f[y * CANVAS_W + x], f[y * CANVAS_W + (CANVAS_W - 1 - x)]);
        }
    }
}

static void flipVertical(FrameData& f) {
    for (int y = 0; y < CANVAS_H / 2; ++y) {
        int opp = CANVAS_H - 1 - y;
        for (int x = 0; x < CANVAS_W; ++x) {
            std::swap(f[y * CANVAS_W + x], f[opp * CANVAS_W + x]);
        }
    }
}

static double wrapDeg360(double hDeg) {
    while (hDeg < 0.0) hDeg += 360.0;
    while (hDeg >= 360.0) hDeg -= 360.0;
    return hDeg;
}

static uint32_t hsvToARGB(float hDegIn, float sIn, float vIn) {
    double hDeg = wrapDeg360((double)hDegIn);
    double s = std::clamp((double)sIn, 0.0, 1.0);
    double v = std::clamp((double)vIn, 0.0, 1.0);
    double c = v * s;
    double h60 = hDeg / 60.0;
    double hMod2 = h60 - 2.0 * std::floor(h60 * 0.5);
    double x = c * (1.0 - std::fabs(hMod2 - 1.0));
    double m = v - c;
    double rf = 0, gf = 0, bf = 0;
    if (hDeg < 60.0)       { rf = c; gf = x; bf = 0; }
    else if (hDeg < 120.0) { rf = x; gf = c; bf = 0; }
    else if (hDeg < 180.0) { rf = 0; gf = c; bf = x; }
    else if (hDeg < 240.0) { rf = 0; gf = x; bf = c; }
    else if (hDeg < 300.0) { rf = x; gf = 0; bf = c; }
    else                   { rf = c; gf = 0; bf = x; }
    uint32_t r = (uint32_t)std::clamp((int)std::round((rf + m) * 255.0), 0, 255);
    uint32_t g = (uint32_t)std::clamp((int)std::round((gf + m) * 255.0), 0, 255);
    uint32_t b = (uint32_t)std::clamp((int)std::round((bf + m) * 255.0), 0, 255);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void argbToHSV(uint32_t argb, float& hDeg, float& s, float& v) {
    double r = ((argb >> 16) & 0xFF) / 255.0;
    double g = ((argb >> 8) & 0xFF) / 255.0;
    double b = (argb & 0xFF) / 255.0;
    double mx = std::max({ r, g, b });
    double mn = std::min({ r, g, b });
    double d = mx - mn;
    v = (float)mx;
    s = (mx > 1e-5) ? (float)(d / mx) : 0.0f;
    double h = 0.0;
    if (d < 1e-5) {
        h = 0.0;
    } else if (mx == r) {
        h = 60.0 * ((g - b) / d);
    } else if (mx == g) {
        h = 60.0 * (((b - r) / d) + 2.0);
    } else {
        h = 60.0 * (((r - g) / d) + 4.0);
    }
    hDeg = (float)wrapDeg360(h);
}

static std::string argbToHex(uint32_t argb) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%06X", (unsigned)(argb & 0xFFFFFFu));
    return std::string(buf);
}

static bool parseHexARGB(const std::string& hex, uint32_t& out) {
    if (hex.size() != 6) return false;
    uint32_t val = 0;
    for (char ch : hex) {
        val <<= 4;
        if (ch >= '0' && ch <= '9') val |= (uint32_t)(ch - '0');
        else if (ch >= 'a' && ch <= 'f') val |= (uint32_t)(10 + ch - 'a');
        else if (ch >= 'A' && ch <= 'F') val |= (uint32_t)(10 + ch - 'A');
        else return false;
    }
    out = 0xFF000000u | val;
    return true;
}

struct SwatchColor {
    uint8_t defaultIdx = 1; // 1..4 for dynamic classic Flipnote inks, 0 for custom RGB
    uint32_t argb = 0;      // 0xFFRRGGBB when defaultIdx == 0
};

static bool swatchesEqual(const SwatchColor& a, const SwatchColor& b) {
    if (a.defaultIdx != b.defaultIdx) return false;
    if (a.defaultIdx != 0) return true;
    return (a.argb & 0xFFFFFFu) == (b.argb & 0xFFFFFFu);
}

static uint32_t swatchDisplayARGB(const SwatchColor& sc, bool paperDark) {
    if (sc.defaultIdx >= 1 && sc.defaultIdx <= 4) return paletteARGB(sc.defaultIdx, paperDark);
    return sc.argb ? sc.argb : paletteARGB(1, paperDark);
}

struct AudioTrack {
    std::vector<int16_t> samples; // 8000 Hz mono S16 PCM in memory
};

static const int IMA_INDEX_TABLE[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};
static const int IMA_STEP_TABLE[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

static void encodeImaAdpcm(const std::vector<int16_t>& pcm, std::vector<uint8_t>& out,
                           int16_t& initPred, uint8_t& initIdx) {
    out.clear();
    initPred = 0;
    initIdx = 0;
    if (pcm.empty()) return;
    out.assign((pcm.size() + 1) / 2, 0);
    int pred = 0;
    int idx = 0;
    for (size_t i = 0; i < pcm.size(); ++i) {
        int step = IMA_STEP_TABLE[idx];
        int diff = (int)pcm[i] - pred;
        int nib = 0;
        if (diff < 0) { nib = 8; diff = -diff; }
        int delta = step >> 3;
        if (diff >= step) { nib |= 4; diff -= step; delta += step; }
        step >>= 1;
        if (diff >= step) { nib |= 2; diff -= step; delta += step; }
        step >>= 1;
        if (diff >= step) { nib |= 1; delta += step; }
        if (nib & 8) pred -= delta; else pred += delta;
        pred = std::clamp(pred, -32768, 32767);
        idx = std::clamp(idx + IMA_INDEX_TABLE[nib], 0, 88);
        if ((i & 1u) == 0) out[i >> 1] = (uint8_t)(nib & 0x0F);
        else out[i >> 1] |= (uint8_t)((nib & 0x0F) << 4);
    }
}

static void decodeImaAdpcm(const std::vector<uint8_t>& adpcm, size_t numSamples,
                           int16_t initPred, uint8_t initIdx, std::vector<int16_t>& out) {
    out.clear();
    if (numSamples == 0 || adpcm.empty()) return;
    out.resize(numSamples);
    int pred = (int)initPred;
    int idx = std::clamp((int)initIdx, 0, 88);
    for (size_t i = 0; i < numSamples; ++i) {
        size_t bi = i >> 1;
        if (bi >= adpcm.size()) { out[i] = (int16_t)pred; continue; }
        int nib = (i & 1u) ? ((adpcm[bi] >> 4) & 0x0F) : (adpcm[bi] & 0x0F);
        int step = IMA_STEP_TABLE[idx];
        int diff = step >> 3;
        if (nib & 1) diff += step >> 2;
        if (nib & 2) diff += step >> 1;
        if (nib & 4) diff += step;
        if (nib & 8) pred -= diff; else pred += diff;
        pred = std::clamp(pred, -32768, 32767);
        idx = std::clamp(idx + IMA_INDEX_TABLE[nib], 0, 88);
        out[i] = (int16_t)pred;
    }
}

// Pure C++ RIFF/WAVE loader supporting 8/16/24-bit PCM & 32-bit float, mono/stereo -> 8000 Hz mono S16
static bool loadWavTo8kMono(const std::string& path, std::vector<int16_t>& out, int maxSamples) {
    out.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;
    f.seekg(0, std::ios::end);
    std::streamoff fsize = f.tellg();
    if (fsize < 44 || fsize > 32 * 1024 * 1024) return false;
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf((size_t)fsize);
    f.read((char*)buf.data(), fsize);
    if (!f.good()) return false;
    if (std::memcmp(buf.data(), "RIFF", 4) != 0 || std::memcmp(buf.data() + 8, "WAVE", 4) != 0) return false;

    auto rd16 = [&](size_t off) -> uint16_t {
        return (uint16_t)buf[off] | ((uint16_t)buf[off + 1] << 8);
    };
    auto rd32 = [&](size_t off) -> uint32_t {
        return (uint32_t)buf[off] | ((uint32_t)buf[off + 1] << 8) |
               ((uint32_t)buf[off + 2] << 16) | ((uint32_t)buf[off + 3] << 24);
    };

    uint16_t audioFmt = 0, channels = 0, bitsPerSample = 0;
    uint32_t sampleRate = 0;
    size_t dataOff = 0, dataSize = 0;
    size_t pos = 12;
    while (pos + 8 <= buf.size()) {
        uint32_t csz = rd32(pos + 4);
        size_t body = pos + 8;
        if (body + csz > buf.size()) csz = (uint32_t)(buf.size() - body);
        if (std::memcmp(buf.data() + pos, "fmt ", 4) == 0 && csz >= 16) {
            audioFmt = rd16(body);
            channels = rd16(body + 2);
            sampleRate = rd32(body + 4);
            bitsPerSample = rd16(body + 14);
        } else if (std::memcmp(buf.data() + pos, "data", 4) == 0) {
            dataOff = body;
            dataSize = csz;
        }
        pos = body + csz + (csz & 1u);
    }

    if ((audioFmt != 1 && audioFmt != 3) || channels == 0 || channels > 8 ||
        sampleRate < 2000 || sampleRate > 192000 || dataSize == 0) return false;
    int bytesPerSamp = bitsPerSample / 8;
    if (audioFmt == 1 && bytesPerSamp != 1 && bytesPerSamp != 2 && bytesPerSamp != 3) return false;
    if (audioFmt == 3 && bytesPerSamp != 4) return false;

    size_t frameStride = (size_t)channels * (size_t)bytesPerSamp;
    size_t srcFrames = dataSize / frameStride;
    if (srcFrames == 0) return false;

    auto readMono = [&](size_t fi) -> double {
        size_t base = dataOff + fi * frameStride;
        double acc = 0.0;
        for (uint16_t ch = 0; ch < channels; ++ch) {
            size_t o = base + (size_t)ch * (size_t)bytesPerSamp;
            double v = 0.0;
            if (audioFmt == 1 && bytesPerSamp == 1) {
                v = ((int)buf[o] - 128) * 256.0;
            } else if (audioFmt == 1 && bytesPerSamp == 2) {
                int16_t s = (int16_t)rd16(o);
                v = (double)s;
            } else if (audioFmt == 1 && bytesPerSamp == 3) {
                int32_t s = (int32_t)((uint32_t)buf[o] | ((uint32_t)buf[o + 1] << 8) | ((uint32_t)buf[o + 2] << 16));
                if (s & 0x800000) s |= ~0xFFFFFF;
                v = (double)(s >> 8);
            } else if (audioFmt == 3 && bytesPerSamp == 4) {
                float fv = 0.0f;
                std::memcpy(&fv, buf.data() + o, 4);
                v = std::clamp((double)fv, -1.0, 1.0) * 32767.0;
            }
            acc += v;
        }
        return acc / (double)channels;
    };

    double ratio = (double)sampleRate / (double)AUDIO_RATE;
    size_t outCount = (size_t)std::floor((double)srcFrames / ratio);
    if (outCount == 0) return false;
    if ((int)outCount > maxSamples) outCount = (size_t)maxSamples;
    out.resize(outCount);

    for (size_t i = 0; i < outCount; ++i) {
        double srcPos = (double)i * ratio;
        size_t i0 = (size_t)srcPos;
        double frac = srcPos - (double)i0;
        double s0 = readMono(std::min(i0, srcFrames - 1));
        double s1 = readMono(std::min(i0 + 1, srcFrames - 1));
        double s = s0 + (s1 - s0) * frac;
        out[i] = (int16_t)std::clamp((int)std::round(s), -32767, 32767);
    }
    return true;
}

struct AudioVoice {
    std::vector<int16_t> samples;
    double pos = 0.0;
    bool active = false;
    bool loop = false;
};

struct AudioEngine {
    SDL_AudioDeviceID playDev = 0;
    int playFreq = 48000;
    int playChannels = 2;
    SDL_AudioFormat playFormat = AUDIO_S16SYS;
    AudioVoice bgmVoice;
    AudioVoice sfxVoices[MAX_SE_SLOTS + 1]; // 0..7 = SE1..SE8, 8 = preview voice

    SDL_AudioDeviceID capDev = 0;
    int capFreq = 48000;
    int capChannels = 2;
    bool recording = false;
    bool recAutoStopped = false;
    int recMaxSamples = MAX_SE_SAMPLES;
    double recAccum = 0.0;
    double recSum = 0.0;
    int recSumCount = 0;
    float recLevel = 0.0f;
    std::vector<int16_t> recSamples;

    static void playCallback(void* userdata, Uint8* stream, int len) {
        auto* ae = static_cast<AudioEngine*>(userdata);
        std::memset(stream, 0, (size_t)len);
        int ch = std::max(1, ae->playChannels);
        bool isFloat = (ae->playFormat == AUDIO_F32SYS);
        int bytesPerSample = isFloat ? 4 : 2;
        int frames = len / (bytesPerSample * ch);
        double step = (double)AUDIO_RATE / (double)std::max(8000, ae->playFreq);

        auto mixVoice = [&](AudioVoice& v) -> int {
            if (!v.active || v.samples.empty()) return 0;
            size_t n = v.samples.size();
            size_t idx0 = (size_t)v.pos;
            if (idx0 >= n) {
                if (v.loop) {
                    v.pos = std::fmod(v.pos, (double)n);
                    idx0 = (size_t)v.pos;
                } else {
                    v.active = false;
                    return 0;
                }
            }
            size_t idx1 = (idx0 + 1 < n) ? (idx0 + 1) : (v.loop ? 0 : idx0);
            double frac = v.pos - (double)idx0;
            double s = (double)v.samples[idx0] + ((double)v.samples[idx1] - (double)v.samples[idx0]) * frac;
            v.pos += step;
            if (v.pos >= (double)n) {
                if (v.loop) v.pos -= (double)n;
                else v.active = false;
            }
            return (int)s;
        };

        if (isFloat) {
            float* out = reinterpret_cast<float*>(stream);
            for (int i = 0; i < frames; ++i) {
                int mix = mixVoice(ae->bgmVoice);
                for (int k = 0; k < MAX_SE_SLOTS + 1; ++k) mix += mixVoice(ae->sfxVoices[k]);
                float clamped = (float)std::clamp(mix, -32767, 32767) / 32768.0f;
                for (int c = 0; c < ch; ++c) out[i * ch + c] = clamped;
            }
        } else {
            int16_t* out = reinterpret_cast<int16_t*>(stream);
            for (int i = 0; i < frames; ++i) {
                int mix = mixVoice(ae->bgmVoice);
                for (int k = 0; k < MAX_SE_SLOTS + 1; ++k) mix += mixVoice(ae->sfxVoices[k]);
                int16_t clamped = (int16_t)std::clamp(mix, -32767, 32767);
                for (int c = 0; c < ch; ++c) out[i * ch + c] = clamped;
            }
        }
    }

    static void capCallback(void* userdata, Uint8* stream, int len) {
        auto* ae = static_cast<AudioEngine*>(userdata);
        if (!ae->recording) return;
        const int16_t* in = reinterpret_cast<const int16_t*>(stream);
        int ch = std::max(1, ae->capChannels);
        int frames = len / (int)(sizeof(int16_t) * (size_t)ch);
        double decimation = (double)std::max(8000, ae->capFreq) / (double)AUDIO_RATE;
        int peak = 0;

        for (int i = 0; i < frames; ++i) {
            int mono = 0;
            for (int c = 0; c < ch; ++c) mono += (int)in[i * ch + c];
            mono /= ch;
            int absv = mono < 0 ? -mono : mono;
            if (absv > peak) peak = absv;

            ae->recSum += (double)mono;
            ae->recSumCount++;
            ae->recAccum += 1.0;
            if (ae->recAccum >= decimation) {
                ae->recAccum -= decimation;
                int16_t samp = (int16_t)std::clamp((int)std::round(ae->recSum / (double)std::max(1, ae->recSumCount)), -32767, 32767);
                ae->recSum = 0.0;
                ae->recSumCount = 0;
                if ((int)ae->recSamples.size() < ae->recMaxSamples) {
                    ae->recSamples.push_back(samp);
                } else {
                    ae->recording = false;
                    ae->recAutoStopped = true;
                    break;
                }
            }
        }
        // Sensitive sqrt VU meter so quiet built-in mic levels show clearly
        double norm = std::clamp((double)peak / 8000.0, 0.0, 1.0);
        ae->recLevel = (float)std::sqrt(norm);
    }

    bool ensurePlaybackOpen() {
        if (playDev != 0) return true;
        if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) {
            if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
                fprintf(stderr, "audio: SDL_InitSubSystem failed: %s\n", SDL_GetError());
                return false;
            }
        }
        SDL_AudioSpec want{}, have{};
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 1024;
        want.callback = playCallback;
        want.userdata = this;
        playDev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (playDev == 0) {
            playDev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
        }
        if (playDev != 0) {
            playFreq = have.freq;
            playChannels = have.channels;
            playFormat = have.format;
            SDL_PauseAudioDevice(playDev, 0);
            fprintf(stderr, "audio: playback opened driver=%s freq=%d ch=%d fmt=0x%x\n",
                    SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
                    playFreq, playChannels, (unsigned)playFormat);
            return true;
        }
        fprintf(stderr, "audio: SDL_OpenAudioDevice(play) failed: %s\n", SDL_GetError());
        return false;
    }

    void initPlayback() {
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (ensurePlaybackOpen()) return;
            SDL_Delay(80);
        }
    }

    void stopAllPlayback() {
        if (!playDev) return;
        SDL_LockAudioDevice(playDev);
        bgmVoice.active = false;
        for (int k = 0; k < MAX_SE_SLOTS + 1; ++k) sfxVoices[k].active = false;
        SDL_UnlockAudioDevice(playDev);
    }

    bool startBgm(const std::vector<int16_t>& samples, bool loop = true) {
        if (!ensurePlaybackOpen()) return false;
        SDL_LockAudioDevice(playDev);
        if (samples.empty()) {
            bgmVoice.active = false;
        } else {
            bgmVoice.samples = samples;
            bgmVoice.pos = 0.0;
            bgmVoice.loop = loop;
            bgmVoice.active = true;
        }
        SDL_UnlockAudioDevice(playDev);
        return true;
    }

    bool triggerSe(int slotIdx, const std::vector<int16_t>& samples) {
        if (slotIdx < 0 || slotIdx > MAX_SE_SLOTS || samples.empty()) return false;
        if (!ensurePlaybackOpen()) return false;
        SDL_LockAudioDevice(playDev);
        sfxVoices[slotIdx].samples = samples;
        sfxVoices[slotIdx].pos = 0.0;
        sfxVoices[slotIdx].loop = false;
        sfxVoices[slotIdx].active = true;
        SDL_UnlockAudioDevice(playDev);
        return true;
    }

    static void normalizeRecordedPcm(std::vector<int16_t>& samples) {
        if (samples.empty()) return;
        // 1. Remove DC offset
        double mean = 0.0;
        for (int16_t s : samples) mean += (double)s;
        mean /= (double)samples.size();
        double peak = 0.0;
        for (int16_t& s : samples) {
            double v = (double)s - mean;
            double a = v < 0.0 ? -v : v;
            if (a > peak) peak = a;
        }
        // 2. Auto-gain boost for quiet handheld microphones (up to 24x, target peak 26000)
        if (peak < 80.0) return;
        double gain = std::min(24.0, 26000.0 / peak);
        for (int16_t& s : samples) {
            double v = ((double)s - mean) * gain;
            s = (int16_t)std::clamp((int)std::round(v), -32767, 32767);
        }
    }

    bool startRecording(int maxSamples) {
        stopRecording();
        stopAllPlayback();
        recSamples.clear();
        recSamples.reserve((size_t)std::min(maxSamples, AUDIO_RATE * 10));
        recMaxSamples = maxSamples;
        recAccum = 0.0;
        recSum = 0.0;
        recSumCount = 0;
        recLevel = 0.0f;
        recAutoStopped = false;

        SDL_AudioSpec want{}, have{};
        want.freq = 48000;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 1024;
        want.callback = capCallback;
        want.userdata = this;
        capDev = SDL_OpenAudioDevice(nullptr, 1, &want, &have, 0);
        if (capDev == 0) return false;
        capFreq = have.freq;
        capChannels = have.channels;
        recording = true;
        SDL_PauseAudioDevice(capDev, 0);
        return true;
    }

    void stopRecording() {
        if (capDev != 0) {
            SDL_LockAudioDevice(capDev);
            recording = false;
            SDL_UnlockAudioDevice(capDev);
            SDL_CloseAudioDevice(capDev);
            capDev = 0;
        }
        recording = false;
        recLevel = 0.0f;
    }

    void shutdown() {
        stopRecording();
        if (playDev != 0) {
            SDL_CloseAudioDevice(playDev);
            playDev = 0;
        }
    }
};

struct Project {
    bool paperDark = false;
    bool modeAnim = false;
    int fpsIdx = 4; // 8 FPS default (index into {1,2,4,6,8,12,15})
    std::vector<uint32_t> customPalette; // indices 5 .. 5+N-1 (max 250)
    std::vector<FrameData> frames;
    std::vector<uint8_t> frameSeMask;    // per-frame bitmask: bit 0..7 = SE1..SE8
    AudioTrack bgm;
    AudioTrack se[MAX_SE_SLOTS];

    Project() {
        FrameData blank{};
        blank.fill(0);
        frames.push_back(blank);
        frameSeMask.push_back(0);
    }

    bool hasAudio() const {
        if (!bgm.samples.empty()) return true;
        for (int k = 0; k < MAX_SE_SLOTS; ++k) if (!se[k].samples.empty()) return true;
        return false;
    }

    void syncSeMask() {
        if (frameSeMask.size() != frames.size()) frameSeMask.resize(frames.size(), 0);
    }
};

static uint32_t projectColorARGB(const Project& proj, uint8_t idx) {
    if (idx <= 4) return paletteARGB(idx, proj.paperDark);
    size_t ci = (size_t)(idx - 5);
    if (ci < proj.customPalette.size()) return proj.customPalette[ci];
    return paletteARGB(0, proj.paperDark);
}

static std::vector<uint32_t> buildProjectPalette(const Project& proj) {
    std::vector<uint32_t> pal;
    pal.reserve(5 + proj.customPalette.size());
    for (uint8_t i = 0; i < 5; ++i) pal.push_back(paletteARGB(i, proj.paperDark));
    for (uint32_t c : proj.customPalette) pal.push_back(c);
    return pal;
}

static uint8_t projectGetOrAddColor(Project& proj, uint32_t argb) {
    uint32_t rgb = argb & 0xFFFFFFu;
    for (uint8_t i = 1; i <= 4; ++i) {
        if ((paletteARGB(i, proj.paperDark) & 0xFFFFFFu) == rgb) return i;
    }
    for (size_t i = 0; i < proj.customPalette.size(); ++i) {
        if ((proj.customPalette[i] & 0xFFFFFFu) == rgb) return (uint8_t)(5 + i);
    }
    if (proj.customPalette.size() < 250) {
        proj.customPalette.push_back(0xFF000000u | rgb);
        return (uint8_t)(4 + proj.customPalette.size());
    }
    // Palette full (255 colors): pick closest existing custom color
    int bestIdx = 5;
    int bestDist = 1 << 30;
    int r0 = (rgb >> 16) & 0xFF, g0 = (rgb >> 8) & 0xFF, b0 = rgb & 0xFF;
    for (size_t i = 0; i < proj.customPalette.size(); ++i) {
        uint32_t c = proj.customPalette[i];
        int dr = r0 - (int)((c >> 16) & 0xFF);
        int dg = g0 - (int)((c >> 8) & 0xFF);
        int db = b0 - (int)(c & 0xFF);
        int d = dr * dr + dg * dg + db * db;
        if (d < bestDist) { bestDist = d; bestIdx = (int)(5 + i); }
    }
    return (uint8_t)bestIdx;
}

static uint8_t resolveSwatchToProjectInk(Project& proj, const SwatchColor& sc) {
    if (sc.defaultIdx >= 1 && sc.defaultIdx <= 4) return sc.defaultIdx;
    return projectGetOrAddColor(proj, sc.argb);
}

static bool ensureDir(const char* path) {
    struct stat st{};
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return true;
    return mkdir(path, 0755) == 0;
}

static bool saveProjectFile(const std::string& path, const Project& proj) {
    ensureDir(PROJECTS_DIR);
    std::string tmpPath = path + ".tmp";
    std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;

    const char magic[4] = { 'F', 'L', 'P', 'N' };
    f.write(magic, 4);
    uint8_t customCnt = (uint8_t)std::min<size_t>(250, proj.customPalette.size());
    bool withAudio = proj.hasAudio();
    uint8_t version = withAudio ? 3 : ((customCnt > 0) ? 2 : 1);
    uint8_t hdr[4] = {
        version,
        (uint8_t)(proj.paperDark ? 1 : 0),
        (uint8_t)std::clamp(proj.fpsIdx, 0, NUM_FPS - 1),
        (uint8_t)(proj.modeAnim ? 1 : 0)
    };
    f.write((const char*)hdr, 4);
    uint16_t dims[3] = {
        (uint16_t)std::min((size_t)MAX_FRAMES, proj.frames.size()),
        (uint16_t)CANVAS_W,
        (uint16_t)CANVAS_H
    };
    f.write((const char*)dims, sizeof(dims));

    if (version == 2 || version == 3) {
        f.write((const char*)&customCnt, 1);
        for (uint8_t ci = 0; ci < customCnt; ++ci) {
            uint32_t c = proj.customPalette[ci];
            uint8_t rgb[3] = {
                (uint8_t)((c >> 16) & 0xFF),
                (uint8_t)((c >> 8) & 0xFF),
                (uint8_t)(c & 0xFF)
            };
            f.write((const char*)rgb, 3);
        }
    }

    // Simple RLE encoding per frame: [count (1..255), value]
    std::vector<uint8_t> rle;
    rle.reserve(4096);
    for (size_t fi = 0; fi < dims[0]; ++fi) {
        rle.clear();
        const FrameData& fr = proj.frames[fi];
        int i = 0;
        while (i < CANVAS_PIXELS) {
            uint8_t v = fr[i];
            int run = 1;
            while (i + run < CANVAS_PIXELS && fr[i + run] == v && run < 255) run++;
            rle.push_back((uint8_t)run);
            rle.push_back(v);
            i += run;
        }
        uint32_t len = (uint32_t)rle.size();
        f.write((const char*)&len, sizeof(len));
        f.write((const char*)rle.data(), (std::streamsize)len);
    }

    if (version == 3) {
        const char audMagic[4] = { 'A', 'U', 'D', '1' };
        f.write(audMagic, 4);
        uint16_t sr = (uint16_t)AUDIO_RATE;
        uint8_t flagsPad[2] = { (uint8_t)MAX_SE_SLOTS, 0 };
        f.write((const char*)&sr, 2);
        f.write((const char*)flagsPad, 2);
        for (size_t fi = 0; fi < dims[0]; ++fi) {
            uint8_t m = (fi < proj.frameSeMask.size()) ? proj.frameSeMask[fi] : 0;
            f.write((const char*)&m, 1);
        }
        for (int ti = 0; ti < 1 + MAX_SE_SLOTS; ++ti) {
            const AudioTrack& tr = (ti == 0) ? proj.bgm : proj.se[ti - 1];
            size_t maxCap = (ti == 0) ? (size_t)MAX_BGM_SAMPLES : (size_t)MAX_SE_SAMPLES;
            std::vector<int16_t> trimmed;
            const std::vector<int16_t>* src = &tr.samples;
            if (src->size() > maxCap) {
                trimmed.assign(src->begin(), src->begin() + (std::ptrdiff_t)maxCap);
                src = &trimmed;
            }
            std::vector<uint8_t> adpcm;
            int16_t initPred = 0;
            uint8_t initIdx = 0;
            encodeImaAdpcm(*src, adpcm, initPred, initIdx);
            uint32_t nSamp = (uint32_t)src->size();
            uint32_t nBytes = (uint32_t)adpcm.size();
            f.write((const char*)&nSamp, 4);
            f.write((const char*)&nBytes, 4);
            if (nBytes > 0) {
                uint8_t ipPad[2] = { initIdx, 0 };
                f.write((const char*)&initPred, 2);
                f.write((const char*)ipPad, 2);
                f.write((const char*)adpcm.data(), (std::streamsize)nBytes);
            }
        }
    }
    f.flush();
    bool ok = f.good();
    f.close();
    if (!ok) {
        std::remove(tmpPath.c_str());
        return false;
    }
    if (std::rename(tmpPath.c_str(), path.c_str()) != 0) {
        std::remove(tmpPath.c_str());
        return false;
    }
    return true;
}

static bool projectHasPixels(const Project& proj) {
    for (const FrameData& fr : proj.frames) {
        for (uint8_t px : fr) {
            if (px != 0) return true;
        }
    }
    return false;
}

static bool saveSafetyBackup(const Project& proj) {
    if (!projectHasPixels(proj)) return false;
    bool ok1 = saveProjectFile(AUTOSAVE_PATH, proj);
    bool ok2 = saveProjectFile(BACKUP_CLEAR_PATH, proj);
    return ok1 || ok2;
}

static bool loadProjectFile(const std::string& path, Project& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;

    char magic[4] = {};
    f.read(magic, 4);
    if (!f.good() || std::memcmp(magic, "FLPN", 4) != 0) return false;

    uint8_t hdr[4] = {};
    f.read((char*)hdr, 4);
    if (!f.good() || (hdr[0] != 1 && hdr[0] != 2 && hdr[0] != 3)) return false;

    uint16_t dims[3] = {};
    f.read((char*)dims, sizeof(dims));
    if (!f.good() || dims[0] == 0 || dims[0] > MAX_FRAMES || dims[1] != CANVAS_W || dims[2] != CANVAS_H) {
        return false;
    }

    Project p;
    p.paperDark = (hdr[1] != 0);
    p.fpsIdx = std::clamp((int)hdr[2], 0, NUM_FPS - 1);
    p.modeAnim = (hdr[3] != 0);
    p.frames.clear();
    p.frameSeMask.clear();

    if (hdr[0] == 2 || hdr[0] == 3) {
        uint8_t customCnt = 0;
        f.read((char*)&customCnt, 1);
        if (!f.good() || customCnt > 250) return false;
        p.customPalette.reserve(customCnt);
        for (uint8_t ci = 0; ci < customCnt; ++ci) {
            uint8_t rgb[3] = {};
            f.read((char*)rgb, 3);
            if (!f.good()) return false;
            p.customPalette.push_back(0xFF000000u | ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | (uint32_t)rgb[2]);
        }
    }
    uint8_t maxIdx = (uint8_t)(4 + p.customPalette.size());

    for (uint16_t fi = 0; fi < dims[0]; ++fi) {
        uint32_t len = 0;
        f.read((char*)&len, sizeof(len));
        if (!f.good() || len == 0 || len > (uint32_t)(CANVAS_PIXELS * 2 + 16) || (len & 1u) != 0) {
            return false;
        }
        std::vector<uint8_t> rle(len);
        f.read((char*)rle.data(), (std::streamsize)len);
        if (!f.good()) return false;

        FrameData fr{};
        fr.fill(0);
        int pos = 0;
        for (uint32_t j = 0; j + 1 < len && pos < CANVAS_PIXELS; j += 2) {
            uint8_t cnt = rle[j];
            uint8_t val = rle[j + 1];
            if (val > maxIdx) val = 0;
            for (int c = 0; c < cnt && pos < CANVAS_PIXELS; ++c) {
                fr[pos++] = val;
            }
        }
        p.frames.push_back(fr);
    }
    if (p.frames.empty()) return false;
    p.frameSeMask.assign(p.frames.size(), 0);

    if (hdr[0] == 3) {
        char audMagic[4] = {};
        f.read(audMagic, 4);
        if (f.good() && std::memcmp(audMagic, "AUD1", 4) == 0) {
            uint16_t sr = 0;
            uint8_t flagsPad[2] = {};
            f.read((char*)&sr, 2);
            f.read((char*)flagsPad, 2);
            f.read((char*)p.frameSeMask.data(), (std::streamsize)p.frameSeMask.size());
            int seCnt = (flagsPad[0] == 0) ? 3 : std::clamp((int)flagsPad[0], 1, MAX_SE_SLOTS);
            for (int ti = 0; ti < 1 + seCnt && f.good(); ++ti) {
                AudioTrack& tr = (ti == 0) ? p.bgm : p.se[ti - 1];
                uint32_t maxCap = (ti == 0) ? (uint32_t)MAX_BGM_SAMPLES : (uint32_t)MAX_SE_SAMPLES;
                uint32_t nSamp = 0, nBytes = 0;
                f.read((char*)&nSamp, 4);
                f.read((char*)&nBytes, 4);
                if (!f.good()) break;
                if (nBytes > 0 && nSamp <= maxCap && nBytes <= (maxCap + 1) / 2 + 4) {
                    int16_t initPred = 0;
                    uint8_t ipPad[2] = {};
                    f.read((char*)&initPred, 2);
                    f.read((char*)ipPad, 2);
                    std::vector<uint8_t> adpcm(nBytes);
                    f.read((char*)adpcm.data(), (std::streamsize)nBytes);
                    if (f.good()) {
                        decodeImaAdpcm(adpcm, nSamp, initPred, ipPad[0], tr.samples);
                    }
                }
            }
        }
    }

    out = std::move(p);
    return true;
}

static std::string makeTimestampString() {
    std::time_t now = std::time(nullptr);
    std::tm tmBuf{};
    localtime_r(&now, &tmBuf);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tmBuf);
    return std::string(buf);
}

static std::string resolveExportDir() {
    struct stat st{};
    if (stat(SCREENSHOTS_DIR, &st) == 0 && S_ISDIR(st.st_mode)) return SCREENSHOTS_DIR;
    ensureDir("exports");
    return "exports";
}

static uint32_t crc32Calc(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static void appendBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((uint8_t)((v >> 24) & 0xFF));
    out.push_back((uint8_t)((v >> 16) & 0xFF));
    out.push_back((uint8_t)((v >> 8) & 0xFF));
    out.push_back((uint8_t)(v & 0xFF));
}

static void appendPngChunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& payload) {
    appendBE32(out, (uint32_t)payload.size());
    size_t typePos = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    uint32_t crc = crc32Calc(out.data() + typePos, 4 + payload.size());
    appendBE32(out, crc);
}

// Dependency-free lossless indexed PNG writer (4-bit for <=16 colors, 8-bit for >16 colors)
static bool writeIndexedPng(const std::string& path, const std::vector<uint8_t>& idxPixels, int w, int h,
                            const std::vector<uint32_t>& pal) {
    if (w <= 0 || h <= 0 || (w & 1) != 0 || (int)idxPixels.size() < w * h || pal.empty() || pal.size() > 256) return false;

    bool use8Bit = (pal.size() > 16);
    std::vector<uint8_t> raw;
    size_t rowBytes = 1 + (use8Bit ? (size_t)w : (size_t)(w / 2));
    raw.reserve((size_t)h * rowBytes);
    for (int y = 0; y < h; ++y) {
        raw.push_back(0x00); // filter type None
        const uint8_t* row = idxPixels.data() + (size_t)y * (size_t)w;
        if (use8Bit) {
            raw.insert(raw.end(), row, row + w);
        } else {
            for (int x = 0; x < w; x += 2) {
                uint8_t p0 = row[x] & 0x0Fu;
                uint8_t p1 = row[x + 1] & 0x0Fu;
                raw.push_back((uint8_t)((p0 << 4) | p1));
            }
        }
    }

    // Wrap raw scanlines in RFC 1950 zlib stream with stored DEFLATE blocks
    std::vector<uint8_t> zdata;
    zdata.reserve(raw.size() + (raw.size() / 65535 + 2) * 5 + 6);
    zdata.push_back(0x78);
    zdata.push_back(0x01);
    size_t offset = 0;
    while (offset < raw.size()) {
        size_t chunk = std::min((size_t)65535, raw.size() - offset);
        bool isLast = (offset + chunk >= raw.size());
        zdata.push_back(isLast ? 0x01 : 0x00);
        uint16_t len = (uint16_t)chunk;
        uint16_t nlen = (uint16_t)(~len);
        zdata.push_back((uint8_t)(len & 0xFF));
        zdata.push_back((uint8_t)((len >> 8) & 0xFF));
        zdata.push_back((uint8_t)(nlen & 0xFF));
        zdata.push_back((uint8_t)((nlen >> 8) & 0xFF));
        zdata.insert(zdata.end(), raw.begin() + (std::ptrdiff_t)offset, raw.begin() + (std::ptrdiff_t)(offset + chunk));
        offset += chunk;
    }
    uint32_t s1 = 1, s2 = 0;
    for (uint8_t b : raw) {
        s1 = (s1 + b) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    appendBE32(zdata, (s2 << 16) | s1);

    std::vector<uint8_t> png;
    png.reserve(zdata.size() + 128 + pal.size() * 3);
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    png.insert(png.end(), sig, sig + 8);

    std::vector<uint8_t> ihdr;
    appendBE32(ihdr, (uint32_t)w);
    appendBE32(ihdr, (uint32_t)h);
    ihdr.push_back(use8Bit ? 8 : 4); // 4-bit or 8-bit indexed
    ihdr.push_back(3);               // color type: indexed
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    appendPngChunk(png, "IHDR", ihdr);

    std::vector<uint8_t> plte;
    plte.reserve(pal.size() * 3);
    for (uint32_t c : pal) {
        plte.push_back((uint8_t)((c >> 16) & 0xFF));
        plte.push_back((uint8_t)((c >> 8) & 0xFF));
        plte.push_back((uint8_t)(c & 0xFF));
    }
    appendPngChunk(png, "PLTE", plte);
    appendPngChunk(png, "IDAT", zdata);
    appendPngChunk(png, "IEND", {});

    std::string tmpPath = path + ".tmp";
    std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    f.write((const char*)png.data(), (std::streamsize)png.size());
    f.flush();
    bool ok = f.good();
    f.close();
    if (!ok) { std::remove(tmpPath.c_str()); return false; }
    if (std::rename(tmpPath.c_str(), path.c_str()) != 0) { std::remove(tmpPath.c_str()); return false; }
    return true;
}

static bool exportFramePng(const Project& proj, int frameIdx, std::string& outPath) {
    outPath = resolveExportDir() + "/flipnote_" + makeTimestampString() + ".png";
    const FrameData& fr = proj.frames[std::clamp(frameIdx, 0, (int)proj.frames.size() - 1)];
    const int w = CANVAS_W * 2, h = CANVAS_H * 2;
    std::vector<uint8_t> pix((size_t)w * (size_t)h, 0);
    for (int y = 0; y < CANVAS_H; ++y) {
        for (int x = 0; x < CANVAS_W; ++x) {
            uint8_t v = fr[y * CANVAS_W + x];
            int dx = x * 2, dy = y * 2;
            pix[dy * w + dx] = v;
            pix[dy * w + dx + 1] = v;
            pix[(dy + 1) * w + dx] = v;
            pix[(dy + 1) * w + dx + 1] = v;
        }
    }
    return writeIndexedPng(outPath, pix, w, h, buildProjectPalette(proj));
}

static bool exportSpriteSheetPng(const Project& proj, std::string& outPath) {
    outPath = resolveExportDir() + "/flipnote_sheet_" + makeTimestampString() + ".png";
    int n = (int)proj.frames.size();
    int cols = std::min(n, 5);
    int rows = (n + cols - 1) / cols;
    int w = cols * CANVAS_W;
    int h = rows * CANVAS_H;
    std::vector<uint8_t> pix((size_t)w * (size_t)h, 0);
    for (int i = 0; i < n; ++i) {
        int ox = (i % cols) * CANVAS_W;
        int oy = (i / cols) * CANVAS_H;
        const FrameData& fr = proj.frames[i];
        for (int y = 0; y < CANVAS_H; ++y) {
            std::memcpy(pix.data() + (size_t)(oy + y) * (size_t)w + (size_t)ox,
                        fr.data() + (size_t)y * (size_t)CANVAS_W, CANVAS_W);
        }
    }
    return writeIndexedPng(outPath, pix, w, h, buildProjectPalette(proj));
}

// Dependency-free animated GIF89a (LZW) encoder at 2x (512x384), dynamic 8..256 color palette
static bool exportAnimGif(const Project& proj, std::string& outPath) {
    outPath = resolveExportDir() + "/flipnote_" + makeTimestampString() + ".gif";
    const int w = CANVAS_W * 2, h = CANVAS_H * 2;
    std::vector<uint32_t> pal = buildProjectPalette(proj);
    int bits = 3;
    while (bits < 8 && (1 << bits) < (int)pal.size()) bits++;
    int gctSize = 1 << bits;
    int mask = gctSize - 1;

    std::vector<uint8_t> out;
    out.reserve(65536);

    auto pushLE16 = [&](uint16_t v) {
        out.push_back((uint8_t)(v & 0xFF));
        out.push_back((uint8_t)((v >> 8) & 0xFF));
    };

    // GIF89a header + Logical Screen Descriptor
    const char hdr[6] = { 'G', 'I', 'F', '8', '9', 'a' };
    out.insert(out.end(), hdr, hdr + 6);
    pushLE16((uint16_t)w);
    pushLE16((uint16_t)h);
    out.push_back((uint8_t)(0xF0 | (bits - 1))); // GCT flag=1, 8-bit color res, size=2^bits
    out.push_back(0x00);
    out.push_back(0x00);

    for (int i = 0; i < gctSize; ++i) {
        if (i < (int)pal.size()) {
            uint32_t c = pal[i];
            out.push_back((uint8_t)((c >> 16) & 0xFF));
            out.push_back((uint8_t)((c >> 8) & 0xFF));
            out.push_back((uint8_t)(c & 0xFF));
        } else {
            out.push_back(0); out.push_back(0); out.push_back(0);
        }
    }

    // Netscape 2.0 Application Extension (loop forever)
    static const uint8_t netscape[19] = {
        0x21, 0xFF, 0x0B,
        'N','E','T','S','C','A','P','E','2','.','0',
        0x03, 0x01, 0x00, 0x00, 0x00
    };
    out.insert(out.end(), netscape, netscape + sizeof(netscape));

    uint16_t delayCs = (uint16_t)std::max(1, (int)std::round(100.0 / (double)FPS_OPTIONS[proj.fpsIdx]));
    const int minCodeSize = bits;
    const int clearCode = 1 << minCodeSize;
    const int eoiCode = clearCode + 1;
    std::vector<int16_t> dict((size_t)4096 * (size_t)gctSize, -1);

    for (const FrameData& fr : proj.frames) {
        // Graphic Control Extension
        out.push_back(0x21);
        out.push_back(0xF9);
        out.push_back(0x04);
        out.push_back(0x04); // disposal method 1
        pushLE16(delayCs);
        out.push_back(0x00);
        out.push_back(0x00);

        // Image Descriptor
        out.push_back(0x2C);
        pushLE16(0); pushLE16(0);
        pushLE16((uint16_t)w); pushLE16((uint16_t)h);
        out.push_back(0x00);

        out.push_back((uint8_t)minCodeSize);

        uint32_t bitBuf = 0;
        int bitCnt = 0;
        std::vector<uint8_t> sub;
        sub.reserve(255);
        auto flushSub = [&]() {
            if (!sub.empty()) {
                out.push_back((uint8_t)sub.size());
                out.insert(out.end(), sub.begin(), sub.end());
                sub.clear();
            }
        };
        auto emitCode = [&](int code, int nbits) {
            bitBuf |= ((uint32_t)code << bitCnt);
            bitCnt += nbits;
            while (bitCnt >= 8) {
                sub.push_back((uint8_t)(bitBuf & 0xFF));
                bitBuf >>= 8;
                bitCnt -= 8;
                if (sub.size() == 255) flushSub();
            }
        };

        std::fill(dict.begin(), dict.end(), (int16_t)-1);
        int codeSize = minCodeSize + 1;
        int nextCode = eoiCode + 1;
        emitCode(clearCode, codeSize);

        int prefix = fr[0] & mask;
        for (int y = 0; y < h; ++y) {
            const uint8_t* srcRow = fr.data() + (size_t)(y / 2) * (size_t)CANVAS_W;
            int startX = (y == 0) ? 1 : 0;
            for (int x = startX; x < w; ++x) {
                int k = srcRow[x / 2] & mask;
                int16_t nxt = dict[(size_t)prefix * (size_t)gctSize + (size_t)k];
                if (nxt >= 0) {
                    prefix = nxt;
                } else {
                    emitCode(prefix, codeSize);
                    if (nextCode < 4096) {
                        dict[(size_t)prefix * (size_t)gctSize + (size_t)k] = (int16_t)nextCode++;
                        if (nextCode > (1 << codeSize) && codeSize < 12) {
                            codeSize++;
                        }
                    } else {
                        emitCode(clearCode, codeSize);
                        std::fill(dict.begin(), dict.end(), (int16_t)-1);
                        codeSize = minCodeSize + 1;
                        nextCode = eoiCode + 1;
                    }
                    prefix = k;
                }
            }
        }
        emitCode(prefix, codeSize);
        emitCode(eoiCode, codeSize);
        if (bitCnt > 0) sub.push_back((uint8_t)(bitBuf & 0xFF));
        flushSub();
        out.push_back(0x00); // block terminator
    }

    out.push_back(0x3B); // GIF trailer

    std::string tmpPath = outPath + ".tmp";
    std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return false;
    f.write((const char*)out.data(), (std::streamsize)out.size());
    f.flush();
    bool ok = f.good();
    f.close();
    if (!ok) { std::remove(tmpPath.c_str()); return false; }
    if (std::rename(tmpPath.c_str(), outPath.c_str()) != 0) { std::remove(tmpPath.c_str()); return false; }
    return true;
}

static bool exportFrameBmp(const Project& proj, int frameIdx, std::string& outPath) {
    outPath = resolveExportDir() + "/flipnote_" + makeTimestampString() + ".bmp";
    const FrameData& fr = proj.frames[std::clamp(frameIdx, 0, (int)proj.frames.size() - 1)];

    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(0, CANVAS_W * 2, CANVAS_H * 2, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return false;
    uint32_t* pix = (uint32_t*)surf->pixels;
    int pitchPx = surf->pitch / 4;
    for (int y = 0; y < CANVAS_H; ++y) {
        for (int x = 0; x < CANVAS_W; ++x) {
            uint32_t c = projectColorARGB(proj, fr[y * CANVAS_W + x]);
            int dx = x * 2, dy = y * 2;
            pix[dy * pitchPx + dx] = c;
            pix[dy * pitchPx + dx + 1] = c;
            pix[(dy + 1) * pitchPx + dx] = c;
            pix[(dy + 1) * pitchPx + dx + 1] = c;
        }
    }
    int rc = SDL_SaveBMP(surf, outPath.c_str());
    SDL_FreeSurface(surf);
    return rc == 0;
}

struct GalleryConfig {
    std::string serverUrl = "https://flipnote.apo.co.pl";
    std::string nick = "RGDSUser";
    std::string deviceId;
    bool darkMode = false;
    std::array<SwatchColor, 4> recentColors = {{
        { 1, 0 }, { 2, 0 }, { 3, 0 }, { 4, 0 }
    }};
    std::array<uint32_t, 8> customSlots = {{ 0, 0, 0, 0, 0, 0, 0, 0 }};
};

struct GalleryPost {
    int id = 0;
    std::string title;
    std::string author;
    int frames = 1;
    int fps = 8;
    bool paperDark = false;
    int stars = 0;
    long long createdTs = 0;
    bool isMine = false;
    bool starred = false;
};

static std::string trimWhitespace(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

static std::string generateDeviceId() {
    uint8_t buf[8] = {};
    std::ifstream r("/dev/urandom", std::ios::binary);
    if (r.is_open()) {
        r.read((char*)buf, sizeof(buf));
    } else {
        uint64_t seed = (uint64_t)std::time(nullptr) ^ ((uint64_t)getpid() << 20);
        std::memcpy(buf, &seed, sizeof(buf));
    }
    std::ostringstream o;
    o << "rgds_";
    for (uint8_t b : buf) {
        o << std::hex << std::setw(2) << std::setfill('0') << (int)b;
    }
    return o.str();
}

static bool saveGalleryConfig(const GalleryConfig& cfg) {
    std::string tmp = std::string(GALLERY_CONF_PATH) + ".tmp";
    std::ofstream f(tmp, std::ios::trunc);
    if (!f.is_open()) return false;
    f << "# RGDS Flipnote Gallery config\n"
      << "server=" << cfg.serverUrl << "\n"
      << "nick=" << cfg.nick << "\n"
      << "device_id=" << cfg.deviceId << "\n"
      << "dark_mode=" << (cfg.darkMode ? "1" : "0") << "\n"
      << "recent=";
    for (int i = 0; i < 4; ++i) {
        if (i > 0) f << ",";
        if (cfg.recentColors[i].defaultIdx >= 1 && cfg.recentColors[i].defaultIdx <= 4) {
            f << "d" << (int)cfg.recentColors[i].defaultIdx;
        } else {
            f << argbToHex(cfg.recentColors[i].argb);
        }
    }
    f << "\n";
    for (int i = 0; i < 8; ++i) {
        f << "slot" << i << "=" << (cfg.customSlots[i] ? argbToHex(cfg.customSlots[i]) : "") << "\n";
    }
    f.flush();
    bool ok = f.good();
    f.close();
    if (!ok) { std::remove(tmp.c_str()); return false; }
    return std::rename(tmp.c_str(), GALLERY_CONF_PATH) == 0;
}

static GalleryConfig loadGalleryConfig() {
    GalleryConfig cfg;
    std::ifstream f(GALLERY_CONF_PATH);
    std::string line;
    while (std::getline(f, line)) {
        std::string t = trimWhitespace(line);
        if (t.empty() || t[0] == '#') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trimWhitespace(t.substr(0, eq));
        std::string v = trimWhitespace(t.substr(eq + 1));
        if (k == "server" && !v.empty()) cfg.serverUrl = v;
        else if (k == "nick" && !v.empty()) cfg.nick = v;
        else if (k == "device_id" && !v.empty()) cfg.deviceId = v;
        else if (k == "dark_mode") cfg.darkMode = (v == "1" || v == "true");
        else if (k == "recent" && !v.empty()) {
            std::stringstream ss(v);
            std::string tok;
            int idx = 0;
            while (std::getline(ss, tok, ',') && idx < 4) {
                tok = trimWhitespace(tok);
                uint32_t parsed = 0;
                if (tok.size() == 2 && tok[0] == 'd' && tok[1] >= '1' && tok[1] <= '4') {
                    cfg.recentColors[idx] = SwatchColor{ (uint8_t)(tok[1] - '0'), 0 };
                } else if (parseHexARGB(tok, parsed)) {
                    cfg.recentColors[idx] = SwatchColor{ 0, parsed };
                }
                idx++;
            }
        } else if (k.rfind("slot", 0) == 0 && k.size() == 5 && k[4] >= '0' && k[4] <= '7') {
            int si = k[4] - '0';
            uint32_t parsed = 0;
            cfg.customSlots[si] = parseHexARGB(v, parsed) ? parsed : 0;
        }
    }
    while (!cfg.serverUrl.empty() && cfg.serverUrl.back() == '/') cfg.serverUrl.pop_back();
    if (cfg.deviceId.size() < 6) {
        cfg.deviceId = generateDeviceId();
        saveGalleryConfig(cfg);
    }
    return cfg;
}

// Safe curl invocation via fork + execvp (zero shell interpretation)
static bool runCurl(const std::vector<std::string>& extraArgs, std::string& outBody) {
    outBody.clear();
    int pipefd[2];
    if (pipe(pipefd) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        FILE* dn = std::fopen("/dev/null", "w");
        if (dn) {
            dup2(fileno(dn), STDERR_FILENO);
            std::fclose(dn);
        }
        std::vector<std::string> args = {
            "curl", "-sS", "-L", "-f",
            "--connect-timeout", "5",
            "--max-time", "45"
        };
        args.insert(args.end(), extraArgs.begin(), extraArgs.end());
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp("curl", argv.data());
        _exit(127);
    }

    close(pipefd[1]);
    char buf[1024];
    ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
        outBody.append(buf, (size_t)n);
        if (outBody.size() > 512 * 1024) break;
    }
    close(pipefd[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool galleryFetchPosts(const GalleryConfig& cfg, const std::string& sortMode, std::vector<GalleryPost>& out) {
    out.clear();
    std::string url = cfg.serverUrl + "/api/posts.tsv?sort=" + sortMode + "&device=" + cfg.deviceId + "&limit=40";
    std::string body;
    if (!runCurl({ url }, body)) return false;

    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.empty()) continue;
        std::vector<std::string> cols;
        std::stringstream ls(line);
        std::string item;
        while (std::getline(ls, item, '\t')) cols.push_back(item);
        if (cols.size() < 9) continue;
        try {
            GalleryPost hp;
            hp.id = std::stoi(cols[0]);
            hp.title = cols[1];
            hp.author = cols[2];
            hp.frames = std::stoi(cols[3]);
            hp.fps = std::stoi(cols[4]);
            hp.paperDark = (std::stoi(cols[5]) != 0);
            hp.stars = std::stoi(cols[6]);
            hp.createdTs = std::stoll(cols[7]);
            hp.isMine = (std::stoi(cols[8]) != 0);
            hp.starred = (cols.size() >= 10 && std::stoi(cols[9]) != 0);
            out.push_back(std::move(hp));
        } catch (...) {}
    }
    return true;
}

static bool galleryDownloadFlp(const GalleryConfig& cfg, int postId, std::string& localPath) {
    localPath = "/tmp/gallery_cache_" + std::to_string(postId) + ".flp";
    struct stat st{};
    if (stat(localPath.c_str(), &st) == 0 && st.st_size >= 18) return true;
    std::string tmpPath = localPath + ".tmp";
    std::string url = cfg.serverUrl + "/api/posts/" + std::to_string(postId) + "/file";
    std::string dummy;
    if (!runCurl({ "-o", tmpPath, url }, dummy)) {
        std::remove(tmpPath.c_str());
        return false;
    }
    if (std::rename(tmpPath.c_str(), localPath.c_str()) != 0) {
        std::remove(tmpPath.c_str());
        return false;
    }
    return true;
}

static bool galleryUploadFlp(const GalleryConfig& cfg, const Project& proj, const std::string& title, std::string& outId) {
    const std::string upPath = "/tmp/gallery_upload.flp";
    if (!saveProjectFile(upPath, proj)) return false;
    std::string body;
    bool ok = runCurl({
        "-X", "POST",
        "-H", "X-Device-Id: " + cfg.deviceId,
        "-H", "X-Author: " + cfg.nick,
        "-H", "X-Title: " + title,
        "--data-binary", "@" + upPath,
        cfg.serverUrl + "/api/posts"
    }, body);
    std::remove(upPath.c_str());
    if (!ok) return false;
    size_t tab = body.find('\t');
    if (body.rfind("OK\t", 0) == 0 && tab != std::string::npos) {
        outId = trimWhitespace(body.substr(tab + 1));
        return true;
    }
    return false;
}

static bool galleryStarPost(const GalleryConfig& cfg, int postId, int& outStars, bool& outStarred) {
    outStarred = false;
    std::string body;
    bool ok = runCurl({
        "-X", "POST",
        "-H", "X-Device-Id: " + cfg.deviceId,
        cfg.serverUrl + "/api/posts/" + std::to_string(postId) + "/star"
    }, body);
    if (!ok) return false;
    size_t tab = body.find('\t');
    if (tab == std::string::npos) return false;
    std::string status = trimWhitespace(body.substr(0, tab));
    outStarred = (status == "STARRED" || status == "OK");
    try { outStars = std::stoi(trimWhitespace(body.substr(tab + 1))); } catch (...) { return false; }
    return true;
}

static bool galleryReportPost(const GalleryConfig& cfg, int postId) {
    std::string body;
    return runCurl({
        "-X", "POST",
        "-H", "X-Device-Id: " + cfg.deviceId,
        cfg.serverUrl + "/api/posts/" + std::to_string(postId) + "/report"
    }, body);
}

static bool galleryDeletePost(const GalleryConfig& cfg, int postId) {
    std::string body;
    return runCurl({
        "-X", "DELETE",
        "-H", "X-Device-Id: " + cfg.deviceId,
        cfg.serverUrl + "/api/posts/" + std::to_string(postId)
    }, body);
}

static bool galleryTestHealth(const GalleryConfig& cfg) {
    std::string body;
    return runCurl({ cfg.serverUrl + "/api/health" }, body) && trimWhitespace(body) == "ok";
}

struct SoundSearchItem {
    int id = 0;
    std::string name;
    std::string durationStr;
    std::string user;
};

static std::string urlEncodeSimple(const std::string& s) {
    std::ostringstream o;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            o << (char)c;
        } else if (c == ' ') {
            o << "%20";
        } else {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%%%02X", (unsigned)c);
            o << buf;
        }
    }
    return o.str();
}

static bool gallerySearchSounds(const GalleryConfig& cfg, const std::string& query, int maxSec,
                                std::vector<SoundSearchItem>& out) {
    out.clear();
    std::string url = cfg.serverUrl + "/api/sounds/search.tsv?q=" + urlEncodeSimple(query) +
                      "&max_sec=" + std::to_string(maxSec);
    std::string body;
    if (!runCurl({ url }, body)) return false;
    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.empty()) continue;
        std::vector<std::string> cols;
        std::stringstream ls(line);
        std::string item;
        while (std::getline(ls, item, '\t')) cols.push_back(item);
        if (cols.size() < 4) continue;
        try {
            SoundSearchItem si;
            si.id = std::stoi(cols[0]);
            si.name = cols[1];
            si.durationStr = cols[2];
            si.user = cols[3];
            out.push_back(std::move(si));
        } catch (...) {}
    }
    return true;
}

static bool galleryDownloadSoundWav(const GalleryConfig& cfg, int soundId, int maxSec, std::string& outPath) {
    outPath = "/tmp/gallery_sfx_" + std::to_string(soundId) + "_" + std::to_string(maxSec) + ".wav";
    struct stat st{};
    if (stat(outPath.c_str(), &st) == 0 && st.st_size > 44) return true;
    std::string tmpPath = outPath + ".tmp";
    std::string url = cfg.serverUrl + "/api/sounds/" + std::to_string(soundId) + ".wav?max_sec=" + std::to_string(maxSec);
    std::string dummy;
    if (!runCurl({ "-o", tmpPath, url }, dummy)) {
        std::remove(tmpPath.c_str());
        return false;
    }
    if (std::rename(tmpPath.c_str(), outPath.c_str()) != 0) {
        std::remove(tmpPath.c_str());
        return false;
    }
    return true;
}

static std::vector<std::string> scanLocalWavs() {
    std::vector<std::string> files;
    ensureDir(SOUNDS_DIR);
    DIR* d = opendir(SOUNDS_DIR);
    if (!d) return files;
    while (struct dirent* ent = readdir(d)) {
        std::string name(ent->d_name);
        if (name.size() < 5) continue;
        std::string ext = name.substr(name.size() - 4);
        for (char& c : ext) c = (char)std::tolower((unsigned char)c);
        if (ext != ".wav") continue;
        std::string full = std::string(SOUNDS_DIR) + "/" + name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) files.push_back(name);
    }
    closedir(d);
    std::sort(files.begin(), files.end());
    return files;
}

struct GalleryItem {
    std::string filename;
    std::string fullPath;
    time_t mtime = 0;
    int frameCount = 1;
    bool modeAnim = false;
};

static std::vector<GalleryItem> scanProjects() {
    std::vector<GalleryItem> items;
    ensureDir(PROJECTS_DIR);
    DIR* d = opendir(PROJECTS_DIR);
    if (!d) return items;
    while (struct dirent* ent = readdir(d)) {
        std::string name(ent->d_name);
        if (name.size() < 5 || name.substr(name.size() - 4) != ".flp") continue;
        std::string full = std::string(PROJECTS_DIR) + "/" + name;
        struct stat st{};
        if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        GalleryItem gi;
        gi.filename = name;
        gi.fullPath = full;
        gi.mtime = st.st_mtime;
        std::ifstream f(full, std::ios::binary);
        if (f.is_open()) {
            char magic[4] = {};
            uint8_t hdr[4] = {};
            uint16_t dims[3] = {};
            f.read(magic, 4);
            f.read((char*)hdr, 4);
            f.read((char*)dims, sizeof(dims));
            if (f.good() && std::memcmp(magic, "FLPN", 4) == 0 && (hdr[0] == 1 || hdr[0] == 2 || hdr[0] == 3)) {
                gi.modeAnim = (hdr[3] != 0);
                gi.frameCount = dims[0];
                items.push_back(gi);
            }
        }
    }
    closedir(d);
    std::sort(items.begin(), items.end(), [](const GalleryItem& a, const GalleryItem& b) {
        return a.mtime > b.mtime;
    });
    return items;
}

static void drawText(SDL_Renderer* ren, TTF_Font* font, const std::string& text, int x, int y, SDL_Color col) {
    if (!font || text.empty()) return;
    SDL_Surface* surf = TTF_RenderUTF8_Blended(font, text.c_str(), col);
    if (!surf) return;
    SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, surf);
    SDL_Rect dst{ x, y, surf->w, surf->h };
    SDL_RenderCopy(ren, tex, nullptr, &dst);
    SDL_DestroyTexture(tex);
    SDL_FreeSurface(surf);
}

static void drawTextCentered(SDL_Renderer* ren, TTF_Font* font, const std::string& text, SDL_Rect r, SDL_Color col) {
    if (!font || text.empty()) return;
    int tw = 0, th = 0;
    TTF_SizeUTF8(font, text.c_str(), &tw, &th);
    drawText(ren, font, text, r.x + (r.w - tw) / 2, r.y + (r.h - th) / 2, col);
}

struct UiTheme {
    bool dark = false;
    SDL_Color deskBg;
    SDL_Color deskDot;
    SDL_Color cardBg;
    SDL_Color cardSelBg;
    SDL_Color btnBevel;
    SDL_Color btnDisBg;
    SDL_Color btnDisBrd;
    SDL_Color btnDisTxt;
    SDL_Color shadow;
    SDL_Color ink;
    SDL_Color border;
    SDL_Color muted;
    SDL_Color starPillBg;
    SDL_Color starPillTxt;
    SDL_Color starPillHotBg;
    SDL_Color starPillHotTxt;
};

static UiTheme makeUiTheme(bool dark) {
    UiTheme t{};
    t.dark = dark;
    if (!dark) {
        t.deskBg         = {239, 234, 221, 255}; // #EFEADD warm Flipnote desk
        t.deskDot        = {210, 201, 181, 255}; // #D2C9B5 dot grid
        t.cardBg         = {255, 253, 247, 255}; // notebook white
        t.cardSelBg      = {255, 242, 214, 255}; // warm orange tint
        t.btnBevel       = {224, 216, 198, 255};
        t.btnDisBg       = {222, 215, 198, 255};
        t.btnDisBrd      = {170, 162, 144, 255};
        t.btnDisTxt      = {150, 142, 126, 255};
        t.shadow         = {188, 178, 158, 255};
        t.ink            = { 30,  27,  24, 255};
        t.border         = { 30,  27,  24, 255};
        t.muted          = {108, 101,  90, 255};
        t.starPillBg     = {242, 236, 220, 255};
        t.starPillTxt    = { 95,  88,  76, 255};
        t.starPillHotBg  = {255, 220,  96, 255};
        t.starPillHotTxt = {115,  64,   0, 255};
    } else {
        t.deskBg         = { 20,  22,  28, 255}; // #14161C dark studio desk
        t.deskDot        = { 38,  41,  54, 255}; // #262936 subtle dot grid
        t.cardBg         = { 32,  35,  46, 255}; // #20232E dark card/button
        t.cardSelBg      = { 54,  47,  38, 255}; // warm dark highlight
        t.btnBevel       = { 22,  24,  32, 255};
        t.btnDisBg       = { 26,  28,  36, 255};
        t.btnDisBrd      = { 54,  58,  74, 255};
        t.btnDisTxt      = { 96, 100, 118, 255};
        t.shadow         = { 10,  11,  15, 255};
        t.ink            = {241, 237, 228, 255}; // crisp light text
        t.border         = { 78,  84, 106, 255};
        t.muted          = {158, 162, 178, 255};
        t.starPillBg     = { 42,  46,  60, 255};
        t.starPillTxt    = {186, 184, 176, 255};
        t.starPillHotBg  = {255, 202,  40, 255};
        t.starPillHotTxt = { 42,  24,   0, 255};
    }
    return t;
}

// Flipbook memo-pad desk background with subtle dot grid (light or dark)
static void drawDeskBackground(SDL_Renderer* ren, const UiTheme& th) {
    SDL_SetRenderDrawColor(ren, th.deskBg.r, th.deskBg.g, th.deskBg.b, 255);
    SDL_RenderClear(ren);
    SDL_SetRenderDrawColor(ren, th.deskDot.r, th.deskDot.g, th.deskDot.b, 255);
    for (int y = 8; y < UI_H; y += 16) {
        for (int x = 8; x < UI_W; x += 16) {
            SDL_Rect dot{ x, y, 2, 2 };
            SDL_RenderFillRect(ren, &dot);
        }
    }
}

static void drawThickBorder(SDL_Renderer* ren, SDL_Rect r, SDL_Color col, int thickness = 2) {
    SDL_SetRenderDrawColor(ren, col.r, col.g, col.b, col.a);
    for (int i = 0; i < thickness; ++i) {
        SDL_Rect b{ r.x + i, r.y + i, r.w - i * 2, r.h - i * 2 };
        SDL_RenderDrawRect(ren, &b);
    }
}

// Classic flipbook bevelled tactile button
static void drawFlipButton(SDL_Renderer* ren, TTF_Font* font, const UiTheme& th, SDL_Rect r, const std::string& label,
                           bool active, bool enabled = true, SDL_Color activeBg = {255, 107, 0, 255}) {
    if (enabled) {
        SDL_Rect sh{ r.x + 2, r.y + 2, r.w, r.h };
        SDL_SetRenderDrawColor(ren, th.shadow.r, th.shadow.g, th.shadow.b, 255);
        SDL_RenderFillRect(ren, &sh);
    }

    if (!enabled) {
        SDL_SetRenderDrawColor(ren, th.btnDisBg.r, th.btnDisBg.g, th.btnDisBg.b, 255);
    } else if (active) {
        SDL_SetRenderDrawColor(ren, activeBg.r, activeBg.g, activeBg.b, 255);
    } else {
        SDL_SetRenderDrawColor(ren, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
    }
    SDL_RenderFillRect(ren, &r);

    if (enabled && !active) {
        SDL_Rect bev{ r.x + 2, r.y + r.h - 4, r.w - 4, 2 };
        SDL_SetRenderDrawColor(ren, th.btnBevel.r, th.btnBevel.g, th.btnBevel.b, 255);
        SDL_RenderFillRect(ren, &bev);
    }

    SDL_Color brd = !enabled ? th.btnDisBrd : th.border;
    drawThickBorder(ren, r, brd, 2);

    bool brightYellow = active && (activeBg.r > 220 && activeBg.g > 180 && activeBg.b < 120);
    SDL_Color txt = !enabled ? th.btnDisTxt
                             : (active ? (brightYellow ? SDL_Color{30, 27, 24, 255} : SDL_Color{255, 255, 255, 255})
                                       : th.ink);
    drawTextCentered(ren, font, label, r, txt);
}

// Crisp pixel Moon (tap for Dark) / Sun (tap for Light) theme toggle button
static void drawThemeButton(SDL_Renderer* ren, const UiTheme& th, SDL_Rect r) {
    drawFlipButton(ren, nullptr, th, r, "", th.dark, true, SDL_Color{56, 62, 84, 255});
    int cx = r.x + r.w / 2;
    int cy = r.y + r.h / 2;
    if (th.dark) {
        // Bright warm Sun icon (click to switch to Light mode)
        SDL_SetRenderDrawColor(ren, 255, 210, 64, 255);
        SDL_Rect core{ cx - 4, cy - 4, 9, 9 };
        SDL_RenderFillRect(ren, &core);
        SDL_Rect rays[8] = {
            { cx - 1, cy - 9, 3, 3 }, { cx - 1, cy + 7, 3, 3 },
            { cx - 9, cy - 1, 3, 3 }, { cx + 7, cy - 1, 3, 3 },
            { cx - 7, cy - 7, 2, 2 }, { cx + 6, cy - 7, 2, 2 },
            { cx - 7, cy + 6, 2, 2 }, { cx + 6, cy + 6, 2, 2 }
        };
        for (const auto& ray : rays) SDL_RenderFillRect(ren, &ray);
    } else {
        // Dark Crescent Moon icon (click to switch to Dark mode)
        for (int dy = -7; dy <= 7; ++dy) {
            for (int dx = -7; dx <= 7; ++dx) {
                int d1 = dx * dx + dy * dy;
                int d2 = (dx - 4) * (dx - 4) + (dy + 2) * (dy + 2);
                if (d1 <= 49 && d2 > 34) {
                    SDL_SetRenderDrawColor(ren, 42, 46, 68, 255);
                    SDL_RenderDrawPoint(ren, cx + dx, cy + dy);
                }
            }
        }
    }
}

// Crisp top-bar pixel icon buttons (kind: 0=Paper,1=Onion,2=Grid,3=Clear/Trash,4=New,5=Load/Folder,6=Save/Floppy,7=Export,8=Sound/Note,9=Online/Globe+Text)
static void drawTopIconButton(SDL_Renderer* ren, TTF_Font* fontSmall, const UiTheme& th, SDL_Rect r,
                              int kind, bool active, SDL_Color activeBg = {255, 107, 0, 255}, bool paperDark = false) {
    drawFlipButton(ren, nullptr, th, r, "", active, true, activeBg);
    SDL_Color fg = active ? SDL_Color{255, 255, 255, 255} : th.ink;
    SDL_SetRenderDrawColor(ren, fg.r, fg.g, fg.b, 255);
    int cx = r.x + r.w / 2;
    int cy = r.y + r.h / 2;

    if (kind == 0) { // Paper White / Black toggle (half-filled square)
        SDL_Rect sq{ cx - 8, cy - 8, 16, 16 };
        SDL_SetRenderDrawColor(ren, paperDark ? 24 : 247, paperDark ? 24 : 245, paperDark ? 30 : 238, 255);
        SDL_RenderFillRect(ren, &sq);
        SDL_Rect corner{ cx, cy - 8, 8, 16 };
        SDL_SetRenderDrawColor(ren, paperDark ? 235 : 28, paperDark ? 232 : 26, paperDark ? 224 : 24, 255);
        SDL_RenderFillRect(ren, &corner);
        drawThickBorder(ren, sq, th.border, 2);
    } else if (kind == 1) { // Onion Skin (two overlapping pages)
        SDL_Rect back{ cx - 9, cy - 8, 12, 12 };
        SDL_Rect front{ cx - 3, cy - 3, 12, 12 };
        SDL_RenderDrawRect(ren, &back);
        SDL_SetRenderDrawColor(ren, active ? activeBg.r : th.cardBg.r, active ? activeBg.g : th.cardBg.g, active ? activeBg.b : th.cardBg.b, 255);
        SDL_RenderFillRect(ren, &front);
        drawThickBorder(ren, front, fg, 2);
    } else if (kind == 2) { // 3x3 Grid
        SDL_Rect box{ cx - 8, cy - 8, 17, 17 };
        SDL_RenderDrawRect(ren, &box);
        SDL_RenderDrawLine(ren, cx - 2, cy - 8, cx - 2, cy + 8);
        SDL_RenderDrawLine(ren, cx + 3, cy - 8, cx + 3, cy + 8);
        SDL_RenderDrawLine(ren, cx - 8, cy - 2, cx + 8, cy - 2);
        SDL_RenderDrawLine(ren, cx - 8, cy + 3, cx + 8, cy + 3);
    } else if (kind == 3) { // Clear (Trash can)
        SDL_Rect lid{ cx - 8, cy - 7, 16, 2 };
        SDL_Rect hnd{ cx - 3, cy - 9, 6, 2 };
        SDL_Rect body{ cx - 6, cy - 4, 12, 13 };
        SDL_RenderFillRect(ren, &lid);
        SDL_RenderFillRect(ren, &hnd);
        drawThickBorder(ren, body, fg, 2);
        SDL_RenderDrawLine(ren, cx - 2, cy - 1, cx - 2, cy + 6);
        SDL_RenderDrawLine(ren, cx + 2, cy - 1, cx + 2, cy + 6);
    } else if (kind == 4) { // New (Blank page + plus)
        SDL_Rect pg{ cx - 7, cy - 9, 14, 18 };
        drawThickBorder(ren, pg, fg, 2);
        SDL_Rect hp{ cx - 4, cy - 1, 9, 2 };
        SDL_Rect vp{ cx - 1, cy - 4, 2, 9 };
        SDL_RenderFillRect(ren, &hp);
        SDL_RenderFillRect(ren, &vp);
    } else if (kind == 5) { // Load (Folder)
        SDL_Rect tab{ cx - 9, cy - 7, 7, 3 };
        SDL_Rect fld{ cx - 9, cy - 4, 18, 12 };
        SDL_RenderFillRect(ren, &tab);
        drawThickBorder(ren, fld, fg, 2);
        SDL_Rect inner{ cx - 7, cy - 1, 14, 2 };
        SDL_RenderFillRect(ren, &inner);
    } else if (kind == 6) { // Save (Floppy disk)
        SDL_Rect flp{ cx - 8, cy - 8, 16, 16 };
        drawThickBorder(ren, flp, fg, 2);
        SDL_Rect top{ cx - 5, cy - 7, 10, 6 };
        SDL_RenderFillRect(ren, &top);
        SDL_Rect bot{ cx - 4, cy + 1, 8, 6 };
        SDL_RenderDrawRect(ren, &bot);
    } else if (kind == 7) { // Export (Box + up-right arrow)
        SDL_Rect tray{ cx - 8, cy - 3, 14, 11 };
        drawThickBorder(ren, tray, fg, 2);
        SDL_Rect clr{ cx, cy - 4, 7, 6 };
        SDL_SetRenderDrawColor(ren, active ? activeBg.r : th.cardBg.r, active ? activeBg.g : th.cardBg.g, active ? activeBg.b : th.cardBg.b, 255);
        SDL_RenderFillRect(ren, &clr);
        SDL_SetRenderDrawColor(ren, fg.r, fg.g, fg.b, 255);
        SDL_RenderDrawLine(ren, cx - 2, cy + 2, cx + 8, cy - 8);
        SDL_RenderDrawLine(ren, cx - 1, cy + 2, cx + 8, cy - 7);
        SDL_Rect ah1{ cx + 2, cy - 8, 7, 2 };
        SDL_Rect ah2{ cx + 7, cy - 8, 2, 7 };
        SDL_RenderFillRect(ren, &ah1);
        SDL_RenderFillRect(ren, &ah2);
    } else if (kind == 8) { // Sound (Beamed eighth note)
        SDL_Rect n1{ cx - 8, cy + 3, 6, 5 };
        SDL_Rect n2{ cx + 2, cy + 1, 6, 5 };
        SDL_RenderFillRect(ren, &n1);
        SDL_RenderFillRect(ren, &n2);
        SDL_Rect st1{ cx - 4, cy - 7, 2, 12 };
        SDL_Rect st2{ cx + 6, cy - 9, 2, 12 };
        SDL_RenderFillRect(ren, &st1);
        SDL_RenderFillRect(ren, &st2);
        SDL_RenderDrawLine(ren, cx - 4, cy - 7, cx + 7, cy - 9);
        SDL_RenderDrawLine(ren, cx - 4, cy - 6, cx + 7, cy - 8);
        SDL_RenderDrawLine(ren, cx - 4, cy - 5, cx + 7, cy - 7);
    } else if (kind == 9) { // Online (Globe icon + "Online" text)
        int gx = r.x + 18;
        int gy = cy;
        for (int dy = -8; dy <= 8; ++dy) {
            for (int dx = -8; dx <= 8; ++dx) {
                int d2 = dx * dx + dy * dy;
                if (d2 >= 45 && d2 <= 68) SDL_RenderDrawPoint(ren, gx + dx, gy + dy);
            }
        }
        SDL_RenderDrawLine(ren, gx - 7, gy, gx + 7, gy);
        SDL_RenderDrawLine(ren, gx, gy - 7, gx, gy + 7);
        SDL_Rect ov{ gx - 4, gy - 7, 9, 15 };
        SDL_RenderDrawRect(ren, &ov);
        SDL_Rect txtR{ r.x + 30, r.y, r.w - 34, r.h };
        drawTextCentered(ren, fontSmall, "Online", txtR, fg);
    }
}

// Mini Flipbook pixel icons inside the left-rail tool buttons (iconId: 0=Pen,1=Eras,2=Fill,3=Line,4=Rect,5=Undo,6=Redo)
static void drawToolButton(SDL_Renderer* ren, TTF_Font* fontTiny, const UiTheme& th, SDL_Rect r, const std::string& label,
                           int iconId, bool active, bool enabled = true) {
    drawFlipButton(ren, nullptr, th, r, "", active, enabled);
    SDL_Color fg = !enabled ? th.btnDisTxt
                            : (active ? SDL_Color{255, 255, 255, 255} : th.ink);
    SDL_SetRenderDrawColor(ren, fg.r, fg.g, fg.b, 255);

    int cx = r.x + r.w / 2;
    int iy = r.y + 15;
    if (iconId == 0) { // Pen nib
        for (int k = -6; k <= 5; ++k) {
            SDL_Rect s{ cx + k, iy - k - 1, 3, 3 };
            SDL_RenderFillRect(ren, &s);
        }
        SDL_Rect tip{ cx - 8, iy + 6, 3, 3 };
        SDL_RenderFillRect(ren, &tip);
    } else if (iconId == 1) { // Eraser block
        SDL_Rect b1{ cx - 9, iy - 5, 18, 11 };
        SDL_RenderDrawRect(ren, &b1);
        SDL_Rect b2{ cx - 8, iy - 4, 8, 9 };
        SDL_RenderFillRect(ren, &b2);
    } else if (iconId == 2) { // Paint bucket
        SDL_Rect bkt{ cx - 6, iy - 5, 11, 10 };
        SDL_RenderDrawRect(ren, &bkt);
        SDL_Rect bktIn{ cx - 5, iy - 1, 9, 5 };
        SDL_RenderFillRect(ren, &bktIn);
        SDL_Rect drop{ cx + 7, iy + 1, 3, 6 };
        SDL_RenderFillRect(ren, &drop);
    } else if (iconId == 3) { // Line
        SDL_RenderDrawLine(ren, cx - 8, iy + 6, cx + 8, iy - 6);
        SDL_RenderDrawLine(ren, cx - 8, iy + 5, cx + 8, iy - 7);
        SDL_Rect e1{ cx - 9, iy + 4, 3, 3 };
        SDL_Rect e2{ cx + 6, iy - 8, 3, 3 };
        SDL_RenderFillRect(ren, &e1);
        SDL_RenderFillRect(ren, &e2);
    } else if (iconId == 4) { // Rectangle
        SDL_Rect sq{ cx - 8, iy - 6, 16, 12 };
        drawThickBorder(ren, sq, fg, 2);
    } else if (iconId == 5) { // Undo arrow (left)
        SDL_RenderDrawLine(ren, cx - 7, iy, cx + 7, iy);
        SDL_RenderDrawLine(ren, cx - 7, iy + 1, cx + 7, iy + 1);
        SDL_RenderDrawLine(ren, cx + 7, iy, cx + 7, iy + 6);
        SDL_RenderDrawLine(ren, cx + 6, iy, cx + 6, iy + 6);
        SDL_RenderDrawLine(ren, cx - 7, iy, cx - 2, iy - 5);
        SDL_RenderDrawLine(ren, cx - 7, iy + 1, cx - 2, iy + 6);
    } else if (iconId == 6) { // Redo arrow (right)
        SDL_RenderDrawLine(ren, cx - 7, iy, cx + 7, iy);
        SDL_RenderDrawLine(ren, cx - 7, iy + 1, cx + 7, iy + 1);
        SDL_RenderDrawLine(ren, cx - 7, iy, cx - 7, iy + 6);
        SDL_RenderDrawLine(ren, cx - 6, iy, cx - 6, iy + 6);
        SDL_RenderDrawLine(ren, cx + 7, iy, cx + 2, iy - 5);
        SDL_RenderDrawLine(ren, cx + 7, iy + 1, cx + 2, iy + 6);
    }

    SDL_Rect lblR{ r.x + 2, r.y + r.h - 19, r.w - 4, 15 };
    drawTextCentered(ren, fontTiny, label, lblR, fg);
}

// Polandball mascot badge (24x24: red top, white bottom, bold black outline, white eyes)
static void drawPolandballIcon(SDL_Renderer* ren, int x, int y) {
    int cx = x + 12;
    int cy = y + 12;
    SDL_Color black{ 18, 18, 24, 255 };
    SDL_Color red{ 220, 28, 36, 255 };
    SDL_Color white{ 250, 250, 252, 255 };

    for (int dy = -11; dy <= 11; ++dy) {
        for (int dx = -11; dx <= 11; ++dx) {
            int d2 = dx * dx + dy * dy;
            if (d2 > 121) continue;
            if (d2 > 81) {
                SDL_SetRenderDrawColor(ren, black.r, black.g, black.b, 255);
            } else if (dy < 0) {
                SDL_SetRenderDrawColor(ren, red.r, red.g, red.b, 255);
            } else {
                SDL_SetRenderDrawColor(ren, white.r, white.g, white.b, 255);
            }
            SDL_RenderDrawPoint(ren, cx + dx, cy + dy);
        }
    }

    // Two expressive Polandball eyes (white with crisp black outline) in the red upper half
    auto drawEye = [&](int ex, int ey) {
        SDL_Rect outer{ ex - 3, ey - 3, 6, 6 };
        SDL_SetRenderDrawColor(ren, black.r, black.g, black.b, 255);
        SDL_RenderFillRect(ren, &outer);
        SDL_Rect inner{ ex - 2, ey - 2, 4, 4 };
        SDL_SetRenderDrawColor(ren, white.r, white.g, white.b, 255);
        SDL_RenderFillRect(ren, &inner);
    };
    drawEye(cx - 4, cy - 3);
    drawEye(cx + 4, cy - 3);
}

static void renderFrameToPixels(std::vector<uint32_t>& outBuf,
                                const Project& proj,
                                const FrameData& frame,
                                const FrameData* onionPrev,
                                bool showGrid,
                                const FrameData* shapePreview = nullptr) {
    outBuf.resize(CANVAS_PIXELS);
    uint32_t bg = paletteARGB(0, proj.paperDark);
    uint32_t gridCol = proj.paperDark ? 0xFF2A2A34u : 0xFFE2DFD4u;
    uint32_t onionTint = proj.paperDark ? 0xFF6EA8FFu : 0xFFE07030u;

    for (int y = 0; y < CANVAS_H; ++y) {
        bool gridY = showGrid && ((y % 16) == 0);
        for (int x = 0; x < CANVAS_W; ++x) {
            int idx = y * CANVAS_W + x;
            uint8_t v = shapePreview ? (*shapePreview)[idx] : frame[idx];
            uint32_t col = bg;
            if (v != 0) {
                col = projectColorARGB(proj, v);
            } else {
                if (showGrid && (gridY || (x % 16) == 0)) {
                    col = gridCol;
                }
                if (onionPrev && (*onionPrev)[idx] != 0) {
                    col = blendARGB(col, onionTint, 78);
                }
            }
            outBuf[idx] = col;
        }
    }
}

static void renderColorWheelPixels(std::vector<uint32_t>& outBuf, int size, int radius, float valV, SDL_Color bgCol) {
    outBuf.resize((size_t)size * (size_t)size);
    uint32_t bg = 0xFF000000u | ((uint32_t)bgCol.r << 16) | ((uint32_t)bgCol.g << 8) | (uint32_t)bgCol.b;
    uint32_t ring = 0xFF1E1B18u;
    double cx = size * 0.5;
    double cy = size * 0.5;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            double dx = (x + 0.5) - cx;
            double dy = (y + 0.5) - cy;
            double dist = std::sqrt(dx * dx + dy * dy);
            if (dist <= (double)radius) {
                double sat = std::clamp(dist / (double)radius, 0.0, 1.0);
                double hue = std::atan2(dy, dx) * (180.0 / 3.14159265358979323846);
                if (hue < 0.0) hue += 360.0;
                outBuf[(size_t)y * (size_t)size + (size_t)x] = hsvToARGB((float)hue, (float)sat, valV);
            } else if (dist <= (double)radius + 2.0) {
                outBuf[(size_t)y * (size_t)size + (size_t)x] = ring;
            } else {
                outBuf[(size_t)y * (size_t)size + (size_t)x] = bg;
            }
        }
    }
}

static void drawPaletteMenuButton(SDL_Renderer* ren, const UiTheme& th, SDL_Rect r, bool active) {
    drawFlipButton(ren, nullptr, th, r, "", active);
    // Mini rainbow color wheel glyph on the left + arrow indicator on the right
    int cx = r.x + 19;
    int cy = r.y + r.h / 2;
    for (int dy = -9; dy <= 9; ++dy) {
        for (int dx = -9; dx <= 9; ++dx) {
            double d = std::sqrt((double)(dx * dx + dy * dy));
            if (d <= 8.5) {
                double sat = d / 8.5;
                double hue = std::atan2((double)dy, (double)dx) * (180.0 / 3.14159265358979323846);
                if (hue < 0.0) hue += 360.0;
                SDL_Color cc = argbToColor(hsvToARGB((float)hue, (float)sat, 1.0f));
                SDL_SetRenderDrawColor(ren, cc.r, cc.g, cc.b, 255);
                SDL_RenderDrawPoint(ren, cx + dx, cy + dy);
            } else if (d <= 9.8) {
                SDL_SetRenderDrawColor(ren, 30, 27, 24, 255);
                SDL_RenderDrawPoint(ren, cx + dx, cy + dy);
            }
        }
    }
    // Small chevron arrow pointing left (open flyout) or right (close flyout)
    SDL_Color fg = active ? SDL_Color{255, 255, 255, 255} : th.ink;
    SDL_SetRenderDrawColor(ren, fg.r, fg.g, fg.b, 255);
    int ax = r.x + 39;
    if (!active) {
        // '<' arrow pointing left toward the canvas flyout
        for (int i = 0; i < 6; ++i) {
            SDL_RenderDrawLine(ren, ax - 3 + i, cy - i, ax - 2 + i, cy - i);
            SDL_RenderDrawLine(ren, ax - 3 + i, cy + i, ax - 2 + i, cy + i);
        }
    } else {
        // '>' arrow to collapse
        for (int i = 0; i < 6; ++i) {
            SDL_RenderDrawLine(ren, ax + 3 - i, cy - i, ax + 2 - i, cy - i);
            SDL_RenderDrawLine(ren, ax + 3 - i, cy + i, ax + 2 - i, cy + i);
        }
    }
}

struct UndoEntry {
    int frameIdx = 0;
    FrameData data;
};

int main(int, char**) {
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0"); // crisp nearest-neighbor 2x pixels

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) < 0) {
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) < 0) {
            fprintf(stderr, "SDL init error: %s\n", SDL_GetError());
            return 1;
        }
    }
    if (TTF_Init() < 0) {
        fprintf(stderr, "TTF init error: %s\n", TTF_GetError());
        return 1;
    }
    SDL_ShowCursor(SDL_DISABLE);
    ensureDir(SOUNDS_DIR);

    AudioEngine audio;
    audio.initPlayback();

    int displays = SDL_GetNumVideoDisplays();
    int topDisplay = 0;
    const char* topEnv = getenv("BANANA_TOP");
    std::string topConnector = topEnv ? topEnv : "DSI-2";
    for (int i = 0; i < displays; ++i) {
        const char* name = SDL_GetDisplayName(i);
        if (name && std::strstr(name, topConnector.c_str())) topDisplay = i;
    }
    int bottomDisplay = (displays > 1 && topDisplay == 0) ? 1 : 0;

    SDL_Window* topWin = SDL_CreateWindow("RGDS Flipnote Top",
        SDL_WINDOWPOS_UNDEFINED_DISPLAY(topDisplay), SDL_WINDOWPOS_UNDEFINED_DISPLAY(topDisplay),
        UI_W, UI_H, SDL_WINDOW_FULLSCREEN_DESKTOP);
    SDL_Renderer* topRen = SDL_CreateRenderer(topWin, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_RenderSetLogicalSize(topRen, UI_W, UI_H);

    SDL_Window* botWin = nullptr;
    SDL_Renderer* botRen = nullptr;
    if (displays > 1) {
        botWin = SDL_CreateWindow("RGDS Flipnote Bottom",
            SDL_WINDOWPOS_UNDEFINED_DISPLAY(bottomDisplay), SDL_WINDOWPOS_UNDEFINED_DISPLAY(bottomDisplay),
            UI_W, UI_H, SDL_WINDOW_FULLSCREEN_DESKTOP);
        botRen = SDL_CreateRenderer(botWin, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        SDL_RenderSetLogicalSize(botRen, UI_W, UI_H);
    }

    TTF_Font* fontBig = TTF_OpenFont("font.ttf", 22);
    TTF_Font* fontMed = TTF_OpenFont("font.ttf", 16);
    TTF_Font* fontSmall = TTF_OpenFont("font.ttf", 14);
    TTF_Font* fontTiny = TTF_OpenFont("font.ttf", 12);

    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        if (SDL_IsGameController(i)) { SDL_GameControllerOpen(i); break; }
    }

    SDL_Texture* topTex = SDL_CreateTexture(topRen, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, CANVAS_W, CANVAS_H);
    SDL_Texture* botTex = botRen
        ? SDL_CreateTexture(botRen, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, CANVAS_W, CANVAS_H)
        : nullptr;
    const int WHEEL_SIZE = 160;
    const int WHEEL_RAD = 75;
    SDL_Texture* wheelTex = botRen
        ? SDL_CreateTexture(botRen, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, WHEEL_SIZE, WHEEL_SIZE)
        : nullptr;
    std::vector<uint32_t> wheelPixels((size_t)WHEEL_SIZE * (size_t)WHEEL_SIZE, 0);
    bool wheelTexDirty = true;
    bool lastWheelDark = false;

    Project proj;
    std::string activeProjectName = "autosave.flp";
    loadProjectFile(AUTOSAVE_PATH, proj);

    int curFrame = 0;
    ToolType tool = TOOL_PEN;
    ToolType prevNonEraserTool = TOOL_PEN;
    uint8_t curInk = 1; // Black/White primary ink
    int sizeIdx = 1;    // 3px default
    PatternType curPat = PAT_SOLID;
    bool onionSkin = true;
    bool showGrid = false;
    bool playing = false;
    Uint32 lastPlayStepMs = SDL_GetTicks();

    std::vector<UndoEntry> undoStack;
    std::vector<UndoEntry> redoStack;

    // Load/Gallery, Export, Online Gallery, Color Picker, and Touch OSK modal states
    bool inGallery = false;
    bool inExportMenu = false;
    bool inOnline = false;
    bool inOnlineSetup = false;
    bool inOnlineActionMenu = false;
    int onlineActionSel = 0;
    bool inColorMenu = false;
    bool inSoundMenu = false;
    int soundView = 0;       // 0 = Track Studio, 1 = Local WAV Picker, 2 = Freesound Online Search
    int soundTrackSel = 0;   // 0 = BGM, 1 = SE1, 2 = SE2, 3 = SE3
    std::vector<std::string> localWavs;
    int wavSel = 0, wavScroll = 0;
    std::vector<SoundSearchItem> soundResults;
    int fsSel = 0, fsScroll = 0;
    std::string fsLastQuery = "boing";
    std::string fsStatusMsg;
    enum ConfirmAction {
        CONFIRM_NONE = 0,
        CONFIRM_CLEAR_FRAME = 1,
        CONFIRM_NEW_PROJECT = 2,
        CONFIRM_DEL_FRAME = 3,
        CONFIRM_GAL_DELETE = 4,
        CONFIRM_ONLINE_DELETE = 5
    };
    ConfirmAction confirmAction = CONFIRM_NONE;
    bool draggingWheel = false;
    bool draggingVal = false;
    float wheelH = 30.0f;
    float wheelS = 1.0f;
    float wheelV = 1.0f;
    int selectedCustomSlot = 0;
    int exportSel = 0;
    std::vector<GalleryItem> galleryItems;

    GalleryConfig galleryCfg = loadGalleryConfig();
    SwatchColor activeSwatch = galleryCfg.recentColors[0];
    curInk = resolveSwatchToProjectInk(proj, activeSwatch);
    {
        uint32_t initRgb = swatchDisplayARGB(activeSwatch, proj.paperDark);
        argbToHSV(initRgb, wheelH, wheelS, wheelV);
        if (wheelV < 0.25f) { wheelH = 24.0f; wheelS = 1.0f; wheelV = 1.0f; } // start wheel vivid if initial swatch is black
    }
    std::string onlineSort = "new"; // "new", "top", "mine"
    std::vector<GalleryPost> onlinePosts;
    int onlineSel = 0;
    int onlineScroll = 0;
    std::string onlineStatusMsg;
    Project onlinePreviewProj;
    bool onlineHasPreview = false;
    int onlinePreviewFrame = 0;
    Uint32 onlineLastFrameMs = SDL_GetTicks();

    // Touch On-Screen Keyboard (OSK) state
    enum OskPurpose { OSK_NONE = 0, OSK_TITLE = 1, OSK_NICK = 2, OSK_SERVER = 3, OSK_SOUND_SEARCH = 4 };
    OskPurpose oskPurpose = OSK_NONE;
    std::string oskBuffer;
    bool oskUpper = false;
    int gallerySel = 0;
    int galleryScroll = 0;
    Project galleryPreviewProj;
    bool galleryHasPreview = false;

    // Toast feedback on top screen
    std::string toastText = "Ready! Draw on bottom screen";
    Uint32 toastUntilMs = SDL_GetTicks() + 3000;
    auto setToast = [&](const std::string& msg) {
        toastText = msg;
        toastUntilMs = SDL_GetTicks() + 2600;
    };

    auto pushUndo = [&]() {
        if (curFrame < 0 || curFrame >= (int)proj.frames.size()) return;
        undoStack.push_back(UndoEntry{ curFrame, proj.frames[curFrame] });
        if ((int)undoStack.size() > MAX_UNDO) undoStack.erase(undoStack.begin());
        redoStack.clear();
    };

    bool canvasDirty = true;

    auto doUndo = [&]() {
        if (undoStack.empty()) { setToast("Nothing to undo"); return; }
        UndoEntry e = undoStack.back();
        undoStack.pop_back();
        if (e.frameIdx >= 0 && e.frameIdx < (int)proj.frames.size()) {
            redoStack.push_back(UndoEntry{ e.frameIdx, proj.frames[e.frameIdx] });
            if ((int)redoStack.size() > MAX_UNDO) redoStack.erase(redoStack.begin());
            curFrame = e.frameIdx;
            proj.frames[curFrame] = e.data;
            canvasDirty = true;
            setToast("Undo");
        }
    };

    auto doRedo = [&]() {
        if (redoStack.empty()) { setToast("Nothing to redo"); return; }
        UndoEntry e = redoStack.back();
        redoStack.pop_back();
        if (e.frameIdx >= 0 && e.frameIdx < (int)proj.frames.size()) {
            undoStack.push_back(UndoEntry{ e.frameIdx, proj.frames[e.frameIdx] });
            if ((int)undoStack.size() > MAX_UNDO) undoStack.erase(undoStack.begin());
            curFrame = e.frameIdx;
            proj.frames[curFrame] = e.data;
            canvasDirty = true;
            setToast("Redo");
        }
    };

    auto refreshGalleryPreview = [&]() {
        galleryHasPreview = false;
        if (galleryItems.empty()) return;
        gallerySel = std::clamp(gallerySel, 0, (int)galleryItems.size() - 1);
        if (gallerySel < galleryScroll) galleryScroll = gallerySel;
        if (gallerySel >= galleryScroll + 6) galleryScroll = gallerySel - 5;
        galleryScroll = std::clamp(galleryScroll, 0, std::max(0, (int)galleryItems.size() - 6));
        if (loadProjectFile(galleryItems[gallerySel].fullPath, galleryPreviewProj)) {
            galleryHasPreview = true;
        }
        canvasDirty = true;
    };

    auto selectSwatch = [&](SwatchColor sc, bool promoteToRecent) {
        activeSwatch = sc;
        curInk = resolveSwatchToProjectInk(proj, sc);
        if (tool == TOOL_ERASER) tool = prevNonEraserTool;
        if (promoteToRecent) {
            bool already = false;
            for (int i = 0; i < 4; ++i) {
                if (swatchesEqual(galleryCfg.recentColors[i], sc)) { already = true; break; }
            }
            if (!already) {
                galleryCfg.recentColors[3] = galleryCfg.recentColors[2];
                galleryCfg.recentColors[2] = galleryCfg.recentColors[1];
                galleryCfg.recentColors[1] = galleryCfg.recentColors[0];
                galleryCfg.recentColors[0] = sc;
                saveGalleryConfig(galleryCfg);
            }
        }
        uint32_t disp = swatchDisplayARGB(sc, proj.paperDark);
        argbToHSV(disp, wheelH, wheelS, wheelV);
        wheelTexDirty = true;
    };

    auto getSelectedTrack = [&]() -> AudioTrack& {
        if (soundTrackSel == 0) return proj.bgm;
        return proj.se[std::clamp(soundTrackSel - 1, 0, MAX_SE_SLOTS - 1)];
    };
    auto getSelectedTrackMaxSamples = [&]() -> int {
        return (soundTrackSel == 0) ? MAX_BGM_SAMPLES : MAX_SE_SAMPLES;
    };
    auto getSelectedTrackMaxSec = [&]() -> int {
        return (soundTrackSel == 0) ? 30 : 3;
    };
    auto getTrackName = [&](int ti) -> std::string {
        if (ti == 0) return "BGM";
        return "SE" + std::to_string(ti);
    };
    auto formatDuration = [&](size_t nSamples) -> std::string {
        if (nSamples == 0) return "empty";
        double sec = (double)nSamples / (double)AUDIO_RATE;
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%.1fs", sec);
        return std::string(buf);
    };

    auto triggerFrameSeAudio = [&](const Project& pRef, int fIdx) {
        if (fIdx < 0 || fIdx >= (int)pRef.frameSeMask.size()) return;
        uint8_t mask = pRef.frameSeMask[fIdx];
        for (int k = 0; k < MAX_SE_SLOTS; ++k) {
            if ((mask & (1u << k)) && !pRef.se[k].samples.empty()) {
                audio.triggerSe(k, pRef.se[k].samples);
            }
        }
    };

    auto startProjectPlayback = [&]() {
        playing = true;
        lastPlayStepMs = SDL_GetTicks();
        audio.stopAllPlayback();
        if (!proj.bgm.samples.empty()) audio.startBgm(proj.bgm.samples, true);
        triggerFrameSeAudio(proj, curFrame);
        canvasDirty = true;
    };

    auto stopProjectPlayback = [&]() {
        playing = false;
        audio.stopAllPlayback();
        canvasDirty = true;
    };

    auto finishMicRecording = [&]() {
        audio.stopRecording();
        if (!audio.recSamples.empty()) {
            AudioEngine::normalizeRecordedPcm(audio.recSamples);
            getSelectedTrack().samples = audio.recSamples;
            audio.triggerSe(MAX_SE_SLOTS, getSelectedTrack().samples); // instant audible confirmation!
            setToast("Recorded " + getTrackName(soundTrackSel) + " (" + formatDuration(audio.recSamples.size()) + ")");
        } else {
            setToast("Recording empty (check mic)");
        }
    };

    auto runFreesoundSearch = [&](const std::string& q) {
        fsLastQuery = q;
        fsStatusMsg = "Searching Freesound CC0...";
        soundResults.clear();
        fsSel = 0;
        fsScroll = 0;
        if (gallerySearchSounds(galleryCfg, q, getSelectedTrackMaxSec(), soundResults)) {
            fsStatusMsg = soundResults.empty() ? ("No CC0 sounds for \"" + q + "\"") : "";
        } else {
            fsStatusMsg = "Search failed (check Server / FREESOUND_API_KEY)";
        }
        soundView = 2;
    };

    auto previewSelectedLocalWav = [&]() {
        if (localWavs.empty()) return;
        wavSel = std::clamp(wavSel, 0, (int)localWavs.size() - 1);
        std::string full = std::string(SOUNDS_DIR) + "/" + localWavs[wavSel];
        std::vector<int16_t> pcm;
        if (loadWavTo8kMono(full, pcm, getSelectedTrackMaxSamples())) {
            audio.stopAllPlayback();
            audio.triggerSe(MAX_SE_SLOTS, pcm);
            setToast("Playing: " + localWavs[wavSel]);
        } else {
            setToast("Unsupported WAV format!");
        }
    };

    auto previewSelectedFreesound = [&]() {
        if (soundResults.empty()) return;
        fsSel = std::clamp(fsSel, 0, (int)soundResults.size() - 1);
        const SoundSearchItem& si = soundResults[fsSel];
        std::string localWav;
        std::vector<int16_t> pcm;
        if (galleryDownloadSoundWav(galleryCfg, si.id, getSelectedTrackMaxSec(), localWav) &&
            loadWavTo8kMono(localWav, pcm, getSelectedTrackMaxSamples())) {
            audio.stopAllPlayback();
            audio.triggerSe(MAX_SE_SLOTS, pcm);
            setToast("Preview: " + si.name);
        } else {
            setToast("Preview download failed!");
        }
    };

    auto openSoundMenu = [&]() {
        stopProjectPlayback();
        inColorMenu = false;
        inGallery = false;
        inExportMenu = false;
        inOnline = false;
        inOnlineSetup = false;
        inOnlineActionMenu = false;
        oskPurpose = OSK_NONE;
        proj.syncSeMask();
        soundView = 0;
        inSoundMenu = true;
        canvasDirty = true;
    };

    auto openGallery = [&]() {
        stopProjectPlayback();
        inColorMenu = false;
        inSoundMenu = false;
        inExportMenu = false;
        inOnline = false;
        inOnlineSetup = false;
        inOnlineActionMenu = false;
        oskPurpose = OSK_NONE;
        galleryItems = scanProjects();
        gallerySel = 0;
        galleryScroll = 0;
        inGallery = true;
        refreshGalleryPreview();
    };

    auto openExportMenu = [&]() {
        stopProjectPlayback();
        inColorMenu = false;
        inSoundMenu = false;
        inGallery = false;
        inOnline = false;
        inOnlineSetup = false;
        inOnlineActionMenu = false;
        oskPurpose = OSK_NONE;
        exportSel = proj.modeAnim && proj.frames.size() > 1 ? 1 : 0; // default to GIF for multi-frame anim, PNG otherwise
        inExportMenu = true;
        canvasDirty = true;
    };

    auto refreshOnlinePreview = [&]() {
        audio.stopAllPlayback();
        onlineHasPreview = false;
        onlinePreviewFrame = 0;
        if (onlinePosts.empty()) { canvasDirty = true; return; }
        onlineSel = std::clamp(onlineSel, 0, (int)onlinePosts.size() - 1);
        if (onlineSel < onlineScroll) onlineScroll = onlineSel;
        if (onlineSel >= onlineScroll + 5) onlineScroll = onlineSel - 4;
        onlineScroll = std::clamp(onlineScroll, 0, std::max(0, (int)onlinePosts.size() - 5));
        std::string cachedPath;
        if (galleryDownloadFlp(galleryCfg, onlinePosts[onlineSel].id, cachedPath) &&
            loadProjectFile(cachedPath, onlinePreviewProj)) {
            onlineHasPreview = true;
            onlineLastFrameMs = SDL_GetTicks();
            if (!onlinePreviewProj.bgm.samples.empty()) audio.startBgm(onlinePreviewProj.bgm.samples, true);
            triggerFrameSeAudio(onlinePreviewProj, 0);
        }
        canvasDirty = true;
    };

    auto refreshOnlineList = [&](const std::string& sortMode) {
        onlineSort = sortMode;
        onlineStatusMsg = "Loading...";
        if (galleryFetchPosts(galleryCfg, onlineSort, onlinePosts)) {
            onlineSel = 0;
            onlineScroll = 0;
            onlineStatusMsg = onlinePosts.empty() ? "No Flipnotes yet - tap Upload!" : "";
            refreshOnlinePreview();
        } else {
            onlinePosts.clear();
            onlineHasPreview = false;
            onlineStatusMsg = "Cannot reach server (tap Setup to set URL)";
            canvasDirty = true;
        }
    };

    auto openOnline = [&]() {
        stopProjectPlayback();
        inColorMenu = false;
        inSoundMenu = false;
        inGallery = false;
        inExportMenu = false;
        inOnlineSetup = false;
        inOnlineActionMenu = false;
        oskPurpose = OSK_NONE;
        inOnline = true;
        galleryCfg = loadGalleryConfig();
        refreshOnlineList(onlineSort);
    };

    auto doOnlineSaveFlp = [&]() {
        if (onlinePosts.empty()) return;
        const GalleryPost& hp = onlinePosts[onlineSel];
        std::string cachedPath;
        if (galleryDownloadFlp(galleryCfg, hp.id, cachedPath)) {
            Project loaded;
            if (loadProjectFile(cachedPath, loaded)) {
                std::string fname = "gallery_" + std::to_string(hp.id) + ".flp";
                if (saveProjectFile(std::string(PROJECTS_DIR) + "/" + fname, loaded)) {
                    setToast("Saved: " + fname);
                } else {
                    setToast("Save failed!");
                }
                return;
            }
        }
        setToast("Download failed!");
    };

    auto doOnlineRemix = [&]() {
        if (onlinePosts.empty()) return;
        const GalleryPost& hp = onlinePosts[onlineSel];
        std::string cachedPath;
        if (galleryDownloadFlp(galleryCfg, hp.id, cachedPath)) {
            Project loaded;
            if (loadProjectFile(cachedPath, loaded)) {
                // Auto-backup current drawing before replacing it with Remix
                audio.stopAllPlayback();
                saveSafetyBackup(proj);
                playing = false;
                undoStack.clear();
                redoStack.clear();
                proj = Project();
                proj = std::move(loaded);
                proj.syncSeMask();
                curFrame = 0;
                curInk = resolveSwatchToProjectInk(proj, activeSwatch);
                activeProjectName = "gallery_" + std::to_string(hp.id) + ".flp";
                inOnlineActionMenu = false;
                inOnline = false;
                canvasDirty = true;
                setToast("Remix opened: " + hp.title);
                return;
            }
        }
        setToast("Download failed!");
    };

    auto doOnlineToggleStar = [&]() {
        if (onlinePosts.empty()) return;
        GalleryPost& hp = onlinePosts[onlineSel];
        int ns = hp.stars; bool nowStarred = false;
        if (galleryStarPost(galleryCfg, hp.id, ns, nowStarred)) {
            hp.stars = ns;
            hp.starred = nowStarred;
            setToast(nowStarred ? ("Starred! (* " + std::to_string(ns) + ")")
                                : ("Star removed (* " + std::to_string(ns) + ")"));
        } else {
            setToast("Star failed (offline?)");
        }
    };

    auto runOnlineAction = [&](int idx) {
        inOnlineActionMenu = false;
        if (idx == 0) doOnlineSaveFlp();
        else if (idx == 1) doOnlineRemix();
        else if (idx == 2) doOnlineToggleStar();
    };

    auto executeConfirmAction = [&]() {
        ConfirmAction act = confirmAction;
        confirmAction = CONFIRM_NONE;
        if (act == CONFIRM_CLEAR_FRAME) {
            bool backedUp = saveSafetyBackup(proj);
            pushUndo();
            proj.frames[curFrame].fill(0);
            canvasDirty = true;
            setToast(backedUp ? "Cleared frame (auto-backup saved, L1=Undo)" : "Cleared frame (L1 to Undo)");
        } else if (act == CONFIRM_NEW_PROJECT) {
            bool backedUp = saveSafetyBackup(proj);
            bool keepAnim = proj.modeAnim;
            bool keepDark = proj.paperDark;
            proj = Project();
            proj.modeAnim = keepAnim;
            proj.paperDark = keepDark;
            curFrame = 0;
            curInk = resolveSwatchToProjectInk(proj, activeSwatch);
            playing = false;
            undoStack.clear();
            redoStack.clear();
            activeProjectName = "untitled.flp";
            canvasDirty = true;
            setToast(backedUp ? "New canvas (old work backed up!)" : "New blank canvas");
        } else if (act == CONFIRM_DEL_FRAME) {
            bool backedUp = saveSafetyBackup(proj);
            stopProjectPlayback();
            if (proj.frames.size() <= 1) {
                pushUndo();
                proj.frames[0].fill(0);
                setToast(backedUp ? "Cleared only frame (backup saved)" : "Cleared only frame");
            } else {
                proj.frames.erase(proj.frames.begin() + curFrame);
                if (curFrame < (int)proj.frameSeMask.size()) {
                    proj.frameSeMask.erase(proj.frameSeMask.begin() + curFrame);
                }
                proj.syncSeMask();
                if (curFrame >= (int)proj.frames.size()) curFrame = (int)proj.frames.size() - 1;
                undoStack.clear();
                redoStack.clear();
                setToast(backedUp ? "Deleted frame (backup saved)" : "Deleted frame");
            }
            canvasDirty = true;
        } else if (act == CONFIRM_GAL_DELETE) {
            if (!galleryItems.empty() && gallerySel >= 0 && gallerySel < (int)galleryItems.size()) {
                std::string delName = galleryItems[gallerySel].filename;
                std::remove(galleryItems[gallerySel].fullPath.c_str());
                galleryItems = scanProjects();
                refreshGalleryPreview();
                setToast("Deleted: " + delName);
            }
        } else if (act == CONFIRM_ONLINE_DELETE) {
            if (!onlinePosts.empty() && onlineSel >= 0 && onlineSel < (int)onlinePosts.size()) {
                const GalleryPost& hp = onlinePosts[onlineSel];
                if (hp.isMine) {
                    if (galleryDeletePost(galleryCfg, hp.id)) {
                        setToast("Deleted #" + std::to_string(hp.id));
                        refreshOnlineList(onlineSort);
                    } else {
                        setToast("Delete failed");
                    }
                }
            }
        }
    };

    auto openOsk = [&](OskPurpose purpose, const std::string& initial) {
        oskPurpose = purpose;
        oskBuffer = initial;
        oskUpper = false;
    };

    auto commitOsk = [&]() {
        std::string val = trimWhitespace(oskBuffer);
        OskPurpose p = oskPurpose;
        oskPurpose = OSK_NONE;
        if (p == OSK_TITLE) {
            if (val.empty()) val = "Untitled";
            std::string newId;
            if (galleryUploadFlp(galleryCfg, proj, val, newId)) {
                setToast("Uploaded! ID #" + newId);
                refreshOnlineList("new");
            } else {
                setToast("Upload failed! Check Server URL");
            }
        } else if (p == OSK_NICK) {
            if (!val.empty()) {
                galleryCfg.nick = val.substr(0, 20);
                saveGalleryConfig(galleryCfg);
                setToast("Nick saved: " + galleryCfg.nick);
            }
        } else if (p == OSK_SERVER) {
            if (!val.empty()) {
                while (!val.empty() && val.back() == '/') val.pop_back();
                galleryCfg.serverUrl = val;
                saveGalleryConfig(galleryCfg);
                setToast("Server URL saved");
            }
        } else if (p == OSK_SOUND_SEARCH) {
            if (!val.empty()) {
                runFreesoundSearch(val);
            }
        }
    };

    auto doSaveProject = [&]() {
        std::string fname = "flip_" + makeTimestampString() + ".flp";
        std::string full = std::string(PROJECTS_DIR) + "/" + fname;
        bool ok1 = saveProjectFile(full, proj);
        saveProjectFile(AUTOSAVE_PATH, proj);
        if (ok1) {
            activeProjectName = fname;
            setToast("Saved: " + fname);
        } else {
            setToast("Save failed!");
        }
    };

    auto runExportFormat = [&](int fmtIdx) {
        std::string outPath;
        bool ok = false;
        if (fmtIdx == 0) ok = exportFramePng(proj, curFrame, outPath);
        else if (fmtIdx == 1) ok = exportAnimGif(proj, outPath);
        else if (fmtIdx == 2) ok = exportFrameBmp(proj, curFrame, outPath);
        else if (fmtIdx == 3) ok = exportSpriteSheetPng(proj, outPath);

        inExportMenu = false;
        canvasDirty = true;
        if (ok) {
            size_t slash = outPath.rfind('/');
            setToast("Exported: " + (slash != std::string::npos ? outPath.substr(slash + 1) : outPath));
        } else {
            setToast("Export failed!");
        }
    };

    // Layout rects on Bottom Screen (640x480)
    const SDL_Rect canvasRect{ 64, 48, 512, 384 };

    // Top bar (clean 3-group icon layout across 640px with breathing room)
    // Group 1: Mode & Canvas (x=6..194)
    const SDL_Rect btnModePaint{ 6, 6, 52, 34 };
    const SDL_Rect btnModeAnim{ 62, 6, 48, 34 };
    const SDL_Rect btnPaper{ 118, 6, 36, 34 };
    const SDL_Rect btnOnionOrGrid{ 158, 6, 36, 34 };
    // Group 2: Edit & File icons (x=210..406)
    const SDL_Rect btnClear{ 210, 6, 36, 34 };
    const SDL_Rect btnNew{ 250, 6, 36, 34 };
    const SDL_Rect btnLoad{ 290, 6, 36, 34 };
    const SDL_Rect btnSave{ 330, 6, 36, 34 };
    const SDL_Rect btnExp{ 370, 6, 36, 34 };
    // Group 3: Sound, Online Gallery, Theme (x=422..634)
    const SDL_Rect btnSound{ 422, 6, 44, 34 };
    const SDL_Rect btnOnline{ 472, 6, 118, 34 };
    const SDL_Rect btnTheme{ 596, 6, 38, 34 };

    // Sound Studio buttons (1 BGM + 8 SE slots: SE1..SE8)
    const SDL_Rect btnSndBack{ 10, 6, 66, 32 };
    const SDL_Rect btnSndPlay{ 82, 6, 74, 32 };
    const SDL_Rect btnSndBgm{ 166, 6, 138, 32 };
    const SDL_Rect btnSndSeTabs[MAX_SE_SLOTS] = {
        { 10, 44, 74, 30 }, { 88, 44, 74, 30 }, { 166, 44, 74, 30 }, { 244, 44, 74, 30 },
        { 322, 44, 74, 30 }, { 400, 44, 74, 30 }, { 478, 44, 74, 30 }, { 556, 44, 74, 30 }
    };
    const SDL_Rect btnSndRec{ 22, 182, 134, 46 };
    const SDL_Rect btnSndTest{ 164, 182, 104, 46 };
    const SDL_Rect btnSndWav{ 276, 182, 114, 46 };
    const SDL_Rect btnSndFreesound{ 398, 182, 136, 46 };
    const SDL_Rect btnSndClear{ 542, 182, 76, 46 };
    const SDL_Rect btnSndFrPrev{ 82, 264, 40, 34 };
    const SDL_Rect rectSndFrInfo{ 128, 264, 96, 34 };
    const SDL_Rect btnSndFrNext{ 230, 264, 40, 34 };
    const SDL_Rect btnSndPin[MAX_SE_SLOTS] = {
        { 22, 306, 71, 40 }, { 97, 306, 71, 40 }, { 172, 306, 71, 40 }, { 247, 306, 71, 40 },
        { 322, 306, 71, 40 }, { 397, 306, 71, 40 }, { 472, 306, 71, 40 }, { 547, 306, 71, 40 }
    };
    // Sound sub-picker (WAV / Freesound) top buttons
    const SDL_Rect btnSndSubBack{ 10, 8, 74, 34 };
    const SDL_Rect btnSndSubSearch{ 90, 8, 92, 34 };
    const SDL_Rect btnSndSubTest{ 188, 8, 104, 34 };
    const SDL_Rect btnSndSubImport{ 298, 8, 164, 34 };
    const SDL_Rect btnSndSubUp{ 474, 8, 74, 34 };
    const SDL_Rect btnSndSubDn{ 554, 8, 76, 34 };

    // Online Gallery screen buttons
    const SDL_Rect btnGalOnBack{ 10, 8, 68, 34 };
    const SDL_Rect btnGalOnNew{ 84, 8, 62, 34 };
    const SDL_Rect btnGalOnTop{ 150, 8, 62, 34 };
    const SDL_Rect btnGalOnMine{ 216, 8, 68, 34 };
    const SDL_Rect btnGalOnRef{ 290, 8, 76, 34 };
    const SDL_Rect btnGalOnUp{ 372, 8, 120, 34 };
    const SDL_Rect btnGalOnSetup{ 498, 8, 92, 34 };
    const SDL_Rect btnGalOnTheme{ 596, 8, 34, 34 };

    const SDL_Rect btnGalOnStar{ 10, 48, 108, 32 };
    const SDL_Rect btnGalOnRemix{ 124, 48, 120, 32 };
    const SDL_Rect btnGalOnReport{ 250, 48, 86, 32 };
    const SDL_Rect btnGalOnDel{ 342, 48, 70, 32 };
    const SDL_Rect btnGalOnPgUp{ 476, 48, 74, 32 };
    const SDL_Rect btnGalOnPgDn{ 556, 48, 74, 32 };

    const SDL_Rect btnSetupServer{ 24, 72, 592, 88 };
    const SDL_Rect btnSetupNick{ 24, 174, 592, 88 };
    const SDL_Rect btnSetupTest{ 24, 282, 290, 52 };
    const SDL_Rect btnSetupDone{ 326, 282, 290, 52 };

    // Left rail: tools + undo/redo
    const SDL_Rect btnTools[5] = {
        { 4, 52, 54, 48 },
        { 4, 106, 54, 48 },
        { 4, 160, 54, 48 },
        { 4, 214, 54, 48 },
        { 4, 268, 54, 48 }
    };
    const char* TOOL_LABELS[5] = { "Pen", "Eras", "Fill", "Line", "Rect" };
    const SDL_Rect btnUndo{ 4, 326, 54, 48 };
    const SDL_Rect btnRedo{ 4, 380, 54, 48 };

    // Right rail: 4 recently-used colors + dropdown color picker button + 4 sizes + 4 patterns
    const SDL_Rect btnCols[4] = {
        { 582, 48, 54, 31 },
        { 582, 82, 54, 31 },
        { 582, 116, 54, 31 },
        { 582, 150, 54, 31 }
    };
    const SDL_Rect btnColorMenu{ 582, 185, 54, 34 };
    const SDL_Rect btnSizes[4] = {
        { 582, 226, 25, 34 },
        { 611, 226, 25, 34 },
        { 582, 264, 25, 34 },
        { 611, 264, 25, 34 }
    };
    const SDL_Rect btnPats[4] = {
        { 582, 312, 25, 42 },
        { 611, 312, 25, 42 },
        { 582, 358, 25, 42 },
        { 611, 358, 25, 42 }
    };

    // Dropdown / Flyout Color Picker panel (anchored right next to the 4-color bar)
    const SDL_Rect colorMenuRect{ 236, 48, 340, 384 };
    const SDL_Rect btnColorClose{ 544, 53, 26, 26 };
    const SDL_Rect wheelRect{ 246, 86, WHEEL_SIZE, WHEEL_SIZE };
    const SDL_Rect valSliderRect{ 416, 86, 26, WHEEL_SIZE };
    const SDL_Rect colorPreviewRect{ 452, 86, 116, 44 };
    const SDL_Rect btnColorUse{ 452, 136, 116, 36 };
    const SDL_Rect btnColorSaveSlot{ 452, 178, 116, 34 };
    const SDL_Rect btnColorClearSlot{ 452, 217, 116, 29 };
    const SDL_Rect btnDefaultCols[4] = {
        { 312, 256, 58, 32 },
        { 376, 256, 58, 32 },
        { 440, 256, 58, 32 },
        { 504, 256, 58, 32 }
    };
    const SDL_Rect btnCustomSlots[8] = {
        { 246, 322, 76, 44 }, { 328, 322, 76, 44 }, { 410, 322, 76, 44 }, { 492, 322, 76, 44 },
        { 246, 372, 76, 44 }, { 328, 372, 76, 44 }, { 410, 372, 76, 44 }, { 492, 372, 76, 44 }
    };

    auto updateWheelFromPoint = [&](int sx, int sy) {
        double cx = wheelRect.x + wheelRect.w * 0.5;
        double cy = wheelRect.y + wheelRect.h * 0.5;
        double dx = sx - cx;
        double dy = sy - cy;
        double dist = std::sqrt(dx * dx + dy * dy);
        wheelS = (float)std::clamp(dist / (double)WHEEL_RAD, 0.0, 1.0);
        double h = std::atan2(dy, dx) * (180.0 / 3.14159265358979323846);
        wheelH = (float)wrapDeg360(h);
    };

    auto updateValFromPoint = [&](int sy) {
        float t = (float)(sy - valSliderRect.y) / (float)std::max(1, valSliderRect.h);
        wheelV = std::clamp(1.0f - t, 0.0f, 1.0f);
        wheelTexDirty = true;
    };

    // Bottom bar (Anim mode) with direct FPS - / val / + stepper
    const SDL_Rect btnPlay{ 6, 439, 64, 36 };
    const SDL_Rect btnFpsDec{ 74, 439, 32, 36 };
    const SDL_Rect btnFps{ 108, 439, 62, 36 };
    const SDL_Rect btnFpsInc{ 172, 439, 32, 36 };
    const SDL_Rect btnPrev{ 210, 439, 44, 36 };
    const SDL_Rect rectFramePill{ 256, 439, 84, 36 };
    const SDL_Rect btnNext{ 342, 439, 44, 36 };
    const SDL_Rect btnAddFr{ 392, 439, 76, 36 };
    const SDL_Rect btnDupFr{ 474, 439, 76, 36 };
    const SDL_Rect btnDelFr{ 556, 439, 78, 36 };

    // Bottom bar (Paint mode)
    const SDL_Rect btnFlipH{ 6, 439, 78, 36 };
    const SDL_Rect btnFlipV{ 90, 439, 78, 36 };
    const SDL_Rect btnToAnim{ 494, 439, 140, 36 };

    // Gallery modal buttons
    const SDL_Rect btnGalBack{ 16, 12, 92, 36 };
    const SDL_Rect btnGalOpen{ 118, 12, 108, 36 };
    const SDL_Rect btnGalDel{ 236, 12, 96, 36 };
    const SDL_Rect btnGalUp{ 474, 12, 72, 36 };
    const SDL_Rect btnGalDn{ 552, 12, 72, 36 };

    // Drawing stroke state
    bool drawing = false;
    bool activeFingerValid = false;
    SDL_FingerID activeFingerId = 0;
    int lastCx = 0, lastCy = 0;
    int shapeStartX = 0, shapeStartY = 0;
    int shapeCurX = 0, shapeCurY = 0;
    FrameData shapePreviewFrame{};

    auto screenToCanvas = [&](int sx, int sy, int& cx, int& cy) -> bool {
        if (sx < canvasRect.x || sx >= canvasRect.x + canvasRect.w ||
            sy < canvasRect.y || sy >= canvasRect.y + canvasRect.h) return false;
        cx = std::clamp((sx - canvasRect.x) / 2, 0, CANVAS_W - 1);
        cy = std::clamp((sy - canvasRect.y) / 2, 0, CANVAS_H - 1);
        return true;
    };

    auto screenToCanvasClamped = [&](int sx, int sy, int& cx, int& cy) {
        cx = std::clamp((sx - canvasRect.x) / 2, 0, CANVAS_W - 1);
        cy = std::clamp((sy - canvasRect.y) / 2, 0, CANVAS_H - 1);
    };

    auto handlePointerDown = [&](int tx, int ty) {
        SDL_Point p{ tx, ty };

        // Confirmation dialog intercepts all taps when active
        if (confirmAction != CONFIRM_NONE) {
            const SDL_Rect dlgR{ 74, 122, 492, 236 };
            const SDL_Rect btnConfCancel{ 102, 294, 206, 46 };
            const SDL_Rect btnConfYes{ 332, 294, 206, 46 };
            if (SDL_PointInRect(&p, &btnConfYes)) {
                executeConfirmAction();
                return;
            }
            if (SDL_PointInRect(&p, &btnConfCancel) || !SDL_PointInRect(&p, &dlgR)) {
                confirmAction = CONFIRM_NONE;
            }
            return;
        }

        // Touch On-Screen Keyboard (OSK) modal takes priority
        if (oskPurpose != OSK_NONE) {
            static const char* ROWS_LO[4] = {
                "1234567890",
                "qwertyuiop",
                "asdfghjkl:",
                "zxcvbnm./-"
            };
            static const char* ROWS_HI[4] = {
                "1234567890",
                "QWERTYUIOP",
                "ASDFGHJKL_",
                "ZXCVBNM./-"
            };
            const char** rows = oskUpper ? ROWS_HI : ROWS_LO;
            for (int r = 0; r < 4; ++r) {
                for (int c = 0; c < 10; ++c) {
                    SDL_Rect kr{ 16 + c * 61, 134 + r * 58, 57, 52 };
                    if (SDL_PointInRect(&p, &kr)) {
                        size_t maxLen = (oskPurpose == OSK_SERVER) ? 64 : ((oskPurpose == OSK_NICK) ? 20 : 32);
                        if (oskBuffer.size() < maxLen) oskBuffer.push_back(rows[r][c]);
                        return;
                    }
                }
            }
            SDL_Rect btnShift{ 16, 372, 92, 48 };
            SDL_Rect btnSpace{ 114, 372, 174, 48 };
            SDL_Rect btnBksp{ 294, 372, 102, 48 };
            SDL_Rect btnCancel{ 402, 372, 106, 48 };
            SDL_Rect btnOk{ 514, 372, 110, 48 };
            if (SDL_PointInRect(&p, &btnShift)) { oskUpper = !oskUpper; return; }
            if (SDL_PointInRect(&p, &btnSpace)) {
                size_t maxLen = (oskPurpose == OSK_SERVER) ? 64 : ((oskPurpose == OSK_NICK) ? 20 : 32);
                if (oskPurpose != OSK_SERVER && oskBuffer.size() < maxLen) oskBuffer.push_back(' ');
                return;
            }
            if (SDL_PointInRect(&p, &btnBksp)) {
                if (!oskBuffer.empty()) oskBuffer.pop_back();
                return;
            }
            if (SDL_PointInRect(&p, &btnCancel)) { oskPurpose = OSK_NONE; return; }
            if (SDL_PointInRect(&p, &btnOk)) { commitOsk(); return; }
            return;
        }

        if (inOnlineSetup) {
            if (SDL_PointInRect(&p, &btnGalBack) || SDL_PointInRect(&p, &btnSetupDone)) {
                inOnlineSetup = false;
                refreshOnlineList(onlineSort);
                return;
            }
            if (SDL_PointInRect(&p, &btnSetupServer)) { openOsk(OSK_SERVER, galleryCfg.serverUrl); return; }
            if (SDL_PointInRect(&p, &btnSetupNick)) { openOsk(OSK_NICK, galleryCfg.nick); return; }
            if (SDL_PointInRect(&p, &btnSetupTest)) {
                if (galleryTestHealth(galleryCfg)) setToast("Connected OK: " + galleryCfg.serverUrl);
                else setToast("Connection failed: " + galleryCfg.serverUrl);
                return;
            }
            return;
        }

        if (inSoundMenu) {
            if (soundView == 1) {
                // Local SD sounds/*.wav picker
                if (SDL_PointInRect(&p, &btnSndSubBack)) { audio.stopAllPlayback(); soundView = 0; return; }
                if (SDL_PointInRect(&p, &btnSndSubUp)) {
                    if (!localWavs.empty()) {
                        wavSel = std::clamp(wavSel - 1, 0, (int)localWavs.size() - 1);
                        if (wavSel < wavScroll) wavScroll = wavSel;
                    }
                    return;
                }
                if (SDL_PointInRect(&p, &btnSndSubDn)) {
                    if (!localWavs.empty()) {
                        wavSel = std::clamp(wavSel + 1, 0, (int)localWavs.size() - 1);
                        if (wavSel >= wavScroll + 5) wavScroll = wavSel - 4;
                    }
                    return;
                }
                if (!localWavs.empty()) {
                    std::string full = std::string(SOUNDS_DIR) + "/" + localWavs[wavSel];
                    if (SDL_PointInRect(&p, &btnSndSubTest)) {
                        previewSelectedLocalWav();
                        return;
                    }
                    if (SDL_PointInRect(&p, &btnSndSubImport)) {
                        std::vector<int16_t> pcm;
                        if (loadWavTo8kMono(full, pcm, getSelectedTrackMaxSamples())) {
                            getSelectedTrack().samples = std::move(pcm);
                            audio.stopAllPlayback();
                            audio.triggerSe(MAX_SE_SLOTS, getSelectedTrack().samples);
                            setToast("Loaded " + localWavs[wavSel] + " -> " + getTrackName(soundTrackSel));
                            soundView = 0;
                        } else {
                            setToast("Failed to import WAV!");
                        }
                        return;
                    }
                }
                for (int r = 0; r < 5; ++r) {
                    SDL_Rect rowR{ 16, 62 + r * 72, 608, 64 };
                    int idx = wavScroll + r;
                    if (idx < (int)localWavs.size() && SDL_PointInRect(&p, &rowR)) {
                        wavSel = idx;
                        return;
                    }
                }
                return;
            }

            if (soundView == 2) {
                // Online Freesound CC0 results browser
                if (SDL_PointInRect(&p, &btnSndSubBack)) { audio.stopAllPlayback(); soundView = 0; return; }
                if (SDL_PointInRect(&p, &btnSndSubSearch)) { openOsk(OSK_SOUND_SEARCH, fsLastQuery); return; }
                if (SDL_PointInRect(&p, &btnSndSubUp)) {
                    if (!soundResults.empty()) {
                        fsSel = std::clamp(fsSel - 1, 0, (int)soundResults.size() - 1);
                        if (fsSel < fsScroll) fsScroll = fsSel;
                    }
                    return;
                }
                if (SDL_PointInRect(&p, &btnSndSubDn)) {
                    if (!soundResults.empty()) {
                        fsSel = std::clamp(fsSel + 1, 0, (int)soundResults.size() - 1);
                        if (fsSel >= fsScroll + 5) fsScroll = fsSel - 4;
                    }
                    return;
                }
                if (!soundResults.empty()) {
                    const SoundSearchItem& si = soundResults[fsSel];
                    if (SDL_PointInRect(&p, &btnSndSubTest)) {
                        previewSelectedFreesound();
                        return;
                    }
                    if (SDL_PointInRect(&p, &btnSndSubImport)) {
                        std::string localWav;
                        std::vector<int16_t> pcm;
                        if (galleryDownloadSoundWav(galleryCfg, si.id, getSelectedTrackMaxSec(), localWav) &&
                            loadWavTo8kMono(localWav, pcm, getSelectedTrackMaxSamples())) {
                            getSelectedTrack().samples = std::move(pcm);
                            audio.stopAllPlayback();
                            audio.triggerSe(MAX_SE_SLOTS, getSelectedTrack().samples);
                            setToast("Imported -> " + getTrackName(soundTrackSel) + " (" + formatDuration(getSelectedTrack().samples.size()) + ")");
                            soundView = 0;
                        } else {
                            setToast("Import failed!");
                        }
                        return;
                    }
                }
                for (int r = 0; r < 5; ++r) {
                    SDL_Rect rowR{ 16, 62 + r * 72, 608, 64 };
                    int idx = fsScroll + r;
                    if (idx < (int)soundResults.size() && SDL_PointInRect(&p, &rowR)) {
                        fsSel = idx;
                        return;
                    }
                }
                return;
            }

            // Main Sound Studio (soundView == 0)
            if (SDL_PointInRect(&p, &btnSndBack)) {
                if (audio.recording) finishMicRecording();
                stopProjectPlayback();
                inSoundMenu = false;
                canvasDirty = true;
                return;
            }
            if (SDL_PointInRect(&p, &btnSndPlay)) {
                if (audio.recording) finishMicRecording();
                if (playing) stopProjectPlayback();
                else startProjectPlayback();
                return;
            }
            if (SDL_PointInRect(&p, &btnSndBgm)) {
                if (audio.recording) finishMicRecording();
                soundTrackSel = 0;
                return;
            }
            for (int i = 0; i < MAX_SE_SLOTS; ++i) {
                if (SDL_PointInRect(&p, &btnSndSeTabs[i])) {
                    if (audio.recording) finishMicRecording();
                    soundTrackSel = i + 1;
                    return;
                }
            }
            if (SDL_PointInRect(&p, &btnSndRec)) {
                stopProjectPlayback();
                if (audio.recording) {
                    finishMicRecording();
                } else {
                    if (audio.startRecording(getSelectedTrackMaxSamples())) {
                        setToast("Recording " + getTrackName(soundTrackSel) + "... tap Stop when done");
                    } else {
                        setToast("Mic open failed!");
                    }
                }
                return;
            }
            if (SDL_PointInRect(&p, &btnSndTest)) {
                if (audio.recording) finishMicRecording();
                stopProjectPlayback();
                const auto& smp = getSelectedTrack().samples;
                if (!smp.empty()) {
                    if (audio.triggerSe(MAX_SE_SLOTS, smp)) setToast("Playing " + getTrackName(soundTrackSel));
                    else setToast("Audio speaker error! Check /tmp/rgds-flipnote.log");
                } else {
                    setToast(getTrackName(soundTrackSel) + " is empty");
                }
                return;
            }
            if (SDL_PointInRect(&p, &btnSndWav)) {
                if (audio.recording) finishMicRecording();
                stopProjectPlayback();
                localWavs = scanLocalWavs();
                wavSel = 0;
                wavScroll = 0;
                soundView = 1;
                return;
            }
            if (SDL_PointInRect(&p, &btnSndFreesound)) {
                if (audio.recording) finishMicRecording();
                stopProjectPlayback();
                openOsk(OSK_SOUND_SEARCH, fsLastQuery);
                return;
            }
            if (SDL_PointInRect(&p, &btnSndClear)) {
                if (audio.recording) audio.stopRecording();
                stopProjectPlayback();
                getSelectedTrack().samples.clear();
                setToast("Cleared " + getTrackName(soundTrackSel));
                return;
            }
            if (SDL_PointInRect(&p, &btnSndFrPrev)) {
                stopProjectPlayback();
                curFrame = (curFrame - 1 + (int)proj.frames.size()) % (int)proj.frames.size();
                canvasDirty = true;
                return;
            }
            if (SDL_PointInRect(&p, &btnSndFrNext)) {
                stopProjectPlayback();
                curFrame = (curFrame + 1) % (int)proj.frames.size();
                canvasDirty = true;
                return;
            }
            for (int k = 0; k < MAX_SE_SLOTS; ++k) {
                if (SDL_PointInRect(&p, &btnSndPin[k])) {
                    proj.syncSeMask();
                    uint8_t bit = (uint8_t)(1u << k);
                    if (playing) {
                        proj.frameSeMask[curFrame] |= bit;
                        if (!proj.se[k].samples.empty()) audio.triggerSe(k, proj.se[k].samples);
                        setToast("Stamped SE" + std::to_string(k + 1) + " on Frame " + std::to_string(curFrame + 1));
                    } else {
                        proj.frameSeMask[curFrame] ^= bit;
                        if ((proj.frameSeMask[curFrame] & bit) && !proj.se[k].samples.empty()) {
                            audio.triggerSe(k, proj.se[k].samples);
                        }
                    }
                    return;
                }
            }
            return;
        }

        if (inOnline) {
            if (inOnlineActionMenu) {
                const SDL_Rect modalR{ 70, 56, 500, 368 };
                const SDL_Rect btnActCancel{ 240, 376, 160, 36 };
                for (int i = 0; i < 3; ++i) {
                    SDL_Rect optR{ 92, 126 + i * 80, 456, 68 };
                    if (SDL_PointInRect(&p, &optR)) {
                        onlineActionSel = i;
                        runOnlineAction(i);
                        return;
                    }
                }
                if (SDL_PointInRect(&p, &btnActCancel) || !SDL_PointInRect(&p, &modalR)) {
                    inOnlineActionMenu = false;
                }
                return;
            }

            if (SDL_PointInRect(&p, &btnGalOnBack)) { audio.stopAllPlayback(); inOnline = false; canvasDirty = true; return; }
            if (SDL_PointInRect(&p, &btnGalOnNew)) { refreshOnlineList("new"); return; }
            if (SDL_PointInRect(&p, &btnGalOnTop)) { refreshOnlineList("top"); return; }
            if (SDL_PointInRect(&p, &btnGalOnMine)) { refreshOnlineList("mine"); return; }
            if (SDL_PointInRect(&p, &btnGalOnRef)) { refreshOnlineList(onlineSort); return; }
            if (SDL_PointInRect(&p, &btnGalOnUp)) { openOsk(OSK_TITLE, "My Flipnote"); return; }
            if (SDL_PointInRect(&p, &btnGalOnSetup)) { inOnlineSetup = true; return; }
            if (SDL_PointInRect(&p, &btnGalOnTheme)) {
                galleryCfg.darkMode = !galleryCfg.darkMode;
                saveGalleryConfig(galleryCfg);
                setToast(galleryCfg.darkMode ? "Dark Mode: ON" : "Dark Mode: OFF");
                return;
            }
            if (SDL_PointInRect(&p, &btnGalOnPgUp)) { onlineSel--; refreshOnlinePreview(); return; }
            if (SDL_PointInRect(&p, &btnGalOnPgDn)) { onlineSel++; refreshOnlinePreview(); return; }

            if (!onlinePosts.empty()) {
                GalleryPost& hp = onlinePosts[onlineSel];
                if (SDL_PointInRect(&p, &btnGalOnStar)) {
                    doOnlineToggleStar();
                    return;
                }
                if (SDL_PointInRect(&p, &btnGalOnRemix)) {
                    doOnlineRemix();
                    return;
                }
                if (SDL_PointInRect(&p, &btnGalOnReport)) {
                    if (galleryReportPost(galleryCfg, hp.id)) setToast("Reported #" + std::to_string(hp.id));
                    else setToast("Report failed");
                    return;
                }
                if (SDL_PointInRect(&p, &btnGalOnDel) && hp.isMine) {
                    confirmAction = CONFIRM_ONLINE_DELETE;
                    return;
                }
            }
            for (int r = 0; r < 5; ++r) {
                SDL_Rect rowR{ 10, 88 + r * 70, 620, 64 };
                int idx = onlineScroll + r;
                if (idx < (int)onlinePosts.size() && SDL_PointInRect(&p, &rowR)) {
                    if (onlineSel == idx) {
                        onlineActionSel = 0;
                        inOnlineActionMenu = true;
                    } else {
                        onlineSel = idx;
                        refreshOnlinePreview();
                    }
                    return;
                }
            }
            return;
        }

        if (inExportMenu) {
            if (SDL_PointInRect(&p, &btnGalBack)) {
                inExportMenu = false;
                canvasDirty = true;
                return;
            }
            for (int i = 0; i < 4; ++i) {
                SDL_Rect optR{ 24, 66 + i * 88, 592, 76 };
                if (SDL_PointInRect(&p, &optR)) {
                    exportSel = i;
                    runExportFormat(i);
                    return;
                }
            }
            return;
        }

        if (inGallery) {
            if (SDL_PointInRect(&p, &btnGalBack)) {
                inGallery = false;
                canvasDirty = true;
                return;
            }
            if (SDL_PointInRect(&p, &btnGalUp)) {
                gallerySel--;
                refreshGalleryPreview();
                return;
            }
            if (SDL_PointInRect(&p, &btnGalDn)) {
                gallerySel++;
                refreshGalleryPreview();
                return;
            }
            if (SDL_PointInRect(&p, &btnGalOpen) && !galleryItems.empty()) {
                Project loaded;
                if (loadProjectFile(galleryItems[gallerySel].fullPath, loaded)) {
                    proj = std::move(loaded);
                    curFrame = 0;
                    curInk = resolveSwatchToProjectInk(proj, activeSwatch);
                    undoStack.clear();
                    redoStack.clear();
                    activeProjectName = galleryItems[gallerySel].filename;
                    inGallery = false;
                    canvasDirty = true;
                    setToast("Loaded: " + activeProjectName);
                } else {
                    setToast("Failed to load file!");
                }
                return;
            }
            if (SDL_PointInRect(&p, &btnGalDel) && !galleryItems.empty()) {
                confirmAction = CONFIRM_GAL_DELETE;
                return;
            }
            for (int r = 0; r < 6; ++r) {
                SDL_Rect rowR{ 16, 64 + r * 62, 608, 56 };
                int idx = galleryScroll + r;
                if (idx < (int)galleryItems.size() && SDL_PointInRect(&p, &rowR)) {
                    if (gallerySel == idx) {
                        Project loaded;
                        if (loadProjectFile(galleryItems[gallerySel].fullPath, loaded)) {
                            proj = std::move(loaded);
                            curFrame = 0;
                            curInk = resolveSwatchToProjectInk(proj, activeSwatch);
                            undoStack.clear();
                            redoStack.clear();
                            activeProjectName = galleryItems[gallerySel].filename;
                            inGallery = false;
                            canvasDirty = true;
                            setToast("Loaded: " + activeProjectName);
                        }
                    } else {
                        gallerySel = idx;
                        refreshGalleryPreview();
                    }
                    return;
                }
            }
            return;
        }

        // Dropdown Color Picker flyout panel intercepts taps when open
        if (inColorMenu) {
            if (SDL_PointInRect(&p, &btnColorMenu) || SDL_PointInRect(&p, &btnColorClose)) {
                inColorMenu = false;
                return;
            }
            for (int i = 0; i < 4; ++i) {
                if (SDL_PointInRect(&p, &btnCols[i])) {
                    selectSwatch(galleryCfg.recentColors[i], false);
                    return;
                }
            }
            if (SDL_PointInRect(&p, &wheelRect)) {
                draggingWheel = true;
                updateWheelFromPoint(tx, ty);
                return;
            }
            if (SDL_PointInRect(&p, &valSliderRect)) {
                draggingVal = true;
                updateValFromPoint(ty);
                return;
            }
            if (SDL_PointInRect(&p, &btnColorUse)) {
                uint32_t picked = hsvToARGB(wheelH, wheelS, wheelV);
                selectSwatch(SwatchColor{ 0, picked }, true);
                inColorMenu = false;
                setToast("Color: #" + argbToHex(picked));
                return;
            }
            if (SDL_PointInRect(&p, &btnColorSaveSlot)) {
                uint32_t picked = hsvToARGB(wheelH, wheelS, wheelV);
                galleryCfg.customSlots[selectedCustomSlot] = picked;
                saveGalleryConfig(galleryCfg);
                selectSwatch(SwatchColor{ 0, picked }, true);
                setToast("Saved #" + argbToHex(picked) + " -> Slot " + std::to_string(selectedCustomSlot + 1));
                return;
            }
            if (SDL_PointInRect(&p, &btnColorClearSlot)) {
                if (galleryCfg.customSlots[selectedCustomSlot] != 0) {
                    galleryCfg.customSlots[selectedCustomSlot] = 0;
                    saveGalleryConfig(galleryCfg);
                    setToast("Cleared Slot " + std::to_string(selectedCustomSlot + 1));
                }
                return;
            }
            for (int i = 0; i < 4; ++i) {
                if (SDL_PointInRect(&p, &btnDefaultCols[i])) {
                    selectSwatch(SwatchColor{ (uint8_t)(i + 1), 0 }, true);
                    setToast("Selected default color #" + std::to_string(i + 1));
                    return;
                }
            }
            for (int i = 0; i < 8; ++i) {
                if (SDL_PointInRect(&p, &btnCustomSlots[i])) {
                    selectedCustomSlot = i;
                    if (galleryCfg.customSlots[i] == 0) {
                        // Empty slot: 1-tap saves current wheel color into this slot and activates it
                        uint32_t picked = hsvToARGB(wheelH, wheelS, wheelV);
                        galleryCfg.customSlots[i] = picked;
                        saveGalleryConfig(galleryCfg);
                        selectSwatch(SwatchColor{ 0, picked }, true);
                        setToast("Saved #" + argbToHex(picked) + " -> Slot " + std::to_string(i + 1));
                    } else {
                        // Filled slot: select & activate it (user can tap Save Slot to overwrite with wheel color)
                        selectSwatch(SwatchColor{ 0, galleryCfg.customSlots[i] }, true);
                        setToast("Slot " + std::to_string(i + 1) + ": #" + argbToHex(galleryCfg.customSlots[i]));
                    }
                    return;
                }
            }
            if (!SDL_PointInRect(&p, &colorMenuRect)) {
                inColorMenu = false;
            }
            return;
        }

        // Canvas hit?
        int cx = 0, cy = 0;
        if (screenToCanvas(tx, ty, cx, cy)) {
            if (playing) playing = false;
            if (tool == TOOL_FILL) {
                pushUndo();
                floodFill(proj.frames[curFrame], cx, cy, curInk, curPat);
                canvasDirty = true;
                return;
            }
            drawing = true;
            lastCx = cx;
            lastCy = cy;
            shapeStartX = cx;
            shapeStartY = cy;
            shapeCurX = cx;
            shapeCurY = cy;
            if (tool == TOOL_PEN || tool == TOOL_ERASER) {
                pushUndo();
                int rad = (tool == TOOL_ERASER) ? (BRUSH_RADII[sizeIdx] + 1) : BRUSH_RADII[sizeIdx];
                drawBrushDisc(proj.frames[curFrame], cx, cy, rad, curInk, curPat, tool == TOOL_ERASER);
                canvasDirty = true;
            } else {
                shapePreviewFrame = proj.frames[curFrame];
                if (tool == TOOL_LINE) drawBrushLine(shapePreviewFrame, cx, cy, cx, cy, BRUSH_RADII[sizeIdx], curInk, curPat, false);
                else if (tool == TOOL_RECT) drawRectShape(shapePreviewFrame, cx, cy, cx, cy, BRUSH_RADII[sizeIdx], curInk, curPat);
                canvasDirty = true;
            }
            return;
        }

        // Top bar buttons
        if (SDL_PointInRect(&p, &btnModePaint)) {
            proj.modeAnim = false;
            playing = false;
            canvasDirty = true;
            setToast("Paint Mode (single drawing)");
            return;
        }
        if (SDL_PointInRect(&p, &btnModeAnim)) {
            proj.modeAnim = true;
            canvasDirty = true;
            setToast("Flipnote Anim Mode");
            return;
        }
        if (SDL_PointInRect(&p, &btnPaper)) {
            proj.paperDark = !proj.paperDark;
            canvasDirty = true;
            setToast(proj.paperDark ? "Paper: Black" : "Paper: White");
            return;
        }
        if (SDL_PointInRect(&p, &btnOnionOrGrid)) {
            if (proj.modeAnim) {
                onionSkin = !onionSkin;
                setToast(onionSkin ? "Onion Skin: ON" : "Onion Skin: OFF");
            } else {
                showGrid = !showGrid;
                setToast(showGrid ? "16px Grid: ON" : "16px Grid: OFF");
            }
            canvasDirty = true;
            return;
        }
        if (SDL_PointInRect(&p, &btnClear)) {
            playing = false;
            confirmAction = CONFIRM_CLEAR_FRAME;
            return;
        }
        if (SDL_PointInRect(&p, &btnNew)) {
            playing = false;
            confirmAction = CONFIRM_NEW_PROJECT;
            return;
        }
        if (SDL_PointInRect(&p, &btnLoad)) { openGallery(); return; }
        if (SDL_PointInRect(&p, &btnSave)) { doSaveProject(); return; }
        if (SDL_PointInRect(&p, &btnExp)) { openExportMenu(); return; }
        if (SDL_PointInRect(&p, &btnSound)) { openSoundMenu(); return; }
        if (SDL_PointInRect(&p, &btnOnline)) { openOnline(); return; }
        if (SDL_PointInRect(&p, &btnTheme)) {
            galleryCfg.darkMode = !galleryCfg.darkMode;
            saveGalleryConfig(galleryCfg);
            setToast(galleryCfg.darkMode ? "Dark Mode: ON" : "Dark Mode: OFF");
            return;
        }

        // Left rail: tools & undo/redo
        for (int i = 0; i < 5; ++i) {
            if (SDL_PointInRect(&p, &btnTools[i])) {
                tool = (ToolType)i;
                if (tool != TOOL_ERASER) prevNonEraserTool = tool;
                setToast(std::string("Tool: ") + TOOL_LABELS[i]);
                return;
            }
        }
        if (SDL_PointInRect(&p, &btnUndo)) { doUndo(); return; }
        if (SDL_PointInRect(&p, &btnRedo)) { doRedo(); return; }

        // Right rail: 4 recent colors, color dropdown button, sizes, patterns
        if (SDL_PointInRect(&p, &btnColorMenu)) {
            inColorMenu = !inColorMenu;
            if (inColorMenu) {
                playing = false;
                wheelTexDirty = true;
            }
            return;
        }
        for (int i = 0; i < 4; ++i) {
            if (SDL_PointInRect(&p, &btnCols[i])) {
                selectSwatch(galleryCfg.recentColors[i], false);
                return;
            }
            if (SDL_PointInRect(&p, &btnSizes[i])) {
                sizeIdx = i;
                return;
            }
            if (SDL_PointInRect(&p, &btnPats[i])) {
                curPat = (PatternType)i;
                if (tool == TOOL_ERASER) tool = prevNonEraserTool;
                return;
            }
        }

        // Bottom bar
        if (proj.modeAnim) {
            if (SDL_PointInRect(&p, &btnPlay)) {
                if (playing) stopProjectPlayback();
                else startProjectPlayback();
                return;
            }
            if (SDL_PointInRect(&p, &btnFpsDec)) {
                if (proj.fpsIdx > 0) proj.fpsIdx--;
                setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                return;
            }
            if (SDL_PointInRect(&p, &btnFpsInc)) {
                if (proj.fpsIdx < NUM_FPS - 1) proj.fpsIdx++;
                setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                return;
            }
            if (SDL_PointInRect(&p, &btnFps)) {
                proj.fpsIdx = (proj.fpsIdx + 1) % NUM_FPS;
                setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                return;
            }
            if (SDL_PointInRect(&p, &btnPrev)) {
                playing = false;
                curFrame = (curFrame - 1 + (int)proj.frames.size()) % (int)proj.frames.size();
                canvasDirty = true;
                return;
            }
            if (SDL_PointInRect(&p, &btnNext)) {
                playing = false;
                curFrame = (curFrame + 1) % (int)proj.frames.size();
                canvasDirty = true;
                return;
            }
            if (SDL_PointInRect(&p, &rectFramePill)) {
                playing = false;
                curFrame = 0;
                canvasDirty = true;
                setToast("Jumped to Frame 1");
                return;
            }
            if (SDL_PointInRect(&p, &btnAddFr)) {
                playing = false;
                if ((int)proj.frames.size() >= MAX_FRAMES) { setToast("Max 99 frames!"); return; }
                FrameData blank{};
                blank.fill(0);
                proj.frames.insert(proj.frames.begin() + curFrame + 1, blank);
                proj.syncSeMask();
                proj.frameSeMask.insert(proj.frameSeMask.begin() + curFrame + 1, 0);
                curFrame++;
                undoStack.clear();
                redoStack.clear();
                canvasDirty = true;
                setToast("Added Frame " + std::to_string(curFrame + 1));
                return;
            }
            if (SDL_PointInRect(&p, &btnDupFr)) {
                playing = false;
                if ((int)proj.frames.size() >= MAX_FRAMES) { setToast("Max 99 frames!"); return; }
                FrameData copy = proj.frames[curFrame];
                proj.frames.insert(proj.frames.begin() + curFrame + 1, copy);
                proj.syncSeMask();
                proj.frameSeMask.insert(proj.frameSeMask.begin() + curFrame + 1, 0);
                curFrame++;
                undoStack.clear();
                redoStack.clear();
                canvasDirty = true;
                setToast("Duplicated -> Frame " + std::to_string(curFrame + 1));
                return;
            }
            if (SDL_PointInRect(&p, &btnDelFr)) {
                playing = false;
                confirmAction = CONFIRM_DEL_FRAME;
                return;
            }
        } else {
            if (SDL_PointInRect(&p, &btnFlipH)) {
                pushUndo();
                flipHorizontal(proj.frames[curFrame]);
                canvasDirty = true;
                setToast("Flipped Horizontal");
                return;
            }
            if (SDL_PointInRect(&p, &btnFlipV)) {
                pushUndo();
                flipVertical(proj.frames[curFrame]);
                canvasDirty = true;
                setToast("Flipped Vertical");
                return;
            }
            if (SDL_PointInRect(&p, &btnToAnim)) {
                proj.modeAnim = true;
                canvasDirty = true;
                setToast("Switched to Anim Mode");
                return;
            }
        }
    };

    auto handlePointerMove = [&](int tx, int ty) {
        if (inColorMenu) {
            if (draggingWheel) { updateWheelFromPoint(tx, ty); return; }
            if (draggingVal) { updateValFromPoint(ty); return; }
            return;
        }
        if (!drawing || inGallery || inExportMenu || inOnline || inOnlineSetup || oskPurpose != OSK_NONE) return;
        int cx = 0, cy = 0;
        screenToCanvasClamped(tx, ty, cx, cy);
        if (tool == TOOL_PEN || tool == TOOL_ERASER) {
            int rad = (tool == TOOL_ERASER) ? (BRUSH_RADII[sizeIdx] + 1) : BRUSH_RADII[sizeIdx];
            drawBrushLine(proj.frames[curFrame], lastCx, lastCy, cx, cy, rad, curInk, curPat, tool == TOOL_ERASER);
            lastCx = cx;
            lastCy = cy;
            canvasDirty = true;
        } else if (tool == TOOL_LINE || tool == TOOL_RECT) {
            shapeCurX = cx;
            shapeCurY = cy;
            shapePreviewFrame = proj.frames[curFrame];
            if (tool == TOOL_LINE) {
                drawBrushLine(shapePreviewFrame, shapeStartX, shapeStartY, shapeCurX, shapeCurY, BRUSH_RADII[sizeIdx], curInk, curPat, false);
            } else {
                drawRectShape(shapePreviewFrame, shapeStartX, shapeStartY, shapeCurX, shapeCurY, BRUSH_RADII[sizeIdx], curInk, curPat);
            }
            canvasDirty = true;
        }
    };

    auto handlePointerUp = [&]() {
        draggingWheel = false;
        draggingVal = false;
        if (!drawing) return;
        if (tool == TOOL_LINE || tool == TOOL_RECT) {
            pushUndo();
            proj.frames[curFrame] = shapePreviewFrame;
            canvasDirty = true;
        }
        drawing = false;
    };

    std::vector<uint32_t> topPixels(CANVAS_PIXELS, 0);
    std::vector<uint32_t> botPixels(CANVAS_PIXELS, 0);

    bool running = true;
    SDL_Event e;

    while (running) {
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                running = false;
            } else if (e.type == SDL_KEYDOWN) {
                if (e.key.keysym.sym == SDLK_ESCAPE || e.key.keysym.sym == SDLK_q) running = false;
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN) {
                switch (e.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_START:
                        running = false;
                        break;
                    // RG DS Plus uses Nintendo layout: physical B (South) == SDL_CONTROLLER_BUTTON_A
                    case SDL_CONTROLLER_BUTTON_A:
                        if (confirmAction != CONFIRM_NONE) {
                            confirmAction = CONFIRM_NONE;
                        } else if (oskPurpose != OSK_NONE) {
                            oskPurpose = OSK_NONE;
                        } else if (inSoundMenu) {
                            if (audio.recording) {
                                finishMicRecording();
                            } else if (soundView != 0) {
                                audio.stopAllPlayback();
                                soundView = 0;
                            } else {
                                stopProjectPlayback();
                                inSoundMenu = false;
                                canvasDirty = true;
                            }
                        } else if (inOnlineSetup) {
                            inOnlineSetup = false;
                            refreshOnlineList(onlineSort);
                        } else if (inOnlineActionMenu) {
                            inOnlineActionMenu = false;
                        } else if (inOnline) {
                            audio.stopAllPlayback();
                            inOnline = false;
                            canvasDirty = true;
                        } else if (inExportMenu) {
                            inExportMenu = false;
                            canvasDirty = true;
                        } else if (inColorMenu) {
                            inColorMenu = false;
                        } else if (inGallery) {
                            inGallery = false;
                            canvasDirty = true;
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                        if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE) doUndo();
                        break;
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                        if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE) doRedo();
                        break;
                    case SDL_CONTROLLER_BUTTON_Y:
                        if (inOnline && !inOnlineSetup && !inOnlineActionMenu && oskPurpose == OSK_NONE && !onlinePosts.empty()) {
                            doOnlineToggleStar();
                        } else if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE) {
                            if (tool == TOOL_ERASER) {
                                tool = prevNonEraserTool;
                                setToast(std::string("Tool: ") + TOOL_LABELS[(int)tool]);
                            } else {
                                prevNonEraserTool = tool;
                                tool = TOOL_ERASER;
                                setToast("Tool: Eraser");
                            }
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_X:
                        if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE) {
                            if (proj.modeAnim) {
                                onionSkin = !onionSkin;
                                setToast(onionSkin ? "Onion Skin: ON" : "Onion Skin: OFF");
                            } else {
                                showGrid = !showGrid;
                                setToast(showGrid ? "16px Grid: ON" : "16px Grid: OFF");
                            }
                            canvasDirty = true;
                        }
                        break;
                    // RG DS Plus uses Nintendo layout: physical A (East) == SDL_CONTROLLER_BUTTON_B
                    case SDL_CONTROLLER_BUTTON_B:
                        if (confirmAction != CONFIRM_NONE) {
                            executeConfirmAction();
                        } else if (oskPurpose != OSK_NONE) {
                            commitOsk();
                        } else if (inSoundMenu && soundView == 0) {
                            if (audio.recording) finishMicRecording();
                            else if (playing) stopProjectPlayback();
                            else startProjectPlayback();
                        } else if (inSoundMenu && soundView == 1) {
                            previewSelectedLocalWav();
                        } else if (inSoundMenu && soundView == 2) {
                            previewSelectedFreesound();
                        } else if (inOnline && inOnlineActionMenu && !onlinePosts.empty()) {
                            runOnlineAction(onlineActionSel);
                        } else if (inOnline && !inOnlineSetup && !onlinePosts.empty()) {
                            onlineActionSel = 0;
                            inOnlineActionMenu = true;
                        } else if (inExportMenu) {
                            runExportFormat(exportSel);
                        } else if (inColorMenu) {
                            inColorMenu = false;
                        } else if (inGallery) {
                            if (!galleryItems.empty()) {
                                Project loaded;
                                if (loadProjectFile(galleryItems[gallerySel].fullPath, loaded)) {
                                    proj = std::move(loaded);
                                    curFrame = 0;
                                    curInk = resolveSwatchToProjectInk(proj, activeSwatch);
                                    undoStack.clear();
                                    redoStack.clear();
                                    activeProjectName = galleryItems[gallerySel].filename;
                                    inGallery = false;
                                    canvasDirty = true;
                                    setToast("Loaded: " + activeProjectName);
                                }
                            }
                        } else if (!inOnline && !inSoundMenu && proj.modeAnim) {
                            if (playing) stopProjectPlayback();
                            else startProjectPlayback();
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_BACK:
                        if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE) {
                            doSaveProject();
                            runExportFormat(0); // quick PNG export
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                        if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx > 0) proj.fpsIdx--;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE && proj.modeAnim) {
                            curFrame = (curFrame - 1 + (int)proj.frames.size()) % (int)proj.frames.size();
                            canvasDirty = true;
                        } else if (!inGallery && !inExportMenu && !inOnline && !inColorMenu && oskPurpose == OSK_NONE) {
                            int curSlot = 0;
                            for (int i = 0; i < 4; ++i) {
                                if (swatchesEqual(galleryCfg.recentColors[i], activeSwatch)) { curSlot = i; break; }
                            }
                            selectSwatch(galleryCfg.recentColors[(curSlot + 3) % 4], false);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                        if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx < NUM_FPS - 1) proj.fpsIdx++;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inGallery && !inExportMenu && !inOnline && oskPurpose == OSK_NONE && proj.modeAnim) {
                            curFrame = (curFrame + 1) % (int)proj.frames.size();
                            canvasDirty = true;
                        } else if (!inGallery && !inExportMenu && !inOnline && !inColorMenu && oskPurpose == OSK_NONE) {
                            int curSlot = 0;
                            for (int i = 0; i < 4; ++i) {
                                if (swatchesEqual(galleryCfg.recentColors[i], activeSwatch)) { curSlot = i; break; }
                            }
                            selectSwatch(galleryCfg.recentColors[(curSlot + 1) % 4], false);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                        if (inOnline && inOnlineActionMenu) {
                            onlineActionSel = (onlineActionSel + 2) % 3;
                        } else if (inOnline && !inOnlineSetup && oskPurpose == OSK_NONE) {
                            onlineSel--;
                            refreshOnlinePreview();
                        } else if (inSoundMenu && soundView == 1 && !localWavs.empty()) {
                            wavSel = std::clamp(wavSel - 1, 0, (int)localWavs.size() - 1);
                            if (wavSel < wavScroll) wavScroll = wavSel;
                        } else if (inSoundMenu && soundView == 2 && !soundResults.empty()) {
                            fsSel = std::clamp(fsSel - 1, 0, (int)soundResults.size() - 1);
                            if (fsSel < fsScroll) fsScroll = fsSel;
                        } else if (inExportMenu) {
                            exportSel = (exportSel + 3) % 4;
                        } else if (inColorMenu) {
                            inColorMenu = false;
                        } else if (inGallery) {
                            gallerySel--;
                            refreshGalleryPreview();
                        } else if (!inOnline && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx < NUM_FPS - 1) proj.fpsIdx++;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inOnline && oskPurpose == OSK_NONE) {
                            sizeIdx = std::min(3, sizeIdx + 1);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                        if (inOnline && inOnlineActionMenu) {
                            onlineActionSel = (onlineActionSel + 1) % 3;
                        } else if (inOnline && !inOnlineSetup && oskPurpose == OSK_NONE) {
                            onlineSel++;
                            refreshOnlinePreview();
                        } else if (inSoundMenu && soundView == 1 && !localWavs.empty()) {
                            wavSel = std::clamp(wavSel + 1, 0, (int)localWavs.size() - 1);
                            if (wavSel >= wavScroll + 5) wavScroll = wavSel - 4;
                        } else if (inSoundMenu && soundView == 2 && !soundResults.empty()) {
                            fsSel = std::clamp(fsSel + 1, 0, (int)soundResults.size() - 1);
                            if (fsSel >= fsScroll + 5) fsScroll = fsSel - 4;
                        } else if (inExportMenu) {
                            exportSel = (exportSel + 1) % 4;
                        } else if (inColorMenu) {
                            inColorMenu = false;
                        } else if (inGallery) {
                            gallerySel++;
                            refreshGalleryPreview();
                        } else if (!inOnline && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx > 0) proj.fpsIdx--;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inOnline && oskPurpose == OSK_NONE) {
                            sizeIdx = std::max(0, sizeIdx - 1);
                        }
                        break;
                }
            } else if (e.type == SDL_FINGERDOWN) {
                if (!activeFingerValid) {
                    activeFingerValid = true;
                    activeFingerId = e.tfinger.fingerId;
                    int tx = (int)(e.tfinger.x * UI_W);
                    int ty = (int)(e.tfinger.y * UI_H);
                    handlePointerDown(tx, ty);
                }
            } else if (e.type == SDL_FINGERMOTION) {
                if (activeFingerValid && e.tfinger.fingerId == activeFingerId) {
                    int tx = (int)(e.tfinger.x * UI_W);
                    int ty = (int)(e.tfinger.y * UI_H);
                    handlePointerMove(tx, ty);
                }
            } else if (e.type == SDL_FINGERUP) {
                if (activeFingerValid && e.tfinger.fingerId == activeFingerId) {
                    activeFingerValid = false;
                    handlePointerUp();
                }
            } else if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button == SDL_BUTTON_LEFT) {
                handlePointerDown(e.button.x, e.button.y);
            } else if (e.type == SDL_MOUSEMOTION && (e.motion.state & SDL_BUTTON_LMASK)) {
                handlePointerMove(e.motion.x, e.motion.y);
            } else if (e.type == SDL_MOUSEBUTTONUP && e.button.button == SDL_BUTTON_LEFT) {
                handlePointerUp();
            }
        }

        Uint32 now = SDL_GetTicks();
        if (audio.recAutoStopped) {
            audio.recAutoStopped = false;
            finishMicRecording();
        }
        if (inOnline && onlineHasPreview && onlinePreviewProj.frames.size() > 1) {
            Uint32 stepMs = (Uint32)(1000 / FPS_OPTIONS[onlinePreviewProj.fpsIdx]);
            if (now - onlineLastFrameMs >= stepMs) {
                onlineLastFrameMs = now;
                onlinePreviewFrame = (onlinePreviewFrame + 1) % (int)onlinePreviewProj.frames.size();
                triggerFrameSeAudio(onlinePreviewProj, onlinePreviewFrame);
                canvasDirty = true;
            }
        } else if (playing && (proj.modeAnim || inSoundMenu) && proj.frames.size() > 1 && !inGallery && !inExportMenu && !inOnline) {
            Uint32 stepMs = (Uint32)(1000 / FPS_OPTIONS[proj.fpsIdx]);
            if (now - lastPlayStepMs >= stepMs) {
                lastPlayStepMs = now;
                curFrame = (curFrame + 1) % (int)proj.frames.size();
                triggerFrameSeAudio(proj, curFrame);
                canvasDirty = true;
            }
        }

        // Update canvas textures only when dirty
        if (canvasDirty) {
            canvasDirty = false;
            const FrameData* shapePrev = (drawing && (tool == TOOL_LINE || tool == TOOL_RECT)) ? &shapePreviewFrame : nullptr;

            if (inOnline && onlineHasPreview && !onlinePreviewProj.frames.empty()) {
                int hf = std::clamp(onlinePreviewFrame, 0, (int)onlinePreviewProj.frames.size() - 1);
                renderFrameToPixels(topPixels, onlinePreviewProj, onlinePreviewProj.frames[hf], nullptr, false, nullptr);
            } else if (inGallery && galleryHasPreview) {
                renderFrameToPixels(topPixels, galleryPreviewProj, galleryPreviewProj.frames[0], nullptr, false, nullptr);
            } else {
                renderFrameToPixels(topPixels, proj, proj.frames[curFrame], nullptr, false, shapePrev);
            }
            SDL_UpdateTexture(topTex, nullptr, topPixels.data(), CANVAS_W * (int)sizeof(uint32_t));

            if (botTex) {
                const FrameData* onionPrev = nullptr;
                if (proj.modeAnim && onionSkin && !playing && curFrame > 0) {
                    onionPrev = &proj.frames[curFrame - 1];
                }
                renderFrameToPixels(botPixels, proj, proj.frames[curFrame], onionPrev, !proj.modeAnim && showGrid, shapePrev);
                SDL_UpdateTexture(botTex, nullptr, botPixels.data(), CANVAS_W * (int)sizeof(uint32_t));
            }
        }

        UiTheme th = makeUiTheme(galleryCfg.darkMode);
        SDL_Color white{255, 253, 247, 255};
        SDL_Color darkEdge{24, 22, 20, 255};
        SDL_Color orange{255, 107, 0, 255};
        SDL_Color green{24, 168, 73, 255};
        SDL_Color gold{255, 202, 40, 255};
        SDL_Color galleryBlue{30, 107, 240, 255};

        // --- TOP SCREEN: Flipbook Theatre Preview ---
        drawDeskBackground(topRen, th);

        // Signature Flipnote Orange top banner with notebook binding rings & thick black edge
        SDL_Rect topHdr{ 0, 0, UI_W, 42 };
        SDL_SetRenderDrawColor(topRen, orange.r, orange.g, orange.b, 255);
        SDL_RenderFillRect(topRen, &topHdr);
        SDL_SetRenderDrawColor(topRen, 255, 248, 232, 255);
        for (int rx = 10; rx < UI_W; rx += 24) {
            SDL_Rect ring{ rx, 2, 8, 4 };
            SDL_RenderFillRect(topRen, &ring);
        }
        SDL_Rect hdrEdge{ 0, 39, UI_W, 3 };
        SDL_SetRenderDrawColor(topRen, darkEdge.r, darkEdge.g, darkEdge.b, 255);
        SDL_RenderFillRect(topRen, &hdrEdge);

        drawPolandballIcon(topRen, 12, 10);
        drawText(topRen, fontBig, "RGDS Flipnote", 46, 11, darkEdge);
        drawText(topRen, fontBig, "RGDS Flipnote", 44, 9, white);

        std::ostringstream sMode;
        if (inOnline) {
            if (!onlinePosts.empty() && onlineHasPreview) {
                const GalleryPost& hp = onlinePosts[onlineSel];
                sMode << "GALLERY  * " << hp.stars << " | " << hp.frames << "f " << hp.fps << "fps";
            } else {
                sMode << "ONLINE GALLERY";
            }
        } else if (inSoundMenu) {
            sMode << "SOUND STUDIO" << (audio.recording ? " [REC]" : "");
        } else if (inExportMenu) {
            sMode << "EXPORT FORMAT";
        } else if (inGallery) {
            sMode << "GALLERY PREVIEW";
        } else if (proj.modeAnim) {
            sMode << (playing ? "PLAY " : "ANIM ")
                  << (curFrame + 1) << "/" << proj.frames.size()
                  << " | " << FPS_OPTIONS[proj.fpsIdx] << " FPS";
        } else {
            sMode << "PAINT | 256x192";
        }
        // Crisp mode pill in top header
        int mw = 0, mh = 0;
        if (fontSmall) TTF_SizeUTF8(fontSmall, sMode.str().c_str(), &mw, &mh);
        SDL_Rect modePill{ 226, 9, std::min(220, mw + 18), 24 };
        SDL_Color pillBg = playing ? green : th.cardBg;
        SDL_SetRenderDrawColor(topRen, pillBg.r, pillBg.g, pillBg.b, 255);
        SDL_RenderFillRect(topRen, &modePill);
        drawThickBorder(topRen, modePill, darkEdge, 2);
        drawTextCentered(topRen, fontSmall, sMode.str(), modePill, playing ? white : th.ink);

        {
            int fw = 0, fh = 0;
            if (fontTiny) TTF_SizeUTF8(fontTiny, activeProjectName.c_str(), &fw, &fh);
            drawText(topRen, fontTiny, activeProjectName, std::max(452, UI_W - 10 - fw), 14, white);
        }

        // Clean 512x384 Flipnote notebook page with hard drop shadow + 3px border
        SDL_Rect topShadow{ 66, 51, 516, 388 };
        SDL_SetRenderDrawColor(topRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
        SDL_RenderFillRect(topRen, &topShadow);
        SDL_Rect topBorder{ 61, 45, 518, 390 };
        SDL_SetRenderDrawColor(topRen, th.border.r, th.border.g, th.border.b, 255);
        SDL_RenderFillRect(topRen, &topBorder);
        SDL_Rect topArt{ 64, 48, 512, 384 };
        SDL_RenderCopy(topRen, topTex, nullptr, &topArt);

        // Timeline progress bar under preview in Anim mode
        if (proj.modeAnim && !inGallery && !inOnline) {
            SDL_Rect barBg{ 64, 439, 512, 8 };
            SDL_SetRenderDrawColor(topRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
            SDL_RenderFillRect(topRen, &barBg);
            int segW = std::max(10, 512 / (int)proj.frames.size());
            int segX = 64 + (int)((double)curFrame / std::max(1, (int)proj.frames.size()) * 512.0);
            SDL_Rect barFg{ segX, 439, std::min(segW, 576 - segX), 8 };
            SDL_SetRenderDrawColor(topRen, playing ? green.r : orange.r, playing ? green.g : orange.g, playing ? green.b : orange.b, 255);
            SDL_RenderFillRect(topRen, &barFg);
            SDL_SetRenderDrawColor(topRen, th.border.r, th.border.g, th.border.b, 255);
            SDL_RenderDrawRect(topRen, &barBg);
        }

        // Bottom status / toast bar on top screen
        if (confirmAction != CONFIRM_NONE) {
            SDL_Rect tPill{ 16, 449, 608, 26 };
            SDL_SetRenderDrawColor(topRen, 220, 44, 44, 255);
            SDL_RenderFillRect(topRen, &tPill);
            drawThickBorder(topRen, tPill, darkEdge, 2);
            drawTextCentered(topRen, fontSmall, "Confirm action?   |   A / Tap Yes: Confirm   |   B: Cancel", tPill, white);
        } else if (now < toastUntilMs && !toastText.empty()) {
            SDL_Rect tPill{ 16, 449, 608, 26 };
            SDL_SetRenderDrawColor(topRen, orange.r, orange.g, orange.b, 255);
            SDL_RenderFillRect(topRen, &tPill);
            drawThickBorder(topRen, tPill, darkEdge, 2);
            drawTextCentered(topRen, fontSmall, toastText, tPill, white);
        } else if (inOnline && inOnlineActionMenu && !onlinePosts.empty()) {
            drawText(topRen, fontSmall, "Up/Down: Choose option   |   A / Tap: Confirm   |   B: Cancel", 20, 453, th.ink);
        } else if (inOnline && !onlinePosts.empty()) {
            const GalleryPost& hp = onlinePosts[onlineSel];
            std::ostringstream sInfo;
            sInfo << hp.title << "  by " << hp.author << "   |   A: Menu   Y: " << (hp.starred ? "Unstar" : "Star") << "   B: Back";
            drawText(topRen, fontSmall, sInfo.str(), 20, 453, th.ink);
        } else {
            drawText(topRen, fontSmall, "L:Undo  R:Redo  Y:Eraser  X:Onion/Grid  A:Play  SEL:Save  START:Exit", 20, 453, th.muted);
        }
        SDL_RenderPresent(topRen);

        // --- BOTTOM SCREEN: Flipbook Touch Editor ---
        if (botRen) {
            drawDeskBackground(botRen, th);

            if (oskPurpose != OSK_NONE) {
                const char* oskHdr = (oskPurpose == OSK_TITLE) ? "Enter Flipnote Title (Upload)"
                    : ((oskPurpose == OSK_NICK) ? "Enter Your Nickname"
                    : ((oskPurpose == OSK_SERVER) ? "Enter Gallery Server URL"
                    : "Search Freesound CC0 (e.g. boing, boom, cat)"));
                drawText(botRen, fontBig, oskHdr, 20, 14, th.ink);

                SDL_Rect inpBox{ 16, 52, 608, 56 };
                SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                SDL_RenderFillRect(botRen, &inpBox);
                drawThickBorder(botRen, inpBox, orange, 3);
                drawText(botRen, fontBig, oskBuffer + "_", 28, 66, th.ink);

                static const char* ROWS_LO[4] = {
                    "1234567890",
                    "qwertyuiop",
                    "asdfghjkl:",
                    "zxcvbnm./-"
                };
                static const char* ROWS_HI[4] = {
                    "1234567890",
                    "QWERTYUIOP",
                    "ASDFGHJKL_",
                    "ZXCVBNM./-"
                };
                const char** rows = oskUpper ? ROWS_HI : ROWS_LO;
                for (int r = 0; r < 4; ++r) {
                    for (int c = 0; c < 10; ++c) {
                        SDL_Rect kr{ 16 + c * 61, 132 + r * 58, 57, 52 };
                        drawFlipButton(botRen, fontBig, th, kr, std::string(1, rows[r][c]), false);
                    }
                }
                drawFlipButton(botRen, fontMed, th, { 16, 372, 92, 48 }, oskUpper ? "SHIFT*" : "Shift", oskUpper);
                drawFlipButton(botRen, fontMed, th, { 114, 372, 174, 48 }, "Space", false, oskPurpose != OSK_SERVER);
                drawFlipButton(botRen, fontMed, th, { 294, 372, 102, 48 }, "Del", false);
                drawFlipButton(botRen, fontMed, th, { 402, 372, 106, 48 }, "Cancel", false);
                drawFlipButton(botRen, fontMed, th, { 514, 372, 110, 48 },
                               oskPurpose == OSK_TITLE ? "Send!" : (oskPurpose == OSK_SOUND_SEARCH ? "Search" : "OK"),
                               true, true, green);
                drawText(botRen, fontSmall, "Tap keys to type  |  A: Confirm  |  B: Cancel", 20, 444, th.muted);
            } else if (inSoundMenu) {
                SDL_Color recRed{ 228, 38, 46, 255 };
                if (soundView == 1) {
                    drawFlipButton(botRen, fontSmall, th, btnSndSubBack, "Back", false);
                    drawText(botRen, fontMed, "SD WAV (" + getTrackName(soundTrackSel) + ")", 92, 16, th.ink);
                    bool hasW = !localWavs.empty();
                    drawFlipButton(botRen, fontSmall, th, btnSndSubTest, "Test (A)", false, hasW);
                    drawFlipButton(botRen, fontSmall, th, btnSndSubImport, "Import -> " + getTrackName(soundTrackSel), hasW, hasW, green);
                    drawFlipButton(botRen, fontSmall, th, btnSndSubUp, "Up", false, hasW);
                    drawFlipButton(botRen, fontSmall, th, btnSndSubDn, "Down", false, hasW);

                    if (localWavs.empty()) {
                        SDL_Rect eCard{ 24, 130, 592, 170 };
                        SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                        SDL_RenderFillRect(botRen, &eCard);
                        drawThickBorder(botRen, eCard, th.border, 2);
                        drawText(botRen, fontBig, "No .wav files found", 44, 162, orange);
                        drawText(botRen, fontSmall, "Copy .wav files (8/16/24-bit PCM, mono/stereo) to:", 44, 204, th.ink);
                        drawText(botRen, fontSmall, "/data/store/apps/rgds-flipnote/sounds/", 44, 232, galleryBlue);
                        drawText(botRen, fontSmall, "Or use Freesound / Rec Mic directly without a PC!", 44, 264, th.muted);
                    } else {
                        for (int r = 0; r < 5; ++r) {
                            int idx = wavScroll + r;
                            if (idx >= (int)localWavs.size()) break;
                            bool sel = (idx == wavSel);
                            SDL_Rect rowR{ 16, 62 + r * 72, 608, 64 };
                            SDL_Color rBg = sel ? th.cardSelBg : th.cardBg;
                            SDL_SetRenderDrawColor(botRen, rBg.r, rBg.g, rBg.b, 255);
                            SDL_RenderFillRect(botRen, &rowR);
                            drawThickBorder(botRen, rowR, sel ? orange : th.border, sel ? 3 : 2);
                            drawText(botRen, fontMed, localWavs[idx], rowR.x + 16, rowR.y + 12, th.ink);
                            drawText(botRen, fontSmall, "sounds/" + localWavs[idx], rowR.x + 16, rowR.y + 38, th.muted);
                        }
                    }
                    drawText(botRen, fontSmall, "D-Pad/Tap: select  |  A / Test: preview  |  Import to load", 16, 448, th.muted);
                } else if (soundView == 2) {
                    drawFlipButton(botRen, fontSmall, th, btnSndSubBack, "Back", false);
                    drawFlipButton(botRen, fontSmall, th, btnSndSubSearch, "Search", true, true, orange);
                    bool hasR = !soundResults.empty();
                    drawFlipButton(botRen, fontSmall, th, btnSndSubTest, "Test (A)", false, hasR);
                    drawFlipButton(botRen, fontSmall, th, btnSndSubImport, "Import -> " + getTrackName(soundTrackSel), hasR, hasR, green);
                    drawFlipButton(botRen, fontSmall, th, btnSndSubUp, "Up", false, hasR);
                    drawFlipButton(botRen, fontSmall, th, btnSndSubDn, "Down", false, hasR);

                    if (soundResults.empty()) {
                        SDL_Rect eCard{ 24, 130, 592, 170 };
                        SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                        SDL_RenderFillRect(botRen, &eCard);
                        drawThickBorder(botRen, eCard, th.border, 2);
                        drawText(botRen, fontMed, fsStatusMsg.empty() ? "Tap Search to find CC0 sounds" : fsStatusMsg, 44, 168, orange);
                        drawText(botRen, fontSmall, "Query: \"" + fsLastQuery + "\"  |  Max: " + std::to_string(getSelectedTrackMaxSec()) + "s", 44, 212, th.ink);
                        drawText(botRen, fontSmall, "Powered by Freesound CC0 via " + galleryCfg.serverUrl, 44, 246, th.muted);
                    } else {
                        for (int r = 0; r < 5; ++r) {
                            int idx = fsScroll + r;
                            if (idx >= (int)soundResults.size()) break;
                            const SoundSearchItem& si = soundResults[idx];
                            bool sel = (idx == fsSel);
                            SDL_Rect rowR{ 16, 62 + r * 72, 608, 64 };
                            SDL_Color rBg = sel ? th.cardSelBg : th.cardBg;
                            SDL_SetRenderDrawColor(botRen, rBg.r, rBg.g, rBg.b, 255);
                            SDL_RenderFillRect(botRen, &rowR);
                            SDL_Rect stripe{ rowR.x, rowR.y, 6, rowR.h };
                            SDL_SetRenderDrawColor(botRen, sel ? orange.r : galleryBlue.r, sel ? orange.g : galleryBlue.g, sel ? orange.b : galleryBlue.b, 255);
                            SDL_RenderFillRect(botRen, &stripe);
                            drawThickBorder(botRen, rowR, sel ? orange : th.border, sel ? 3 : 2);
                            drawText(botRen, fontMed, si.name, rowR.x + 16, rowR.y + 10, th.ink);
                            drawText(botRen, fontSmall, si.durationStr + "s  |  by " + si.user + " (CC0)", rowR.x + 16, rowR.y + 38, th.muted);
                        }
                    }
                    drawText(botRen, fontSmall, "Freesound CC0: \"" + fsLastQuery + "\"  |  A / Test: Preview  |  Import to load", 16, 448, th.muted);
                } else {
                    // Main Sound Studio view (soundView == 0): 1 BGM + 8 SE slots (SE1..SE8)
                    SDL_Color seCols[MAX_SE_SLOTS] = {
                        orange, galleryBlue, green,
                        {156, 72, 224, 255}, {228, 60, 140, 255}, {18, 168, 176, 255},
                        {218, 160, 12, 255}, {224, 48, 52, 255}
                    };
                    drawFlipButton(botRen, fontSmall, th, btnSndBack, "Back", false);
                    drawFlipButton(botRen, fontSmall, th, btnSndPlay, playing ? "Stop" : "Play", playing, true, green);
                    std::string bgmLbl = "BGM" + (proj.bgm.samples.empty() ? std::string("") : (" " + formatDuration(proj.bgm.samples.size())));
                    drawFlipButton(botRen, fontSmall, th, btnSndBgm, bgmLbl, soundTrackSel == 0, true,
                                   proj.bgm.samples.empty() ? orange : green);
                    drawText(botRen, fontSmall, "Sound Studio  (1 BGM + 8 SE)", 318, 14, th.muted);

                    for (int i = 0; i < MAX_SE_SLOTS; ++i) {
                        bool hasS = !proj.se[i].samples.empty();
                        bool isSel = (soundTrackSel == i + 1);
                        std::string lbl = "SE" + std::to_string(i + 1) + (hasS ? "*" : "");
                        drawFlipButton(botRen, fontSmall, th, btnSndSeTabs[i], lbl, isSel || hasS, true,
                                       isSel ? orange : seCols[i]);
                    }

                    // Active Track Card
                    SDL_Rect trCard{ 12, 80, 616, 166 };
                    SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                    SDL_RenderFillRect(botRen, &trCard);
                    drawThickBorder(botRen, trCard, audio.recording ? recRed : th.border, 2);

                    const auto& curSmp = getSelectedTrack().samples;
                    std::string trHdr = getTrackName(soundTrackSel) + (soundTrackSel == 0 ? " - Background Music (max 60s)" : " - Sound Effect (max 3s)");
                    drawText(botRen, fontMed, trHdr, 22, 88, th.ink);
                    std::string trStat = audio.recording
                        ? ("REC: " + formatDuration(audio.recSamples.size()))
                        : (curSmp.empty() ? "Empty" : (formatDuration(curSmp.size()) + "  (~" + std::to_string((curSmp.size() + 1) / 2048 + 1) + " KB)"));
                    drawText(botRen, fontSmall, trStat, 460, 90, audio.recording ? recRed : th.muted);

                    // Waveform / Live Mic VU bar
                    SDL_Rect wfBox{ 22, 116, 596, 56 };
                    SDL_SetRenderDrawColor(botRen, th.deskBg.r, th.deskBg.g, th.deskBg.b, 255);
                    SDL_RenderFillRect(botRen, &wfBox);
                    drawThickBorder(botRen, wfBox, audio.recording ? recRed : th.border, 2);
                    if (audio.recording) {
                        int fillW = (int)std::round((double)audio.recLevel * (wfBox.w - 8));
                        SDL_Rect vu{ wfBox.x + 4, wfBox.y + 10, std::max(4, fillW), wfBox.h - 20 };
                        SDL_SetRenderDrawColor(botRen, recRed.r, recRed.g, recRed.b, 255);
                        SDL_RenderFillRect(botRen, &vu);
                        drawTextCentered(botRen, fontMed, "RECORDING MIC... " + formatDuration(audio.recSamples.size()), wfBox, th.ink);
                    } else if (!curSmp.empty()) {
                        int midY = wfBox.y + wfBox.h / 2;
                        SDL_Color wfCol = (soundTrackSel == 0) ? orange : seCols[std::clamp(soundTrackSel - 1, 0, MAX_SE_SLOTS - 1)];
                        SDL_SetRenderDrawColor(botRen, wfCol.r, wfCol.g, wfCol.b, 255);
                        int cols = wfBox.w - 8;
                        for (int x = 0; x < cols; ++x) {
                            size_t s0 = (size_t)x * curSmp.size() / (size_t)cols;
                            size_t s1 = std::min(curSmp.size(), (size_t)(x + 1) * curSmp.size() / (size_t)cols + 1);
                            int pk = 0;
                            for (size_t si = s0; si < s1; si += std::max<size_t>(1, (s1 - s0) / 16)) {
                                int a = curSmp[si] < 0 ? -curSmp[si] : curSmp[si];
                                if (a > pk) pk = a;
                            }
                            int h = (pk * (wfBox.h / 2 - 4)) / 32768;
                            if (h < 1) h = 1;
                            SDL_RenderDrawLine(botRen, wfBox.x + 4 + x, midY - h, wfBox.x + 4 + x, midY + h);
                        }
                    } else {
                        drawTextCentered(botRen, fontSmall, "Tap Rec Mic, SD .wav, or Freesound to add audio", wfBox, th.muted);
                    }

                    drawFlipButton(botRen, fontSmall, th, btnSndRec, audio.recording ? "Stop Rec" : "Rec Mic", true, true, audio.recording ? recRed : orange);
                    drawFlipButton(botRen, fontSmall, th, btnSndTest, "Test", false, !curSmp.empty() && !audio.recording);
                    drawFlipButton(botRen, fontSmall, th, btnSndWav, "SD .wav", false, !audio.recording);
                    drawFlipButton(botRen, fontSmall, th, btnSndFreesound, "Freesound", true, !audio.recording, galleryBlue);
                    drawFlipButton(botRen, fontSmall, th, btnSndClear, "Clear", false, !curSmp.empty() && !audio.recording);

                    // Frame SE Trigger Card (SE1..SE8)
                    SDL_Rect pinCard{ 12, 254, 616, 192 };
                    SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                    SDL_RenderFillRect(botRen, &pinCard);
                    drawThickBorder(botRen, pinCard, th.border, 2);

                    drawText(botRen, fontMed, "Frame:", 22, 272, th.ink);
                    drawFlipButton(botRen, fontMed, th, btnSndFrPrev, "<", false);
                    std::ostringstream sf;
                    sf << (curFrame + 1) << " / " << proj.frames.size();
                    drawFlipButton(botRen, fontSmall, th, rectSndFrInfo, sf.str(), false);
                    drawFlipButton(botRen, fontMed, th, btnSndFrNext, ">", false);
                    drawText(botRen, fontTiny, "Tap SE1-SE8 below (or during Play to stamp live!)", 280, 274, th.muted);

                    proj.syncSeMask();
                    uint8_t curMask = (curFrame >= 0 && curFrame < (int)proj.frameSeMask.size()) ? proj.frameSeMask[curFrame] : 0;
                    for (int k = 0; k < MAX_SE_SLOTS; ++k) {
                        bool pinned = (curMask & (1u << k)) != 0;
                        std::string pl = (pinned ? "[x]S" : "S") + std::to_string(k + 1);
                        drawFlipButton(botRen, fontSmall, th, btnSndPin[k], pl, pinned, true, seCols[k]);
                    }

                    // 8-lane mini SE timeline across all frames
                    SDL_Rect tlBox{ 22, 354, 596, 82 };
                    SDL_SetRenderDrawColor(botRen, th.deskBg.r, th.deskBg.g, th.deskBg.b, 255);
                    SDL_RenderFillRect(botRen, &tlBox);
                    drawThickBorder(botRen, tlBox, th.border, 1);
                    int nFr = std::max(1, (int)proj.frames.size());
                    for (int fi = 0; fi < nFr; ++fi) {
                        int fx = tlBox.x + 4 + (fi * (tlBox.w - 8)) / nFr;
                        int fw = std::max(3, (tlBox.w - 8) / nFr - 1);
                        if (fi == curFrame) {
                            SDL_Rect curR{ fx, tlBox.y + 2, fw, tlBox.h - 4 };
                            SDL_SetRenderDrawColor(botRen, 255, 224, 128, 255);
                            SDL_RenderFillRect(botRen, &curR);
                        }
                        uint8_t m = proj.frameSeMask[fi];
                        for (int k = 0; k < MAX_SE_SLOTS; ++k) {
                            if (m & (1u << k)) {
                                SDL_Rect dot{ fx, tlBox.y + 5 + k * 9, std::max(3, fw), 7 };
                                SDL_SetRenderDrawColor(botRen, seCols[k].r, seCols[k].g, seCols[k].b, 255);
                                SDL_RenderFillRect(botRen, &dot);
                            }
                        }
                    }
                    drawText(botRen, fontTiny, "BGM plays in background  |  SE1-SE8 trigger on pinned frames  |  A: Play/Stop  B: Back", 16, 452, th.muted);
                }
            } else if (inOnlineSetup) {
                drawFlipButton(botRen, fontMed, th, btnGalBack, "Back", false);
                drawText(botRen, fontBig, "Online Gallery Setup", 124, 17, th.ink);

                auto drawCfgCard = [&](SDL_Rect r, const char* lbl, const std::string& val, SDL_Color accent) {
                    SDL_Rect sh{ r.x + 3, r.y + 3, r.w, r.h };
                    SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                    SDL_RenderFillRect(botRen, &sh);
                    SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                    SDL_RenderFillRect(botRen, &r);
                    SDL_Rect stripe{ r.x, r.y, 8, r.h };
                    SDL_SetRenderDrawColor(botRen, accent.r, accent.g, accent.b, 255);
                    SDL_RenderFillRect(botRen, &stripe);
                    drawThickBorder(botRen, r, th.border, 2);
                    drawText(botRen, fontSmall, lbl, r.x + 20, r.y + 12, accent);
                    drawText(botRen, fontBig, val, r.x + 20, r.y + 42, th.ink);
                };
                drawCfgCard(btnSetupServer, "Server URL (tap to edit)", galleryCfg.serverUrl, galleryBlue);
                drawCfgCard(btnSetupNick, "Your Nickname (tap to edit)", galleryCfg.nick, orange);
                drawFlipButton(botRen, fontMed, th, btnSetupTest, "Test Connection", true, true, galleryBlue);
                drawFlipButton(botRen, fontMed, th, btnSetupDone, "Save & Browse", true, true, green);
                drawText(botRen, fontSmall, "Device ID: " + galleryCfg.deviceId + "  (saved locally)", 24, 362, th.muted);
            } else if (inOnline) {
                drawFlipButton(botRen, fontSmall, th, btnGalOnBack, "Back", false);
                drawFlipButton(botRen, fontSmall, th, btnGalOnNew, "New", onlineSort == "new", true, orange);
                drawFlipButton(botRen, fontSmall, th, btnGalOnTop, "Top *", onlineSort == "top", true, orange);
                drawFlipButton(botRen, fontSmall, th, btnGalOnMine, "Mine", onlineSort == "mine", true, orange);
                drawFlipButton(botRen, fontSmall, th, btnGalOnRef, "Reload", false);
                drawFlipButton(botRen, fontSmall, th, btnGalOnUp, "+ Upload", true, true, green);
                drawFlipButton(botRen, fontSmall, th, btnGalOnSetup, "Setup", false);
                drawThemeButton(botRen, th, btnGalOnTheme);

                bool hasPost = !onlinePosts.empty();
                bool isMine = hasPost && onlinePosts[onlineSel].isMine;
                bool isStarred = hasPost && onlinePosts[onlineSel].starred;
                drawFlipButton(botRen, fontSmall, th, btnGalOnStar, isStarred ? "* Unstar" : "* Star", isStarred, hasPost, gold);
                drawFlipButton(botRen, fontSmall, th, btnGalOnRemix, "Open / Remix", hasPost, hasPost, galleryBlue);
                drawFlipButton(botRen, fontSmall, th, btnGalOnReport, "Report", false, hasPost);
                drawFlipButton(botRen, fontSmall, th, btnGalOnDel, "Del", false, isMine);
                drawFlipButton(botRen, fontSmall, th, btnGalOnPgUp, "Up", false, hasPost);
                drawFlipButton(botRen, fontSmall, th, btnGalOnPgDn, "Down", false, hasPost);

                if (onlinePosts.empty()) {
                    SDL_Rect eCard{ 24, 140, 592, 160 };
                    SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                    SDL_RenderFillRect(botRen, &eCard);
                    drawThickBorder(botRen, eCard, th.border, 2);
                    drawText(botRen, fontMed, onlineStatusMsg.empty() ? "No Flipnotes found." : onlineStatusMsg, 44, 174, orange);
                    drawText(botRen, fontSmall, "Server: " + galleryCfg.serverUrl, 44, 212, th.ink);
                    drawText(botRen, fontSmall, "Tap Setup to enter your Gallery server URL.", 44, 242, th.muted);
                } else {
                    for (int r = 0; r < 5; ++r) {
                        int idx = onlineScroll + r;
                        if (idx >= (int)onlinePosts.size()) break;
                        const GalleryPost& hp = onlinePosts[idx];
                        bool isSel = (idx == onlineSel);
                        SDL_Rect rowR{ 10, 88 + r * 70, 620, 64 };
                        SDL_Rect sh{ rowR.x + 2, rowR.y + 2, rowR.w, rowR.h };
                        SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                        SDL_RenderFillRect(botRen, &sh);
                        SDL_Color rBg = isSel ? th.cardSelBg : th.cardBg;
                        SDL_SetRenderDrawColor(botRen, rBg.r, rBg.g, rBg.b, 255);
                        SDL_RenderFillRect(botRen, &rowR);
                        SDL_Rect stripe{ rowR.x, rowR.y, 6, rowR.h };
                        SDL_SetRenderDrawColor(botRen, isSel ? orange.r : galleryBlue.r, isSel ? orange.g : galleryBlue.g, isSel ? orange.b : galleryBlue.b, 255);
                        SDL_RenderFillRect(botRen, &stripe);
                        drawThickBorder(botRen, rowR, isSel ? orange : th.border, 2);

                        drawText(botRen, fontMed, hp.title, rowR.x + 16, rowR.y + 10, th.ink);
                        std::string starStr = (hp.starred ? "* " : "o ") + std::to_string(hp.stars);
                        int sw = 0, sh2 = 0;
                        if (fontMed) TTF_SizeUTF8(fontMed, starStr.c_str(), &sw, &sh2);
                        SDL_Rect sPill{ rowR.x + rowR.w - 28 - sw, rowR.y + 8, sw + 18, 24 };
                        SDL_Color spBg = hp.starred ? th.starPillHotBg : th.starPillBg;
                        SDL_Color spTxt = hp.starred ? th.starPillHotTxt : th.starPillTxt;
                        SDL_SetRenderDrawColor(botRen, spBg.r, spBg.g, spBg.b, 255);
                        SDL_RenderFillRect(botRen, &sPill);
                        SDL_SetRenderDrawColor(botRen, th.border.r, th.border.g, th.border.b, 255);
                        SDL_RenderDrawRect(botRen, &sPill);
                        drawTextCentered(botRen, fontSmall, starStr, sPill, spTxt);

                        std::ostringstream sub;
                        sub << "by " << hp.author << "   |   " << hp.frames << "f @ " << hp.fps << " FPS";
                        if (hp.isMine) sub << "   [MINE]";
                        drawText(botRen, fontSmall, sub.str(), rowR.x + 16, rowR.y + 38, th.muted);
                    }
                }
                std::string foot = "Nick: " + galleryCfg.nick + "  |  " + galleryCfg.serverUrl;
                drawText(botRen, fontTiny, foot, 14, 452, th.muted);

                if (inOnlineActionMenu && !onlinePosts.empty()) {
                    const GalleryPost& hp = onlinePosts[onlineSel];
                    SDL_SetRenderDrawBlendMode(botRen, SDL_BLENDMODE_BLEND);
                    SDL_Rect dim{ 0, 0, UI_W, UI_H };
                    SDL_SetRenderDrawColor(botRen, 12, 13, 18, 165);
                    SDL_RenderFillRect(botRen, &dim);
                    SDL_SetRenderDrawBlendMode(botRen, SDL_BLENDMODE_NONE);

                    const SDL_Rect modalR{ 70, 56, 500, 368 };
                    SDL_Rect mSh{ modalR.x + 5, modalR.y + 5, modalR.w, modalR.h };
                    SDL_SetRenderDrawColor(botRen, darkEdge.r, darkEdge.g, darkEdge.b, 255);
                    SDL_RenderFillRect(botRen, &mSh);
                    SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                    SDL_RenderFillRect(botRen, &modalR);
                    drawThickBorder(botRen, modalR, orange, 3);

                    SDL_Rect mHdr{ modalR.x, modalR.y, modalR.w, 54 };
                    SDL_SetRenderDrawColor(botRen, orange.r, orange.g, orange.b, 255);
                    SDL_RenderFillRect(botRen, &mHdr);
                    SDL_Rect mHdrLine{ modalR.x, modalR.y + 52, modalR.w, 2 };
                    SDL_SetRenderDrawColor(botRen, darkEdge.r, darkEdge.g, darkEdge.b, 255);
                    SDL_RenderFillRect(botRen, &mHdrLine);
                    drawText(botRen, fontBig, hp.title, modalR.x + 16, modalR.y + 7, white);
                    drawText(botRen, fontSmall, "by " + hp.author + "   |   " + std::to_string(hp.frames) + "f @ " + std::to_string(hp.fps) + " FPS", modalR.x + 16, modalR.y + 32, white);

                    const char* actTitles[3] = {
                        "Save .flp",
                        "Remix",
                        hp.starred ? "* Unstar" : "* Star"
                    };
                    std::string actDescs[3] = {
                        "Save copy to projects/gallery_" + std::to_string(hp.id) + ".flp (keep canvas)",
                        "Clear current canvas and open this Flipnote to edit",
                        hp.starred ? ("Remove your star (current: * " + std::to_string(hp.stars) + ")")
                                   : ("Give 1 star (current: * " + std::to_string(hp.stars) + ")")
                    };
                    SDL_Color actCols[3] = { green, galleryBlue, gold };

                    for (int i = 0; i < 3; ++i) {
                        SDL_Rect optR{ 92, 126 + i * 80, 456, 68 };
                        bool sel = (i == onlineActionSel);
                        SDL_Rect sh{ optR.x + 3, optR.y + 3, optR.w, optR.h };
                        SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                        SDL_RenderFillRect(botRen, &sh);
                        SDL_Color bg = sel ? th.cardSelBg : th.cardBg;
                        SDL_SetRenderDrawColor(botRen, bg.r, bg.g, bg.b, 255);
                        SDL_RenderFillRect(botRen, &optR);
                        SDL_Rect stripe{ optR.x, optR.y, 8, optR.h };
                        SDL_SetRenderDrawColor(botRen, actCols[i].r, actCols[i].g, actCols[i].b, 255);
                        SDL_RenderFillRect(botRen, &stripe);
                        drawThickBorder(botRen, optR, sel ? orange : th.border, sel ? 3 : 2);

                        SDL_Color tCol = (i == 2 && !th.dark) ? SDL_Color{150, 88, 0, 255} : actCols[i];
                        drawText(botRen, fontBig, actTitles[i], optR.x + 20, optR.y + 9, tCol);
                        drawText(botRen, fontSmall, actDescs[i], optR.x + 20, optR.y + 39, sel ? th.ink : th.muted);
                    }
                    drawFlipButton(botRen, fontSmall, th, { 240, 376, 160, 36 }, "Cancel (B)", false);
                }
            } else if (inExportMenu) {
                drawFlipButton(botRen, fontMed, th, btnGalBack, "Back", false);
                drawText(botRen, fontBig, "Export Format", 124, 17, th.ink);

                const char* expTitles[4] = {
                    "PNG Image  (512x384)",
                    "Animated GIF  (512x384)",
                    "BMP Image  (512x384)",
                    "Sprite Sheet PNG  (256x192 / frame)"
                };
                std::string expDescs[4] = {
                    "Current frame - lossless compact PNG (~98 KB)",
                    "All " + std::to_string(proj.frames.size()) +
                        (proj.frames.size() == 1 ? " frame" : " frames") +
                        " looping at " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS",
                    "Current frame - classic uncompressed 32-bit BMP",
                    "All " + std::to_string(proj.frames.size()) +
                        (proj.frames.size() == 1 ? " frame" : " frames") +
                        " tiled in one PNG grid"
                };
                SDL_Color expCols[4] = {
                    green,
                    orange,
                    galleryBlue,
                    SDL_Color{ 168, 96, 240, 255 }
                };

                for (int i = 0; i < 4; ++i) {
                    SDL_Rect optR{ 24, 66 + i * 88, 592, 76 };
                    bool isSel = (i == exportSel);
                    SDL_Rect sh{ optR.x + 3, optR.y + 3, optR.w, optR.h };
                    SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                    SDL_RenderFillRect(botRen, &sh);
                    SDL_Color oBg = isSel ? th.cardSelBg : th.cardBg;
                    SDL_SetRenderDrawColor(botRen, oBg.r, oBg.g, oBg.b, 255);
                    SDL_RenderFillRect(botRen, &optR);
                    SDL_Rect stripe{ optR.x, optR.y, 8, optR.h };
                    SDL_SetRenderDrawColor(botRen, expCols[i].r, expCols[i].g, expCols[i].b, 255);
                    SDL_RenderFillRect(botRen, &stripe);
                    drawThickBorder(botRen, optR, isSel ? orange : th.border, 2);

                    drawText(botRen, fontBig, expTitles[i], optR.x + 22, optR.y + 12, expCols[i]);
                    drawText(botRen, fontSmall, expDescs[i], optR.x + 22, optR.y + 44, isSel ? th.ink : th.muted);
                }
                drawText(botRen, fontSmall, "Saved to /data/screenshots/   |   Tap or A: Export   |   B: Back", 24, 444, th.muted);
            } else if (inGallery) {
                drawFlipButton(botRen, fontMed, th, btnGalBack, "Back", false);
                drawFlipButton(botRen, fontMed, th, btnGalOpen, "Open", !galleryItems.empty(), !galleryItems.empty(), green);
                drawFlipButton(botRen, fontMed, th, btnGalDel, "Delete", false, !galleryItems.empty());
                drawFlipButton(botRen, fontMed, th, btnGalUp, "Up", false, !galleryItems.empty());
                drawFlipButton(botRen, fontMed, th, btnGalDn, "Down", false, !galleryItems.empty());

                if (galleryItems.empty()) {
                    drawText(botRen, fontBig, "No saved projects yet.", 180, 210, th.muted);
                } else {
                    for (int r = 0; r < 6; ++r) {
                        int idx = galleryScroll + r;
                        if (idx >= (int)galleryItems.size()) break;
                        const GalleryItem& gi = galleryItems[idx];
                        bool isSel = (idx == gallerySel);
                        SDL_Rect rowR{ 16, 64 + r * 62, 608, 56 };
                        SDL_Rect sh{ rowR.x + 2, rowR.y + 2, rowR.w, rowR.h };
                        SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                        SDL_RenderFillRect(botRen, &sh);
                        SDL_Color gBg = isSel ? th.cardSelBg : th.cardBg;
                        SDL_SetRenderDrawColor(botRen, gBg.r, gBg.g, gBg.b, 255);
                        SDL_RenderFillRect(botRen, &rowR);
                        drawThickBorder(botRen, rowR, isSel ? orange : th.border, 2);

                        std::ostringstream l1, l2;
                        l1 << gi.filename;
                        l2 << (gi.modeAnim ? "Anim" : "Paint") << "  |  "
                           << gi.frameCount << (gi.frameCount == 1 ? " frame" : " frames");
                        drawText(botRen, fontMed, l1.str(), rowR.x + 14, rowR.y + 8, th.ink);
                        drawText(botRen, fontSmall, l2.str(), rowR.x + 14, rowR.y + 32, isSel ? orange : th.muted);
                    }
                }
                drawText(botRen, fontSmall, "Tap item to preview on top screen, tap again or Open to load", 20, 448, th.muted);
            } else {
                // Top bar (3 clean icon groups with vertical dividers)
                drawFlipButton(botRen, fontSmall, th, btnModePaint, "Paint", !proj.modeAnim);
                drawFlipButton(botRen, fontSmall, th, btnModeAnim, "Anim", proj.modeAnim);
                drawTopIconButton(botRen, fontSmall, th, btnPaper, 0, false, orange, proj.paperDark);
                drawTopIconButton(botRen, fontSmall, th, btnOnionOrGrid,
                                  proj.modeAnim ? 1 : 2,
                                  proj.modeAnim ? onionSkin : showGrid, green);

                SDL_SetRenderDrawColor(botRen, th.btnDisBrd.r, th.btnDisBrd.g, th.btnDisBrd.b, 255);
                SDL_Rect div1{ 201, 10, 2, 26 };
                SDL_Rect div2{ 413, 10, 2, 26 };
                SDL_RenderFillRect(botRen, &div1);
                SDL_RenderFillRect(botRen, &div2);

                drawTopIconButton(botRen, fontSmall, th, btnClear, 3, false);
                drawTopIconButton(botRen, fontSmall, th, btnNew, 4, false);
                drawTopIconButton(botRen, fontSmall, th, btnLoad, 5, false);
                drawTopIconButton(botRen, fontSmall, th, btnSave, 6, false);
                drawTopIconButton(botRen, fontSmall, th, btnExp, 7, inExportMenu);

                drawTopIconButton(botRen, fontSmall, th, btnSound, 8, proj.hasAudio(), green);
                drawTopIconButton(botRen, fontSmall, th, btnOnline, 9, true, galleryBlue);
                drawThemeButton(botRen, th, btnTheme);

                // Left rail: Tools & Undo/Redo with crisp pixel icons
                for (int i = 0; i < 5; ++i) {
                    drawToolButton(botRen, fontTiny, th, btnTools[i], TOOL_LABELS[i], i, (int)tool == i);
                }
                drawToolButton(botRen, fontTiny, th, btnUndo, "Undo", 5, false, !undoStack.empty());
                drawToolButton(botRen, fontTiny, th, btnRedo, "Redo", 6, false, !redoStack.empty());

                // Right rail: 4 recently-used color swatches + dropdown color picker button
                for (int i = 0; i < 4; ++i) {
                    SDL_Rect r = btnCols[i];
                    SDL_Rect sh{ r.x + 2, r.y + 2, r.w, r.h };
                    SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                    SDL_RenderFillRect(botRen, &sh);
                    SDL_Color cc = argbToColor(swatchDisplayARGB(galleryCfg.recentColors[i], proj.paperDark));
                    SDL_SetRenderDrawColor(botRen, cc.r, cc.g, cc.b, 255);
                    SDL_RenderFillRect(botRen, &r);
                    bool sel = swatchesEqual(galleryCfg.recentColors[i], activeSwatch) && (tool != TOOL_ERASER);
                    if (sel) {
                        drawThickBorder(botRen, r, orange, 3);
                        SDL_Rect inner{ r.x + 3, r.y + 3, r.w - 6, r.h - 6 };
                        SDL_SetRenderDrawColor(botRen, 255, 253, 247, 255);
                        SDL_RenderDrawRect(botRen, &inner);
                    } else {
                        drawThickBorder(botRen, r, th.border, 2);
                    }
                }
                drawPaletteMenuButton(botRen, th, btnColorMenu, inColorMenu);

                // Right rail: 4 Brush sizes with high-contrast dot indicators
                const int dotSizes[4] = { 3, 6, 11, 15 };
                for (int i = 0; i < 4; ++i) {
                    SDL_Rect r = btnSizes[i];
                    bool sel = (sizeIdx == i);
                    drawFlipButton(botRen, fontTiny, th, r, "", sel);
                    int ds = dotSizes[i];
                    SDL_Rect dot{ r.x + (r.w - ds) / 2, r.y + (r.h - ds) / 2, ds, ds };
                    SDL_Color dc = sel ? white : th.ink;
                    SDL_SetRenderDrawColor(botRen, dc.r, dc.g, dc.b, 255);
                    SDL_RenderFillRect(botRen, &dot);
                }

                // Right rail: 4 Dithering patterns with live pattern preview
                SDL_Color inkC = argbToColor(projectColorARGB(proj, curInk));
                SDL_Color bgC = argbToColor(paletteARGB(0, proj.paperDark));
                for (int i = 0; i < 4; ++i) {
                    SDL_Rect r = btnPats[i];
                    SDL_Rect sh{ r.x + 2, r.y + 2, r.w, r.h };
                    SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                    SDL_RenderFillRect(botRen, &sh);
                    SDL_SetRenderDrawColor(botRen, bgC.r, bgC.g, bgC.b, 255);
                    SDL_RenderFillRect(botRen, &r);
                    SDL_SetRenderDrawColor(botRen, inkC.r, inkC.g, inkC.b, 255);
                    for (int py = 4; py < r.h - 4; py += 2) {
                        for (int px = 4; px < r.w - 4; px += 2) {
                            if (patternMatches(px / 2, py / 2, (PatternType)i)) {
                                SDL_Rect cell{ r.x + px, r.y + py, 2, 2 };
                                SDL_RenderFillRect(botRen, &cell);
                            }
                        }
                    }
                    bool sel = ((int)curPat == i);
                    drawThickBorder(botRen, r, sel ? orange : th.border, sel ? 3 : 2);
                }
                drawText(botRen, fontTiny, "Pattern", 584, 405, th.ink);

                // Canvas border (chunky 3px Flipnote notebook frame) + 512x384 interactive canvas
                SDL_Rect cBrd{ canvasRect.x - 3, canvasRect.y - 3, canvasRect.w + 6, canvasRect.h + 6 };
                SDL_SetRenderDrawColor(botRen, playing ? green.r : th.border.r, playing ? green.g : th.border.g, playing ? green.b : th.border.b, 255);
                SDL_RenderFillRect(botRen, &cBrd);
                SDL_RenderCopy(botRen, botTex, nullptr, &canvasRect);

                // Flyout / Dropdown Color Picker Panel right next to the 4-color bar
                if (inColorMenu) {
                    if (wheelTex && (wheelTexDirty || lastWheelDark != th.dark)) {
                        wheelTexDirty = false;
                        lastWheelDark = th.dark;
                        renderColorWheelPixels(wheelPixels, WHEEL_SIZE, WHEEL_RAD, wheelV, th.cardBg);
                        SDL_UpdateTexture(wheelTex, nullptr, wheelPixels.data(), WHEEL_SIZE * (int)sizeof(uint32_t));
                    }

                    SDL_Rect mSh{ colorMenuRect.x + 4, colorMenuRect.y + 4, colorMenuRect.w, colorMenuRect.h };
                    SDL_SetRenderDrawColor(botRen, th.shadow.r, th.shadow.g, th.shadow.b, 255);
                    SDL_RenderFillRect(botRen, &mSh);
                    SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                    SDL_RenderFillRect(botRen, &colorMenuRect);
                    drawThickBorder(botRen, colorMenuRect, orange, 3);

                    uint32_t pickedARGB = hsvToARGB(wheelH, wheelS, wheelV);
                    drawText(botRen, fontMed, "Color Picker   #" + argbToHex(pickedARGB), colorMenuRect.x + 12, colorMenuRect.y + 9, th.ink);
                    drawFlipButton(botRen, fontSmall, th, btnColorClose, "X", false);

                    // HSV Color Wheel + selection crosshair
                    if (wheelTex) SDL_RenderCopy(botRen, wheelTex, nullptr, &wheelRect);
                    {
                        double ang = (double)wheelH * (3.14159265358979323846 / 180.0);
                        int wx = (int)std::round(wheelRect.x + wheelRect.w * 0.5 + std::cos(ang) * (double)wheelS * WHEEL_RAD);
                        int wy = (int)std::round(wheelRect.y + wheelRect.h * 0.5 + std::sin(ang) * (double)wheelS * WHEEL_RAD);
                        SDL_Rect curOut{ wx - 6, wy - 6, 13, 13 };
                        SDL_Rect curIn{ wx - 4, wy - 4, 9, 9 };
                        drawThickBorder(botRen, curOut, darkEdge, 2);
                        drawThickBorder(botRen, curIn, white, 2);
                    }

                    // Brightness (Value) vertical gradient slider
                    for (int sy = 0; sy < valSliderRect.h; ++sy) {
                        float tv = 1.0f - (float)sy / (float)std::max(1, valSliderRect.h - 1);
                        SDL_Color sc = argbToColor(hsvToARGB(wheelH, wheelS, tv));
                        SDL_SetRenderDrawColor(botRen, sc.r, sc.g, sc.b, 255);
                        SDL_RenderDrawLine(botRen, valSliderRect.x, valSliderRect.y + sy,
                                           valSliderRect.x + valSliderRect.w - 1, valSliderRect.y + sy);
                    }
                    drawThickBorder(botRen, valSliderRect, th.border, 2);
                    {
                        int ky = valSliderRect.y + (int)std::round((1.0f - wheelV) * (valSliderRect.h - 1));
                        SDL_Rect knob{ valSliderRect.x - 3, ky - 4, valSliderRect.w + 6, 9 };
                        SDL_SetRenderDrawColor(botRen, white.r, white.g, white.b, 255);
                        SDL_RenderFillRect(botRen, &knob);
                        drawThickBorder(botRen, knob, darkEdge, 2);
                    }

                    // Preview box + Use / Save Slot / Clear Slot buttons
                    SDL_Color pv = argbToColor(pickedARGB);
                    SDL_SetRenderDrawColor(botRen, pv.r, pv.g, pv.b, 255);
                    SDL_RenderFillRect(botRen, &colorPreviewRect);
                    drawThickBorder(botRen, colorPreviewRect, th.border, 2);

                    drawFlipButton(botRen, fontMed, th, btnColorUse, "Use Color", true, true, green);
                    drawFlipButton(botRen, fontSmall, th, btnColorSaveSlot,
                                   "Save -> #" + std::to_string(selectedCustomSlot + 1), true, true, orange);
                    drawFlipButton(botRen, fontTiny, th, btnColorClearSlot,
                                   "Clear #" + std::to_string(selectedCustomSlot + 1),
                                   false, galleryCfg.customSlots[selectedCustomSlot] != 0);

                    // 4 Classic Default quick-pick colors
                    drawText(botRen, fontSmall, "Default:", colorMenuRect.x + 12, 264, th.muted);
                    for (int i = 0; i < 4; ++i) {
                        SDL_Rect r = btnDefaultCols[i];
                        SDL_Color dc = argbToColor(paletteARGB((uint8_t)(i + 1), proj.paperDark));
                        SDL_SetRenderDrawColor(botRen, dc.r, dc.g, dc.b, 255);
                        SDL_RenderFillRect(botRen, &r);
                        bool isAct = (activeSwatch.defaultIdx == (uint8_t)(i + 1));
                        drawThickBorder(botRen, r, isAct ? orange : th.border, isAct ? 3 : 2);
                    }

                    // 8 User-overwritable Custom Slots
                    drawText(botRen, fontTiny, "My 8 Slots (tap empty to save, tap filled to use / select):", colorMenuRect.x + 12, 302, th.muted);
                    for (int i = 0; i < 8; ++i) {
                        SDL_Rect r = btnCustomSlots[i];
                        bool isSelSlot = (i == selectedCustomSlot);
                        uint32_t slotCol = galleryCfg.customSlots[i];
                        if (slotCol == 0) {
                            SDL_SetRenderDrawColor(botRen, th.deskBg.r, th.deskBg.g, th.deskBg.b, 255);
                            SDL_RenderFillRect(botRen, &r);
                            drawThickBorder(botRen, r, isSelSlot ? orange : th.btnDisBrd, isSelSlot ? 3 : 2);
                            drawTextCentered(botRen, fontMed, "+", r, isSelSlot ? orange : th.muted);
                        } else {
                            SDL_Color sc = argbToColor(slotCol);
                            SDL_SetRenderDrawColor(botRen, sc.r, sc.g, sc.b, 255);
                            SDL_RenderFillRect(botRen, &r);
                            drawThickBorder(botRen, r, isSelSlot ? orange : th.border, isSelSlot ? 3 : 2);
                            if (isSelSlot) {
                                SDL_Rect inR{ r.x + 3, r.y + 3, r.w - 6, r.h - 6 };
                                SDL_SetRenderDrawColor(botRen, white.r, white.g, white.b, 255);
                                SDL_RenderDrawRect(botRen, &inR);
                            }
                        }
                        drawText(botRen, fontTiny, std::to_string(i + 1), r.x + 4, r.y + 2,
                                 slotCol == 0 ? th.muted : (((((slotCol >> 16) & 0xFF) * 299 + ((slotCol >> 8) & 0xFF) * 587 + (slotCol & 0xFF) * 114) / 1000 > 140) ? darkEdge : white));
                    }
                }

                // Bottom bar
                if (proj.modeAnim) {
                    drawFlipButton(botRen, fontSmall, th, btnPlay, playing ? "Stop" : "Play", playing, true, green);
                    drawFlipButton(botRen, fontMed, th, btnFpsDec, "-", false, proj.fpsIdx > 0);
                    drawFlipButton(botRen, fontSmall, th, btnFps, std::to_string(FPS_OPTIONS[proj.fpsIdx]) + "fps", false);
                    drawFlipButton(botRen, fontMed, th, btnFpsInc, "+", false, proj.fpsIdx < NUM_FPS - 1);
                    drawFlipButton(botRen, fontMed, th, btnPrev, "<", false);
                    std::ostringstream sFr;
                    sFr << (curFrame + 1) << "/" << proj.frames.size();
                    drawFlipButton(botRen, fontSmall, th, rectFramePill, sFr.str(), false);
                    drawFlipButton(botRen, fontMed, th, btnNext, ">", false);
                    drawFlipButton(botRen, fontSmall, th, btnAddFr, "+ Frame", false);
                    drawFlipButton(botRen, fontSmall, th, btnDupFr, "Dup", false);
                    drawFlipButton(botRen, fontSmall, th, btnDelFr, "Del", false);
                } else {
                    drawFlipButton(botRen, fontSmall, th, btnFlipH, "Flip H", false);
                    drawFlipButton(botRen, fontSmall, th, btnFlipV, "Flip V", false);
                    const char* patNames[4] = { "Solid", "50%", "25%", "Stripe" };
                    std::ostringstream st;
                    st << TOOL_LABELS[(int)tool] << " " << (BRUSH_RADII[sizeIdx] * 2 + 1) << "px  |  "
                       << patNames[(int)curPat];
                    drawText(botRen, fontMed, st.str(), 184, 448, th.ink);
                    drawFlipButton(botRen, fontSmall, th, btnToAnim, "Animate ->", true, true, orange);
                }
            }

            if (confirmAction != CONFIRM_NONE) {
                SDL_SetRenderDrawBlendMode(botRen, SDL_BLENDMODE_BLEND);
                SDL_Rect dim{ 0, 0, UI_W, UI_H };
                SDL_SetRenderDrawColor(botRen, 12, 13, 18, 175);
                SDL_RenderFillRect(botRen, &dim);
                SDL_SetRenderDrawBlendMode(botRen, SDL_BLENDMODE_NONE);

                const SDL_Rect dlgR{ 74, 122, 492, 236 };
                const SDL_Rect btnConfCancel{ 102, 294, 206, 46 };
                const SDL_Rect btnConfYes{ 332, 294, 206, 46 };
                SDL_Color dangerRed{ 228, 38, 46, 255 };

                SDL_Rect dSh{ dlgR.x + 5, dlgR.y + 5, dlgR.w, dlgR.h };
                SDL_SetRenderDrawColor(botRen, darkEdge.r, darkEdge.g, darkEdge.b, 255);
                SDL_RenderFillRect(botRen, &dSh);
                SDL_SetRenderDrawColor(botRen, th.cardBg.r, th.cardBg.g, th.cardBg.b, 255);
                SDL_RenderFillRect(botRen, &dlgR);
                drawThickBorder(botRen, dlgR, dangerRed, 3);

                SDL_Rect dHdr{ dlgR.x, dlgR.y, dlgR.w, 48 };
                SDL_SetRenderDrawColor(botRen, dangerRed.r, dangerRed.g, dangerRed.b, 255);
                SDL_RenderFillRect(botRen, &dHdr);
                SDL_Rect dHdrLine{ dlgR.x, dlgR.y + 46, dlgR.w, 2 };
                SDL_SetRenderDrawColor(botRen, darkEdge.r, darkEdge.g, darkEdge.b, 255);
                SDL_RenderFillRect(botRen, &dHdrLine);

                std::string cTitle = "Are you sure?";
                std::string cLine1;
                std::string cLine2;
                std::string cYesLbl = "Yes (A)";
                if (confirmAction == CONFIRM_CLEAR_FRAME) {
                    cTitle = "Clear Current Frame?";
                    cLine1 = "All strokes on Frame " + std::to_string(curFrame + 1) + " will be erased.";
                    cLine2 = "Auto-backup saved to backup_before_clear.flp (L1 = Undo).";
                    cYesLbl = "Yes, Clear (A)";
                } else if (confirmAction == CONFIRM_NEW_PROJECT) {
                    cTitle = "Start New Blank Canvas?";
                    cLine1 = "Replaces current drawing with a fresh blank canvas.";
                    cLine2 = "Current work is auto-backed up to backup_before_clear.flp.";
                    cYesLbl = "Yes, New (A)";
                } else if (confirmAction == CONFIRM_DEL_FRAME) {
                    cTitle = (proj.frames.size() <= 1) ? "Clear Only Frame?" : ("Delete Frame " + std::to_string(curFrame + 1) + "?");
                    cLine1 = (proj.frames.size() <= 1) ? "This will clear your only frame." : "This frame will be removed from the animation.";
                    cLine2 = "Auto-backup saved to backup_before_clear.flp first.";
                    cYesLbl = "Yes, Delete (A)";
                } else if (confirmAction == CONFIRM_GAL_DELETE) {
                    cTitle = "Delete Saved File?";
                    cLine1 = (!galleryItems.empty() && gallerySel < (int)galleryItems.size()) ? galleryItems[gallerySel].filename : "Selected file";
                    cLine2 = "This permanently deletes the .flp file from your SD card.";
                    cYesLbl = "Yes, Delete (A)";
                } else if (confirmAction == CONFIRM_ONLINE_DELETE) {
                    cTitle = "Delete from Online Gallery?";
                    cLine1 = (!onlinePosts.empty() && onlineSel < (int)onlinePosts.size())
                        ? ("#" + std::to_string(onlinePosts[onlineSel].id) + " \"" + onlinePosts[onlineSel].title + "\"")
                        : "Selected post";
                    cLine2 = "This permanently removes your post from the public gallery.";
                    cYesLbl = "Yes, Delete (A)";
                }

                drawText(botRen, fontBig, cTitle, dlgR.x + 18, dlgR.y + 11, white);
                drawText(botRen, fontMed, cLine1, dlgR.x + 20, dlgR.y + 72, th.ink);
                drawText(botRen, fontSmall, cLine2, dlgR.x + 20, dlgR.y + 106, th.muted);

                drawFlipButton(botRen, fontMed, th, btnConfCancel, "Cancel (B)", false);
                drawFlipButton(botRen, fontMed, th, btnConfYes, cYesLbl, true, true, dangerRed);
            }

            SDL_RenderPresent(botRen);
        }

        SDL_Delay(12);
    }

    // Auto-save current work on clean exit so nothing is ever lost
    audio.shutdown();
    saveProjectFile(AUTOSAVE_PATH, proj);

    if (wheelTex) SDL_DestroyTexture(wheelTex);
    if (botTex) SDL_DestroyTexture(botTex);
    if (topTex) SDL_DestroyTexture(topTex);
    if (fontBig) TTF_CloseFont(fontBig);
    if (fontMed) TTF_CloseFont(fontMed);
    if (fontSmall) TTF_CloseFont(fontSmall);
    if (fontTiny) TTF_CloseFont(fontTiny);
    if (botRen) SDL_DestroyRenderer(botRen);
    if (botWin) SDL_DestroyWindow(botWin);
    SDL_DestroyRenderer(topRen);
    SDL_DestroyWindow(topWin);
    TTF_Quit();
    SDL_Quit();
    return 0;
}
