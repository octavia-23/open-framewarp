#include "open_reflex/math.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace open_reflex {
namespace {

using Mat4d = std::array<double, 16>;

constexpr double kPi = 3.14159265358979323846;

Mat4d toDouble(const Mat4& s)
{
    Mat4d d{};
    for (size_t i = 0; i < 16; ++i) {
        d[i] = static_cast<double>(s.m[i]);
    }
    return d;
}

Mat4 toFloat(const Mat4d& d)
{
    Mat4 s{};
    for (size_t i = 0; i < 16; ++i) {
        s.m[i] = static_cast<float>(d[i]);
    }
    return s;
}

Mat4d mulD(const Mat4d& a, const Mat4d& b)
{
    Mat4d r{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) {
                sum += a[static_cast<size_t>(row * 4 + k)] * b[static_cast<size_t>(k * 4 + col)];
            }
            r[static_cast<size_t>(row * 4 + col)] = sum;
        }
    }
    return r;
}

bool isFiniteD(const Mat4d& m)
{
    for (double v : m) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    return true;
}

// Gauss-Jordan elimination with partial pivoting in double precision.
bool invertD(const Mat4d& src, Mat4d& dst)
{
    if (!isFiniteD(src)) {
        return false;
    }

    // Row-equilibrate the matrix before Gauss-Jordan so pivot thresholds remain
    // strictly relative even for large-world-coordinate camera view matrices
    // (e.g. translations of 1e6 alongside homogeneous column 1.0) or tiny scales.
    double aug[4][8] = {};
    for (int r = 0; r < 4; ++r) {
        double rowScale = 0.0;
        for (int c = 0; c < 4; ++c) {
            rowScale = std::max(rowScale, std::fabs(src[static_cast<size_t>(r * 4 + c)]));
        }
        if (rowScale == 0.0 || !std::isfinite(rowScale)) {
            return false;
        }
        const double invScale = 1.0 / rowScale;
        for (int c = 0; c < 4; ++c) {
            aug[r][c] = src[static_cast<size_t>(r * 4 + c)] * invScale;
            aug[r][c + 4] = (r == c) ? invScale : 0.0;
        }
    }

    for (int col = 0; col < 4; ++col) {
        int pivotRow = col;
        double maxAbs = std::fabs(aug[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            const double val = std::fabs(aug[r][col]);
            if (val > maxAbs) {
                maxAbs = val;
                pivotRow = r;
            }
        }
        if (maxAbs <= 1e-12) {
            return false;
        }
        if (pivotRow != col) {
            for (int c = 0; c < 8; ++c) {
                std::swap(aug[col][c], aug[pivotRow][c]);
            }
        }

        const double pivot = aug[col][col];
        for (int c = 0; c < 8; ++c) {
            aug[col][c] /= pivot;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == col) {
                continue;
            }
            const double factor = aug[r][col];
            for (int c = 0; c < 8; ++c) {
                aug[r][c] -= factor * aug[col][c];
            }
        }
    }

    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            dst[static_cast<size_t>(r * 4 + c)] = aug[r][c + 4];
        }
    }
    return isFiniteD(dst);
}

// Builds a 3x3 rotation matrix from Rodrigues axis-angle formula.
std::array<double, 9> axisAngleToMat3(double ax, double ay, double az, double angleRad)
{
    const double c = std::cos(angleRad);
    const double s = std::sin(angleRad);
    const double t = 1.0 - c;
    return {
        t * ax * ax + c,      t * ax * ay + s * az, t * ax * az - s * ay,
        t * ax * ay - s * az, t * ay * ay + c,      t * ay * az + s * ax,
        t * ax * az + s * ay, t * ay * az - s * ax, t * az * az + c
    };
}

} // namespace

Mat4 Mat4::identity()
{
    return Mat4{};
}

bool isFinite(const Mat4& m)
{
    for (float v : m.m) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    return true;
}

bool nearlyEqual(const Mat4& a, const Mat4& b, float eps)
{
    for (size_t i = 0; i < 16; ++i) {
        if (std::fabs(a.m[i] - b.m[i]) > eps) {
            return false;
        }
    }
    return true;
}

Vec4 transform(const Vec4& v, const Mat4& m)
{
    const double x = v.x, y = v.y, z = v.z, w = v.w;
    return {
        static_cast<float>(x * m.m[0] + y * m.m[4] + z * m.m[8]  + w * m.m[12]),
        static_cast<float>(x * m.m[1] + y * m.m[5] + z * m.m[9]  + w * m.m[13]),
        static_cast<float>(x * m.m[2] + y * m.m[6] + z * m.m[10] + w * m.m[14]),
        static_cast<float>(x * m.m[3] + y * m.m[7] + z * m.m[11] + w * m.m[15])
    };
}

Mat4 multiply(const Mat4& a, const Mat4& b)
{
    return toFloat(mulD(toDouble(a), toDouble(b)));
}

bool invert(const Mat4& src, Mat4& dst)
{
    Mat4d inv{};
    if (!invertD(toDouble(src), inv)) {
        return false;
    }
    dst = toFloat(inv);
    return true;
}

bool buildWarpMatrices(const CameraState& target,
                       const CameraState& rendered,
                       WarpMatrixBuffer& out)
{
    out.targetToRendered = Mat4::identity();
    out.renderedToTarget = Mat4::identity();

    const Mat4d targetV = toDouble(target.worldToView);
    const Mat4d targetP = toDouble(target.viewToClip);
    const Mat4d renderedV = toDouble(rendered.worldToView);
    const Mat4d renderedP = toDouble(rendered.viewToClip);

    Mat4d invTargetV{};
    Mat4d invTargetP{};
    if (!invertD(targetV, invTargetV) || !invertD(targetP, invTargetP)) {
        return false;
    }

    // Camera-relative view transform cancels huge world offsets in double precision:
    //   targetView -> renderedView = inv(targetV) * renderedV
    const Mat4d relView = mulD(invTargetV, renderedV);
    const Mat4d m = mulD(mulD(invTargetP, relView), renderedP);

    Mat4d invM{};
    if (!invertD(m, invM)) {
        return false;
    }

    const Mat4 mFloat = toFloat(m);
    const Mat4 invMFloat = toFloat(invM);
    if (!isFinite(mFloat) || !isFinite(invMFloat)) {
        return false;
    }

    out.targetToRendered = mFloat;
    out.renderedToTarget = invMFloat;
    return true;
}

float relativeRotationDegrees(const Mat4& targetWorldToView,
                              const Mat4& renderedWorldToView)
{
    const Mat4d targetV = toDouble(targetWorldToView);
    const Mat4d renderedV = toDouble(renderedWorldToView);
    Mat4d invTargetV{};
    if (!invertD(targetV, invTargetV)) {
        return 180.0f;
    }
    const Mat4d rel = mulD(invTargetV, renderedV);
    const double len = std::hypot(rel[6] - rel[9], rel[8] - rel[2], rel[1] - rel[4]);
    const double trace = rel[0] + rel[5] + rel[10];
    return static_cast<float>(std::atan2(len, trace - 1.0) * (180.0 / kPi));
}

static CameraState extrapolatePrecomputed(const Mat4d& currV,
                                          const Mat4d& invCurrV,
                                          const Mat4d& invPrevV,
                                          const Mat4d& rel,
                                          double skewLen,
                                          double rawAngle,
                                          const Mat4& viewToClip,
                                          float alpha,
                                          float angularAlpha,
                                          float maxAngleDeg,
                                          float maxTranslation)
{
    CameraState pred{};
    pred.viewToClip = viewToClip;
    if (!std::isfinite(alpha) || alpha <= 0.0f) {
        pred.worldToView = toFloat(currV);
        return pred;
    }

    const double angAlpha = (std::isfinite(angularAlpha) && angularAlpha > 0.0f)
                                ? static_cast<double>(angularAlpha)
                                : 0.0;
    const double maxAngleRad = std::isfinite(maxAngleDeg)
                                   ? static_cast<double>(std::max(0.0f, maxAngleDeg)) * (kPi / 180.0)
                                   : (maxAngleDeg > 0.0f ? kPi : 0.0);
    const double predAngle = std::min(rawAngle * angAlpha, maxAngleRad);

    std::array<double, 9> stepR = {
        1.0, 0.0, 0.0,
        0.0, 1.0, 0.0,
        0.0, 0.0, 1.0
    };
    if (rawAngle > 1e-6 && predAngle > 1e-8 && skewLen > 1e-8) {
        const double ax = (rel[6] - rel[9]) / skewLen;
        const double ay = (rel[8] - rel[2]) / skewLen;
        const double az = (rel[1] - rel[4]) / skewLen;
        stepR = axisAngleToMat3(ax, ay, az, predAngle);
    }

    // Extrapolate camera position in WORLD space so rotating far from origin never
    // gets misinterpreted as a huge view-space translation (-C * R).
    const double prevCx = invPrevV[12], prevCy = invPrevV[13], prevCz = invPrevV[14];
    const double currCx = invCurrV[12], currCy = invCurrV[13], currCz = invCurrV[14];
    double dcx = (currCx - prevCx) * static_cast<double>(alpha);
    double dcy = (currCy - prevCy) * static_cast<double>(alpha);
    double dcz = (currCz - prevCz) * static_cast<double>(alpha);
    const double shiftLen = std::sqrt(dcx * dcx + dcy * dcy + dcz * dcz);
    if (std::isfinite(maxTranslation)) {
        const double maxShift = static_cast<double>(std::max(0.0f, maxTranslation));
        if (shiftLen > maxShift && shiftLen > 1e-9) {
            const double scale = maxShift / shiftLen;
            dcx *= scale;
            dcy *= scale;
            dcz *= scale;
        }
    } else if (!(maxTranslation > 0.0f)) {
        dcx = dcy = dcz = 0.0;
    }
    const double predCx = currCx + dcx;
    const double predCy = currCy + dcy;
    const double predCz = currCz + dcz;

    // Apply extrapolated rotation in view space: predR = currR * stepR (row-vector basis),
    // then rebuild view-space translation strictly from world position: outT = -predC * predR.
    Mat4d outV = currV;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 3; ++k) {
                sum += currV[static_cast<size_t>(r * 4 + k)] * stepR[static_cast<size_t>(k * 3 + c)];
            }
            outV[static_cast<size_t>(r * 4 + c)] = sum;
        }
    }
    for (int c = 0; c < 3; ++c) {
        outV[static_cast<size_t>(12 + c)] = -(predCx * outV[static_cast<size_t>(0 + c)] +
                                              predCy * outV[static_cast<size_t>(4 + c)] +
                                              predCz * outV[static_cast<size_t>(8 + c)]);
    }

    pred.worldToView = toFloat(outV);
    return pred;
}

static CameraState extrapolate(const CameraState& prev,
                               const CameraState& curr,
                               float alpha,
                               float angularAlpha,
                               float maxAngleDeg,
                               float maxTranslation)
{
    if (!std::isfinite(alpha) || alpha <= 0.0f) {
        return curr;
    }

    const Mat4d prevV = toDouble(prev.worldToView);
    const Mat4d currV = toDouble(curr.worldToView);
    Mat4d invPrevV{};
    Mat4d invCurrV{};
    if (!invertD(prevV, invPrevV) || !invertD(currV, invCurrV)) {
        return curr;
    }

    // Relative rotation delta in view space: dR = prevR^T * currR
    const Mat4d rel = mulD(invPrevV, currV);
    const double skewLen = std::hypot(rel[6] - rel[9], rel[8] - rel[2], rel[1] - rel[4]);
    const double rawAngle = std::atan2(skewLen, rel[0] + rel[5] + rel[10] - 1.0);
    return extrapolatePrecomputed(currV, invCurrV, invPrevV, rel, skewLen, rawAngle,
                                  curr.viewToClip, alpha, angularAlpha,
                                  maxAngleDeg, maxTranslation);
}

CameraState predictCamera(const CameraState& prev, const CameraState& curr,
                          float alpha, float maxAngleDeg, float maxTranslation)
{
    return extrapolate(prev, curr, alpha, alpha, maxAngleDeg, maxTranslation);
}

double CameraPredictor::Axis::update(double sample, double dt)
{
    // Two-stage continuous-time adaptive exponential (One Euro prefilter into a
    // rate-adaptive second-stage smoother). Strictly dt-invariant across frame-rate
    // swings and guaranteed overshoot-free on flicks, stops, and reversals.
    const auto gain = [dt](double hz) {
        return 1.0 - std::exp(-2.0 * kPi * hz * dt);
    };
    if (!initialized) {
        last = sample;
        smooth = sample;
        derivative = 0.0;
        initialized = true;
    }
    derivative += gain(4.0) * ((sample - last) / dt - derivative);
    last = sample;
    const double absDeriv = std::abs(derivative);
    smooth += gain(5.0 + 0.20 * absDeriv) * (sample - smooth);
    const double residual = smooth - velocity;
    const double blend = std::clamp((std::abs(residual) - 0.5) / 1.0, 0.0, 1.0);
    velocity += gain(12.0 + 30.0 * blend + 0.08 * absDeriv) * residual;
    return velocity;
}

CameraState CameraPredictor::update(const CameraState& camera, double timeSeconds,
                                    double leadSeconds, float maxAngleDeg, float maxTranslation)
{
    Mat4d inverse{};
    if (!std::isfinite(timeSeconds) || !isFinite(camera.viewToClip) ||
        !invertD(toDouble(camera.worldToView), inverse)) {
        reset();
        return camera;
    }
    const double dt = timeSeconds - time_;
    const Mat4d prevInverse = prevInverse_;
    const bool restart = !valid_ || dt < 0.0001 || dt > 0.1;
    prevInverse_ = inverse;
    time_ = timeSeconds;
    valid_ = true;
    if (restart) {
        for (auto& axis : axes_) axis = {};
        return camera;
    }

    // Relative rotation delta in view space: dR = prevR^T * currR = invPrevV * currV.
    const Mat4d currV = toDouble(camera.worldToView);
    const Mat4d rel = mulD(prevInverse, currV);
    const double skew[] = {rel[6] - rel[9], rel[8] - rel[2], rel[1] - rel[4]};
    const double length = std::hypot(skew[0], skew[1], skew[2]);
    const double angle = std::atan2(length, rel[0] + rel[5] + rel[10] - 1.0);
    if (angle > kPi / 4) {
        for (auto& axis : axes_) axis = {};
        return camera;
    }
    double along = 0.0;
    const double speed = angle / dt;
    for (int i = 0; i < 3; ++i) {
        const double direction = length > 1e-9 ? skew[i] / length : 0.0;
        along += direction * axes_[i].update(direction * speed, dt);
    }
    if (!std::isfinite(leadSeconds) || leadSeconds <= 0.0) {
        return camera;
    }
    // Only predict along the observed turn. Never coast through a stop,
    // reverse the turn, or exceed the unfiltered extrapolation.
    const double scale = speed > 1e-6 ? std::clamp(along / speed, 0.0, 1.0) : 0.0;
    const float alpha = static_cast<float>(leadSeconds / dt);
    return extrapolatePrecomputed(currV, inverse, prevInverse, rel, length, angle,
                                  camera.viewToClip, alpha, static_cast<float>(alpha * scale),
                                  maxAngleDeg, maxTranslation);
}

} // namespace open_reflex
