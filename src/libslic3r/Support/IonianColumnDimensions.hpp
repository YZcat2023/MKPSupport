#ifndef slic3r_IonianColumnDimensions_hpp_
#define slic3r_IonianColumnDimensions_hpp_

#include <algorithm>
#include <cmath>

struct indexed_triangle_set;

namespace Slic3r {

indexed_triangle_set ionian_column_preview_mesh(double height, double radius, int flutes,
    double flute_depth, double base_height, double base_expansion);

// Shared by the slice planner and the paint-on column preview.
// Taper is the increase in shaft diameter per 100 mm of column height.
inline double ionian_shaft_radius(double base_diameter, double taper, double height)
{
    return 0.5 * (std::max(0., base_diameter) +
                  std::max(0., taper) * 0.01 * std::max(0., height));
}

// Keep the flute count constant along a shaft. Zero denotes a smooth column.
inline int ionian_shaft_flute_count(int base_count, double height)
{
    if (base_count <= 0) return 0;
    const int steps = int(std::floor(std::clamp(height, 0., 2000.) / 100.));
    return std::min(96, std::clamp(base_count, 6, 96) + 5 * steps);
}

} // namespace Slic3r

#endif
