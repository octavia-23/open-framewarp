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

    double aug[4][8] = {};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            aug[r][c] = src[static_cast<size_t>(r * 4 + c)];
            aug[r][c + 4] = (r == c) ? 1.0 : 0.0;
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
        if (maxAbs < 1e-12) {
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
    const double trace = rel[0] + rel[5] + rel[10];
    const double cosTheta = std::clamp((trace - 1.0) * 0.5, -1.0, 1.0);
    return static_cast<float>(std::acos(cosTheta) * (180.0 / kPi));
}

CameraState predictCamera(const CameraState& prev,
                          const CameraState& curr,
                          float alpha,
                          float maxAngleDeg,
                          float maxTranslation)
{
    CameraState pred = curr;
    if (!std::isfinite(alpha) || alpha <= 0.0f) {
        return pred;
    }

    const Mat4d prevV = toDouble(prev.worldToView);
    const Mat4d currV = toDouble(curr.worldToView);
    Mat4d invPrevV{};
    if (!invertD(prevV, invPrevV)) {
        return pred;
    }

    // Relative rotation delta in view space: dR = prevR^T * currR
    const Mat4d rel = mulD(invPrevV, currV);
    const double trace = rel[0] + rel[5] + rel[10];
    const double cosTheta = std::clamp((trace - 1.0) * 0.5, -1.0, 1.0);
    const double rawAngle = std::acos(cosTheta);
    const double maxAngleRad = static_cast<double>(std::max(0.0f, maxAngleDeg)) * (kPi / 180.0);
    double predAngle = std::min(rawAngle * static_cast<double>(alpha), maxAngleRad);

    std::array<double, 9> stepR = {
        1.0, 0.0, 0.0,
        0.0, 1.0, 0.0,
        0.0, 0.0, 1.0
    };
    if (rawAngle > 1e-6 && predAngle > 1e-8) {
        double ax = rel[6] - rel[9];
        double ay = rel[8] - rel[2];
        double az = rel[1] - rel[4];
        const double len = std::sqrt(ax * ax + ay * ay + az * az);
        if (len > 1e-8) {
            ax /= len;
            ay /= len;
            az /= len;
            stepR = axisAngleToMat3(ax, ay, az, predAngle);
        }
    }

    // Extrapolate camera position in WORLD space so rotating far from origin never
    // gets misinterpreted as a huge view-space translation (-C * R).
    Mat4d invCurrV{};
    if (!invertD(currV, invCurrV)) {
        return pred;
    }
    const double prevCx = invPrevV[12], prevCy = invPrevV[13], prevCz = invPrevV[14];
    const double currCx = invCurrV[12], currCy = invCurrV[13], currCz = invCurrV[14];
    double dcx = (currCx - prevCx) * static_cast<double>(alpha);
    double dcy = (currCy - prevCy) * static_cast<double>(alpha);
    double dcz = (currCz - prevCz) * static_cast<double>(alpha);
    const double shiftLen = std::sqrt(dcx * dcx + dcy * dcy + dcz * dcz);
    const double maxShift = static_cast<double>(std::max(0.0f, maxTranslation));
    if (shiftLen > maxShift && shiftLen > 1e-9) {
        const double scale = maxShift / shiftLen;
        dcx *= scale;
        dcy *= scale;
        dcz *= scale;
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

} // namespace open_reflex
