#include "QrDecode.h"
#include "QrTables.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// QR code reading, from a screenshot rather than a camera
//
// Windows has no image-in, text-out QR API: the barcode support it ships is
// bound to a camera device (Windows.Devices.PointOfService), and the Snipping
// Tool's own QR detection is code inside that app. So this file implements the
// reader, and the shape of the problem is unusually kind: a capture is flat,
// sharp, high contrast and usually upright, with none of the blur, lighting or
// lens distortion a phone camera fights. Everything expensive about a camera
// decoder is therefore skippable.
//
// The one thing that is not skippable is validation. A wrong grid samples a
// plausible-looking matrix out of an ordinary screenshot, and returning its
// garbage as "the QR payload" would replace a good OCR result with nonsense.
// So a decode is only reported when the format bits sit within Hamming distance
// of a real codeword, the version information agrees with the grid, and every
// block passes Reed-Solomon. Anything else returns false and the caller treats
// the capture as text, exactly as before.
//
// Like WebPEncode.cpp this file knows nothing about PepperSnap: pixels in, a
// UTF-8 string out, no window, no settings, no globals. That is what lets
// tests/run-selftest.ps1 check it against matrices produced by an independent
// encoder.
// ---------------------------------------------------------------------------

namespace {

// Format information carries the error-correction level as two bits, and the
// numbering is deliberately odd: L=01, M=00, Q=11, H=10. Indexed by our level
// number (L, M, Q, H).
const int kFormatEcBits[4] = { 1, 0, 3, 2 };

// --- Geometry --------------------------------------------------------------

// Function modules that carry no data: finders with separators, timing,
// alignment, format and version areas, and the always-dark module. Nayuki's
// formula, which is the closed form of the standard's table.
int NumRawDataModules(int ver) {
    int result = (16 * ver + 128) * ver + 64;
    if (ver >= 2) {
        const int numAlign = ver / 7 + 2;
        result -= (25 * numAlign - 10) * numAlign - 55;
        if (ver >= 7) result -= 36;
    }
    return result;
}

int TotalCodewords(int ver) { return NumRawDataModules(ver) / 8; }

// Alignment pattern centres along each axis, in modules, smallest first. The
// construction is Nayuki's: 6 at the near edge, then step back from the far
// edge. The order matters, because BuildFunctionMask skips the three places a
// finder already sits by index, and those are the low and high ends of this
// list.
std::vector<int> AlignPositions(int ver) {
    if (ver == 1) return std::vector<int>();
    const int numAlign = ver / 7 + 2;
    const int size = 17 + 4 * ver;
    const int step = (ver == 32) ? 26 : ((ver * 4 + numAlign * 2 + 1) / (numAlign * 2 - 2)) * 2;
    std::vector<int> pos((std::size_t)numAlign, 0);
    pos[0] = 6;
    for (int i = numAlign - 1, p = size - 7; i >= 1; --i, p -= step) pos[(std::size_t)i] = p;
    return pos;
}

struct Homography {
    double h[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    bool valid = false;

    void Map(double u, double v, double& x, double& y) const {
        const double den = h[6] * u + h[7] * v + 1.0;
        if (std::fabs(den) < 1e-9) { x = y = -1e9; return; }
        x = (h[0] * u + h[1] * v + h[2]) / den;
        y = (h[3] * u + h[4] * v + h[5]) / den;
    }
};

// Four point correspondences, solved by Gaussian elimination on the 8 unknowns
// of the projective map. Written out rather than pulled from a library because
// it is thirty lines and the project carries no dependencies.
bool SolveHomography(const double su[4], const double sv[4],
                     const double dx[4], const double dy[4], Homography& out) {
    double a[8][9] = {};
    for (int i = 0; i < 4; ++i) {
        const double u = su[i], v = sv[i], x = dx[i], y = dy[i];
        double* r0 = a[2 * i];
        r0[0] = u; r0[1] = v; r0[2] = 1.0; r0[6] = -x * u; r0[7] = -x * v; r0[8] = x;
        double* r1 = a[2 * i + 1];
        r1[3] = u; r1[4] = v; r1[5] = 1.0; r1[6] = -y * u; r1[7] = -y * v; r1[8] = y;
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
            if (f == 0.0) continue;
            for (int c = col; c < 9; ++c) a[r][c] -= f * a[col][c];
        }
    }
    for (int i = 0; i < 8; ++i) out.h[i] = a[i][8];
    out.h[8] = 1.0;
    out.valid = true;
    return true;
}

// --- Binary image ----------------------------------------------------------

struct BitImage {
    int w = 0, h = 0;
    std::vector<unsigned char> bits;  // 1 = dark

    unsigned char At(int x, int y) const {
        if (x < 0 || y < 0 || x >= w || y >= h) return 0;
        return bits[(std::size_t)y * (std::size_t)w + (std::size_t)x];
    }
};

// Otsu's method: the threshold that maximises the variance between the two
// classes. A screenshot is usually two-tone - the code and its background - so
// this is close to exact, and the Reed-Solomon check catches the cases where it
// is not.
int OtsuThreshold(const int hist[256], int total) {
    double sum = 0.0;
    for (int i = 0; i < 256; ++i) sum += (double)i * hist[i];
    double sumB = 0.0;
    int wB = 0;
    double best = -1.0;
    int threshold = 128;
    for (int t = 0; t < 256; ++t) {
        wB += hist[t];
        if (wB == 0) continue;
        const int wF = total - wB;
        if (wF == 0) break;
        sumB += (double)t * hist[t];
        const double mB = sumB / wB;
        const double mF = (sum - sumB) / wF;
        const double between = (double)wB * (double)wF * (mB - mF) * (mB - mF);
        if (between > best) { best = between; threshold = t; }
    }
    return threshold;
}

BitImage Binarise(const unsigned char* bgra, int w, int h, bool invert) {
    BitImage img;
    img.w = w;
    img.h = h;
    img.bits.assign((std::size_t)w * (std::size_t)h, 0);

    int hist[256] = {};
    std::vector<unsigned char> lum((std::size_t)w * (std::size_t)h);
    for (int y = 0; y < h; ++y) {
        const unsigned char* row = bgra + (std::size_t)y * (std::size_t)w * 4u;
        for (int x = 0; x < w; ++x) {
            const int b = row[x * 4 + 0];
            const int g = row[x * 4 + 1];
            const int r = row[x * 4 + 2];
            const int v = (r * 77 + g * 151 + b * 28) >> 8;
            lum[(std::size_t)y * (std::size_t)w + (std::size_t)x] = (unsigned char)v;
            ++hist[v];
        }
    }
    const int threshold = OtsuThreshold(hist, w * h);
    for (std::size_t i = 0; i < lum.size(); ++i) {
        const unsigned char dark = lum[i] <= (unsigned char)threshold ? 1 : 0;
        img.bits[i] = invert ? (unsigned char)(dark ^ 1) : dark;
    }
    return img;
}

// --- Finder patterns -------------------------------------------------------

struct Finder {
    double x = 0.0;
    double y = 0.0;
    double module = 0.0;
    int hits = 0;
    // Filled only when the candidate list has to be ranked: how well the outline
    // reads, how well the full 7x7 shape reads at the refined angle, and that
    // angle as a unit vector and a chord-corrected module.
    int quality = 0;
    int shape = 0;
    double axisX = 1.0;
    double axisY = 0.0;
    double shapeModule = 0.0;
};

// 1:1:3:1:1, with the tolerance a screenshot can afford. This holds at any
// rotation, because the finder is three nested centred squares: a line through
// the centre crosses them in the same proportion whatever its angle.
//
// The 10 px floor is a module floor of about 1.4 px, and it is what keeps a
// dense capture from flooding the candidate list: a seven-pixel-wide match is
// far more often noise in a busy screenshot than the corner of a code, and a
// code that small is not readable at the other end either. Without it a 4K page
// of text took seconds just to find candidates.
bool RunsMatch(const int runs[5]) {
    const int total = runs[0] + runs[1] + runs[2] + runs[3] + runs[4];
    if (total < 10) return false;
    const double unit = total / 7.0;
    const double want[5] = { unit, unit, unit * 3.0, unit, unit };
    for (int i = 0; i < 5; ++i) {
        const double tol = want[i] * 0.55 + 0.75;
        if (std::fabs((double)runs[i] - want[i]) > tol) return false;
    }
    return true;
}

// Walks a column through the candidate centre and re-checks the ratio there,
// which is what rejects the many places a single row scan matches by accident.
//
// Every walk is bounded by `limit`, which is derived from the module the
// horizontal match just measured: a finder is seven modules tall, so a run that
// keeps going is not part of one. Without the bound, a capture with a large dark
// area - the background of an inverted code is one - makes each candidate walk
// the whole height of the image, and a 4K screenshot went from milliseconds to
// seconds in the inverted pass alone.
bool CrossCheckVertical(const BitImage& img, int cx, int cy, int limit,
                        double& centreY, double& module) {
    if (!img.At(cx, cy)) return false;

    auto run = [&](int y, int dy, int want) {
        int n = 0;
        while (n <= limit && y >= 0 && y < img.h && (img.At(cx, y) ? 1 : 0) == want) {
            ++n;
            y += dy;
        }
        return n;
    };

    const int up = run(cy, -1, 1);
    int y = cy - up;
    const int l1 = run(y, -1, 0);
    y -= l1;
    const int d1 = run(y, -1, 1);

    const int down = run(cy + 1, 1, 1);
    y = cy + 1 + down;
    const int l2 = run(y, 1, 0);
    y += l2;
    const int d2 = run(y, 1, 1);

    if (up > limit || down > limit || l1 > limit || l2 > limit || d1 > limit || d2 > limit) return false;
    if (!d1 || !l1 || !l2 || !d2) return false;
    const int runs[5] = { d1, l1, up + down, l2, d2 };
    if (!RunsMatch(runs)) return false;

    centreY = (double)(cy - up + 1) + (double)(up + down) * 0.5;
    module = (double)(d1 + l1 + up + down + l2 + d2) / 7.0;
    return true;
}

// Candidates are collected into a uniform grid, not into a list. A dense
// capture matches the 1:1:3:1:1 window hundreds of thousands of times - a 4K
// page of regular text did - and a linear search per match is what made finding
// them take seconds. A list trimmed to a fixed size is no better: it drops the
// candidates that have only just appeared, so a real finder is cut at three hits
// and re-created before it can accumulate the twenty that would rank it.
//
// The grid is a plain array over the image, so a lookup is a handful of index
// reads rather than a hash. A candidate is registered in the cell of its first
// match and left there; its centre moves by about a pixel as later rows agree
// with it, which the search radius below absorbs.
struct FinderCollector {
    static const int kCell = 8;
    int cols = 0;
    int rows = 0;
    std::vector<int> head;        // cell -> index into `finders`, or -1
    std::vector<Finder> finders;

    void Reset(int width, int height) {
        cols = width / kCell + 3;
        rows = height / kCell + 3;
        head.assign((std::size_t)cols * (std::size_t)rows, -1);
        finders.clear();
    }

    void Add(double x, double y, double module) {
        if (x < 0.0 || y < 0.0) return;
        const int cx = (int)x / kCell;
        const int cy = (int)y / kCell;
        // A match within the merge radius must be found even when the candidate
        // sits at a cell corner, so the reach covers the radius plus one cell.
        const int reach = std::max(1, (int)std::ceil(module * 2.5 / (double)kCell) + 1);
        int hit = -1;
        for (int dy = -reach; dy <= reach && hit < 0; ++dy) {
            const int iy = cy + dy;
            if (iy < 0 || iy >= rows) continue;
            for (int dx = -reach; dx <= reach && hit < 0; ++dx) {
                const int ix = cx + dx;
                if (ix < 0 || ix >= cols) continue;
                const int idx = head[(std::size_t)iy * (std::size_t)cols + (std::size_t)ix];
                if (idx < 0) continue;
                const Finder& f = finders[(std::size_t)idx];
                const double radius = std::max(f.module, module) * 2.5;
                if (std::fabs(f.x - x) <= radius && std::fabs(f.y - y) <= radius) hit = idx;
            }
        }
        if (hit >= 0) {
            Finder& f = finders[(std::size_t)hit];
            const double n = (double)(f.hits + 1);
            f.x = (f.x * f.hits + x) / n;
            f.y = (f.y * f.hits + y) / n;
            f.module = (f.module * f.hits + module) / n;
            ++f.hits;
            return;
        }
        Finder f;
        f.x = x;
        f.y = y;
        f.module = module;
        f.hits = 1;
        head[(std::size_t)cy * (std::size_t)cols + (std::size_t)cx] = (int)finders.size();
        finders.push_back(f);
    }

    std::vector<Finder> Take() { return std::move(finders); }
};

// How well the 7x7 finder shape fits a candidate centre, measured along the
// symbol's own axes rather than the image's: `ex` and `ey` are unit vectors down
// and across the symbol, which is what a rotated capture needs. The run ratios
// have already matched twice by this point, but a dense data region can produce
// those by accident, and a wrong candidate costs a whole sampling attempt in
// every triple it appears in.
int OrientedFinderScore(const BitImage& img, const Finder& f,
                        double exx, double exy, double eyx, double eyy, double module) {
    int score = 0;
    for (int j = -3; j <= 3; ++j) {
        for (int i = -3; i <= 3; ++i) {
            const int ring = std::max(std::abs(i), std::abs(j));
            const int want = (ring == 3 || ring <= 1) ? 1 : 0;  // dark, white, dark
            const double dx = (double)i * module;
            const double dy = (double)j * module;
            const int x = (int)std::lround(f.x + dx * exx + dy * eyx);
            const int y = (int)std::lround(f.y + dx * exy + dy * eyy);
            if (img.At(x, y) == want) ++score;
        }
    }
    return score;
}

// The finder's outline read along a candidate angle: eight samples on the dark
// border at three modules and eight on the light ring at two, both in the frame
// the symbol would be turned to. Sixteen samples against the full shape's
// forty-nine, and enough on its own to tell a real finder from a texture: on a
// 4K page of regular text, whose thirty-two thousand candidates all scored the
// same, the true finders of two embedded codes scored 15 and 16 out of 16 and
// only six of the thirty-two thousand reached 15.
//
// `module` is passed in rather than taken from the finder because the run scan
// can only measure the symbol's module along the image's own axes: a finder
// turned by an angle has its chords longer by 1/cos, so at zero degrees the
// measurement is the module and at forty-five it is 1.4 times that.
int OutlineScoreAt(const BitImage& img, const Finder& f, double c, double s, double module) {
    static const int kDark[8][2] = { {3,0}, {-3,0}, {0,3}, {0,-3}, {3,3}, {3,-3}, {-3,3}, {-3,-3} };
    static const int kLight[8][2] = { {2,0}, {-2,0}, {0,2}, {0,-2}, {2,2}, {2,-2}, {-2,2}, {-2,-2} };
    int score = 0;
    for (int i = 0; i < 8; ++i) {
        const int x = (int)std::lround(f.x + ((double)kDark[i][0] * c - (double)kDark[i][1] * s) * module);
        const int y = (int)std::lround(f.y + ((double)kDark[i][0] * s + (double)kDark[i][1] * c) * module);
        if (img.At(x, y)) ++score;

        const int x2 = (int)std::lround(f.x + ((double)kLight[i][0] * c - (double)kLight[i][1] * s) * module);
        const int y2 = (int)std::lround(f.y + ((double)kLight[i][0] * s + (double)kLight[i][1] * c) * module);
        if (!img.At(x2, y2)) ++score;
    }
    return score;
}

// The eight angles the outline is tried at, as cos/sin pairs: eleven-and-a-
// quarter degree steps, which leave at most 5.6 degrees of error - a fifth of a
// module at the outermost sample. Built once rather than per candidate, because
// a busy capture offers tens of thousands of candidates.
struct AngleTable {
    double c[8];
    double s[8];
    AngleTable() {
        for (int i = 0; i < 8; ++i) {
            const double rad = (double)i * 11.25 * 3.14159265358979323846 / 180.0;
            c[i] = std::cos(rad);
            s[i] = std::sin(rad);
        }
    }
};
const AngleTable& Angles() {
    static const AngleTable table;
    return table;
}

// The outline at the best of eight angles, since a capture can have the symbol
// turned to anything, and the module is scaled by the cosine of the angle tried
// because a chord through a turned finder is longer than its module. The angle
// it settled on is kept because the full shape below refines it.
int BestOutlineScore(const BitImage& img, Finder& f) {
    const AngleTable& angles = Angles();
    int best = -1;
    double bestC = 1.0, bestS = 0.0;
    for (int step = 0; step < 8; ++step) {
        const double c = angles.c[step];
        const double s = angles.s[step];
        const double module = f.module * c;
        const int score = OutlineScoreAt(img, f, c, s, module);
        if (score > best) { best = score; bestC = c; bestS = s; }
    }
    f.axisX = bestC;
    f.axisY = bestS;
    return best;
}

// The full 7x7 shape, with the angle refined either side of the one the outline
// settled on: the coarse pass can be eleven degrees out, and a finder read eleven
// degrees off loses points it does not deserve to lose. Forty-nine samples is the
// measure that separates one good candidate from another - a true finder reads
// all of them, a patch of texture that happens to outline like one does not.
int BestFinderScore(const BitImage& img, Finder& f) {
    int best = -1;
    for (int step = -2; step <= 2; ++step) {
        const double rad = std::atan2(f.axisY, f.axisX) + (double)step * 5.625 * 3.14159265358979323846 / 180.0;
        const double c = std::cos(rad);
        const double s = std::sin(rad);
        const double module = f.module * c;
        const int score = OrientedFinderScore(img, f, c, s, -s, c, module);
        if (score > best) { best = score; f.shapeModule = module; }
    }
    return best;
}

// Ranks the candidates and keeps the strongest few dozen.
//
// How many rows agreed with a candidate is a good ranking in a clean capture,
// where the symbol's own three finders are the only ones worth anything. In a
// dense one it is not: a 4K page of regular text produced thirty thousand
// candidates all with the same hit count, and a code's own finders - real, but
// only seven modules tall - came out below the cut. So the shape decides, in two
// passes because it is what costs: the outline cuts the list to a few dozen, and
// the full shape orders those.
void RankFinders(const BitImage& img, std::vector<Finder>& found, std::size_t keep) {
    auto byQuality = [](const Finder& a, const Finder& b) {
        if (a.quality != b.quality) return a.quality > b.quality;
        if (a.shape != b.shape) return a.shape > b.shape;
        return a.hits > b.hits;
    };

    if (found.size() > keep) {
        for (Finder& f : found) f.quality = BestOutlineScore(img, f);
        std::sort(found.begin(), found.end(), byQuality);
        if (found.size() > 64) found.resize(64);

        for (Finder& f : found) f.shape = BestFinderScore(img, f);
    }
    std::sort(found.begin(), found.end(), byQuality);
    if (found.size() > keep) found.resize(keep);
}

// Row scan: run-length encode each row and look for a dark 1:1:3:1:1 window.
// The vertical re-check turns each hit into a candidate centre, and duplicates
// from the rows either side of the same finder are merged into one cluster.
std::vector<Finder> FindFinders(const BitImage& img) {
    FinderCollector collector;
    collector.Reset(img.w, img.h);
    std::vector<int> runStart;
    std::vector<int> runLen;
    std::vector<int> runColour;

    for (int y = 0; y < img.h; ++y) {
        runStart.clear();
        runLen.clear();
        runColour.clear();
        int cur = img.At(0, y) ? 1 : 0;
        int start = 0;
        for (int x = 1; x <= img.w; ++x) {
            const int c = (x < img.w) ? (img.At(x, y) ? 1 : 0) : -1;
            if (c != cur) {
                runStart.push_back(start);
                runLen.push_back(x - start);
                runColour.push_back(cur);
                start = x;
                cur = c;
            }
        }
        const int n = (int)runLen.size();
        for (int i = 0; i + 4 < n; ++i) {
            if (runColour[i] != 1) continue;
            const int runs[5] = { runLen[i], runLen[i + 1], runLen[i + 2], runLen[i + 3], runLen[i + 4] };
            if (!RunsMatch(runs)) continue;

            const int cx = runStart[i + 2] + runLen[i + 2] / 2;
            const double hmodule = (double)(runs[0] + runs[1] + runs[2] + runs[3] + runs[4]) / 7.0;
            const int limit = (int)std::ceil(hmodule * 8.0) + 2;
            double cy = 0.0, vmodule = 0.0;
            if (!CrossCheckVertical(img, cx, y, limit, cy, vmodule)) continue;

            const double centreX = (double)runStart[i + 2] + (double)runLen[i + 2] * 0.5;
            collector.Add(centreX, cy, (vmodule + hmodule) * 0.5);
        }
    }

    std::vector<Finder> found = collector.Take();
    RankFinders(img, found, 24);
    return found;
}

// Identifies the three finders as top-left, top-right and bottom-left. The
// corner opposite the longest side is the top-left one - the longest side is
// the symbol's diagonal, so the point it does not touch is the right angle -
// and the cross product puts the other two in the orientation a QR symbol has.
bool OrderFinders(const Finder& a, const Finder& b, const Finder& c,
                  Finder& tl, Finder& tr, Finder& bl) {
    const double dab = std::hypot(a.x - b.x, a.y - b.y);
    const double dbc = std::hypot(b.x - c.x, b.y - c.y);
    const double dca = std::hypot(c.x - a.x, c.y - a.y);

    const Finder* corner = &b;   // the one not on side c-a
    const Finder* e1 = &a;
    const Finder* e2 = &c;
    double hyp = dca;
    if (dab >= dbc && dab >= dca) { corner = &c; e1 = &a; e2 = &b; hyp = dab; }
    else if (dbc >= dab && dbc >= dca) { corner = &a; e1 = &b; e2 = &c; hyp = dbc; }

    const double leg1 = std::hypot(corner->x - e1->x, corner->y - e1->y);
    const double leg2 = std::hypot(corner->x - e2->x, corner->y - e2->y);
    if (leg1 < 7.0 || leg2 < 7.0) return false;
    // A QR symbol is square, so the two legs are equal and the hypotenuse is
    // their diagonal. Loose bounds: perspective moves all three a little.
    if (std::fabs(leg1 - leg2) > std::max(leg1, leg2) * 0.25) return false;
    if (std::fabs(hyp - std::sqrt(leg1 * leg1 + leg2 * leg2)) > hyp * 0.25) return false;

    tl = *corner;
    const double cross = (e1->x - corner->x) * (e2->y - corner->y) - (e1->y - corner->y) * (e2->x - corner->x);
    if (cross > 0.0) { tr = *e1; bl = *e2; }
    else { tr = *e2; bl = *e1; }
    return true;
}

// --- Sampling --------------------------------------------------------------

int SampleModule(const BitImage& img, const Homography& h, double u, double v) {
    static const double kOffsets[5][2] = {
        { 0.0, 0.0 }, { -0.28, 0.0 }, { 0.28, 0.0 }, { 0.0, -0.28 }, { 0.0, 0.28 }
    };
    int dark = 0;
    for (int i = 0; i < 5; ++i) {
        double x = 0.0, y = 0.0;
        h.Map(u + kOffsets[i][0], v + kOffsets[i][1], x, y);
        if (x < 0.0 || y < 0.0) continue;
        if (img.At((int)std::lround(x), (int)std::lround(y))) ++dark;
    }
    return dark >= 3 ? 1 : 0;
}

void SampleGrid(const BitImage& img, const Homography& h, int dim, std::vector<unsigned char>& grid) {
    grid.assign((std::size_t)dim * (std::size_t)dim, 0);
    for (int r = 0; r < dim; ++r) {
        for (int c = 0; c < dim; ++c) {
            grid[(std::size_t)r * (std::size_t)dim + (std::size_t)c] =
                (unsigned char)SampleModule(img, h, (double)c + 0.5, (double)r + 0.5);
        }
    }
}

// The alignment pattern at the bottom-right is what makes a warped symbol
// readable: three finders give an affine map, and the fourth point turns it
// projective. Searched for rather than assumed, because the affine guess can be
// several modules out on a photograph of a screen.
//
// Two passes: a whole-module lattice over the area the affine guess could be
// wrong by, then a third-module refinement around the winner. The width is what
// makes it robust, and scanning that width at the fine step would cost nine
// times as much for an answer that lands within a third of a module either way.
bool FindAlignmentCentre(const BitImage& img, const Finder& tl, const Finder& tr, const Finder& bl,
                         int dim, double& outX, double& outY) {
    const double span = (double)(dim - 7);
    const double e1x = (tr.x - tl.x) / span, e1y = (tr.y - tl.y) / span;
    const double e2x = (bl.x - tl.x) / span, e2y = (bl.y - tl.y) / span;

    const double steps = (double)dim - 10.0;  // from module 3.5 to module dim-6.5
    const double px = tl.x + e1x * steps + e2x * steps;
    const double py = tl.y + e1y * steps + e2y * steps;

    auto scoreAt = [&](double cx, double cy) {
        int score = 0;
        for (int j = -2; j <= 2; ++j) {
            for (int i = -2; i <= 2; ++i) {
                const int want = (std::max(std::abs(i), std::abs(j)) != 1) ? 1 : 0;
                const int sx = (int)std::lround(cx + e1x * i + e2x * j);
                const int sy = (int)std::lround(cy + e1y * i + e2y * j);
                if (img.At(sx, sy) == want) ++score;
            }
        }
        return score;
    };

    // The affine guess can be several modules out at the far corner, and how far
    // depends on the perspective, not on anything the three finders measure: a
    // 10% keystone puts it about 4.5 modules off, which a +-4 module window
    // only just fails to reach. Six is the practical ceiling - a stronger warp
    // than that is past what five-sample-per-module reading tolerates anyway -
    // and the coarse-to-fine pair below keeps the wider net cheap.
    int best = -1;
    double bestX = px, bestY = py;
    for (int sy = -12; sy <= 12; ++sy) {
        for (int sx = -12; sx <= 12; ++sx) {
            const double cx = px + e1x * (sx * 0.5) + e2x * (sy * 0.5);
            const double cy = py + e1y * (sx * 0.5) + e2y * (sy * 0.5);
            const int score = scoreAt(cx, cy);
            if (score > best) { best = score; bestX = cx; bestY = cy; }
        }
    }

    const double coarseX = bestX, coarseY = bestY;
    for (int sy = -2; sy <= 2; ++sy) {
        for (int sx = -2; sx <= 2; ++sx) {
            const double cx = coarseX + e1x * (sx * 0.25) + e2x * (sy * 0.25);
            const double cy = coarseY + e1y * (sx * 0.25) + e2y * (sy * 0.25);
            const int score = scoreAt(cx, cy);
            if (score > best) { best = score; bestX = cx; bestY = cy; }
        }
    }

    if (best < 20) return false;
    outX = bestX;
    outY = bestY;
    return true;
}

// --- Symbol reading --------------------------------------------------------

void BuildFunctionMask(int ver, int dim, std::vector<unsigned char>& func) {
    func.assign((std::size_t)dim * (std::size_t)dim, 0);
    auto mark = [&](int x, int y) {
        if (x >= 0 && y >= 0 && x < dim && y < dim) func[(std::size_t)y * (std::size_t)dim + (std::size_t)x] = 1;
    };

    for (int i = 0; i < dim; ++i) { mark(6, i); mark(i, 6); }

    auto finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy)
            for (int dx = -4; dx <= 4; ++dx) mark(cx + dx, cy + dy);
    };
    finder(3, 3);
    finder(dim - 4, 3);
    finder(3, dim - 4);

    const std::vector<int> pos = AlignPositions(ver);
    const int n = (int)pos.size();
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) {
            if ((i == 0 && j == 0) || (i == 0 && j == n - 1) || (i == n - 1 && j == 0)) continue;
            for (int dy = -2; dy <= 2; ++dy)
                for (int dx = -2; dx <= 2; ++dx) mark(pos[i] + dx, pos[j] + dy);
        }
    }

    // Format information, both copies.
    for (int i = 0; i <= 5; ++i) mark(8, i);
    mark(8, 7);
    mark(8, 8);
    mark(7, 8);
    for (int i = 9; i < 15; ++i) mark(14 - i, 8);
    for (int i = 0; i < 8; ++i) mark(dim - 1 - i, 8);
    for (int i = 8; i < 15; ++i) mark(8, dim - 15 + i);
    mark(8, dim - 8);  // always dark

    if (ver >= 7) {
        for (int i = 0; i < 18; ++i) {
            const int a = dim - 11 + i % 3;
            const int b = i / 3;
            mark(a, b);
            mark(b, a);
        }
    }
}

// The format information's two copies, read through a caller-supplied
// "module (x, y) -> bit" lookup, so where those 31 modules are is stated once.
template <typename AtBit>
int ReadFormatBitsWith(const AtBit& at, int dim, bool second) {
    int bits = 0;
    if (!second) {
        for (int i = 0; i <= 5; ++i) bits |= at(8, i) << i;
        bits |= at(8, 7) << 6;
        bits |= at(8, 8) << 7;
        bits |= at(7, 8) << 8;
        for (int i = 9; i < 15; ++i) bits |= at(14 - i, 8) << i;
    } else {
        for (int i = 0; i < 8; ++i) bits |= at(dim - 1 - i, 8) << i;
        for (int i = 8; i < 15; ++i) bits |= at(8, dim - 15 + i) << i;
    }
    return bits;
}

int PopCount(int v) {
    int n = 0;
    while (v) { n += v & 1; v >>= 1; }
    return n;
}

int FormatCodeword(int ecBits, int mask) {
    const int data = (ecBits << 3) | mask;
    int rem = data;
    for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    return ((data << 10) | rem) ^ 0x5412;
}

// Format information read straight from the image through a candidate grid, with
// no grid sampling. Trying a candidate is expensive - five samples per module,
// up to 31,000 of them - and a grid that cannot even carry a readable format
// codeword is not a QR symbol. The same 31 modules are read from the sampled grid
// afterwards, so a candidate that passes here cannot disagree with them.
int FormatBitsFromImage(const BitImage& img, const Homography& h, int dim, bool second) {
    return ReadFormatBitsWith(
        [&](int x, int y) { return SampleModule(img, h, (double)x + 0.5, (double)y + 0.5); },
        dim, second);
}

// Nearest real format codeword across both copies. Up to a few damaged modules
// are accepted, so a scratch or a smudge cannot invent an EC level; anything
// beyond that is a wrong grid rather than damage.
int BestFormatMatch(int copy1, int copy2, int& ecOut, int& maskOut) {
    int bestDist = 999;
    ecOut = -1;
    maskOut = -1;
    for (int level = 0; level < 4; ++level) {
        for (int mask = 0; mask < 8; ++mask) {
            const int want = FormatCodeword(kFormatEcBits[level], mask);
            const int dist = PopCount(copy1 ^ want) + PopCount(copy2 ^ want);
            if (dist < bestDist) { bestDist = dist; ecOut = level; maskOut = mask; }
        }
    }
    return bestDist;
}

// Both copies carry the same 15 bits, so a candidate grid with two independent
// reads has 30 chances to look right; 6 is comfortably inside what damage
// tolerance needs and well outside what a wrong grid reaches.
const int kMaxFormatDistance = 6;

int VersionCodeword(int ver) {
    int rem = ver;
    for (int i = 0; i < 12; ++i) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    return (ver << 12) | rem;
}

// Reads both copies of the version information and accepts only a nearby real
// codeword for the version the grid size already implies - a mismatch means the
// grid is wrong, not that the symbol is a different size.
bool VersionAgrees(const std::vector<unsigned char>& m, int dim, int ver) {
    if (ver < 7) return true;
    int bits1 = 0, bits2 = 0;
    for (int i = 0; i < 18; ++i) {
        const int a = dim - 11 + i % 3;
        const int b = i / 3;
        bits1 |= (int)m[(std::size_t)b * (std::size_t)dim + (std::size_t)a] << i;
        bits2 |= (int)m[(std::size_t)a * (std::size_t)dim + (std::size_t)b] << i;
    }
    const int want = VersionCodeword(ver);
    return PopCount(bits1 ^ want) + PopCount(bits2 ^ want) <= 6;
}

bool MaskBit(int mask, int x, int y) {
    switch (mask) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return (x * y) % 2 + (x * y) % 3 == 0;
    case 6: return ((x * y) % 2 + (x * y) % 3) % 2 == 0;
    case 7: return ((x + y) % 2 + (x * y) % 3) % 2 == 0;
    default: return false;
    }
}

void ReadCodewords(const std::vector<unsigned char>& m, const std::vector<unsigned char>& func,
                   int dim, int mask, int totalCodewords, std::vector<unsigned char>& out) {
    out.clear();
    out.reserve((std::size_t)totalCodewords);
    int current = 0;
    int bitCount = 0;
    const int limit = totalCodewords * 8;

    auto at = [&](int x, int y) { return (int)m[(std::size_t)y * (std::size_t)dim + (std::size_t)x]; };
    auto isFunc = [&](int x, int y) { return func[(std::size_t)y * (std::size_t)dim + (std::size_t)x] != 0; };

    for (int right = dim - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < dim; ++vert) {
            for (int j = 0; j < 2; ++j) {
                const int x = right - j;
                const bool upward = ((right + 1) & 2) == 0;
                const int y = upward ? dim - 1 - vert : vert;
                if (isFunc(x, y) || bitCount >= limit) continue;
                const int bit = at(x, y) ^ (MaskBit(mask, x, y) ? 1 : 0);
                current = (current << 1) | bit;
                if (++bitCount % 8 == 0) {
                    out.push_back((unsigned char)current);
                    current = 0;
                }
            }
        }
    }
}

// --- Reed-Solomon ----------------------------------------------------------

struct Gf {
    unsigned char exp[512];
    unsigned char logt[256];

    Gf() {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = (unsigned char)x;
            logt[x] = (unsigned char)i;
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        for (int i = 255; i < 512; ++i) exp[i] = exp[i - 255];
        logt[0] = 0;
    }
    int Mul(int a, int b) const { return (a && b) ? exp[logt[a] + logt[b]] : 0; }
    int Inv(int a) const { return exp[255 - logt[a]]; }
};

const Gf& Field() {
    static const Gf field;
    return field;
}

// Polynomials in ascending degree order, trailing zeros trimmed so Degree() is
// the real degree. Small enough that clarity beats cleverness.
struct Poly {
    std::vector<int> c;

    void Trim() {
        while (!c.empty() && c.back() == 0) c.pop_back();
    }
    int Degree() const { return (int)c.size() - 1; }
    int At(int degree) const { return (degree >= 0 && degree < (int)c.size()) ? c[(std::size_t)degree] : 0; }
};

Poly MakeMonomial(int degree, int coeff) {
    Poly p;
    p.c.assign((std::size_t)degree + 1, 0);
    p.c[(std::size_t)degree] = coeff;
    p.Trim();
    return p;
}

Poly PolyAdd(const Poly& a, const Poly& b) {
    const std::size_t n = std::max(a.c.size(), b.c.size());
    Poly r;
    r.c.assign(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        r.c[i] = (i < a.c.size() ? a.c[i] : 0) ^ (i < b.c.size() ? b.c[i] : 0);
    }
    r.Trim();
    return r;
}

Poly PolyMul(const Poly& a, const Poly& b) {
    const Gf& f = Field();
    if (a.c.empty() || b.c.empty()) return Poly();
    Poly r;
    r.c.assign(a.c.size() + b.c.size() - 1, 0);
    for (std::size_t i = 0; i < a.c.size(); ++i) {
        if (!a.c[i]) continue;
        for (std::size_t j = 0; j < b.c.size(); ++j) {
            r.c[i + j] ^= f.Mul(a.c[i], b.c[j]);
        }
    }
    r.Trim();
    return r;
}

Poly PolyScalar(const Poly& a, int scalar) {
    const Gf& f = Field();
    Poly r;
    r.c.resize(a.c.size());
    for (std::size_t i = 0; i < a.c.size(); ++i) r.c[i] = f.Mul(a.c[i], scalar);
    r.Trim();
    return r;
}

Poly PolyMulMonomial(const Poly& a, int degree, int coeff) {
    const Gf& f = Field();
    Poly r;
    r.c.assign(a.c.size() + (std::size_t)degree, 0);
    for (std::size_t i = 0; i < a.c.size(); ++i) r.c[i + (std::size_t)degree] = f.Mul(a.c[i], coeff);
    r.Trim();
    return r;
}

int PolyEval(const Poly& a, int x) {
    const Gf& f = Field();
    if (x == 0) return a.At(0);
    int result = 0;
    for (int i = a.Degree(); i >= 0; --i) result = f.Mul(result, x) ^ a.At(i);
    return result;
}

// Euclidean algorithm for the error locator and evaluator, as in the reference
// decoders: it is shorter than Berlekamp-Massey and easier to check by eye.
bool RunEuclidean(const Gf& f, Poly a, Poly b, int R, Poly& sigma, Poly& omega) {
    if (a.Degree() < b.Degree()) std::swap(a, b);
    Poly rLast = a;
    Poly r = b;
    Poly tLast;
    Poly t = MakeMonomial(0, 1);

    while (r.Degree() >= R / 2) {
        Poly rLastLast = rLast;
        Poly tLastLast = tLast;
        rLast = r;
        tLast = t;
        if (rLast.c.empty()) return false;
        r = rLastLast;

        Poly q;
        const int denom = rLast.At(rLast.Degree());
        if (denom == 0) return false;
        const int dltInv = f.Inv(denom);
        while (r.Degree() >= rLast.Degree() && !r.c.empty()) {
            const int degreeDiff = r.Degree() - rLast.Degree();
            const int scale = f.Mul(r.At(r.Degree()), dltInv);
            q = PolyAdd(q, MakeMonomial(degreeDiff, scale));
            r = PolyAdd(r, PolyMulMonomial(rLast, degreeDiff, scale));
        }
        t = PolyAdd(PolyMul(q, tLast), tLastLast);
        if (r.Degree() >= rLast.Degree()) return false;
    }

    const int atZero = t.At(0);
    if (atZero == 0) return false;
    const int inv = f.Inv(atZero);
    sigma = PolyScalar(t, inv);
    omega = PolyScalar(r, inv);
    return true;
}

// Corrects a block in place and reports whether it ended up valid.
//
// A block is data codewords followed by its error-correction codewords, in the
// order they appear in the symbol. Because every block is checked, a wrongly
// sampled grid fails here rather than returning plausible-looking garbage.
bool CorrectBlock(std::vector<unsigned char>& block, int ecLen) {
    const Gf& f = Field();
    if (ecLen <= 0 || (int)block.size() <= ecLen) return false;

    Poly received;
    received.c.resize(block.size());
    for (std::size_t i = 0; i < block.size(); ++i) {
        received.c[block.size() - 1 - i] = block[i];
    }
    received.Trim();

    bool clean = true;
    std::vector<int> syn((std::size_t)ecLen);
    for (int i = 0; i < ecLen; ++i) {
        syn[(std::size_t)i] = PolyEval(received, f.exp[i]);
        if (syn[(std::size_t)i] != 0) clean = false;
    }
    if (clean) return true;

    Poly syndrome;
    syndrome.c = syn;
    syndrome.Trim();
    if (syndrome.c.empty()) return true;

    Poly sigma, omega;
    if (!RunEuclidean(f, MakeMonomial(ecLen, 1), syndrome, ecLen, sigma, omega)) return false;

    const int numErrors = sigma.Degree();
    if (numErrors <= 0 || numErrors > ecLen / 2) return false;

    std::vector<int> locations;
    if (numErrors == 1) {
        locations.push_back(sigma.At(1));
    } else {
        for (int i = 1; i < 256 && (int)locations.size() < numErrors; ++i) {
            if (PolyEval(sigma, i) == 0) locations.push_back(f.Inv(i));
        }
    }
    if ((int)locations.size() != numErrors) return false;

    std::vector<int> magnitudes(locations.size(), 0);
    for (std::size_t i = 0; i < locations.size(); ++i) {
        const int xiInv = f.Inv(locations[i]);
        int denom = 1;
        for (std::size_t j = 0; j < locations.size(); ++j) {
            if (i == j) continue;
            denom = f.Mul(denom, 1 ^ f.Mul(locations[j], xiInv));
        }
        if (denom == 0) return false;
        magnitudes[i] = f.Mul(PolyEval(omega, xiInv), f.Inv(denom));
    }

    for (std::size_t i = 0; i < locations.size(); ++i) {
        const int pos = (int)block.size() - 1 - (int)f.logt[locations[i]];
        if (pos < 0 || pos >= (int)block.size()) return false;
        block[(std::size_t)pos] ^= (unsigned char)magnitudes[i];
    }

    // The correction has to leave a valid codeword; anything else means the
    // solver wandered and the block must be refused.
    for (int i = 0; i < ecLen; ++i) {
        Poly fixed;
        fixed.c.resize(block.size());
        for (std::size_t k = 0; k < block.size(); ++k) fixed.c[block.size() - 1 - k] = block[k];
        fixed.Trim();
        if (PolyEval(fixed, f.exp[i]) != 0) return false;
    }
    return true;
}

// --- Payload ---------------------------------------------------------------

bool LooksLikeUtf8(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        int extra = 0;
        if (c < 0x80) extra = 0;
        else if ((c & 0xE0) == 0xC0) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if ((c & 0xF8) == 0xF0) extra = 3;
        else return false;
        if (i + (std::size_t)extra >= s.size() + 0 && extra > 0 && i + (std::size_t)extra > s.size() - 1) return false;
        for (int k = 1; k <= extra; ++k) {
            if (((unsigned char)s[i + (std::size_t)k] & 0xC0) != 0x80) return false;
        }
        i += (std::size_t)extra + 1;
    }
    return true;
}

std::string Latin1ToUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (c < 0x80) out.push_back((char)c);
        else { out.push_back((char)(0xC0 | (c >> 6))); out.push_back((char)(0x80 | (c & 0x3F))); }
    }
    return out;
}

// Shift-JIS arrives only from Kanji-mode segments, and there is no table for it
// in this project - Windows itself has one, so the one Win32 call in this file
// is that conversion.
std::string SjisToUtf8(const std::string& bytes) {
    if (bytes.empty()) return bytes;
    const int wideLen = MultiByteToWideChar(932, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
    if (wideLen <= 0) return std::string();
    std::wstring wide((std::size_t)wideLen, L'\0');
    MultiByteToWideChar(932, 0, bytes.data(), (int)bytes.size(), &wide[0], wideLen);
    const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return std::string();
    std::string out((std::size_t)utf8Len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), &out[0], utf8Len, nullptr, nullptr);
    return out;
}

int CountBitsForMode(int mode, int ver) {
    switch (mode) {
    case 1: return ver <= 9 ? 10 : (ver <= 26 ? 12 : 14);   // numeric
    case 2: return ver <= 9 ? 9 : (ver <= 26 ? 11 : 13);    // alphanumeric
    case 4: return ver <= 9 ? 8 : 16;                       // byte
    case 8: return ver <= 9 ? 8 : (ver <= 26 ? 10 : 12);    // kanji
    default: return -1;
    }
}

struct BitSource {
    const std::vector<unsigned char>& data;
    std::size_t pos = 0;

    bool Available(int n) const { return pos + (std::size_t)n <= data.size() * 8; }
    int Read(int n) {
        int v = 0;
        for (int i = 0; i < n; ++i) {
            const std::size_t idx = pos >> 3;
            if (idx >= data.size()) return -1;
            const int bit = ((int)data[idx] >> (7 - (int)(pos & 7))) & 1;
            v = (v << 1) | bit;
            ++pos;
        }
        return v;
    }
};

const char* kAlnum = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ $%*+-./:";

// Walks the segment list and builds the payload. Unknown or malformed segments
// abandon the symbol: a decode that only half-parses is not a decode.
bool ParseSegments(const std::vector<unsigned char>& data, int ver, std::string& out) {
    BitSource bits{ data };
    out.clear();
    int eci = -1;

    auto appendBytes = [&](const std::string& raw) -> bool {
        if (eci == 20) {
            const std::string converted = SjisToUtf8(raw);
            if (converted.empty()) return false;
            out += converted;
            return true;
        }
        if (eci == 3) { out += Latin1ToUtf8(raw); return true; }
        if (eci == -1 || eci == 26 || eci == 0) {
            out += LooksLikeUtf8(raw) ? raw : Latin1ToUtf8(raw);
            return true;
        }
        // Any other ECI: bytes are the best we can do, and they are usually
        // UTF-8 in practice whatever the table says.
        out += LooksLikeUtf8(raw) ? raw : Latin1ToUtf8(raw);
        return true;
    };

    while (bits.Available(4)) {
        const int mode = bits.Read(4);
        if (mode < 0 || mode == 0) break;  // terminator
        if (mode == 7) {                   // ECI
            int v = bits.Read(8);
            if (v < 0) return false;
            if ((v & 0x80) == 0) eci = v;
            else if ((v & 0xC0) == 0x80) eci = v & 0x3F;
            else if ((v & 0xE0) == 0xC0) {
                const int low = bits.Read(8);
                if (low < 0) return false;
                eci = ((v & 0x1F) << 8) | low;
            } else if ((v & 0xF0) == 0xE0) {
                const int low = bits.Read(16);
                if (low < 0) return false;
                eci = ((v & 0x0F) << 16) | low;
            } else return false;
            continue;
        }
        if (mode == 5 || mode == 9) {      // FNC1, first or second position
            if (mode == 9) { if (bits.Read(8) < 0) return false; }
            continue;
        }
        if (mode == 3) {                   // structured append: header only
            if (bits.Read(16) < 0) return false;
            continue;
        }

        const int countBits = CountBitsForMode(mode, ver);
        if (countBits < 0 || !bits.Available(countBits)) return false;
        const int count = bits.Read(countBits);
        if (count < 0) return false;

        if (mode == 1) {
            int remaining = count;
            while (remaining > 0) {
                if (remaining >= 3) {
                    const int v = bits.Read(10);
                    if (v < 0 || v > 999) return false;
                    out.push_back((char)('0' + v / 100));
                    out.push_back((char)('0' + (v / 10) % 10));
                    out.push_back((char)('0' + v % 10));
                    remaining -= 3;
                } else if (remaining == 2) {
                    const int v = bits.Read(7);
                    if (v < 0 || v > 99) return false;
                    out.push_back((char)('0' + v / 10));
                    out.push_back((char)('0' + v % 10));
                    remaining = 0;
                } else {
                    const int v = bits.Read(4);
                    if (v < 0 || v > 9) return false;
                    out.push_back((char)('0' + v));
                    remaining = 0;
                }
            }
        } else if (mode == 2) {
            int remaining = count;
            while (remaining > 0) {
                if (remaining >= 2) {
                    const int v = bits.Read(11);
                    if (v < 0 || v >= 45 * 45) return false;
                    out.push_back(kAlnum[v / 45]);
                    out.push_back(kAlnum[v % 45]);
                    remaining -= 2;
                } else {
                    const int v = bits.Read(6);
                    if (v < 0 || v >= 45) return false;
                    out.push_back(kAlnum[v]);
                    remaining = 0;
                }
            }
        } else if (mode == 4) {
            if (!bits.Available(count * 8)) return false;
            std::string raw;
            raw.reserve((std::size_t)count);
            for (int i = 0; i < count; ++i) {
                const int v = bits.Read(8);
                if (v < 0) return false;
                raw.push_back((char)v);
            }
            if (!appendBytes(raw)) return false;
        } else if (mode == 8) {
            if (!bits.Available(count * 13)) return false;
            std::string raw;
            raw.reserve((std::size_t)count * 2u);
            for (int i = 0; i < count; ++i) {
                const int v = bits.Read(13);
                if (v < 0) return false;
                const int high = v / 0xC0;
                const int low = v % 0xC0;
                int sjis = (high << 8) | low;
                sjis += (high < 0x1F) ? 0x8140 : 0xC140;
                raw.push_back((char)((sjis >> 8) & 0xFF));
                raw.push_back((char)(sjis & 0xFF));
            }
            const std::string converted = SjisToUtf8(raw);
            if (converted.empty()) return false;
            out += converted;
        }
        if (out.size() > 8192) return false;
    }
    return true;
}

// --- One symbol ------------------------------------------------------------

bool TryDecode(const BitImage& img, const Finder& tl, const Finder& tr, const Finder& bl,
               int dim, std::string& payload) {
    const double span = (double)(dim - 7);
    const double legA = std::hypot(tr.x - tl.x, tr.y - tl.y);
    const double legB = std::hypot(bl.x - tl.x, bl.y - tl.y);
    if (legA < span * 0.5 || legB < span * 0.5) return false;

    const double su[4] = { 3.5, (double)dim - 3.5, 3.5, (double)dim - 3.5 };
    const double sv[4] = { 3.5, 3.5, (double)dim - 3.5, (double)dim - 3.5 };

    // Affine first: the fourth corner of a parallelogram. Correct for a flat
    // capture, which is the common case, and the starting point for the search
    // when it is not.
    double dx[4] = { tl.x, tr.x, bl.x, tr.x + bl.x - tl.x };
    double dy[4] = { tl.y, tr.y, bl.y, tr.y + bl.y - tl.y };

    Homography affine;
    if (!SolveHomography(su, sv, dx, dy, affine)) return false;

    const int ver = (dim - 17) / 4;
    if (ver < 1 || ver > 40) return false;
    const int totalCodewords = TotalCodewords(ver);

    std::vector<unsigned char> grid;

    for (int attempt = 0; attempt < 2; ++attempt) {
        Homography h = affine;
        if (attempt == 1) {
            if (ver < 2) break;  // no alignment pattern to find
            double ax = 0.0, ay = 0.0;
            if (!FindAlignmentCentre(img, tl, tr, bl, dim, ax, ay)) break;
            // The fourth correspondence is the alignment pattern's centre, at
            // module (dim - 6.5), not the parallelogram corner at dim - 3.5.
            // Mixing the two maps every module inside the symbol through a
            // lattice that only fits at the three finders.
            const double suA[4] = { 3.5, (double)dim - 3.5, 3.5, (double)dim - 6.5 };
            const double svA[4] = { 3.5, 3.5, (double)dim - 3.5, (double)dim - 6.5 };
            dx[3] = ax;
            dy[3] = ay;
            if (!SolveHomography(suA, svA, dx, dy, h)) break;
        }

        // Format information first, straight from the image. This is the gate
        // that makes a wrong candidate cheap: 31 samples against the full grid's
        // thousands, and a dense screenshot offers a great many wrong
        // candidates. The full read below uses the same modules of the same
        // grid, so nothing that passes here can change its mind there.
        int bestEc = -1;
        int bestMask = -1;
        const int bestDist = BestFormatMatch(FormatBitsFromImage(img, h, dim, false),
                                             FormatBitsFromImage(img, h, dim, true),
                                             bestEc, bestMask);
        if (bestDist > kMaxFormatDistance || bestEc < 0) continue;

        SampleGrid(img, h, dim, grid);
        if (!VersionAgrees(grid, dim, ver)) continue;

        std::vector<unsigned char> func;
        BuildFunctionMask(ver, dim, func);

        std::vector<unsigned char> codewords;
        ReadCodewords(grid, func, dim, bestMask, totalCodewords, codewords);
        if ((int)codewords.size() != totalCodewords) continue;

        // De-interleave, correct every block, and keep the data codewords.
        const int numBlocks = kQrBlocks[ver - 1][bestEc];
        const int ecPerBlock = kQrEcCodewords[ver - 1][bestEc];
        const int totalData = totalCodewords - numBlocks * ecPerBlock;
        if (numBlocks <= 0 || ecPerBlock <= 0 || totalData <= 0) continue;
        const int shortLen = totalData / numBlocks;
        const int numLong = totalData % numBlocks;
        const int numShort = numBlocks - numLong;

        std::vector<std::vector<unsigned char>> blocks((std::size_t)numBlocks);
        for (int b = 0; b < numBlocks; ++b) {
            const int len = shortLen + (b >= numShort ? 1 : 0) + ecPerBlock;
            blocks[(std::size_t)b].reserve((std::size_t)len);
        }
        std::size_t k = 0;
        bool overrun = false;
        for (int i = 0; i <= shortLen && !overrun; ++i) {
            for (int b = 0; b < numBlocks; ++b) {
                const int len = shortLen + (b >= numShort ? 1 : 0);
                if (i >= len) continue;
                if (k >= codewords.size()) { overrun = true; break; }
                blocks[(std::size_t)b].push_back(codewords[k++]);
            }
        }
        if (overrun) continue;
        for (int i = 0; i < ecPerBlock && !overrun; ++i) {
            for (int b = 0; b < numBlocks; ++b) {
                if (k >= codewords.size()) { overrun = true; break; }
                blocks[(std::size_t)b].push_back(codewords[k++]);
            }
        }
        if (overrun) continue;

        bool allOk = true;
        for (int b = 0; b < numBlocks && allOk; ++b) {
            allOk = CorrectBlock(blocks[(std::size_t)b], ecPerBlock);
        }
        if (!allOk) continue;

        std::vector<unsigned char> data;
        data.reserve((std::size_t)totalData);
        for (int b = 0; b < numBlocks; ++b) {
            const int len = shortLen + (b >= numShort ? 1 : 0);
            data.insert(data.end(), blocks[(std::size_t)b].begin(), blocks[(std::size_t)b].begin() + len);
        }

        std::string parsed;
        if (!ParseSegments(data, ver, parsed)) continue;
        if (parsed.empty()) continue;

        payload = std::move(parsed);
        return true;
    }
    return false;
}

}  // namespace

bool DecodeQrFromBgra(const unsigned char* bgra, int width, int height, std::string& payloadUtf8) {
    payloadUtf8.clear();
    if (!bgra || width < 21 || height < 21) return false;

    // A busy screenshot offers dozens of blobs that look like finders, and every
    // triple of them would cost a sampling attempt in five candidate sizes. The
    // candidates are therefore ranked and cut before any of that, and the triples
    // they form are ranked again, because the cap on both is what keeps the worst
    // case on a dense capture bounded instead of proportional to the clutter.
    struct Triple {
        Finder tl, tr, bl;
        int quality;
        int hits;
    };
    const std::size_t kMaxTriples = 48;
    const int kMaxSampleAttemptsPerPolarity = 120;

    // Two polarities: ordinary dark-on-light, and the white-on-black version
    // that design tools like to produce. The second costs one binarisation.
    for (int inverted = 0; inverted < 2; ++inverted) {
        int sampleAttempts = 0;
        const BitImage img = Binarise(bgra, width, height, inverted != 0);
        const std::vector<Finder> finders = FindFinders(img);
        if (finders.size() < 3) continue;

        std::vector<Triple> triples;
        for (std::size_t i = 0; i < finders.size(); ++i) {
            for (std::size_t j = i + 1; j < finders.size(); ++j) {
                for (std::size_t k = j + 1; k < finders.size(); ++k) {
                    // All three finders of one symbol are the same size. This is
                    // the cheapest way to drop triples assembled out of noise.
                    const double smallest = std::min({ finders[i].module, finders[j].module, finders[k].module });
                    const double largest = std::max({ finders[i].module, finders[j].module, finders[k].module });
                    if (smallest <= 0.0 || largest > smallest * 1.35) continue;

                    Finder tl, tr, bl;
                    if (!OrderFinders(finders[i], finders[j], finders[k], tl, tr, bl)) continue;

                    const double legA = std::hypot(tr.x - tl.x, tr.y - tl.y);
                    const double legB = std::hypot(bl.x - tl.x, bl.y - tl.y);
                    if (legA < 14.0 && legB < 14.0) continue;

                    // The three finders sit at three corners of a square, so the
                    // legs from the top-left one are close to equal and meet at
                    // close to a right angle. Skew and keystone move both, which
                    // is why the bands are wide, but three dark blobs picked out
                    // of a screenshot land almost anywhere.
                    const double legRatio = legA / legB;
                    if (legRatio < 0.66 || legRatio > 1.5) continue;
                    const double dot = (tr.x - tl.x) * (bl.x - tl.x) + (tr.y - tl.y) * (bl.y - tl.y);
                    if (std::fabs(dot) > 0.4 * legA * legB) continue;

                    Triple t;
                    t.tl = tl;
                    t.tr = tr;
                    t.bl = bl;
                    t.quality = finders[i].quality + finders[j].quality + finders[k].quality;
                    t.hits = finders[i].hits + finders[j].hits + finders[k].hits;
                    triples.push_back(t);
                }
            }
        }

        // Ranked by how well the three rings read, then by how many rows agreed
        // with them. Ranking by hits alone put a page of regular text's false
        // candidates above a real code: they are as tall as the pattern that
        // produced them, while a finder inside a busy page is only seven modules.
        std::sort(triples.begin(), triples.end(), [](const Triple& a, const Triple& b) {
            if (a.quality != b.quality) return a.quality > b.quality;
            return a.hits > b.hits;
        });
        if (triples.size() > kMaxTriples) triples.resize(kMaxTriples);

        for (const Triple& t : triples) {
            const Finder& tl = t.tl;
            const Finder& tr = t.tr;
            const Finder& bl = t.bl;

            const double legA = std::hypot(tr.x - tl.x, tr.y - tl.y);
            const double legB = std::hypot(bl.x - tl.x, bl.y - tl.y);
            const double moduleSize = (tl.module + tr.module + bl.module) / 3.0;
            if (moduleSize < 1.0) continue;

            // The centre-to-centre distance is (dim - 7) modules, but the module
            // size measured from runs is only exact while the symbol is upright:
            // a rotated finder's chord is longer by 1/cos, so the estimate can be
            // a version or two out. Try the neighbours too and let the format and
            // Reed-Solomon checks decide which size the grid really is.
            const double sideModules = (legA + legB) * 0.5 / moduleSize;
            const int guess = (int)std::lround((sideModules - 14.0) / 4.0);

            // Three real finders form the symbol's right angle, and the pattern
            // around each of them is the same dark-white-dark square in the
            // symbol's own frame. Checking that is what keeps the sampling below
            // to triples that could be a code; the module size comes from the
            // candidate dimension, so a rotated estimate cannot make it miss.
            const double exx = (tr.x - tl.x) / legA;
            const double exy = (tr.y - tl.y) / legA;
            const double eyx = (bl.x - tl.x) / legB;
            const double eyy = (bl.y - tl.y) / legB;

            bool exhausted = false;
            for (int delta = -2; delta <= 2 && !exhausted; ++delta) {
                const int version = guess + delta + 1;
                if (version < 1 || version > 40) continue;
                const int dim = 17 + 4 * version;

                const double module = (legA + legB) * 0.5 / (double)(dim - 7);
                if (OrientedFinderScore(img, tl, exx, exy, eyx, eyy, module) < 34 ||
                    OrientedFinderScore(img, tr, exx, exy, eyx, eyy, module) < 34 ||
                    OrientedFinderScore(img, bl, exx, exy, eyx, eyy, module) < 34) {
                    continue;
                }

                // Give up on this polarity rather than on the whole search: the
                // white-on-black pass has not run yet, and a capture can be busy
                // in one polarity without being busy in the other.
                if (++sampleAttempts > kMaxSampleAttemptsPerPolarity) {
                    exhausted = true;
                    break;
                }

                std::string payload;
                if (TryDecode(img, tl, tr, bl, dim, payload)) {
                    payloadUtf8 = std::move(payload);
                    return true;
                }
            }
            if (exhausted) break;
        }
    }
    return false;
}
