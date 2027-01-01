#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace open_reflex {

// Row-major 4x4 matrix using row-vector convention:
//   clip = worldPos * worldToView * viewToClip
// Translation lives in elements [12], [13], [14].
struct Mat4 {
    std::array<float, 16> m = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1
    };

    static Mat4 identity();
    float& at(int r, int c) { return m[static_cast<size_t>(r * 4 + c)]; }
    float at(int r, int c) const { return m[static_cast<size_t>(r * 4 + c)]; }
};

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct Vec4 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;
};

struct CameraState {
    Mat4 worldToView;
    Mat4 viewToClip;
};

// Matches the 128-byte async GPU matrix buffer layout:
//   offset  0 (64 B): targetToRendered (target clip -> rendered clip)
//   offset 64 (64 B): renderedToTarget (rendered clip -> target clip)
struct alignas(16) WarpMatrixBuffer {
    Mat4 targetToRendered;
    Mat4 renderedToTarget;
};
static_assert(sizeof(WarpMatrixBuffer) == 128, "WarpMatrixBuffer must be 128 bytes");

// Computes camera-relative matrices in double precision before narrowing to float32,
// avoiding catastrophic cancellation at large world coordinates.
// If either camera matrix is singular or non-finite, returns identity matrices and false.
bool buildWarpMatrices(const CameraState& target,
                       const CameraState& rendered,
                       WarpMatrixBuffer& out);

// Returns the relative rotation angle (degrees) between two worldToView orientations.
float relativeRotationDegrees(const Mat4& targetWorldToView,
                              const Mat4& renderedWorldToView);

// Transforms a row-vector Vec4 by a row-major Mat4.
Vec4 transform(const Vec4& v, const Mat4& m);

// Exact matrix multiply (a * b) in double precision, returning float32.
Mat4 multiply(const Mat4& a, const Mat4& b);

// Exact matrix inverse in double precision. Returns false if singular/non-finite.
bool invert(const Mat4& src, Mat4& dst);

// Returns true when all 16 elements are finite.
bool isFinite(const Mat4& m);

// Returns true when two worldToView matrices agree within eps per element.
bool nearlyEqual(const Mat4& a, const Mat4& b, float eps = 1e-6f);

// Constant-velocity pose extrapolation for late-latch camera prediction.
// `alpha` = fraction of the (curr - prev) interval to predict forward (clamped to maxAngleDeg/maxShift).
CameraState predictCamera(const CameraState& prev,
                          const CameraState& curr,
                          float alpha,
                          float maxAngleDeg = 12.0f,
                          float maxTranslation = 2.0f);

// One instance per camera. Supply monotonic seconds and reset on cuts.
// Filters angular velocity only. World translation keeps the linear model.
class CameraPredictor {
public:
    void reset() { *this = {}; }
    CameraState update(const CameraState& camera, double timeSeconds, double leadSeconds,
                       float maxAngleDeg = 12.0f, float maxTranslation = 2.0f);

private:
    struct Axis {
        double last{}, derivative{}, smooth{}, velocity{};
        bool initialized{};
        double update(double sample, double dt);
    };
    Axis axes_[3]{};
    std::array<double, 16> prevInverse_{};
    double time_{};
    bool valid_{};
};

} // namespace open_reflex
