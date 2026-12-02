#include "Layer.hpp"

#include "ClipperUtils.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Polygon.hpp"
#include "Polyline.hpp"
#include "Print.hpp"
#include "PrintConfig.hpp"
#include "SLA/IndexedMesh.hpp"
#include "Surface.hpp"
#include "TriangleMesh.hpp"
#include "libslic3r.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

// MKPSupport Orca: native calligraphy.
//
// A shallow slope is printed, on a coarse layer, as one wall at the layer's nominal Z. The stair
// step left behind is the problem, and the fix is to spend several thinner passes over the same
// contour at intermediate heights instead of one thick pass. Those passes are produced here, in the
// slicing stage, from the mesh horizontal sections - not by rewriting G-code afterwards.
//
// Angles are measured from the build plate: a horizontal face is 0 deg, a vertical wall is 90 deg.
// The angle is measured at the midpoint of every segment of the wall, and the pass count follows
// that segment (a vertex sits on a corner, where "the" surface is whichever face wins the lookup):
//     min_angle  <= angle <  split_angle  -> 3 micro-layers
//     split_angle <= angle <= max_angle   -> 2 micro-layers
//     anything else                       -> the wall keeps its nominal layer height
// A loop that runs over a slope on one side and up a vertical face on the other therefore gets the
// micro-layer stack only over the slope, and is back at the full layer height as soon as it leaves
// it. One contiguous band always gets one pass count (the finer one, when its angle straddles the
// split): two arcs of different counts cannot be joined without a full-layer step in the middle.
//
// Geometry: every sub-pass walks the wall's own XY - the same line the full-height wall uses - and
// only its Z changes along the way. The band is grown by one transition length into the plain wall on
// each side and the wall is cut there, so the descent into the low heights and the climb back out
// happen on the straight wall before and after the feature, never on the surface being subdivided.

namespace Slic3r {

namespace {

struct P3
{
    double x, y, z;
};

static inline double dist3(const P3 &a, const P3 &b)
{
    const double dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx*dx + dy*dy + dz*dz);
}

// A set of contour segments in millimetres, indexed on a uniform grid.
struct Segment
{
    double ax, ay, bx, by;
};

struct Section
{
    double                                         cell = 2.0;
    std::vector<Segment>                           segments;
    std::unordered_map<uint64_t, std::vector<int>> grid;

    static inline uint64_t key(int ix, int iy)
    {
        return (uint64_t(uint32_t(ix)) << 32) | uint64_t(uint32_t(iy));
    }

    void append_contour(const Polygon &poly)
    {
        const Points &pts = poly.points;
        if (pts.size() < 2)
            return;
        for (size_t i = 0; i < pts.size(); ++i) {
            const Point &a = pts[i];
            const Point &b = pts[(i + 1) % pts.size()];
            Segment s{ unscale_(a.x()), unscale_(a.y()), unscale_(b.x()), unscale_(b.y()) };
            if (std::hypot(s.bx - s.ax, s.by - s.ay) > 1e-9)
                segments.push_back(s);
        }
    }

    void build()
    {
        grid.clear();
        grid.reserve(segments.size() * 2);
        for (int i = 0; i < int(segments.size()); ++i) {
            const Segment &s = segments[i];
            const int x0 = int(std::floor(std::min(s.ax, s.bx) / cell));
            const int x1 = int(std::floor(std::max(s.ax, s.bx) / cell));
            const int y0 = int(std::floor(std::min(s.ay, s.by) / cell));
            const int y1 = int(std::floor(std::max(s.ay, s.by) / cell));
            for (int x = x0; x <= x1; ++x)
                for (int y = y0; y <= y1; ++y)
                    grid[key(x, y)].push_back(i);
        }
    }

    bool nearest(double qx, double qy, double max_dist, double &ox, double &oy, double &od) const
    {
        bool      found = false;
        od = max_dist;
        const int radius = int(std::ceil(max_dist / cell)) + 1;
        const int cx = int(std::floor(qx / cell));
        const int cy = int(std::floor(qy / cell));
        for (int x = cx - radius; x <= cx + radius; ++x) {
            for (int y = cy - radius; y <= cy + radius; ++y) {
                auto it = grid.find(key(x, y));
                if (it == grid.end())
                    continue;
                for (int si : it->second) {
                    const Segment &s = segments[si];
                    const double dx = s.bx - s.ax, dy = s.by - s.ay;
                    const double len2 = dx*dx + dy*dy;
                    double t = len2 > 0. ? ((qx - s.ax)*dx + (qy - s.ay)*dy) / len2 : 0.;
                    t = std::min(1., std::max(0., t));
                    const double px = s.ax + t*dx, py = s.ay + t*dy;
                    const double d  = std::hypot(px - qx, py - qy);
                    if (d <= od) { od = d; ox = px; oy = py; found = true; }
                }
            }
        }
        return found;
    }
};

static void add_expolygons(const ExPolygons &polys, Section &sec)
{
    for (const ExPolygon &expoly : polys) {
        sec.append_contour(expoly.contour);
        for (const Polygon &hole : expoly.holes)
            sec.append_contour(hole);
    }
}

// Horizontal sections of the object mesh, sliced on demand and indexed for nearest-point queries.
class SectionCache
{
public:
    // `mesh_z_offset` converts a print height into a mesh height: the mesh handed in here may sit
    // above the plate for a rotated or scaled instance, see PrintObject::contour_z().
    SectionCache(const TriangleMesh &mesh, double mesh_z_offset)
        : m_mesh(mesh), m_offset(mesh_z_offset) {}

    // The section at print height `z`, inset by `inset` millimetres.
    const Section &section(double z, double inset)
    {
        const std::pair<int64_t, int64_t> key{ int64_t(std::llround(z * 1e4)), int64_t(std::llround(inset * 1e4)) };
        auto it = m_sections.find(key);
        if (it != m_sections.end())
            return it->second;

        ExPolygons polys = this->slice(z);
        if (inset > 1e-4 && !polys.empty())
            polys = shrink_ex(polys, float(scale_(inset)));
        Section sec;
        add_expolygons(polys, sec);
        sec.build();
        return m_sections.emplace(key, std::move(sec)).first->second;
    }

private:
    ExPolygons slice(double z)
    {
        auto it = m_slices.find(z);
        if (it != m_slices.end())
            return it->second;
        std::vector<ExPolygons> slices = m_mesh.slice({ z + m_offset });
        ExPolygons polys;
        if (!slices.empty())
            polys = std::move(slices.front());
        m_slices.emplace(z, polys);
        return polys;
    }

    const TriangleMesh &                           m_mesh;
    double                                         m_offset;
    std::map<double, ExPolygons>                   m_slices;
    std::map<std::pair<int64_t, int64_t>, Section> m_sections;
};

// Local surface angle at a wall point, in degrees from the build plate.
static bool surface_angle_at(const sla::IndexedMesh &imesh, double mesh_z_offset, const P3 &point,
                             double layer_height, double &angle_deg)
{
    const Vec3d q(point.x, point.y, point.z + mesh_z_offset);
    int         face = -1;
    Vec3d       closest;
    imesh.squared_distance(q, face, closest);
    if (face < 0)
        return false;
    if (std::abs(closest.z() - q.z()) > layer_height + 1e-4)
        return false;
    if (std::hypot(closest.x() - q.x(), closest.y() - q.y()) > 0.8)
        return false;
    const Vec3d  n    = imesh.normal_by_face_id(face);
    const double norm = n.norm();
    if (norm < 1e-12)
        return false;
    double nz = std::abs(n.z() / norm);
    nz = std::min(1., std::max(0., nz));
    angle_deg = std::acos(nz) * 180. / M_PI;
    return true;
}

// Nothing here reads the wall inset any more: every sub-pass keeps the wall's own XY and only its
// Z changes, so the bead walks along the same contour the full-height wall uses.

// Point at a given distance along a polyline, by arc length.
static P3 point_at(const std::vector<P3> &path, const std::vector<double> &lengths, double distance)
{
    double remaining = distance;
    for (size_t i = 0; i < lengths.size(); ++i) {
        if (remaining <= lengths[i] || i + 1 == lengths.size()) {
            const double t = lengths[i] > 0. ? std::min(1., remaining / lengths[i]) : 0.;
            const P3 &a = path[i], &b = path[i + 1];
            return { a.x + (b.x - a.x)*t, a.y + (b.y - a.y)*t, a.z + (b.z - a.z)*t };
        }
        remaining -= lengths[i];
    }
    return path.back();
}

// One key of a sub-pass Z profile: at arc parameter s (0 = arc start, 1 = arc end) the nozzle
// sits `frac` of a layer height above the layer bottom.
struct ZKey
{
    double s, frac;
};

// Boundaries that cut one layer into its sub-passes over one micro arc.
//
// A wall is not printed as flat rings stacked at different heights: every sub-pass is one continuous
// stroke whose Z changes along the wall, so the bead follows the surface like a brush stroke and the
// layer boundary inside the wall becomes a diagonal instead of a step.
//
// Boundary 0 is the layer bottom and boundary `passes` is the layer top. Pass k lays the bead between
// boundary k and boundary k + 1, so the passes tile the layer exactly: nothing sticks out above or
// below it, and a pass always rides on the solid bead the pass before it left, because it starts
// exactly where that bead ended.
//
// Boundary 1 is the calligraphy diagonal itself: the nominal layer height where the stroke starts,
// one sub-layer above the bottom across the whole band, and exactly on the layer bottom at the far
// end. It only ever goes down. A profile that climbs back to the nominal height at the tail is a
// step again, only a rounded one, and that climb is exactly the tail that curled up in the preview.
// The descent to the bottom happens on the plain wall past the band (key `exit` -> 1), where the
// feature is already behind the nozzle, which is what "transition on the straight wall, never on the
// surface being subdivided" means.
//
// The boundaries above it share what is left over boundary 1 at every station, fanned out evenly up
// to the flat layer top, so the layer is always cut into `passes` beads and the higher passes thin
// out exactly as the diagonal rises towards them.
static std::vector<std::vector<ZKey>> micro_profiles(int passes, double entry, double exit)
{
    const std::vector<ZKey> diagonal{ { 0., 1. }, { entry, 1. / double(passes) },
                                      { exit, 1. / double(passes) }, { 1., 0. } };
    std::vector<std::vector<ZKey>> prof;
    prof.reserve(size_t(std::max(passes, 0)) + 1);
    for (int k = 0; k <= passes; ++k) {
        std::vector<ZKey> boundary;
        if (k == 0) {
            boundary = { { 0., 0. }, { 1., 0. } };
        } else {
            // boundary k = diagonal * (1 - w) + layer top * w
            const double w = passes > 1 ? double(k - 1) / double(passes - 1) : 1.;
            boundary.reserve(diagonal.size());
            for (const ZKey &key : diagonal)
                boundary.push_back({ key.s, key.frac * (1. - w) + w });
        }
        prof.push_back(std::move(boundary));
    }
    return prof;
}

static double frac_at(const std::vector<ZKey> &prof, double s)
{
    if (prof.empty())
        return 1.;
    if (s <= prof.front().s)
        return prof.front().frac;
    for (size_t i = 1; i < prof.size(); ++i) {
        if (s <= prof[i].s) {
            const double span = prof[i].s - prof[i - 1].s;
            const double t    = span > 1e-12 ? (s - prof[i - 1].s) / span : 1.;
            return prof[i - 1].frac + (prof[i].frac - prof[i - 1].frac) * t;
        }
    }
    return prof.back().frac;
}

// How far the wall sits inside the layer slice it came from. Every sub-pass keeps that same inset
// from the contour of *its own height*, and that is what puts the bead on the surface at that height.
static double measure_wall_inset(const Section &reference, const std::vector<P3> &wall, double fallback)
{
    if (reference.segments.empty() || wall.size() < 3)
        return fallback;
    // The wall sits about one line width inside the slice boundary, so probing a few line widths is
    // enough; a wider probe only costs lookups and may lock onto an unrelated contour.
    const double        probe = std::min(5., std::max(0.5, fallback * 4.));
    std::vector<double> dists;
    dists.reserve(wall.size());
    for (const P3 &p : wall) {
        double nx = 0., ny = 0., d = 0.;
        if (!reference.nearest(p.x, p.y, probe, nx, ny, d))
            return fallback;
        dists.push_back(d);
    }
    std::sort(dists.begin(), dists.end());
    const double median = dists[dists.size() / 2];
    return std::min(3., std::max(0.02, median));
}

// Sub-passes of one micro arc, each with its own Z *and its own XY* along the wall.
//
// Subdividing the height alone does nothing: the three thin beads would all stand on the coarse
// contour, one above the other, and the stair step would stay exactly as coarse as before. Each bead
// therefore rides the section of its own height, cut with the wall's own inset, so going down the
// slope also means going out along the slope. The wall keeps the same polyline, so the mapping is a
// nearest-point lookup per sample and can never reorder the path.
//
// `entry_len` and `exit_len` are how much of the arc is plain wall at its two ends: the band was
// grown by the transition length before it got here. On a vertical wall the section of every height
// is the same, so the ramp spends its length moving only in Z - exactly the "transition on the
// straight wall, never on the surface being subdivided" the design asks for.
struct MicroPass
{
    std::vector<P3>    points;
    // Thickness of the bead under every point: the boundary above it minus the one below it. The
    // emitter declares that as the move's own height, so the preview draws the bead from the surface
    // it rests on up to the nozzle - a wedge - instead of a slab of one nominal sub-layer, and scales
    // the flow with it so width and volume stay what the G-code means.
    std::vector<float> heights;
};

// Sub-passes of one micro arc, each with its own Z *and its own XY* along the wall.
//
// Subdividing the height alone does nothing: the thin beads would all stand on the coarse contour,
// one above the other, and the stair step would stay exactly as coarse as before. Each bead therefore
// rides the section of its own height, cut with the wall's own inset, so going down the slope also
// means going out along the slope. The wall keeps the same polyline, so the mapping is a nearest-point
// lookup per sample and can never reorder the path.
//
// `entry_len` and `exit_len` are how much of the arc is plain wall at its two ends: the band was
// grown by the transition length before it got here. On a vertical wall the section of every height
// is the same, so the ramp spends its length moving only in Z - exactly the "transition on the
// straight wall, never on the surface being subdivided" the design asks for.
static bool build_micro_passes(const std::vector<P3> &coarse, double top_z, double layer_height, int passes,
                               double entry_len, double exit_len, SectionCache &sections, double inset,
                               int transition_segments, std::vector<MicroPass> &out)
{
    if (coarse.size() < 2 || layer_height <= 0. || passes < 2)
        return false;

    std::vector<double> lengths;
    lengths.reserve(coarse.size() - 1);
    double total = 0.;
    for (size_t i = 1; i < coarse.size(); ++i) {
        const double l = dist3(coarse[i - 1], coarse[i]);
        lengths.push_back(l);
        total += l;
    }
    if (total <= 1e-9)
        return false;

    // The lowest bead has to rest on the layer bottom. On the first layer that bottom is z = 0, which
    // the writer rejects as a runaway Z, so the slab is lifted to its lowest legal height and the fan
    // is scaled into what is left; every other layer is untouched.
    const double layer_bottom = std::max(0.1, top_z - layer_height);
    const double span         = top_z - layer_bottom;
    const double entry        = std::min(0.45, std::max(0., entry_len) / total);
    const double exit         = std::min(1., std::max(entry, 1. - std::max(0., exit_len) / total));
    if (span <= 1e-9)
        return false;

    // boundaries[0] is the layer bottom and boundaries[passes] the layer top; pass k lays the bead
    // between boundaries[k] and boundaries[k + 1].
    const std::vector<std::vector<ZKey>> boundaries = micro_profiles(passes, entry, exit);
    if (boundaries.size() < 2)
        return false;

    // Sample at every vertex (the wall is followed exactly) plus at every profile breakpoint, so a
    // change of slope in Z never cuts a corner in XY.
    std::vector<double> stations{ 0., total };
    double              acc = 0.;
    for (double l : lengths) {
        acc += l;
        stations.push_back(acc);
    }
    for (const std::vector<ZKey> &prof : boundaries)
        for (const ZKey &k : prof)
            stations.push_back(k.s * total);
    // The ramps are curves on a slope, not straight chords. A handful of chords over a three
    // millimetre ramp is a straight cut across a curved surface, so the ramp is sampled by distance
    // (one point every 0.2 mm) and the setting only adds to that when it asks for more.
    const double entry_dist = entry * total;
    const double exit_dist  = (1. - exit) * total;
    const double ramp_reach = std::max(entry_dist, exit_dist);
    const int    ramp_steps = std::max(transition_segments, int(std::ceil(ramp_reach / 0.2)));
    if (ramp_steps > 1) {
        for (int i = 1; i < ramp_steps; ++i) {
            stations.push_back(entry_dist * i / ramp_steps);
            stations.push_back(total - exit_dist * i / ramp_steps);
        }
    }
    std::sort(stations.begin(), stations.end());
    stations.erase(std::unique(stations.begin(), stations.end(),
                               [](double a, double b) { return std::abs(a - b) < 1e-9; }),
                   stations.end());

    // A wall with an odd number of passes is written zig-zag: every stroke starts and ends at the
    // same two points, so pass k+1 begins exactly where pass k stopped and the arc is printed
    // without a single travel. An even number cannot zig-zag: the passes run the same way, one after
    // the other over the same track, and the head travels back to the start of the arc between them,
    // which is also where the next pass has to begin to sit on top of the one before it.
    const bool alternate = (passes % 2) == 1;

    out.clear();
    out.reserve(size_t(passes));
    for (size_t k = 0; k + 1 < boundaries.size(); ++k) {
        MicroPass pass;
        pass.points.reserve(stations.size());
        pass.heights.reserve(stations.size());
        for (double d : stations) {
            P3           p    = point_at(coarse, lengths, d);
            const double s    = total > 0. ? d / total : 0.;
            const double top  = frac_at(boundaries[k + 1], s);
            const double low  = frac_at(boundaries[k], s);
            p.z = layer_bottom + top * span;
            // At the nominal height the bead *is* the plain wall, so it keeps the wall's own point and
            // the piece joins its neighbours exactly. Everywhere below it, ride the section of that
            // height: same inset, real surface, only then is the stair step actually cut in two.
            //
            // There is deliberately no cap on how far that moves: a sub-layer only moves by
            // layer_height / passes / tan(angle) - a fraction of a millimetre - and clipping it would
            // put the bead off the surface it is there to follow.
            if (top < 0.999) {
                double         nx = 0., ny = 0., dist = 0.;
                const Section &at_z = sections.section(p.z, inset);
                if (at_z.nearest(p.x, p.y, 5., nx, ny, dist)) {
                    p.x = nx;
                    p.y = ny;
                }
            }
            pass.points.push_back(p);
            pass.heights.push_back(float(std::max(0., top - low) * span));
        }
        // A reversed stroke carries its thickness with it, or the bead would be drawn on the wrong
        // side of the boundary it was cut against.
        if (alternate && (k % 2)) {
            std::reverse(pass.points.begin(), pass.points.end());
            std::reverse(pass.heights.begin(), pass.heights.end());
        }
        out.push_back(std::move(pass));
    }
    return !out.empty();
}

struct CalligraphyContext
{
    const PrintRegionConfig *cfg    = nullptr;
    const SurfaceCollection *slices = nullptr;   // the slice this layer's walls came from
    double                   top_z          = 0.;
    double                   height         = 0.;
    double                   fallback_inset = 0.5;
    double                   mesh_z_offset  = 0.;
    SectionCache            *sections       = nullptr;
    const sla::IndexedMesh  *imesh          = nullptr;
};

static bool rewrite_entity(ExtrusionEntity *&entity, CalligraphyContext &ctx);

static bool rewrite_collection(ExtrusionEntityCollection &collection, CalligraphyContext &ctx)
{
    bool changed = false;
    for (ExtrusionEntity *&entity : collection.entities)
        changed |= rewrite_entity(entity, ctx);
    return changed;
}

// ---------------------------------------------------------------------------------------------
// Which parts of a wall need micro-layers.
//
// A loop is not one slope or one vertical face: on a chamfered part it runs over the chamfer on one
// side and up a vertical face on the other. Judging the loop by its steepest point spends three
// passes on faces that need one, and a single slope drags every straight wall around it into the
// micro-layer stack. So the angle is measured at every vertex, each segment is given the pass count
// of its band (0 = plain wall at the nominal layer height), and the loop is cut into runs of equal
// pass count. Leaving a slope then ends the micro-layer stack right there and the wall continues at
// the full layer height.
// ---------------------------------------------------------------------------------------------

enum PassClass : int8_t
{
    pcPlain = 0,   // outside [min_angle, max_angle]: the wall keeps its nominal layer height
    pcTwo   = 2,   // at or above the split angle: two micro-layers
    pcThree = 3    // below the split angle: three micro-layers
};

struct SegRun
{
    size_t begin = 0;   // first segment index, inclusive
    size_t end   = 0;   // last segment index, inclusive
    int8_t value = pcPlain;
};

struct ArcRun
{
    size_t begin  = 0;  // first point index, inclusive
    size_t end    = 0;  // last point index, inclusive
    int    passes = 0;  // 0 = plain wall at the nominal layer height
};


static std::vector<SegRun> segment_runs(const std::vector<int8_t> &seg_class)
{
    std::vector<SegRun> runs;
    for (size_t i = 0; i < seg_class.size();) {
        size_t j = i;
        while (j + 1 < seg_class.size() && seg_class[j + 1] == seg_class[i])
            ++j;
        runs.push_back({ i, j, seg_class[i] });
        i = j + 1;
    }
    return runs;
}

static double run_length(const std::vector<P3> &pts, const SegRun &run)
{
    // run.end is the last segment of the run, inclusive: a run that is one segment long still has
    // the length of that segment. Counting one segment too few made a single-segment slope read as
    // zero length, and the smoothing then dropped it as a wobble.
    double len = 0.;
    for (size_t i = run.begin; i <= run.end && i + 1 < pts.size(); ++i)
        len += std::hypot(pts[i + 1].x - pts[i].x, pts[i + 1].y - pts[i].y);
    return len;
}

// A run shorter than a few line widths is more likely a wobble of the measured angle than a real
// change of the surface. Two kinds of wobble matter:
//
//   - a short run of *any* class wedged between two runs of another class. On a curved slope the
//     angle crosses the split angle again and again, so a genuinely continuous band came out as
//     alternating 2-pass / 3-pass runs, and every arc then got its own pair of entry and exit
//     ramps - which is why transition lines appeared in the middle of the region being subdivided.
//     A short run always takes the class of its neighbours (the longer one when they differ).
//   - a short *plain* gap inside a band, which must not split the band in two either.
//
// The merge repeats until nothing changes, so chains of short runs collapse into the long run next
// to them instead of forming a staircase.
static void smooth_segments(std::vector<int8_t> &seg_class, const std::vector<P3> &pts, double min_run,
                            bool closed, double max_gap)
{
    const size_t n = seg_class.size();
    if (n == 0)
        return;
    for (int pass = 0; pass < 32; ++pass) {
        const std::vector<SegRun> runs = segment_runs(seg_class);
        const size_t              m    = runs.size();
        bool                      changed = false;
        for (size_t r = 0; r < m; ++r) {
            const SegRun &run = runs[r];
            const double  len = run_length(pts, run);
            const bool has_prev = closed || r > 0;
            const bool has_next = closed || r + 1 < m;
            const int8_t prev = has_prev ? runs[(r + m - 1) % m].value : pcPlain;
            const int8_t next = has_next ? runs[(r + 1) % m].value : pcPlain;
            const double prev_len = has_prev ? run_length(pts, runs[(r + m - 1) % m]) : 0.;
            const double next_len = has_next ? run_length(pts, runs[(r + 1) % m]) : 0.;

            int8_t replacement = run.value;
            if (m <= 1) {
                changed = false;
                break;
            }
            if (len < min_run || (run.value == pcPlain && len <= max_gap && prev == next && prev != pcPlain)) {
                // A short run, or a short plain gap between two equal bands: take the neighbour class.
                if (has_prev && has_next && prev == next)
                    replacement = prev;
                else if (has_prev && has_next)
                    replacement = prev_len >= next_len ? prev : next;
                else
                    // A run at the end of an open wall has one neighbour only: whichever class it has,
                    // it is not a wobble between two runs, so it stays as measured.
                    replacement = run.value;
                // A band squeezed against the end of an open wall has nothing to join: it stays.
                if (replacement == run.value)
                    replacement = run.value;
            }
            if (replacement != run.value) {
                for (size_t i = run.begin; i <= run.end; ++i)
                    seg_class[i] = replacement;
                changed = true;
                break;
            }
        }
        if (!changed)
            break;
    }
}

// One contiguous band keeps a single pass count.
//
// Where a slope's angle sweeps across the split angle, the measured class flips from three passes to
// two in the middle of the slope. Two arcs with different counts cannot be sewn together - each one
// starts at the top of its layer and ends at its bottom - so the seam between them was a full-layer
// step right in the middle of the region being subdivided. One band, one count; the finer count wins,
// because the shallow end of a band is the end that needs it most.
static void unify_bands(std::vector<int8_t> &seg_class, bool closed)
{
    const size_t n = seg_class.size();
    if (n == 0)
        return;
    // A band that runs across the seam of a closed loop is two runs in the array: join them first.
    if (closed && n > 1 && seg_class[0] != pcPlain && seg_class[n - 1] != pcPlain) {
        const int8_t wrap = std::max(seg_class[0], seg_class[n - 1]);
        size_t       i    = 0;
        while (i < n && seg_class[i] != pcPlain)
            seg_class[i++] = wrap;
        i = n;
        while (i > 0 && seg_class[i - 1] != pcPlain)
            seg_class[--i] = wrap;
    }
    for (size_t i = 0; i < n;) {
        if (seg_class[i] == pcPlain) {
            ++i;
            continue;
        }
        int8_t best = seg_class[i];
        size_t j    = i;
        while (j < n && seg_class[j] != pcPlain) {
            best = std::max(best, seg_class[j]);
            ++j;
        }
        for (size_t k = i; k < j; ++k)
            seg_class[k] = best;
        i = j;
    }
}

// Push every band a transition length out into the plain wall on both sides, and cut the wall there.
//
// The descent into the micro-layer heights belongs on the straight wall *before* the feature and the
// climb back out belongs *after* it. While the ramp sat inside the band, part of the sloped surface
// that is supposed to be subdivided was printed at a height between the passes: the transition line
// showed up in the middle of the subdivision instead of at its edges.
//
// The band therefore grows into the plain wall, and the wall is *split* where the ramp ends instead of
// a whole segment being taken over. A wall segment can be tens of millimetres long, and relabelling
// one whole dragged all of that straight wall into the micro-layer stack. `ext_start` and `ext_end`
// report, per new segment, how much of it is plain wall turned into ramp, so the Z profile can descend
// over exactly that length.
static void extend_bands(std::vector<int8_t> &seg_class, std::vector<P3> &pts, double extend, bool closed,
                         std::vector<double> &ext_start, std::vector<double> &ext_end)
{
    const size_t segs = seg_class.size();
    ext_start.assign(segs, 0.);
    ext_end.assign(segs, 0.);
    if (segs == 0 || pts.size() < segs + 1 || extend <= 0.)
        return;

    auto seg_len = [&pts](size_t i) {
        return std::hypot(pts[i + 1].x - pts[i].x, pts[i + 1].y - pts[i].y);
    };

    // How far the ramp reaches into the plain wall on each side of a band, per original segment.
    std::vector<double> want_start(segs, 0.), want_end(segs, 0.);
    std::vector<int8_t> start_cls(segs, pcPlain), end_cls(segs, pcPlain);
    bool                any = false;
    for (const SegRun &run : segment_runs(seg_class)) {
        if (run.value == pcPlain)
            continue;
        double left = extend;
        for (size_t step = 1; step <= segs && left > 1e-9; ++step) {
            const size_t raw = run.end + step;
            if (!closed && raw >= segs)
                break;
            const size_t i = raw % segs;
            if (seg_class[i] != pcPlain)
                break;
            const double take = std::min(seg_len(i), left);
            if (take > want_start[i]) {
                want_start[i] = take;
                start_cls[i]  = run.value;
                any           = true;
            }
            left -= take;
        }
        left = extend;
        for (size_t step = 1; step <= segs && left > 1e-9; ++step) {
            if (!closed && step > run.begin)
                break;
            const size_t i = (run.begin + segs - step) % segs;
            if (seg_class[i] != pcPlain)
                break;
            const double take = std::min(seg_len(i), left);
            if (take > want_end[i]) {
                want_end[i] = take;
                end_cls[i]  = run.value;
                any         = true;
            }
            left -= take;
        }
    }
    if (!any)
        return;

    struct Piece
    {
        double a, b;    // start and end of the piece along its segment, in millimetres
        int8_t cls;
        double es, ee;  // how much of the piece is ramp on the near / far side
    };

    std::vector<P3>     new_pts;
    std::vector<int8_t> new_cls;
    std::vector<double> new_start, new_end;
    new_pts.reserve(pts.size() + 16);
    new_cls.reserve(segs + 16);
    new_start.reserve(segs + 16);
    new_end.reserve(segs + 16);
    auto at = [](const P3 &a, const P3 &b, double t) {
        return P3{ a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t };
    };

    for (size_t i = 0; i < segs; ++i) {
        const double       l = seg_len(i);
        double             s = l > 1e-12 ? std::min(want_start[i], l) : 0.;
        double             e = l > 1e-12 ? std::min(want_end[i], l) : 0.;
        if (s + e > l) {
            if (s >= e)
                e = 0.;
            else
                s = 0.;
        }
        std::vector<Piece> pieces;
        if (s > 1e-9)
            pieces.push_back({ 0., s, start_cls[i], s, 0. });
        if (l - s - e > 1e-9)
            pieces.push_back({ s, l - e, seg_class[i], 0., 0. });
        if (e > 1e-9)
            pieces.push_back({ l - e, l, end_cls[i], 0., e });
        if (pieces.empty())
            pieces.push_back({ 0., l, seg_class[i], 0., 0. });
        for (const Piece &piece : pieces) {
            new_pts.push_back(l > 1e-12 ? at(pts[i], pts[i + 1], piece.a / l) : pts[i]);
            new_cls.push_back(piece.cls);
            new_start.push_back(piece.es);
            new_end.push_back(piece.ee);
        }
    }
    new_pts.push_back(pts.back());

    pts       = std::move(new_pts);
    seg_class = std::move(new_cls);
    ext_start = std::move(new_start);
    ext_end   = std::move(new_end);
}

static std::vector<ArcRun> build_arcs(const std::vector<int8_t> &seg_class)
{
    std::vector<ArcRun> arcs;
    for (const SegRun &run : segment_runs(seg_class))
        arcs.push_back({ run.begin, run.end + 1, int(run.value) });
    return arcs;
}

// Index of the segment to start a closed loop at, so that both ends of every arc fall on a place
// where the band changes rather than in the middle of a slope.
static size_t closed_cut_index(const std::vector<int8_t> &seg_class)
{
    const size_t m = seg_class.size();
    if (m == 0)
        return 0;
    for (size_t i = 0; i < m; ++i)
        if (seg_class[i] != seg_class[(i + m - 1) % m])
            return i;
    return m; // one band all the way round: no cut needed
}

// Replace one outer wall with its micro-layer path. Returns true when the entity was exchanged.
static bool rewrite_entity(ExtrusionEntity *&entity, CalligraphyContext &ctx)
{
    if (entity == nullptr)
        return false;
    if (auto *collection = dynamic_cast<ExtrusionEntityCollection *>(entity))
        return rewrite_collection(*collection, ctx);
    // Only the outermost wall: overhang and bridge walls carry their own roles.
    if (entity->role() != erExternalPerimeter || entity->inset_idx > 0)
        return false;

    const PrintRegionConfig &cfg = *ctx.cfg;
    const double min_angle = cfg.calligraphy_min_angle.value;
    const double max_angle = cfg.calligraphy_max_angle.value;
    const double split     = cfg.calligraphy_split_angle.value;

    const ExtrusionPath *src = dynamic_cast<const ExtrusionPath *>(entity);
    if (src == nullptr) {
        if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity)) {
            if (!loop->paths.empty())
                src = &loop->paths.front();
        }
    }
    if (src == nullptr) {
        if (const auto *multipath = dynamic_cast<const ExtrusionMultiPath *>(entity)) {
            if (!multipath->paths.empty())
                src = &multipath->paths.front();
        }
    }
    // Z anti-aliasing already gave this wall a per-point Z of its own; leave it alone.
    if (src == nullptr || src->z_contoured || !(src->mm3_per_mm > 0.) || !(src->width > 0.f))
        return false;

    const Polyline pl = entity->as_polyline();
    if (pl.points.size() < 2)
        return false;

    std::vector<P3> coarse;
    coarse.reserve(pl.points.size());
    double length = 0.;
    for (size_t i = 0; i < pl.points.size(); ++i) {
        coarse.push_back({ unscale_(pl.points[i].x()), unscale_(pl.points[i].y()), ctx.top_z });
        if (i > 0)
            length += std::hypot(coarse[i].x - coarse[i-1].x, coarse[i].y - coarse[i-1].y);
    }
    if (length < 0.5)
        return false;

    // Measure on this layer's top plane, at that plane's own section contour. Two things would
    // otherwise pull the reading down to the layer below: the wall sits about half a line width
    // inside its slice, and the slice itself is taken at mid height, so from a wall point the
    // nearest surface is the facet underneath. Both band edges then shift down by about one
    // layer (measured on the QA ball: 29.70 deg read where the plane is 32.52 deg).
    //
    // One reading per segment, taken at the segment's own midpoint. A loop vertex sits on the corner
    // where two faces meet, so which of them is nearest is a coin toss - and a wall that is one long
    // flat face may have no vertex anywhere inside it at all, only its two corners. The middle of a
    // segment is on one face and only one, which is what tells a slope from the vertical wall next
    // to it.
    const Section &plane = ctx.sections->section(ctx.top_z, 0.);
    const size_t   n     = coarse.size();
    std::vector<int8_t> seg_class;
    seg_class.reserve(n > 1 ? n - 1 : 0);
    bool any_in_band = false;
    for (size_t i = 0; i + 1 < n; ++i) {
        P3     probe{ 0.5 * (coarse[i].x + coarse[i+1].x), 0.5 * (coarse[i].y + coarse[i+1].y), ctx.top_z };
        double bx = 0., by = 0., bd = 0.;
        if (!plane.segments.empty() && plane.nearest(probe.x, probe.y, 5., bx, by, bd))
            probe = { bx, by, ctx.top_z };
        double angle = 0.;
        int8_t cls   = pcPlain;
        if (surface_angle_at(*ctx.imesh, ctx.mesh_z_offset, probe, ctx.height, angle) &&
            angle >= min_angle && angle <= max_angle)
            cls = angle >= split ? pcTwo : pcThree;
        any_in_band |= cls != pcPlain;
        seg_class.push_back(cls);
    }
    if (!any_in_band)
        return false;

    // The wall sits about half a bead inside its slice; every sub-pass keeps that same inset from
    // the contour of its own height. Measured once, on the plane this layer's walls were sliced at.
    const double wall_inset = measure_wall_inset(plane, coarse, ctx.fallback_inset);

    const bool closed = pl.is_closed();

    std::vector<P3> pts = coarse;

    // Runs are merged over the length a transition would span anyway: anything shorter than that is
    // angle jitter, not a real edge of the band.
    smooth_segments(seg_class, pts, std::max(1., 6. * ctx.fallback_inset), closed,
                    std::max(2. * ctx.fallback_inset, cfg.calligraphy_transition_length.value));
    // One contiguous band, one pass count: a seam of two counts would leave a full-layer step in the
    // middle of the slope.
    unify_bands(seg_class, closed);
    // With the scarf joint enabled the ramp *is* the seam hiding: a written wall is no longer an
    // ExtrusionLoop, so GCode cannot put its own scarf joint there any more, and the wall would keep
    // a bare one-layer step at the seam. The scarf is the best way to hide a seam on a loop without
    // sharp corners, and where it lands does not matter, so the cut this function makes takes its
    // place: same event, one ramp instead of two, and it grows to the scarf's own length so it reads
    // like a scarf instead of a notch.
    const bool scarf_joint = cfg.seam_slope_type.value != SeamScarfType::None;
    const double ramp_len  = scarf_joint
                                 ? std::max(cfg.calligraphy_transition_length.value, cfg.seam_slope_min_length.value)
                                 : cfg.calligraphy_transition_length.value;
    // The ramp lives on the plain wall either side of the band, never inside it.
    std::vector<double> ext_start, ext_end;
    extend_bands(seg_class, pts, ramp_len, closed, ext_start, ext_end);
    // Two bands that now meet share the straight wall that used to separate them: one band again.
    unify_bands(seg_class, closed);

    // Only now that the bands have their final extent is the loop cut, so a band that runs across the
    // seam is one arc instead of two arcs with a spurious ramp at the seam.
    if (closed && !seg_class.empty()) {
        const size_t nseg = seg_class.size();
        const size_t cut  = closed_cut_index(seg_class);
        if (cut < nseg) {
            std::vector<P3>     rotated(nseg + 1);
            std::vector<int8_t> rotated_class(nseg);
            std::vector<double> rotated_start(nseg), rotated_end(nseg);
            for (size_t k = 0; k < nseg; ++k) {
                const size_t src = (cut + k) % nseg;
                rotated[k]       = pts[src];
                rotated_class[k] = seg_class[src];
                rotated_start[k] = ext_start[src];
                rotated_end[k]   = ext_end[src];
            }
            rotated[nseg] = rotated[0];
            pts           = std::move(rotated);
            seg_class     = std::move(rotated_class);
            ext_start     = std::move(rotated_start);
            ext_end       = std::move(rotated_end);
        }
    }

    const std::vector<ArcRun> arcs = build_arcs(seg_class);
    bool                      any_micro = false;
    for (const ArcRun &arc : arcs)
        any_micro |= arc.passes > 0;
    if (!any_micro)
        return false;

    // The pieces of one wall go out as one multi-path: it is the existing "these are consecutive
    // pieces of the same wall" carrier, every consumer takes it, and each piece keeps its own flow
    // and its own per-point Z.
    ExtrusionPaths built;
    built.reserve(arcs.size());
    bool built_micro = false;
    for (const ArcRun &arc : arcs) {
        if (arc.end <= arc.begin)
            continue;
        std::vector<P3> arc_points;
        arc_points.reserve(arc.end - arc.begin + 1);
        for (size_t i = arc.begin; i <= arc.end; ++i)
            arc_points.push_back(pts[i]);

        if (arc.passes > 0) {
            // How much of each end of this arc is plain wall: exactly where the Z ramp belongs.
            // extend_bands cut every ramp piece at its exact length, so a leading or trailing run of
            // ramp pieces is the entry / exit length.
            double entry_len = 0., exit_len = 0.;
            for (size_t i = arc.begin; i < arc.end && i < ext_start.size(); ++i) {
                const double ramp = std::max(ext_start[i], ext_end[i]);
                if (ramp <= 1e-9)
                    break;
                entry_len += ramp;
            }
            if (arc.end > arc.begin) {
                for (size_t i = arc.end; i-- > arc.begin;) {
                    const double ramp = std::max(ext_start[i], ext_end[i]);
                    if (ramp <= 1e-9)
                        break;
                    exit_len += ramp;
                }
            }
            std::vector<MicroPass> strokes;
            if (build_micro_passes(arc_points, ctx.top_z, ctx.height, arc.passes, entry_len, exit_len,
                                   *ctx.sections, wall_inset,
                                   int(cfg.calligraphy_transition_segments.value), strokes) &&
                !strokes.empty()) {
                // Every stroke is sampled on the wall's own points, so the first stroke starts on
                // the junction the wall came from and the last one ends on the junction the wall
                // continues from: no travel either side (an even count travels once, in between).
                size_t made = 0;
                for (MicroPass &stroke : strokes) {
                    if (stroke.points.size() < 2 || stroke.heights.size() != stroke.points.size())
                        continue;
                    ExtrusionPath path(erExternalPerimeter, src->mm3_per_mm / arc.passes, src->width,
                                       float(ctx.height / arc.passes));
                    path.inset_idx   = 0;
                    path.z_contoured = true;
                    path.calligraphy = true;
                    // Push straight into the point vector. Polyline3::append() drops a point that
                    // repeats the one before it, and bead_heights is keyed by point index: one
                    // dropped sample leaves the two arrays out of step, the emitter's per-point
                    // thickness check fails and that whole stroke silently falls back to one
                    // uniform sub-layer bead - a straight slab where the wedge should be.
                    path.polyline.points.clear();
                    path.polyline.points.reserve(stroke.points.size());
                    for (const P3 &p : stroke.points)
                        path.polyline.points.push_back(Point3(scale_(p.x), scale_(p.y), scale_(p.z - ctx.top_z)));
                    // The bead is not one sub-layer thick all the way along: hand the emitter the real
                    // thickness of every point so it can declare it and scale the flow with it.
                    path.bead_heights = std::move(stroke.heights);
                    built.push_back(std::move(path));
                    ++made;
                }
                if (made > 0) {
                    built_micro = true;
                    continue;
                }
            }
        }
        ExtrusionPath plain(*src);
        plain.inset_idx   = src->inset_idx;
        plain.polyline    = Polyline3();
        plain.z_contoured = false;
        plain.calligraphy = false;
        // A plain piece is printed at the layer's nominal Z, so all three of its arguments are
        // doubles and Point3 takes its (double, double, double) constructor directly.
        const double flat_z = 0.;
        plain.polyline.points.reserve(arc_points.size());
        for (const P3 &p : arc_points)
            plain.polyline.append(Point3(scale_(p.x), scale_(p.y), flat_z));
        if (plain.polyline.points.size() >= 2)
            built.push_back(std::move(plain));
    }
    if (!built_micro || built.empty())
        return false;

    // The pieces are consecutive parts of one wall, so each has to start where the last one ended:
    // only the height may change at a junction. A plain piece is printed at the layer's nominal Z
    // whatever its points say, so its ends can simply take the heights of its neighbours. Where
    // the ends share a point the G-code emits no travel, only the Z move into the micro-layer.
    for (size_t i = 0; i < built.size(); ++i) {
        ExtrusionPath &piece = built[i];
        if (piece.z_contoured || piece.polyline.points.empty())
            continue;
        if (i > 0 && !built[i - 1].polyline.points.empty())
            piece.polyline.points.front().z() = built[i - 1].polyline.points.back().z();
        if (i + 1 < built.size() && !built[i + 1].polyline.points.empty())
            piece.polyline.points.back().z() = built[i + 1].polyline.points.front().z();
    }

    if (built.size() == 1) {
        delete entity;
        entity = new ExtrusionPath(std::move(built.front()));
        return true;
    }
    auto *multipath = new ExtrusionMultiPath();
    multipath->inset_idx = 0;
    // Pieces of the same wall: keep them in the order they run, and never reverse them.
    multipath->set_reverse();
    multipath->paths = std::move(built);
    delete entity;
    entity = multipath;
    return true;
}
} // namespace

void Layer::make_calligraphy(const TriangleMesh &mesh, const sla::IndexedMesh &imesh)
{
    const double layer_height = this->height;
    if (layer_height <= 0.)
        return;
    const double top_z = this->print_z;

    SectionCache sections(mesh, imesh.ground_level());

    for (LayerRegion *region : this->regions()) {
        const PrintRegionConfig &cfg = region->region().config();
        if (!cfg.calligraphy_enabled)
            continue;
        if (cfg.calligraphy_max_angle.value <= cfg.calligraphy_min_angle.value)
            continue;

        CalligraphyContext ctx;
        ctx.cfg            = &cfg;
        ctx.slices         = &region->slices;
        ctx.top_z          = top_z;
        ctx.height         = layer_height;
        ctx.fallback_inset = 0.5 * double(region->flow(frExternalPerimeter).width());
        ctx.mesh_z_offset  = imesh.ground_level();
        ctx.sections       = &sections;
        ctx.imesh          = &imesh;

        rewrite_collection(region->perimeters, ctx);
    }
}

} // namespace Slic3r
