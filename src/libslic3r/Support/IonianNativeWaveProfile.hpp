#pragma once

namespace Slic3r::IonianNativeWaveProfile {
// dennisklappe/OrcaSlicer-WaveOverhangs, 0e44f2b, PrintConfig.cpp.
inline constexpr double reference_nozzle_mm = 0.4;
inline constexpr double reference_bead_area = 0.15; // mm^3/mm
inline constexpr double line_spacing_mm = 0.35;

constexpr double bead_area(double nozzle_mm)
{
    const double ratio = nozzle_mm / reference_nozzle_mm;
    return reference_bead_area * ratio * ratio;
}
}
