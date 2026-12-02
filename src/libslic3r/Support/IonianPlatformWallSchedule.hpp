#ifndef slic3r_IonianPlatformWallSchedule_hpp_
#define slic3r_IonianPlatformWallSchedule_hpp_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace Slic3r {

// Shared by the contact platform and wiping balcony. Z coordinates are in mm.
// The wall band is placed top-down so its last pass meets the roof exactly.
// The wave skin must supply the entire first wall footprint at bottom_z().
struct IonianPlatformWallSchedule {
    static constexpr double nozzle_fraction = 0.60;
    static constexpr double default_min_height = 3.0;
    static constexpr std::size_t default_min_layers = 12;

    bool valid = false;
    double layer_height = 0.;
    double last_z = 0.;
    std::size_t count = 0;
    std::vector<double> print_z;

    double bottom_z() const { return valid ? last_z - count * layer_height : 0.; }

    static IonianPlatformWallSchedule make(double nozzle_diameter, double wall_top_z,
                                           std::size_t min_layers = default_min_layers,
                                           double min_height = default_min_height)
    {
        IonianPlatformWallSchedule result;
        const double height = nozzle_fraction * nozzle_diameter;
        if (!(height > 0.) || !std::isfinite(height) || !std::isfinite(wall_top_z) ||
            min_height < 0. || !std::isfinite(min_height))
            return result;

        // Like top/bottom shell thickness: honor BOTH minimums and only
        // schedule complete layers. Round exact multiples against FP noise.
        const double ratio = min_height / height;
        const double rounding = 16. * std::numeric_limits<double>::epsilon() * ratio;
        const double height_layers = std::ceil(ratio - rounding);
        if (!std::isfinite(height_layers) || height_layers >= double(result.print_z.max_size()))
            return result;
        const std::size_t count = std::max(min_layers, static_cast<std::size_t>(height_layers));
        if (count > result.print_z.max_size() || wall_top_z < count * height)
            return result;

        result.valid = true;
        result.layer_height = height;
        result.last_z = wall_top_z;
        result.count = count;
        result.print_z.resize(count);
        for (std::size_t i = 0; i < count; ++i)
            result.print_z[i] = wall_top_z - (count - i - 1) * height;
        return result;
    }
};

// The top of the shared skin is the bottom of the first wall extrusion.
// Reserve physical space before choosing the last actual column/head layer.
// In particular, never round independent wall layers onto model layer indices.
struct IonianPlatformStackSchedule {
    IonianPlatformWallSchedule walls;
    std::vector<double> roof_print_z;
    double wave_print_z = 0.;
    double wave_layer_height = 0.;
    bool valid = false;

    double anchor_print_z() const { return wave_print_z - wave_layer_height; }

    // The ordinary interface above interface_bottom_z is already generated.
    // End the walls at that physical boundary without inserting another roof.
    static IonianPlatformStackSchedule under_preserved_interface(double nozzle, double interface_bottom_z,
        std::size_t min_wall_layers, double min_wall_height, double wave_layer_height, double minimum_anchor_z)
    {
        IonianPlatformStackSchedule stack;
        if (!std::isfinite(minimum_anchor_z) || minimum_anchor_z < 0. ||
            !std::isfinite(wave_layer_height) || !(wave_layer_height > 0.))
            return stack;
        stack.walls = IonianPlatformWallSchedule::make(nozzle, interface_bottom_z, min_wall_layers, min_wall_height);
        if (!stack.walls.valid || stack.walls.bottom_z() - wave_layer_height < minimum_anchor_z - 1e-9)
            return stack;
        stack.wave_print_z = stack.walls.bottom_z();
        stack.wave_layer_height = wave_layer_height;
        stack.valid = true;
        return stack;
    }

    static IonianPlatformStackSchedule make(double nozzle, double panel_top_z,
                                             double roof_layer_height, std::size_t roof_layers,
                                             std::size_t min_wall_layers, double min_wall_height,
                                             double wave_layer_height, double minimum_anchor_z)
    {
        if (!std::isfinite(panel_top_z) || !std::isfinite(roof_layer_height) || !(roof_layer_height > 0.) ||
            roof_layers == 0 || roof_layers > std::vector<double>{}.max_size())
            return {};
        auto stack = under_preserved_interface(nozzle, panel_top_z - roof_layers * roof_layer_height,
            min_wall_layers, min_wall_height, wave_layer_height, minimum_anchor_z);
        if (!stack.valid) return stack;
        stack.roof_print_z.resize(roof_layers);
        for (std::size_t i = 0; i < roof_layers; ++i)
            stack.roof_print_z[i] = panel_top_z - (roof_layers - i - 1) * roof_layer_height;
        stack.valid = true;
        return stack;
    }
};

} // namespace Slic3r

#endif
