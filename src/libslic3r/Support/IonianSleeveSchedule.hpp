#ifndef slic3r_IonianSleeveSchedule_hpp_
#define slic3r_IonianSleeveSchedule_hpp_

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace Slic3r {

// Values are in mm. An exterior target's run is its maximum distance
// outside the proposed horizontal capital footprint, not from the shaft axis.
struct IonianSleeveTarget {
    double bottom_z;
    double run;
};

// Select the highest real slice that is below every target and allows
// strictly more than 30 degrees from horizontal, including at the wipe pad.
// Targets must already be associated with one column by spatial ownership.
// This is a necessary slope check, not a collision or bearing check.
inline std::optional<double> ionian_sleeve_anchor_z(const std::vector<double> &sorted_z,
    const std::vector<IonianSleeveTarget> &targets, double minimum_z, double resolution)
{
    if (targets.empty() || !std::isfinite(minimum_z) || !std::isfinite(resolution) || resolution <= 0.)
        return std::nullopt;
    constexpr double rise_per_run = 0.577350269189625765; // tan(30 degrees)
    double latest_z = targets.front().bottom_z;
    for (const IonianSleeveTarget &target : targets) {
        if (!std::isfinite(target.bottom_z) || !std::isfinite(target.run) || target.run < 0.)
            return std::nullopt;
        // Leave a real-grid margin: do not accept equality after XY/Z rounding.
        latest_z = std::min(latest_z, target.bottom_z - target.run * rise_per_run - resolution);
    }
    auto next = std::upper_bound(sorted_z.begin(), sorted_z.end(), latest_z);
    if (next == sorted_z.begin() || *--next < minimum_z)
        return std::nullopt;
    return *next;
}

} // namespace Slic3r

#endif
