#ifndef slic3r_IonianSleeveFootprint_hpp_
#define slic3r_IonianSleeveFootprint_hpp_

#include "IonianSleeveSchedule.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include <functional>
#include <limits>
#include <utility>

namespace Slic3r {

struct IonianSleeveSlice {
    double print_z;
    ExPolygons required; // actual contact underside and, when present, the non-Wave wipe pad
    ExPolygons allowed;  // local envelope already clipped against model, bed and other supports
    double max_run_mm = std::numeric_limits<double>::infinity(); // additional bead-backing budget
};

// Plan a connected polygon corridor for a lowered capital. Sparse absolute-Z
// schedules are not accepted by the caller: every printable slab must appear.
// This validates XY ownership and slope only. Bead-level shell, brace and
// Lightning checks are still required before committing any support paths.
inline std::optional<std::vector<ExPolygons>> ionian_sleeve_footprints(
    double anchor_z, const ExPolygons &capital, const std::vector<IonianSleeveSlice> &slices,
    double resolution, const std::function<void(double, const char*)> &report = {},
    std::vector<ExPolygons> *accepted = nullptr)
{
    const auto fail = [&](double z, const char *reason) {
        if (report) report(z, reason);
        return std::nullopt;
    };
    if (!std::isfinite(anchor_z) || !std::isfinite(resolution) || resolution <= 0. ||
        slices.empty() || capital.empty()) return std::nullopt;
    constexpr double run_per_rise = 1.7320508075688772935; // cot(30 degrees)
    std::vector<double> runs;
    std::vector<ExPolygons> reachable_targets;
    if (accepted) {
        accepted->clear();
        reachable_targets.reserve(slices.size());
    }
    std::vector<ExPolygons> forward;
    runs.reserve(slices.size());
    forward.reserve(slices.size());
    double previous_z = anchor_z;
    for (const auto &slice : slices) {
        if (!std::isfinite(slice.print_z) || slice.print_z <= previous_z || slice.allowed.empty() ||
            std::isnan(slice.max_run_mm) || slice.max_run_mm < 0.)
            return std::nullopt;
        const double run = scale_(std::max(0., std::min((slice.print_z - previous_z) * run_per_rise, slice.max_run_mm) - resolution));
        runs.push_back(run);
        const auto &below = forward.empty() ? capital : forward.back();
        const auto reachable = run > 0. ? offset_ex(below, run, jtRound) : below;
        auto section = intersection_ex(reachable, slice.allowed);
        // A keepout can sever a thin neck. Offset reach alone must not start
        // a detached island on the other side of the keepout.
        section.erase(std::remove_if(section.begin(), section.end(), [&](const ExPolygon &part) {
            return area(intersection_ex(ExPolygons{part}, below)) <= 0.;
        }), section.end());
        if (section.empty()) return fail(slice.print_z, "no connected allowed section");
        if (accepted) {
            auto patch = intersection_ex(slice.required, section);
            // Unreachable levels remain with the existing support planner.
            if (area(patch) <= sqr(scale_(resolution))) patch.clear();
            reachable_targets.push_back(std::move(patch));
        } else if (!diff_ex(slice.required, section).empty())
            return fail(slice.print_z, "required patch outside reachable section");
        forward.push_back(std::move(section));
        previous_z = slice.print_z;
    }
    // Trim growth away from the vertically distributed target. Keep all the
    // legal backing within range, not only the shortest 2D path to a target.
    if (accepted && std::count_if(reachable_targets.begin(), reachable_targets.end(),
            [](const auto &patch) { return !patch.empty(); }) < 2)
        return fail(slices.back().print_z, "fewer than two reachable contact heights");
    ExPolygons above;
    for (size_t i = slices.size(); i-- > 0;) {
        auto need = accepted ? reachable_targets[i] : slices[i].required;
        if (accepted && above.empty() && !need.empty() && runs[i] > 0.) {
            // Reserve room for the terminal wall centerline and brace joint.
            // Intersection with forward[i] below bounds slope and keepouts;
            // the extra material is not an accepted contact patch.
            need = offset_ex(need, 0.5 * runs[i], jtRound);
        }
        if (!above.empty()) {
            const double run = runs[i + 1];
            need = union_ex(need, run > 0. ? offset_ex(above, run, jtRound) : above);
        }
        forward[i] = intersection_ex(forward[i], need);
        above = forward[i];
    }
    // The reverse trim can cut the attachment. Verify the final candidate
    // bottom-up rather than promoting a geometrically disconnected sleeve.
    for (size_t i = 0; i < forward.size(); ++i) {
        const auto &below = i == 0 ? capital : forward[i - 1];
        if (forward[i].empty()) {
            // Unneeded tail slices can be omitted, but not a missing stage
            // before a later contact.
            if (std::any_of(forward.begin() + i + 1, forward.end(), [](const auto &part) { return !part.empty(); }))
                return std::nullopt;
            forward.resize(i);
            break;
        }
        const auto reachable = runs[i] > 0. ? offset_ex(below, runs[i], jtRound) : below;
        const auto connected = [&](const ExPolygon &part) {
            return area(intersection_ex(ExPolygons{part}, below)) > 0.;
        };
        if (accepted) {
            auto &section = forward[i];
            section = intersection_ex(section, reachable);
            section.erase(std::remove_if(section.begin(), section.end(),
                [&](const ExPolygon &part) { return !connected(part); }), section.end());
            if (section.empty()) {
                forward.resize(i);
                break;
            }
            reachable_targets[i] = intersection_ex(reachable_targets[i], section);
            if (area(reachable_targets[i]) <= sqr(scale_(resolution))) reachable_targets[i].clear();
        } else {
            if (!std::all_of(forward[i].begin(), forward[i].end(), connected))
                return fail(slices[i].print_z, "reverse trim disconnected section");
            if (!diff_ex(forward[i], reachable).empty())
                return fail(slices[i].print_z, "reverse trim removed backing");
        }
    }
    if (forward.empty()) return std::nullopt;
    if (accepted) {
        reachable_targets.resize(forward.size());
        if (std::count_if(reachable_targets.begin(), reachable_targets.end(),
                [](const auto &patch) { return !patch.empty(); }) < 2)
            return fail(slices.back().print_z, "fewer than two contact heights after backing trim");
        *accepted = std::move(reachable_targets);
    }
    return forward;
}

} // namespace Slic3r

#endif
