#include "open_reflex/motion_pose.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace open_reflex {
namespace {

struct Point {
    double vx, vy, vz;
    double x, y, weight;
    unsigned quadrant;
};

// Linearize the perspective divide at the current camera transform. Solve
// for an incremental rotation vector followed by a translation in target view.
struct Fit {
    double a[6][7]{};

    void add(const double* row, double residual, double weight, int n)
    {
        for (int r = 0; r < n; ++r) {
            const double w = row[r] * weight;
            for (int c = r; c < n; ++c) a[r][c] += w * row[c];
            a[r][n] += w * residual;
        }
    }

    bool update(Mat4& pose, int n)
    {
        double maxDiag = 0.0;
        for (int r = 0; r < n; ++r) {
            maxDiag = std::max(maxDiag, std::abs(a[r][r]));
            for (int c = r + 1; c < n; ++c) a[c][r] = a[r][c];
        }
        if (!(maxDiag > 0.0) || !std::isfinite(maxDiag)) return false;
        const double pivotEps = std::max(1e-15, maxDiag * 1e-10);
        double d[6]{};
        for (int i = 0; i < n; ++i) {
            int pivot = i;
            for (int j = i + 1; j < n; ++j)
                if (std::abs(a[j][i]) > std::abs(a[pivot][i])) pivot = j;
            if (std::abs(a[pivot][i]) <= pivotEps) return false;
            if (pivot != i) std::swap(a[pivot], a[i]);
            for (int j = i + 1; j < n; ++j) {
                const double scale = a[j][i] / a[i][i];
                for (int k = i; k <= n; ++k) a[j][k] -= scale * a[i][k];
            }
        }
        for (int i = n - 1; i >= 0; --i) {
            double sum = a[i][n];
            for (int j = i + 1; j < n; ++j) sum -= a[i][j] * d[j];
            d[i] = sum / a[i][i];
            if (!std::isfinite(d[i])) return false;
        }
        const double angle = std::hypot(d[0], d[1], d[2]);
        if (angle > 0.6) return false;
        const double s = angle < 1e-8 ? 1 : std::sin(angle) / angle;
        const double t = angle < 1e-8 ? 0.5 : (1 - std::cos(angle)) / (angle * angle);
        Mat4 step{};
        for (int i = 0; i < 3; ++i) {
            const int j = (i + 1) % 3, k = (i + 2) % 3;
            step.at(i, i) = static_cast<float>(std::cos(angle) + t * d[i] * d[i]);
            step.at(i, j) = static_cast<float>(t * d[i] * d[j] + s * d[k]);
            step.at(j, i) = static_cast<float>(t * d[i] * d[j] - s * d[k]);
            step.at(3, i) = static_cast<float>(d[i + 3]);
        }
        pose = multiply(pose, step);
        return isFinite(pose);
    }
};

struct Score {
    unsigned count{}, coverage{};
    double weight{}, error{};
};

void evaluate(const Point& p, const Mat4& pose, double threshold2, int n, Score& score, Fit* fit)
{
    const double tvx = p.vx * pose.m[0] + p.vy * pose.m[4] + p.vz * pose.m[8]  + pose.m[12];
    const double tvy = p.vx * pose.m[1] + p.vy * pose.m[5] + p.vz * pose.m[9]  + pose.m[13];
    const double tvz = p.vx * pose.m[2] + p.vy * pose.m[6] + p.vz * pose.m[10] + pose.m[14];
    if (!(tvz > 0)) return;
    const double z = 1.0 / tvz, x = tvx * z, y = tvy * z;
    const double rx = p.x - x, ry = p.y - y;
    const double error = rx * rx + ry * ry;
    if (!(error <= threshold2)) return;
    ++score.count;
    score.coverage |= p.quadrant;
    score.error += error;
    score.weight += p.weight;
    if (!fit) return;
    const double u[] = {-x*y, 1+x*x, -y, z, 0, -x*z};
    const double w[] = {-1-y*y, x*y, x, 0, z, -y*z};
    fit->add(u, rx, p.weight, n);
    fit->add(w, ry, p.weight, n);
}

} // namespace

bool estimateMotionPose(const MotionGrid& g, std::span<const MotionSample> samples, MotionPose& out)
{
    out = {};
    if (!g.width || !g.height || !g.rows || !g.columns || samples.size() > 65536 ||
        uint64_t(g.rows) * g.columns != samples.size() || !(g.tanHalfFovY > 0) ||
        !std::isfinite(g.tanHalfFovY) || !(g.tolerancePixels > 0) || !std::isfinite(g.tolerancePixels))
        return false;
    const double pixel = 2.0 * g.tanHalfFovY / g.height;
    const double tolerance = pixel * g.tolerancePixels;
    const double tolerance2 = tolerance * tolerance;
    const int n = g.rotationOnly ? 3 : 6;
    std::vector<Point> points;
    points.reserve(samples.size());
    unsigned allCoverage = 0;
    for (uint32_t i = 0; i < samples.size(); ++i) {
        const auto& m = samples[i];
        const double depth = g.rotationOnly ? 1.0 : static_cast<double>(m.viewZ);
        if (!(depth > 0) || !std::isfinite(depth) || !std::isfinite(m.dx) ||
            !std::isfinite(m.dy) || !(m.confidence > 0 && m.confidence <= 1)) continue;
        const double x = ((i % g.columns + 0.5) / g.columns - 0.5) * g.width * pixel;
        const double y = (0.5 - (i / g.columns + 0.5) / g.rows) * g.height * pixel;
        const double vx = x * depth;
        const double vy = y * depth;
        const double tx = x + pixel * m.dx;
        const double ty = y - pixel * m.dy;
        if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(tx) || !std::isfinite(ty))
            continue;
        const unsigned quad = 1u << ((x >= 0 ? 1 : 0) + (y >= 0 ? 2 : 0));
        allCoverage |= quad;
        points.push_back({vx, vy, depth, tx, ty, static_cast<double>(m.confidence), quad});
    }
    if (points.size() < 16 || allCoverage != 15) return false;

    // Normalize 6-DoF depths by the scene median for scale-invariant conditioning
    // and downweight closer foreground samples without assuming a world unit.
    double medianDepth = 1.0;
    if (!g.rotationOnly) {
        std::vector<double> depths;
        depths.reserve(points.size());
        for (const auto& p : points) depths.push_back(p.vz);
        auto mid = depths.begin() + depths.size() / 2;
        std::nth_element(depths.begin(), mid, depths.end());
        medianDepth = *mid;
        if (!(medianDepth > 0) || !std::isfinite(medianDepth)) return false;
        const double invMedian = 1.0 / medianDepth;
        for (auto& p : points) {
            p.vx *= invMedian;
            p.vy *= invMedian;
            p.vz *= invMedian;
            p.weight *= std::clamp(p.vz, 0.25, 1.0);
        }
    }

    uint32_t seed = 0x946ca32u;
    Mat4 best{};
    double bestWeight = 0.0;
    bool bestFullCoverage = false;
    const double subsetTol2 = 4.0 * tolerance2;
    for (int trial = 0; trial < 80; ++trial) {
        uint32_t picked[4]{};
        const Point* subset[4]{};
        for (int s = 0; s < 4; ++s) {
            uint32_t idx = 0;
            bool duplicate = false;
            do {
                seed = seed * 1664525u + 1013904223u;
                idx = static_cast<uint32_t>((uint64_t(seed) * points.size()) >> 32);
                duplicate = false;
                for (int prev = 0; prev < s; ++prev) {
                    if (picked[prev] == idx) { duplicate = true; break; }
                }
            } while (duplicate);
            picked[s] = idx;
            subset[s] = &points[idx];
        }
        Mat4 pose{};
        bool valid = true;
        for (int it = 0; it < 4; ++it) {
            Fit fit{};
            Score score{};
            for (auto p : subset) evaluate(*p, pose, 1e12, n, score, &fit);
            if (score.count != 4 || !fit.update(pose, n)) { valid = false; break; }
        }
        if (!valid) continue;
        // Skip full-grid scoring when the hypothesis cannot even fit its own 4 points.
        Score check{};
        for (auto p : subset) evaluate(*p, pose, subsetTol2, n, check, nullptr);
        if (check.count != 4) continue;

        Score score{};
        for (const auto& p : points) evaluate(p, pose, tolerance2, n, score, nullptr);
        const bool fullCov = (score.coverage == 15);
        const bool better = (fullCov && !bestFullCoverage) ||
                            (fullCov == bestFullCoverage && score.weight > bestWeight);
        if (better && score.weight > 0.0) {
            best = pose;
            bestWeight = score.weight;
            bestFullCoverage = fullCov;
            if (fullCov && score.count == points.size()) break;
        }
    }
    if (bestWeight == 0.0) return false;
    for (int it = 0; it < 4; ++it) {
        Fit fit{};
        Score score{};
        for (const auto& p : points)
            evaluate(p, best, tolerance2, n, score, it == 3 ? nullptr : &fit);
        if (score.count * 2 <= points.size() || score.coverage != 15) return false;
        if (it == 3) {
            if (!g.rotationOnly) {
                best.at(3, 0) = static_cast<float>(best.at(3, 0) * medianDepth);
                best.at(3, 1) = static_cast<float>(best.at(3, 1) * medianDepth);
                best.at(3, 2) = static_cast<float>(best.at(3, 2) * medianDepth);
                if (!isFinite(best)) return false;
            }
            out = {best, static_cast<uint32_t>(points.size()), score.count,
                   std::sqrt(score.error / score.count) / pixel};
            return true;
        }
        if (!fit.update(best, n)) return false;
    }
    return false;
}
} // namespace open_reflex
