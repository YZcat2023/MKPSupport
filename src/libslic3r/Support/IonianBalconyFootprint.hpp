#ifndef slic3r_IonianBalconyFootprint_hpp_
#define slic3r_IonianBalconyFootprint_hpp_

#include <array>
#include <cmath>
#include <cstddef>

namespace Slic3r {

// Local XY in mm: +X points away from the shared platform's edge. Negative X
// deliberately overlaps the platform so polygon union can erase the seam.
// The only flare is at the attachment; the body has constant width and the
// tip is a semicircle tangent to its two straight sides.
struct IonianBalconyFootprint {
    struct XY { double x, y; };
    static constexpr std::size_t arc_segments = 32;
    static constexpr std::size_t shoulder_segments = 16;
    static constexpr std::size_t arc_start = shoulder_segments + 1;
    std::array<XY, arc_segments + 2 * shoulder_segments + 3> outline{};
    bool valid = false;

    static IonianBalconyFootprint make(double radius, double body_length,
                                      double overlap, double root_half_width,
                                      double flare_length)
    {
        IonianBalconyFootprint result;
        if (!std::isfinite(radius) || !std::isfinite(body_length) || !std::isfinite(overlap) ||
            !std::isfinite(root_half_width) || !std::isfinite(flare_length) ||
            !(radius > 0. && body_length > flare_length && overlap > 0. &&
              root_half_width >= radius && flare_length >= 0.))
            return result;
        if (!std::isfinite(body_length + radius))
            return result;

        auto &p = result.outline;
        for (std::size_t i = 0; i <= shoulder_segments; ++i) {
            const double t = double(i) / shoulder_segments;
            const double blend = t * t * t * (10. + t * (-15. + 6. * t));
            const double x = -overlap + (overlap + flare_length) * t;
            const double y = root_half_width + (radius - root_half_width) * blend;
            p[i] = {x, -y};
            p[p.size() - 1 - i] = {x, y};
        }
        p[arc_start] = {body_length, -radius};
        constexpr double pi = 3.14159265358979323846;
        for (std::size_t i = 1; i < arc_segments; ++i) {
            const double a = pi * (double(i) / arc_segments - 0.5);
            p[arc_start + i] = {body_length + radius * std::cos(a), radius * std::sin(a)};
        }
        p[arc_start + arc_segments] = {body_length, radius};
        result.valid = true;
        return result;
    }
};

} // namespace Slic3r

#endif
