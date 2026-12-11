// ---------------------------------------------------------------------------
// QrDecode self-test
//
// Compiles QrDecode.cpp into a console program and feeds it synthetic captures
// rendered from reference matrices produced by an independent encoder (the
// `qrcode` package), so a decoder bug shows up as a failed payload rather than
// as "the button did nothing" during a manual smoke test.
//
// The reference matrices in qr_vectors.inc were generated once and are checked
// in. Regenerating them is a deliberate act, not part of the build:
//
//     node tests/generate-vectors.js ...   (see AGENTS.md)
//
// Every transform here - rotation, keystone, inversion, a logo over the middle -
// is applied to the rendered pixels, so what is exercised is the decoder's real
// path: finder search, homography, sampling, unmasking, Reed-Solomon, segments.
// ---------------------------------------------------------------------------

#include "../QrDecode.h"
#include "../QrTables.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ref {
#include "qr_vectors.inc"
}

namespace {

int gFailures = 0;
int gChecks = 0;

void Check(bool ok, const std::string& what, const std::string& detail = std::string()) {
    ++gChecks;
    if (ok) {
        std::printf("  [ ok ] %s\n", what.c_str());
        return;
    }
    ++gFailures;
    std::printf("  [FAIL] %s%s%s\n", what.c_str(), detail.empty() ? "" : "  -  ", detail.c_str());
}

// --- Images ----------------------------------------------------------------

struct Image {
    int w = 0;
    int h = 0;
    std::vector<unsigned char> px;  // BGRA

    Image() = default;
    Image(int width, int height, unsigned char level)
        : w(width), h(height), px((std::size_t)width * (std::size_t)height * 4u, level) {
        for (std::size_t i = 3; i < px.size(); i += 4) px[i] = 255;  // alpha
    }

    void Set(int x, int y, unsigned char level) {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        unsigned char* p = &px[((std::size_t)y * (std::size_t)w + (std::size_t)x) * 4u];
        p[0] = p[1] = p[2] = level;
    }

    unsigned char Get(int x, int y) const {
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x >= w) x = w - 1;
        if (y >= h) y = h - 1;
        return px[((std::size_t)y * (std::size_t)w + (std::size_t)x) * 4u + 1];
    }
};

const unsigned char kDark = 28;
const unsigned char kLight = 238;

// Renders a matrix (`size * size` characters, '1' = dark) at a given module
// size, with the quiet zone the standard asks for. `invert` gives the
// white-on-black variant.
Image Render(const char* rows, int size, int module, int quiet, bool invert) {
    const int span = (size + quiet * 2) * module;
    Image img(span, span, invert ? kDark : kLight);
    for (int my = 0; my < size; ++my) {
        for (int mx = 0; mx < size; ++mx) {
            const bool dark = rows[my * size + mx] == '1';
            const unsigned char level = (dark != invert) ? kDark : kLight;
            for (int py = 0; py < module; ++py) {
                for (int px = 0; px < module; ++px) {
                    img.Set((mx + quiet) * module + px, (my + quiet) * module + py, level);
                }
            }
        }
    }
    return img;
}

// Bilinear sample, used by every geometric transform below.
double Sample(const Image& src, double x, double y) {
    const int x0 = (int)std::floor(x);
    const int y0 = (int)std::floor(y);
    const double fx = x - x0;
    const double fy = y - y0;
    const double a = src.Get(x0, y0);
    const double b = src.Get(x0 + 1, y0);
    const double c = src.Get(x0, y0 + 1);
    const double d = src.Get(x0 + 1, y0 + 1);
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy;
}

// Rotates about the centre, widening the canvas so nothing is clipped. The
// background takes the level of whatever sits outside the symbol.
Image Rotate(const Image& src, double degrees, unsigned char background) {
    const double rad = degrees * 3.14159265358979323846 / 180.0;
    const double c = std::cos(rad);
    const double s = std::sin(rad);
    const int span = (int)std::ceil(std::sqrt((double)src.w * src.w + (double)src.h * src.h)) + 2;
    Image out(span, span, background);

    const double cx = src.w * 0.5;
    const double cy = src.h * 0.5;
    const double ox = span * 0.5;
    const double oy = span * 0.5;
    for (int y = 0; y < out.h; ++y) {
        for (int x = 0; x < out.w; ++x) {
            const double dx = x - ox;
            const double dy = y - oy;
            const double sx = cx + dx * c + dy * s;
            const double sy = cy - dx * s + dy * c;
            if (sx < 0.0 || sy < 0.0 || sx >= src.w - 1 || sy >= src.h - 1) continue;
            out.Set(x, y, (unsigned char)std::lround(Sample(src, sx, sy)));
        }
    }
    return out;
}

// A true projective keystone: the top edge is pulled in, so the symbol sits on
// a plane seen at an angle. This must be a homography rather than a per-row
// scaling - scaling x linearly with y is not a perspective transform, and a
// four-point solver cannot undo it, which is exactly the sort of thing this test
// exists to notice.
bool SolveHomography(const double su[4], const double sv[4],
                     const double dx[4], const double dy[4], double out[8]) {
    double a[8][9] = {};
    for (int i = 0; i < 4; ++i) {
        const double u = su[i], v = sv[i], x = dx[i], y = dy[i];
        a[2 * i][0] = u; a[2 * i][1] = v; a[2 * i][2] = 1.0;
        a[2 * i][6] = -x * u; a[2 * i][7] = -x * v; a[2 * i][8] = x;
        a[2 * i + 1][3] = u; a[2 * i + 1][4] = v; a[2 * i + 1][5] = 1.0;
        a[2 * i + 1][6] = -y * u; a[2 * i + 1][7] = -y * v; a[2 * i + 1][8] = y;
    }
    for (int col = 0; col < 8; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 8; ++r) {
            if (std::fabs(a[r][col]) > std::fabs(a[pivot][col])) pivot = r;
        }
        if (std::fabs(a[pivot][col]) < 1e-9) return false;
        if (pivot != col) {
            for (int c = col; c < 9; ++c) std::swap(a[col][c], a[pivot][c]);
        }
        const double inv = 1.0 / a[col][col];
        for (int c = col; c < 9; ++c) a[col][c] *= inv;
        for (int r = 0; r < 8; ++r) {
            if (r == col) continue;
            const double f = a[r][col];
            for (int c = col; c < 9; ++c) a[r][c] -= f * a[col][c];
        }
    }
    for (int i = 0; i < 8; ++i) out[i] = a[i][8];
    return true;
}

Image Keystone(const Image& src, double amount, unsigned char background) {
    Image out = src;
    const double inset = src.w * amount;
    const double su[4] = { 0.0, (double)src.w - 1.0, (double)src.w - 1.0, 0.0 };
    const double sv[4] = { 0.0, 0.0, (double)src.h - 1.0, (double)src.h - 1.0 };
    const double dx[4] = { inset, (double)src.w - 1.0 - inset, (double)src.w - 1.0, 0.0 };
    const double dy[4] = { 0.0, 0.0, (double)src.h - 1.0, (double)src.h - 1.0 };

    double h[8] = {};
    if (!SolveHomography(dx, dy, su, sv, h)) return out;  // output -> source

    for (int y = 0; y < out.h; ++y) {
        for (int x = 0; x < out.w; ++x) {
            const double den = h[6] * (double)x + h[7] * (double)y + 1.0;
            if (std::fabs(den) < 1e-9) {
                out.Set(x, y, background);
                continue;
            }
            const double u = (h[0] * x + h[1] * y + h[2]) / den;
            const double v = (h[3] * x + h[4] * y + h[5]) / den;
            if (u < 0.0 || v < 0.0 || u >= src.w - 1 || v >= src.h - 1) {
                out.Set(x, y, background);
                continue;
            }
            out.Set(x, y, (unsigned char)std::lround(Sample(src, u, v)));
        }
    }
    return out;
}

// A logo or sticker over the middle, the way real-world codes are printed. The
// error-correction level decides how much of this still reads.
Image OccludeCentre(const Image& src, double fraction, unsigned char level) {
    Image out = src;
    const int side = (int)(src.w * fraction);
    const int x0 = src.w / 2 - side / 2;
    const int y0 = src.h / 2 - side / 2;
    for (int y = y0; y < y0 + side; ++y) {
        for (int x = x0; x < x0 + side; ++x) out.Set(x, y, level);
    }
    return out;
}

bool Decode(const Image& img, std::string& payload) {
    return DecodeQrFromBgra(img.px.data(), img.w, img.h, payload);
}

std::string Show(const std::string& s) {
    if (s.size() <= 60) return s;
    return s.substr(0, 57) + "...";
}

void ExpectPayload(const Image& img, const char* expected, const std::string& what) {
    std::string got;
    if (!Decode(img, got)) {
        Check(false, what, "no QR code found");
        return;
    }
    if (got == expected) {
        Check(true, what);
        return;
    }
    Check(false, what, "payload mismatch: got \"" + Show(got) + "\" want \"" + Show(expected) + "\"");
}

void ExpectNoCode(const Image& img, const std::string& what) {
    std::string got;
    const bool decoded = Decode(img, got);
    Check(!decoded, what, decoded ? ("decoded \"" + Show(got) + "\"") : std::string());
}

// --- Table checks ----------------------------------------------------------

// Nayuki's closed form for the number of modules that carry data. The decoder
// uses it to derive a symbol's codeword count, so if it disagreed with the
// encoder the block maths would silently read the wrong number of codewords.
int RawDataModules(int ver) {
    int result = (16 * ver + 128) * ver + 64;
    if (ver >= 2) {
        const int numAlign = ver / 7 + 2;
        result -= (25 * numAlign - 10) * numAlign - 55;
        if (ver >= 7) result -= 36;
    }
    return result;
}

void CheckTables() {
    int mismatches = 0;
    for (int v = 0; v < 40; ++v) {
        for (int e = 0; e < 4; ++e) {
            if (kQrBlocks[v][e] != ref::kBlocks[v][e]) ++mismatches;
            if (kQrEcCodewords[v][e] != ref::kEcCodewords[v][e]) ++mismatches;
        }
    }
    Check(mismatches == 0, "block and EC tables match the encoder",
          mismatches ? std::to_string(mismatches) + " differing entries" : std::string());

    // The two tables plus the geometry have to describe the same symbol: the
    // codewords divide into blocks of one size plus one extra each, and every
    // level of a version totals the codeword count the geometry gives.
    int bad = 0;
    for (int v = 1; v <= 40; ++v) {
        const int total = RawDataModules(v) / 8;
        for (int e = 0; e < 4; ++e) {
            const int nb = kQrBlocks[v - 1][e];
            const int ecc = kQrEcCodewords[v - 1][e];
            const int data = total - nb * ecc;
            if (nb <= 0 || ecc <= 0 || data <= 0) { ++bad; continue; }
            const int shortLen = data / nb;
            if (shortLen * nb + (data % nb) != data || data % nb >= nb) ++bad;
        }
    }
    Check(bad == 0, "every version and level splits into whole blocks",
          bad ? std::to_string(bad) + " inconsistent entries" : std::string());
}

// --- Cases -----------------------------------------------------------------

void RunVectors() {
    for (const ref::QrVector& vec : ref::kQrVectors) {
        Image img = Render(vec.rows, vec.size, 4, 4, false);
        ExpectPayload(img, vec.payload, std::string("v") + std::to_string(vec.version) + "  " + vec.name);
    }
}

// Geometry cases are picked by name rather than by index: qr_vectors.inc is
// regenerated wholesale, and an index would then quietly point a case at a
// different symbol - or at none at all - without anything failing.
const ref::QrVector& VectorNamed(const char* name) {
    for (const ref::QrVector& v : ref::kQrVectors) {
        if (std::strcmp(v.name, name) == 0) return v;
    }
    static const ref::QrVector kMissing = { "missing", "", 1, 21, "" };
    Check(false, std::string("vector \"") + name + "\" is present in qr_vectors.inc");
    return kMissing;
}

void RunGeometry() {
    const ref::QrVector& v1 = VectorNamed("v1-M url");
    const ref::QrVector& v4 = VectorNamed("v4-M wifi");
    const ref::QrVector& v5 = VectorNamed("v4-Q utf8");
    const ref::QrVector& v6 = VectorNamed("v6-H url");

    {
        Image img = Render(v1.rows, v1.size, 2, 4, false);
        ExpectPayload(img, v1.payload, "v1 at 2 px per module");
    }
    {
        Image img = Render(v4.rows, v4.size, 4, 4, true);
        ExpectPayload(img, v4.payload, "v4 white on black");
    }
    {
        Image img = Rotate(Render(v1.rows, v1.size, 4, 4, false), 15.0, kLight);
        ExpectPayload(img, v1.payload, "v1 rotated 15 degrees");
    }
    {
        Image img = Rotate(Render(v5.rows, v5.size, 4, 4, true), 30.0, kDark);
        ExpectPayload(img, v5.payload, "v4 inverted and rotated 30 degrees");
    }
    {
        Image img = Keystone(Render(v6.rows, v6.size, 4, 4, false), 0.10, kLight);
        ExpectPayload(img, v6.payload, "v6 keystoned");
    }
    {
        Image img = OccludeCentre(Render(v6.rows, v6.size, 5, 4, false), 0.10, kLight);
        ExpectPayload(img, v6.payload, "v6 with a logo over the middle");
    }
    {
        Image img = OccludeCentre(Rotate(Render(v4.rows, v4.size, 5, 4, false), 8.0, kLight), 0.08, kLight);
        ExpectPayload(img, v4.payload, "v4 with a logo, slightly rotated");
    }
}

void RunNegatives() {
    ExpectNoCode(Image(400, 300, kLight), "blank page");
    ExpectNoCode(Image(400, 300, 128), "flat grey");

    {
        Image img(400, 300, kLight);
        unsigned int seed = 12345u;
        for (int y = 0; y < img.h; ++y) {
            for (int x = 0; x < img.w; ++x) {
                seed = seed * 1664525u + 1013904223u;
                img.Set(x, y, (seed >> 24) < 128 ? kDark : kLight);
            }
        }
        ExpectNoCode(img, "white noise");
    }

    {
        // Text-like rows: a page of small black bars. Dense enough to produce
        // plenty of dark runs, none of them a finder pattern.
        Image img(600, 800, kLight);
        for (int line = 0; line < 60; ++line) {
            const int y0 = 20 + line * 12;
            int x = 16;
            while (x < img.w - 40) {
                const int len = 6 + ((line * 7 + x * 3) % 34);
                const int h = 7;
                for (int yy = 0; yy < h; ++yy)
                    for (int xx = 0; xx < len; ++xx) img.Set(x + xx, y0 + yy, kDark);
                x += len + 7;
            }
        }
        ExpectNoCode(img, "a page of text");
    }

    {
        // A random module grid with real 1:1:3:1:1 finder patterns painted in
        // the three corners: everything a QR has except valid format bits and
        // error correction. This is the case that must not be reported, since
        // it is exactly what a half-recognised symbol looks like.
        const int size = 21;
        const int module = 6;
        const int quiet = 4;
        Image img((size + quiet * 2) * module, (size + quiet * 2) * module, kLight);
        unsigned int seed = 987654321u;
        for (int my = 0; my < size; ++my) {
            for (int mx = 0; mx < size; ++mx) {
                seed = seed * 1664525u + 1013904223u;
                if ((seed >> 20) & 1) {
                    for (int py = 0; py < module; ++py)
                        for (int px = 0; px < module; ++px)
                            img.Set((mx + quiet) * module + px, (my + quiet) * module + py, kDark);
                }
            }
        }
        const int corners[3][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 } };
        for (const auto& corner : corners) {
            const int cx = corner[0] ? (size - 7) : 0;
            const int cy = corner[1] ? (size - 7) : 0;
            for (int my = 0; my < 7; ++my) {
                for (int mx = 0; mx < 7; ++mx) {
                    const bool ring = my == 0 || my == 6 || mx == 0 || mx == 6;
                    const bool core = my >= 2 && my <= 4 && mx >= 2 && mx <= 4;
                    if (!ring && !core) continue;
                    for (int py = 0; py < module; ++py)
                        for (int px = 0; px < module; ++px)
                            img.Set((cx + mx + quiet) * module + px, (cy + my + quiet) * module + py, kDark);
                }
            }
        }
        ExpectNoCode(img, "finder patterns but no valid payload");
    }
}

}  // namespace

int main() {
    std::printf("QrDecode self-test\n\n");

    std::printf("tables\n");
    CheckTables();

    std::printf("\nreference matrices\n");
    RunVectors();

    std::printf("\ngeometry and damage\n");
    RunGeometry();

    std::printf("\nnegatives\n");
    RunNegatives();

    std::printf("\n%d checks, %d failed\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
