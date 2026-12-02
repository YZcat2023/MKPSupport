#ifndef slic3r_NonplanarBandBacking_hpp_
#define slic3r_NonplanarBandBacking_hpp_

#include "ClipperUtils.hpp"
#include "ExtrusionEntityCollection.hpp"
#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <array>
#include <set>
#include <typeinfo>

namespace Slic3r::NonplanarBandBacking {

// All inputs describe model extrusion, not nominal infill polygons or support
// material. An unbacked candidate never contributes coverage to the next layer.
struct LayerInput {
    ExPolygons domain;
    Polygons sparse_bead_coverage;
    Polylines candidates;
    double height = 0.;
    double bead_width = 0.;
};

// Propagated trees may share exactly the same trunk. Keep its first
// traversal, including when a later tree traverses it in reverse.
inline Polylines unique_branch_traversals(Polylines candidates)
{
    std::set<std::array<coord_t, 4>> seen;
    Polylines result;
    for (auto &line : candidates) {
        Points run;
        for (size_t i = 1; i < line.points.size(); ++i) {
            const auto &a = line.points[i - 1], &b = line.points[i];
            if (a == b) continue;
            const auto forward = std::array<coord_t, 4>{a.x(), a.y(), b.x(), b.y()};
            const auto reverse = std::array<coord_t, 4>{b.x(), b.y(), a.x(), a.y()};
            if (!seen.insert(std::min(forward, reverse)).second) {
                if (!run.empty()) result.emplace_back(std::move(run));
                run.clear();
                continue;
            }
            if (run.empty()) run.push_back(a);
            run.push_back(b);
        }
        if (!run.empty()) result.emplace_back(std::move(run));
    }
    return result;
}

inline Polylines verified_branches(const LayerInput &input, const ExPolygons *previous)
{
    Polylines branches;
    const Polygons &coverage = input.sparse_bead_coverage;
    if (previous && !previous->empty() && !input.domain.empty() &&
        !input.candidates.empty() && std::isfinite(input.height) &&
        std::isfinite(input.bead_width) && input.height > 0. &&
        input.bead_width >= input.height) {
        // At most 45 degrees of lateral growth per deposited layer. Domain
        // and candidates are centerline geometry; the caller must inset the
        // domain by the actual bead radius and exclude the shell volume.
        // Geometry outside the scan bounds plus the maximum growth distance
        // cannot contribute a supported centerline. Crop before expanding a
        // potentially very large union of sparse infill and previous branches.
        const auto growth = scale_(input.height);
        const auto bounds = get_extents(input.candidates);
        if (!bounds.defined) return branches;
        const Polygons local_window{bounds.inflated(growth + 2.).polygon()};
        const auto local_previous = intersection_ex(*previous, local_window);
        if (local_previous.empty()) return branches;
        auto supported = intersection_ex(input.domain,
            offset_ex(local_previous, growth, jtRound));
        // Existing sparse infill already supplies coverage. Do not deposit
        // a second branch down its centerline, but retain junction overlap
        // at the edge of each original bead.
        if (!supported.empty() && !coverage.empty()) {
            const auto core = offset_ex(union_ex(coverage),
                -scale_(0.15 * input.bead_width), jtRound);
            if (!core.empty()) supported = diff_ex(supported, core);
        }
        if (!supported.empty()) {
            branches = intersection_pl(input.candidates, to_polygons(supported));
            const double min_length = scale_(input.bead_width);
            branches.erase(std::remove_if(branches.begin(), branches.end(),
                [min_length](const Polyline &p) { return p.length() < min_length; }),
                branches.end());
        }
    }
    return branches;
}

// The caller supplies a committed, bead-inset footprint for this exact layer
// and region. For internal solid fill it must already be intersected with
// the vertical-shell provenance (not the entire internal-solid surface).
// nullopt means keep the original entity, including its fitted arcs.
inline std::optional<ExtrusionPaths> trim_planar_path(const ExtrusionPath &path,
                                                      const ExPolygons &footprint)
{
    if (footprint.empty() || path.z_contoured || path.calligraphy ||
        path.is_force_no_extrusion() || !(path.mm3_per_mm > 0.) ||
        path.polyline.points.size() < 2 ||
        std::any_of(path.polyline.points.begin(), path.polyline.points.end(),
            [](const Point3 &p) { return p.z() != 0; }))
        return std::nullopt;

    const auto role = path.role();
    if (role != erPerimeter && role != erExternalPerimeter && role != erOverhangPerimeter && role != erSolidInfill &&
        role != erTopSolidInfill && role != erBottomSurface && role != erBridgeInfill)
        return std::nullopt;

    const Polygons mask = to_polygons(footprint);
    const Polyline source = path.polyline.to_polyline();
    if (intersection_pl(source, mask).empty()) return std::nullopt;

    ExtrusionPaths result;
    Points run;
    const auto flush = [&] {
        if (run.size() >= 2) {
            ExtrusionPath retained(path);
            retained.polyline = Polyline3(Polyline(std::move(run)));
            result.push_back(std::move(retained));
        }
        run.clear();
    };
    // Clipper does not promise output order or direction. Reconstruct it one
    // straight source segment at a time, coalescing adjacent retained pieces.
    const auto &pts = source.points;
    for (size_t i = 1; i < pts.size(); ++i) {
        const Point &a = pts[i - 1], &b = pts[i];
        if (a == b) continue;
        const Vec2d vector = (b - a).cast<double>();
        const auto along = [&](const Point &p) { return vector.dot((p - a).cast<double>()); };
        auto parts = diff_pl(Polyline(a, b), mask);
        parts.erase(std::remove_if(parts.begin(), parts.end(),
            [](const Polyline &p) { return p.points.size() < 2; }), parts.end());
        for (auto &part : parts)
            if (along(part.points.back()) < along(part.points.front()))
                std::reverse(part.points.begin(), part.points.end());
        std::sort(parts.begin(), parts.end(), [&](const Polyline &l, const Polyline &r) {
            return along(l.points.front()) < along(r.points.front());
        });
        for (const auto &part : parts) {
            if (!run.empty() && run.back() != part.points.front()) flush();
            auto begin = part.points.begin();
            if (!run.empty()) ++begin;
            run.insert(run.end(), begin, part.points.end());
        }
        if (run.empty() || run.back() != b) flush();
    }
    flush();
    // Two nearby cuts can leave a short isolated bead between deposited
    // shell paths. Remove only fragments created by this trim, with both
    // ends at the cut, not short original paths or a surviving open end.
    const auto cut_neighborhood = offset_ex(footprint, scale_(0.015), jtRound);
    const auto at_cut = [&](const Point &p) {
        return std::any_of(cut_neighborhood.begin(), cut_neighborhood.end(),
            [&](const ExPolygon &area) { return area.contains(p, true); });
    };
    const bool originally_closed = source.first_point() == source.last_point();
    result.erase(std::remove_if(result.begin(), result.end(), [&](const ExtrusionPath &part) {
        if (!originally_closed && (part.first_point() == source.first_point() ||
                                   part.last_point() == source.last_point()))
            return false;
        return part.polyline.length() < scale_(path.width) &&
            at_cut(part.first_point()) && at_cut(part.last_point());
    }), result.end());
    return result;
}

// Prepare a replacement collection without mutating the live layer. No result
// means keep the original entity; an empty result means complete coverage.
struct TrimMasks {
    ExPolygons walls;
    ExPolygons added_solid;
    ExPolygons top_skin;
    ExPolygons bottom_skin;
};

inline std::optional<ExtrusionEntityCollection> prepare_trim(
    const ExtrusionEntity &source, const TrimMasks &masks)
{
    const auto trim = [&](const ExtrusionPath &p) {
        const ExPolygons &mask = p.role() == erSolidInfill ? masks.added_solid :
            p.role() == erTopSolidInfill ? masks.top_skin :
            (p.role() == erBottomSurface || p.role() == erBridgeInfill) ? masks.bottom_skin : masks.walls;
        return trim_planar_path(p, mask);
    };
    ExtrusionEntityCollection output;
    output.no_sort = true;
    output.set_reverse();
    if (const auto *group = dynamic_cast<const ExtrusionEntityCollection *>(&source)) {
        bool changed = false;
        output.no_sort = group->no_sort;
        for (const auto *child : group->entities) {
            auto replacement = prepare_trim(*child, masks);
            changed |= replacement.has_value();
            if (!replacement)
                output.append(*child);
            else if (!replacement->empty()) {
                if (dynamic_cast<const ExtrusionEntityCollection *>(child))
                    output.append(std::move(*replacement));
                else
                    // A split leaf produces sibling paths, not a new island
                    // container. The perimeter exporter expects leaves here.
                    output.append(replacement->entities);
            }
        }
        if (!changed) return std::nullopt;
    } else if (typeid(source) == typeid(ExtrusionPath)) {
        auto replacement = trim(static_cast<const ExtrusionPath &>(source));
        if (!replacement) return std::nullopt;
        for (auto &p : *replacement) output.append(std::move(p));
    } else {
        const ExtrusionPaths *paths = nullptr;
        if (typeid(source) == typeid(ExtrusionLoop)) {
            const auto &loop = static_cast<const ExtrusionLoop &>(source);
            // This loop relies on infill-first scheduling. A split leaf
            // cannot currently encode that dependency, so preserve the loop.
            if (loop.print_after_infill) return std::nullopt;
            paths = &loop.paths;
        } else if (typeid(source) == typeid(ExtrusionMultiPath))
            paths = &static_cast<const ExtrusionMultiPath &>(source).paths;
        if (!paths) return std::nullopt;
        bool changed = false;
        for (const auto &p : *paths) {
            auto replacement = trim(p);
            changed |= replacement.has_value();
            if (!replacement)
                output.append(p);
            else
                for (auto &part : *replacement) output.append(std::move(part));
        }
        if (!changed) return std::nullopt;
    }
    return output;
}

// Check the entire candidate, including its interior. A run
// crossing an unbacked spot is not eligible simply because both ends touch.
inline bool run_has_backing(const Polyline &run, const ExPolygons &backed,
                            double scaled_tolerance)
{
    if (run.points.size() < 2 || backed.empty() ||
        !std::isfinite(scaled_tolerance) || scaled_tolerance < 0.)
        return false;
    // Use geometric clipping instead of a discrete sample gap. The tolerance
    // is the caller's validated bridge allowance, not bead thickness.
    const auto allowed = scaled_tolerance > 0. ?
        offset_ex(backed, scaled_tolerance, jtRound) : backed;
    const auto missing = diff_pl(run, to_polygons(allowed));
    return std::none_of(missing.begin(), missing.end(), [](const Polyline &p) {
        return p.length() > 1.;
    });
}

// Clip all contact lines on a layer in one operation rather than
// reconstructing the same Clipper input once per scanline.
struct ContactSpans {
    Polylines backed;
    bool complete = false;
};

inline ContactSpans verified_contact_spans(const Polylines &runs, const ExPolygons &backed)
{
    if (runs.empty()) return {{}, true};
    if (backed.empty()) return {};
    const auto missing = diff_pl(runs, backed);
    const bool complete = std::none_of(missing.begin(), missing.end(), [](const Polyline &line) {
        return line.length() > 1.;
    });
    return {complete ? runs : intersection_pl(runs, to_polygons(backed)), complete};
}

// Construct both replacement trees before committing either. The coverage
// mask is the caller's verified XY section of the replacement shell volume,
// not the union of its projections over unrelated Z levels.
struct PreparedLayerReplacement {
    ExtrusionEntityCollection perimeters;
    ExtrusionEntityCollection fills;
};

inline std::optional<PreparedLayerReplacement> prepare_layer_replacement(
    const ExtrusionEntityCollection &perimeters, const ExtrusionEntityCollection &fills,
    const ExPolygons &verified_shell_section, const ExPolygons &vertical_shell_added_solid,
    ExtrusionPaths shell, ExtrusionEntityCollection branches, bool bottom = false)
{
    // A band may be owned by a higher layer than the old geometry it
    // replaces. Equally, the branches can start below the shell entirely.
    if (verified_shell_section.empty() && shell.empty() && branches.empty())
        return std::nullopt;
    const auto added_solid = intersection_ex(verified_shell_section, vertical_shell_added_solid);
    auto new_perimeters = prepare_trim(perimeters, TrimMasks{verified_shell_section, {}, {}, {}});
    auto new_fills = prepare_trim(fills, bottom ?
        TrimMasks{{}, added_solid, {}, verified_shell_section} :
        TrimMasks{{}, added_solid, verified_shell_section, {}});
    PreparedLayerReplacement result{
        new_perimeters ? std::move(*new_perimeters) : ExtrusionEntityCollection(perimeters),
        new_fills ? std::move(*new_fills) : ExtrusionEntityCollection(fills)
    };
    if (!shell.empty()) {
        ExtrusionEntityCollection ordered_shell;
        ordered_shell.no_sort = true;
        ordered_shell.set_reverse();
        ordered_shell.append(std::move(shell));
        result.perimeters.append(std::move(ordered_shell));
    }
    if (!branches.empty()) result.fills.append(std::move(branches));
    return result;
}

// Keep trim-only, shell-only and root-only layers in one transaction.
struct LayerEdit {
    ExtrusionEntityCollection *perimeters = nullptr;
    ExtrusionEntityCollection *fills = nullptr;
    const ExPolygons *added_solid = nullptr;
    ExPolygons section;
    ExtrusionPaths shell;
    ExtrusionEntityCollection branches;
    bool bottom = false;
};

inline bool stage_replacement(std::vector<LayerEdit> &edits, const std::function<void()> &cancel,
                              bool commit)
{
    // Reject an incomplete edit set before consuming or copying its paths.
    if (std::none_of(edits.begin(), edits.end(), [](const auto &e) { return !e.shell.empty(); }) ||
        std::any_of(edits.begin(), edits.end(), [](const auto &e) {
            return !e.perimeters || !e.fills || !e.added_solid;
        })) return false;

    std::vector<std::optional<PreparedLayerReplacement>> prepared;
    prepared.reserve(edits.size());
    for (auto &edit : edits) {
        cancel();
        prepared.push_back(prepare_layer_replacement(*edit.perimeters, *edit.fills,
            edit.section, *edit.added_solid, std::move(edit.shell), std::move(edit.branches), edit.bottom));
    }
    cancel();
    if (commit) {
        // Do not cancel between layers: roots, replacement beads and trim
        // masks must become visible to the exporter together.
        for (size_t i = 0; i < edits.size(); ++i)
            if (prepared[i]) {
                *edits[i].perimeters = std::move(prepared[i]->perimeters);
                *edits[i].fills = std::move(prepared[i]->fills);
            }
    }
    return true;
}

} // namespace Slic3r::NonplanarBandBacking

#endif
