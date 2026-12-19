#pragma once
#include "../common/frame_image.h"
#include <algorithm>
#include <cmath>
#include <array>

namespace facelogin {

// Compare a fixed grid in image coordinates. Normalizing by local contrast
// keeps a brighter exposure from winning simply because its edges are brighter.
struct CameraMotion {
    std::array<float, 48 * 48> previous{};
    int frames = 0, updates = 0;
    double sharpness = 0;
    void Add(const FrameImage& f, int left, int top, int width, int height) {
        if (width < 48 || height < 48 || left < 1 || top < 1 ||
            left + width >= f.nc() || top + height >= f.nr()) return;
        auto y = [&](int r, int c) {
            const auto& p = f(r,c);
            return .299f*p.red + .587f*p.green + .114f*p.blue;
        };
        double delta = 0, edge = 0, sum = 0, square = 0;
        for (int i = 0; i < 48*48; ++i) {
            int r = top + i/48*height/48, c = left + i%48*width/48;
            float v = y(r,c);
            delta += std::abs(v - previous[i]);
            previous[i] = v;
            sum += v;
            square += v*v;
            edge += std::abs(y(r,c+1)-y(r,c-1)) + std::abs(y(r+1,c)-y(r-1,c));
        }
        constexpr double n = 48*48;
        if (frames++ && delta/n >= 2.0) ++updates;
        sharpness += edge/n / std::sqrt(std::max(25., square/n - (sum/n)*(sum/n)));
    }
    double Quality() const { return frames ? sharpness/frames : 0; }
};

// Keep a one-pixel border for the gradient samples. A small or clipped
// region without a full grid is unavailable, not a perfectly flat image.
inline double RegionSharpness(const FrameImage& frame, long left, long top,
                              long right, long bottom) {
    left = std::max(1L, left);
    top = std::max(1L, top);
    right = std::min(frame.nc() - 2, right);
    bottom = std::min(frame.nr() - 2, bottom);
    if (right < left || bottom < top) return -1.0;
    CameraMotion sample;
    sample.Add(frame, left, top, right - left + 1, bottom - top + 1);
    return sample.frames ? sample.Quality() : -1.0;
}
} // namespace facelogin
