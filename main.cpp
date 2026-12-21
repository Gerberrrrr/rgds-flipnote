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
static const char* AUTOSAVE_PATH = "projects/autosave.flp";
static const char* HATENA_CONF_PATH = "hatena.conf";
static const char* SCREENSHOTS_DIR = "/data/screenshots";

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

struct Project {
    bool paperDark = false;
    bool modeAnim = false;
    int fpsIdx = 4; // 8 FPS default (index into {1,2,4,6,8,12,15})
    std::vector<FrameData> frames;

    Project() {
        FrameData blank{};
        blank.fill(0);
        frames.push_back(blank);
    }
};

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
    uint8_t hdr[4] = {
        1,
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

static bool loadProjectFile(const std::string& path, Project& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;

    char magic[4] = {};
    f.read(magic, 4);
    if (!f.good() || std::memcmp(magic, "FLPN", 4) != 0) return false;

    uint8_t hdr[4] = {};
    f.read((char*)hdr, 4);
    if (!f.good() || hdr[0] != 1) return false;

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
            if (val > 4) val = 0;
            for (int c = 0; c < cnt && pos < CANVAS_PIXELS; ++c) {
                fr[pos++] = val;
            }
        }
        p.frames.push_back(fr);
    }
    if (p.frames.empty()) return false;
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

// Dependency-free lossless 4-bit indexed PNG writer (w must be even)
static bool writeIndexedPng(const std::string& path, const std::vector<uint8_t>& idxPixels, int w, int h, bool paperDark) {
    if (w <= 0 || h <= 0 || (w & 1) != 0 || (int)idxPixels.size() < w * h) return false;

    std::vector<uint8_t> raw;
    size_t rowBytes = 1 + (size_t)(w / 2);
    raw.reserve((size_t)h * rowBytes);
    for (int y = 0; y < h; ++y) {
        raw.push_back(0x00); // filter type None
        const uint8_t* row = idxPixels.data() + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x += 2) {
            uint8_t p0 = row[x] & 0x0Fu;
            uint8_t p1 = row[x + 1] & 0x0Fu;
            raw.push_back((uint8_t)((p0 << 4) | p1));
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
    png.reserve(zdata.size() + 128);
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    png.insert(png.end(), sig, sig + 8);

    std::vector<uint8_t> ihdr;
    appendBE32(ihdr, (uint32_t)w);
    appendBE32(ihdr, (uint32_t)h);
    ihdr.push_back(4); // 4-bit indexed
    ihdr.push_back(3); // color type: indexed
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    appendPngChunk(png, "IHDR", ihdr);

    std::vector<uint8_t> plte;
    for (uint8_t i = 0; i < 5; ++i) {
        uint32_t c = paletteARGB(i, paperDark);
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

static bool exportFramePng(const FrameData& fr, bool paperDark, std::string& outPath) {
    outPath = resolveExportDir() + "/flipnote_" + makeTimestampString() + ".png";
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
    return writeIndexedPng(outPath, pix, w, h, paperDark);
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
    return writeIndexedPng(outPath, pix, w, h, proj.paperDark);
}

// Dependency-free animated GIF89a (LZW) encoder at 2x (512x384), looping infinitely at project FPS
static bool exportAnimGif(const Project& proj, std::string& outPath) {
    outPath = resolveExportDir() + "/flipnote_" + makeTimestampString() + ".gif";
    const int w = CANVAS_W * 2, h = CANVAS_H * 2;
    std::vector<uint8_t> out;
    out.reserve(65536);

    auto pushLE16 = [&](uint16_t v) {
        out.push_back((uint8_t)(v & 0xFF));
        out.push_back((uint8_t)((v >> 8) & 0xFF));
    };

    // GIF89a header + Logical Screen Descriptor (8-color global palette)
    const char hdr[6] = { 'G', 'I', 'F', '8', '9', 'a' };
    out.insert(out.end(), hdr, hdr + 6);
    pushLE16((uint16_t)w);
    pushLE16((uint16_t)h);
    out.push_back(0xA2); // GCT flag=1, color res=2 (3-bit), sort=0, size=2 (8 colors)
    out.push_back(0x00);
    out.push_back(0x00);

    for (uint8_t i = 0; i < 8; ++i) {
        if (i < 5) {
            uint32_t c = paletteARGB(i, proj.paperDark);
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
    std::vector<int> dict(4096 * 8, -1);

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

        // LZW stream (minCodeSize = 3 -> clear=8, eoi=9)
        const int minCodeSize = 3;
        const int clearCode = 8;
        const int eoiCode = 9;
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
        auto emitCode = [&](int code, int bits) {
            bitBuf |= ((uint32_t)code << bitCnt);
            bitCnt += bits;
            while (bitCnt >= 8) {
                sub.push_back((uint8_t)(bitBuf & 0xFF));
                bitBuf >>= 8;
                bitCnt -= 8;
                if (sub.size() == 255) flushSub();
            }
        };

        std::fill(dict.begin(), dict.end(), -1);
        int codeSize = 4;
        int nextCode = 10;
        emitCode(clearCode, codeSize);

        int prefix = fr[0] & 7;
        for (int y = 0; y < h; ++y) {
            const uint8_t* srcRow = fr.data() + (size_t)(y / 2) * (size_t)CANVAS_W;
            int startX = (y == 0) ? 1 : 0;
            for (int x = startX; x < w; ++x) {
                int k = srcRow[x / 2] & 7;
                int nxt = dict[prefix * 8 + k];
                if (nxt >= 0) {
                    prefix = nxt;
                } else {
                    emitCode(prefix, codeSize);
                    if (nextCode < 4096) {
                        dict[prefix * 8 + k] = nextCode++;
                        if (nextCode > (1 << codeSize) && codeSize < 12) {
                            codeSize++;
                        }
                    } else {
                        emitCode(clearCode, codeSize);
                        std::fill(dict.begin(), dict.end(), -1);
                        codeSize = 4;
                        nextCode = 10;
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

static bool exportFrameBmp(const FrameData& fr, bool paperDark, std::string& outPath) {
    outPath = resolveExportDir() + "/flipnote_" + makeTimestampString() + ".bmp";

    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(0, CANVAS_W * 2, CANVAS_H * 2, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return false;
    uint32_t* pix = (uint32_t*)surf->pixels;
    int pitchPx = surf->pitch / 4;
    for (int y = 0; y < CANVAS_H; ++y) {
        for (int x = 0; x < CANVAS_W; ++x) {
            uint32_t c = paletteARGB(fr[y * CANVAS_W + x], paperDark);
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

struct HatenaConfig {
    std::string serverUrl = "http://192.168.1.100:8088";
    std::string nick = "RGDSUser";
    std::string deviceId;
};

struct HatenaPost {
    int id = 0;
    std::string title;
    std::string author;
    int frames = 1;
    int fps = 8;
    bool paperDark = false;
    int stars = 0;
    long long createdTs = 0;
    bool isMine = false;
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

static bool saveHatenaConfig(const HatenaConfig& cfg) {
    std::string tmp = std::string(HATENA_CONF_PATH) + ".tmp";
    std::ofstream f(tmp, std::ios::trunc);
    if (!f.is_open()) return false;
    f << "# RGDS Flipnote Hatena Online config\n"
      << "server=" << cfg.serverUrl << "\n"
      << "nick=" << cfg.nick << "\n"
      << "device_id=" << cfg.deviceId << "\n";
    f.flush();
    bool ok = f.good();
    f.close();
    if (!ok) { std::remove(tmp.c_str()); return false; }
    return std::rename(tmp.c_str(), HATENA_CONF_PATH) == 0;
}

static HatenaConfig loadHatenaConfig() {
    HatenaConfig cfg;
    std::ifstream f(HATENA_CONF_PATH);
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
    }
    while (!cfg.serverUrl.empty() && cfg.serverUrl.back() == '/') cfg.serverUrl.pop_back();
    if (cfg.deviceId.size() < 6) {
        cfg.deviceId = generateDeviceId();
        saveHatenaConfig(cfg);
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
            "--connect-timeout", "4",
            "--max-time", "12"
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

static bool hatenaFetchPosts(const HatenaConfig& cfg, const std::string& sortMode, std::vector<HatenaPost>& out) {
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
            HatenaPost hp;
            hp.id = std::stoi(cols[0]);
            hp.title = cols[1];
            hp.author = cols[2];
            hp.frames = std::stoi(cols[3]);
            hp.fps = std::stoi(cols[4]);
            hp.paperDark = (std::stoi(cols[5]) != 0);
            hp.stars = std::stoi(cols[6]);
            hp.createdTs = std::stoll(cols[7]);
            hp.isMine = (std::stoi(cols[8]) != 0);
            out.push_back(std::move(hp));
        } catch (...) {}
    }
    return true;
}

static bool hatenaDownloadFlp(const HatenaConfig& cfg, int postId, std::string& localPath) {
    localPath = "/tmp/hatena_cache_" + std::to_string(postId) + ".flp";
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

static bool hatenaUploadFlp(const HatenaConfig& cfg, const Project& proj, const std::string& title, std::string& outId) {
    const std::string upPath = "/tmp/hatena_upload.flp";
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

static bool hatenaStarPost(const HatenaConfig& cfg, int postId, int& outStars, bool& hitLimit) {
    hitLimit = false;
    std::string body;
    bool ok = runCurl({
        "-X", "POST",
        "-H", "X-Device-Id: " + cfg.deviceId,
        cfg.serverUrl + "/api/posts/" + std::to_string(postId) + "/star"
    }, body);
    if (!ok) return false;
    size_t tab = body.find('\t');
    if (tab == std::string::npos) return false;
    hitLimit = (body.rfind("LIMIT\t", 0) == 0);
    try { outStars = std::stoi(trimWhitespace(body.substr(tab + 1))); } catch (...) { return false; }
    return true;
}

static bool hatenaReportPost(const HatenaConfig& cfg, int postId) {
    std::string body;
    return runCurl({
        "-X", "POST",
        "-H", "X-Device-Id: " + cfg.deviceId,
        cfg.serverUrl + "/api/posts/" + std::to_string(postId) + "/report"
    }, body);
}

static bool hatenaDeletePost(const HatenaConfig& cfg, int postId) {
    std::string body;
    return runCurl({
        "-X", "DELETE",
        "-H", "X-Device-Id: " + cfg.deviceId,
        cfg.serverUrl + "/api/posts/" + std::to_string(postId)
    }, body);
}

static bool hatenaTestHealth(const HatenaConfig& cfg) {
    std::string body;
    return runCurl({ cfg.serverUrl + "/api/health" }, body) && trimWhitespace(body) == "ok";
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
            if (f.good() && std::memcmp(magic, "FLPN", 4) == 0 && hdr[0] == 1) {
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

// Warm Flipnote Studio memo-pad desk background with subtle dot grid
static void drawDeskBackground(SDL_Renderer* ren) {
    SDL_SetRenderDrawColor(ren, 239, 234, 221, 255); // #EFEADD
    SDL_RenderClear(ren);
    SDL_SetRenderDrawColor(ren, 210, 201, 181, 255); // #D2C9B5 dot grid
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

// Authentic Nintendo DSi Flipnote Studio bevelled tactile button (cream white / bright orange + 2px ink outline + hard shadow)
static void drawFlipButton(SDL_Renderer* ren, TTF_Font* font, SDL_Rect r, const std::string& label,
                           bool active, bool enabled = true, SDL_Color activeBg = {255, 107, 0, 255}) {
    // Hard tactile drop shadow
    if (enabled) {
        SDL_Rect sh{ r.x + 2, r.y + 2, r.w, r.h };
        SDL_SetRenderDrawColor(ren, 188, 178, 158, 255);
        SDL_RenderFillRect(ren, &sh);
    }

    if (!enabled) {
        SDL_SetRenderDrawColor(ren, 222, 215, 198, 255);
    } else if (active) {
        SDL_SetRenderDrawColor(ren, activeBg.r, activeBg.g, activeBg.b, 255);
    } else {
        SDL_SetRenderDrawColor(ren, 255, 253, 247, 255); // crisp notebook white
    }
    SDL_RenderFillRect(ren, &r);

    // Subtle bottom bevel inside inactive buttons
    if (enabled && !active) {
        SDL_Rect bev{ r.x + 2, r.y + r.h - 4, r.w - 4, 2 };
        SDL_SetRenderDrawColor(ren, 224, 216, 198, 255);
        SDL_RenderFillRect(ren, &bev);
    }

    SDL_Color brd = !enabled ? SDL_Color{170, 162, 144, 255} : SDL_Color{30, 27, 24, 255};
    drawThickBorder(ren, r, brd, 2);

    bool brightYellow = active && (activeBg.r > 220 && activeBg.g > 180 && activeBg.b < 120);
    SDL_Color txt = !enabled ? SDL_Color{150, 142, 126, 255}
                             : (active ? (brightYellow ? SDL_Color{30, 27, 24, 255} : SDL_Color{255, 255, 255, 255})
                                       : SDL_Color{30, 27, 24, 255});
    drawTextCentered(ren, font, label, r, txt);
}

// Mini Flipnote Studio pixel icons inside the left-rail tool buttons (iconId: 0=Pen,1=Eras,2=Fill,3=Line,4=Rect,5=Undo,6=Redo)
static void drawToolButton(SDL_Renderer* ren, TTF_Font* fontTiny, SDL_Rect r, const std::string& label,
                           int iconId, bool active, bool enabled = true) {
    drawFlipButton(ren, nullptr, r, "", active, enabled);
    SDL_Color fg = !enabled ? SDL_Color{150, 142, 126, 255}
                            : (active ? SDL_Color{255, 255, 255, 255} : SDL_Color{30, 27, 24, 255});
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
                                const FrameData& frame,
                                const FrameData* onionPrev,
                                bool paperDark,
                                bool showGrid,
                                const FrameData* shapePreview = nullptr) {
    outBuf.resize(CANVAS_PIXELS);
    uint32_t bg = paletteARGB(0, paperDark);
    uint32_t gridCol = paperDark ? 0xFF2A2A34u : 0xFFE2DFD4u;
    uint32_t onionTint = paperDark ? 0xFF6EA8FFu : 0xFFE07030u;

    for (int y = 0; y < CANVAS_H; ++y) {
        bool gridY = showGrid && ((y % 16) == 0);
        for (int x = 0; x < CANVAS_W; ++x) {
            int idx = y * CANVAS_W + x;
            uint8_t v = shapePreview ? (*shapePreview)[idx] : frame[idx];
            uint32_t col = bg;
            if (v != 0) {
                col = paletteARGB(v, paperDark);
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

struct UndoEntry {
    int frameIdx = 0;
    FrameData data;
};

int main(int, char**) {
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0"); // crisp nearest-neighbor 2x pixels

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) < 0 || TTF_Init() < 0) {
        fprintf(stderr, "SDL init error: %s\n", SDL_GetError());
        return 1;
    }
    SDL_ShowCursor(SDL_DISABLE);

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

    // Load/Gallery, Export, Online Hatena, and Touch OSK modal states
    bool inGallery = false;
    bool inExportMenu = false;
    bool inHatena = false;
    bool inHatenaSetup = false;
    int exportSel = 0;
    std::vector<GalleryItem> galleryItems;

    HatenaConfig hatenaCfg = loadHatenaConfig();
    std::string hatenaSort = "new"; // "new", "top", "mine"
    std::vector<HatenaPost> hatenaPosts;
    int hatenaSel = 0;
    int hatenaScroll = 0;
    std::string hatenaStatusMsg;
    Project hatenaPreviewProj;
    bool hatenaHasPreview = false;
    int hatenaPreviewFrame = 0;
    Uint32 hatenaLastFrameMs = SDL_GetTicks();

    // Touch On-Screen Keyboard (OSK) state
    enum OskPurpose { OSK_NONE = 0, OSK_TITLE = 1, OSK_NICK = 2, OSK_SERVER = 3 };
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

    auto openGallery = [&]() {
        playing = false;
        inExportMenu = false;
        inHatena = false;
        inHatenaSetup = false;
        oskPurpose = OSK_NONE;
        galleryItems = scanProjects();
        gallerySel = 0;
        galleryScroll = 0;
        inGallery = true;
        refreshGalleryPreview();
    };

    auto openExportMenu = [&]() {
        playing = false;
        inGallery = false;
        inHatena = false;
        inHatenaSetup = false;
        oskPurpose = OSK_NONE;
        exportSel = proj.modeAnim && proj.frames.size() > 1 ? 1 : 0; // default to GIF for multi-frame anim, PNG otherwise
        inExportMenu = true;
        canvasDirty = true;
    };

    auto refreshHatenaPreview = [&]() {
        hatenaHasPreview = false;
        hatenaPreviewFrame = 0;
        if (hatenaPosts.empty()) { canvasDirty = true; return; }
        hatenaSel = std::clamp(hatenaSel, 0, (int)hatenaPosts.size() - 1);
        if (hatenaSel < hatenaScroll) hatenaScroll = hatenaSel;
        if (hatenaSel >= hatenaScroll + 5) hatenaScroll = hatenaSel - 4;
        hatenaScroll = std::clamp(hatenaScroll, 0, std::max(0, (int)hatenaPosts.size() - 5));
        std::string cachedPath;
        if (hatenaDownloadFlp(hatenaCfg, hatenaPosts[hatenaSel].id, cachedPath) &&
            loadProjectFile(cachedPath, hatenaPreviewProj)) {
            hatenaHasPreview = true;
            hatenaLastFrameMs = SDL_GetTicks();
        }
        canvasDirty = true;
    };

    auto refreshHatenaList = [&](const std::string& sortMode) {
        hatenaSort = sortMode;
        hatenaStatusMsg = "Loading...";
        if (hatenaFetchPosts(hatenaCfg, hatenaSort, hatenaPosts)) {
            hatenaSel = 0;
            hatenaScroll = 0;
            hatenaStatusMsg = hatenaPosts.empty() ? "No Flipnotes yet - tap Upload!" : "";
            refreshHatenaPreview();
        } else {
            hatenaPosts.clear();
            hatenaHasPreview = false;
            hatenaStatusMsg = "Cannot reach server (tap Setup to set URL)";
            canvasDirty = true;
        }
    };

    auto openHatena = [&]() {
        playing = false;
        inGallery = false;
        inExportMenu = false;
        inHatenaSetup = false;
        oskPurpose = OSK_NONE;
        inHatena = true;
        hatenaCfg = loadHatenaConfig();
        refreshHatenaList(hatenaSort);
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
            if (hatenaUploadFlp(hatenaCfg, proj, val, newId)) {
                setToast("Uploaded! ID #" + newId);
                refreshHatenaList("new");
            } else {
                setToast("Upload failed! Check Server URL");
            }
        } else if (p == OSK_NICK) {
            if (!val.empty()) {
                hatenaCfg.nick = val.substr(0, 20);
                saveHatenaConfig(hatenaCfg);
                setToast("Nick saved: " + hatenaCfg.nick);
            }
        } else if (p == OSK_SERVER) {
            if (!val.empty()) {
                while (!val.empty() && val.back() == '/') val.pop_back();
                hatenaCfg.serverUrl = val;
                saveHatenaConfig(hatenaCfg);
                setToast("Server URL saved");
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
        if (fmtIdx == 0) ok = exportFramePng(proj.frames[curFrame], proj.paperDark, outPath);
        else if (fmtIdx == 1) ok = exportAnimGif(proj, outPath);
        else if (fmtIdx == 2) ok = exportFrameBmp(proj.frames[curFrame], proj.paperDark, outPath);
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

    // Top bar
    const SDL_Rect btnModePaint{ 6, 6, 58, 34 };
    const SDL_Rect btnModeAnim{ 68, 6, 54, 34 };
    const SDL_Rect btnPaper{ 126, 6, 52, 34 };
    const SDL_Rect btnOnionOrGrid{ 182, 6, 64, 34 };
    const SDL_Rect btnClear{ 250, 6, 48, 34 };
    const SDL_Rect btnNew{ 302, 6, 50, 34 };
    const SDL_Rect btnLoad{ 356, 6, 56, 34 };
    const SDL_Rect btnSave{ 416, 6, 56, 34 };
    const SDL_Rect btnExp{ 476, 6, 52, 34 };
    const SDL_Rect btnOnline{ 534, 6, 100, 34 };

    // Hatena Online screen buttons
    const SDL_Rect btnHatBack{ 10, 8, 68, 34 };
    const SDL_Rect btnHatNew{ 84, 8, 62, 34 };
    const SDL_Rect btnHatTop{ 150, 8, 62, 34 };
    const SDL_Rect btnHatMine{ 216, 8, 68, 34 };
    const SDL_Rect btnHatRef{ 290, 8, 76, 34 };
    const SDL_Rect btnHatUp{ 372, 8, 126, 34 };
    const SDL_Rect btnHatSetup{ 504, 8, 126, 34 };

    const SDL_Rect btnHatStar{ 10, 48, 108, 32 };
    const SDL_Rect btnHatRemix{ 124, 48, 120, 32 };
    const SDL_Rect btnHatReport{ 250, 48, 86, 32 };
    const SDL_Rect btnHatDel{ 342, 48, 70, 32 };
    const SDL_Rect btnHatPgUp{ 476, 48, 74, 32 };
    const SDL_Rect btnHatPgDn{ 556, 48, 74, 32 };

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

    // Right rail: 4 colors + 4 sizes + 4 patterns
    const SDL_Rect btnCols[4] = {
        { 582, 52, 54, 38 },
        { 582, 94, 54, 38 },
        { 582, 136, 54, 38 },
        { 582, 178, 54, 38 }
    };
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

        if (inHatenaSetup) {
            if (SDL_PointInRect(&p, &btnGalBack) || SDL_PointInRect(&p, &btnSetupDone)) {
                inHatenaSetup = false;
                refreshHatenaList(hatenaSort);
                return;
            }
            if (SDL_PointInRect(&p, &btnSetupServer)) { openOsk(OSK_SERVER, hatenaCfg.serverUrl); return; }
            if (SDL_PointInRect(&p, &btnSetupNick)) { openOsk(OSK_NICK, hatenaCfg.nick); return; }
            if (SDL_PointInRect(&p, &btnSetupTest)) {
                if (hatenaTestHealth(hatenaCfg)) setToast("Connected OK: " + hatenaCfg.serverUrl);
                else setToast("Connection failed: " + hatenaCfg.serverUrl);
                return;
            }
            return;
        }

        if (inHatena) {
            if (SDL_PointInRect(&p, &btnHatBack)) { inHatena = false; canvasDirty = true; return; }
            if (SDL_PointInRect(&p, &btnHatNew)) { refreshHatenaList("new"); return; }
            if (SDL_PointInRect(&p, &btnHatTop)) { refreshHatenaList("top"); return; }
            if (SDL_PointInRect(&p, &btnHatMine)) { refreshHatenaList("mine"); return; }
            if (SDL_PointInRect(&p, &btnHatRef)) { refreshHatenaList(hatenaSort); return; }
            if (SDL_PointInRect(&p, &btnHatUp)) { openOsk(OSK_TITLE, "My Flipnote"); return; }
            if (SDL_PointInRect(&p, &btnHatSetup)) { inHatenaSetup = true; return; }
            if (SDL_PointInRect(&p, &btnHatPgUp)) { hatenaSel--; refreshHatenaPreview(); return; }
            if (SDL_PointInRect(&p, &btnHatPgDn)) { hatenaSel++; refreshHatenaPreview(); return; }

            if (!hatenaPosts.empty()) {
                HatenaPost& hp = hatenaPosts[hatenaSel];
                if (SDL_PointInRect(&p, &btnHatStar)) {
                    int ns = hp.stars; bool lim = false;
                    if (hatenaStarPost(hatenaCfg, hp.id, ns, lim)) {
                        hp.stars = ns;
                        setToast(lim ? "Max 10 stars given to this Flipnote!" : ("Starred! Total: " + std::to_string(ns)));
                    } else {
                        setToast("Star failed (offline?)");
                    }
                    return;
                }
                if (SDL_PointInRect(&p, &btnHatRemix)) {
                    std::string cachedPath;
                    if (hatenaDownloadFlp(hatenaCfg, hp.id, cachedPath)) {
                        Project loaded;
                        if (loadProjectFile(cachedPath, loaded)) {
                            std::string saveAs = std::string(PROJECTS_DIR) + "/hatena_" + std::to_string(hp.id) + ".flp";
                            saveProjectFile(saveAs, loaded);
                            proj = std::move(loaded);
                            curFrame = 0;
                            undoStack.clear();
                            redoStack.clear();
                            activeProjectName = "hatena_" + std::to_string(hp.id) + ".flp";
                            inHatena = false;
                            canvasDirty = true;
                            setToast("Opened for remix: " + hp.title);
                        }
                    } else {
                        setToast("Download failed!");
                    }
                    return;
                }
                if (SDL_PointInRect(&p, &btnHatReport)) {
                    if (hatenaReportPost(hatenaCfg, hp.id)) setToast("Reported #" + std::to_string(hp.id));
                    else setToast("Report failed");
                    return;
                }
                if (SDL_PointInRect(&p, &btnHatDel) && hp.isMine) {
                    if (hatenaDeletePost(hatenaCfg, hp.id)) {
                        setToast("Deleted #" + std::to_string(hp.id));
                        refreshHatenaList(hatenaSort);
                    } else {
                        setToast("Delete failed");
                    }
                    return;
                }
            }
            for (int r = 0; r < 5; ++r) {
                SDL_Rect rowR{ 10, 88 + r * 70, 620, 64 };
                int idx = hatenaScroll + r;
                if (idx < (int)hatenaPosts.size() && SDL_PointInRect(&p, &rowR)) {
                    hatenaSel = idx;
                    refreshHatenaPreview();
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
                std::string delName = galleryItems[gallerySel].filename;
                std::remove(galleryItems[gallerySel].fullPath.c_str());
                galleryItems = scanProjects();
                refreshGalleryPreview();
                setToast("Deleted: " + delName);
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
            pushUndo();
            proj.frames[curFrame].fill(0);
            canvasDirty = true;
            setToast("Cleared frame (L1 to Undo)");
            return;
        }
        if (SDL_PointInRect(&p, &btnNew)) {
            saveProjectFile(AUTOSAVE_PATH, proj);
            bool keepAnim = proj.modeAnim;
            bool keepDark = proj.paperDark;
            proj = Project();
            proj.modeAnim = keepAnim;
            proj.paperDark = keepDark;
            curFrame = 0;
            playing = false;
            undoStack.clear();
            redoStack.clear();
            activeProjectName = "untitled.flp";
            canvasDirty = true;
            setToast("New blank canvas");
            return;
        }
        if (SDL_PointInRect(&p, &btnLoad)) { openGallery(); return; }
        if (SDL_PointInRect(&p, &btnSave)) { doSaveProject(); return; }
        if (SDL_PointInRect(&p, &btnExp)) { openExportMenu(); return; }
        if (SDL_PointInRect(&p, &btnOnline)) { openHatena(); return; }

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

        // Right rail: colors, sizes, patterns
        for (int i = 0; i < 4; ++i) {
            if (SDL_PointInRect(&p, &btnCols[i])) {
                curInk = (uint8_t)(i + 1);
                if (tool == TOOL_ERASER) tool = prevNonEraserTool;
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
                playing = !playing;
                lastPlayStepMs = SDL_GetTicks();
                canvasDirty = true;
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
                curFrame++;
                undoStack.clear();
                redoStack.clear();
                canvasDirty = true;
                setToast("Duplicated -> Frame " + std::to_string(curFrame + 1));
                return;
            }
            if (SDL_PointInRect(&p, &btnDelFr)) {
                playing = false;
                if (proj.frames.size() <= 1) {
                    pushUndo();
                    proj.frames[0].fill(0);
                    setToast("Cleared only frame");
                } else {
                    proj.frames.erase(proj.frames.begin() + curFrame);
                    if (curFrame >= (int)proj.frames.size()) curFrame = (int)proj.frames.size() - 1;
                    undoStack.clear();
                    redoStack.clear();
                    setToast("Deleted frame");
                }
                canvasDirty = true;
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
        if (!drawing || inGallery || inExportMenu || inHatena || inHatenaSetup || oskPurpose != OSK_NONE) return;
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
                    case SDL_CONTROLLER_BUTTON_B:
                        if (oskPurpose != OSK_NONE) {
                            oskPurpose = OSK_NONE;
                        } else if (inHatenaSetup) {
                            inHatenaSetup = false;
                            refreshHatenaList(hatenaSort);
                        } else if (inHatena) {
                            inHatena = false;
                            canvasDirty = true;
                        } else if (inExportMenu) {
                            inExportMenu = false;
                            canvasDirty = true;
                        } else if (inGallery) {
                            inGallery = false;
                            canvasDirty = true;
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                        if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE) doUndo();
                        break;
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                        if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE) doRedo();
                        break;
                    case SDL_CONTROLLER_BUTTON_Y:
                        if (inHatena && !inHatenaSetup && oskPurpose == OSK_NONE && !hatenaPosts.empty()) {
                            HatenaPost& hp = hatenaPosts[hatenaSel];
                            int ns = hp.stars; bool lim = false;
                            if (hatenaStarPost(hatenaCfg, hp.id, ns, lim)) {
                                hp.stars = ns;
                                setToast(lim ? "Max 10 stars given!" : ("Starred! Total: " + std::to_string(ns)));
                            }
                        } else if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE) {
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
                        if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE) {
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
                    case SDL_CONTROLLER_BUTTON_A:
                        if (oskPurpose != OSK_NONE) {
                            commitOsk();
                        } else if (inHatena && !inHatenaSetup && !hatenaPosts.empty()) {
                            HatenaPost& hp = hatenaPosts[hatenaSel];
                            std::string cachedPath;
                            if (hatenaDownloadFlp(hatenaCfg, hp.id, cachedPath)) {
                                Project loaded;
                                if (loadProjectFile(cachedPath, loaded)) {
                                    saveProjectFile(std::string(PROJECTS_DIR) + "/hatena_" + std::to_string(hp.id) + ".flp", loaded);
                                    proj = std::move(loaded);
                                    curFrame = 0; undoStack.clear(); redoStack.clear();
                                    activeProjectName = "hatena_" + std::to_string(hp.id) + ".flp";
                                    inHatena = false; canvasDirty = true;
                                    setToast("Opened for remix: " + hp.title);
                                }
                            }
                        } else if (inExportMenu) {
                            runExportFormat(exportSel);
                        } else if (inGallery) {
                            if (!galleryItems.empty()) {
                                Project loaded;
                                if (loadProjectFile(galleryItems[gallerySel].fullPath, loaded)) {
                                    proj = std::move(loaded);
                                    curFrame = 0;
                                    undoStack.clear();
                                    redoStack.clear();
                                    activeProjectName = galleryItems[gallerySel].filename;
                                    inGallery = false;
                                    canvasDirty = true;
                                    setToast("Loaded: " + activeProjectName);
                                }
                            }
                        } else if (!inHatena && proj.modeAnim) {
                            playing = !playing;
                            lastPlayStepMs = SDL_GetTicks();
                            canvasDirty = true;
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_BACK:
                        if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE) {
                            doSaveProject();
                            runExportFormat(0); // quick PNG export
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                        if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx > 0) proj.fpsIdx--;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE && proj.modeAnim) {
                            curFrame = (curFrame - 1 + (int)proj.frames.size()) % (int)proj.frames.size();
                            canvasDirty = true;
                        } else if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE) {
                            curInk = (uint8_t)((curInk + 2) % 4 + 1);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                        if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx < NUM_FPS - 1) proj.fpsIdx++;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE && proj.modeAnim) {
                            curFrame = (curFrame + 1) % (int)proj.frames.size();
                            canvasDirty = true;
                        } else if (!inGallery && !inExportMenu && !inHatena && oskPurpose == OSK_NONE) {
                            curInk = (uint8_t)((curInk % 4) + 1);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                        if (inHatena && !inHatenaSetup && oskPurpose == OSK_NONE) {
                            hatenaSel--;
                            refreshHatenaPreview();
                        } else if (inExportMenu) {
                            exportSel = (exportSel + 3) % 4;
                        } else if (inGallery) {
                            gallerySel--;
                            refreshGalleryPreview();
                        } else if (!inHatena && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx < NUM_FPS - 1) proj.fpsIdx++;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inHatena && oskPurpose == OSK_NONE) {
                            sizeIdx = std::min(3, sizeIdx + 1);
                        }
                        break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                        if (inHatena && !inHatenaSetup && oskPurpose == OSK_NONE) {
                            hatenaSel++;
                            refreshHatenaPreview();
                        } else if (inExportMenu) {
                            exportSel = (exportSel + 1) % 4;
                        } else if (inGallery) {
                            gallerySel++;
                            refreshGalleryPreview();
                        } else if (!inHatena && oskPurpose == OSK_NONE && proj.modeAnim && playing) {
                            if (proj.fpsIdx > 0) proj.fpsIdx--;
                            setToast("Speed: " + std::to_string(FPS_OPTIONS[proj.fpsIdx]) + " FPS");
                        } else if (!inHatena && oskPurpose == OSK_NONE) {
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
        if (inHatena && hatenaHasPreview && hatenaPreviewProj.frames.size() > 1) {
            Uint32 stepMs = (Uint32)(1000 / FPS_OPTIONS[hatenaPreviewProj.fpsIdx]);
            if (now - hatenaLastFrameMs >= stepMs) {
                hatenaLastFrameMs = now;
                hatenaPreviewFrame = (hatenaPreviewFrame + 1) % (int)hatenaPreviewProj.frames.size();
                canvasDirty = true;
            }
        } else if (playing && proj.modeAnim && proj.frames.size() > 1 && !inGallery && !inExportMenu && !inHatena) {
            Uint32 stepMs = (Uint32)(1000 / FPS_OPTIONS[proj.fpsIdx]);
            if (now - lastPlayStepMs >= stepMs) {
                lastPlayStepMs = now;
                curFrame = (curFrame + 1) % (int)proj.frames.size();
                canvasDirty = true;
            }
        }

        // Update canvas textures only when dirty
        if (canvasDirty) {
            canvasDirty = false;
            const FrameData* shapePrev = (drawing && (tool == TOOL_LINE || tool == TOOL_RECT)) ? &shapePreviewFrame : nullptr;

            if (inHatena && hatenaHasPreview && !hatenaPreviewProj.frames.empty()) {
                int hf = std::clamp(hatenaPreviewFrame, 0, (int)hatenaPreviewProj.frames.size() - 1);
                renderFrameToPixels(topPixels, hatenaPreviewProj.frames[hf], nullptr, hatenaPreviewProj.paperDark, false, nullptr);
            } else if (inGallery && galleryHasPreview) {
                renderFrameToPixels(topPixels, galleryPreviewProj.frames[0], nullptr, galleryPreviewProj.paperDark, false, nullptr);
            } else {
                renderFrameToPixels(topPixels, proj.frames[curFrame], nullptr, proj.paperDark, false, shapePrev);
            }
            SDL_UpdateTexture(topTex, nullptr, topPixels.data(), CANVAS_W * (int)sizeof(uint32_t));

            if (botTex) {
                const FrameData* onionPrev = nullptr;
                if (proj.modeAnim && onionSkin && !playing && curFrame > 0) {
                    onionPrev = &proj.frames[curFrame - 1];
                }
                renderFrameToPixels(botPixels, proj.frames[curFrame], onionPrev, proj.paperDark, !proj.modeAnim && showGrid, shapePrev);
                SDL_UpdateTexture(botTex, nullptr, botPixels.data(), CANVAS_W * (int)sizeof(uint32_t));
            }
        }

        SDL_Color white{255, 253, 247, 255};
        SDL_Color ink{30, 27, 24, 255};
        SDL_Color muted{108, 101, 90, 255};
        SDL_Color orange{255, 107, 0, 255};
        SDL_Color green{24, 168, 73, 255};
        SDL_Color gold{255, 188, 16, 255};
        SDL_Color hatenaBlue{30, 107, 240, 255};
        SDL_Color creamCard{255, 253, 247, 255};
        SDL_Color warmTint{255, 242, 214, 255};

        // --- TOP SCREEN: Classic Nintendo DSi Flipnote Studio Theatre ---
        drawDeskBackground(topRen);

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
        SDL_SetRenderDrawColor(topRen, ink.r, ink.g, ink.b, 255);
        SDL_RenderFillRect(topRen, &hdrEdge);

        drawPolandballIcon(topRen, 12, 10);
        drawText(topRen, fontBig, "RGDS Flipnote", 46, 11, ink);
        drawText(topRen, fontBig, "RGDS Flipnote", 44, 9, white);

        std::ostringstream sMode;
        if (inHatena) {
            if (!hatenaPosts.empty() && hatenaHasPreview) {
                const HatenaPost& hp = hatenaPosts[hatenaSel];
                sMode << "HATENA  * " << hp.stars << " | " << hp.frames << "f " << hp.fps << "fps";
            } else {
                sMode << "HATENA ONLINE";
            }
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
        // Crisp white DSi mode pill in top header
        int mw = 0, mh = 0;
        if (fontSmall) TTF_SizeUTF8(fontSmall, sMode.str().c_str(), &mw, &mh);
        SDL_Rect modePill{ 226, 9, std::min(220, mw + 18), 24 };
        SDL_SetRenderDrawColor(topRen, playing ? green.r : white.r, playing ? green.g : white.g, playing ? green.b : white.b, 255);
        SDL_RenderFillRect(topRen, &modePill);
        drawThickBorder(topRen, modePill, ink, 2);
        drawTextCentered(topRen, fontSmall, sMode.str(), modePill, playing ? white : ink);

        {
            int fw = 0, fh = 0;
            if (fontTiny) TTF_SizeUTF8(fontTiny, activeProjectName.c_str(), &fw, &fh);
            drawText(topRen, fontTiny, activeProjectName, std::max(452, UI_W - 10 - fw), 14, white);
        }

        // Clean 512x384 Flipnote notebook page with hard DSi drop shadow + 3px ink border
        SDL_Rect topShadow{ 66, 51, 516, 388 };
        SDL_SetRenderDrawColor(topRen, 192, 182, 162, 255);
        SDL_RenderFillRect(topRen, &topShadow);
        SDL_Rect topBorder{ 61, 45, 518, 390 };
        SDL_SetRenderDrawColor(topRen, ink.r, ink.g, ink.b, 255);
        SDL_RenderFillRect(topRen, &topBorder);
        SDL_Rect topArt{ 64, 48, 512, 384 };
        SDL_RenderCopy(topRen, topTex, nullptr, &topArt);

        // Timeline progress bar under preview in Anim mode
        if (proj.modeAnim && !inGallery && !inHatena) {
            SDL_Rect barBg{ 64, 439, 512, 8 };
            SDL_SetRenderDrawColor(topRen, 255, 253, 247, 255);
            SDL_RenderFillRect(topRen, &barBg);
            int segW = std::max(10, 512 / (int)proj.frames.size());
            int segX = 64 + (int)((double)curFrame / std::max(1, (int)proj.frames.size()) * 512.0);
            SDL_Rect barFg{ segX, 439, std::min(segW, 576 - segX), 8 };
            SDL_SetRenderDrawColor(topRen, playing ? green.r : orange.r, playing ? green.g : orange.g, playing ? green.b : orange.b, 255);
            SDL_RenderFillRect(topRen, &barFg);
            SDL_SetRenderDrawColor(topRen, ink.r, ink.g, ink.b, 255);
            SDL_RenderDrawRect(topRen, &barBg);
        }

        // Bottom status / toast bar on top screen
        if (now < toastUntilMs && !toastText.empty()) {
            SDL_Rect tPill{ 16, 449, 608, 26 };
            SDL_SetRenderDrawColor(topRen, orange.r, orange.g, orange.b, 255);
            SDL_RenderFillRect(topRen, &tPill);
            drawThickBorder(topRen, tPill, ink, 2);
            drawTextCentered(topRen, fontSmall, toastText, tPill, white);
        } else if (inHatena && !hatenaPosts.empty()) {
            const HatenaPost& hp = hatenaPosts[hatenaSel];
            std::ostringstream sInfo;
            sInfo << hp.title << "  by " << hp.author << "   |   A: Remix   Y: Star   B: Back";
            drawText(topRen, fontSmall, sInfo.str(), 20, 453, ink);
        } else {
            drawText(topRen, fontSmall, "L:Undo  R:Redo  Y:Eraser  X:Onion/Grid  A:Play  SEL:Save  START:Exit", 20, 453, muted);
        }
        SDL_RenderPresent(topRen);

        // --- BOTTOM SCREEN: Classic DSi Flipnote Studio Touch Editor ---
        if (botRen) {
            drawDeskBackground(botRen);

            if (oskPurpose != OSK_NONE) {
                const char* oskHdr = (oskPurpose == OSK_TITLE) ? "Enter Flipnote Title (Upload)"
                    : ((oskPurpose == OSK_NICK) ? "Enter Your Nickname" : "Enter Hatena Server URL");
                drawText(botRen, fontBig, oskHdr, 20, 14, ink);

                SDL_Rect inpBox{ 16, 52, 608, 56 };
                SDL_SetRenderDrawColor(botRen, creamCard.r, creamCard.g, creamCard.b, 255);
                SDL_RenderFillRect(botRen, &inpBox);
                drawThickBorder(botRen, inpBox, orange, 3);
                drawText(botRen, fontBig, oskBuffer + "_", 28, 66, ink);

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
                        drawFlipButton(botRen, fontBig, kr, std::string(1, rows[r][c]), false);
                    }
                }
                drawFlipButton(botRen, fontMed, { 16, 372, 92, 48 }, oskUpper ? "SHIFT*" : "Shift", oskUpper);
                drawFlipButton(botRen, fontMed, { 114, 372, 174, 48 }, "Space", false, oskPurpose != OSK_SERVER);
                drawFlipButton(botRen, fontMed, { 294, 372, 102, 48 }, "Del", false);
                drawFlipButton(botRen, fontMed, { 402, 372, 106, 48 }, "Cancel", false);
                drawFlipButton(botRen, fontMed, { 514, 372, 110, 48 }, oskPurpose == OSK_TITLE ? "Send!" : "OK", true, true, green);
                drawText(botRen, fontSmall, "Tap keys to type  |  A: Confirm  |  B: Cancel", 20, 444, muted);
            } else if (inHatenaSetup) {
                drawFlipButton(botRen, fontMed, btnGalBack, "Back", false);
                drawText(botRen, fontBig, "Hatena Server Setup", 124, 17, ink);

                auto drawCfgCard = [&](SDL_Rect r, const char* lbl, const std::string& val, SDL_Color accent) {
                    SDL_Rect sh{ r.x + 3, r.y + 3, r.w, r.h };
                    SDL_SetRenderDrawColor(botRen, 192, 182, 162, 255);
                    SDL_RenderFillRect(botRen, &sh);
                    SDL_SetRenderDrawColor(botRen, creamCard.r, creamCard.g, creamCard.b, 255);
                    SDL_RenderFillRect(botRen, &r);
                    SDL_Rect stripe{ r.x, r.y, 8, r.h };
                    SDL_SetRenderDrawColor(botRen, accent.r, accent.g, accent.b, 255);
                    SDL_RenderFillRect(botRen, &stripe);
                    drawThickBorder(botRen, r, ink, 2);
                    drawText(botRen, fontSmall, lbl, r.x + 20, r.y + 12, accent);
                    drawText(botRen, fontBig, val, r.x + 20, r.y + 42, ink);
                };
                drawCfgCard(btnSetupServer, "Server URL (tap to edit)", hatenaCfg.serverUrl, hatenaBlue);
                drawCfgCard(btnSetupNick, "Your Nickname (tap to edit)", hatenaCfg.nick, orange);
                drawFlipButton(botRen, fontMed, btnSetupTest, "Test Connection", true, true, hatenaBlue);
                drawFlipButton(botRen, fontMed, btnSetupDone, "Save & Browse", true, true, green);
                drawText(botRen, fontSmall, "Device ID: " + hatenaCfg.deviceId + "  (saved in hatena.conf)", 24, 362, muted);
            } else if (inHatena) {
                drawFlipButton(botRen, fontSmall, btnHatBack, "Back", false);
                drawFlipButton(botRen, fontSmall, btnHatNew, "New", hatenaSort == "new", true, orange);
                drawFlipButton(botRen, fontSmall, btnHatTop, "Top *", hatenaSort == "top", true, orange);
                drawFlipButton(botRen, fontSmall, btnHatMine, "Mine", hatenaSort == "mine", true, orange);
                drawFlipButton(botRen, fontSmall, btnHatRef, "Reload", false);
                drawFlipButton(botRen, fontSmall, btnHatUp, "+ Upload", true, true, green);
                drawFlipButton(botRen, fontSmall, btnHatSetup, "Setup", false);

                bool hasPost = !hatenaPosts.empty();
                bool isMine = hasPost && hatenaPosts[hatenaSel].isMine;
                drawFlipButton(botRen, fontSmall, btnHatStar, "* Star", hasPost, hasPost, gold);
                drawFlipButton(botRen, fontSmall, btnHatRemix, "Open / Remix", hasPost, hasPost, hatenaBlue);
                drawFlipButton(botRen, fontSmall, btnHatReport, "Report", false, hasPost);
                drawFlipButton(botRen, fontSmall, btnHatDel, "Del", false, isMine);
                drawFlipButton(botRen, fontSmall, btnHatPgUp, "Up", false, hasPost);
                drawFlipButton(botRen, fontSmall, btnHatPgDn, "Down", false, hasPost);

                if (hatenaPosts.empty()) {
                    SDL_Rect eCard{ 24, 140, 592, 160 };
                    SDL_SetRenderDrawColor(botRen, creamCard.r, creamCard.g, creamCard.b, 255);
                    SDL_RenderFillRect(botRen, &eCard);
                    drawThickBorder(botRen, eCard, ink, 2);
                    drawText(botRen, fontMed, hatenaStatusMsg.empty() ? "No Flipnotes found." : hatenaStatusMsg, 44, 174, orange);
                    drawText(botRen, fontSmall, "Server: " + hatenaCfg.serverUrl, 44, 212, ink);
                    drawText(botRen, fontSmall, "Tap Setup to enter your Proxmox / Cloudflare server URL.", 44, 242, muted);
                } else {
                    for (int r = 0; r < 5; ++r) {
                        int idx = hatenaScroll + r;
                        if (idx >= (int)hatenaPosts.size()) break;
                        const HatenaPost& hp = hatenaPosts[idx];
                        bool isSel = (idx == hatenaSel);
                        SDL_Rect rowR{ 10, 88 + r * 70, 620, 64 };
                        SDL_Rect sh{ rowR.x + 2, rowR.y + 2, rowR.w, rowR.h };
                        SDL_SetRenderDrawColor(botRen, 192, 182, 162, 255);
                        SDL_RenderFillRect(botRen, &sh);
                        SDL_SetRenderDrawColor(botRen, isSel ? warmTint.r : creamCard.r, isSel ? warmTint.g : creamCard.g, isSel ? warmTint.b : creamCard.b, 255);
                        SDL_RenderFillRect(botRen, &rowR);
                        SDL_Rect stripe{ rowR.x, rowR.y, 6, rowR.h };
                        SDL_SetRenderDrawColor(botRen, isSel ? orange.r : hatenaBlue.r, isSel ? orange.g : hatenaBlue.g, isSel ? orange.b : hatenaBlue.b, 255);
                        SDL_RenderFillRect(botRen, &stripe);
                        drawThickBorder(botRen, rowR, ink, 2);

                        drawText(botRen, fontMed, hp.title, rowR.x + 16, rowR.y + 10, ink);
                        std::string starStr = "* " + std::to_string(hp.stars);
                        int sw = 0, sh2 = 0;
                        if (fontMed) TTF_SizeUTF8(fontMed, starStr.c_str(), &sw, &sh2);
                        SDL_Rect sPill{ rowR.x + rowR.w - 28 - sw, rowR.y + 8, sw + 18, 24 };
                        SDL_SetRenderDrawColor(botRen, 255, 240, 175, 255);
                        SDL_RenderFillRect(botRen, &sPill);
                        SDL_SetRenderDrawColor(botRen, ink.r, ink.g, ink.b, 255);
                        SDL_RenderDrawRect(botRen, &sPill);
                        drawTextCentered(botRen, fontSmall, starStr, sPill, SDL_Color{140, 82, 0, 255});

                        std::ostringstream sub;
                        sub << "by " << hp.author << "   |   " << hp.frames << "f @ " << hp.fps << " FPS";
                        if (hp.isMine) sub << "   [MINE]";
                        drawText(botRen, fontSmall, sub.str(), rowR.x + 16, rowR.y + 38, muted);
                    }
                }
                std::string foot = "Nick: " + hatenaCfg.nick + "  |  " + hatenaCfg.serverUrl;
                drawText(botRen, fontTiny, foot, 14, 452, muted);
            } else if (inExportMenu) {
                drawFlipButton(botRen, fontMed, btnGalBack, "Back", false);
                drawText(botRen, fontBig, "Export Format", 124, 17, ink);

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
                    hatenaBlue,
                    SDL_Color{ 148, 72, 220, 255 }
                };

                for (int i = 0; i < 4; ++i) {
                    SDL_Rect optR{ 24, 66 + i * 88, 592, 76 };
                    bool isSel = (i == exportSel);
                    SDL_Rect sh{ optR.x + 3, optR.y + 3, optR.w, optR.h };
                    SDL_SetRenderDrawColor(botRen, 192, 182, 162, 255);
                    SDL_RenderFillRect(botRen, &sh);
                    SDL_SetRenderDrawColor(botRen, isSel ? warmTint.r : creamCard.r, isSel ? warmTint.g : creamCard.g, isSel ? warmTint.b : creamCard.b, 255);
                    SDL_RenderFillRect(botRen, &optR);
                    SDL_Rect stripe{ optR.x, optR.y, 8, optR.h };
                    SDL_SetRenderDrawColor(botRen, expCols[i].r, expCols[i].g, expCols[i].b, 255);
                    SDL_RenderFillRect(botRen, &stripe);
                    drawThickBorder(botRen, optR, isSel ? orange : ink, 2);

                    drawText(botRen, fontBig, expTitles[i], optR.x + 22, optR.y + 12, expCols[i]);
                    drawText(botRen, fontSmall, expDescs[i], optR.x + 22, optR.y + 44, isSel ? ink : muted);
                }
                drawText(botRen, fontSmall, "Saved to /data/screenshots/   |   Tap or A: Export   |   B: Back", 24, 444, muted);
            } else if (inGallery) {
                drawFlipButton(botRen, fontMed, btnGalBack, "Back", false);
                drawFlipButton(botRen, fontMed, btnGalOpen, "Open", !galleryItems.empty(), !galleryItems.empty(), green);
                drawFlipButton(botRen, fontMed, btnGalDel, "Delete", false, !galleryItems.empty());
                drawFlipButton(botRen, fontMed, btnGalUp, "Up", false, !galleryItems.empty());
                drawFlipButton(botRen, fontMed, btnGalDn, "Down", false, !galleryItems.empty());

                if (galleryItems.empty()) {
                    drawText(botRen, fontBig, "No saved projects yet.", 180, 210, muted);
                } else {
                    for (int r = 0; r < 6; ++r) {
                        int idx = galleryScroll + r;
                        if (idx >= (int)galleryItems.size()) break;
                        const GalleryItem& gi = galleryItems[idx];
                        bool isSel = (idx == gallerySel);
                        SDL_Rect rowR{ 16, 64 + r * 62, 608, 56 };
                        SDL_Rect sh{ rowR.x + 2, rowR.y + 2, rowR.w, rowR.h };
                        SDL_SetRenderDrawColor(botRen, 192, 182, 162, 255);
                        SDL_RenderFillRect(botRen, &sh);
                        SDL_SetRenderDrawColor(botRen, isSel ? warmTint.r : creamCard.r, isSel ? warmTint.g : creamCard.g, isSel ? warmTint.b : creamCard.b, 255);
                        SDL_RenderFillRect(botRen, &rowR);
                        drawThickBorder(botRen, rowR, isSel ? orange : ink, 2);

                        std::ostringstream l1, l2;
                        l1 << gi.filename;
                        l2 << (gi.modeAnim ? "Anim" : "Paint") << "  |  "
                           << gi.frameCount << (gi.frameCount == 1 ? " frame" : " frames");
                        drawText(botRen, fontMed, l1.str(), rowR.x + 14, rowR.y + 8, ink);
                        drawText(botRen, fontSmall, l2.str(), rowR.x + 14, rowR.y + 32, isSel ? orange : muted);
                    }
                }
                drawText(botRen, fontSmall, "Tap item to preview on top screen, tap again or Open to load", 20, 448, muted);
            } else {
                // Top bar
                drawFlipButton(botRen, fontSmall, btnModePaint, "Paint", !proj.modeAnim);
                drawFlipButton(botRen, fontSmall, btnModeAnim, "Anim", proj.modeAnim);
                drawFlipButton(botRen, fontSmall, btnPaper, proj.paperDark ? "Blk" : "Wht", false);
                drawFlipButton(botRen, fontSmall, btnOnionOrGrid,
                               proj.modeAnim ? "Onion" : "Grid",
                               proj.modeAnim ? onionSkin : showGrid, true, green);
                drawFlipButton(botRen, fontSmall, btnClear, "Clr", false);
                drawFlipButton(botRen, fontSmall, btnNew, "New", false);
                drawFlipButton(botRen, fontSmall, btnLoad, "Load", false);
                drawFlipButton(botRen, fontSmall, btnSave, "Save", false);
                drawFlipButton(botRen, fontSmall, btnExp, "Exp", inExportMenu);
                drawFlipButton(botRen, fontSmall, btnOnline, "Online", true, true, hatenaBlue);

                // Left rail: Tools & Undo/Redo with crisp DSi pixel icons
                for (int i = 0; i < 5; ++i) {
                    drawToolButton(botRen, fontTiny, btnTools[i], TOOL_LABELS[i], i, (int)tool == i);
                }
                drawToolButton(botRen, fontTiny, btnUndo, "Undo", 5, false, !undoStack.empty());
                drawToolButton(botRen, fontTiny, btnRedo, "Redo", 6, false, !redoStack.empty());

                // Right rail: 4 Flipnote ink swatches with chunky black border & orange selection ring
                for (int i = 0; i < 4; ++i) {
                    SDL_Rect r = btnCols[i];
                    SDL_Rect sh{ r.x + 2, r.y + 2, r.w, r.h };
                    SDL_SetRenderDrawColor(botRen, 188, 178, 158, 255);
                    SDL_RenderFillRect(botRen, &sh);
                    SDL_Color cc = argbToColor(paletteARGB((uint8_t)(i + 1), proj.paperDark));
                    SDL_SetRenderDrawColor(botRen, cc.r, cc.g, cc.b, 255);
                    SDL_RenderFillRect(botRen, &r);
                    bool sel = (curInk == (uint8_t)(i + 1)) && (tool != TOOL_ERASER);
                    if (sel) {
                        drawThickBorder(botRen, r, orange, 3);
                        SDL_Rect inner{ r.x + 3, r.y + 3, r.w - 6, r.h - 6 };
                        SDL_SetRenderDrawColor(botRen, 255, 253, 247, 255);
                        SDL_RenderDrawRect(botRen, &inner);
                    } else {
                        drawThickBorder(botRen, r, ink, 2);
                    }
                }

                // Right rail: 4 Brush sizes with dark/white dot indicators
                const int dotSizes[4] = { 3, 6, 11, 15 };
                for (int i = 0; i < 4; ++i) {
                    SDL_Rect r = btnSizes[i];
                    bool sel = (sizeIdx == i);
                    drawFlipButton(botRen, fontTiny, r, "", sel);
                    int ds = dotSizes[i];
                    SDL_Rect dot{ r.x + (r.w - ds) / 2, r.y + (r.h - ds) / 2, ds, ds };
                    SDL_SetRenderDrawColor(botRen, sel ? 255 : 30, sel ? 255 : 27, sel ? 255 : 24, 255);
                    SDL_RenderFillRect(botRen, &dot);
                }

                // Right rail: 4 Dithering patterns with live pattern preview
                SDL_Color inkC = argbToColor(paletteARGB(curInk, proj.paperDark));
                SDL_Color bgC = argbToColor(paletteARGB(0, proj.paperDark));
                for (int i = 0; i < 4; ++i) {
                    SDL_Rect r = btnPats[i];
                    SDL_Rect sh{ r.x + 2, r.y + 2, r.w, r.h };
                    SDL_SetRenderDrawColor(botRen, 188, 178, 158, 255);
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
                    drawThickBorder(botRen, r, sel ? orange : ink, sel ? 3 : 2);
                }
                drawText(botRen, fontTiny, "Pattern", 584, 405, ink);

                // Canvas border (chunky 3px Flipnote notebook frame) + 512x384 interactive canvas
                SDL_Rect cBrd{ canvasRect.x - 3, canvasRect.y - 3, canvasRect.w + 6, canvasRect.h + 6 };
                SDL_SetRenderDrawColor(botRen, playing ? green.r : ink.r, playing ? green.g : ink.g, playing ? green.b : ink.b, 255);
                SDL_RenderFillRect(botRen, &cBrd);
                SDL_RenderCopy(botRen, botTex, nullptr, &canvasRect);

                // Bottom bar
                if (proj.modeAnim) {
                    drawFlipButton(botRen, fontSmall, btnPlay, playing ? "Stop" : "Play", playing, true, green);
                    drawFlipButton(botRen, fontMed, btnFpsDec, "-", false, proj.fpsIdx > 0);
                    drawFlipButton(botRen, fontSmall, btnFps, std::to_string(FPS_OPTIONS[proj.fpsIdx]) + "fps", false);
                    drawFlipButton(botRen, fontMed, btnFpsInc, "+", false, proj.fpsIdx < NUM_FPS - 1);
                    drawFlipButton(botRen, fontMed, btnPrev, "<", false);
                    std::ostringstream sFr;
                    sFr << (curFrame + 1) << "/" << proj.frames.size();
                    drawFlipButton(botRen, fontSmall, rectFramePill, sFr.str(), false);
                    drawFlipButton(botRen, fontMed, btnNext, ">", false);
                    drawFlipButton(botRen, fontSmall, btnAddFr, "+ Frame", false);
                    drawFlipButton(botRen, fontSmall, btnDupFr, "Dup", false);
                    drawFlipButton(botRen, fontSmall, btnDelFr, "Del", false);
                } else {
                    drawFlipButton(botRen, fontSmall, btnFlipH, "Flip H", false);
                    drawFlipButton(botRen, fontSmall, btnFlipV, "Flip V", false);
                    const char* patNames[4] = { "Solid", "50%", "25%", "Stripe" };
                    std::ostringstream st;
                    st << TOOL_LABELS[(int)tool] << " " << (BRUSH_RADII[sizeIdx] * 2 + 1) << "px  |  "
                       << patNames[(int)curPat];
                    drawText(botRen, fontMed, st.str(), 184, 448, ink);
                    drawFlipButton(botRen, fontSmall, btnToAnim, "Animate ->", true, true, orange);
                }
            }

            SDL_RenderPresent(botRen);
        }

        SDL_Delay(12);
    }

    // Auto-save current work on clean exit so nothing is ever lost
    saveProjectFile(AUTOSAVE_PATH, proj);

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
