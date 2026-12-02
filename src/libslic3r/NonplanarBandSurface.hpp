#ifndef slic3r_NonplanarBandSurface_hpp_
#define slic3r_NonplanarBandSurface_hpp_

#include <Eigen/Core>
#include <Eigen/Geometry>
#include <algorithm>
#include <array>
#include <optional>
#include <map>
#include <vector>

namespace Slic3r::NonplanarBandSurface {

using Vec2d = Eigen::Vector2d;
using Vec3d = Eigen::Vector3d;

enum class Side { Top, Bottom };

inline bool eligible(const std::array<Vec3d, 3> &facet, Side side)
{
    const Vec3d normal = (facet[1] - facet[0]).cross(facet[2] - facet[0]);
    const double length = normal.norm();
    const double facing = side == Side::Top ? normal.z() : -normal.z();
    constexpr double cos30 = 0.86602540378443865;
    return std::isfinite(length) && length > 0. && facing >= cos30 * length;
}

// Separate patches at steep faces and at vertex-only contacts. A failed
// patch must not force a disconnected, otherwise printable patch to fall back.
inline std::vector<std::vector<size_t>> shallow_patches(
    const std::vector<std::array<Vec3d, 3>> &facets, Side side)
{
    using Vertex = std::array<double, 3>;
    using Edge = std::array<Vertex, 2>;
    const auto vertex = [](const Vec3d &p) { return Vertex{p.x(), p.y(), p.z()}; };
    const size_t unused = facets.size();
    std::vector<size_t> parent(facets.size(), unused);
    const auto root = [&parent](size_t i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    };
    std::map<Edge, size_t> seen;
    for (size_t i = 0; i < facets.size(); ++i) {
        const auto &f = facets[i];
        if (!eligible(f, side) || !std::all_of(f.begin(), f.end(),
            [](const Vec3d &p) { return p.allFinite(); })) continue;
        parent[i] = i;
        for (size_t j = 0; j < 3; ++j) {
            Edge edge{vertex(f[j]), vertex(f[(j+1)%3])};
            if (edge[1] < edge[0]) std::swap(edge[0], edge[1]);
            auto [old, inserted] = seen.emplace(edge, i);
            if (!inserted) parent[root(i)] = root(old->second);
        }
    }
    std::vector<std::vector<size_t>> patches;
    std::vector<size_t> patch_for_root(facets.size(), unused);
    for (size_t i = 0; i < facets.size(); ++i) {
        if (parent[i] == unused) continue;
        auto &id = patch_for_root[root(i)];
        if (id == unused) {
            id = patches.size();
            patches.emplace_back();
        }
        patches[id].push_back(i);
    }
    return patches;
}

// Keep the original facet orientation and XYZ positions. Adjacent bands own
// disjoint interiors; a facet exactly on a shared horizontal boundary belongs
// to the lower band.
inline std::vector<Vec3d> clip_facet(const std::array<Vec3d, 3> &facet, Side side,
                                     double bottom_z, double top_z,
                                     bool preselected_shell = false)
{
    if (!(bottom_z < top_z)) return {};
    if (preselected_shell) {
        // The original model face passed the 30-degree test. An offset
        // seam may change the local slope, but must not create a hole.
        // Discard inverted/degenerate offset faces instead.
        const double z_normal = (facet[1] - facet[0]).cross(facet[2] - facet[0]).z();
        if (!std::isfinite(z_normal) || !(side == Side::Top ? z_normal > 0. : z_normal < 0.))
            return {};
    } else if (!eligible(facet, side)) {
        return {};
    }
    if (facet[0].z() <= bottom_z && facet[1].z() <= bottom_z && facet[2].z() <= bottom_z)
        return {};

    std::vector<Vec3d> polygon(facet.begin(), facet.end());
    auto clip = [&polygon](double plane, bool keep_above) {
        if (polygon.empty()) return;
        std::vector<Vec3d> next;
        const auto inside = [=](const Vec3d &p) { return keep_above ? p.z() >= plane : p.z() <= plane; };
        const Vec3d *a = &polygon.back();
        for (const Vec3d &b : polygon) {
            if (inside(*a) != inside(b) && a->z() != plane && b.z() != plane) {
                Vec3d p = *a + (b - *a) * ((plane - a->z()) / (b.z() - a->z()));
                p.z() = plane;
                next.push_back(p);
            }
            if (inside(b)) next.push_back(b);
            a = &b;
        }
        polygon.swap(next);
    };
    clip(bottom_z, true);
    clip(top_z, false);
    if (polygon.size() < 3) return {};
    return polygon;
}

// Intersect a convex facet fragment with a straight XY scan line. The
// intersections carry the real surface heights, not the current layer Z.
// Half-open crossings prevent a shared vertex being counted twice.
inline std::optional<std::array<Vec3d, 2>> scan_fragment(
    const std::vector<Vec3d> &polygon, const Vec2d &scan_normal, double scan_offset)
{
    if (polygon.size() < 3) return std::nullopt;
    std::array<Vec3d, 2> endpoints;
    size_t count = 0;
    const Vec3d *a = &polygon.back();
    for (const Vec3d &b : polygon) {
        const double da = scan_normal.dot(a->head<2>()) - scan_offset;
        const double db = scan_normal.dot(b.head<2>()) - scan_offset;
        if ((da < 0.) != (db < 0.)) {
            if (count == endpoints.size()) return std::nullopt;
            endpoints[count++] = *a + (b - *a) * (da / (da - db));
        }
        a = &b;
    }
    if (count != 2 || (endpoints[1] - endpoints[0]).squaredNorm() <= 1e-16)
        return std::nullopt;
    return endpoints;
}

// Stitch only matching XYZ endpoints. A gap in XY is an excluded region;
// coincident XY at different Z is a different shell, not a join.
inline std::vector<std::vector<Vec3d>> stitch_scan(
    std::vector<std::array<Vec3d, 2>> segments, const Vec2d &scan_normal)
{
    constexpr double tolerance2 = 1e-12;
    const Vec2d tangent(-scan_normal.y(), scan_normal.x());
    const auto position = [&tangent](const Vec3d &p) { return tangent.dot(p.head<2>()); };
    for (auto &segment : segments)
        if (position(segment[1]) < position(segment[0]))
            std::swap(segment[0], segment[1]);
    std::stable_sort(segments.begin(), segments.end(), [&](const auto &a, const auto &b) {
        return position(a[0]) < position(b[0]);
    });
    std::vector<std::vector<Vec3d>> runs;
    for (const auto &segment : segments) {
        bool handled = false;
        for (auto &run : runs) {
            // Shared edges can be reported by more than one facet.
            if ((run.back() - segment[1]).squaredNorm() <= tolerance2 &&
                run.size() >= 2 && (run[run.size()-2] - segment[0]).squaredNorm() <= tolerance2) {
                handled = true;
                break;
            }
            if ((run.back() - segment[0]).squaredNorm() <= tolerance2) {
                run.push_back(segment[1]);
                handled = true;
                break;
            }
        }
        if (!handled) runs.push_back({segment[0], segment[1]});
    }
    return runs;
}
// Distances into the material, measured along the outward unit normal.
// The final boundary is exactly the requested shell thickness.
inline std::optional<std::array<double, 5>> shell_depths(double total, double nozzle)
{
    const double outer = 0.1 * nozzle;
    if (!std::isfinite(total) || !std::isfinite(nozzle) || !(outer > 0. && outer < total))
        return std::nullopt;
    const double inner = (total - outer) / 3.;
    return std::array<double, 5>{0., outer, outer + inner, outer + 2.*inner, total};
}

// Offset surface points into the solid for the four pass tops. The caller
// supplies a consistent normal field across facet seams.
inline std::optional<std::array<Vec3d, 4>> shell_pass_tops(
    const Vec3d &surface, const Vec3d &outward, double total, double nozzle)
{
    const auto depths = shell_depths(total, nozzle);
    const double norm = outward.norm();
    if (!depths || !surface.allFinite() || !std::isfinite(norm) || !(norm > 0.))
        return std::nullopt;
    const Vec3d n = outward / norm;
    std::array<Vec3d, 4> tops;
    for (size_t i = 0; i < tops.size(); ++i)
        tops[i] = surface - (*depths)[i] * n;
    return tops;
}

// Build four nested surfaces with shared offset vertices. Use only the
// selected shallow patch in the normal field; a bordering steep facet
// must not pull the offset surface outside the region being rebuilt.
inline std::array<std::vector<std::array<Vec3d, 3>>,5> shell_surfaces(
    const std::vector<std::array<Vec3d, 3>> &facets, Side side, double total, double nozzle)
{
    std::array<std::vector<std::array<Vec3d, 3>>,5> shells;
    const auto depths = shell_depths(total, nozzle);
    if (!depths) return shells;
    using Key = std::array<double,3>;
    const auto key = [](const Vec3d &v) { return Key{v.x(),v.y(),v.z()}; };
    std::map<Key,Vec3d> normals;
    for (const auto &f : facets) {
        if (!eligible(f,side)) continue;
        const Vec3d face = (f[1]-f[0]).cross(f[2]-f[0]);
        for (const auto &v : f)
            normals.try_emplace(key(v),Vec3d::Zero()).first->second += face;
    }
    for (const auto &f : facets) {
        if (!eligible(f,side)) continue;
        const auto a = shell_pass_tops(f[0], normals.at(key(f[0])), total, nozzle);
        const auto b = shell_pass_tops(f[1], normals.at(key(f[1])), total, nozzle);
        const auto c = shell_pass_tops(f[2], normals.at(key(f[2])), total, nozzle);
        if (!a || !b || !c) continue;
        for (size_t i=0;i<a->size();++i)
            shells[i].push_back({(*a)[i],(*b)[i],(*c)[i]});
        // The fifth surface is the inside boundary of the deepest bead,
        // not another printable pass. Branch tips must target this surface.
        shells.back().push_back({
            f[0] - depths->back()*normals.at(key(f[0])).normalized(),
            f[1] - depths->back()*normals.at(key(f[1])).normalized(),
            f[2] - depths->back()*normals.at(key(f[2])).normalized()});
    }
    return shells;
}

// Slice one convex tetrahedron of the matched outer/inner shell volume.
// Keep a degenerate tangent point/edge out of a two-dimensional trim mask.
inline std::vector<Vec2d> tetrahedron_section(const std::array<Vec3d, 4> &tetra, double z)
{
    if (!std::isfinite(z) || !std::all_of(tetra.begin(), tetra.end(),
        [](const Vec3d &p) { return p.allFinite(); })) return {};
    if (std::abs((tetra[1]-tetra[0]).cross(tetra[2]-tetra[0]).dot(tetra[3]-tetra[0])) <= 1e-12)
        return {};
    std::vector<Vec2d> points;
    for (size_t i = 0; i < tetra.size(); ++i) {
        const auto &a = tetra[i];
        if (std::abs(a.z()-z) <= 1e-10) points.push_back(a.head<2>());
        for (size_t j = i+1; j < tetra.size(); ++j) {
            const auto &b = tetra[j];
            if ((a.z() < z && b.z() > z) || (a.z() > z && b.z() < z))
                points.push_back(a.head<2>() + (b-a).head<2>() * ((z-a.z())/(b.z()-a.z())));
        }
    }
    std::vector<Vec2d> unique;
    for (const auto &p : points)
        if (std::none_of(unique.begin(), unique.end(), [&p](const Vec2d &q) {
            return (p-q).squaredNorm() < 1e-18;
        })) unique.push_back(p);
    if (unique.size() < 3) return {};
    Vec2d center = Vec2d::Zero();
    for (const auto &p : unique) center += p;
    center /= double(unique.size());
    std::sort(unique.begin(), unique.end(), [&center](const Vec2d &a, const Vec2d &b) {
        return std::atan2(a.y()-center.y(), a.x()-center.x()) <
               std::atan2(b.y()-center.y(), b.x()-center.x());
    });
    return unique;
}

// Split a matched outer/inner triangular slab with consistent diagonals at
// shared edges. Lexicographic outer vertex ordering is independent of winding.
inline std::array<std::array<Vec3d, 4>, 3> shell_slab_tetrahedra(
    const std::array<Vec3d, 3> &outer, const std::array<Vec3d, 3> &inner)
{
    std::array<size_t, 3> order{0, 1, 2};
    std::sort(order.begin(), order.end(), [&outer](size_t a, size_t b) {
        for (int axis = 0; axis < 3; ++axis) {
            if (outer[a][axis] < outer[b][axis]) return true;
            if (outer[a][axis] > outer[b][axis]) return false;
        }
        return a < b;
    });
    const auto a = order[0], b = order[1], c = order[2];
    return {{
        {outer[a], outer[b], outer[c], inner[c]},
        {outer[a], outer[b], inner[b], inner[c]},
        {outer[a], inner[a], inner[b], inner[c]}
    }};
}

struct SurfaceBand {
    double bottom_z;
    double top_z;
    std::vector<std::vector<Vec3d>> runs;
};

// Generate separate passes for each height interval. A common XY raster origin
// keeps the spacing stable at band boundaries. Facets never join across bands.
inline std::vector<SurfaceBand> generate_bands(
    const std::vector<std::array<Vec3d, 3>> &facets, Side side,
    const std::vector<double> &boundaries, const Vec2d &normal, double spacing,
    bool preselected_shell = false)
{
    std::vector<SurfaceBand> bands;
    if (boundaries.size() < 2 || !(spacing > 0.) || !std::isfinite(spacing) ||
        !normal.allFinite() || normal.squaredNorm() <= 1e-16)
        return bands;
    for (size_t i = 0; i < boundaries.size(); ++i)
        if (!std::isfinite(boundaries[i]) || (i && boundaries[i] <= boundaries[i-1]))
            return {};
    const Vec2d unit = normal.normalized();
    using Segment = std::array<Vec3d, 2>;
    std::vector<std::map<long long, std::vector<Segment>>> scans(boundaries.size() - 1);
    for (const auto &facet : facets) {
        if (!preselected_shell && !eligible(facet, side)) continue;
        const double lo = std::min({facet[0].z(), facet[1].z(), facet[2].z()});
        const double hi = std::max({facet[0].z(), facet[1].z(), facet[2].z()});
        auto first_top = std::lower_bound(boundaries.begin()+1, boundaries.end(), lo);
        for (auto top = first_top; top != boundaries.end() && *(top-1) < hi; ++top) {
            const auto polygon = clip_facet(facet, side, *(top-1), *top, preselected_shell);
            if (polygon.empty()) continue;
            auto extent = std::minmax_element(polygon.begin(), polygon.end(),
                [&unit](const Vec3d &a, const Vec3d &b) {
                    return unit.dot(a.head<2>()) < unit.dot(b.head<2>());
                });
            const auto begin = static_cast<long long>(std::ceil(unit.dot(extent.first->head<2>()) / spacing - 0.5));
            const auto end = static_cast<long long>(std::floor(unit.dot(extent.second->head<2>()) / spacing - 0.5));
            for (auto row = begin; row <= end; ++row)
                if (auto segment = scan_fragment(polygon, unit, (row + 0.5)*spacing))
                    scans[size_t(top - boundaries.begin() - 1)][row].push_back(*segment);
        }
    }
    for (size_t i = 0; i < scans.size(); ++i) {
        SurfaceBand band{boundaries[i], boundaries[i+1], {}};
        for (auto &entry : scans[i]) {
            auto runs = stitch_scan(std::move(entry.second), unit);
            for (auto &run : runs) band.runs.emplace_back(std::move(run));
        }
        if (!band.runs.empty()) bands.emplace_back(std::move(band));
    }
    return bands;
}
struct ShellRasterPass {
    double thickness;
    std::vector<SurfaceBand> bands;
};

// Order the generated surfaces by deposition: deepest first, exposed skin
// last. Band intervals partition the actual physical Z of each surface.
inline std::vector<ShellRasterPass> raster_shell(
    const std::vector<std::array<Vec3d,3>> &facets, Side side,
    double total, double nozzle, const std::vector<double> &boundaries,
    const Vec2d &scan_normal, double spacing,
    const std::array<double, 4> *spacing_by_depth = nullptr)
{
    const auto depths = shell_depths(total, nozzle);
    if (!depths) return {};
    const auto surfaces = shell_surfaces(facets, side, total, nozzle);
    std::vector<ShellRasterPass> passes;
    for (size_t index = surfaces.size() - 1; index > 0; --index) {
        // Nozzle follows the upper boundary of each bead. On a downward
        // face the inward boundary is above the outward boundary; following
        // the outward surface would deposit the full bead outside the shell.
        const size_t nozzle_surface = side == Side::Top ? index - 1 : index;
        const double row_spacing = spacing_by_depth ? (*spacing_by_depth)[index - 1] : spacing;
        auto bands = generate_bands(surfaces[nozzle_surface], side, boundaries, scan_normal, row_spacing, true);
        // Partial shell candidates cannot authorize removal of old paths.
        if (bands.empty()) return {};
        passes.push_back({(*depths)[index] - (*depths)[index-1], std::move(bands)});
    }
    return passes;
}

// Sample the contact boundary in XY at the candidate branch locations.
// Use the lowest opposing surface so an internal branch cannot pass through
// a nearer shell to reach another ceiling above it.
inline std::optional<Vec3d> shell_contact_from_below(
    const Vec3d &root, const std::vector<std::array<Vec3d,3>> &inner_boundary,
    double maximum_rise)
{
    if (!root.allFinite() || !std::isfinite(maximum_rise) || !(maximum_rise > 0.))
        return std::nullopt;
    std::optional<Vec3d> contact;
    for (const auto &f : inner_boundary) {
        const Vec3d n = (f[1]-f[0]).cross(f[2]-f[0]);
        if (!n.allFinite() || !(n.z() > 1e-12)) continue;
        const Vec2d a = f[1].head<2>()-f[0].head<2>();
        const Vec2d b = f[2].head<2>()-f[0].head<2>();
        const Vec2d q = root.head<2>()-f[0].head<2>();
        const double u = (q.x()*b.y()-q.y()*b.x())/n.z();
        const double v = (a.x()*q.y()-a.y()*q.x())/n.z();
        if (u < -1e-9 || v < -1e-9 || u+v > 1.+1e-9) continue;
        const double z = f[0].z()+u*(f[1].z()-f[0].z())+v*(f[2].z()-f[0].z());
        if (z > root.z() && z-root.z() <= maximum_rise && (!contact || z < contact->z()))
            contact = Vec3d(root.x(),root.y(),z);
    }
    return contact;
}

// Assign contacts to the last existing model layer below them. Do not
// seed on the next layer: a branch printed there could intersect the shell.
inline std::optional<size_t> shell_contact_layer(double contact_z, const std::vector<double> &print_z,
                                                 double max_gap)
{
    if (!std::isfinite(contact_z) || !std::isfinite(max_gap) || !(max_gap > 0.))
        return std::nullopt;
    const auto above = std::upper_bound(print_z.begin(), print_z.end(), contact_z + 1e-9);
    if (above == print_z.begin()) return std::nullopt;
    const auto below = above - 1;
    if (contact_z - *below > max_gap) return std::nullopt;
    return size_t(below - print_z.begin());
}

// Conservative coverage for trial replacement of an individual original path
// segment. Both ends must be within the same candidate segment's swept radius;
// convexity then guarantees coverage of the entire original segment. Split an
// original at candidate boundaries before making a replacement decision.
inline bool segment_covered(const std::array<Vec3d, 2> &original,
                            const std::array<Vec3d, 2> &candidate, double radius)
{
    if (!(radius > 0.) || !std::isfinite(radius)) return false;
    const Vec3d delta = candidate[1] - candidate[0];
    const double length2 = delta.squaredNorm();
    if (!(length2 > 1e-16)) return false;
    for (const Vec3d &point : original) {
        const Vec3d from_start = point - candidate[0];
        const double t = std::clamp(from_start.dot(delta) / length2, 0., 1.);
        if (!( (from_start - t * delta).squaredNorm() <= radius * radius))
            return false;
    }
    return true;
}
// Project an original wall location along Z. First select the nearest
// surface, including ineligible facets, so a steep face cannot be bypassed
// in favor of a different shallow shell behind it.
inline std::optional<Vec3d> project_wall_sample(
    const Vec3d &source, const std::vector<std::array<Vec3d, 3>> &facets,
    Side side, double max_z_delta)
{
    if (!source.allFinite() || !(max_z_delta >= 0.) || !std::isfinite(max_z_delta))
        return std::nullopt;
    constexpr double eps = 1e-9;
    const auto uv = source.head<2>();
    double nearest = max_z_delta + eps;
    std::optional<Vec3d> hit;
    bool blocked = false;
    for (const auto &f : facets) {
        const Vec2d a = f[1].head<2>() - f[0].head<2>();
        const Vec2d b = f[2].head<2>() - f[0].head<2>();
        const Vec2d q = uv - f[0].head<2>();
        const double det = a.x() * b.y() - a.y() * b.x();
        if (std::abs(det) <= eps) continue;
        const double u = (q.x() * b.y() - q.y() * b.x()) / det;
        const double v = (a.x() * q.y() - a.y() * q.x()) / det;
        if (u < -eps || v < -eps || u + v > 1. + eps) continue;
        const double z = f[0].z() + u * (f[1].z() - f[0].z()) + v * (f[2].z() - f[0].z());
        const double distance = side == Side::Top ? z - source.z() : source.z() - z;
        if (distance < -eps || distance > max_z_delta + eps || distance > nearest + eps)
            continue;
        if (distance < nearest - eps) {
            nearest = distance;
            blocked = false;
        }
        if (!eligible(f, side)) blocked = true;
        hit = Vec3d(source.x(), source.y(), z);
    }
    return blocked ? std::nullopt : hit;
}
struct ProjectedWallSpan {
    double begin;
    double end;
    std::array<Vec3d, 2> surface;
};

// Partition the source segment wherever its vertical projection enters or
// leaves a facet, crosses the depth window, or changes its nearest surface.
// This leaves unowned intervals explicit instead of accepting a whole edge
// from endpoint/midpoint samples.
inline std::vector<ProjectedWallSpan> project_wall_segment(
    const std::array<Vec3d, 2> &source, const std::vector<std::array<Vec3d, 3>> &facets,
    Side side, double depth)
{
    constexpr double eps = 1e-9;
    struct Hit { double lo, hi, d0, dd; bool shallow; };
    std::vector<Hit> hits;
    std::vector<double> cuts{0., 1.};
    if (!(depth > 0.) || !std::isfinite(depth) ||
        !source[0].allFinite() || !source[1].allFinite())
        return {};
    for (const auto &f : facets) {
        const Vec2d a = f[1].head<2>() - f[0].head<2>();
        const Vec2d b = f[2].head<2>() - f[0].head<2>();
        const double det = a.x()*b.y() - a.y()*b.x();
        if (std::abs(det) <= eps) continue;
        const auto uv = [&](const Vec3d &p) {
            const Vec2d q = p.head<2>() - f[0].head<2>();
            return Vec2d((q.x()*b.y()-q.y()*b.x())/det,
                         (a.x()*q.y()-a.y()*q.x())/det);
        };
        const Vec2d uv0 = uv(source[0]), uv1 = uv(source[1]);
        const auto distance = [&](const Vec3d &p, const Vec2d &bc) {
            const double dz = f[0].z() + bc.x()*(f[1].z()-f[0].z()) +
                              bc.y()*(f[2].z()-f[0].z()) - p.z();
            return side == Side::Top ? dz : -dz;
        };
        const double d0 = distance(source[0], uv0), d1 = distance(source[1], uv1);
        double lo = 0., hi = 1.;
        const auto clip = [&](double first, double last) {
            const double delta = last - first;
            if (std::abs(delta) <= eps) return first >= -eps;
            const double crossing = -first / delta;
            if (delta > 0.) lo = std::max(lo, crossing);
            else hi = std::min(hi, crossing);
            return hi > lo + eps;
        };
        if (!clip(uv0.x(),uv1.x()) || !clip(uv0.y(),uv1.y()) ||
            !clip(1.-uv0.sum(),1.-uv1.sum()) || !clip(d0,d1) || !clip(depth-d0,depth-d1))
            continue;
        hits.push_back({lo, hi, d0, d1-d0, eligible(f,side)});
        cuts.push_back(lo);
        cuts.push_back(hi);
    }
    for (size_t i = 0; i < hits.size(); ++i)
        for (size_t j = 0; j < i; ++j) {
            const double slope = hits[i].dd - hits[j].dd;
            if (std::abs(slope) <= eps) continue;
            const double t = (hits[j].d0 - hits[i].d0) / slope;
            if (t > std::max(hits[i].lo,hits[j].lo) && t < std::min(hits[i].hi,hits[j].hi))
                cuts.push_back(t);
        }
    std::sort(cuts.begin(),cuts.end());
    std::vector<ProjectedWallSpan> spans;
    for (size_t i = 1; i < cuts.size(); ++i) {
        const double lo = cuts[i-1], hi = cuts[i];
        if (hi <= lo + eps) continue;
        const double mid = 0.5*(lo+hi);
        const Hit *nearest = nullptr;
        double distance = depth + 1.;
        bool blocked = false;
        for (const auto &hit : hits) {
            if (mid < hit.lo || mid > hit.hi) continue;
            const double d = hit.d0 + mid*hit.dd;
            if (d < distance - eps) {
                nearest = &hit;
                distance = d;
                blocked = !hit.shallow;
            } else if (std::abs(d-distance) <= eps && !hit.shallow)
                blocked = true;
        }
        if (!nearest || blocked) continue;
        const auto point = [&](double t) {
            Vec3d p = source[0]+t*(source[1]-source[0]);
            p.z() += (side == Side::Top ? 1. : -1.) * (nearest->d0+t*nearest->dd);
            return p;
        };
        spans.push_back({lo,hi,{point(lo),point(hi)}});
    }
    return spans;
}
struct WallReplacement {
    double begin;
    double end;
    std::array<Vec3d, 2> original;
    std::array<Vec3d, 2> surface;
    double volume;
};

// Stage only intervals whose source edge and projected surface both belong
// to this band. Volume is measured on the original extrusion; repositioning
// the line must not silently change the amount of material.
inline std::vector<WallReplacement> stage_wall_replacements(
    const std::array<Vec3d, 2> &source, const std::vector<ProjectedWallSpan> &spans,
    double bottom, double top, double volume_per_mm)
{
    std::vector<WallReplacement> result;
    const Vec3d delta = source[1] - source[0];
    const double total_volume = delta.norm() * volume_per_mm;
    if (!(top > bottom) || !(total_volume > 0.) || !std::isfinite(total_volume))
        return result;
    constexpr double epsilon = 1e-9;
    for (const auto &span : spans) {
        if (!(span.end > span.begin) || span.begin < 0. || span.end > 1.) continue;
        const Vec3d q = span.surface[1] - span.surface[0];
        double lo = 0., hi = 1.;
        const auto clip_z = [&](double z, double dz) {
            if (std::abs(dz) <= epsilon) return z > bottom && z <= top;
            const double a = (bottom-z)/dz, b = (top-z)/dz;
            lo = std::max(lo, std::min(a,b));
            hi = std::min(hi, std::max(a,b));
            return hi > lo + epsilon;
        };
        const double source_z = source[0].z() + span.begin * delta.z();
        if (!clip_z(source_z, (span.end-span.begin)*delta.z()) ||
            !clip_z(span.surface[0].z(), q.z()))
            continue;
        const double first = span.begin+(span.end-span.begin)*lo;
        const double last = span.begin+(span.end-span.begin)*hi;
        result.push_back({first,last,
            {source[0]+first*delta, source[0]+last*delta},
            {span.surface[0]+lo*q, span.surface[0]+hi*q},
            total_volume*(last-first)});
    }
    return result;
}
struct WallSpanPartition {
    std::vector<WallReplacement> replacements;
    std::vector<std::array<double, 2>> retained;
};

// Only accepted pieces go into the transaction. On conflicting ownership,
// preserve the source segment rather than emitting material twice.
inline WallSpanPartition partition_wall_segment(std::vector<WallReplacement> accepted)
{
    constexpr double eps = 1e-9;
    std::sort(accepted.begin(), accepted.end(), [](const auto &a, const auto &b) {
        return a.begin < b.begin;
    });
    WallSpanPartition result;
    double cursor = 0.;
    for (const auto &piece : accepted) {
        if (!(piece.begin >= 0. && piece.end <= 1. && piece.end > piece.begin &&
              piece.volume > 0. && std::isfinite(piece.volume)) || piece.begin < cursor - eps)
            return {{}, {{0., 1.}}};
        if (piece.begin > cursor + eps)
            result.retained.push_back({cursor, piece.begin});
        cursor = piece.end;
    }
    if (cursor < 1. - eps)
        result.retained.push_back({cursor, 1.});
    result.replacements = std::move(accepted);
    return result;
}
struct WallPass {
    std::array<Vec3d, 2> surface;
    std::vector<size_t> sources;
    double volume;
};

// Chain neighboring passes within one band, at most one piece per elevation.
// Both ends must correspond at each step. Keep individual source ownership
// until the final pass is accepted.
inline std::vector<WallPass> group_wall_passes(
    const std::vector<WallReplacement> &pieces, Side side, double max_xy, double max_layer_gap)
{
    std::vector<WallPass> pairs;
    if (!(max_xy > 0. && max_layer_gap > 0.) ||
        !std::isfinite(max_xy) || !std::isfinite(max_layer_gap))
        return pairs;
    std::vector<bool> used(pieces.size(), false);
    const auto elevation = [](const WallReplacement &p) { return 0.5*(p.original[0].z()+p.original[1].z()); };
    const auto valid = [](const WallReplacement &p) {
        return std::isfinite(p.volume) && p.volume > 0. &&
            p.surface[0].allFinite() && p.surface[1].allFinite() &&
            (p.surface[1]-p.surface[0]).squaredNorm() > 1e-12 &&
            p.original[0].allFinite() && p.original[1].allFinite();
    };
    std::vector<size_t> order;
    for (size_t i = 0; i < pieces.size(); ++i)
        if (valid(pieces[i])) order.push_back(i);
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return side == Side::Top ? elevation(pieces[a]) < elevation(pieces[b]) :
                                   elevation(pieces[a]) > elevation(pieces[b]);
    });
    for (size_t pos = 0; pos < order.size(); ++pos) {
        const size_t first = order[pos];
        if (used[first]) continue;
        WallPass pass{pieces[first].surface, {first}, pieces[first].volume};
        size_t current = pos;
        while (current + 1 < order.size()) {
            size_t next = order.size();
            double best = max_xy * max_xy;
            double next_gap = max_layer_gap + 1.;
            const auto &a = pieces[order[current]].surface;
            for (size_t j = current + 1; j < order.size(); ++j) {
                const double dz = std::abs(elevation(pieces[order[current]]) - elevation(pieces[order[j]]));
                if (dz > max_layer_gap || dz > next_gap + 1e-6) break;
                if (dz <= 1e-6 || used[order[j]]) continue;
                const auto &b = pieces[order[j]].surface;
                const auto cost = [&](size_t k) {
                    return std::max((a[0]-b[k]).head<2>().squaredNorm(),
                                    (a[1]-b[1-k]).head<2>().squaredNorm());
                };
                const double score = std::min(cost(0),cost(1));
                if (score < best) { best = score; next = j; next_gap = dz; }
            }
            if (next == order.size()) break;
            const size_t index = order[next];
            pass.volume += pieces[index].volume;
            pass.sources.push_back(index);
            pass.surface = pieces[index].surface;
            current = next;
        }
        if (pass.sources.size() < 2 || !std::isfinite(pass.volume)) continue;
        for (size_t i : pass.sources) used[i] = true;
        pairs.push_back(std::move(pass));
    }
    return pairs;
}
// Follow the projected source tracks in alternating directions. A connection
// is printable only if its entire projection stays on the same eligible
// surface; gaps, steep transitions and shell jumps reject that connection.
inline std::vector<Vec3d> continuous_wall_run(
    const WallPass &pass, const std::vector<WallReplacement> &pieces,
    const std::vector<std::array<Vec3d, 3>> &facets, Side side,
    double bottom, double top)
{
    std::vector<Vec3d> run;
    constexpr double tolerance = 1e-5;
    const auto push = [&](const Vec3d &p) {
        if (run.empty() || (run.back()-p).norm() > tolerance) run.push_back(p);
    };
    for (size_t index : pass.sources) {
        auto ends = pieces[index].surface;
        if (!run.empty()) {
            const Vec3d previous = run.back();
            if ((ends[1]-previous).norm() < (ends[0]-previous).norm())
                std::swap(ends[0],ends[1]);
            if ((ends[0]-previous).norm() > tolerance) {
                const double start_z = side == Side::Top ?
                    std::min(previous.z(),ends[0].z())-0.02 :
                    std::max(previous.z(),ends[0].z())+0.02;
                Vec3d a = previous, b = ends[0];
                a.z() = b.z() = start_z;
                double cursor = 0.;
                const auto spans = project_wall_segment({a,b},facets,side,
                    std::abs(previous.z()-ends[0].z())+0.05);
                for (const auto &span : spans) {
                    if (std::abs(span.begin-cursor) > tolerance ||
                        (run.back()-span.surface[0]).norm() > tolerance ||
                        span.surface[1].z() < bottom-tolerance ||
                        span.surface[1].z() > top+tolerance)
                        return {};
                    push(span.surface[1]);
                    cursor = span.end;
                }
                if (cursor < 1.-tolerance || (run.back()-ends[0]).norm() > tolerance)
                    return {};
            }
        }
        push(ends[0]);
        push(ends[1]);
    }
    return run;
}

// Rasterize the strip between corresponding neighboring source tracks.
// Each row is separate: never extrude a turn or a link between rows.
inline std::vector<std::vector<Vec3d>> raster_wall_strip(
    const WallPass &pass, const std::vector<WallReplacement> &pieces,
    const std::vector<std::array<Vec3d, 3>> &facets, Side side,
    double bottom, double top, double spacing)
{
    std::vector<std::vector<Vec3d>> rows;
    std::map<long long, std::vector<std::array<Vec3d,2>>> fragments;
    if (!(spacing > 0.) || !(top > bottom)) return rows;
    for (size_t i=1; i<pass.sources.size(); ++i) {
        const auto &a=pieces[pass.sources[i-1]].surface;
        auto b=pieces[pass.sources[i]].surface;
        if ((a[0]-b[1]).head<2>().squaredNorm()+(a[1]-b[0]).head<2>().squaredNorm() <
            (a[0]-b[0]).head<2>().squaredNorm()+(a[1]-b[1]).head<2>().squaredNorm())
            std::swap(b[0],b[1]);
        const std::array<Vec3d,4> quad{a[0],a[1],b[1],b[0]};
        const double min_y=std::min({a[0].y(),a[1].y(),b[0].y(),b[1].y()});
        const double max_y=std::max({a[0].y(),a[1].y(),b[0].y(),b[1].y()});
        for(double y=(std::ceil(min_y/spacing-.5)+.5)*spacing; y<max_y; y+=spacing) {
            std::vector<double> xs;
            for(size_t j=0;j<quad.size();++j) {
                const auto &u=quad[j], &v=quad[(j+1)%quad.size()];
                if ((u.y()<y)!=(v.y()<y))
                    xs.push_back(u.x()+(v.x()-u.x())*(y-u.y())/(v.y()-u.y()));
            }
            if(xs.size()!=2) continue;
            std::sort(xs.begin(),xs.end());
            if(xs[1]-xs[0]<0.025) continue;
            const double z=side==Side::Top ? bottom-0.001 : top+0.001;
            const auto spans=project_wall_segment({Vec3d(xs[0],y,z),Vec3d(xs[1],y,z)},
                                                   facets,side,top-bottom+0.002);
            std::vector<Vec3d> line;
            for(const auto &span:spans) {
                if(line.empty()) line.push_back(span.surface[0]);
                else if((line.back()-span.surface[0]).norm()>1e-5) return {};
                line.push_back(span.surface[1]);
            }
            if(spans.empty() || spans.front().begin>1e-6 || spans.back().end<1.-1e-6)
                return {};
            auto &row=fragments[std::llround(y/spacing-.5)];
            for (size_t j=1;j<line.size();++j) row.push_back({line[j-1],line[j]});
        }
    }
    for (auto &row:fragments)
        for (auto &run:stitch_scan(std::move(row.second),Vec2d(0.,-1.)))
            rows.push_back(std::move(run));
    return rows;
}

} // namespace Slic3r::NonplanarBandSurface

#endif
