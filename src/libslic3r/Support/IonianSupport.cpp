#include "libslic3r/SlicesToTriangleMesh.hpp"
#include "libslic3r/AABBTreeIndirect.hpp"
#include "../GCodeWriter.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include <boost/date_time/posix_time/ptime.hpp>
#include <boost/date_time/posix_time/posix_time_types.hpp>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <list>
#include <cstdlib>
#include <cmath>
#include <deque>
#include <iterator>
#include <math.h>

#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Surface.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/Line.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/Support/SupportParameters.hpp"
#include "libslic3r/Utils.hpp"
#include "format.hpp"
#include "ClipperUtils.hpp"
#include "Fill/FillBase.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "MinimumSpanningTree.hpp"
#include "Print.hpp"
#include "ShortestPath.hpp"
#include "SupportCommon.hpp"
#include "SupportMaterial.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"
#include "TreeSupportCommon.hpp"
#include "IonianSupport.hpp"
#include "IonianColumnDimensions.hpp"
#include "IonianSleeveFootprint.hpp"
#include "IonianSleeveSchedule.hpp"
#include "TreeSupport3D.hpp"
#include "BeltFloorContext.hpp"

#include <cstdio>
#include <fstream>

namespace {
static constexpr double IONIAN_HEAD_RUN_PER_RISE = 1.; // cot(45 degrees from horizontal)
static constexpr double IONIAN_SCROLL_HEIGHT = 4.; // visible outline below the top plate
static constexpr double IONIAN_HEAD_HEIGHT = IONIAN_SCROLL_HEIGHT + 1.25; // includes the lower backing

static void ionian_trace(const std::string &msg)
{
    BOOST_LOG_TRIVIAL(info) << msg;
    // Keep GUI diagnostics available, without flooding the console during normal slicing.
    if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
        using clock = std::chrono::steady_clock;
        static const clock::time_point t0 = clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
        std::fprintf(stderr, "[IONIAN +%6lldms] %s\n", (long long) ms, msg.c_str());
    }
}

// Straight, tilt-capable trunk with a rotated footing and the wall-rooted
// enclosure is the default Ionian behaviour. MKPSUPPORT_IONIAN_LEGACY_TRUNK=1
// only exists to reproduce the legacy branched trunk for A/B comparison.
static bool ionian_straight_trunk_enabled()
{
    static const bool enabled = std::getenv("MKPSUPPORT_IONIAN_LEGACY_TRUNK") == nullptr;
    return enabled;
}

// BOX-DISABLED: // The rectangular platform box is disabled while the enclosure is rebuilt as a
// BOX-DISABLED: // wall that follows the original branch. MKPSUPPORT_IONIAN_BOX_ENCLOSURE=1
// BOX-DISABLED: // brings the old box back for A/B comparison only.
// BOX-DISABLED: static bool ionian_box_enclosure_enabled()
// BOX-DISABLED: {
// BOX-DISABLED:     static const bool enabled = std::getenv("MKPSUPPORT_IONIAN_BOX_ENCLOSURE") != nullptr;
// BOX-DISABLED:     return enabled;
// BOX-DISABLED: }

// One-line notice that survives every launch mode (GUI log sink and CLI stderr),
// so a slice can be audited without turning on the verbose debug stream.
static void ionian_notice(const std::string &msg)
{
    BOOST_LOG_TRIVIAL(info) << msg;
    std::fprintf(stderr, "%s\n", msg.c_str());
}
} // namespace

#include "libslic3r/libslic3r.h"
#include <libnest2d/backends/libslic3r/geometries.hpp>
#include <libnest2d/placers/nfpplacer.hpp>


#include <string>
#include <sstream>
#include <ratio>
#include <memory>
#include <set>
#include <mutex>
#include <tbb/blocked_range.h>
#include <tbb/concurrent_unordered_set.h>
#include <tbb/concurrent_vector.h>
#include <tbb/parallel_for.h>
#include <tbb/global_control.h>
#include <tbb/parallel_for_each.h>

#include <boost/log/trivial.hpp>
#include <algorithm>
#include <vector>
#include <unordered_set>
#include <utility>
#include <tuple>
#include <unordered_map>
#include <tbb/concurrent_unordered_map.h>
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "IonianNativeWaveProfile.hpp"
#include "libslic3r/WaveOverhangs/WaveOverhangs.hpp"
#include "libslic3r/WaveOverhangs/Kaiser/KaiserGenerator.hpp"
#include "libslic3r/Fill/Lightning/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/SurfaceCollection.hpp"

#ifndef M_PI
#define M_PI 3.1415926535897932384626433832795
#endif
#ifndef SIGN
#define SIGN(x) (x>=0?1:-1)
#endif
#define TAU (2.0 * M_PI)
#define NO_INDEX (std::numeric_limits<unsigned int>::max())
#define USE_SUPPORT_3D 0

//#define SUPPORT_TREE_DEBUG_TO_SVG

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
#include "nlohmann/json.hpp"
#endif
namespace Slic3r
{
// MKPSupport Orca: these two helpers keep exactly one definition (TreeSupport.cpp) so the
// cloned Ionian generator does not collide with the tree generator at link time.
Lines      spanning_tree_to_lines(const std::vector<MinimumSpanningTree>& spanning_trees);
ExPolygons avoid_object_remove_extra_small_parts(const ExPolygon& expoly, const ExPolygons& avoid_region);
#define unscale_(val) ((val) * SCALING_FACTOR)

inline double dot_with_unscale(const Point a, const Point b)
{
    return unscale_(a(0)) * unscale_(b(0)) + unscale_(a(1)) * unscale_(b(1));
}

inline double vsize2_with_unscale(const Point pt)
{
    return dot_with_unscale(pt, pt);
}

inline Point turn90_ccw(const Point pt)
{
    Point ret;

    ret(0) = -pt(1);
    ret(1) = pt(0);
    return ret;
}

inline Point normal(Point pt, double scale)
{
    double length = scale_(sqrt(vsize2_with_unscale(pt)));
    if (length < SCALED_EPSILON) {
        return pt;
    }

    return pt * (scale / length);
}
// ORCA:
// Collect all polygons of a given SurfaceType from all regions of a layer.
// Used for top-contact probing across region/modifier boundaries.
static Polygons collect_region_slices_by_type(const Layer &layer, SurfaceType surface_type)
{
    size_t n_polygons_new = 0;

    for (const LayerRegion *region : layer.regions()) {
        for (const Surface &surface : region->slices.surfaces) {
            if (surface.surface_type == surface_type)
                n_polygons_new += surface.expolygon.holes.size() + 1;
        }
    }

    Polygons out;
    out.reserve(n_polygons_new);

    for (const LayerRegion *region : layer.regions()) {
        for (const Surface &surface : region->slices.surfaces) {
            if (surface.surface_type == surface_type)
                polygons_append(out, surface.expolygon);
        }
    }

    return out;
}

enum TreeSupportStage {
    STAGE_DETECT_OVERHANGS,
    STAGE_GENERATE_CONTACT_NODES,
    STAGE_DROP_DOWN_NODES,
    STAGE_DRAW_CIRCLES,
    STAGE_GENERATE_TOOLPATHS,
    STAGE_MinimumSpanningTree,
    STAGE_GET_AVOIDANCE,
    STAGE_projection_onto_ex,
    STAGE_get_collision,
    STAGE_intersection_ln,
    STAGE_total,
    NUM_STAGES
};

class TreeSupportProfiler
{
public:
    uint32_t stage_durations[NUM_STAGES] = { 0 };
    uint32_t stage_index = 0;
    boost::posix_time::ptime tic_time;
    boost::posix_time::ptime toc_time;

    TreeSupportProfiler()
    {
        for (uint32_t& item : stage_durations) {
            item = 0;
        }
    }

    void stage_start(TreeSupportStage stage)
    {
        if (stage > NUM_STAGES)
            return;

        m_stage_start_times[stage] = boost::posix_time::microsec_clock::local_time();
    }

    void stage_finish(TreeSupportStage stage)
    {
        if (stage > NUM_STAGES)
            return;

        boost::posix_time::ptime time = boost::posix_time::microsec_clock::local_time();
        stage_durations[stage] = (time - m_stage_start_times[stage]).total_milliseconds();
    }

    void tic() { tic_time = boost::posix_time::microsec_clock::local_time(); }
    uint32_t toc() {
        toc_time = boost::posix_time::microsec_clock::local_time();
        return (toc_time - tic_time).total_milliseconds();
    }
    void stage_add(TreeSupportStage stage)
    {
        if (stage > NUM_STAGES)
            return;
        stage_durations[stage] += toc();
    }

    std::string report()
    {
        std::stringstream ss;
        ss << "total overhange cost: " << stage_durations[STAGE_total]
            << "; STAGE_DETECT_OVERHANGS: " << stage_durations[STAGE_DETECT_OVERHANGS]
            << "; STAGE_GENERATE_CONTACT_NODES: " << stage_durations[STAGE_GENERATE_CONTACT_NODES]
            << "; STAGE_DROP_DOWN_NODES: " << stage_durations[STAGE_DROP_DOWN_NODES]
            << "; STAGE_DRAW_CIRCLES: " << stage_durations[STAGE_DRAW_CIRCLES]
            << "; STAGE_GENERATE_TOOLPATHS: " << stage_durations[STAGE_GENERATE_TOOLPATHS]
            << "; STAGE_MinimumSpanningTree: " << stage_durations[STAGE_MinimumSpanningTree]
            << "; STAGE_GET_AVOIDANCE: " << stage_durations[STAGE_GET_AVOIDANCE]
            << "; STAGE_projection_onto_ex: " << stage_durations[STAGE_projection_onto_ex]
            << "; STAGE_get_collision: " << stage_durations[STAGE_get_collision]
            << "; STAGE_intersection_ln: " << stage_durations[STAGE_intersection_ln];

        return ss.str();
    }
private:
    boost::posix_time::ptime m_stage_start_times[NUM_STAGES];
};
// MKPSupport Orca: renamed so it does not clash with the tree support instance in TreeSupport.cpp.
TreeSupportProfiler ionian_profiler;


#ifdef SUPPORT_TREE_DEBUG_TO_SVG
static void draw_contours_and_nodes_to_svg
(
    std::string fname,
    const ExPolygons &overhangs,
    const ExPolygons &overhangs_after_offset,
    const ExPolygons &outlines_below,
    const std::vector<SupportNode*>& layer_nodes,
    const std::vector<SupportNode*>& lower_layer_nodes,
    std::vector<std::string> legends = { "overhang","avoid","outlines" },
	std::vector<std::string> colors = { "blue","red","yellow" }
)
{
    BoundingBox bbox = get_extents(overhangs);
    bbox.merge(get_extents(overhangs_after_offset));
    bbox.merge(get_extents(outlines_below));
    Points layer_pts;
    for (SupportNode* node : layer_nodes) {
        layer_pts.push_back(node->position);
    }
    bbox.merge(get_extents(layer_pts));
    bbox.inflated(scale_(1));
    bbox.max.x() = std::max(bbox.max.x(), (coord_t)scale_(10));
    bbox.max.y() = std::max(bbox.max.y(), (coord_t)scale_(10));

    SVG svg;
    svg.open(fname, bbox);
    if (!svg.is_opened())        return;

    // draw grid
    svg.draw_grid(bbox, "gray", coord_t(scale_(0.05)));

    // draw overhang areas
    svg.draw_outline(overhangs, colors[0]);
    svg.draw_outline(overhangs_after_offset, colors[1]);
    svg.draw_outline(outlines_below, colors[2]);

    // draw legend
	svg.draw_text(bbox.min + Point(scale_(0), scale_(0)), format("nPoints: %1%->%2%",layer_nodes.size(), lower_layer_nodes.size()).c_str(), "green", 2);
    svg.draw_text(bbox.min + Point(scale_(0), scale_(2)), legends[0].c_str(), colors[0].c_str(), 2);
    svg.draw_text(bbox.min + Point(scale_(0), scale_(4)), legends[1].c_str(), colors[1].c_str(), 2);
    svg.draw_text(bbox.min + Point(scale_(0), scale_(6)), legends[2].c_str(), colors[2].c_str(), 2);

    // draw layer nodes
    svg.draw(layer_pts, "green", coord_t(scale_(0.1)));
    for (SupportNode *node : layer_nodes) { svg.draw({node->overhang}, "green", 0.5); }

    // lower layer points
    layer_pts.clear();
    for (SupportNode* node : lower_layer_nodes) {
        layer_pts.push_back(node->position);
    }
    svg.draw(layer_pts, "black", coord_t(scale_(0.1)));

    //// higher layer points
    //layer_pts.clear();
    //for (SupportNode* node : layer_nodes) {
    //    if(node->parent)
    //        layer_pts.push_back(node->parent->position);
    //}
    //svg.draw(layer_pts, "blue", coord_t(scale_(0.1)));
}

static void draw_layer_mst
(const std::string &fname,
    const std::vector<MinimumSpanningTree> &spanning_trees,
    const ExPolygons& outline
)
{
    auto lines = spanning_tree_to_lines(spanning_trees);
    BoundingBox bbox = get_extents(lines);
    for (auto& poly : outline)
    {
        BoundingBox bb = poly.contour.bounding_box();
        bbox.merge(bb);
    }

    SVG svg(fname, bbox);
    if (!svg.is_opened())        return;

    svg.draw(lines, "blue", coord_t(scale_(0.05)));
    svg.draw_outline(outline, "yellow");
    for (auto &spanning_tree : spanning_trees)
        svg.draw(spanning_tree.vertices(), "black", coord_t(scale_(0.1)));
}

#endif

// Move point from inside polygon if distance>0, outside if distance<0.
// Special case: distance=0 means find the nearest point of from on the polygon contour.
// The max move distance should not excceed max_move_distance.
// @return success(true) or not(false)
static bool move_inside_expoly(const ExPolygon &polygon, Point& from, double distance = 0, double max_move_distance = std::numeric_limits<double>::max())
{
    //TODO: This is copied from the moveInside of Polygons.
    /*
    We'd like to use this function as subroutine in moveInside(Polygons...), but
    then we'd need to recompute the distance of the point to the polygon, which
    is expensive. Or we need to return the distance. We need the distance there
    to compare with the distance to other polygons.
    */
    Point ret = from;
    double bestDist2 = std::numeric_limits<double>::max();
    bool is_already_on_correct_side_of_boundary = false; // whether [from] is already on the right side of the boundary
    const Polygon &contour = polygon.contour;

    if (contour.points.size() < 2)
    {
        return false;
    }
    Point p0 = contour.points[polygon.contour.size() - 2];
    Point p1 = contour.points.back();
    // because we compare with vsize2_with_unscale here (no division by zero), we also need to compare by vsize2_with_unscale inside the loop
    // to avoid integer rounding edge cases
    bool projected_p_beyond_prev_segment = dot_with_unscale(p1 - p0, from - p0) >= vsize2_with_unscale(p1 - p0);
    for(const Point& p2 : polygon.contour.points)
    {
        // X = A + Normal(B-A) * (((B-A) dot_with_unscale (P-A)) / VSize(B-A));
        //   = A +       (B-A) *  ((B-A) dot_with_unscale (P-A)) / VSize2(B-A);
        // X = P projected on AB
        const Point& a = p1;
        const Point& b = p2;
        const Point& p = from;
        Point ab = b - a;
        Point ap = p - a;
        double ab_length2 = vsize2_with_unscale(ab);
        if(ab_length2 <= 0) //A = B, i.e. the input polygon had two adjacent points on top of each other.
        {
            p1 = p2; //Skip only one of the points.
            continue;
        }
        double dot_prod = dot_with_unscale(ab, ap);
        if (dot_prod <= 0) // x is projected to before ab
        {
            if (projected_p_beyond_prev_segment)
            { //  case which looks like:   > .
                projected_p_beyond_prev_segment = false;
                Point& x = p1;

                double dist2 = vsize2_with_unscale(x - p);
                if (dist2 < bestDist2)
                {
                    bestDist2 = dist2;
                    if (distance == 0)
                    {
                        ret = x;
                    }
                    else
                    {
                        // TODO: check whether it needs scale_()
                        Point inward_dir = turn90_ccw(normal(ab, 10.0) + normal(p1 - p0, 10.0)); // inward direction irrespective of sign of [distance]
                        // MM2INT(10.0) to retain precision for the eventual normalization
                        ret = x + normal(inward_dir, scale_(distance));
                        is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) * distance >= 0;
                    }
                }
            }
            else
            {
                projected_p_beyond_prev_segment = false;
                p0 = p1;
                p1 = p2;
                continue;
            }
        }
        else if (dot_prod >= ab_length2) // x is projected to beyond ab
        {
            projected_p_beyond_prev_segment = true;
            p0 = p1;
            p1 = p2;
            continue;
        }
        else
        { // x is projected to a point properly on the line segment (not onto a vertex). The case which looks like | .
            projected_p_beyond_prev_segment = false;
            Point x = a + ab * (dot_prod / ab_length2);

            double dist2 = vsize2_with_unscale(p - x);
            if (dist2 < bestDist2)
            {
                bestDist2 = dist2;
                if (distance == 0)
                {
                    ret = x;
                }
                else
                {
                    Point inward_dir = turn90_ccw(normal(ab, scale_(distance))); // inward or outward depending on the sign of [distance]
                    ret = x + inward_dir;
                    is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) >= 0;
                }
            }
        }

        p0 = p1;
        p1 = p2;
    }

    if (is_already_on_correct_side_of_boundary) // when the best point is already inside and we're moving inside, or when the best point is already outside and we're moving outside
    {
        // BBS. Remove this condition.
        if (bestDist2 < distance * distance)
        {
            from = ret;
        }
        return true;
    }
    else if (bestDist2 < max_move_distance * max_move_distance)
    {
        from = ret;
        return true;
    }
    return false;
}

/*
 * Implementation assumes moving inside, but moving outside should just as well be possible.
 */
static bool move_inside_expolys(const ExPolygons& polygons, Point& from, double distance, double max_move_distance)
{
    Point from0 = from;
    Point ret = from;
    std::vector<Point> valid_pts;
    double bestDist2 = std::numeric_limits<double>::max();
    unsigned int bestPoly = NO_INDEX;
    bool is_already_on_correct_side_of_boundary = false; // whether [from] is already on the right side of the boundary
    Point inward_dir;
    for (unsigned int poly_idx = 0; poly_idx < polygons.size(); poly_idx++)
    {
        const ExPolygon poly = polygons[poly_idx];
        if (poly.contour.size() < 2)
            continue;
        Point p0 = poly.contour[poly.contour.size()-2];
        Point p1 = poly.contour.points.back();
        // because we compare with vsize2_with_unscale here (no division by zero), we also need to compare by vsize2_with_unscale inside the loop
        // to avoid integer rounding edge cases
        bool projected_p_beyond_prev_segment = dot_with_unscale(p1 - p0, from - p0) >= vsize2_with_unscale(p1 - p0);
        for(const Point& p2 : poly.contour.points)
        {
            // X = A + Normal(B-A) * (((B-A) dot_with_unscale (P-A)) / VSize(B-A));
            //   = A +       (B-A) *  ((B-A) dot_with_unscale (P-A)) / VSize2(B-A);
            // X = P projected on AB
            Point a = p1;
            Point b = p2;
            Point p = from;
            Point ab = b - a;
            Point ap = p - a;
            double ab_length2 = vsize2_with_unscale(ab);
            if(ab_length2 <= 0) //A = B, i.e. the input polygon had two adjacent points on top of each other.
            {
                p1 = p2; //Skip only one of the points.
                continue;
            }
            double dot_prod = dot_with_unscale(ab, ap);
            if (dot_prod <= 0) // x is projected to before ab
            {
                if (projected_p_beyond_prev_segment)
                { //  case which looks like:   > .
                    projected_p_beyond_prev_segment = false;
                    Point& x = p1;

                    double dist2 = vsize2_with_unscale(x - p);
                    if (dist2 < bestDist2)
                    {
                        bestDist2 = dist2;
                        bestPoly = poly_idx;
                        if (distance == 0) { ret = x; }
                        else
                        {
                            inward_dir = turn90_ccw(normal(ab, 10.0) + normal(p1 - p0, 10.0)); // inward direction irrespective of sign of [distance]
                            // MM2INT(10.0) to retain precision for the eventual normalization
                            ret = x + normal(inward_dir, scale_(distance));
                            is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) * distance >= 0;
                            if (is_already_on_correct_side_of_boundary && dist2 < distance * distance)
                                valid_pts.push_back(ret-from0);
                        }
                    }
                }
                else
                {
                    projected_p_beyond_prev_segment = false;
                    p0 = p1;
                    p1 = p2;
                    continue;
                }
            }
            else if (dot_prod >= ab_length2) // x is projected to beyond ab
            {
                projected_p_beyond_prev_segment = true;
                p0 = p1;
                p1 = p2;
                continue;
            }
            else
            { // x is projected to a point properly on the line segment (not onto a vertex). The case which looks like | .
                projected_p_beyond_prev_segment = false;
                Point x = a + ab * (dot_prod / ab_length2);

                double dist2 = vsize2_with_unscale(p - x);
                if (dist2 < bestDist2)
                {
                    bestDist2 = dist2;
                    bestPoly = poly_idx;
                    if (distance == 0) { ret = x; }
                    else
                    {
                        inward_dir = turn90_ccw(normal(ab, scale_(distance))); // inward or outward depending on the sign of [distance]
                        ret = x + inward_dir;
                        is_already_on_correct_side_of_boundary = dot_with_unscale(inward_dir, p - x) >= 0;
                        if (is_already_on_correct_side_of_boundary && dist2<distance*distance)
                            valid_pts.push_back(ret-from0);
                    }
                }
            }
            p0 = p1;
            p1 = p2;
        }
    }

    //if (valid_pts.size() > 1) {
    //    std::sort(valid_pts.begin(), valid_pts.end());
    //    Point v_combine = valid_pts[0] + valid_pts[1];
    //    if(vsize2_with_unscale(v_combine)<distance*distance)
    //        v_combine = normal(v_combine, scale_(distance));
    //    ret = v_combine + from0;
    //}

    if (is_already_on_correct_side_of_boundary) // when the best point is already inside and we're moving inside, or when the best point is already outside and we're moving outside
    {
        if (bestDist2 < distance * distance)
        {
            from = ret;
        }
        return true;
    }
    else if (bestDist2 < max_move_distance * max_move_distance)
    {
        from = ret;
        return true;
    }
    return false;
}

static Point find_closest_ex(Point from, const ExPolygons& polygons)
{
    Point closest_pt;
    double min_dist2 = std::numeric_limits<double>::max();

    for (const ExPolygon &poly : polygons) {
        for (int i = 0; i < poly.num_contours(); i++) {
            const Point* candidate = poly.contour_or_hole(i).closest_point(from);
            double dist2 = vsize2_with_unscale(*candidate - from);
            if (dist2 < min_dist2) {
                closest_pt = *candidate;
                min_dist2 = dist2;
            }
        }
    }

    return closest_pt;
}

static bool move_outside_expolys(const ExPolygons& polygons, Point& from, double distance, double max_move_distance)
{
    return move_inside_expolys(polygons, from, -distance, -max_move_distance);
}

static bool is_inside_ex(const ExPolygon &polygon, const Point &pt)
{
    if (!get_extents(polygon).contains(pt))
        return false;

    return polygon.contains(pt);
}

static bool is_inside_ex(const ExPolygons &polygons, const Point &pt)
{
    for (const ExPolygon &poly : polygons) {
        if (is_inside_ex(poly, pt))
            return true;
    }

    return false;
}

// use project_onto which is more accurate but more expensive
static bool move_out_expolys(const ExPolygons& polygons, Point& from, double distance, double max_move_distance)
{
    Point from0 = from;
    ExPolygons polys_dilated = union_ex(offset_ex(polygons, scale_(distance)));
    Point pt = projection_onto(polys_dilated, from);// find_closest_ex(from, polys_dilated);
    Point outward_dir = pt - from;
    Point pt_max = from + normal(outward_dir, scale_(max_move_distance));
    double dist2 = vsize2_with_unscale(outward_dir);
    if (dist2 > SQ(max_move_distance))
        pt = pt_max;
    // case 5: already outside and far enough, no need to move
    if (!is_inside_ex(polys_dilated, from))
        return true;
    else if (!is_inside_ex(polygons, from)) {
        // case 4: already outside but not far enough
        from = pt;
        return true;
    }
    else {
        bool pt_max_in_poly = is_inside_ex(polygons, pt_max);
        if (!pt_max_in_poly) {
            from = pt_max;
            return true;
        }
        else {
            return false;
        }
    }
}

static Point bounding_box_middle(const BoundingBox &bbox)
{
    return (bbox.max + bbox.min) / 2;
}

IonianSupport::IonianSupport(PrintObject& object, const SlicingParameters &slicing_params,
                             const std::set<double> *delegated_balcony_z)
    : m_object(&object), m_slicing_params(slicing_params), m_support_params(object), m_object_config(&object.config()),
      m_delegated_balcony_z(delegated_balcony_z)
{
    m_print_config = &m_object->print()->config();
    m_raft_layers = slicing_params.base_raft_layers + slicing_params.interface_raft_layers;
    support_type = m_object_config->support_type;

    // MKPSupport Orca: Ionian support rides the hybrid tree pipeline only. The organic (3D)
    // path lives in TreeSupport.cpp and would run against a TreeSupport instance, so it cannot
    // be reached from here; clamping the style keeps a single, well-defined generator.
    m_support_params.support_style = smsTreeHybrid;
    // Ordinary base regions are independent of the outward-growing Ionic wave paths.
    if (m_support_params.base_fill_pattern == ipLightning)
        m_support_params.base_fill_pattern = ipRectilinear;
    diameter_angle_scale_factor              = std::clamp<double>(m_object_config->tree_support_branch_diameter_angle * M_PI / 180., 0., 0.5 * M_PI - EPSILON);
    is_slim                                  = is_tree_slim(support_type, m_support_params.support_style);
    is_strong = is_tree(support_type) && m_support_params.support_style == smsTreeStrong;
    base_radius                              = std::max(MIN_BRANCH_RADIUS, m_object_config->tree_support_branch_diameter.value / 2);
    // by default tree support needs no infill, unless it's tree hybrid which contains normal nodes.
    const auto support_pattern = m_object_config->support_base_pattern.value;
    with_infill = support_pattern != smpNone && support_pattern != smpLightning;
    m_machine_border.contour = get_bed_shape_with_excluded_area(*m_print_config);
    Vec3d plate_offset       = m_object->print()->get_plate_origin();
    // align with the centered object in current plate (may not be the 1st plate, so need to add the plate offset)
    m_machine_border.translate(Point(scale_(plate_offset(0)), scale_(plate_offset(1))) - m_object->instances().front().shift);
    top_z_distance                            = m_object_config->support_top_z_distance.value;
    if (top_z_distance > EPSILON) top_z_distance = std::max(top_z_distance, float(m_slicing_params.min_layer_height));
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
    SVG svg(debug_out_path("machine_boarder.svg"), m_object->bounding_box());
    if (svg.is_opened()) svg.draw(m_machine_border, "yellow");
#endif
}


double IonianSupport::belt_floor_print_z(const Point &pos_slicing) const
{
    BeltFloorContext ctx;
    if (!ctx.init(m_slicing_params, *m_print_config))
        return -std::numeric_limits<double>::infinity();
    return ctx.floor_print_z(pos_slicing);
}

bool IonianSupport::belt_node_landed(const Point &pos_slicing, double radius, double print_z) const
{
    BeltFloorContext ctx;
    if (!ctx.init(m_slicing_params, *m_print_config))
        return false;
    return print_z <= ctx.floor_print_z(pos_slicing) - std::abs(ctx.shear_factor()) * std::max(0., radius);
}

bool IonianSupport::belt_polygon_landed(const ExPolygon &poly, double print_z) const
{
    BeltFloorContext ctx;
    if (!ctx.init(m_slicing_params, *m_print_config))
        return false;
    double min_floor = std::numeric_limits<double>::max();
    for (const Point &pt : poly.contour.points)
        min_floor = std::min(min_floor, ctx.floor_print_z(pt));
    return print_z <= min_floor;
}

#define SUPPORT_SURFACES_OFFSET_PARAMETERS jtSquare, 0.
namespace { Polygon ionian_circle_polygon(const Point &c, coordf_t r_mm, size_t segments = 64); }

void IonianSupport::detect_overhangs(bool check_support_necessity/* = false*/)
{
    bool tree_support_enable = m_object_config->enable_support.value && is_tree(m_object_config->support_type.value);
    if (!tree_support_enable && !check_support_necessity) {
        BOOST_LOG_TRIVIAL(info) << "Tree support is disabled.";
        return;
    }

    // Clear and create Tree Support Layers
    m_object->clear_support_layers();
    m_object->clear_tree_support_preview_cache();

    const PrintObjectConfig& config = m_object->config();
    SupportType stype = support_type;
    const coordf_t radius_sample_resolution = g_config_tree_support_collision_resolution;
    const double nozzle_diameter = m_object->print()->config().nozzle_diameter.get_at(0);
    const coordf_t extrusion_width = config.get_abs_value("line_width", nozzle_diameter);
    const coordf_t extrusion_width_scaled = scale_(extrusion_width);
    const coordf_t max_bridge_length = scale_(config.max_bridge_length.value);
    const bool bridge_no_support = max_bridge_length > 0;
    const bool support_critical_regions_only = config.support_critical_regions_only.value;
    bool config_remove_small_overhangs = config.support_remove_small_overhang.value;
    bool config_detect_sharp_tails = g_config_support_sharp_tails;
    const int enforce_support_layers = config.enforce_support_layers.value;
    const double area_thresh_well_supported = SQ(scale_(6));
    const double length_thresh_well_supported = scale_(6);
    static const double sharp_tail_max_support_height = 16.f;
    // a region is considered well supported if the number of layers below it exceeds this threshold
    const int thresh_layers_below = 10 / config.layer_height;
    // +1 makes the threshold inclusive
    double thresh_angle = config.support_threshold_angle.value > EPSILON ? config.support_threshold_angle.value + 1 : 30;
    thresh_angle = std::min(thresh_angle, 89.); // should be smaller than 90
    const double threshold_rad = Geometry::deg2rad(thresh_angle);
    // Build plate tilt: compute per-layer XY shift for tilted gravity direction
    const PrintConfig& print_cfg = m_object->print()->config();
    const Vec2d  tilt_slope = build_plate_tilt_slope(print_cfg);
    const bool   has_tilt   = tilt_slope.cwiseAbs().maxCoeff() > EPSILON;

    // Belt printers: the object is pre-rotated by the belt angle before slicing, so a wall
    // that is vertical in the world advances by one layer height per layer in the sliced
    // frame. The build-plate tilt shift above compensates for that, but its direction has to
    // follow the belt shear -- the sign and axis are already known exactly from the slicing
    // parameters, so take them from there rather than from tan(build_plate_tilt), which
    // carries a magnitude but no direction. Non-belt tilted beds keep the existing behaviour.
    BeltFloorContext ovh_belt_ctx;
    const bool belt_ovh_active = ovh_belt_ctx.init(m_slicing_params, print_cfg);
    const double belt_shear    = ovh_belt_ctx.shear_factor();
    const int    belt_axis     = ovh_belt_ctx.from_axis();
    // FIXME this is a fudge constant!
    double support_tree_tip_diameter = 0.8;
    auto   enforcer_overhang_offset  = scaled<double>(support_tree_tip_diameter);

    // for small overhang removal
    struct OverhangCluster {
        std::map<int, const ExPolygon*> layer_overhangs;
        ExPolygons merged_poly;
        BoundingBox merged_bbox;
        int min_layer = 1e7;
        int max_layer = 0;
        coordf_t offset = 0;
        bool is_cantilever = false;
        bool is_sharp_tail = false;
        bool is_small_overhang = false;
        OverhangCluster(const ExPolygon* expoly, int layer_nr) {
            push_back(expoly, layer_nr);
        }
        void push_back(const ExPolygon* expoly, int layer_nr) {
            layer_overhangs.emplace(layer_nr, expoly);
            auto dilate1 = offset_ex(*expoly, offset);
            if (!dilate1.empty())
                merged_poly = union_ex(merged_poly, dilate1);
            min_layer = std::min(min_layer, layer_nr);
            max_layer = std::max(max_layer, layer_nr);
            merged_bbox.merge(get_extents(dilate1));
        }
        int height() {
            return max_layer - min_layer + 1;
        }
        bool intersects(const ExPolygon& region, int layer_nr, coordf_t offset) {
            if (layer_nr < 1) return false;
            auto it = layer_overhangs.find(layer_nr - 1);
            if (it == layer_overhangs.end()) return false;
            const ExPolygon* overhang = it->second;

            this->offset = offset;
            auto dilate1 = offset_ex(region, offset);
            BoundingBox bbox = get_extents(dilate1);
            if (!merged_bbox.overlap(bbox))
                return false;
            return overlaps({ *overhang }, dilate1);
        }
        // it's basically the combination of push_back and intersects, but saves an offset_ex
        bool push_back_if_intersects(const ExPolygon& region, int layer_nr, coordf_t offset) {
            bool is_intersect = false;
            ExPolygons dilate1;
            BoundingBox bbox;
            do {
                if (layer_nr < 1) break;
                auto it = layer_overhangs.find(layer_nr - 1);
                if (it == layer_overhangs.end()) break;
                const ExPolygon* overhang = it->second;

                this->offset = offset;
                dilate1 = offset_ex(region, offset);
                if (dilate1.empty()) break;
                bbox = get_extents(dilate1);
                if (!merged_bbox.overlap(bbox))
                    break;
                is_intersect = overlaps({ *overhang }, dilate1);
            } while (0);
            if (is_intersect) {
                layer_overhangs.emplace(layer_nr, &region);
                merged_poly = union_ex(merged_poly, dilate1);
                min_layer = std::min(min_layer, layer_nr);
                max_layer = std::max(max_layer, layer_nr);
                merged_bbox.merge(bbox);
            }
            return is_intersect;
        }
    };
    std::vector<OverhangCluster> overhangClusters;

    auto find_and_insert_cluster = [](auto &regionClusters, const ExPolygon &region, int layer_nr, coordf_t offset) {
        OverhangCluster *cluster = nullptr;
        for (int i = 0; i < regionClusters.size(); i++) {
            auto cluster_i = &regionClusters[i];
            if (cluster_i->push_back_if_intersects(region, layer_nr, offset)) {
                cluster = cluster_i;
                break;
            }
        }
        if (!cluster) {
            cluster = &regionClusters.emplace_back(&region, layer_nr);
        }
        return cluster;
    };

    if (!is_tree(stype)) return;

    max_cantilever_dist = 0;
    m_highest_overhang_layer = 0;

    // calc the extrudable expolygons of each layer
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_object->layer_count()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
                if (m_object->print()->canceled())
                    break;
                Layer* layer = m_object->get_layer(layer_nr);
                // Filter out areas whose diameter that is smaller than extrusion_width, but we don't want to lose any details.
                layer->lslices_extrudable = intersection_ex(layer->lslices, offset2_ex(layer->lslices, -extrusion_width_scaled / 2, extrusion_width_scaled));
                layer->loverhangs.clear();
            }
        });

    typedef std::chrono::high_resolution_clock clock_;
    typedef std::chrono::duration<double, std::ratio<1> > second_;
    std::chrono::time_point<clock_> t0{ clock_::now() };
    // main part of overhang detection can be parallel
    tbb::concurrent_vector<ExPolygons> overhangs_all_layers(m_object->layer_count());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_object->layer_count()),
        [&](const tbb::blocked_range<size_t>& range) {
            for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
                if (m_object->print()->canceled())
                    break;

                if (!is_auto(stype) && layer_nr > enforce_support_layers)
                    continue;

                Layer* layer = m_object->get_layer(layer_nr);

                if (layer->lower_layer == nullptr) {
                    for (auto& slice : layer->lslices_extrudable) {
                        auto bbox_size = get_extents(slice).size();
                        if (!((bbox_size.x() > length_thresh_well_supported && bbox_size.y() > length_thresh_well_supported))
                            && g_config_support_sharp_tails) {
                            layer->sharp_tails.push_back(slice);
                            layer->sharp_tails_height.push_back(layer->height);
                        }
                    }
                    continue;
                }

                Layer* lower_layer = layer->lower_layer;
                coordf_t lower_layer_offset = layer_nr < enforce_support_layers ? -0.15 * extrusion_width : (float)lower_layer->height / tan(threshold_rad);
                //lower_layer_offset = std::min(lower_layer_offset, extrusion_width);
                coordf_t support_offset_scaled = scale_(lower_layer_offset);
                ExPolygons& curr_polys = layer->lslices_extrudable;
                ExPolygons& lower_polys = lower_layer->lslices_extrudable;

                // Apply build plate tilt: shift lower layer polygons to simulate tilted gravity
                //
                // On a belt the object's very first slice can come out empty (the bottom
                // vertex is a sub-extrudable sliver), leaving the layer above it with an
                // empty predecessor even though it rests on the belt. That case needs no
                // special handling here: the belt surface is unioned into effective_lower
                // below and sampled at the bottom of the layer, so a contacting island is
                // covered and a genuinely floating one still reports its overhang. Doing it
                // that way keeps the decision per-island -- an earlier whole-layer skip,
                // conditioned on the nearest point of the *union* of the cross-section,
                // let one contacting island silence a separate floating one.
                ExPolygons shifted_lower;
                if (belt_ovh_active || has_tilt) {
                    shifted_lower = lower_polys; // copy
                    const double lh = lower_layer->height;
                    Point tilt_shift(0, 0);
                    if (belt_ovh_active) {
                        // Advance the lower layer along the belt by exactly the amount a
                        // world-vertical wall moves per layer, so such a wall stops reading
                        // as an overhang. Sign comes from the shear, not from a tilt angle.
                        const coord_t d = coord_t(-scale_(lh * belt_shear));
                        if (belt_axis == 0) tilt_shift.x() = d; else tilt_shift.y() = d;
                    } else {
                        tilt_shift = Point::new_scale(tilt_slope * lh);
                    }
                    translate(shifted_lower, tilt_shift);
                }
                ExPolygons effective_lower = (belt_ovh_active || has_tilt) ? shifted_lower : lower_polys;

                // Belt printers: material resting on the belt is held up by the belt, not by
                // the layer below it, so the belt surface counts as support from underneath.
                // Without this the object's belt-contact face reads as a fresh overhang on
                // every layer -- the leading strip that produced the spurious support nub.
                if (belt_ovh_active) {
                    // surface_polygon() is a +/-1000mm half-plane. Unioning that raw with
                    // 20mm-scale geometry and then offsetting it puts a huge dynamic range
                    // through Clipper, which left intermittent artefacts every few layers.
                    // Clip it to the layer's own bounding box first.
                    // Evaluate the belt surface at the BOTTOM of the layer, not its top:
                    // a layer meets the belt across its whole thickness, and print_z is the
                    // top. On the object's first layer -- which is thicker, and whose lower
                    // layer is empty -- using print_z left the leading 0.37mm uncovered and
                    // produced the one remaining spurious overhang.
                    Polygons belt_surface = ovh_belt_ctx.surface_polygon(layer->print_z - layer->height);
                    if (! belt_surface.empty()) {
                        BoundingBox clip_bb = get_extents(curr_polys);
                        clip_bb.merge(get_extents(lower_polys));
                        clip_bb.offset(scale_(10.));
                        belt_surface = intersection(belt_surface, Polygons{ clip_bb.polygon() });
                        if (! belt_surface.empty()) {
                            append(effective_lower, union_ex(belt_surface));
                            effective_lower = union_ex(effective_lower);
                        }
                    }
                }

                // normal overhang
                ExPolygons lower_layer_offseted = offset_ex(effective_lower, support_offset_scaled, SUPPORT_SURFACES_OFFSET_PARAMETERS);
                overhangs_all_layers[layer_nr] = diff_ex(curr_polys, lower_layer_offseted);

                double duration{ std::chrono::duration_cast<second_>(clock_::now() - t0).count() };
                if (duration > 30 || overhangs_all_layers[layer_nr].size() > 100) {
                    BOOST_LOG_TRIVIAL(info) << "detect_overhangs takes more than 30 secs, skip cantilever and sharp tails detection: layer_nr=" << layer_nr << " duration=" << duration;
                    config_detect_sharp_tails = false;
                    config_remove_small_overhangs = false;
                    continue;
                }
                if (is_auto(stype) && config_detect_sharp_tails)
                {
                    // BBS detect sharp tail
                    // On a belt, "below" has to include the belt itself and the
                    // shear-advanced lower layer, or every belt-contact island reads as
                    // a sharp tail -- which is what the empty-predecessor skip above was
                    // really masking. effective_lower is exactly that notion of below.
                    const ExPolygons &tail_lower = belt_ovh_active ? effective_lower : lower_polys;
                    // Each island is tested only against the lower islands whose box meets its own; overlaps() tries
                    // every pair, which is quadratic in the island counts of the two layers.
                    std::vector<BoundingBox> lower_bboxes;
                    lower_bboxes.reserve(tail_lower.size());
                    for (const ExPolygon &lower : tail_lower)
                        lower_bboxes.emplace_back(get_extents(lower));
                    for (const ExPolygon& expoly : curr_polys) {
                        bool  is_sharp_tail = false;
                        // 1. nothing below
                        // this is a sharp tail region if it's floating and non-ignorable
                        const ExPolygons  expanded = offset_ex(expoly, 0.1 * extrusion_width_scaled);
                        const BoundingBox bbox     = get_extents(expanded);
                        ExPolygons        lower_nearby;
                        for (size_t i = 0; i < tail_lower.size(); ++i)
                            if (lower_bboxes[i].overlap(bbox))
                                lower_nearby.emplace_back(tail_lower[i]);
                        // As overlaps(expanded, lower_nearby), with each lower island cut to the island's box first:
                        // below a fine relief the lower layer is a few islands with thousands of holes, and the whole
                        // of that boundary would otherwise be intersected once per island above.
                        const auto overlaps_nearby = [&]() {
                            for (const ExPolygon &a : expanded) {
                                if (a.empty())
                                    continue;
                                const BoundingBox a_bbox = get_extents(a);
                                for (const ExPolygon &b : lower_nearby) {
                                    if (b.empty() || !get_extents(b).overlap(a_bbox))
                                        continue;
                                    const Polygons b_near = ClipperUtils::clip_clipper_polygons_with_subject_bbox(b, a_bbox.inflated(SCALED_EPSILON));
                                    if (!intersection_pl(to_polylines(b_near), a).empty() || b.contains(a.contour.points.front()))
                                        return true;
                                }
                            }
                            return false;
                        };
                        if (!overlaps_nearby()) {
                            is_sharp_tail = !offset_ex(expoly, -0.1 * extrusion_width_scaled).empty();
                        }

                        if (is_sharp_tail) {
                            layer->sharp_tails.push_back(expoly);
                            layer->sharp_tails_height.push_back(0);

                            has_sharp_tails = true;
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
							SVG::export_expolygons(debug_out_path("sharp_tail_orig_%.02f.svg", layer->print_z), { expoly });
#endif
						}
                    }
                }


                // check cantilever
                // lower_layer_offset may be very small, so we need to do max and then add 0.1
                lower_layer_offseted = offset_ex(lower_layer_offseted, scale_(std::max(extrusion_width - lower_layer_offset, 0.) + 0.1));
                for (ExPolygon& poly : overhangs_all_layers[layer_nr]) {
                    auto cluster_boundary_ex = intersection_ex(poly, lower_layer_offseted);
                    Polygons cluster_boundary = to_polygons(cluster_boundary_ex);
                    if (cluster_boundary.empty()) continue;
                    double dist_max = 0;
                    for (auto& pt : poly.contour.points) {
                        double dist_pt = std::numeric_limits<double>::max();
                        for (auto& ply : cluster_boundary) {
                            double d = ply.distance_to(pt);
                            dist_pt = std::min(dist_pt, d);
                        }
                        dist_max = std::max(dist_max, dist_pt);
                    }
                    if (dist_max > scale_(3)) {  // is cantilever if the farmost point is larger than 3mm away from base
                        max_cantilever_dist = std::max(max_cantilever_dist, dist_max);
                        layer->cantilevers.emplace_back(poly);
                        BOOST_LOG_TRIVIAL(debug) << "found a cantilever cluster. layer_nr=" << layer_nr << dist_max;
                        has_cantilever = true;
                    }
                }
            }
        }
    ); // end tbb::parallel_for

    BOOST_LOG_TRIVIAL(info) << "max_cantilever_dist=" << max_cantilever_dist;
    if (check_support_necessity)
        return;

    // check if the sharp tails should be extended higher
    if (is_auto(stype) && config_detect_sharp_tails) {
        for (size_t layer_nr = 0; layer_nr < m_object->layer_count(); layer_nr++) {
            if (m_object->print()->canceled())
                break;

            Layer* layer = m_object->get_layer(layer_nr);
            Layer* lower_layer = layer->lower_layer;
            if (!lower_layer)
                continue;

            // BBS detect sharp tail
            const ExPolygons& lower_layer_sharptails = lower_layer->sharp_tails;
            const auto& lower_layer_sharptails_height = lower_layer->sharp_tails_height;
            for (ExPolygon& expoly : layer->lslices_extrudable) {
                bool  is_sharp_tail = false;
                float accum_height = layer->height;
                do {
                    // 2. something below
                    // check whether this is above a sharp tail region.

                    // 2.1 If no sharp tail below, this is considered as common region.
                    ExPolygons supported_by_lower = intersection_ex({ expoly }, lower_layer_sharptails);
                    if (supported_by_lower.empty()) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.2 If sharp tail below, check whether it support this region enough.
#if 0
                    // judge by area isn't reliable, failure cases include 45 degree rotated cube
                    float       supported_area = area(supported_by_lower);
                    if (supported_area > area_thresh_well_supported) {
                        is_sharp_tail = false;
                        break;
                    }
#endif
                    BoundingBox bbox = get_extents(supported_by_lower);
                    if (bbox.size().x() > length_thresh_well_supported && bbox.size().y() > length_thresh_well_supported) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.3 check whether sharp tail exceed the max height
                    for(size_t i=0;i<lower_layer_sharptails.size();i++) {
                        if (lower_layer_sharptails[i].overlaps(expoly)) {
                            accum_height += lower_layer_sharptails_height[i];
                            break;
                        }
                    }
                    if (accum_height > sharp_tail_max_support_height) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.4 if the area grows fast than threshold, it get connected to other part or
                    // it has a sharp slop and will be auto supported.
                    ExPolygons new_overhang_expolys = diff_ex({ expoly }, lower_layer_sharptails);
                    if ((get_extents(new_overhang_expolys).size() - get_extents(lower_layer_sharptails).size()).both_comp(Point(scale_(5), scale_(5)), ">") || !offset_ex(new_overhang_expolys, -5.0 * extrusion_width_scaled).empty()) {
                        is_sharp_tail = false;
                        break;
                    }

                    // 2.5 mark the expoly as sharptail
                    is_sharp_tail = true;
                } while (0);

                if (is_sharp_tail) {
                    layer->sharp_tails.push_back(expoly);
                    layer->sharp_tails_height.push_back( accum_height);
                }

            }
        }
    }

    // group overhang clusters
    for (size_t layer_nr = 0; layer_nr < m_object->layer_count(); layer_nr++) {
        if (m_object->print()->canceled())
            break;
        Layer* layer = m_object->get_layer(layer_nr);
        for (auto& overhang : overhangs_all_layers[layer_nr]) {
            OverhangCluster* cluster = find_and_insert_cluster(overhangClusters, overhang, layer_nr, extrusion_width_scaled);
            if (overlaps({ overhang }, layer->cantilevers))
                cluster->is_cantilever = true;
        }
    }

    auto enforcers = m_object->slice_support_enforcers();
    auto blockers  = m_object->slice_support_blockers();
    m_vertical_enforcer_points.clear();
    m_object->project_and_append_custom_facets(false, EnforcerBlockerType::ENFORCER, enforcers, &m_vertical_enforcer_points);
    m_object->project_and_append_custom_facets(false, EnforcerBlockerType::BLOCKER, blockers);

    if (is_auto(stype) && config_remove_small_overhangs) {
        // remove small overhangs
        for (auto& cluster : overhangClusters) {
            // 3. check whether the small overhang is sharp tail
            cluster.is_sharp_tail = false;
            for (size_t layer_id = cluster.min_layer; layer_id <= cluster.max_layer; layer_id++) {
                Layer* layer = m_object->get_layer(layer_id);
                if (overlaps(layer->sharp_tails, cluster.merged_poly)) {
                    cluster.is_sharp_tail = true;
                    break;
                }
            }

            if (!cluster.is_sharp_tail && !cluster.is_cantilever) {
                // 2. check overhang cluster size is smaller than 3.0 * fw_scaled
                auto erode1 = offset_ex(cluster.merged_poly, -1 * extrusion_width_scaled);
                Point bbox_sz = get_extents(erode1).size();
                if (bbox_sz.x() < 2 * extrusion_width_scaled || bbox_sz.y() < 2 * extrusion_width_scaled) {
                    cluster.is_small_overhang = true;
                }
            }

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
            const Layer* layer1 = m_object->get_layer(cluster.min_layer);
            std::string fname = debug_out_path("overhangCluster_%d-%d_%.2f-%.2f_tail=%d_cantilever=%d_small=%d.svg",
                cluster.min_layer, cluster.max_layer, layer1->print_z, m_object->get_layer(cluster.max_layer)->print_z,
                cluster.is_sharp_tail, cluster.is_cantilever, cluster.is_small_overhang);
            SVG::export_expolygons(fname, {
                { layer1->lslices, {"min_layer_lslices","red",0.5} },
                { m_object->get_layer(cluster.max_layer)->lslices, {"max_layer_lslices","yellow",0.5} },
                { cluster.merged_poly,{"overhang", "blue", 0.5} },
                { cluster.is_cantilever? layer1->cantilevers: offset_ex(cluster.merged_poly, -1 * extrusion_width_scaled), {cluster.is_cantilever ? "cantilever":"erode1","green",0.5}} });
#endif
        }
    }

    for (auto& cluster : overhangClusters) {
        if (cluster.is_small_overhang) continue;
        // collect overhangs that's not small overhangs
        for (auto it = cluster.layer_overhangs.begin(); it != cluster.layer_overhangs.end(); it++) {
            int  layer_nr   = it->first;
            auto p_overhang = it->second;
            m_object->get_layer(layer_nr)->loverhangs.emplace_back(*p_overhang);
        }
    }

    // In explicit-only mode a painted column is itself a local support request.
    // Do not enable automatic overhangs elsewhere on the model.
    if (stype == stIonian && m_object->instances().size() == 1 && m_object->layer_count() > 1) {
        const auto &marks = m_object->instances().front().model_instance->ionian_column_points;
        const auto transform = m_object->trafo_sliced();
        const auto &layers = m_object->layers();
        const double search_z = std::max(double(config.layer_height.value), EPSILON);
        const double radius = std::max(0.5 * config.ionian_branch_min_diameter.value, 3. * extrusion_width);
        for (const auto &mark : marks) {
            if (m_object->print()->canceled()) break;
            const Vec3d point = transform * mark;
            if (!point.allFinite() || point.cwiseAbs().maxCoeff() >=
                    SCALING_FACTOR * (std::numeric_limits<coord_t>::max() / 4)) continue;
            const Point xy = Point::new_scale(point.x(), point.y());
            const ExPolygons window{ExPolygon(ionian_circle_polygon(xy, radius))};
            const auto first = std::lower_bound(layers.begin() + 1, layers.end(), point.z() - search_z,
                [](const Layer *layer, double z) { return layer->slice_z < z; });
            Layer *best_layer = nullptr;
            ExPolygons best_contact;
            double best_distance = std::numeric_limits<double>::infinity();
            for (auto it = first; it != layers.end() && (*it)->slice_z <= point.z() + search_z; ++it) {
                Layer *layer = *it;
                const double distance = std::abs(layer->slice_z - 0.5 * layer->height - point.z());
                if (distance >= best_distance || !layer->lower_layer) continue;
                auto contact = diff_ex(intersection_ex(window, layer->lslices_extrudable),
                                       layer->lower_layer->lslices_extrudable);
                const size_t index = size_t(it - layers.begin());
                if (index < blockers.size() && !blockers[index].empty())
                    contact = diff_ex(contact, offset_ex(union_(blockers[index]), scale_(radius_sample_resolution)));
                contact.erase(std::remove_if(contact.begin(), contact.end(), [&](const ExPolygon &p) {
                    return !is_inside_ex(p, xy);
                }), contact.end());
                if (contact.empty()) continue;
                best_distance = distance;
                best_layer = layer;
                best_contact = std::move(contact);
            }
            if (best_layer) {
                append(best_layer->loverhangs, best_contact);
                ionian_trace("[IONIAN] manual marker seeded model layer=" + std::to_string(best_layer->id()));
            }
        }
    }

    int layers_with_overhangs = 0;
    int layers_with_enforcers = 0;
    for (int layer_nr = 0; layer_nr < m_object->layer_count(); layer_nr++) {
        if (m_object->print()->canceled())
            break;

        auto layer = m_object->get_layer(layer_nr);
        auto lower_layer = layer->lower_layer;

        // add support for every 1mm height for sharp tails
        ExPolygons sharp_tail_overhangs;
        if (lower_layer == nullptr)
            sharp_tail_overhangs = layer->sharp_tails;
        else {
            ExPolygons lower_layer_expanded = offset_ex(lower_layer->lslices_extrudable, SCALED_RESOLUTION);
            for (size_t i = 0; i < layer->sharp_tails_height.size();i++) {
                ExPolygons areas = diff_clipped({ layer->sharp_tails[i]}, lower_layer_expanded);
                float accum_height = layer->sharp_tails_height[i];
                if (!areas.empty() && int(accum_height * 10) % 5 == 0) {
                    append(sharp_tail_overhangs, areas);
                    has_sharp_tails = true;
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                    SVG::export_expolygons(debug_out_path("sharp_tail_%.02f.svg", layer->print_z), areas);
#endif
                }
            }
        }

        if (layer_nr < blockers.size()) {
            // Arthur: union_ is a must because after mirroring, the blocker polygons are in left-hand coordinates, ie clockwise,
            // which are not valid polygons, and will be removed by offset_ex. union_ can make these polygons right.
            ExPolygons blocker = offset_ex(union_(blockers[layer_nr]), scale_(radius_sample_resolution));
            layer->loverhangs = diff_ex(layer->loverhangs, blocker);
            layer->cantilevers = diff_ex(layer->cantilevers, blocker);
            sharp_tail_overhangs = diff_ex(sharp_tail_overhangs, blocker);
        }

        if (support_critical_regions_only && is_auto(stype)) {
            layer->loverhangs.clear();  // remove oridinary overhangs, only keep cantilevers and sharp tails (added later)
            append(layer->loverhangs, layer->cantilevers);
        }

        if (max_bridge_length > 0 && layer->loverhangs.size() > 0 && lower_layer) {
            // do not break bridge as the interface will be poor, see #4318
            bool break_bridge = false;
            m_object->remove_bridges_from_contacts(lower_layer, layer, extrusion_width_scaled, &layer->loverhangs, max_bridge_length, break_bridge);
        }

		int nDetected = layer->loverhangs.size();
        // enforcers now follow same logic as normal support. See STUDIO-3692
        if (layer_nr < enforcers.size() && lower_layer) {
            ExPolygons enforced_overhangs   = intersection_ex(diff_ex(layer->lslices_extrudable, lower_layer->lslices_extrudable), enforcers[layer_nr]);
            if (!enforced_overhangs.empty()) {
                // FIXME this is a hack to make enforcers work on steep overhangs. See STUDIO-7538.
                enforced_overhangs = diff_ex(offset_ex(enforced_overhangs, enforcer_overhang_offset), lower_layer->lslices_extrudable);
                append(layer->loverhangs, enforced_overhangs);
            }
        }
        int nEnforced = layer->loverhangs.size();

        // add sharp tail overhangs
        append(layer->loverhangs, sharp_tail_overhangs);

        // fill overhang_types
        for (size_t i = 0; i < layer->loverhangs.size(); i++)
            overhang_types.emplace(&layer->loverhangs[i], i < nDetected ? OverhangType::Detected :
                i < nEnforced ? OverhangType::Enforced : OverhangType::SharpTail);

        if (!layer->loverhangs.empty()) {
            layers_with_overhangs++;
            m_highest_overhang_layer = std::max(m_highest_overhang_layer, size_t(layer_nr));
        }
        if (nEnforced > 0) layers_with_enforcers++;
        if (!layer->cantilevers.empty()) has_cantilever = true;
    }

    BOOST_LOG_TRIVIAL(info) << "Tree support overhang detection done. " << layers_with_overhangs << " layers with overhangs. nEnforced=" << layers_with_enforcers;

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
    for (const Layer* layer : m_object->layers()) {
        if (layer->loverhangs.empty() && (blockers.size()<=layer->id() || blockers[layer->id()].empty()))
            continue;

        SVG::export_expolygons(debug_out_path("overhang_areas_%d_%.2f.svg",layer->id(), layer->print_z), {
            { m_object->get_layer(layer->id())->lslices_extrudable, {"lslices_extrudable","yellow",0.5} },
            { layer->loverhangs, {"overhang","red",0.5} }
            });

        if (enforcers.size() > layer->id()) {
            SVG svg(format("SVG/enforcer_%s.svg", layer->print_z), m_object->bounding_box());
            if (svg.is_opened()) {
                svg.draw_outline(m_object->get_layer(layer->id())->lslices_extrudable, "yellow");
                svg.draw(enforcers[layer->id()], "red");
            }
        }
        if (blockers.size() > layer->id()) {
            SVG svg(format("SVG/blocker_%s.svg", layer->print_z), m_object->bounding_box());
            if (svg.is_opened()) {
                svg.draw_outline(m_object->get_layer(layer->id())->lslices_extrudable, "yellow");
                svg.draw(blockers[layer->id()], "red");
            }
        }
    }
#endif
}

// create support layers for raft and tree support
// if support is disabled, only raft layers are created
void IonianSupport::create_tree_support_layers()
{
    int layer_id = 0;
    if (m_raft_layers > 0) { //create raft layers
        coordf_t raft_print_z = 0.f;
        coordf_t raft_slice_z = 0.f;
        {
            // Do not add the raft contact layer, 1st layer should use first_print_layer_height
            coordf_t height = m_slicing_params.first_print_layer_height;
            raft_print_z += height;
            raft_slice_z = raft_print_z - height / 2;
            m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
        }
        // Insert the base layers.
        for (size_t i = 1; i < m_slicing_params.base_raft_layers; i++) {
            coordf_t height = m_slicing_params.base_raft_layer_height;
            raft_print_z += height;
            raft_slice_z = raft_print_z - height / 2;
            m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
        }
        // Insert the interface layers.
        for (size_t i = 0; i < m_slicing_params.interface_raft_layers; i++) {
            coordf_t height = m_slicing_params.interface_raft_layer_height;
            raft_print_z += height;
            raft_slice_z = raft_print_z - height / 2;
            m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
        }

        // Layers between the raft contacts and bottom of the object.
        double dist_to_go = m_slicing_params.object_print_z_min - raft_print_z;
        // ORCA: Guard tiny residual raft-to-object gaps so the EPSILON-biased ceil()
        // below cannot turn them into zero steps after floating-point accumulation.
        if (dist_to_go > EPSILON) {
            // ORCA: Bias by EPSILON so near-equal gaps do not get an extra split from FP noise.
            auto nsteps = int(ceil((dist_to_go - EPSILON) / m_slicing_params.max_suport_layer_height));
            double height = dist_to_go / nsteps;
            for (int i = 0; i < nsteps; ++i) {
                raft_print_z += height;
                raft_slice_z = raft_print_z - height / 2;
                m_object->add_tree_support_layer(layer_id++, height, raft_print_z, raft_slice_z);
            }
        }
        m_raft_layers = layer_id;
    }
}

static inline BoundingBox fill_expolygon_generate_paths(
    ExtrusionEntitiesPtr    &dst,
    ExPolygon               &expolygon,
    Fill                    *filler,
    const FillParams        &fill_params,
    ExtrusionRole            role,
    const Flow              &flow, double boundary_clearance = 0.)
{
    const auto allowed = boundary_clearance > 0.
        ? offset_ex(expolygon, -0.5 * flow.scaled_width() - boundary_clearance, jtRound)
        : ExPolygons{};
    Surface surface(stInternal, std::move(expolygon));
    Polylines polylines;
    try {
        polylines = filler->fill_surface(&surface, fill_params);
    } catch (InfillFailedException &) {
    }

    if (boundary_clearance > 0.) {
        Polylines contained;
        for (auto &path : polylines) {
            if (diff_pl(Polylines{path}, allowed).empty()) {
                contained.push_back(std::move(path));
            } else {
                auto fragments = intersection_pl(Polylines{path}, allowed);
                restore_source_path_order(path, fragments);
                append(contained, std::move(fragments));
            }
        }
        polylines = std::move(contained);
    }

    BoundingBox fill_bbox;
    if (!polylines.empty()) {
        fill_bbox = polylines[0].bounding_box();
        for (auto& polyline : polylines)
            fill_bbox.merge(polyline.bounding_box());
    }

    extrusion_entities_append_paths(dst, std::move(polylines), role, flow.mm3_per_mm(), flow.width(), flow.height());

    return fill_bbox;
}

static inline std::vector<BoundingBox> fill_expolygons_generate_paths(
    ExtrusionEntitiesPtr   &dst,
    ExPolygons             &expolygons,
    Fill                   *filler,
    const FillParams       &fill_params,
    ExtrusionRole           role,
    const Flow             &flow, double boundary_clearance = 0.)
{
    std::vector<BoundingBox> fill_boxes;
    for (ExPolygon& expoly : expolygons) {
        auto box = fill_expolygon_generate_paths(dst, expoly, filler, fill_params, role, flow, boundary_clearance);
        fill_boxes.emplace_back(box);
    }
    return fill_boxes;
}

static void _make_loops(ExtrusionEntitiesPtr& loops_entities, ExPolygons &support_area, ExtrusionRole role, size_t wall_count, const Flow &flow)
{
    Polygons       loops;
    std::map<ExPolygon *, int> depth_per_expoly;
    std::list<ExPolygon> expoly_list;

    for (ExPolygon &expoly : support_area) {
        expoly_list.emplace_back(std::move(expoly));
        depth_per_expoly.insert({&expoly_list.back(), 0});
    }
    if (expoly_list.empty()) return;

    while (!expoly_list.empty()) {
        polygons_append(loops, to_polygons(expoly_list.front()));

        auto first_iter = expoly_list.begin();
        auto depth_iter = depth_per_expoly.find(&expoly_list.front());
        if (depth_iter->second + 1 < wall_count) {
            //ExPolygons expolys_new = offset_ex(expoly_list.front(), -float(flow.scaled_spacing()), jtSquare);
            // shrink and then dilate to prevent overlapping and overflow
            ExPolygons expolys_new = offset2_ex({expoly_list.front()}, -1.4 * float(flow.scaled_spacing()), .4 * float(flow.scaled_spacing()));

            for (ExPolygon &expoly : expolys_new) {
                auto new_iter = expoly_list.insert(expoly_list.begin(), expoly);
                depth_per_expoly.insert({&*new_iter, depth_iter->second + 1});
            }
        }
        depth_per_expoly.erase(depth_iter);
        expoly_list.erase(first_iter);
    }

    extrusion_entities_append_loops(loops_entities, std::move(loops), role, float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));

}

static void make_perimeter_and_inner_brim(ExtrusionEntitiesPtr &dst, const ExPolygon &support_area, size_t wall_count, const Flow &flow, ExtrusionRole role)
{
    Polygons   loops;
    ExPolygons support_area_new = offset_ex(support_area, -0.5f * float(flow.scaled_spacing()), jtSquare);
    _make_loops(dst, support_area_new, role, wall_count, flow);
}

static void make_perimeter_and_infill(ExtrusionEntitiesPtr& dst, const ExPolygon& support_area, size_t wall_count, const Flow& flow, ExtrusionRole role, Fill* filler_support, double support_density, bool infill_first=true, double boundary_clearance=0.)
{
    Polygons   loops;
    const double inset = boundary_clearance > 0. ? 0.5 * flow.scaled_width() + boundary_clearance :
        0.5 * flow.scaled_spacing();
    ExPolygons support_area_new = offset_ex(support_area, -inset, boundary_clearance > 0. ? jtRound : jtSquare);

    // draw infill
    FillParams fill_params;
    fill_params.density = support_density;
    fill_params.dont_adjust = true;
    ExPolygons to_infill = offset_ex(support_area, -float(wall_count) * float(flow.scaled_spacing()), jtSquare);
    std::vector<BoundingBox> fill_boxes = fill_expolygons_generate_paths(dst, to_infill, filler_support, fill_params, role, flow);

    // allow wall_count to be zero, which means only draw infill
    if (wall_count == 0) {
        for (auto fill_bbox : fill_boxes)
        {
            // extend bounding box on x-axis
            if (cos(filler_support->angle)>=sin(filler_support->angle)) {
                fill_bbox.min[0] -= scale_(10);
                fill_bbox.max[0] += scale_(10);
            }
            else {
                fill_bbox.min[1] -= scale_(10);
                fill_bbox.max[1] += scale_(10);
            }
            support_area_new = diff_ex(support_area_new, offset_ex(to_expolygons({ fill_bbox.polygon() }), 0.5*flow.scaled_width()));
        }
        // filter out small areas
        for (auto it = support_area_new.begin(); it != support_area_new.end(); ) {
            if (offset_ex(*it, -flow.scaled_width()).empty())
                it = support_area_new.erase(it);
            else
                it++;
        }
    }

    { // draw loops
        ExtrusionEntitiesPtr loops_entities;
        _make_loops(loops_entities, support_area_new, role, wall_count, flow);

        if (infill_first)
            dst.insert(dst.end(), loops_entities.begin(), loops_entities.end());
        else { // loops first
            loops_entities.insert(loops_entities.end(), dst.begin(), dst.end());
            dst = std::move(loops_entities);
        }
    }

    // Orca: Some entities are direct paths, so check the type before testing for an empty collection.
    dst.erase(std::remove_if(dst.begin(), dst.end(), [](ExtrusionEntity *entity) {
        return entity != nullptr && entity->is_collection() && static_cast<ExtrusionEntityCollection *>(entity)->empty();
    }), dst.end());

    if (infill_first) {
        // sort regions to reduce travel
        Points ordering_points;
        for (const auto& area : dst)
            ordering_points.push_back(area->first_point());
        std::vector<Points::size_type> order = chain_points(ordering_points);
        ExtrusionEntitiesPtr new_dst;
        new_dst.reserve(ordering_points.size());
        for (size_t i : order)
            new_dst.emplace_back(dst[i]);
        dst = new_dst;
    }
}

// Find the narrowest shell that backs neighboring walls which retreat into
// this section. Expansion outside this section is limited by the profile
// generator, not by adding inward walls. Sample only touching Z slabs.
static size_t ionian_shell_wall_count(const ExPolygon &section, const Flow &flow,
    const SupportLayer &current, const SupportLayer *below, const SupportLayer *above,
    size_t preferred_count, double resolution)
{
    const double width = flow.scaled_width();
    const double spacing = flow.scaled_spacing();
    if (width <= 0. || spacing <= 0.) return 1;
    const auto bounds = get_extents(section);
    Polylines targets;
    const auto add_neighbor = [&](const SupportLayer *layer) {
        if (!layer) return;
        const double seam = layer->print_z < current.print_z ?
            current.bottom_z() - layer->print_z : layer->bottom_z() - current.print_z;
        if (std::abs(seam) > 0.001) return;
        for (const auto &neighbor : layer->base_areas) {
            if (!bounds.overlap(get_extents(neighbor))) continue;
            for (const auto &center : offset_ex(ExPolygons{neighbor}, -0.5 * width, jtRound)) {
                targets.push_back(to_polyline(center.contour));
                for (const auto &hole : center.holes) targets.push_back(to_polyline(hole));
            }
        }
    };
    add_neighbor(below);
    add_neighbor(above);
    const auto span = bounds.size();
    const size_t max_count = 1 + size_t(std::max(0.,
        (0.5 * double(std::min(span.x(), span.y())) - 0.5 * width) / spacing));
    // Check only the as-yet uncovered core. Reserve a quarter bead of overlap
    // rather than accepting a centerline that only touches the wall envelope.
    for (size_t count = 1; count < max_count; ++count) {
        const auto core = offset_ex(ExPolygons{section},
            -(0.75 * width + (count - 1) * spacing), jtRound);
        bool uncovered = false;
        for (const auto &line : intersection_pl(targets, core))
            if (line.length() > resolution) { uncovered = true; break; }
        if (!uncovered && count >= preferred_count) return count;
        if (offset_ex(ExPolygons{section}, -(0.5 * width + count * spacing), jtRound).empty())
            return count; // no room for another full-width centerline
    }
    return max_count;
}

void IonianSupport::generate_toolpaths(const FallbackLayers &ordinary)
{
    m_footing_paths.clear();
    m_footing_paths.resize(m_base_plate_layers);
    const PrintObjectConfig &object_config = m_object->config();
    coordf_t support_extrusion_width = m_support_params.support_extrusion_width;
    coordf_t nozzle_diameter = nozzle_diameter_for_filament(*m_print_config, object_config.support_filament, m_object->print()->is_BBL_printer());
    coordf_t layer_height = object_config.layer_height.value;
    // The shared setting uses 0 for Auto; Ionian shafts use one wall in Auto.
    const size_t wall_count = std::max(1, object_config.tree_support_wall_count.value);
    constexpr size_t end_wall_count = 2;
    std::map<double, BoundingBox> board_finish_bounds;
    for (const auto &[top, board] : m_shared_platforms)
        for (const auto &height : board.finish_layers)
            board_finish_bounds[height.print_z].merge(get_extents(board.footprint));
    const double board_clearance = scale_(std::max(0.001, m_print_config->resolution.value));

    // Check if set to zero, use default if so.
    if (support_extrusion_width <= 0.0)
        support_extrusion_width = Flow::auto_extrusion_width(FlowRole::frSupportMaterial, (float)nozzle_diameter);

    // coconut: use same intensity settings as SupportMaterial.cpp
    auto m_support_material_interface_flow = support_material_interface_flow(m_object, float(m_slicing_params.layer_height));
    coordf_t interface_spacing = object_config.support_interface_spacing.value + m_support_material_interface_flow.spacing();
    coordf_t bottom_interface_spacing = object_config.support_bottom_interface_spacing.value + m_support_material_interface_flow.spacing();
    coordf_t interface_density = std::min(1., m_support_material_interface_flow.spacing() / interface_spacing);
    coordf_t bottom_interface_density = std::min(1., m_support_material_interface_flow.spacing() / bottom_interface_spacing);

    const coordf_t branch_radius = object_config.tree_support_branch_diameter.value / 2;
    const coordf_t branch_radius_scaled = scale_(branch_radius);

    if (m_object->support_layers().empty())
        return;

    // calculate fill areas for raft layers
    ExPolygons raft_areas;
    if (m_object->layer_count() > 0) {
        const Layer *layer = m_object->layers().front();
        for (const ExPolygon &expoly : layer->lslices) {
            raft_areas.push_back(expoly);
        }
    }

    if (m_object->support_layer_count() > m_raft_layers) {
        const SupportLayer *ts_layer = m_object->get_support_layer(m_raft_layers);
        for (const ExPolygon& expoly : ts_layer->floor_areas)
            raft_areas.push_back(expoly);
        for (const ExPolygon& expoly : ts_layer->roof_areas)
            raft_areas.push_back(expoly);
        for (const ExPolygon& expoly : ts_layer->base_areas)
            raft_areas.push_back(expoly);
    }

    raft_areas = offset_ex(raft_areas, scale_(object_config.raft_first_layer_expansion));

    size_t layer_nr = 0;
    for (; layer_nr < m_slicing_params.base_raft_layers; layer_nr++) {
        SupportLayer *ts_layer = m_object->get_support_layer(layer_nr);
        coordf_t expand_offset = (layer_nr == 0 ? m_object_config->raft_first_layer_expansion.value : 0.);
        auto raft_areas1 = offset_ex(raft_areas, scale_(expand_offset));

        Flow support_flow = Flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
        Fill* filler_raft = Fill::new_from_type(ipRectilinear);
        filler_raft->angle = layer_nr == 0 ? PI/2 : 0;
        filler_raft->spacing = support_flow.spacing();

        FillParams fill_params;
        coordf_t raft_density = std::min(1., support_flow.spacing() / (object_config.support_base_pattern_spacing.value + support_flow.spacing()));
        fill_params.density = layer_nr == 0 ? object_config.raft_first_layer_density * 0.01 : raft_density;
        fill_params.dont_adjust = true;

        // wall of first layer raft
        if (layer_nr == 0) {
            Flow flow = Flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
            extrusion_entities_append_loops(ts_layer->support_fills.entities, to_polygons(raft_areas1), erSupportMaterial,
                        float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));
            raft_areas1 = offset_ex(raft_areas1, -flow.scaled_spacing() / 2.);
        }
        fill_expolygons_generate_paths(ts_layer->support_fills.entities, raft_areas1,
            filler_raft, fill_params, erSupportMaterial, support_flow);
    }

    // subtract the non-raft support bases, otherwise we'll get support base on top of raft interfaces which is not stable
    ExPolygons first_non_raft_base;
    SupportLayer* first_non_raft_layer = m_object->get_support_layer(m_raft_layers);
    if (first_non_raft_layer) {
        for (auto& area_group : first_non_raft_layer->area_groups) {
            if (area_group.type == SupportLayer::BaseType)
                first_non_raft_base.emplace_back(*area_group.area);
        }
    }
    first_non_raft_base = offset_ex(first_non_raft_base, support_extrusion_width);
    ExPolygons raft_base_areas = intersection_ex(raft_areas, first_non_raft_base);
    ExPolygons raft_interface_areas = diff_ex(raft_areas, raft_base_areas);


    // raft interfaces
    for (layer_nr = m_slicing_params.base_raft_layers;
         layer_nr < m_slicing_params.base_raft_layers + m_slicing_params.interface_raft_layers;
         layer_nr++)
    {
        SupportLayer *ts_layer = m_object->get_support_layer(layer_nr);

        Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
        Fill* filler_interface = Fill::new_from_type(ipRectilinear);
        filler_interface->angle = M_PI_2;  // interface should be perpendicular to base
        filler_interface->spacing = support_flow.spacing();

        FillParams fill_params;
        fill_params.density = interface_density;
        fill_params.dont_adjust = true;

        fill_expolygons_generate_paths(ts_layer->support_fills.entities, raft_interface_areas,
            filler_interface, fill_params, erSupportMaterialInterface, support_flow);

        fill_params.density = object_config.raft_first_layer_density * 0.01;
        fill_expolygons_generate_paths(ts_layer->support_fills.entities, raft_base_areas,
            filler_interface, fill_params, erSupportMaterial, support_flow);
    }

    // layers between raft and object
    for (; layer_nr < m_raft_layers; layer_nr++) {
        SupportLayer *ts_layer = m_object->get_support_layer(layer_nr);
        Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
        Fill* filler_raft = Fill::new_from_type(ipRectilinear);
        filler_raft->angle = M_PI_2;
        filler_raft->spacing = support_flow.spacing();
        for (auto& poly : first_non_raft_base)
            make_perimeter_and_infill(ts_layer->support_fills.entities, poly, std::min(size_t(1), wall_count), support_flow, erSupportMaterial, filler_raft, interface_density, false);
    }

    if (m_object->support_layer_count() <= m_raft_layers)
        return;

    BoundingBox bbox_object(Point(-scale_(1.), -scale_(1.0)), Point(scale_(1.), scale_(1.)));
    // ORCA: base angle used for explicit interlaced interface orientation.
    const float base_support_angle = Geometry::deg2rad(object_config.support_angle.value);

    // Belt floor: the lowest support layer rests on the moving, tilted belt, not
    // on a flat bed — so it must NOT get the bed first-layer treatment (a brim on
    // interface areas, a first-layer-flow sheath at raft_first_layer_density on
    // base areas). That treatment draws a loop along the Z=0 belt-floor line that
    // reads as a stray brim/skirt. Gate those layer_id==0 special cases off when
    // the belt floor is active; false on non-belt printers so behavior is unchanged.
    BeltFloorContext belt_ctx;
    const bool belt_floor_active = belt_ctx.init(m_slicing_params, *m_print_config);

    struct BraceJob {
        ExtrusionEntityCollection *owner;
        const ExPolygon *outline;
        Polygon contour;
        std::array<Point, 3> anchors;
        bool open;
        float mm3_per_mm, width, height;
        bool emitted = false;
    };
    std::vector<std::vector<BraceJob>> braces_by_layer(m_object->support_layer_count());
    // generate tree support tool paths
    std::unique_ptr<tbb::global_control> gc_single;
    if (std::getenv("MKPSUPPORT_1THREAD") != nullptr) {
        gc_single = std::make_unique<tbb::global_control>(tbb::global_control::max_allowed_parallelism, size_t(1));
    }
    tbb::parallel_for(
        tbb::blocked_range<size_t>(m_raft_layers, m_object->support_layer_count()),
        [&](const tbb::blocked_range<size_t>& range)
        {
            for (size_t layer_id = range.begin(); layer_id < range.end(); layer_id++) {
                if (m_object->print()->canceled())
                    break;

                //m_object->print()->set_status(70, (boost::format(_u8L("Support: generate toolpath at layer %d")) % layer_id).str());

                SupportLayer* ts_layer = m_object->get_support_layer(layer_id);
                Flow support_flow(support_extrusion_width, ts_layer->height, nozzle_diameter);
                Flow interface_flow = support_material_interface_flow(m_object, ts_layer->height); // update flow using real support layer height
                coordf_t support_spacing         = object_config.support_base_pattern_spacing.value + support_flow.spacing();
                coordf_t support_density         = std::min(1., support_flow.spacing() / support_spacing);
                ts_layer->support_fills.no_sort = false;
                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) ionian_trace("[TP] A layer=" + std::to_string(layer_id));
                // ORCA: per-layer Fill instances to avoid shared-state races during interlaced interfaces.
                std::shared_ptr<Fill> filler_interface = std::shared_ptr<Fill>(Fill::new_from_type(m_support_params.contact_fill_pattern));
                std::shared_ptr<Fill> filler_Roof1stLayer = std::shared_ptr<Fill>(Fill::new_from_type(ipRectilinear));
                filler_interface->set_bounding_box(bbox_object);
                filler_Roof1stLayer->set_bounding_box(bbox_object);

                // Keep the preserved Normal interface where the two support
                // stacks share a physical Z slab. Only prepare this mask for
                // shared-board interface groups, not unrelated support layers.
                std::optional<ExPolygons> native_interface_keepout;
                const auto native_keepout = [&]() -> const ExPolygons & {
                    if (native_interface_keepout) return *native_interface_keepout;
                    Polygons occupied;
                    for (const auto &layer : ordinary) {
                        if (layer->print_z <= ts_layer->bottom_z() + EPSILON) continue;
                        const auto flat = layer->support_fills.flatten();
                        const auto add = [&](const ExtrusionPath &path) {
                            if (layer->print_z - path.height < ts_layer->print_z - EPSILON)
                                append(occupied, path.polygons_covered_by_width());
                        };
                        for (const auto *entity : flat.entities) {
                            if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) add(*path);
                            else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                                for (const auto &path : loop->paths) add(path);
                            else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                                for (const auto &path : multi->paths) add(path);
                            else if (layer->bottom_z() < ts_layer->print_z - EPSILON)
                                append(occupied, entity->polygons_covered_by_width());
                        }
                    }
                    native_interface_keepout.emplace(union_ex(occupied));
                    return *native_interface_keepout;
                };
                for (auto& area_group : ts_layer->area_groups) {
                    ExPolygon& poly = *area_group.area;
                    ExPolygons polys;
                    FillParams fill_params;
                    // ORCA: reset interface Fill state per area group to keep angles deterministic.
                    filler_interface->fixed_angle = false;
                    filler_interface->layer_id = size_t(-1);
                    filler_Roof1stLayer->fixed_angle = false;
                    filler_Roof1stLayer->layer_id = size_t(-1);
                    filler_interface->angle = m_support_params.support_interface_angle(area_group.interface_id);
                    if (area_group.type != SupportLayer::BaseType) {
                        // interface
                        if (layer_id == 0 && !belt_floor_active) {
                            Flow flow = m_raft_layers == 0 ? m_object->print()->brim_flow() : support_flow;
                            ExtrusionRole brim_role = (area_group.type == SupportLayer::RoofType && !area_group.interface_as_base) ?
                                erSupportMaterialInterface : erSupportMaterial;
                            make_perimeter_and_inner_brim(ts_layer->support_fills.entities, poly, wall_count, flow,
                                                          brim_role);
                            polys = offset_ex(poly, -flow.scaled_spacing());
                        } else if (area_group.type == SupportLayer::Roof1stLayer) {
                            polys = offset_ex(poly, 0.5*support_flow.scaled_width());
                        }
                        else {
                            polys.push_back(poly);
                        }
                        fill_params.density = interface_density;
                        fill_params.dont_adjust = true;
                    }
                    if (area_group.type == SupportLayer::Roof1stLayer) {
                        // roof_1st_layer
                        // ORCA: Roof1stLayer may be printed with base material when it acts as a contact layer.
                        bool interface_as_base = area_group.interface_as_base;
                        fill_params.density = interface_density;
                        // Note: spacing means the separation between two lines as if they are tightly extruded
                        filler_Roof1stLayer->spacing = interface_flow.spacing();
                        filler_Roof1stLayer->angle = m_support_params.support_interface_angle(area_group.interface_id);
                        fill_params.dont_sort = true;
                        filler_Roof1stLayer->fixed_angle = (m_object_config->support_interface_pattern == smipRectilinearInterlaced ||
                                                            m_object_config->support_interface_pattern == smipRectilinear);
                        Flow interface_base_flow = interface_as_base ? support_flow : interface_flow;
                        ExtrusionRole interface_role = interface_as_base ? erSupportMaterial : erSupportMaterialInterface;
                        // generate a perimeter first to support interface better
                        ExtrusionEntityCollection* temp_support_fills = new ExtrusionEntityCollection();
                        const auto finish = board_finish_bounds.lower_bound(ts_layer->print_z - EPSILON);
                        const bool on_shared_board = finish != board_finish_bounds.end() &&
                            std::abs(finish->first - ts_layer->print_z) <= EPSILON &&
                            finish->second.overlap(poly.contour.bounding_box());
                        const auto pieces = on_shared_board && !ordinary.empty() && !native_keepout().empty() ?
                            diff_ex(ExPolygons{poly}, native_keepout()) : ExPolygons{poly};
                        for (const auto &piece : pieces)
                            make_perimeter_and_infill(temp_support_fills->entities, piece, 1, interface_base_flow, interface_role,
                                filler_Roof1stLayer.get(), interface_density, false, on_shared_board ? board_clearance : 0.);
                        temp_support_fills->no_sort = true; // make sure loops are first
                        if (!temp_support_fills->entities.empty())
                            ts_layer->support_fills.entities.push_back(temp_support_fills);
                        else
                            delete temp_support_fills;
                    } else if (area_group.type == SupportLayer::FloorType) {
                        // floor_areas
                        bool interface_as_base = area_group.interface_as_base;
                        fill_params.density = bottom_interface_density;
                        filler_interface->spacing = interface_flow.spacing();

                        fill_params.dont_sort = (m_object_config->support_interface_pattern == smipGrid ||
                                                m_object_config->support_interface_pattern == smipRectilinearInterlaced);   

                        filler_interface->fixed_angle = (m_object_config->support_interface_pattern == smipRectilinearInterlaced ||
                                                        m_object_config->support_interface_pattern == smipRectilinear);

                        Flow interface_base_flow = interface_as_base ? support_flow : interface_flow;
                        ExtrusionRole interface_role = interface_as_base ? erSupportMaterial : erSupportMaterialInterface;
                        fill_expolygons_generate_paths(ts_layer->support_fills.entities, polys,
                            filler_interface.get(), fill_params, interface_role, interface_base_flow);
                    } else if (area_group.type == SupportLayer::RoofType) {
                        // roof_areas
                        bool interface_as_base = area_group.interface_as_base;
                        fill_params.density       = interface_density;
                        filler_interface->spacing = interface_flow.spacing();

                        fill_params.dont_sort = (m_object_config->support_interface_pattern == smipGrid ||
                                                m_object_config->support_interface_pattern == smipRectilinearInterlaced);   

                        filler_interface->fixed_angle = (m_object_config->support_interface_pattern == smipRectilinearInterlaced ||
                                                        m_object_config->support_interface_pattern == smipRectilinear);

                        Flow interface_base_flow = interface_as_base ? support_flow : interface_flow;
                        ExtrusionRole interface_role = interface_as_base ? erSupportMaterial : erSupportMaterialInterface;
                        const auto finish = board_finish_bounds.lower_bound(ts_layer->print_z - EPSILON);
                        const bool on_shared_board = finish != board_finish_bounds.end() &&
                            std::abs(finish->first - ts_layer->print_z) <= EPSILON &&
                            finish->second.overlap(poly.contour.bounding_box());
                        if (on_shared_board && !ordinary.empty() && !native_keepout().empty())
                            polys = diff_ex(polys, native_keepout());
                        fill_expolygons_generate_paths(ts_layer->support_fills.entities, polys, filler_interface.get(), fill_params, interface_role,
                            interface_base_flow, on_shared_board ? board_clearance : 0.);
                    }
                    else {
                        // base_areas
                        const bool in_footing = layer_id >= m_raft_layers &&
                            layer_id - m_raft_layers < m_base_plate_layers &&
                            overlaps(m_base_plate[layer_id - m_raft_layers], poly);
                        const bool in_slab = in_footing && layer_id - m_raft_layers < m_base_slab_layers;
                        if (in_slab || area_group.ionian_wave_anchor) {
                            auto filler = std::unique_ptr<Fill>(Fill::new_from_type(ipRectilinear));
                            filler->spacing = support_flow.spacing();
                            filler->angle = Geometry::deg2rad(object_config.support_angle.value);
                            auto paths = std::make_unique<ExtrusionEntityCollection>();
                            paths->no_sort = true;
                            make_perimeter_and_infill(paths->entities, poly, end_wall_count, support_flow,
                                erSupportMaterial, filler.get(), 1., false);
                            if (!paths->empty()) {
                                if (in_footing) m_footing_paths[layer_id - m_raft_layers].push_back({paths.get(), poly});
                                ts_layer->support_fills.entities.push_back(paths.release());
                            }
                            continue;
                        }
                        bool support_base_on_bed = (layer_id == 0 && m_raft_layers == 0 && !belt_floor_active);
                        Flow flow = support_base_on_bed ? m_support_params.first_layer_flow : support_flow;
                        bool need_infill = with_infill;
                        if(m_object_config->support_base_pattern==smpDefault)
                            need_infill &= area_group.need_infill;
                        // Orca: Use rectilinear for support base on the bed
                        const InfillPattern base_fill_pattern = support_base_on_bed ? ipRectilinear : m_support_params.base_fill_pattern;
                        std::shared_ptr<Fill> filler_support = std::shared_ptr<Fill>(Fill::new_from_type(base_fill_pattern));
                        filler_support->set_bounding_box(bbox_object);

                        filler_support->spacing =
                            support_base_on_bed ?
                            flow.spacing() : // Orca: On the bed-contacting support base layer, use first-layer flow spacing directly.
                            support_spacing * support_density; // constant spacing to align support infill lines
                        filler_support->angle = Geometry::deg2rad(object_config.support_angle.value);

                        const bool first_round_foot = in_footing && layer_id - m_raft_layers == m_base_slab_layers;
                        const bool column_shaft = area_group.column_shaft && !in_footing && !area_group.need_extra_wall;
                        // Round feet and capitals carry the same continuous brace as the shaft.
                        // Solid slab/anchor layers have already exited above.
                        const bool brace_column = column_shaft || area_group.need_extra_wall || in_footing;
                        const size_t area_wall_count = in_footing || area_group.need_extra_wall ?
                            ionian_shell_wall_count(poly, flow, *ts_layer,
                                layer_id > 0 ? m_object->get_support_layer(layer_id - 1) : nullptr,
                                layer_id + 1 < m_object->support_layers().size() ? m_object->get_support_layer(layer_id + 1) : nullptr,
                                first_round_foot ? 4 : 1, board_clearance) : wall_count;
                        //ORCA: Group base per area as no_sort to keep outline->fill together.
                        std::unique_ptr<ExtrusionEntityCollection> base_eec = std::make_unique<ExtrusionEntityCollection>();
                        base_eec->no_sort = true;
                        ExtrusionEntitiesPtr &base_dst = base_eec->entities;
                        if (layer_id == 0 && !belt_floor_active) {
                            const double density = m_object_config->raft_first_layer_density.value * 0.01;
                            make_perimeter_and_infill(base_dst, poly, area_wall_count, flow,
                                erSupportMaterial, filler_support.get(), density, false);
                        } else if (!brace_column && need_infill && m_support_params.base_fill_pattern != ipLightning) {
                            make_perimeter_and_infill(base_dst, poly, area_wall_count, flow,
                                erSupportMaterial, filler_support.get(), support_density, false);
                        } else {
                            make_perimeter_and_inner_brim(base_dst, poly, area_wall_count, flow, erSupportMaterial);
                        }

                        //ORCA: Emit lightning infill per base area to avoid interleaving across islands.
                        if (!brace_column && m_support_params.base_fill_pattern == ipLightning) {
                            double print_z = ts_layer->print_z;
                            auto lightning_layer_mapping = printZ_to_lightninglayer.find(print_z);
                            if (lightning_layer_mapping != printZ_to_lightninglayer.end()) {
                                auto &lightning_layer = generator->getTreesForLayer(lightning_layer_mapping->second);
                                ExPolygons areas;
                                areas.emplace_back(poly);
                                areas = offset_ex(areas, -double(area_wall_count) * flow.scaled_spacing());
                                for (auto &area : areas) {
                                    Polylines polylines = lightning_layer.convertToLines(to_polygons(area), 0);
                                    for (auto itr = polylines.begin(); itr != polylines.end();) {
                                        if (itr->length() < scale_(1.0))
                                            itr = polylines.erase(itr);
                                        else
                                            itr++;
                                    }
                                    Polylines opt_polylines;
                                    append(opt_polylines, chain_polylines(std::move(polylines)));
                                    extrusion_entities_append_paths(base_dst, opt_polylines, erSupportMaterial,
                                        float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                                    std::string name = debug_out_path("trees_polyline_%.2f.svg", ts_layer->print_z);
                                    BoundingBox bbox = get_extents(ts_layer->base_areas);
                                    SVG svg(name, bbox);
                                    if (svg.is_opened()) {
                                        svg.draw(ts_layer->base_areas, "blue");
                                        svg.draw(generator->Overhangs()[lightning_layer_mapping->second], "red");
                                        for (auto &line : opt_polylines) svg.draw(line, "yellow");
                                    }
#endif
                                }
                            }
                        }

                        // Add at most one open line on the model-cut side. Clip its
                        // centerline to a bead-safe interior and avoid existing fill.
                        const auto cut = std::as_const(m_shaft_cut_masks).find(ts_layer);
                        if (brace_column && !support_base_on_bed && area_wall_count > 0 && !base_dst.empty()) {
                            const double width = scale_(flow.width());
                            const double inset = (double(area_wall_count) - .5) * flow.scaled_spacing();
                            const auto sections = offset_ex(poly, -inset, jtSquare);
                            const auto near_cut = cut == m_shaft_cut_masks.end() ? ExPolygons{} :
                                offset_ex(cut->second, inset + .25 * width, jtRound);
                            for (const auto &section : sections) {
                                const Points &pts = section.contour.points;
                                if (pts.size() < 3) continue;
                                Point a, b, c;
                                double longest = sqr(2. * width);
                                bool reuse_cut_wall = false;
                                for (size_t i = 0; !near_cut.empty() && i < pts.size(); ++i) {
                                    const Point &u = pts[i], &v = pts[(i + 1) % pts.size()];
                                    const double len2 = (v - u).cast<double>().squaredNorm();
                                    const Point mid(u.x() + (v.x() - u.x()) / 2, u.y() + (v.y() - u.y()) / 2);
                                    if (len2 <= longest || !std::any_of(near_cut.begin(), near_cut.end(),
                                            [&](const ExPolygon &mask) { return mask.contains(mid); })) continue;
                                    longest = len2;
                                    a = u; b = v; reuse_cut_wall = true;
                                }
                                const auto extreme = [&](const Vec2d &direction) -> Point {
                                    return *std::max_element(pts.begin(), pts.end(), [&](const Point &u, const Point &v) {
                                        return u.cast<double>().dot(direction) < v.cast<double>().dot(direction);
                                    });
                                };
                                if (reuse_cut_wall) {
                                    const Vec2d edge = (b - a).cast<double>();
                                    c = extreme(Vec2d(-edge.y(), edge.x())); // CCW outer contour: interior is left.
                                } else {
                                    a = extreme(Vec2d(0., 1.));
                                    b = extreme(Vec2d(-0.866025403784, -.5));
                                    c = extreme(Vec2d(0.866025403784, -.5));
                                }
                                const auto fits = [&](const Point &u, const Point &v) {
                                    return (v - u).cast<double>().squaredNorm() > sqr(width) &&
                                        poly.contains(Line(u, v));
                                };
                                if (!fits(a, c) || !fits(c, b) || (!reuse_cut_wall && !fits(b, a))) continue;
                                braces_by_layer[layer_id].push_back({base_eec.get(), &poly, section.contour,
                                    {a, c, b}, reuse_cut_wall, float(flow.mm3_per_mm()),
                                    float(flow.width()), float(flow.height())});
                            }
                        }
                        if (!column_shaft && !in_footing && !area_group.need_extra_wall && !base_dst.empty() && cut != m_shaft_cut_masks.end()) {
                            const double spacing = flow.scaled_spacing();
                            const double inset = (double(area_wall_count) + .5) * spacing;
                            const auto near_cut = offset_ex(cut->second, inset + .5 * spacing, jtRound);
                            if (get_extents(poly).overlap(get_extents(near_cut))) {
                                const auto inner = offset_ex(poly, -std::max(inset, .5 * scale_(flow.width())), jtSquare);
                                Polylines contours;
                                for (const auto &section : inner)
                                    contours.emplace_back(section.contour.split_at_first_point());
                                auto segments = intersection_pl(contours, near_cut);
                                if (!segments.empty() && need_infill) {
                                    const auto occupied = offset_ex(union_ex(base_eec->polygons_covered_by_width()),
                                        .45 * scale_(flow.width()), jtRound);
                                    segments = diff_pl(segments, to_polygons(occupied));
                                }
                                double longest = 2. * spacing;
                                const Polyline *selected = nullptr;
                                for (const auto &segment : segments)
                                    if (segment.points.size() > 1 && segment.points.front() != segment.points.back() &&
                                        segment.length() > longest) {
                                        selected = &segment;
                                        longest = segment.length();
                                    }
                                if (selected) {
                                    extrusion_entities_append_paths(base_dst, Polylines{*selected}, erSupportMaterial,
                                        float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));
                                    ionian_trace("[IONIAN] cut shaft reinforcement z=" + std::to_string(ts_layer->print_z) +
                                        " length_mm=" + std::to_string(unscale_(longest)));
                                }
                            }
                        }

                    //ORCA: Keep per-area base paths grouped for outline->fill preservation.
                        if (!base_eec->empty()) {
                            if (in_footing) m_footing_paths[layer_id - m_raft_layers].push_back({base_eec.get(), poly});
                            ts_layer->support_fills.entities.push_back(base_eec.release());
                        }
                    }
                }

                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) ionian_trace("[TP] D layer=" + std::to_string(layer_id));
                // sort extrusions to reduce travel, also make sure walls go before infills
                if (ts_layer->support_fills.no_sort == false) {
                    if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) ionian_trace("[TP] E layer=" + std::to_string(layer_id) + " ent=" + std::to_string(ts_layer->support_fills.entities.size()));
                    chain_and_reorder_extrusion_entities(ts_layer->support_fills.entities);
                }
                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) ionian_trace("[TP] F layer=" + std::to_string(layer_id));
            }
        }
    );

    // Walls stay parallel; connect braces in Z order only after their walls
    // exist. Geometry from different columns must not exchange anchors.
    size_t brace_unreachable_wall = 0, brace_missing_prior = 0, brace_invalid_outline = 0, brace_emitted = 0, brace_interior = 0;
    for (size_t i = m_raft_layers; i < braces_by_layer.size(); ++i) {
        if (m_object->print()->canceled()) return;
        auto &jobs = braces_by_layer[i];
        const auto *layer = m_object->get_support_layer(i);
        const auto *lower = i > m_raft_layers ? m_object->get_support_layer(i - 1) : nullptr;
        const bool adjacent = lower && std::abs(lower->print_z - layer->bottom_z()) <= 0.001;
        std::vector<bool> claimed(adjacent ? braces_by_layer[i - 1].size() : 0, false);
        for (auto &job : jobs) {
            const double step = scale_(std::min(double(job.height), 0.5 * double(job.width)));
            const auto bounds = get_extents(job.contour);
            const BraceJob *prior = nullptr;
            size_t prior_idx = 0;
            double best_overlap = 0.;
            for (size_t k = 0; k < claimed.size(); ++k) {
                const auto &prev = braces_by_layer[i - 1][k];
                if (!bounds.overlap(get_extents(prev.contour))) continue;
                const double overlap = area(intersection_ex(ExPolygons{ExPolygon(job.contour)},
                    ExPolygons{ExPolygon(prev.contour)}));
                if (overlap > best_overlap) { best_overlap = overlap; prior = &prev; prior_idx = k; }
            }
            if (prior) {
                // Do not borrow a weaker overlapping neighbor when the best
                // predecessor was already used by another section or never printed.
                if (claimed[prior_idx] || !prior->emitted) { ++brace_missing_prior; continue; }
                auto target = job.anchors;
                double best = std::numeric_limits<double>::infinity();
                for (const std::array<int, 3> &p : {std::array<int, 3>{0,1,2}, {2,1,0},
                         {1,0,2}, {2,0,1}, {0,2,1}, {1,2,0}}) {
                    if ((job.open || prior->open) && p[1] != 1) continue;
                    double cost = 0.;
                    for (size_t k = 0; k < 3; ++k)
                        cost += (prior->anchors[k] - job.anchors[p[k]]).cast<double>().squaredNorm();
                    if (cost < best) {
                        best = cost;
                        for (size_t k = 0; k < 3; ++k) target[k] = job.anchors[p[k]];
                    }
                }
                auto interior = prior->anchors;
                bool reached = true, legal = true;
                for (size_t k = 0; k < 3; ++k) {
                    const Vec2d from = prior->anchors[k].cast<double>();
                    const Vec2d delta = target[k].cast<double>() - from;
                    const double distance = delta.norm();
                    const Vec2d wanted = from + delta * (distance > step ? step / distance : 1.);
                    interior[k] = Point(coord_t(std::llround(wanted.x())), coord_t(std::llround(wanted.y())));
                    double best_snap = std::numeric_limits<double>::infinity();
                    Point snapped = prior->anchors[k];
                    const auto &pts = job.contour.points;
                    for (size_t n = 0; n < pts.size(); ++n) {
                        const Vec2d a = pts[n].cast<double>(), b = pts[(n + 1) % pts.size()].cast<double>();
                        const Vec2d edge = b - a;
                        const double len2 = edge.squaredNorm();
                        if (len2 <= 0.) continue;
                        const double pivot = (from - a).dot(edge) / len2;
                        const double reach2 = sqr(step) - (a + edge * pivot - from).squaredNorm();
                        if (reach2 < 0.) continue;
                        const double half = std::sqrt(reach2 / len2);
                        const double lo = std::max(0., pivot - half), hi = std::min(1., pivot + half);
                        if (lo > hi) continue;
                        const Vec2d p = a + edge * std::clamp((wanted - a).dot(edge) / len2, lo, hi);
                        const double d2 = (p - wanted).squaredNorm();
                        if ((p - from).squaredNorm() > sqr(step + 2.) || d2 >= best_snap) continue;
                        best_snap = d2;
                        snapped = Point(coord_t(std::llround(p.x())), coord_t(std::llround(p.y())));
                    }
                    legal &= std::isfinite(best_snap);
                    reached &= snapped == target[k];
                    job.anchors[k] = snapped;
                }
                // Do not turn the third leg on or off midway through a move.
                if (!reached) job.open = prior->open;
                if (!legal) {
                    // A change in wall count can move the innermost wall more than
                    // one bead step. Carry a closed brace through the free interior
                    // until it can rejoin the wall; never float an open cut-side leg.
                    const auto &v = interior;
                    const auto free = offset_ex(*job.outline, -0.5 * scale_(job.width), jtRound);
                    if (prior->open || job.open || !std::any_of(free.begin(), free.end(), [&](const ExPolygon &p) {
                        return p.contains(Line(v[0], v[1])) && p.contains(Line(v[1], v[2])) && p.contains(Line(v[2], v[0]));
                    })) { ++brace_unreachable_wall; continue; }
                    job.anchors = interior;
                    ++brace_interior;
                }
            }
            const auto &[a, c, b] = job.anchors;
            const auto fits = [&](const Point &u, const Point &v) {
                return (v - u).cast<double>().squaredNorm() > sqr(scale_(job.width)) &&
                    job.outline->contains(Line(u, v));
            };
            if (!fits(a, c) || !fits(c, b) || (!job.open && !fits(b, a))) { ++brace_invalid_outline; continue; }
            Polylines lines{job.open ? Polyline(Points{a, c, b}) : Polyline(Points{a, c, b, a})};
            extrusion_entities_append_paths(job.owner->entities, std::move(lines), erSupportMaterial,
                job.mm3_per_mm, job.width, job.height);
            job.emitted = true;
            ++brace_emitted;
            if (prior) claimed[prior_idx] = true;
        }
    }
    ionian_trace("[IONIAN] column brace emitted=" + std::to_string(brace_emitted) +
        " unreachable_wall=" + std::to_string(brace_unreachable_wall) +
        " missing_prior=" + std::to_string(brace_missing_prior) +
        " invalid_outline=" + std::to_string(brace_invalid_outline) +
        " interior_transition=" + std::to_string(brace_interior));
}

void IonianSupport::move_bounds_to_contact_nodes(std::vector<TreeSupport3D::SupportElements> &move_bounds,
                                  PrintObject                             &print_object,
                                  const TreeSupport3D::TreeSupportSettings    &config)
{
    m_ts_data = print_object.alloc_tree_support_preview_cache();
    // convert move_bounds back to Support Nodes for tree skeleton preview
    this->contact_nodes.resize(move_bounds.size());
    for (int layer_nr = move_bounds.size() - 1; layer_nr >= 0; layer_nr--) {
        TreeSupport3D::SupportElements &elements      = move_bounds[layer_nr];
        auto            &contact_nodes_layer = this->contact_nodes[layer_nr];
        for (size_t i = 0; i < elements.size(); i++) {
            auto &elem    = elements[i];
            auto &state   = elem.state;
            state.print_z = layer_z(print_object.slicing_parameters(), config, layer_nr);
            auto node = this->create_node(state.result_on_layer, state.distance_to_top, layer_nr, 0, state.to_buildplate, nullptr, state.print_z, config.layer_height);
            contact_nodes_layer.push_back(node);
            if (layer_nr < move_bounds.size() - 1 && !elem.parents.empty()) {
                node->parent = contact_nodes[layer_nr + 1][elem.parents.front()];
                for (int j : elem.parents) {
                    contact_nodes[layer_nr + 1][j]->child = node;
                    node->parents.push_back(contact_nodes[layer_nr + 1][j]);
                }
            }

            if (i == 0) { m_ts_data->layer_heights.emplace_back(state.print_z, config.layer_height, std::max(0, layer_nr - 1)); }
        }
    }
}

static double ionian_plan_contact_coating(SupportLayer::GlueJob &, const ExPolygons &, double, double, double);

[[maybe_unused]] static void ionian_record_regional_glue(PrintObject &object, const PrintObjectSupportMaterial &normal)
{
    if (!object.config().glue_enabled.value) return;
    const auto &layers = object.support_layers();
    for (const auto &contact : normal.regional_top_contacts()) {
        const auto top = std::lower_bound(layers.begin(), layers.end(), contact.print_z - EPSILON,
            [](const SupportLayer *layer, double z) { return layer->print_z < z; });
        if (top != layers.end() && std::abs((*top)->print_z - contact.print_z) <= EPSILON)
            append((*top)->pending_regional_glue, intersection_ex(contact.true_contact,
                object.get_layer(contact.model_layer)->loverhangs));
    }
}

void IonianSupport::generate()
{
    if (!is_tree(m_object_config->support_type.value))
        return;

    // MKPSupport Orca: never hand control to TreeSupport's 3D/organic generator from here.
    // Ionian always uses the hybrid pipeline; generate_tree_support_3D() expects a
    // TreeSupport* and this class is not one.
    if (m_support_params.support_style == smsTreeOrganic)
        m_support_params.support_style = smsTreeHybrid;

    ionian_profiler.stage_start(STAGE_total);

    // Generate overhang areas
    ionian_profiler.stage_start(STAGE_DETECT_OVERHANGS);
    m_object->print()->set_status(55, _u8L("Generating support"));
    ionian_trace("[IONIAN] stage detect_overhangs start");
    detect_overhangs();
    ionian_profiler.stage_finish(STAGE_DETECT_OVERHANGS);
    ionian_trace("[IONIAN] stage detect_overhangs done");

    // 涂胶与否不再改变 Ionian 的几何：两种状态走同一条 Ionian 管线，
    // 涂胶只额外排出胶路（plan_glue_and_balconies 内部按 glue_enabled 判断）。

    create_tree_support_layers();
    ionian_trace("[IONIAN] support layers created: " + std::to_string(m_object->support_layers().size()));
    m_ts_data = m_object->alloc_tree_support_preview_cache();
    m_ts_data->is_slim = is_slim;
    // // get the ring of outside plate
    // auto tmp= diff_ex(offset_ex(m_machine_border, scale_(100)), m_machine_border);
    // if (!tmp.empty()) m_ts_data->m_machine_border = tmp[0];

    std::vector<TreeSupport3D::SupportElements> move_bounds(m_highest_overhang_layer + 1);
    ionian_profiler.stage_start(STAGE_GENERATE_CONTACT_NODES);
    m_object->print()->set_status(56, _u8L("Support: generate contact points"));
    ionian_trace("[IONIAN] stage generate_contact_points start, overhang layers=" + std::to_string(m_highest_overhang_layer));
    generate_contact_points();
    ionian_profiler.stage_finish(STAGE_GENERATE_CONTACT_NODES);
    ionian_trace("[IONIAN] stage generate_contact_points done");

    m_ts_data->layer_heights = plan_layer_heights();
    ionian_trace("[IONIAN] layer heights planned: " + std::to_string(m_ts_data->layer_heights.size()));

    //Drop nodes to lower layers.
    ionian_profiler.stage_start(STAGE_DROP_DOWN_NODES);
    m_object->print()->set_status(60, _u8L("Generating support"));
    ionian_trace("[IONIAN] stage drop_nodes start");
    drop_nodes();
    ionian_profiler.stage_finish(STAGE_DROP_DOWN_NODES);
    ionian_trace("[IONIAN] stage drop_nodes done");

    ionian_trace("[IONIAN] stage smooth_nodes start");
    smooth_nodes();// , tree_support_3d_config;
    ionian_trace("[IONIAN] stage smooth_nodes done");

    // MKPSupport Orca (Ionian): the plinth and the glue balconies are part of the support geometry,
    // so they have to be known before draw_circles() builds the per-layer areas and area groups.
    ionian_trace("[IONIAN] stage plan_column_axes start");
    // Keep timing independent of the geometry-debug SVG output.
    using PlanningClock = std::chrono::steady_clock;
    const bool profile_planning = std::getenv("MKPSUPPORT_IONIAN_PROFILE") != nullptr;
    const auto measure_planning = [&](const char *stage, auto &&run) {
        if (!profile_planning) {
            run();
            return;
        }
        const auto start = PlanningClock::now();
        run();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(PlanningClock::now() - start).count();
        std::fprintf(stderr, "[IONIAN PERF] planning stage=%s elapsed_us=%lld\n", stage, static_cast<long long>(us));
    };
    m_original_branch_slices.clear();
    if (ionian_straight_trunk_enabled())
        measure_planning("original-tree", [&] { capture_original_branches(); });
    measure_planning("axes-initial", [&] { plan_column_axes(); });
    // Install the selected shafts once; reconciliation below only replans boards.
    const auto plan_boards = [&](const FallbackLayers &reserved = FallbackLayers{}) {
        install_column_chains();
        ionian_trace("[IONIAN] stage plan_glue_and_balconies start");
        measure_planning("glue-balconies", [&] { plan_glue_and_balconies(); });
        bool trim_blocked = false;
        measure_planning("wave-initial", [&] { plan_shared_platform_wave(reserved, &trim_blocked); });
        auto regional = generate_normal_fallback();
        // A Wave bead can extend outside the outline that the optional
        // spread test considered. Reconcile against the real native paths
        // if their extrusions meet the provisional bottom skin.
        const auto wave_conflicts = [&] {
            if (regional.empty() || m_shared_platforms.empty()) return false;
            const auto flow = support_material_flow(m_object);
            const double radius = .5 * m_object->config().ionian_wave_line_width.get_abs_value(flow.nozzle_diameter());
            struct NormalBeads {
                Polygons polygons;
                std::vector<BoundingBox> boxes;
            };
            // Both the paths and their widths are fixed during reconciliation.
            // Materialize each intersecting slab once, even if many boards query it.
            std::vector<std::optional<NormalBeads>> normal_cache(regional.size());
            for (const auto &[node, board] : m_shared_platforms) {
                if (m_object->print()->canceled()) throw CanceledException();
                if (board.wave.empty()) continue;
                const auto &schedule = board.schedule;
                const auto bead = offset(board.wave, scale_(radius), jtRound);
                if (bead.empty()) continue;
                const auto bounds = get_extents(bead);
                for (size_t i = 0; i < regional.size(); ++i) {
                    const auto &layer = regional[i];
                    if (layer->print_z <= schedule.anchor_print_z() + EPSILON ||
                        layer->bottom_z() >= schedule.wave_print_z - EPSILON) continue;
                    if (!normal_cache[i]) {
                        auto &cached = normal_cache[i].emplace();
                        cached.polygons = layer->support_fills.polygons_covered_by_width();
                        cached.boxes.reserve(cached.polygons.size());
                        for (const Polygon &poly : cached.polygons)
                            cached.boxes.push_back(poly.bounding_box());
                    }
                    const auto &cached = *normal_cache[i];
                    Polygons normal;
                    for (size_t j = 0; j < cached.boxes.size(); ++j)
                        if (bounds.overlap(cached.boxes[j])) normal.push_back(cached.polygons[j]);
                    if (!normal.empty() && !intersection_ex(bead, normal).empty()) return true;
                }
            }
            return false;
        };
        const bool wave_overlap = !trim_blocked && wave_conflicts();
        if ((trim_blocked || wave_overlap) && !regional.empty() && !m_object->print()->canceled()) {
            if (wave_overlap) ionian_trace("[IONIAN] reconciling Wave beads with native ordinary paths");
            // The provisional paths predate the board-side expansion mask.
            // Reconcile against the masked paths once, keeping them unchanged
            // unless the replan transfers an additional board to normal support.
            const size_t skipped = m_column_skip.size();
            m_shared_platforms.clear();
            measure_planning("wave-reconcile", [&] { plan_shared_platform_wave(regional); });
            if (m_column_skip.size() != skipped) {
                regional = generate_normal_fallback();
                // A transferred board changes native paths and may introduce
                // obstacles not present in the snapshot used by reconciliation.
                // Recheck once against the new snapshot without moving shafts.
                if (wave_conflicts() && !m_object->print()->canceled()) {
                    ionian_trace("[IONIAN] reconciling Wave with regenerated native paths");
                    const size_t refreshed_skipped = m_column_skip.size();
                    m_shared_platforms.clear();
                    measure_planning("wave-reconcile-refreshed", [&] { plan_shared_platform_wave(regional); });
                    if (m_column_skip.size() != refreshed_skipped)
                        regional = generate_normal_fallback();
                }
            }
        }
        ionian_trace("[IONIAN] stage plan_glue_and_balconies done");
        return regional;
    };
    m_sleeve_contact_audit.clear();
    m_sleeve_trial_paths.clear();
    auto early_fallback = plan_boards();
    ionian_trace("[IONIAN] stage plan_base_plate start");
    std::vector<ExPolygons> early_box_contacts;
    if (!early_fallback.empty()) {
        // The actual native interface bottom can only be lower than the last
        // native support Z. If even this upper bound will not fit the stack,
        // skip the second native generation without touching its toolpaths.
        const auto &cfg = m_object->config();
        const double nozzle = support_material_flow(m_object).nozzle_diameter();
        const auto latest_possible = IonianPlatformStackSchedule::under_preserved_interface(
            nozzle, early_fallback.back()->print_z, size_t(std::max(0, cfg.ionian_board_wall_layers.value)),
            cfg.ionian_board_wall_height.value, 0.1 * nozzle, early_fallback.front()->print_z);
        if (latest_possible.valid)
            early_box_contacts = m_normal_fallback_contacts;
        else
            ionian_trace("[IONIAN] ordinary box retry skipped: insufficient upper-bound height");
    }
    m_normal_fallback_contacts.clear();
    plan_base_plate(early_fallback);
    ionian_trace("[IONIAN] stage plan_base_plate done");

    //Generate support areas.
    ionian_profiler.stage_start(STAGE_DRAW_CIRCLES);
    m_object->print()->set_status(65, _u8L("Generating support"));
    ionian_trace("[IONIAN] stage draw_circles start");
    draw_circles();
    ionian_profiler.stage_finish(STAGE_DRAW_CIRCLES);
    ionian_trace("[IONIAN] stage draw_circles done");



    ionian_profiler.stage_start(STAGE_GENERATE_TOOLPATHS);
    m_object->print()->set_status(70, _u8L("Generating support"));
    ionian_trace("[IONIAN] stage generate_toolpaths start");
    generate_toolpaths(early_fallback);
    emit_shared_platforms();
    auto late_fallback = generate_normal_fallback();

    const auto merge_fallback = [&](FallbackLayers &layers, const char *phase) {
        const bool merged = emit_normal_fallback(std::move(layers));
        if (!merged) ionian_trace(std::string("[IONIAN] hybrid merge rejected phase=") + phase);
        return merged;
    };
    const bool early_merged = [&] {
        if (!early_box_contacts.empty()) {
            bool installed = false;
            early_box_contacts.swap(m_normal_fallback_contacts);
            auto candidate = generate_normal_fallback(&installed);
            early_box_contacts.swap(m_normal_fallback_contacts);
            if (installed && merge_fallback(candidate, "ordinary-box"))
                return true;
            if (installed)
                ionian_trace("[IONIAN] ordinary box rejected; retaining original regional support");
        }
        return merge_fallback(early_fallback, "early");
    }();
    const bool hybrid_merged = early_merged && merge_fallback(late_fallback, "late");
    if (!hybrid_merged && !m_object->print()->canceled()) {
        // A hybrid collision invalidates the merged support. Use the native
        // planner for this object rather than silently omitting the unsupported
        // contact or emitting two intersecting sets of extrusion paths.

        auto &layers = m_object->support_layers();
        for (auto *layer : layers)
            delete layer;
        layers.clear();
        // Keep the original Ionian overhang detection (including enforcers
        // and blockers). The ordinary planner skips unmanaged contacts when
        // the object's selected support type is not Normal.
        std::vector<ExPolygons> contacts(m_object->layer_count());
        for (size_t i = 1; i < contacts.size(); ++i)
            contacts[i] = m_object->get_layer(i)->loverhangs;
        PrintObjectSupportMaterial normal(m_object, m_slicing_params, &contacts);
        normal.generate(*m_object);
        ionian_record_regional_glue(*m_object, normal);
        ionian_trace("[IONIAN] native normal regenerated after hybrid overlap layers=" +
            std::to_string(layers.size()));
        m_object->active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
            "MKPSupport: Ordinary and column support paths overlapped. This object was regenerated with ordinary support; inspect it before printing.");
    }
    const auto &final_support = m_object->support_layers();
    if (hybrid_merged && !m_object->print()->canceled()) {
        for (const auto &[node, contact] : m_column_contact_poly) {
            const auto top = std::lower_bound(final_support.begin(), final_support.end(), node->print_z - EPSILON,
                [](const SupportLayer *layer, double z) { return layer->print_z < z; });
            if (top != final_support.end() && std::abs((*top)->print_z - node->print_z) <= EPSILON)
                append((*top)->ionian_true_contacts, contact);
        }
        prune_unbacked_footing();
    }
    if (!m_sleeve_trial_paths.empty()) {
        auto &layers = m_object->support_layers();
        std::map<double, SupportLayer*> by_z;
        for (auto *layer : layers) by_z.emplace(layer->print_z, layer);
        for (auto &[z, trial] : m_sleeve_trial_paths) {
            const auto it = by_z.lower_bound(z - EPSILON);
            auto *layer = it != by_z.end() && std::abs(it->first - z) <= EPSILON ? it->second :
                m_object->add_support_layer(int(layers.size()), 0, trial.height, z);
            const Flow flow = support_material_flow(m_object, trial.height);
            auto &dst = layer->support_fills.entities;
            extrusion_entities_append_paths(dst, std::move(trial.structure), erSupportMaterial,
                flow.mm3_per_mm(), flow.width(), flow.height());
            extrusion_entities_append_paths(dst, std::move(trial.branches), erSupportMaterialInterface,
                flow.mm3_per_mm(), flow.width(), flow.height());
        }
        std::stable_sort(layers.begin(), layers.end(), [](const auto *a, const auto *b) { return a->print_z < b->print_z; });
        for (size_t i = 0; i < layers.size(); ++i) {
            layers[i]->set_id(i);
            layers[i]->lower_layer = i ? layers[i - 1] : nullptr;
            layers[i]->upper_layer = i + 1 < layers.size() ? layers[i + 1] : nullptr;
        }
        ionian_trace("[IONIAN] native sleeve trial emitted layers=" + std::to_string(m_sleeve_trial_paths.size()));
        m_sleeve_trial_paths.clear();
        m_object->active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
            "MKPSupport: Experimental sleeve paths include unbacked branches. This plate is for preview, not printing.");
    }
    for (const auto &audit : m_sleeve_contact_audit) {
        double total = 0., uncovered = 0., longest = 0., longest_bridge = 0., longest_open = 0.;
        const auto patch = to_polygons(audit.patch), bearing = to_polygons(audit.bearing);
        const auto rib_domain = to_polygons(audit.rib_domain);
        double longest_after_rib = 0.;
        size_t repairable_gaps = 0;
        for (const auto *layer : final_support) {
            if (layer->print_z <= audit.bottom_z + EPSILON || layer->bottom_z() > audit.bottom_z + EPSILON) continue;
            const auto measure = [&](const ExtrusionPath &path) {
                if (path.role() != erSupportMaterialInterface ||
                    std::abs(layer->print_z - path.height - audit.bottom_z) > EPSILON) return;
                const auto supported = intersection_pl(Polylines{path.as_polyline()}, bearing);
                const double tolerance2 = sqr(scale_(std::max(0.001, double(m_print_config->resolution.value))));
                const auto touches_supported = [&](const Point &point) {
                    return std::any_of(supported.begin(), supported.end(), [&](const Polyline &span) {
                        if (span.points.size() < 2 || span.length() < scale_(path.width)) return false;
                        return (span.points.front() - point).cast<double>().squaredNorm() <= tolerance2 ||
                            (span.points.back() - point).cast<double>().squaredNorm() <= tolerance2;
                    });
                };
                for (const auto &line : intersection_pl(Polylines{path.as_polyline()}, patch)) {
                    total += line.length();
                    for (const auto &gap : diff_pl(line, bearing)) {
                        uncovered += gap.length();
                        longest = std::max(longest, gap.length());
                        if (gap.points.size() >= 2 && touches_supported(gap.points.front()) && touches_supported(gap.points.back()))
                            longest_bridge = std::max(longest_bridge, gap.length());
                        else
                            longest_open = std::max(longest_open, gap.length());
                        double after_rib = gap.length();
                        if (gap.points.size() >= 2 && !rib_domain.empty() && gap.length() >= 2. * audit.width) {
                            const Vec2d start = gap.points.front().cast<double>(), end = gap.points.back().cast<double>();
                            const Vec2d axis = end - start;
                            if (axis.squaredNorm() > 0.) {
                                const Vec2d cross = Vec2d(-axis.y(), axis.x()).normalized() * (3. * audit.width);
                                const auto point = [](const Vec2d &p) { return Point(coord_t(std::llround(p.x())), coord_t(std::llround(p.y()))); };
                                for (const double t : {0.5, 0.4, 0.6, 0.3, 0.7}) {
                                    const Vec2d center = start + t * axis;
                                    for (const auto &rib : intersection_pl(Polylines{Polyline(Points{point(center - cross), point(center + cross)})}, rib_domain)) {
                                        if (rib.length() < audit.width) continue;
                                        double remaining = 0.;
                                        for (const auto &piece : diff_pl(gap, offset(Polylines{rib}, 0.5 * audit.width, jtRound)))
                                            remaining = std::max(remaining, piece.length());
                                        after_rib = std::min(after_rib, remaining);
                                    }
                                }
                            }
                        }
                        if (after_rib < gap.length() - scale_(0.001)) ++repairable_gaps;
                        longest_after_rib = std::max(longest_after_rib, after_rib);
                    }
                }
            };
            const auto flat = layer->support_fills.flatten();
            for (const auto *entity : flat.entities) {
                if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) measure(*path);
                else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                    for (const auto &path : loop->paths) measure(path);
                else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                    for (const auto &path : multi->paths) measure(path);
            }
        }
        ionian_trace("[IONIAN] sleeve final interface audit bottom_z=" + std::to_string(audit.bottom_z) +
            " measured_mm=" + std::to_string(unscale_(total)) + " uncovered_mm=" + std::to_string(unscale_(uncovered)) +
            " longest_gap_mm=" + std::to_string(unscale_(longest)) +
            " longest_two_ended_mm=" + std::to_string(unscale_(longest_bridge)) +
            " longest_open_mm=" + std::to_string(unscale_(longest_open)) +
            " repairable_gaps=" + std::to_string(repairable_gaps) +
            " longest_after_independent_rib_mm=" + std::to_string(unscale_(longest_after_rib)));
    }
    m_sleeve_contact_audit.clear();
    if (std::getenv("MKPSUPPORT_IONIAN_CONTACT_TRACE") != nullptr) {
        const auto plate = m_object->print()->get_plate_origin();
        const Point origin(scale_(plate.x()), scale_(plate.y()));
        for (const auto &instance : m_object->instances()) {
            const Point shift = instance.shift - origin;
            for (const auto *layer : final_support) {
                for (const auto &poly : layer->ionian_true_contacts) {
                    std::ostringstream row;
                    row.imbue(std::locale::classic());
                    row.precision(12);
                    row << "[IONIAN CONTACT MODEL] " << layer->print_z;
                    const auto ring = [&](const Polygon &outline) {
                        row << " |";
                        for (const auto &p : outline.points)
                            row << ' ' << unscale<double>(p.x() + shift.x()) << ',' << unscale<double>(p.y() + shift.y());
                    };
                    ring(poly.contour);
                    for (const auto &hole : poly.holes) ring(hole);
                    std::fprintf(stderr, "%s\n", row.str().c_str());
                }
            }
        }
    }
    const bool ordinary_glue_missing = std::any_of(final_support.begin(), final_support.end(), [](const SupportLayer *layer) {
        return !layer->pending_regional_glue.empty();
    });
    if (ordinary_glue_missing && m_object->config().glue_enabled.value && !m_object->print()->canceled()) {
        if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
            // Validate placement against the final merged support, not provisional
            // Normal footprints which may be moved or discarded during reconciliation.
            const double radius_mm = std::max(0.5, 0.5 * m_object->config().ionian_balcony_diameter.value);
            const double margin = std::max(0.001, m_print_config->resolution.value);
            const auto bed_centers = offset_ex(ExPolygons{m_machine_border}, -scale_(radius_mm + margin), jtRound);
            for (const auto *top : final_support) {
                if (top->pending_regional_glue.empty()) continue;
                if (m_object->print()->canceled()) throw CanceledException();
                const auto contact = union_ex(top->pending_regional_glue);
                const auto center = get_extents(contact).center();
                const ExPolygons local{ExPolygon(ionian_circle_polygon(center, 20.))};
                auto centers = diff_ex(intersection_ex(bed_centers, local),
                    offset_ex(contact, scale_(radius_mm + 2. + margin), jtRound));
                const auto search = offset_ex(local, scale_(radius_mm + margin), jtRound);
                Polygons occupied;
                for (size_t i = 0; i < m_object->layer_count(); ++i) {
                    if (m_object->get_layer(i)->bottom_z() >= top->print_z + EPSILON) break;
                    append(occupied, to_polygons(intersection_ex(search, get_collision(0., i))));
                }
                for (const auto *layer : final_support) {
                    if (layer == top || layer->bottom_z() >= top->print_z + EPSILON) continue;
                    append(occupied, to_polygons(intersection_ex(search, layer->support_fills.polygons_covered_by_width())));
                }
                centers = diff_ex(centers, offset_ex(union_ex(occupied), scale_(radius_mm + margin), jtRound));
                const auto top_material = intersection_ex(search, top->support_fills.polygons_covered_by_width());
                const double join = std::max(margin, 0.5 * support_material_flow(m_object).width());
                const auto attached = intersection_ex(centers, offset_ex(top_material, scale_(radius_mm - join), jtRound));
                const auto free = diff_ex(centers, offset_ex(top_material, scale_(radius_mm + margin), jtRound));
                ionian_trace("[IONIAN] ordinary wipe bed-backed search z=" + std::to_string(top->print_z) +
                    " free_centers_mm2=" + std::to_string(area(free) / sqr(scale_(1.))) +
                    " attached_centers_mm2=" + std::to_string(area(attached) / sqr(scale_(1.))));
            }
        }
        ionian_trace("[IONIAN] ordinary fallback has uncovered native glue contacts");
        m_object->active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
            _u8L("MKPSupport: Some regions using ordinary fallback support will not receive glue. Inspect these contact areas before printing."));
    }
    ionian_profiler.stage_finish(STAGE_GENERATE_TOOLPATHS);
    ionian_trace("[IONIAN] stage generate_toolpaths done");
    { size_t n_sl = m_object->support_layers().size(), n_sl2 = 0;
      for (auto* sl : m_object->support_layers()) n_sl2 += sl->support_fills.entities.size();
      ionian_trace("[IONIAN] done: support_layers=" + std::to_string(n_sl) + " entities=" + std::to_string(n_sl2)); }

    // 2026-11-30 QA: dump the final support toolpaths as plain text so the
    // printed geometry can be checked without trusting the GUI preview.
    // Enabled only with MKPSUPPORT_IONIAN_DUMP=<directory>.
    if (const char *dump_dir = std::getenv("MKPSUPPORT_IONIAN_DUMP")) {
        std::ofstream out(std::string(dump_dir) + "/support_paths.txt");
        if (out) {
            const auto emit_line = [&](double z, const Polyline &line, int role) {
                out << "P|" << z << '|' << role;
                for (const auto &pt : line.points)
                    out << '|' << unscale<double>(pt.x()) << ',' << unscale<double>(pt.y());
                out << '\n';
            };
            for (const auto *layer : m_object->support_layers()) {
                const auto flat = layer->support_fills.flatten();
                for (const auto *entity : flat.entities) {
                    if (const auto *path = dynamic_cast<const ExtrusionPath *>(entity))
                        emit_line(layer->print_z, path->as_polyline(), int(path->role()));
                    else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity))
                        for (const auto &path : loop->paths) emit_line(layer->print_z, path.as_polyline(), int(path.role()));
                    else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(entity))
                        for (const auto &path : multi->paths) emit_line(layer->print_z, path.as_polyline(), int(path.role()));
                }
            }
            ionian_notice("[IONIAN] support path dump written to " + std::string(dump_dir) + "/support_paths.txt");
        }
    }
    ionian_profiler.stage_finish(STAGE_total);
    BOOST_LOG_TRIVIAL(info) << "tree support time " << ionian_profiler.report();
}

coordf_t IonianSupport::calc_branch_radius(coordf_t base_radius, size_t layers_to_top, size_t tip_layers, double diameter_angle_scale_factor)
{
    double radius;
    if (!is_slim) {
        if ((layers_to_top + 1) > tip_layers) {
            radius = base_radius + base_radius * (layers_to_top + 1) * diameter_angle_scale_factor;
        } else {
            radius = base_radius * (layers_to_top + 1) / tip_layers;
        }
    } else {
        if ((layers_to_top + 1) > tip_layers * 2) {
            radius = base_radius + base_radius * (layers_to_top + 1) * diameter_angle_scale_factor;
        } else {
            radius = base_radius * (layers_to_top + 1) / (tip_layers * 2);
        }
    }
    radius = std::clamp(radius, MIN_BRANCH_RADIUS, MAX_BRANCH_RADIUS);
    return radius;
}

coordf_t IonianSupport::calc_branch_radius(coordf_t base_radius, coordf_t mm_to_top,  double diameter_angle_scale_factor, bool use_min_distance)
{
    double radius;
    coordf_t tip_height = base_radius;// this is a 45 degree tip
    if (mm_to_top > tip_height)
    {
        radius = base_radius + (mm_to_top-tip_height) * diameter_angle_scale_factor;
    }
    else
    {
        radius = mm_to_top;// this is a 45 degree tip
    }
    radius = std::clamp(radius, MIN_BRANCH_RADIUS, MAX_BRANCH_RADIUS);
    // if have interface layers, radius should be larger
    if (m_object_config->support_interface_top_layers.value > 0)
        radius = std::max(radius, base_radius);
    return radius;
}

coordf_t IonianSupport::calc_radius(coordf_t mm_to_top)
{
    return calc_branch_radius(base_radius, mm_to_top, diameter_angle_scale_factor);
}

// MKPSupport Orca: Ionian columns obey a linear taper measured from the plate, so the minimum
// radius grows with print_z. The value is a radius in mm.
// MKPSupport Orca: every column is a straight prism, but the diameter it gets depends on how
// tall the WHOLE column is: a 200 mm column is thicker than a 100 mm one, yet it is equally
// thick at its foot and under its head. The height is taken from the column's top node.
coordf_t IonianSupport::ionian_column_radius(const SupportNode& node) const
{
    const SupportNode *top = ionian_column_top(node);
    return ionian_min_radius_at(top != nullptr ? top->print_z : node.print_z);
}

coordf_t IonianSupport::ionian_min_radius_at(coordf_t print_z) const
{
    const PrintObjectConfig &config = m_object->config();
    return ionian_shaft_radius(config.ionian_branch_min_diameter.value, config.ionian_branch_taper.value, print_z);
}

// MKPSupport Orca: an Ionian column is a straight prism, never a swaying limb. `parent` links one
// layer upwards, so the end of the chain is the node under the overhang.
const SupportNode* IonianSupport::ionian_column_top(const SupportNode& node) const
{
    const SupportNode *top = &node;
    for (int guard = 0; guard < 100000 && top->parent != nullptr; ++guard)
        top = top->parent;
    return top;
}

// A decorative section must not create a second island after clipping.
static void keep_ionian_axis_component(ExPolygons &section, const Point &axis, bool allow_clipped_axis = false)
{
    if (section.empty()) return;
    auto selected = std::find_if(section.begin(), section.end(), [&](const ExPolygon &piece) {
        return piece.contains(axis, false);
    });
    if (selected == section.end() && allow_clipped_axis)
        selected = std::max_element(section.begin(), section.end(), [](const ExPolygon &a, const ExPolygon &b) {
            return a.area() < b.area();
        });
    if (selected == section.end()) {
        section.clear();
    } else {
        if (selected != section.begin()) section.front() = std::move(*selected);
        section.resize(1);
    }
}

// Below the abacus, two rounded ends replace the continuous trumpet section.
// At the top seam their inward sagitta is filled gradually before the plate begins.
static Polygon ionian_fluted_polygon(const Point &c, double r_mm, int flutes, double depth_pct);

// Preserve the original profile on the default 5 mm shaft. Scale both
// the XY relief and the vertical dimensions on larger or smaller shafts.
static constexpr double ionian_capital_scale(double shaft_radius) { return shaft_radius / 2.5; }
static constexpr double ionian_capital_height(double shaft_radius)
{
    return IONIAN_HEAD_HEIGHT * ionian_capital_scale(shaft_radius);
}

struct IonianCapitalClipAudit {
    double requested_area = 0.;
    double backed_area = 0.;
};

static ExPolygons ionian_capital_section(const ExPolygons &plate, double depth, const ExPolygons &shaft,
                                         double shaft_radius, IonianCapitalClipAudit *audit = nullptr)
{
    if (depth <= EPSILON || plate.empty())
        return plate;
    const double scale = ionian_capital_scale(shaft_radius);
    const double head_height = ionian_capital_height(shaft_radius);
    const double scroll_height = IONIAN_SCROLL_HEIGHT * scale;
    const double abacus_depth = 0.65 * scale;
    if (depth >= head_height)
        return {};
    const BoundingBox box = get_extents(plate);
    const bool along_x = box.size().x() >= box.size().y();
    const double minor = unscale_(along_x ? box.size().y() : box.size().x());
    const double major = unscale_(along_x ? box.size().x() : box.size().y());
    const double r = 0.5 * minor;
    const double wing = 0.5 * (major - minor);
    if (r <= EPSILON || wing <= EPSILON)
        return offset_ex(plate, -scale_(depth), jtRound);
    const Point center = box.center();
    const auto xy = [&](double u, double v) {
        return Point(center.x() + coord_t(std::llround(scale_(along_x ? u : -v))),
                     center.y() + coord_t(std::llround(scale_(along_x ? v : u))));
    };
    const double roll_u = 0.72 * r;
    const double roll_z = 0.46 * scroll_height;
    const double roll = std::min(0.58 * r, 0.44 * scroll_height);
    const double rise = head_height - depth;
    const double dz = depth - roll_z;
    const double chord = std::sqrt(std::max(0., sqr(roll) - sqr(dz)));
    // One scroll plate in the (u, Z) view: the upper web joins the
    // round ends, and the lower edge between the ends is cut away.
    // Front and back are constant-v faces over the entire plate.
    // The visible outline is circular even on the lower half. Any lead-in
    // belongs to the recessed backing rather than extending the face down.
    const double tangent = roll / std::sqrt(2.);
    const double half_width = std::min(chord, r + wing - roll_u);
    const double face_plane = 0.94 * r;
    const double web_depth = roll_z - 0.32 * roll;
    ExPolygons pads;
    const double trim_extent = major + minor + head_height;
    const auto rectangle = [&](double lo, double hi, double near_v, double far_v) {
        Polygon p;
        p.points = {xy(lo, near_v), xy(hi, near_v), xy(hi, far_v), xy(lo, far_v)};
        return p;
    };
    const auto add_plate_strip = [&](double lo, double hi) {
        pads.emplace_back(rectangle(lo, hi, -face_plane, face_plane));
    };
    if (depth <= web_depth) {
        // The web and both shoulders are the same strip at these heights,
        // not a separate link laid over two pre-existing discs.
        add_plate_strip(-roll_u - half_width, roll_u + half_width);
    } else if (half_width > EPSILON) {
        add_plate_strip(-roll_u - half_width, -roll_u + half_width);
        add_plate_strip(roll_u - half_width, roll_u + half_width);
    }
    // Keep the middle neck behind the plate even in the notch between
    // the lobes. Taper into the unmodified shaft below and back out into
    // the plate web above without a sudden step in normal direction.
    const double neck_rise = std::max(0., scroll_height - depth);
    const double neck_recess = std::min(0.22 * r, 0.78 * std::max(0., depth - web_depth));
    const double neck_extent = std::min(r, std::max(face_plane - neck_recess, r - 0.78 * neck_rise));
    ExPolygons neck_mask;
    neck_mask.emplace_back(rectangle(-trim_extent, trim_extent, -neck_extent, neck_extent));
    ExPolygons section = intersection_ex(shaft, neck_mask);
    if (depth > roll_z + tangent) {
        // Recessed roots start before the visible plate edge. They grow
        // toward the lower shoulder without moving the shared face plane.
        const double shoulder_width = std::min(tangent, r + wing - roll_u);
        const double until_shoulder = depth - (roll_z + tangent);
        const double root_width = shoulder_width - 0.62 * until_shoulder;
        const double root_face = face_plane - 0.25 * scale - 0.70 * until_shoulder;
        if (root_width > EPSILON && root_face > EPSILON) {
            const BoundingBox shaft_box = get_extents(shaft);
            const double shaft_lo = unscale_(along_x ? shaft_box.min.x() - center.x() : shaft_box.min.y() - center.y());
            const double shaft_hi = unscale_(along_x ? shaft_box.max.x() - center.x() : shaft_box.max.y() - center.y());
            // A hidden backing may deepen the neck, but must not leave
            // triangular shoulders outside its frontal outline. At the
            // tangent, only an existing circular face can hide wider backing.
            for (const double u : {-roll_u, roll_u}) {
                const double lo = std::max(u - root_width, std::min(shaft_lo, u - half_width));
                const double hi = std::min(u + root_width, std::max(shaft_hi, u + half_width));
                if (hi > lo + EPSILON)
                    section.emplace_back(rectangle(lo, hi, -root_face, root_face));
            }
        }
    }
    append(section, pads);
    // Keep the thin abacus distinct but give it a short, supported transition.
    if (depth < abacus_depth)
        append(section, offset_ex(plate, -scale_(depth), jtRound));
    section = union_ex(section);
    if (audit != nullptr)
        audit->requested_area = area(section);
    section = intersection_ex(section, offset_ex(shaft, scale_(0.82 * rise), jtRound));
    if (audit != nullptr)
        audit->backed_area = area(section);
    // Fewer, wider turns survive real support layer heights. Carve the
    // existing face only; taper to zero before reaching the abacus and
    // limit the rate at which material is added back as the groove closes.
    const double relief = std::min(0.68 * scale, 0.23 * r);
    const double groove_half_width = std::min(0.27 * scale, 0.20 * roll);
    if (half_width <= groove_half_width)
        return section;
    ExPolygons grooves;
    for (int i = 0; i <= 96; ++i) {
        const double t = double(i) / 96.;
        const double angle = 1.15 * TAU * t;
        const double rho = roll * (0.06 + 0.76 * t);
        const double z = roll_z + rho * std::sin(angle);
        const double cut = std::min(relief - 0.85 * std::abs(depth - z),
                                    0.85 * (depth - abacus_depth));
        if (cut <= EPSILON)
            continue;
        const double u = roll_u + rho * std::cos(angle);
        // Cut the exposed face after union so the shaft cannot erase the volute.
        for (const double side : {-1., 1.}) {
            for (const double face : {-1., 1.}) {
                Polygon notch;
                for (const auto &[du, dv] : std::array<std::pair<double, double>, 4>{{
                        {-groove_half_width, -cut}, {groove_half_width, -cut},
                        {groove_half_width, relief}, {-groove_half_width, relief}}}) {
                    const double local_u = u + du;
                    // Subtract against the same plane used to build the pad.
                    const double exposed_face = face_plane;
                    notch.points.push_back(xy(side * local_u, face * std::max(0., exposed_face + dv)));
                }
                if (std::abs(notch.area()) > 0.) {
                    notch.make_counter_clockwise();
                    grooves.emplace_back(std::move(notch));
                }
            }
        }
    }
    return grooves.empty() ? section : diff_ex(section, union_ex(grooves));
}

// Plan straight columns by coverage within each connected, same-height support region.
void IonianSupport::record_normal_fallback(const SupportNode &contact, const ExPolygons &footprint)
{
    // Contact nodes are initialized one layer below their source overhang.
    // Their planned support Z may be rescheduled, so it is not an object-layer key.
    const size_t model_layer = size_t(contact.obj_layer_nr) + 1;
    if (footprint.empty() || model_layer == 0 || model_layer >= m_object->layer_count())
        return;
    ExPolygons regions = intersection_ex(footprint, m_object->get_layer(model_layer)->lslices);
    if (regions.empty())
        return;
    if (m_normal_fallback_contacts.empty())
        m_normal_fallback_contacts.resize(m_object->layer_count());
    auto &mask = m_normal_fallback_contacts[model_layer];
    append(mask, regions);
    mask = union_ex(mask);
    ionian_trace("[IONIAN] normal fallback requested model_layer=" + std::to_string(model_layer) +
        " area_mm2=" + std::to_string(area(mask) / sqr(scale_(1.))));
}

void IonianSupport::record_column_fallback(const SupportNode &column)
{
    const auto found = m_column_contact_sources.find(&column);
    if (found == m_column_contact_sources.end())
        return;
    for (const auto &[source, contact] : found->second)
        record_normal_fallback(*source, contact);
}

void IonianSupport::delete_fallback_layer(SupportLayer *layer)
{
    delete layer;
}

template<class Emit>
static void emit_ionian_box_shell(PrintObject *object, const IonianPlatformStackSchedule &sched,
                                  const ExPolygons &outline, double resolution, bool reinforce,
                                  const Emit &emit, bool wall_rooted = false, const ExPolygons *first_layer_backing = nullptr);

IonianSupport::FallbackLayers IonianSupport::generate_normal_fallback(bool *box_installed)
{
    if (m_normal_fallback_contacts.empty() || m_object->print()->canceled())
        return {};
    // The two generators install their own layer grid. Isolate the native pass
    // until it has finished, then transfer only non-overlapping toolpaths.
    BeltFloorContext context;
    if (m_slicing_params.has_raft() || context.init(m_slicing_params, *m_print_config))
        return {};
    using PerfClock = std::chrono::steady_clock;
    const bool profile_fallback = std::getenv("MKPSUPPORT_IONIAN_PROFILE") != nullptr;
    const auto fallback_start = profile_fallback ? PerfClock::now() : PerfClock::time_point{};
    long long native_us = 0;
    auto &live = m_object->support_layers();
    SupportLayerPtrs ionian;
    ionian.swap(live);
    try {
        std::vector<ExPolygons> expansion_keepout;
        if (!m_shared_platforms.empty() && m_object->config().support_expansion.value > 0.) {
            expansion_keepout.resize(m_normal_fallback_contacts.size());
            const auto ordinary_flow = support_material_flow(m_object);
            const double wave_width = m_object->config().ionian_wave_line_width.get_abs_value(ordinary_flow.nozzle_diameter());
            // A Normal contact on another model layer can project support down
            // through the board. Protect the stack from optional spread from
            // every source above its bottom, preserving the original contacts.
            const double resolution = std::max(0.001, m_print_config->resolution.value);
            for (const auto &[top, board] : m_shared_platforms) {
                const auto &schedule = board.schedule;
                double board_width = std::max(double(ordinary_flow.width()), wave_width);
                if (schedule.walls.count > 0)
                    board_width = std::max(board_width,
                        double(support_material_flow(m_object, schedule.walls.layer_height).width()));
                const double margin = 0.5 * (ordinary_flow.width() + board_width) + resolution;
                const auto keepout = offset_ex(board.footprint, scale_(margin), jtRound);
                if (keepout.empty()) continue;
                const auto bounds = get_extents(keepout);
                const double expansion = scale_(m_object->config().support_expansion.value);
                for (size_t layer = 0; layer < expansion_keepout.size(); ++layer) {
                    const auto &contact = m_normal_fallback_contacts[layer];
                    if (contact.empty() || m_object->get_layer(layer)->print_z <= schedule.wave_print_z)
                        continue;
                    if (bounds.overlap(get_extents(contact).inflated(expansion)))
                        append(expansion_keepout[layer], keepout);
                }
            }
            for (size_t layer = 0; layer < expansion_keepout.size(); ++layer) {
                auto &region = expansion_keepout[layer];
                if (region.empty()) continue;
                region = union_ex(region);
                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
                    const auto &contact = m_normal_fallback_contacts[layer];
                    ionian_trace("[IONIAN] fallback expansion mask model_layer=" + std::to_string(layer) +
                        " model_z=" + std::to_string(m_object->get_layer(layer)->print_z) +
                        " mask_mm2=" + std::to_string(area(region) / sqr(scale_(1.))) +
                        " retained_contact_in_mask_mm2=" +
                        std::to_string(area(intersection_ex(contact, region)) / sqr(scale_(1.))));
                }
            }
        }
        std::vector<PrintObjectSupportMaterial::RegionalShaftKeepout> shaft_keepouts;
        if (!contact_nodes.empty() && !m_ts_data->layer_heights.empty()) {
            const auto &bed = m_ts_data->layer_heights.front();
            std::set<const SupportNode*> seen;
            for (const auto *node : contact_nodes.front()) {
                if (!node) continue;
                const auto *top = ionian_column_top(*node);
                const auto axis = m_column_axis.find(top);
                if (axis == m_column_axis.end() || m_column_skip.count(top) || !seen.insert(top).second)
                    continue;
                const double bottom_z = bed.print_z - bed.height;
                if (top->print_z <= bottom_z + EPSILON) continue;
                shaft_keepouts.push_back({bottom_z, top->print_z,
                    ExPolygon(ionian_circle_polygon(axis->second, ionian_column_radius(*node)))});
            }
        }
        PrintObjectSupportMaterial normal(m_object, m_slicing_params, &m_normal_fallback_contacts,
            expansion_keepout.empty() ? nullptr : &expansion_keepout);
        const auto native_start = profile_fallback ? PerfClock::now() : PerfClock::time_point{};
        normal.generate(*m_object, nullptr, &shaft_keepouts);
        if (profile_fallback)
            native_us = std::chrono::duration_cast<std::chrono::microseconds>(PerfClock::now() - native_start).count();
        ionian_record_regional_glue(*m_object, normal);
        if (box_installed || std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
            constexpr double wipe_radius_mm = 5.;
            constexpr double contact_gap_mm = 2.;
            for (const auto &contact : normal.regional_top_contacts()) {
                ionian_trace("[IONIAN] ordinary box source model_layer=" + std::to_string(contact.model_layer) +
                    " support_z=" + std::to_string(contact.print_z) + " expanded_mm2=" +
                    std::to_string(area(contact.expanded_footprint) / sqr(scale_(1.))));
                // Read the actual Normal interface band, not the nominal
                // column layer indices or the top Z of the wiping balcony.
                const auto &cfg = m_object->config();
                const auto normal_top = std::lower_bound(live.begin(), live.end(), contact.print_z - EPSILON,
                    [](const SupportLayer *layer, double z) { return layer->print_z < z; });
                if (normal_top != live.end() && std::abs((*normal_top)->print_z - contact.print_z) <= EPSILON) {
                    auto base = normal_top;
                    double roof_z = contact.print_z;
                    size_t preserved_interfaces = 0;
                    for (auto layer_it = normal_top;;) {
                        const auto *layer = *layer_it;
                        const auto flat = layer->support_fills.flatten();
                        double interface_bottom = layer->print_z;
                        for (const auto *entity : flat.entities) {
                            if (entity->role() != erSupportMaterialInterface) continue;
                            const auto *path = dynamic_cast<const ExtrusionPath*>(entity);
                            if (!path || path->height <= EPSILON) continue;
                            if (!intersection_ex(contact.true_contact, path->polygons_covered_by_width()).empty())
                                interface_bottom = std::min(interface_bottom, double(layer->print_z) - path->height);
                        }
                        if (interface_bottom >= layer->print_z - EPSILON) break;
                        ++preserved_interfaces;
                        base = layer_it;
                        roof_z = interface_bottom;
                        auto below = std::lower_bound(live.begin(), layer_it, roof_z - EPSILON,
                            [](const SupportLayer *candidate, double z) { return candidate->print_z < z; });
                        if (below == layer_it || std::abs((*below)->print_z - roof_z) > EPSILON) break;
                        layer_it = below;
                    }
                    const auto nozzle = support_material_flow(m_object).nozzle_diameter();
                    const double wave_min = 0.1 * nozzle;
                    const double wave_max = std::min(0.75 * nozzle, cfg.ionian_wave_line_width.get_abs_value(nozzle));
                    const auto schedule = preserved_interfaces == 0 ? IonianPlatformStackSchedule{} :
                        IonianPlatformStackSchedule::make(nozzle, roof_z,
                            cfg.layer_height.value, size_t(2),
                            size_t(std::max(0, cfg.ionian_board_wall_layers.value)), cfg.ionian_board_wall_height.value,
                            wave_min, live.front()->print_z);
                    ExPolygons seed;
                    double actual_wave_height = 0.;
                    if (schedule.valid) {
                        auto anchor = std::upper_bound(live.begin(), base, schedule.wave_print_z - wave_min + EPSILON,
                            [](double z, const SupportLayer *layer) { return z < layer->print_z; });
                        if (anchor != live.begin()) {
                            --anchor;
                            actual_wave_height = schedule.wave_print_z - (*anchor)->print_z;
                            if (actual_wave_height <= wave_max + EPSILON)
                                seed = intersection_ex(contact.expanded_footprint,
                                    (*anchor)->support_fills.polygons_covered_by_width());
                        }
                    }
                    ionian_trace("[IONIAN] ordinary box schedule contact_z=" + std::to_string(contact.print_z) +
                        " roof_z=" + std::to_string(roof_z) + " interface_layers=" + std::to_string(preserved_interfaces) +
                        " valid=" + std::to_string(schedule.valid) +
                        " seed_mm2=" + std::to_string(area(seed) / sqr(scale_(1.))));
                    if (!seed.empty() && !contact.true_contact.empty() && !m_object->print()->canceled()) {
                        const auto &outline = contact.expanded_footprint;
                        auto skin_outline = outline;
                        Polygons wave_occupied;
                        if (box_installed) {
                            const double resolution = std::max(0.001, m_print_config->resolution.value);
                            const auto bounds = get_extents(outline).inflated(scale_(nozzle + resolution));
                            const double wave_bottom = schedule.wave_print_z - actual_wave_height;
                            for (const auto *layer : ionian) {
                                if (layer->print_z <= wave_bottom + EPSILON ||
                                    layer->bottom_z() >= schedule.wave_print_z - EPSILON) continue;
                                const auto add = [&](const ExtrusionPath &path) {
                                    if (layer->print_z - path.height >= schedule.wave_print_z - EPSILON) return;
                                    for (auto &bead : path.polygons_covered_by_width())
                                        if (bounds.overlap(bead.bounding_box())) wave_occupied.push_back(std::move(bead));
                                };
                                const auto flat = layer->support_fills.flatten();
                                for (const auto *entity : flat.entities) {
                                    if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) add(*path);
                                    else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                                        for (const auto &path : loop->paths) add(path);
                                    else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                                        for (const auto &path : multi->paths) add(path);
                                }
                            }
                            const auto keepout = offset_ex(union_ex(wave_occupied), scale_(resolution), jtRound);
                            skin_outline = diff_ex(outline, keepout);
                            seed = intersection_ex(seed, skin_outline);
                        }
                        const auto target = diff_ex(skin_outline, seed);
                        const auto &model_layers = m_object->layers();
                        const auto wave_layer = std::lower_bound(model_layers.begin(), model_layers.end(), schedule.wave_print_z,
                            [](const Layer *layer, double z) { return layer->print_z < z; });
                        if (!seed.empty() && !target.empty() && wave_layer != model_layers.end()) {
                            // Choose a point on backed material inside the same exclusion
                            // used by the native Wave planner, not a vertex on the clipped edge.
                            auto roots = seed;
                            if (!wave_occupied.empty()) {
                                const double clearance = 0.5 * cfg.ionian_wave_line_width.get_abs_value(nozzle) +
                                    std::max(0.001, m_print_config->resolution.value);
                                roots = diff_ex(roots, offset_ex(union_ex(wave_occupied), scale_(clearance), jtRound));
                                roots = offset_ex(roots, -scale_(std::max(0.001, m_print_config->resolution.value)), jtRound);
                            }
                            if (roots.empty()) continue;
                            const auto &root = *std::max_element(roots.begin(), roots.end(),
                                [](const ExPolygon &a, const ExPolygon &b) { return a.area() < b.area(); });
                            const Point axis = root.contour.points.front();
                            const Flow wave_base = support_material_flow(m_object, actual_wave_height);
                            const Flow wave = wave_base.with_width(float(cfg.ionian_wave_line_width.get_abs_value(nozzle)));
                            ExtrusionEntityCollection skin;
                            skin.no_sort = true;
                            std::unique_ptr<Fill> seed_filler(Fill::new_from_type(ipRectilinear));
                            seed_filler->set_bounding_box(get_extents(seed));
                            seed_filler->spacing = wave_base.spacing();
                            FillParams seed_params;
                            seed_params.density = 1.;
                            seed_params.dont_adjust = true;
                            fill_expolygons_generate_paths(skin.entities, seed, seed_filler.get(), seed_params,
                                erSupportMaterial, wave_base);
                            const size_t seed_paths = skin.entities.size();
                            struct PreparedShell {
                                double z;
                                Flow flow;
                                std::unique_ptr<ExtrusionEntityCollection> paths;
                            };
                            std::vector<PreparedShell> prepared;
                            Polylines wall_tracks;
                            // 2026-11-30: the rectangular box enclosure is removed outright on user
                            // instruction. This regional path only exists to build that box, so it is
                            // skipped and the native fallback is kept instead.
                            ionian_notice("[IONIAN] ordinary box path skipped: box enclosure removed");
// BOX-DISABLED:                             emit_ionian_box_shell(m_object, schedule, outline,
// BOX-DISABLED:                                 m_print_config->resolution.value, false,
// BOX-DISABLED:                                 [&](double z, const Flow &flow, const ExPolygons &,
// BOX-DISABLED:                                     std::unique_ptr<ExtrusionEntityCollection> shell) {
// BOX-DISABLED:                                     if (shell->empty()) return;
// BOX-DISABLED:                                     if (prepared.empty()) {
// BOX-DISABLED:                                         const auto flat = shell->flatten();
// BOX-DISABLED:                                         for (const auto *entity : flat.entities) {
// BOX-DISABLED:                                             if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) wall_tracks.push_back(path->as_polyline());
// BOX-DISABLED:                                             else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
// BOX-DISABLED:                                                 for (const auto &path : loop->paths) wall_tracks.push_back(path.as_polyline());
// BOX-DISABLED:                                             else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
// BOX-DISABLED:                                                 for (const auto &path : multi->paths) wall_tracks.push_back(path.as_polyline());
// BOX-DISABLED:                                         }
// BOX-DISABLED:                                     }
// BOX-DISABLED:                                     prepared.push_back({z, flow, std::move(shell)});
// BOX-DISABLED:                                 });
                            if (wall_tracks.empty()) continue;
                            const auto seed_coverage = skin.polygons_covered_by_width();
                            const auto backs_first_wall = [&](Polylines &lines, const Polygons &clearance) {
                                const double tolerance = scale_(std::max(0.001, m_print_config->resolution.value));
                                const float radius = 0.5f * wave.scaled_width();
                                Polygons material = seed_coverage;
                                append(material, offset(lines, radius));
                                const auto material_union = union_ex(material);
                                const auto gaps = diff_pl(wall_tracks, to_polygons(offset_ex(material_union, tolerance, jtRound)));
                                if (gaps.empty()) return true;
                                if (gaps.size() > 16 || m_object->print()->canceled()) return false;
                                // Continue the last Wave track only near the missing wall, and
                                // keep the same overlap rule as the native skin boundary repair.
                                const auto reachable = offset_ex(material_union, 0.4 * radius, jtRound);
                                const auto near_gaps = offset(gaps, radius, jtRound);
                                // Clip centerlines before sweeping their full bead; do not
                                // throw away an otherwise legal fragment at an outline crossing.
                                const auto inside = offset_ex(outline, -radius - tolerance, jtRound);
                                const auto legal = intersection_ex(intersection_ex(near_gaps, clearance), inside);
                                const auto repairs = intersection_pl(to_polylines(reachable), legal);
                                Polylines accepted;
                                for (const auto &line : repairs) {
                                    if (line.points.size() < 2 || line.length() < tolerance || !diff_pl(line, clearance).empty()) continue;
                                    auto bead = offset(line, radius);
                                    if (intersection(bead, material).empty() || !diff_ex(union_ex(bead), outline).empty()) continue;
                                    append(material, std::move(bead));
                                    accepted.push_back(line);
                                }
                                if (accepted.empty() || !diff_pl(wall_tracks,
                                        to_polygons(offset_ex(union_ex(material), tolerance, jtRound))).empty()) return false;
                                ionian_trace("[IONIAN] Wave first wall local repairs=" + std::to_string(accepted.size()));
                                append(lines, std::move(accepted));
                                return true;
                            };
                            const auto paths = plan_wave_skin({axis, target, seed}, size_t(wave_layer - model_layers.begin()),
                                schedule.wave_print_z, actual_wave_height, wave_occupied, contact.true_contact.front(), true, backs_first_wall, &seed_coverage);
                            ionian_trace("[IONIAN] ordinary box dry-run wave_z=" + std::to_string(schedule.wave_print_z) +
                                " wave_height=" + std::to_string(actual_wave_height) + " paths=" + std::to_string(paths.size()));
                            if (!paths.empty()) {
                                for (const auto &line : paths) {
                                    auto bead = std::make_unique<ExtrusionPathIonianWave>(wave.mm3_per_mm(), wave.width(),
                                        wave.height(), cfg.ionian_wave_speed.value, cfg.ionian_wave_fan.value);
                                    bead->polyline = Polyline3(line);
                                    skin.entities.push_back(bead.release());
                                }
                                const auto wave_swept = union_ex(skin.polygons_covered_by_width());
                                size_t interior_base = 0, crossing_base = 0, interface = 0;
                                for (const auto *layer : live) {
                                    if (layer->print_z <= schedule.wave_print_z - actual_wave_height + EPSILON)
                                        continue;
                                    const auto flat = layer->support_fills.flatten();
                                    for (const auto *entity : flat.entities) {
                                        const auto *path = dynamic_cast<const ExtrusionPath*>(entity);
                                        if (!path || layer->print_z - path->height >= schedule.wave_print_z - EPSILON)
                                            continue;
                                        const auto bead = path->polygons_covered_by_width();
                                        if (intersection_ex(wave_swept, bead).empty()) continue;
                                        if (path->role() == erSupportMaterialInterface) ++interface;
                                        else if (diff_ex(union_ex(bead), contact.expanded_footprint).empty()) ++interior_base;
                                        else ++crossing_base;
                                    }
                                }
                                ionian_trace("[IONIAN] ordinary wave replacement interior=" + std::to_string(interior_base) +
                                    " crossing=" + std::to_string(crossing_base) + " interface=" + std::to_string(interface));
                                struct BoxSlab { double bottom, top; ExPolygons swept; };
                                std::vector<BoxSlab> slabs;
                                std::vector<std::unique_ptr<ExtrusionEntityCollection>> box_walls;
                                slabs.push_back({schedule.wave_print_z - actual_wave_height, schedule.wave_print_z, wave_swept});
                                size_t shell_layers = 0;
                                double first_wall_unbacked_centerline = 0.;
                                for (auto &[print_z, flow, shell] : prepared) {
                                    ++shell_layers;
                                    if (shell_layers == 1) {
                                        const auto backing = to_polygons(offset_ex(wave_swept,
                                            scale_(std::max(0.001, m_print_config->resolution.value)), jtRound));
                                        const auto check = [&](const ExtrusionPath &path) {
                                            for (const auto &segment : diff_pl(path.as_polyline(), backing))
                                                first_wall_unbacked_centerline += unscale<double>(segment.length());
                                        };
                                        const auto flat = shell->flatten();
                                        for (const auto *entity : flat.entities) {
                                            if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) check(*path);
                                            else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                                                for (const auto &path : loop->paths) check(path);
                                            else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                                                for (const auto &path : multi->paths) check(path);
                                        }
                                    }
                                    slabs.push_back({print_z - flow.height(), print_z,
                                        union_ex(shell->polygons_covered_by_width())});
                                    box_walls.push_back(std::move(shell));
                                }
                                if (slabs.size() > 1) {
                                    const auto &first_wall = slabs[1].swept;
                                    const double tolerance = std::max(0.001, m_print_config->resolution.value);
                                    const auto backing = offset_ex(wave_swept, scale_(tolerance), jtRound);
                                    ionian_trace("[IONIAN] ordinary box first layer backing seed_paths=" + std::to_string(seed_paths) +
                                        " wall_and_infill_mm2=" + std::to_string(area(first_wall) / sqr(scale_(1.))) +
                                        " unsupported_mm2=" + std::to_string(area(diff_ex(first_wall, backing)) / sqr(scale_(1.))) +
                                        " unsupported_centerline_mm=" + std::to_string(first_wall_unbacked_centerline));
                                }
                                // Regenerate the native polygons in a detached layer list. Never publish
                                // this trial until all box paths (including infill) have been validated.
                                // A failed bottom-skin check cannot be repaired by carving native layers.
                                const bool base_backed = seed_paths > 0 && first_wall_unbacked_centerline <= EPSILON;
                                if (shell_layers == schedule.walls.count + schedule.roof_print_z.size() && base_backed) {
                                    if (box_installed && std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
                                        for (const auto *layer : live) {
                                            if (layer->print_z <= slabs.front().bottom + EPSILON ||
                                                layer->bottom_z() >= slabs.back().top - EPSILON) continue;
                                            bool measured = false;
                                            Polygons overlap;
                                            const auto measure = [&](const ExtrusionPath &path) {
                                                if (path.role() != erSupportMaterialInterface) return;
                                                const double bottom = layer->print_z - path.height;
                                                const auto bead = path.polygons_covered_by_width();
                                                for (const auto &slab : slabs) {
                                                    if (layer->print_z <= slab.bottom + EPSILON || bottom >= slab.top - EPSILON) continue;
                                                    measured = true;
                                                    polygons_append(overlap, intersection(bead, to_polygons(slab.swept)));
                                                }
                                            };
                                            const auto flat = layer->support_fills.flatten();
                                            for (const auto *entity : flat.entities) {
                                                if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) measure(*path);
                                                else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                                                    for (const auto &path : loop->paths) measure(path);
                                                else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                                                    for (const auto &path : multi->paths) measure(path);
                                            }
                                            if (measured)
                                                ionian_trace("[IONIAN] ordinary box native interface bead audit z=" +
                                                    std::to_string(layer->print_z) + " overlap_mm2=" +
                                                    std::to_string(area(union_ex(overlap)) / sqr(scale_(1.))));
                                        }
                                    }
                                    PrintObjectSupportMaterial::RegionalBaseReservation reservation{
                                        slabs.front().bottom, slabs.back().top, outline};
                                    // Only the Wave slab can exceed the original board outline.
                                    // Do not carve that extra XY margin out of higher native layers.
                                    auto wave_clearance = offset_ex(wave_swept,
                                        scale_(std::max(0.001, m_print_config->resolution.value)), jtRound);
                                    reservation.bottom_footprint = union_ex(reservation.footprint, wave_clearance);
                                    reservation.bottom_footprint_top_z = schedule.wave_print_z;
                                    SupportLayerPtrs original;
                                    original.swap(live);
                                    const auto restore = [&] {
                                        for (auto *layer : live) delete layer;
                                        live.clear();
                                        original.swap(live);
                                    };
                                    bool installed = false;
                                    try {
                                        PrintObjectSupportMaterial trial(m_object, m_slicing_params, &m_normal_fallback_contacts,
                                            expansion_keepout.empty() ? nullptr : &expansion_keepout);
                                        const bool reserved = trial.generate(*m_object, &reservation, &shaft_keepouts);
                                        double overlap = 0.;
                                        if (reserved) for (const auto *layer : live) {
                                            if (layer->print_z <= reservation.bottom_z + EPSILON ||
                                                layer->bottom_z() >= reservation.top_z - EPSILON) continue;
                                            const auto flat = layer->support_fills.flatten();
                                            const auto measure = [&](const ExtrusionPath &path) {
                                                const auto bead = path.polygons_covered_by_width();
                                                for (const auto &slab : slabs)
                                                    if (layer->print_z > slab.bottom + EPSILON &&
                                                        layer->print_z - path.height < slab.top - EPSILON)
                                                        overlap += area(intersection_ex(bead, slab.swept)) / sqr(scale_(1.));
                                            };
                                            for (const auto *entity : flat.entities) {
                                                if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) measure(*path);
                                                else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                                                    for (const auto &path : loop->paths) measure(path);
                                                else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                                                    for (const auto &path : multi->paths) measure(path);
                                            }
                                        }
                                        ionian_trace("[IONIAN] ordinary box native reservation accepted=" + std::to_string(reserved) +
                                            " overlap_mm2=" + (reserved ? std::to_string(overlap) : "not-tested"));
                                        bool roof_backed = false;
                                        if (reserved && box_installed) {
                                            // The first native interface is also the box roof. Measure
                                            // actual bridged spans over the reserved footprint.
                                            Polygons native_backing;
                                            for (const auto *layer : live)
                                                if (std::abs(layer->print_z - roof_z) <= EPSILON)
                                                    append(native_backing, layer->support_fills.polygons_covered_by_width());
                                            const double resolution = std::max(0.001, m_print_config->resolution.value);
                                            Polygons backing = to_polygons(slabs.back().swept);
                                            append(backing, native_backing);
                                            backing = to_polygons(offset_ex(union_ex(backing), scale_(resolution), jtRound));
                                            const bool trace_gap = std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr;
                                            const auto shell_near = trace_gap ? to_polygons(offset_ex(slabs.back().swept, scale_(0.5), jtRound)) : Polygons{};
                                            const auto native_near = trace_gap ? to_polygons(offset_ex(union_ex(native_backing), scale_(0.5), jtRound)) : Polygons{};
                                            ExPolygons roof_model_clearance;
                                            if (trace_gap) {
                                                // Compare the uncovered endpoints against the actual slab below
                                                // the native contact, not the model at the interface's top Z.
                                                const auto &cap = slabs.back();
                                                const auto bounds = get_extents(outline).inflated(scale_(1.));
                                                const ExPolygons window{ExPolygon(bounds.polygon())};
                                                for (size_t i = 0; i < m_object->layer_count(); ++i) {
                                                    const auto *model = m_object->get_layer(i);
                                                    if (model->bottom_z() >= cap.top - EPSILON) break;
                                                    if (model->print_z <= cap.bottom + EPSILON) continue;
                                                    append(roof_model_clearance, intersection_ex(window, get_collision(0., i)));
                                                }
                                                roof_model_clearance = union_ex(roof_model_clearance);
                                            }
                                            double target_mm = 0., missing_mm = 0., max_gap_mm = 0.;
                                            const auto outline_polys = to_polygons(outline);
                                            for (const auto *layer : live) {
                                                if (layer->print_z <= roof_z + EPSILON || layer->bottom_z() > roof_z + EPSILON)
                                                    continue;
                                                const auto check = [&](const ExtrusionPath &path) {
                                                    if (std::abs(layer->print_z - path.height - roof_z) > EPSILON) return;
                                                    for (const auto &line : intersection_pl(path.as_polyline(), outline_polys)) {
                                                        target_mm += unscale<double>(line.length());
                                                        for (const auto &gap : diff_pl(line, backing)) {
                                                            const double len = unscale<double>(gap.length());
                                                            missing_mm += len;
                                                            max_gap_mm = std::max(max_gap_mm, len);
                                                            if (trace_gap && len > resolution && !gap.points.empty()) {
                                                                // Show the exact geometry before the reservation trial is discarded.
                                                                auto crop = get_extents(gap).inflated(scale_(1.));
                                                                const ExPolygons window{ExPolygon(crop.polygon())};
                                                                const auto name = "ionian-ordinary-roof-gap-" + std::to_string(roof_z) +
                                                                    "-" + std::to_string(gap.points.front().x()) + "-" +
                                                                    std::to_string(gap.points.front().y()) + ".svg";
                                                                SVG svg(name, crop);
                                                                if (svg.is_opened()) {
                                                                    svg.draw(intersection_ex(outline, window), "gray", 0.2f);
                                                                    if (slabs.size() > 1)
                                                                        svg.draw(intersection_ex(slabs[slabs.size() - 2].swept, window), "purple", 0.25f);
                                                                    svg.draw(intersection_ex(slabs.back().swept, window), "blue", 0.65f);
                                                                    svg.draw(intersection_ex(union_ex(native_backing), window), "green", 0.65f);
                                                                    svg.draw(intersection_ex(roof_model_clearance, window), "orange", 0.35f);
                                                                    svg.draw(gap, "red", coord_t(scale_(0.018)));
                                                                }
                                                                double in_clearance_mm = 0.;
                                                                for (const auto &portion : intersection_pl(gap, to_polygons(roof_model_clearance)))
                                                                    in_clearance_mm += unscale<double>(portion.length());
                                                                const auto &a = gap.points.front();
                                                                const auto &b = gap.points.back();
                                                                ionian_trace("[IONIAN] ordinary box roof gap z=" + std::to_string(roof_z) +
                                                                    " ax=" + std::to_string(unscale<double>(a.x())) + " ay=" + std::to_string(unscale<double>(a.y())) +
                                                                    " bx=" + std::to_string(unscale<double>(b.x())) + " by=" + std::to_string(unscale<double>(b.y())) +
                                                                    " length_mm=" + std::to_string(len) +
                                                                    " in_model_clearance_mm=" + std::to_string(in_clearance_mm) +
                                                                    " shell_within_half_mm=" + std::to_string(!intersection_pl(gap, shell_near).empty()) +
                                                                    " native_within_half_mm=" + std::to_string(!intersection_pl(gap, native_near).empty()));
                                                            }
                                                        }
                                                    }
                                                };
                                                const auto flat = layer->support_fills.flatten();
                                                for (const auto *entity : flat.entities) {
                                                    if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) check(*path);
                                                    else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                                                        for (const auto &path : loop->paths) check(path);
                                                    else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                                                        for (const auto &path : multi->paths) check(path);
                                                }
                                            }
                                            roof_backed = target_mm > EPSILON && max_gap_mm <= resolution;
                                            ionian_trace("[IONIAN] ordinary box roof backing z=" + std::to_string(roof_z) +
                                                " native_centerline_mm=" + std::to_string(target_mm) +
                                                " unsupported_mm=" + std::to_string(missing_mm) +
                                                " max_gap_mm=" + std::to_string(max_gap_mm));
                                        }
                                        // Do not replace the native fallback unless the complete stack
                                        // backs both interfaces and clears the retained normal beads.
                                        if (box_installed && roof_backed && reserved && overlap <= EPSILON && seed_paths > 0 &&
                                            first_wall_unbacked_centerline <= EPSILON) {
                                            for (const auto *old : original) {
                                                if (old->pending_regional_glue.empty()) continue;
                                                for (auto *layer : live)
                                                    if (std::abs(layer->print_z - old->print_z) <= EPSILON) {
                                                        layer->pending_regional_glue = old->pending_regional_glue;
                                                        break;
                                                    }
                                            }
                                            const auto add = [&](const BoxSlab &slab, ExtrusionEntityCollection &paths) {
                                                const auto it = std::find_if(live.begin(), live.end(), [&](const auto *layer) {
                                                    return std::abs(layer->print_z - slab.top) <= EPSILON;
                                                });
                                                auto *layer = it == live.end() ? m_object->add_support_layer(
                                                    int(live.size()), 0, slab.top - slab.bottom, slab.top) : *it;
                                                layer->height = std::max(double(layer->height), slab.top - slab.bottom);
                                                layer->support_islands = union_ex(layer->support_islands, slab.swept);
                                                layer->support_fills.append(std::move(paths.entities));
                                            };
                                            add(slabs.front(), skin);
                                            for (size_t i = 0; i < box_walls.size(); ++i)
                                                add(slabs[i + 1], *box_walls[i]);
                                            std::sort(live.begin(), live.end(), [](const auto *a, const auto *b) {
                                                return a->print_z < b->print_z;
                                            });
                                            installed = *box_installed = true;
                                            ionian_trace("[IONIAN] ordinary box installed wall_layers=" +
                                                std::to_string(box_walls.size()) + " wave_z=" + std::to_string(schedule.wave_print_z));
                                        }
                                    } catch (...) {
                                        restore();
                                        throw;
                                    }
                                    if (installed) {
                                        for (auto *layer : original) delete layer;
                                        break; // The detached trial replaces the complete native layer list.
                                    }
                                    restore();
                                }
                            }
                        }
                    }
                }
                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") == nullptr || !m_object->config().glue_enabled.value) continue;
                const auto true_contact = intersection_ex(contact.true_contact,
                    m_object->get_layer(contact.model_layer)->loverhangs);
                if (true_contact.empty()) continue;
                const auto top = std::lower_bound(live.begin(), live.end(), contact.print_z - EPSILON,
                    [](const SupportLayer *layer, double z) { return layer->print_z < z; });
                if (top == live.end() || std::abs((*top)->print_z - contact.print_z) > EPSILON) continue;
                const Point center = get_extents(true_contact).center();
                const ExPolygons neighborhood{ExPolygon(ionian_circle_polygon(center, 20.))};
                const auto crop = [&](const SupportLayer &layer) {
                    return intersection_ex(neighborhood, union_ex(layer.support_fills.polygons_covered_by_width()));
                };
                const auto top_material = crop(**top);
                ExPolygons backing;
                if (top != live.begin() && std::abs((*std::prev(top))->print_z - (*top)->bottom_z()) <= EPSILON)
                    backing = crop(**std::prev(top));
                const auto radius = scale_(wipe_radius_mm);
                // This probe proves only material backing, not model or tool clearance.
                const auto common = intersection_ex(top_material, backing);
                auto centers = offset_ex(common, -radius, jtRound);
                centers = diff_ex(centers, offset_ex(true_contact, scale_(wipe_radius_mm + contact_gap_mm), jtRound));
                ionian_trace("[IONIAN] ordinary glue contact model_layer=" + std::to_string(contact.model_layer) +
                    " support_z=" + std::to_string(contact.print_z) + " true_mm2=" +
                    std::to_string(area(true_contact) / sqr(scale_(1.))) + " coplanar_backed_mm2=" +
                    std::to_string(area(common) / sqr(scale_(1.))) + " wipe_centers_mm2=" +
                    std::to_string(area(centers) / sqr(scale_(1.))));
            }
        }
        for (const auto &contact : normal.regional_top_contacts()) {
            const auto top = std::lower_bound(live.begin(), live.end(), contact.print_z - EPSILON,
                [](const SupportLayer *layer, double z) { return layer->print_z < z; });
            if (top != live.end() && std::abs((*top)->print_z - contact.print_z) <= EPSILON)
                append((*top)->ionian_true_contacts, contact.true_contact);
        }
    } catch (...) {
        for (auto *layer : live) delete layer;
        live.clear();
        ionian.swap(live);
        throw;
    }
    FallbackLayers fallback;
    try {
        fallback.reserve(live.size());
    } catch (...) {
        for (auto *layer : live) delete layer;
        live.clear();
        ionian.swap(live);
        throw;
    }
    for (auto *layer : live) fallback.emplace_back(layer, &delete_fallback_layer);
    live.clear();
    ionian.swap(live);
    if (profile_fallback) {
        const auto total_us = std::chrono::duration_cast<std::chrono::microseconds>(PerfClock::now() - fallback_start).count();
        std::fprintf(stderr, "[IONIAN PERF] fallback mode=%s installed=%d native_us=%lld total_us=%lld layers=%zu\n",
            box_installed != nullptr ? "box" : "plain", box_installed != nullptr && *box_installed,
            native_us, static_cast<long long>(total_us), fallback.size());
    }
    return fallback;
}

bool IonianSupport::emit_normal_fallback(FallbackLayers fallback)
{
    if (fallback.empty()) return true;
    auto &live = m_object->support_layers();
    bool safe = !m_object->print()->canceled() && !fallback.empty();
    double max_column_height = 0.;
    for (const auto *column : live)
        max_column_height = std::max(max_column_height, double(column->print_z - column->bottom_z()));
    struct BeadFootprint {
        Polygons polygons;
        BoundingBox bounds;
    };
    const auto footprint = [](const SupportLayer &layer) {
        BeadFootprint result;
        result.polygons = layer.support_fills.polygons_covered_by_width();
        if (!result.polygons.empty()) result.bounds = get_extents(result.polygons);
        return result;
    };
    // A layer can mix full-height and locally shortened beads. Its XY union
    // is a broad phase only; check physical extrusion slabs before rejecting.
    struct ExtrusionBand { double bottom; Polygons footprints; };
    const auto bands = [](const SupportLayer &layer) {
        std::map<double, Polygons> grouped;
        const auto add = [&](const ExtrusionPath &path) {
            const double bottom = path.height > 0. ? layer.print_z - path.height : layer.bottom_z();
            append(grouped[bottom], path.polygons_covered_by_width());
        };
        const auto flat = layer.support_fills.flatten();
        for (const auto *entity : flat.entities) {
            if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) add(*path);
            else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                for (const auto &path : loop->paths) add(path);
            else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                for (const auto &path : multi->paths) add(path);
            else append(grouped[layer.bottom_z()], entity->polygons_covered_by_width());
        }
        std::vector<ExtrusionBand> result;
        for (auto &[bottom, footprints] : grouped)
            result.push_back({bottom, std::move(footprints)});
        return result;
    };
    std::vector<std::optional<std::vector<ExtrusionBand>>> column_bands(live.size());
    std::vector<std::optional<BeadFootprint>> column_beads(live.size());
    for (const auto &region : fallback) {
        if (!safe || m_object->print()->canceled()) { safe = false; break; }
        const auto first = std::upper_bound(live.begin(), live.end(), region->bottom_z() + EPSILON,
            [](double z, const SupportLayer *column) { return z < column->print_z; });
        std::optional<BeadFootprint> paths;
        std::optional<std::vector<ExtrusionBand>> region_bands;
        for (auto it = first; it != live.end(); ++it) {
            const auto *column = *it;
            if (column->print_z >= region->print_z + max_column_height + EPSILON)
                break;
            if (region->print_z <= column->bottom_z() + EPSILON || column->support_fills.empty())
                continue;
            if (!paths) paths = footprint(*region);
            if (paths->polygons.empty()) break;
            auto &beads = column_beads[size_t(it - live.begin())];
            if (!beads) beads = footprint(*column);
            if (beads->polygons.empty() || !paths->bounds.overlap(beads->bounds))
                continue;
            const auto projected = intersection_ex(paths->polygons, beads->polygons);
            if (!projected.empty()) {
                if (!region_bands) region_bands = bands(*region);
                auto &physical = column_bands[size_t(it - live.begin())];
                if (!physical) physical = bands(*column);
                ExPolygons overlap;
                for (const auto &normal : *region_bands) {
                    if (column->print_z <= normal.bottom + EPSILON) break;
                    for (const auto &ionian : *physical) {
                        if (region->print_z <= ionian.bottom + EPSILON) break;
                        append(overlap, intersection_ex(normal.footprints, ionian.footprints));
                    }
                }
                if (overlap.empty()) continue;
                overlap = union_ex(overlap);
                ionian_trace("[IONIAN] hybrid overlap normal_z=" + std::to_string(region->print_z) +
                             " ionian_z=" + std::to_string(column->print_z));
                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
                    const auto bounds = get_extents(overlap);
                    ionian_trace("[IONIAN] hybrid conflict normal_bottom=" + std::to_string(region->bottom_z()) +
                        " ionian_bottom=" + std::to_string(column->bottom_z()) +
                        " mm2=" + std::to_string(area(overlap) / sqr(scale_(1.))) +
                        " xy_min=" + std::to_string(unscale_(bounds.min.x())) + "/" + std::to_string(unscale_(bounds.min.y())) +
                        " xy_max=" + std::to_string(unscale_(bounds.max.x())) + "/" + std::to_string(unscale_(bounds.max.y())));
                    // Distinguish a projected area conflict from a fill path
                    // whose bead extends outside its own support contour.
                    const auto normal_outline = intersection_ex(region->support_islands, overlap);
                    const auto board_outline = intersection_ex(column->support_islands, overlap);
                    ionian_trace("[IONIAN] hybrid conflict inside_normal_outline_mm2=" +
                        std::to_string(area(normal_outline) / sqr(scale_(1.))) +
                        " inside_ionian_outline_mm2=" + std::to_string(area(board_outline) / sqr(scale_(1.))));
                    const auto crop = bounds.inflated(scale_(2.));
                    const ExPolygons window{ExPolygon(crop.polygon())};
                    const auto filename = "ionian-hybrid-conflict-" + std::to_string(region->print_z) + "-" +
                        std::to_string(column->print_z) + ".svg";
                    SVG svg(filename, crop);
                    svg.draw(intersection_ex(region->support_islands, window), "green", 0.28f);
                    svg.draw(intersection_ex(column->support_islands, window), "blue", 0.28f);
                    svg.draw(intersection_ex(union_ex(paths->polygons), window), "orange", 0.5f);
                    svg.draw(intersection_ex(union_ex(beads->polygons), window), "purple", 0.5f);
                    svg.draw(overlap, "red", 1.f);
                    const auto trace_paths = [&](const char *side, const SupportLayer &layer, const Polygons &other) {
                        const auto flat = layer.support_fills.flatten();
                        const auto opposing = union_ex(other);
                        size_t id = 0;
                        for (const auto *entity : flat.entities) {
                            ++id;
                            const auto footprint = entity->polygons_covered_by_width();
                            if (footprint.empty() || !bounds.overlap(get_extents(footprint))) continue;
                            const auto hit = intersection_ex(overlap, footprint);
                            if (hit.empty()) continue;
                            double centerline_overlap = 0.;
                            for (const auto &line : intersection_pl(entity->as_polylines(), opposing))
                                centerline_overlap += unscale_(line.length());
                            ionian_trace(std::string("[IONIAN] hybrid path side=") + side +
                                " id=" + std::to_string(id) + " role=" + ExtrusionEntity::role_to_string(entity->role()) +
                                " wave=" + std::to_string(dynamic_cast<const ExtrusionPathIonianWave*>(entity) != nullptr) +
                                " loop=" + std::to_string(entity->is_loop()) +
                                " hit_mm2=" + std::to_string(area(hit) / sqr(scale_(1.))) +
                                " centerline_inside_mm=" + std::to_string(centerline_overlap));
                        }
                    };
                    trace_paths("normal", *region, beads->polygons);
                    trace_paths("ionian", *column, paths->polygons);
                }
                safe = false;
                break;
            }
        }
    }
    if (!safe)
        return false;
    for (auto &layer : fallback) {
        const auto same = std::lower_bound(live.begin(), live.end(), layer->print_z - EPSILON,
            [](const SupportLayer *existing, double z) { return existing->print_z < z; });
        if (same == live.end() || std::abs((*same)->print_z - layer->print_z) > EPSILON) {
            live.insert(same, layer.get());
            layer.release();
        } else {
            auto &dst = **same;
            if (!layer->pending_regional_glue.empty() && !dst.glue_jobs.empty()) {
                const auto &cfg = m_object->config();
                const auto contacts = union_ex(layer->pending_regional_glue);
                const auto gap = offset_ex(contacts, scale_(2.), jtRound);
                const auto material = union_ex(layer->support_fills.polygons_covered_by_width());
                // Keep each disconnected contact independent, but keep the wipe
                // surface separated from every true contact on this layer.
                std::vector<size_t> separated_balconies;
                for (size_t i = 0; i < dst.glue_jobs.size(); ++i) {
                    const auto &job = dst.glue_jobs[i];
                    if (std::abs(job.balcony_z - dst.print_z) <= EPSILON &&
                        !job.balcony_polygons.empty() && intersection_ex(gap, job.balcony_polygons).empty())
                        separated_balconies.push_back(i);
                }
                const double resolution = std::max(0.001, m_print_config->resolution.value);
                // Match the stack backing tolerance; do not confuse sub-resolution
                // polygon slivers with an unsupported glue bead.
                const auto backing = separated_balconies.empty() ? ExPolygons{} :
                    offset_ex(material, scale_(resolution), jtRound);
                ExPolygons uncovered;
                for (const auto &component : contacts) {
                    const ExPolygons bare_contact{component};
                    const Point center = get_extents(bare_contact).center();
                    std::vector<std::pair<double, size_t>> candidates;
                    for (const size_t i : separated_balconies) {
                        const double d2 = (dst.glue_jobs[i].balcony_center - center).cast<double>().squaredNorm();
                        if (d2 < sqr(scale_(20.)))
                            candidates.emplace_back(d2, i);
                    }
                    std::sort(candidates.begin(), candidates.end());
                    if (candidates.empty()) {
                        ionian_trace("[IONIAN] ordinary glue reuse rejected: no local separated balcony z=" + std::to_string(dst.print_z));
                        uncovered.push_back(component);
                        continue;
                    }
                    bool assigned = false;
                    for (const auto &[distance, index] : candidates) {
                        if (m_object->print()->canceled()) throw CanceledException();
                        auto job = dst.glue_jobs[index];
                        job.glue_paths.clear();
                        job.glue_ring_paths.clear();
                        const double width = std::max(0.05, cfg.glue_line_width.value);
                        ionian_plan_contact_coating(job, bare_contact, std::max(0.05, cfg.glue_spacing.value),
                            std::max(0., cfg.glue_inset.value), width);
                        if (job.glue_paths.empty() && job.glue_ring_paths.empty()) {
                            ionian_trace("[IONIAN] ordinary glue reuse rejected: incomplete coating pattern");
                            continue;
                        }
                        auto strokes = job.glue_paths;
                        append(strokes, job.glue_ring_paths);
                        const auto applied = offset(strokes, scale_(0.5 * width), jtRound,
                            scale_(std::max(0.001, m_print_config->resolution.value)), etOpenRound);
                        const auto missed = diff_ex(applied, backing);
                        if (!missed.empty()) {
                            ionian_trace("[IONIAN] ordinary glue reuse rejected: unbacked glue mm2=" +
                                std::to_string(area(missed) / sqr(scale_(1.))));
                            if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
                                const auto outline = union_ex(layer->support_islands);
                                const BoundingBox bounds = get_extents(applied).inflated(scale_(1.));
                                const ExPolygons window{ExPolygon(bounds.polygon())};
                                Polygons model_slab;
                                for (const auto *model_layer : m_object->layers()) {
                                    if (model_layer->bottom_z() >= dst.print_z - EPSILON) break;
                                    if (model_layer->print_z <= layer->bottom_z() + EPSILON) continue;
                                    append(model_slab, to_polygons(intersection_ex(model_layer->lslices, window)));
                                }
                                const auto model = union_ex(model_slab);
                                const auto candidate_below = std::lower_bound(live.begin(), live.end(),
                                    layer->bottom_z() - EPSILON,
                                    [](const auto &candidate, double z) { return candidate->print_z < z; });
                                const auto lower = candidate_below != live.end() &&
                                    std::abs((*candidate_below)->print_z - layer->bottom_z()) <= EPSILON &&
                                    *candidate_below != layer.get()
                                    ? intersection_ex(window, (*candidate_below)->support_fills.polygons_covered_by_width()) : ExPolygons{};
                                const auto outside = diff_ex(missed, outline);
                                ionian_trace("[IONIAN] ordinary glue obstruction z=" + std::to_string(dst.print_z) +
                                    " missed_in_model_mm2=" + std::to_string(area(intersection_ex(missed, model)) / sqr(scale_(1.))) +
                                    " outside_with_lower_support_mm2=" + std::to_string(area(intersection_ex(outside, lower)) / sqr(scale_(1.))));
                                const auto path = "ionian-ordinary-glue-" + std::to_string(dst.print_z) + "-" + std::to_string(center.x()) + "-" +
                                    std::to_string(center.y()) + "-" + std::to_string(index) + ".svg";
                                SVG svg(path, bounds);
                                svg.draw(lower, "lightblue", 0.55f);
                                svg.draw(intersection_ex(outline, window), "gray", 0.35f);
                                svg.draw(intersection_ex(material, window), "seagreen", 0.8f);
                                svg.draw(model, "slategray", 0.8f);
                                svg.draw(missed, "red", 0.65f);
                                svg.draw(strokes, "darkviolet", scale_(0.035));
                                // Detached cap trial: do not publish extrusion until the
                                // lower transition and replacement have independently passed.
                                const auto flow = support_material_interface_flow(m_object, layer->height);
                                const double half = 0.5 * flow.width();
                                const auto avoid = offset_ex(model, scale_(half + resolution), jtRound);
                                const auto lower_backing = offset_ex(lower, scale_(resolution), jtRound);
                                const auto coat = union_ex(applied);
                                Polylines best_cap;
                                double best_unbacked = std::numeric_limits<double>::infinity();
                                for (double outset : {0.25, 0.45, 0.65, 0.85, 1.}) {
                                    for (double pitch : {0.65, 0.75, 0.85, 0.95}) {
                                        if (m_object->print()->canceled()) throw CanceledException();
                                        Polylines candidate;
                                        auto ring = offset_ex(coat, scale_(outset * half), jtRound);
                                        for (size_t n = 0; !ring.empty() && n < 128; ++n) {
                                            append(candidate, diff_pl(to_polylines(ring), avoid));
                                            ring = offset_ex(ring, -scale_(pitch * flow.width()), jtRound);
                                        }
                                        if (candidate.empty()) continue;
                                        const auto bead = union_ex(offset(candidate, scale_(half), jtRound,
                                            scale_(resolution), etOpenRound));
                                        if (!intersection_ex(bead, model).empty() ||
                                            !diff_ex(coat, offset_ex(bead, scale_(resolution), jtRound)).empty()) continue;
                                        double unbacked = 0.;
                                        for (const auto &line : diff_pl(candidate, lower_backing))
                                            unbacked += unscale_(line.length());
                                        if (unbacked < best_unbacked) {
                                            best_unbacked = unbacked;
                                            best_cap = std::move(candidate);
                                        }
                                    }
                                }
                                if (!best_cap.empty()) {
                                    svg.draw(best_cap, "royalblue", scale_(0.035));
                                    // Trial stack: work down the existing physical layer grid. These
                                    // paths are never appended to retained native fill during the trial.
                                    auto upper_paths = best_cap;
                                    auto upper_bead = union_ex(offset(upper_paths, scale_(half), jtRound,
                                        scale_(resolution), etOpenRound));
                                    double next_z = layer->bottom_z();
                                    for (size_t depth = 0; depth < 4 && next_z > EPSILON; ++depth) {
                                        const auto below = std::lower_bound(live.begin(), live.end(), next_z - EPSILON,
                                            [](const auto *candidate, double z) { return candidate->print_z < z; });
                                        if (below == live.end() || std::abs((*below)->print_z - next_z) > EPSILON) break;
                                        const auto *slab = *below;
                                        const auto retained = intersection_ex(window, slab->support_fills.polygons_covered_by_width());
                                        const auto retained_tol = offset_ex(retained, scale_(resolution), jtRound);
                                        const auto required = diff_pl(upper_paths, retained_tol);
                                        if (required.empty()) {
                                            ionian_trace("[IONIAN] ordinary glue transition anchors z=" + std::to_string(next_z));
                                            break;
                                        }
                                        Polygons slab_model;
                                        for (const auto *model_layer : m_object->layers()) {
                                            if (model_layer->bottom_z() >= next_z - EPSILON) break;
                                            if (model_layer->print_z <= slab->bottom_z() + EPSILON) continue;
                                            append(slab_model, to_polygons(intersection_ex(model_layer->lslices, window)));
                                        }
                                        const auto trial_flow = support_material_interface_flow(m_object, slab->height);
                                        const double radius = 0.5 * trial_flow.width();
                                        const auto model_avoid = offset_ex(union_ex(slab_model), scale_(radius + resolution), jtRound);
                                        const double max_inset = std::min(double(slab->height), radius);
                                        const auto flat = slab->support_fills.flatten();
                                        std::vector<const ExtrusionPath*> replaceable;
                                        Polygons fixed;
                                        const auto classify = [&](const ExtrusionPath &path) {
                                            if (path.role() == erSupportMaterialInterface && path.as_polyline().points.size() >= 2 &&
                                                get_extents(path.as_polyline().points).inflated(scale_(path.width)).overlap(bounds))
                                                replaceable.push_back(&path);
                                            else
                                                append(fixed, path.polygons_covered_by_width());
                                        };
                                        for (const auto *entity : flat.entities) {
                                            if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) classify(*path);
                                            else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                                                for (const auto &path : loop->paths) classify(path);
                                            else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                                                for (const auto &path : multi->paths) classify(path);
                                            else append(fixed, entity->polygons_covered_by_width());
                                        }
                                        const auto fixed_material = intersection_ex(window, union_ex(fixed));
                                        // Pre-trim the candidate against the protected bead envelope;
                                        // protected material remains available for upper backing.
                                        const auto avoid_fixed = offset_ex(fixed_material, scale_(radius + resolution), jtRound);
                                        const auto avoid_all = union_ex(model_avoid, avoid_fixed);
                                        Polylines trial;
                                        ExPolygons trial_bead;
                                        double best_gap = std::numeric_limits<double>::infinity();
                                        double best_overlap = std::numeric_limits<double>::infinity();
                                        Polylines best_missing;
                                        const auto evaluate = [&](Polylines paths) {
                                            if (paths.empty()) return;
                                            auto beads = union_ex(offset(paths, scale_(radius), jtRound, scale_(resolution), etOpenRound));
                                            if (!intersection_ex(beads, fixed_material).empty()) return;
                                            // Preview a replacement, not a second extrusion over native
                                            // interface. Recompute surviving bead ends after clipping.
                                            Polygons remaining = to_polygons(fixed_material);
                                            for (const auto *path : replaceable) {
                                                const auto keepout = offset_ex(beads, scale_(0.5 * path->width + resolution), jtRound);
                                                const auto keep = diff_pl(Polylines{path->as_polyline()}, keepout);
                                                append(remaining, offset(keep, scale_(0.5 * path->width), jtRound,
                                                    scale_(resolution), etOpenRound));
                                            }
                                            const auto surviving = union_ex(remaining);
                                            const auto combined = offset_ex(union_ex(surviving, beads), scale_(resolution), jtRound);
                                            double gap = 0., max_gap = 0.;
                                            const auto missing = diff_pl(upper_paths, combined);
                                            for (const auto &line : missing) {
                                                const double length = unscale_(line.length());
                                                gap += length;
                                                max_gap = std::max(max_gap, length);
                                            }
                                            // Apply resolution per disconnected gap, not to the sum of
                                            // independent rounding fragments along the entire cap.
                                            if (max_gap <= resolution) gap = 0.;
                                            const double overlap = area(intersection_ex(beads, surviving)) / sqr(scale_(1.));
                                            if (overlap > EPSILON) return;
                                            if (gap < best_gap || (gap == best_gap && overlap < best_overlap)) {
                                                best_gap = gap;
                                                best_overlap = overlap;
                                                trial = std::move(paths);
                                                best_missing = missing;
                                                trial_bead = std::move(beads);
                                            }
                                        };
                                        for (double factor : {0., 0.25, 0.50, 0.75, 1.}) {
                                            if (m_object->print()->canceled()) throw CanceledException();
                                            const auto inset = offset_ex(upper_bead, -scale_(half + factor * max_inset), jtRound);
                                            evaluate(diff_pl(to_polylines(inset), avoid_all));
                                        }
                                        for (int pass = 0; pass < 3 && !trial.empty() && best_gap > resolution && !best_missing.empty(); ++pass) {
                                            const double before = best_gap;
                                            const auto base = trial;
                                            const auto missing = best_missing;
                                            const auto local = union_ex(offset(missing, scale_(radius + resolution), jtRound,
                                                scale_(resolution), etOpenRound));
                                            const auto protected_axes = union_ex(avoid_all,
                                                offset_ex(trial_bead, scale_(radius + resolution), jtRound));
                                            const auto try_patch = [&](const Polylines &axes) {
                                                auto patches = diff_pl(intersection_pl(axes, local), protected_axes);
                                                for (auto &pl : patches) {
                                                    if (m_object->print()->canceled()) throw CanceledException();
                                                    if (pl.length() < scale_(0.5 * radius)) continue;
                                                    auto combined = base;
                                                    combined.emplace_back(std::move(pl));
                                                    evaluate(std::move(combined));
                                                }
                                            };
                                            try_patch(missing);
                                            for (double shift : {0.5, 1., 2., 4.})
                                                try_patch(to_polylines(offset_ex(protected_axes, scale_(shift * resolution), jtRound)));
                                            for (const auto &gap : missing) {
                                                if (gap.points.size() < 2) continue;
                                                const Point center = get_extents(gap.points).center();
                                                const coord_t reach = scale_(2. * radius);
                                                for (const Point &step : {Point(reach, 0), Point(0, reach),
                                                         Point(reach, reach), Point(reach, -reach)}) {
                                                    Polyline axis;
                                                    axis.points = {center - step, center + step};
                                                    try_patch(Polylines{std::move(axis)});
                                                }
                                            }
                                            if (before - best_gap <= EPSILON) break;
                                        }
                                        ionian_trace("[IONIAN] ordinary glue transition trial z=" + std::to_string(next_z) +
                                            " upper_unbacked_mm=" + std::to_string(best_gap) +
                                            " overlap_retained_mm2=" + std::to_string(best_overlap) +
                                            " interface_paths=" + std::to_string(replaceable.size()));
                                        if (trial.empty() || best_gap > resolution || best_overlap > EPSILON) break;
                                        upper_paths = std::move(trial);
                                        upper_bead = std::move(trial_bead);
                                        next_z = slab->bottom_z();
                                    }
                                    ionian_trace("[IONIAN] native ordinary glue cap clears model and covers coating; "
                                        "lower_unbacked_centerline_mm=" + std::to_string(best_unbacked));
                                } else {
                                    ionian_trace("[IONIAN] native ordinary glue cap: no model-cleared full-coverage candidate");
                                }
                                const auto report = [&](const std::string &kind, const Polylines &lines) {
                                    const auto bead = offset(lines, scale_(0.5 * width), jtRound,
                                        scale_(std::max(0.001, m_print_config->resolution.value)), etOpenRound);
                                    const auto unsupported = diff_ex(bead, material);
                                    double centerline_mm = 0.;
                                    for (const auto &line : diff_pl(lines, material))
                                        centerline_mm += unscale_(line.length());
                                    ionian_trace("[IONIAN] ordinary glue backing " + kind +
                                        " z=" + std::to_string(dst.print_z) +
                                        " outside_outline_mm2=" + std::to_string(area(diff_ex(unsupported, outline)) / sqr(scale_(1.))) +
                                        " inside_outline_mm2=" + std::to_string(area(intersection_ex(unsupported, outline)) / sqr(scale_(1.))) +
                                        " unsupported_centerline_mm=" + std::to_string(centerline_mm));
                                };
                                report("raster", job.glue_paths);
                                for (size_t ring = 0; ring < job.glue_ring_paths.size(); ++ring)
                                    report("ring-" + std::to_string(ring + 1), Polylines{job.glue_ring_paths[ring]});
                            }
                            continue;
                        }
                        if (!intersection_ex(applied, job.balcony_polygons).empty()) {
                            ionian_trace("[IONIAN] ordinary glue reuse rejected: coating reaches balcony");
                            continue;
                        }
                        dst.glue_jobs.push_back(std::move(job));
                        assigned = true;

                        ionian_trace("[IONIAN] ordinary glue shares an existing column balcony at z=" + std::to_string(dst.print_z));
                        break;
                    }
                    if (!assigned) uncovered.push_back(component);
                }
                layer->pending_regional_glue = std::move(uncovered);
            }
            append(dst.pending_regional_glue, std::move(layer->pending_regional_glue));
            append(dst.ionian_true_contacts, std::move(layer->ionian_true_contacts));
            dst.support_fills.append(std::move(layer->support_fills.entities));
            append(dst.support_islands, layer->support_islands);
            dst.support_islands = union_ex(dst.support_islands);
        }
    }
    for (size_t i = 0; i < live.size(); ++i) {
        live[i]->set_id(i);
        live[i]->lower_layer = i == 0 ? nullptr : live[i - 1];
        live[i]->upper_layer = i + 1 == live.size() ? nullptr : live[i + 1];
    }
    ionian_trace("[IONIAN] native normal fallback merged layers=" + std::to_string(fallback.size()));
    return true;
}

// Walk real laid beads downward from model contacts. A role named
// "interface" is not sufficient: wipe platforms are not contact roots.
void IonianSupport::prune_unbacked_footing()
{
    if (std::none_of(m_footing_paths.begin(), m_footing_paths.end(),
            [](const auto &groups) { return groups.size() > 1; }))
        return;
    const auto started = std::chrono::steady_clock::now();
    auto &layers = m_object->support_layers();
    if (std::none_of(layers.begin(), layers.end(),
            [](const SupportLayer *layer) { return !layer->ionian_true_contacts.empty(); }))
        return; // No reliable contact provenance: do not remove printable material.
    struct Band { double bottom; ExPolygons material; };
    struct Slice {
        ExPolygons components;
        std::vector<BoundingBox> bounds;
        std::vector<unsigned char> reachable;
        std::vector<Band> bands;
    };
    std::vector<std::optional<Slice>> cache(layers.size());
    const auto slab = [&](size_t i) -> Slice& {
        if (cache[i]) return *cache[i];
        Slice &out = cache[i].emplace();
        const auto &layer = *layers[i];
        std::map<double, Polygons> grouped;
        const auto add = [&](const ExtrusionPath &path) {
            if (path.height <= 0. || path.width <= 0.) return;
            append(grouped[layer.print_z - double(path.height)], path.polygons_covered_by_width());
        };
        const auto flat = layer.support_fills.flatten();
        for (const auto *entity : flat.entities) {
            if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) add(*path);
            else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                for (const auto &path : loop->paths) add(path);
            else if (const auto *multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                for (const auto &path : multi->paths) add(path);
        }
        if (grouped.size() == 1) {
            // The band footprint and its combined XY components are identical.
            out.bands.push_back({grouped.begin()->first, {}});
            out.components = union_ex(grouped.begin()->second);
        } else if (!grouped.empty()) {
            Polygons combined;
            for (auto &[bottom, paths] : grouped) {
                out.bands.push_back({bottom, union_ex(paths)});
                append(combined, to_polygons(out.bands.back().material));
            }
            out.components = union_ex(combined);
        }
        out.reachable.resize(out.components.size(), 0);
        for (const auto &poly : out.components) out.bounds.push_back(get_extents(poly));
        return out;
    };
    const auto mark = [&](Slice &dst, const ExPolygons &from) {
        if (from.empty()) return;
        const auto bounds = get_extents(from);
        for (size_t k = 0; k < dst.components.size(); ++k)
            if (!dst.reachable[k] && bounds.overlap(dst.bounds[k]) &&
                area(intersection_ex(ExPolygons{dst.components[k]}, from)) > 0.)
                dst.reachable[k] = 1;
    };
    // Floating-point rounding of path heights must not sever adjacent layers.
    // Do not use the (much larger) model XY separation as a Z tolerance.
    constexpr double z_tol = 0.001;
    const double footing_top = m_ts_data->layer_heights[m_footing_paths.size() - 1].print_z;
    for (size_t i = layers.size(); i-- > 0;) {
        if (m_object->print()->canceled()) return;
        if (!cache[i] && layers[i]->ionian_true_contacts.empty()) continue;
        auto &here = slab(i);
        if (!layers[i]->ionian_true_contacts.empty())
            mark(here, union_ex(layers[i]->ionian_true_contacts));
        for (size_t j = 0; j < here.components.size(); ++j) {
            if (!here.reachable[j]) continue;
            const ExPolygons component{here.components[j]};
            for (const auto &band : here.bands) {
                auto begin = std::lower_bound(layers.begin(), layers.begin() + i, band.bottom - z_tol,
                    [](const SupportLayer *layer, double z) { return layer->print_z < z; });
                if (begin == layers.begin() + i) continue;
                const ExPolygons bearing = here.bands.size() == 1 ? component : intersection_ex(component, band.material);
                if (bearing.empty()) continue;
                for (auto pos = begin; pos != layers.begin() + i; ++pos)
                    mark(slab(size_t(pos - layers.begin())), bearing);
            }
        }
        // Later work only visits lower Z, except for the final footing edits.
        if (layers[i]->print_z > footing_top + EPSILON) cache[i].reset();
    }
    size_t removed = 0;
    for (size_t foot = 0; foot < m_footing_paths.size(); ++foot) {
        const double z = m_ts_data->layer_heights[foot].print_z;
        auto pos = std::lower_bound(layers.begin(), layers.end(), z - EPSILON,
            [](const SupportLayer *layer, double value) { return layer->print_z < value; });
        if (pos == layers.end() || std::abs((*pos)->print_z - z) > EPSILON) continue;
        auto &layer = **pos;
        auto &slice = slab(size_t(pos - layers.begin()));
        ExPolygons live;
        for (size_t j = 0; j < slice.components.size(); ++j)
            if (slice.reachable[j]) live.push_back(slice.components[j]);
        auto &entities = layer.support_fills.entities;
        ExPolygons dropped;
        for (const auto &group : m_footing_paths[foot]) {
            auto entity = std::find(entities.begin(), entities.end(), group.entity);
            if (entity == entities.end()) continue;
            const auto beads = (*entity)->polygons_covered_by_width();
            if (area(intersection_ex(live, beads)) > 0.) continue;
            dropped.push_back(group.outline);
            delete *entity;
            entities.erase(entity);
            ++removed;
        }
        if (dropped.empty()) continue;
        // Preserve any remaining native or interface beads in the trimmed
        // region, but do not leave the removed outline available to brim/travel.
        const auto orphan = diff_ex(union_ex(dropped), layer.support_fills.polygons_covered_by_width());
        layer.lslices = diff_ex(layer.lslices, orphan);
        layer.support_islands = diff_ex(layer.support_islands, orphan);
        layer.base_areas = diff_ex(layer.base_areas, orphan);
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    ionian_trace("[IONIAN] footing unreachable extrusion groups removed=" + std::to_string(removed) +
        " reachability_us=" + std::to_string(elapsed));
}

void IonianSupport::plan_column_axes(const ExPolygons &ordinary_paths)
{
    m_column_axis.clear();
    m_column_axis_foot.clear();
    BeltFloorContext trunk_belt;
    const bool experimental_trunk = ionian_straight_trunk_enabled() && m_raft_layers == 0 &&
        !trunk_belt.init(m_slicing_params, *m_print_config);
    m_manual_columns.clear();
    m_column_plate.clear();
    m_column_plate_poly.clear();
    m_column_span_poly.clear();
    m_column_contact_poly.clear();
    m_column_contact_sources.clear();
    m_column_skip.clear();
    m_shared_platforms.clear();
    m_normal_fallback_contacts.clear();
    if (m_ts_data->layer_heights.empty())
        return;

    const PrintObjectConfig &config = m_object->config();
    const double unsupported_span = config.max_bridge_length.value > 0. ? config.max_bridge_length.value : 30.;
    // Budget half a clear span per capital, from its rim (not from its axis).
    const double cap = 0.5 * unsupported_span;

    // 每个链只算一次，先按高度从高到低排：高处的悬垂先占位置（低处的柱子要穿过它）。
    std::vector<const SupportNode*> tops;
    for (const std::vector<SupportNode*> &layer_nodes : contact_nodes)
        for (const SupportNode *node : layer_nodes) {
            if (node == nullptr)
                continue;
            const SupportNode *top = ionian_column_top(*node);
            if (m_column_axis.emplace(top, top->position).second)
                tops.push_back(top);
        }
    std::sort(tops.begin(), tops.end(), [](const SupportNode *a, const SupportNode *b) {
        if (a->print_z != b->print_z) return a->print_z > b->print_z;
        if (a->position.x() != b->position.x()) return a->position.x() < b->position.x();
        return a->position.y() < b->position.y();
    });

    // The solid head may expand by at most 1 mm per 1 mm of rise.
    const double head_slope = IONIAN_HEAD_RUN_PER_RISE;
    // 顶板/兜底用的圆形多边形（96 边形足够）。
    auto circle_poly = [](const Point &c, coordf_t r_mm) {
        constexpr size_t seg = 96;
        const double     rs  = scale_(r_mm);
        Polygon          p;
        p.points.reserve(seg);
        for (size_t i = 0; i < seg; ++i) {
            const double a = TAU * double(i) / double(seg);
            p.points.emplace_back(c.x() + coord_t(std::llround(std::cos(a) * rs)),
                                  c.y() + coord_t(std::llround(std::sin(a) * rs)));
        }
        return p;
    };
    auto reach = [](const ExPolygons &region, const Point &axis) {
        double dist = 0.;
        for (const ExPolygon &poly : region)
            for (const Point &pt : poly.contour.points)
                dist = std::max(dist, unscale_((pt - axis).cast<double>().norm()));
        return dist;
    };
    const double plate_thk_mm = std::max<double>(0., config.ionian_plate_thickness.value);
    std::vector<ExPolygons> regions;
    regions.reserve(tops.size());
    const double support_expansion = scale_(config.support_expansion.value);
    for (const SupportNode *top : tops) {
        auto contact = offset_ex(ExPolygons{top->overhang}, scale_(m_ts_data->m_xy_distance));
        if (support_expansion != 0.)
            contact = offset_ex(contact, support_expansion);
        regions.emplace_back(std::move(contact));
    }
    struct ReservedColumn {
        Point axis;
        double shaft_radius, capital_radius, plate_z, axis_sweep;
    };
    // Reservations are shared across contact groups: all these shafts start
    // at the bed, even when their contact islands terminate at different Zs.
    std::vector<ReservedColumn> reserved_columns;
    const double column_gap = support_material_flow(m_object, config.layer_height.value).width();
    std::vector<ExPolygons> contacts;
    contacts.reserve(tops.size());
    for (const auto *top : tops) contacts.push_back({top->overhang});
    const Transform3d model_to_slice = m_object->trafo_sliced();
    const Transform3d slice_to_model = model_to_slice.inverse();
    const Layer* first_layer = m_object->get_layer(0);
    const double slice_to_print_z = first_layer->bottom_z() + 0.5 * first_layer->height - first_layer->slice_z;
    // Build the index lazily; reuse it across all manual and automatic candidates.
    indexed_triangle_set ray_mesh;
    std::optional<AABBTreeIndirect::Tree3f> ray_tree;
    auto axis_clear_to_bed = [&](const Point &xy, double print_z) {
        constexpr double surface_epsilon = 1e-4; // mm, independent of XY clearance.
        if (print_z <= 2. * surface_epsilon)
            return false;
        if (!ray_tree) {
            ray_mesh = m_object->model_object()->raw_indexed_triangle_set();
            ray_tree.emplace(AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(ray_mesh.vertices, ray_mesh.indices));
        }
        if (ray_mesh.indices.empty())
            return false;
        const Vec3d origin = slice_to_model * Vec3d(unscale_(xy.x()), unscale_(xy.y()),
            print_z - slice_to_print_z - surface_epsilon);
        const Vec3d to_bed = slice_to_model.linear() * Vec3d(0., 0., surface_epsilon - print_z);
        const double length = to_bed.norm();
        if (!origin.allFinite() || !std::isfinite(length) || length <= 0.)
            return false;
        const Vec3d direction = to_bed / length;
        igl::Hit<float> hit;
        return !AABBTreeIndirect::intersect_ray_first_hit(
            ray_mesh.vertices, ray_mesh.indices, *ray_tree, origin, direction, hit) || hit.t >= length;
    };
    struct ManualAxis { Point xy; double z; bool clear_to_bed; };
    std::vector<ManualAxis> manual_axes;
    if (m_object->instances().size() == 1) {
        const auto* instance = m_object->instances().front().model_instance;
        for (const Vec3d& local_point : instance->ionian_column_points) {
            const Vec3d point = model_to_slice * local_point;
            const double max_coordinate = SCALING_FACTOR * (std::numeric_limits<coord_t>::max() / 4);
            if (!point.allFinite() || point.cwiseAbs().maxCoeff() >= max_coordinate)
                continue;
            const Point xy = Point::new_scale(point.x(), point.y());
            const double print_z = point.z() + slice_to_print_z;
            manual_axes.push_back({xy, print_z, axis_clear_to_bed(xy, print_z)});
        }
    }
    if (!manual_axes.empty())
        ionian_trace("[IONIAN] manual axes loaded=" + std::to_string(manual_axes.size()));
    std::vector<bool> grouped(tops.size(), false);
    for (size_t seed = 0; seed < tops.size(); ++seed) {
        if (grouped[seed] || regions[seed].empty() || tops[seed]->is_sharp_tail)
            continue;
        std::vector<size_t> group{seed};
        grouped[seed] = true;
        ExPolygons target;
        for (size_t q = 0; q < group.size(); ++q) {
            const size_t member = group[q];
            append(target, regions[member]);
            for (size_t j = seed + 1; j < tops.size(); ++j) {
                if (tops[j]->print_z < tops[seed]->print_z - 1e-4)
                    break;
                if (grouped[j] || tops[j]->is_sharp_tail || regions[j].empty() ||
                    intersection_ex(contacts[member], contacts[j]).empty())
                    continue;
                if (experimental_trunk) {
                    // Avoid transitive contact chains: a distant source cannot
                    // join the same enclosure via an intermediate source.
                    const double max_gap = scale_(3. * column_gap);
                    const double max_span = scale_(2. * cap);
                    BoundingBox bounds = get_extents(contacts[j]);
                    bool close_to_all = true;
                    for (const size_t other : group) {
                        if (intersection_ex(offset_ex(contacts[other], max_gap, jtRound), contacts[j]).empty()) {
                            close_to_all = false;
                            break;
                        }
                        bounds.merge(get_extents(contacts[other]));
                    }
                    if (!close_to_all || bounds.size().cast<double>().norm() > max_span) {
                        ionian_trace("[IONIAN] enclosure contact kept separate: gap or span");
                        continue;
                    }
                }
                grouped[j] = true;
                group.push_back(j);
            }
        }
        target = union_ex(target);
        ExPolygons true_contact;
        for (const size_t member : group)
            true_contact.emplace_back(tops[member]->overhang);
        true_contact = union_ex(true_contact);
        ExPolygons remaining = target;
        const SupportNode *first = tops[seed];
        const double r_col = ionian_column_radius(*first);
        const double head_height = ionian_capital_height(r_col);
        const double z_plate = double(first->print_z) - plate_thk_mm;
        size_t top_idx = 0;
        while (top_idx < m_ts_data->layer_heights.size() &&
               m_ts_data->layer_heights[top_idx].print_z < first->print_z - 1e-4)
            ++top_idx;
        struct ShaftObstacle {
            const ExPolygons *outline;
            BoundingBox bounds;
            bool contains(const Point &point) const {
                return bounds.contains(point) && is_inside_ex(*outline, point);
            }
        };
        std::vector<ShaftObstacle> shaft_collision;
        std::vector<const ExPolygons*> head_collision;
        const auto add_obstacle = [&](const ExPolygons &outline) {
            if (!outline.empty()) shaft_collision.push_back({&outline, get_extents(outline)});
        };
        shaft_collision.reserve(top_idx);
        head_collision.reserve(top_idx);
        for (size_t l = 0; l < top_idx; ++l) {
            const auto layer = m_ts_data->layer_heights[l].obj_layer_nr;
            add_obstacle(get_collision(r_col, layer));
            head_collision.push_back(&get_collision(0., layer));
        }
        const auto ordinary_collision = ordinary_paths.empty() ? ExPolygons{} :
            offset_ex(ordinary_paths, scale_(r_col + 0.05), jtRound);
        add_obstacle(ordinary_collision);
        auto push_out = [&](Point axis) {
            for (int pass = 0; pass < 3; ++pass)
                for (const auto &collision : shaft_collision) {
                    if (!collision.contains(axis))
                        continue;
                    const Point closest = find_closest_ex(axis, *collision.outline);
                    const Vec2d delta = (closest - axis).cast<double>();
                    const double len = delta.norm();
                    if (len >= EPSILON)
                        axis = closest + Point(coord_t(std::llround(delta.x() * scale_(0.05) / len)),
                                               coord_t(std::llround(delta.y() * scale_(0.05) / len)));
                }
            return axis;
        };
        const double area_tol = sqr(scale_(0.05));
        const double capital_radius = r_col + std::min(0.28 * r_col,
            0.8 * std::clamp(z_plate, 0., head_height) * head_slope);
        // Search the original contact group once. Optional spread and residuals
        // are not new column sites; unmet real contact belongs to Normal.
        const auto select_column = [&] {
            if (m_object->print()->canceled()) throw CanceledException();
            const SupportNode *rep = first;
            const BoundingBox bounds = get_extents(remaining);
            Point best_axis = rep->position;
            Point best_foot = best_axis;
            ExPolygons best_plate, best_covered;
            double best_area = 0., best_extension = std::numeric_limits<double>::infinity(), best_radius = r_col;
            double best_center_distance = std::numeric_limits<double>::infinity();
            const double remaining_area = area(remaining);
            const ExPolygons true_remaining = intersection_ex(remaining, true_contact);
            if (area(true_remaining) <= area_tol)
                return;
            double best_contact_area = 0.;
            const Point center = bounds.center();
            const bool long_x = bounds.size().x() >= bounds.size().y();
            double best_long_offset = std::numeric_limits<double>::infinity();
            std::unordered_set<Point, PointHash> evaluated_axes;
            auto evaluate = [&](const Point &axis, bool manual = false) {
                const auto reject_manual = [&](const char *reason) {
                    if (manual)
                        ionian_trace(std::string("[IONIAN] manual site rejected reason=") + reason +
                            " x=" + std::to_string(unscale_(axis.x())) + " y=" + std::to_string(unscale_(axis.y())));
                };
                if (std::any_of(reserved_columns.begin(), reserved_columns.end(), [&](const ReservedColumn &previous) {
                        const double clearance = std::abs(previous.plate_z - z_plate) <= std::max(head_height, ionian_capital_height(previous.shaft_radius)) ?
                            previous.capital_radius + capital_radius :
                            previous.plate_z > z_plate ? previous.shaft_radius + capital_radius :
                                previous.capital_radius + r_col;
                        return (axis - previous.axis).cast<double>().squaredNorm() <
                            sqr(scale_(clearance + column_gap + previous.axis_sweep));
                    })) {
                    reject_manual("reserved_column");
                    return;
                }
                const double long_offset = std::abs(double(long_x ? axis.x() - center.x() : axis.y() - center.y()));
                const bool best_full = best_area >= remaining_area - area_tol;
                if ((best_full && long_offset > best_long_offset) || !evaluated_axes.insert(axis).second)
                    return;
                Point foot = axis;
                const bool vertical_clear = manual || (axis_clear_to_bed(axis, z_plate) &&
                    std::none_of(shaft_collision.begin(), shaft_collision.end(),
                        [&](const ShaftObstacle &obstacle) { return obstacle.contains(axis); }));
                if (!vertical_clear) {
                    if (!experimental_trunk || z_plate <= head_height)
                        return;
                    const double h = first->print_z;
                    const double max_shift = std::min(10., h * 0.35);
                    bool found = false;
                    for (int ring = 1; ring <= 4 && !found; ++ring) {
                        if (m_object->print()->canceled()) throw CanceledException();
                        const double shift_mm = max_shift * ring / 4.;
                        if (std::any_of(reserved_columns.begin(), reserved_columns.end(), [&](const ReservedColumn &previous) {
                            return unscale_((axis - previous.axis).cast<double>().norm()) <
                                previous.capital_radius + previous.axis_sweep + capital_radius + shift_mm + column_gap;
                        })) continue;
                        const auto &layers = m_object->layers();
                        for (int spoke = 0; spoke < 16 && !found; ++spoke) {
                            const double angle = TAU * spoke / 16.;
                            const Point candidate = axis + Point::new_scale(shift_mm * std::cos(angle), shift_mm * std::sin(angle));
                            const ExPolygons swept{ExPolygon(Geometry::convex_hull(ExPolygons{
                                ExPolygon(circle_poly(candidate, r_col + 0.05)),
                                ExPolygon(circle_poly(axis, r_col + 0.05))}))};
                            if (!diff_ex(swept, ExPolygons{m_machine_border}).empty() ||
                                (!ordinary_paths.empty() && !intersection_ex(swept, ordinary_paths).empty()))
                                continue;
                            bool clear = true;
                            for (size_t l = 0; l < layers.size(); ++l) {
                                const double low = std::max(0., double(layers[l]->print_z - layers[l]->height));
                                const double high = std::min(h, double(layers[l]->print_z));
                                if (low >= h) break;
                                if (high <= low) continue;
                                const double t = 1. - 0.5 * (low + high) / h;
                                const Vec2d d = (candidate - axis).cast<double>() * t;
                                const Point sample = axis + Point(coord_t(std::llround(d.x())), coord_t(std::llround(d.y())));
                                const auto &obstacles = get_collision(r_col + shift_mm * (high-low) / (2*h) + 0.05, l);
                                if (is_inside_ex(obstacles, sample) ||
                                    (!ordinary_collision.empty() && is_inside_ex(ordinary_collision, sample))) {
                                    clear = false;
                                    break;
                                }
                            }
                            if (clear) { foot = candidate; found = true; }
                        }
                    }
                    if (!found) return;
                }
                const ExPolygons shaft{ExPolygon(manual ? ionian_fluted_polygon(axis, r_col,
                    ionian_shaft_flute_count(config.ionian_flute_count.value, first->print_z), config.ionian_flute_depth.value) : circle_poly(axis, r_col))};
                const double rise = std::clamp(z_plate, 0., head_height);
                // The capital has its own fixed proportions; model reach belongs to Lightning.
                // A short capsule, elongated along the contact's main axis, forms the abacus.
                const double wing = std::min(0.28 * r_col, 0.8 * rise * head_slope);
                const coord_t shift_scaled = coord_t(std::llround(scale_(wing)));
                const Point shift = long_x ? Point(shift_scaled, coord_t(0)) : Point(coord_t(0), shift_scaled);
                const double radius = r_col + wing;
                auto usable_head = [&](const ExPolygons &head) {
                    ExPolygons previous = shaft;
                    const ExPolygons *last_shaft_collision = nullptr;
                    const BoundingBox shaft_bounds = get_extents(shaft);
                    for (size_t l = 0; l < top_idx; ++l) {
                        const double dz = z_plate - double(m_ts_data->layer_heights[l].print_z);
                        const bool in_shaft = dz >= head_height;
                        const auto *collision = head_collision[l];
                        if (foot == axis && in_shaft && (!manual || collision == last_shaft_collision))
                            continue;
                        if (in_shaft) last_shaft_collision = collision;
                        const Vec2d d = (foot - axis).cast<double>() * (1. - double(m_ts_data->layer_heights[l].print_z) / first->print_z);
                        const Point shift_at_z(coord_t(std::llround(d.x())), coord_t(std::llround(d.y())));
                        ExPolygons shifted = shaft;
                        if (foot != axis) for (auto &poly : shifted) poly.translate(shift_at_z);
                        const Point section_axis = axis + shift_at_z;
                        ExPolygons section = in_shaft ? shifted : ionian_capital_section(head, dz, shifted, r_col);
                        if (foot != axis && (!diff_ex(section, ExPolygons{m_machine_border}).empty() ||
                            !intersection_ex(section, *collision).empty())) return false;
                        if (foot != axis || !in_shaft || (!collision->empty() && shaft_bounds.overlap(get_extents(*collision))))
                            section = diff_ex(section, *collision);
                        if (section.empty()) {
                            reject_manual("capital_fully_clipped");
                            return false;
                        }
                        keep_ionian_axis_component(section, section_axis, manual);
                        if (section.empty()) {
                            reject_manual("capital_axis_removed_by_xy_clearance");
                            return false;
                        }
                        if ((foot == axis || l != 0) && intersection_ex(section, previous).empty()) {
                            reject_manual("capital_disconnected");
                            return false;
                        }
                        previous = std::move(section);
                    }
                    return true;
                };
                const ExPolygons abacus_ends{ ExPolygon(circle_poly(axis - shift, r_col)),
                                             ExPolygon(circle_poly(axis + shift, r_col)) };
                const ExPolygons plate{ ExPolygon(Geometry::convex_hull(abacus_ends)) };
                const size_t head_idx = std::min(top_idx, m_ts_data->layer_heights.size() - 1);
                const ExPolygons clear_plate = diff_ex(plate,
                    get_collision(0., m_ts_data->layer_heights[head_idx].obj_layer_nr));
                if (clear_plate.empty()) {
                    reject_manual("plate_fully_clipped");
                    return;
                }
                ExPolygons covered = intersection_ex(remaining,
                    cap >= 1. ? offset_ex(clear_plate, scale_(cap), jtRound) : clear_plate);
                covered.erase(std::remove_if(covered.begin(), covered.end(), [&](const ExPolygon &piece) {
                    return intersection_ex(offset_ex(ExPolygons{piece}, scale_(0.05)), clear_plate).empty();
                }), covered.end());
                const double covered_area = area(covered);
                const double extension = std::max(0., reach(covered, axis) - radius);
                const double center_distance = (axis - center).cast<double>().squaredNorm();
                const bool full = covered_area >= remaining_area - area_tol;
                const bool better_tie = long_offset < best_long_offset || (long_offset == best_long_offset &&
                    (extension < best_extension - 1e-6 ||
                    (std::abs(extension - best_extension) <= 1e-6 && center_distance < best_center_distance)));
                const double contact_area = true_remaining.empty() ? 0. : area(intersection_ex(covered, true_remaining));
                const bool better_coverage = full != best_full ? full :
                    full ? better_tie : covered_area > best_area + area_tol ||
                    (std::abs(covered_area - best_area) <= area_tol && better_tie);
                if (covered_area <= area_tol || contact_area <= area_tol ||
                    contact_area < best_contact_area - area_tol ||
                    (contact_area <= best_contact_area + area_tol && !better_coverage)) {
                    reject_manual(contact_area <= area_tol ? "no_connected_real_contact" : "better_candidate");
                    return;
                }
                if (!usable_head(plate))
                    return;
                best_axis = axis;
                best_foot = foot;
                best_plate = std::move(plate);
                best_covered = std::move(covered);
                best_area = covered_area;
                best_contact_area = contact_area;
                best_extension = extension;
                best_center_distance = center_distance;
                best_long_offset = long_offset;
                best_radius = radius;
            };
            // Try every exact manual position before looking for replacements.
            bool manual_requested = false;
            std::vector<Point> blocked_manual_axes;
            const double contact_z_tolerance = config.layer_height.value + EPSILON;
            for (const ManualAxis& manual : manual_axes) {
                const double dz = manual.z - first->print_z;
                const bool in_contact = is_inside_ex(true_contact, manual.xy);
                if (std::abs(dz) <= contact_z_tolerance && in_contact) {
                    manual_requested = true;
                    if (manual.clear_to_bed)
                        evaluate(manual.xy, true);
                    else
                        blocked_manual_axes.push_back(manual.xy);
                }
                ionian_trace("[IONIAN] manual candidate x=" + std::to_string(unscale_(manual.xy.x())) +
                    " y=" + std::to_string(unscale_(manual.xy.y())) + " dz=" + std::to_string(dz) +
                    " contact=" + std::to_string(in_contact) + " ray_clear=" +
                    std::to_string(manual.clear_to_bed) + " viable=" +
                    std::to_string(best_area > area_tol && best_axis == manual.xy));
            }
            // Do not create a provisional column. Probe a bounded neighborhood
            // in increasing distance and commit only a viable alternative.
            constexpr int nearby_rings = 8;
            constexpr int nearby_spokes = 16;
            const double nearby_limit = std::min(5., r_col + m_ts_data->m_xy_distance);
            for (int ring = 1; !blocked_manual_axes.empty() && best_area <= area_tol && ring <= nearby_rings; ++ring) {
                const double distance = scale_(nearby_limit * ring / nearby_rings);
                for (const Point &click : blocked_manual_axes) {
                    for (int spoke = 0; spoke < nearby_spokes; ++spoke) {
                        const double angle = TAU * spoke / nearby_spokes;
                        const Point candidate = click + Point(coord_t(std::llround(distance * std::cos(angle))),
                            coord_t(std::llround(distance * std::sin(angle))));
                        if (axis_clear_to_bed(candidate, z_plate))
                            evaluate(candidate, true);
                        if (best_area > area_tol) {
                            ionian_trace("[IONIAN] found nearby manual site distance_mm=" +
                                std::to_string(unscale_((best_axis - click).cast<double>().norm())));
                            break;
                        }
                    }
                    if (best_area > area_tol)
                        break;
                }
            }
            const bool manual_selected = best_area > area_tol;
            if (manual_requested && !manual_selected)
                return;
            if (!manual_selected) {
                evaluate(center);
                evaluate(push_out(center));
                const double cross_half = unscale_(double(long_x ? bounds.size().y() : bounds.size().x())) * .5;
                const int cross_samples = std::min(48, int(std::ceil((cross_half + 1.28 * r_col + m_ts_data->m_xy_distance) / .25)));
                for (int i = 1; i <= cross_samples; ++i) {
                    const coord_t d = scale_(i * .25);
                    const Point step = long_x ? Point(0, d) : Point(d, 0);
                    evaluate(center + step);
                    evaluate(center - step);
                }
                for (size_t member : group) {
                    evaluate(tops[member]->position);
                    evaluate(push_out(tops[member]->position));
                }
                const Point extent = bounds.max - bounds.min;
                const int nx = extent.x() >= extent.y() ? 12 : 6;
                const int ny = extent.x() >= extent.y() ? 6 : 12;
                for (int x = 0; x <= nx; ++x)
                    for (int y = 0; y <= ny; ++y)
                    {
                        const Point sample = bounds.min + Point(extent.x() * x / nx, extent.y() * y / ny);
                        evaluate(sample);
                        const Point clear = push_out(sample);
                        if (clear != sample)
                            evaluate(clear);
                    }
                if (!ordinary_collision.empty() && best_area < remaining_area - area_tol) {
                    // The ordinary paths can cover the entire contact bounding box
                    // in projection. Probe outside it, but keep every candidate
                    // subject to the same capital-to-contact reach and clearance.
                    const double search = cap + r_col;
                    constexpr int rings = 8;
                    constexpr int spokes = 32;
                    for (int ring = 1; ring <= rings && best_area < remaining_area - area_tol; ++ring) {
                        if (m_object->print()->canceled()) throw CanceledException();
                        const double radius = scale_(search * ring / rings);
                        for (int spoke = 0; spoke < spokes; ++spoke) {
                            const double angle = TAU * spoke / spokes;
                            const Point sample = center + Point(coord_t(std::llround(radius * std::cos(angle))),
                                                               coord_t(std::llround(radius * std::sin(angle))));
                            evaluate(sample);
                            const Point clear = push_out(sample);
                            if (clear != sample) evaluate(clear);
                        }
                    }
                }
                if (best_area <= area_tol)
                    return;
                const Point coarse = best_axis;
                for (int x = -2; x <= 2; ++x)
                    for (int y = -2; y <= 2; ++y)
                        evaluate(coarse + Point(extent.x() * x / (4 * nx), extent.y() * y / (4 * ny)));
                if (!ordinary_collision.empty() && !true_remaining.empty()) {
                    const double real_demand = area(true_remaining);
                    // Coarse samples miss narrow legal positions along the Normal
                    // keepout boundary. Spend extra probes only for uncovered real
                    // contact and use the same clearance and board-reach checks.
                    for (int pass = 1; pass <= 2 && best_contact_area < real_demand - area_tol; ++pass) {
                        if (m_object->print()->canceled()) throw CanceledException();
                        const Point seed_axis = best_axis;
                        const coord_t step = scale_(0.5 / pass);
                        for (int x = -2; x <= 2; ++x)
                            for (int y = -2; y <= 2; ++y) {
                                const Point sample = seed_axis + Point(x * step, y * step);
                                evaluate(sample);
                                evaluate(push_out(sample));
                            }
                    }
                }
            }
            const ExPolygons next_remaining = diff_ex(remaining, best_covered);
            if (remaining_area - area(next_remaining) <= area_tol)
                return;
            const double sweep = unscale_((best_foot - best_axis).cast<double>().norm());
            reserved_columns.push_back({best_axis, r_col, best_radius, z_plate, sweep});
            if (best_foot != best_axis) {
                m_column_axis_foot.emplace(rep, best_foot);
                ionian_trace("[IONIAN] straight trunk sweep_mm=" + std::to_string(sweep));
            }
            m_column_axis[rep] = best_axis;
            if (manual_selected) m_manual_columns.insert(rep);
            m_column_plate[rep] = best_radius;
            m_column_plate_poly[rep] = std::move(best_plate);
            m_column_span_poly[rep] = best_covered;
            m_column_contact_poly[rep] = intersection_ex(best_covered, true_contact);
            auto &sources = m_column_contact_sources[rep];
            for (const size_t member : group) {
                const SupportNode *source = tops[member];
                auto claimed = intersection_ex(best_covered, contacts[member]);
                if (!claimed.empty())
                    sources.emplace_back(source, std::move(claimed));
            }
            remaining = next_remaining;
            ionian_trace(std::string(manual_selected ? "[IONIAN] selected manual axis=" : "[IONIAN] selected axis=") +
                std::to_string(unscale_(best_axis.x())) + "/" +
                std::to_string(unscale_(best_axis.y())) + " cap=" + std::to_string(cap) +
                " covered_mm2=" + std::to_string(best_area / sqr(scale_(1.))) +
                " remaining_mm2=" + std::to_string(area(remaining) / sqr(scale_(1.))));
        };
        select_column();
        // Only a vetted column may emit a shaft. Report uncovered area instead of
        // reviving a legacy position that may begin above the bed.
        for (size_t member : group) {
            const SupportNode *top = tops[member];
            if (!m_column_plate.count(top))
                m_column_skip.insert(top);
        }
        if (area(remaining) > area_tol) {
            // The uncovered target includes its optional XY spread. Hand the
            // native planner the actual unmet demand, not that spread; it
            // applies support_expansion itself after taking ownership.
            // A shared board can group contacts from distinct original model
            // layers that have the same scheduled support Z. Route each unmet
            // source separately, otherwise Normal may intersect it with the
            // wrong slice and silently drop it.
            std::map<int, std::pair<const SupportNode*, ExPolygons>> by_source;
            for (const size_t member : group) {
                const auto *source = tops[member];
                auto &entry = by_source[source->obj_layer_nr];
                entry.first = source;
                entry.second.emplace_back(source->overhang);
            }
            double unmet_area = 0.;
            for (auto &[layer, entry] : by_source) {
                auto unmet = intersection_ex(remaining, union_ex(entry.second));
                if (unmet.empty()) continue;
                unmet_area += area(unmet);
                record_normal_fallback(*entry.first, unmet);
            }
            if (unmet_area > 0.) {
                ionian_trace("[IONIAN] unplanned actual overhang mm2=" + std::to_string(unmet_area / sqr(scale_(1.))));
                m_object->active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
                    "MKPSupport: No validated column covers part of the planned support area. Inspect the unsupported regions before printing.");
            }
        }
    }

}

void IonianSupport::capture_original_branches()
{
    using Sources = std::vector<const SupportNode*>;
    struct Ownership { Sources sources; bool known = true; };
    std::unordered_map<const SupportNode*, Ownership> owners;
    const auto merge = [](Ownership &into, const Ownership &from) {
        into.sources.insert(into.sources.end(), from.sources.begin(), from.sources.end());
        into.known &= from.known;
    };
    const auto normalize = [](Sources &sources) {
        std::sort(sources.begin(), sources.end(), std::less<const SupportNode*>{});
        sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
    };
    const auto capture = [&](const SupportNode *node) {
        if (node == nullptr || owners.count(node)) return;
        Ownership owner;
        const auto inherit = [&](const SupportNode *parent) {
            if (parent != nullptr && parent->print_z > node->print_z + EPSILON) {
                const auto upstream = owners.find(parent);
                if (upstream != owners.end()) { merge(owner, upstream->second); return; }
            }
            owner.known = false;
        };
        if (!node->parents.empty()) for (const auto *parent : node->parents) inherit(parent);
        else if (node->parent != nullptr) inherit(node->parent);
        else if (!node->overhang.empty()) owner.sources.push_back(node);
        else owner.known = false;
        normalize(owner.sources);
        owners.emplace(node, std::move(owner));
    };
    size_t shared = 0, unknown = 0;
    for (size_t layer = contact_nodes.size(); layer-- > 0;) {
        if (m_object->print()->canceled()) throw CanceledException();
        for (const auto *node : contact_nodes[layer]) {
            if (node == nullptr) continue;
            capture(node);
            for (const auto *alias : node->merged_neighbours) capture(alias);
        }
        for (const auto *node : contact_nodes[layer]) {
            if (node == nullptr) continue;
            auto &owner = owners.at(node);
            for (const auto *alias : node->merged_neighbours)
                if (alias != nullptr && alias != node) merge(owner, owners.at(alias));
            normalize(owner.sources);
            shared += owner.sources.size() > 1;
            unknown += !owner.known || owner.sources.empty();
            // get_radius() is Ionian-specific (uniform column radius) and can
            // mutate the original node. Keep the routed branch's own radius.
            const double radius = node->radius > 0. ? node->radius : calc_radius(node->dist_mm_to_top);
            m_original_branch_slices.push_back({node->position, radius, layer,
                owner.sources, owner.known && !owner.sources.empty()});
        }
    }
    ionian_trace("[IONIAN] original tree snapshot slices=" + std::to_string(m_original_branch_slices.size()) +
        " shared=" + std::to_string(shared) + " unknown=" + std::to_string(unknown));
}

void IonianSupport::install_column_chains()
{
    // Tree routing may merge or prune branches far below the contact. A vetted
    // vertical axis must not inherit those holes: build its own bed-to-cap chain
    // on the collision-checked layer grid. Keep non-column (sharp-tail) nodes.
    const auto &heights = m_ts_data->layer_heights;
    for (auto &nodes : contact_nodes)
        nodes.erase(std::remove_if(nodes.begin(), nodes.end(), [&](const SupportNode *n) {
            return n != nullptr && m_column_plate.count(ionian_column_top(*n)) != 0;
        }), nodes.end());
    for (const auto &[top, radius] : m_column_plate) {
        const auto it = std::lower_bound(heights.begin(), heights.end(), top->print_z - EPSILON,
            [](const LayerHeightData &h, double z) { return h.print_z < z; });
        if (it == heights.end() || std::abs(it->print_z - top->print_z) > EPSILON) {
            m_column_skip.insert(top);
            record_column_fallback(*top);
            continue;
        }
        const size_t top_layer = size_t(it - heights.begin());
        if (contact_nodes.size() <= top_layer) contact_nodes.resize(top_layer + 1);
        auto *parent = const_cast<SupportNode*>(top);
        parent->position = m_column_axis.at(top);
        parent->merged_neighbours.clear();
        parent->child = nullptr;
        contact_nodes[top_layer].push_back(parent);
        for (size_t l = top_layer; l-- > 0;) {
            if (m_object->print()->canceled()) throw CanceledException();
            const auto &h = heights[l];
            auto *node = create_node(ionian_column_center_at(*top, h.print_z), parent->distance_to_top + 1, int(h.obj_layer_nr),
                parent->support_roof_layers_below - (parent->distance_to_top >= 0 ? 1 : 0),
                true, parent, h.print_z, h.height, 0., ionian_column_radius(*top));
            contact_nodes[l].push_back(node);
            parent = node;
        }
    }

}


void IonianSupport::plan_shared_platform_wave(const FallbackLayers &ordinary, bool *trim_blocked)
{
    const auto &config = m_object->config();
    const auto &heights = m_ts_data->layer_heights;
    if (heights.size() < 2)
        return;
    const double nozzle = nozzle_diameter_for_filament(*m_print_config, config.support_filament,
                                                        m_object->print()->is_BBL_printer());
    const double nominal_height = config.layer_height.value;
    const auto discard_wipe = [&](const SupportNode *top) {
        const auto balcony = m_column_balcony.find(top);
        if (balcony == m_column_balcony.end())
            return;
        for (auto &jobs : m_glue_plan)
            jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [&](const auto &job) {
                return !job.balcony_polygons.empty() && job.balcony_polygons.front().points == balcony->second.points;
            }), jobs.end());
    };
    std::unordered_map<const SupportNode*, size_t> first_interface;
    for (size_t i = 0; i < std::min(heights.size(), contact_nodes.size()); ++i)
        for (const auto *node : contact_nodes[i])
            if (node != nullptr && !node->is_sharp_tail && node->distance_to_top >= 0 && node->support_roof_layers_below > 0)
                first_interface.try_emplace(ionian_column_top(*node), i);
    std::vector<double> sleeve_probe_z, sleeve_bead_runs, sleeve_reach;
    struct SleeveNeighbor {
        double print_z;
        size_t layer;
        const ExPolygon *region;
        BoundingBox bounds;
    };
    std::vector<SleeveNeighbor> sleeve_neighbors;
    {
        sleeve_probe_z.reserve(heights.size());
        const double resolution = std::max(0.001, double(m_print_config->resolution.value));
        double previous_width = 0.;
        for (const auto &h : heights) {
            const double width = support_material_flow(m_object, h.height).width();
            const double run = 0.45 * std::min(previous_width, width);
            const double dz = sleeve_probe_z.empty() ? 0. : h.print_z - sleeve_probe_z.back();
            sleeve_reach.push_back((sleeve_reach.empty() ? 0. : sleeve_reach.back()) +
                std::max(0., std::min(run, dz * 1.7320508075688772) - resolution));
            sleeve_bead_runs.push_back(run);
            sleeve_probe_z.push_back(h.print_z);
            previous_width = width;
        }
        std::unordered_set<const SupportNode*> claimed_sources;
        for (const auto &entry : m_column_contact_sources)
            for (const auto &claim : entry.second) claimed_sources.insert(claim.first);
        for (const auto &[node, layer] : first_interface)
            if (layer < heights.size() && m_column_skip.count(node) && !node->overhang.empty() &&
                !claimed_sources.count(node))
                sleeve_neighbors.push_back({node->print_z, layer, &node->overhang, get_extents(node->overhang.contour)});
        std::sort(sleeve_neighbors.begin(), sleeve_neighbors.end(),
            [](const auto &a, const auto &b) { return a.print_z < b.print_z; });
    }
    bool rejected = false;
    for (const auto &[top, axis] : m_column_axis) {
        if (m_object->print()->canceled())
            return;
        if (m_column_skip.count(top))
            continue;
        const auto span = m_column_span_poly.find(top);
        const auto head = m_column_plate_poly.find(top);
        const auto balcony = m_column_balcony.find(top);
        if (head == m_column_plate_poly.end() || (span == m_column_span_poly.end() && balcony == m_column_balcony.end()))
            continue;
        const auto contact = std::lower_bound(heights.begin(), heights.end(), top->print_z - EPSILON,
            [](const auto &h, double z) { return h.print_z < z; });
        const bool delegated = m_delegated_balcony_z != nullptr && contact != heights.end() &&
            m_delegated_balcony_z->count(GCodeFormatter::quantize_xyz(
                contact->print_z + m_print_config->z_offset.value, m_print_config->high_precision_gcode.value)) != 0;
        const bool emit_balcony = balcony != m_column_balcony.end() && !delegated;
        // Distinguish a same-Z wipe surface from a support panel; a wipe disk
        // elsewhere on the plate does not prove that this stack was emitted.
        const auto board_identity = [&] {
            return " axis_x=" + std::to_string(unscale_(axis.x())) +
                " axis_y=" + std::to_string(unscale_(axis.y())) +
                " has_span=" + std::to_string(span != m_column_span_poly.end()) +
                " has_balcony=" + std::to_string(emit_balcony);
        };
        const auto reject = [&](const char *reason) {
            rejected = true;
            if (span != m_column_span_poly.end()) {
                record_column_fallback(*top);
                // Relinquish this failed column before creating its shaft or footing.
                m_column_skip.insert(top);
            }
            discard_wipe(top);
            ionian_trace(std::string("[IONIAN] shared platform rejected: ") + reason +
                " contact_z=" + std::to_string(top->print_z) + board_identity());
        };
        if (contact == heights.end() || contact == heights.begin() ||
            std::abs(contact->print_z - top->print_z) > EPSILON) {
            reject("missing contact layer or layer below it");
            continue;
        }
        auto first_finish = contact;
        if (auto it = first_interface.find(top); it != first_interface.end())
            first_finish = heights.begin() + std::min(it->second, size_t(contact - heights.begin()));
        if (first_finish == heights.begin()) {
            reject("no volume below contact interface");
            continue;
        }
        // Read-only probe: only already claimed contacts, never consume nearby
        // Normal demand before an actual sleeve has passed bearing checks.
        if (!sleeve_probe_z.empty()) {
            const auto owned = m_column_contact_sources.find(top);
            std::vector<IonianSleeveTarget> targets;
            std::vector<ExPolygons> target_regions;
            if (owned != m_column_contact_sources.end()) {
                for (const auto &[source, region] : owned->second) {
                    const auto finish = first_interface.find(source);
                    if (finish == first_interface.end() || finish->second >= heights.size())
                        continue;
                    const auto &h = heights[finish->second];
                    double run_bound = 0.;
                    const auto outside = diff_ex(region, head->second);
                    if (!outside.empty()) {
                        // Search radius of the expanded footprint, not distance
                        // from the shaft axis. Test the whole patch, including
                        // edges that can cross a concavity between vertices.
                        const double resolution = std::max(0.001, double(m_print_config->resolution.value));
                        for (const auto &poly : outside)
                            for (const auto &pt : poly.contour.points)
                                run_bound = std::max(run_bound, unscale_((pt - axis).cast<double>().norm()));
                        if (!diff_ex(outside, offset_ex(head->second, scale_(run_bound), jtRound)).empty())
                            run_bound += unscale_(get_extents(head->second).size().cast<double>().norm());
                        double lo = 0.;
                        while (run_bound - lo > resolution) {
                            const double mid = lo + 0.5 * (run_bound - lo);
                            if (diff_ex(outside, offset_ex(head->second, scale_(mid), jtRound)).empty())
                                run_bound = mid;
                            else
                                lo = mid;
                        }
                    }
                    targets.push_back({h.print_z - h.height, run_bound});
                    target_regions.push_back(region);
                }
                // Inspect only lower nearby levels and only inside the capital's
                // footprint. Candidate patches retain their normal support demand.
                const double lookback = ionian_capital_height(ionian_column_radius(*top));
                const auto head_bounds = get_extents(head->second);
                auto nearby = std::lower_bound(sleeve_neighbors.begin(), sleeve_neighbors.end(), top->print_z - lookback,
                    [](const SleeveNeighbor &entry, double z) { return entry.print_z < z; });
                for (; nearby != sleeve_neighbors.end() && nearby->print_z < top->print_z - EPSILON; ++nearby) {
                    if (!head_bounds.overlap(nearby->bounds)) continue;
                    auto patch = intersection_ex(head->second, ExPolygons{*nearby->region});
                    if (patch.empty()) continue;
                    const auto &h = heights[nearby->layer];
                    targets.push_back({h.print_z - h.height, 0.});
                    target_regions.push_back(std::move(patch));
                }
                const double resolution = std::max(0.001, double(m_print_config->resolution.value));
                if (targets.size() > 1) {
                    const auto [lo, hi] = std::minmax_element(targets.begin(), targets.end(),
                        [](const auto &a, const auto &b) { return a.bottom_z < b.bottom_z; });
                    if (hi->bottom_z - lo->bottom_z > resolution) {
                        const auto report_sleeve_failure = [&] {
                            m_object->active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
                                "MKPSupport: Curved column transition sleeve was not generated. Contact bottom Z spans " +
                                std::to_string(lo->bottom_z) + " to " + std::to_string(hi->bottom_z) + " mm. Inspect this area in Preview.");
                        };
                        const bool native_trial = std::getenv("MKPSUPPORT_SLEEVE_NATIVE_TRIAL") != nullptr;
                        if (!native_trial && std::getenv("MKPSUPPORT_IONIAN_DEBUG") == nullptr) {
                            report_sleeve_failure();
                            continue; // Do not plan a planar Wave board for this curved contact.
                        }
                        const double minimum_z = heights.front().print_z + ionian_capital_height(ionian_column_radius(*top));
                        auto sleeve_z = ionian_sleeve_anchor_z(sleeve_probe_z, targets, minimum_z, resolution);
                        const auto min_anchor = std::lower_bound(sleeve_probe_z.begin(), sleeve_probe_z.end(), minimum_z);
                        double limiting_run = 0., limiting_available = 0., limiting_z = 0.;
                        if (sleeve_z && min_anchor != sleeve_probe_z.end()) {
                            double budget = std::numeric_limits<double>::infinity();
                            for (const auto &target : targets) {
                                const auto end = std::upper_bound(sleeve_probe_z.begin(), sleeve_probe_z.end(), target.bottom_z + EPSILON);
                                if (end == sleeve_probe_z.begin()) { budget = -1.; break; }
                                const double reach_at_target = sleeve_reach[size_t(end - sleeve_probe_z.begin() - 1)];
                                if (reach_at_target - target.run < budget) {
                                    budget = reach_at_target - target.run;
                                    limiting_run = target.run;
                                    limiting_available = std::max(0., reach_at_target -
                                        sleeve_reach[size_t(min_anchor - sleeve_probe_z.begin())]);
                                    limiting_z = target.bottom_z;
                                }
                            }
                            const auto end = std::upper_bound(sleeve_reach.begin(), sleeve_reach.end(), budget);
                            if (end == sleeve_reach.begin()) sleeve_z.reset();
                            else {
                                *sleeve_z = std::min(*sleeve_z, sleeve_probe_z[size_t(end - sleeve_reach.begin() - 1)]);
                                if (*sleeve_z < minimum_z) sleeve_z.reset();
                            }
                        }
                        // Keep the far remainder with its current owner. This
                        // is a candidate only; no contact demand is transferred.
                        double deferred_area = 0.;
                        if (!sleeve_z && min_anchor != sleeve_probe_z.end()) {
                            const size_t base = size_t(min_anchor - sleeve_probe_z.begin());
                            std::vector<double> reachable_heights;
                            for (size_t i = 0; i < targets.size(); ++i) {
                                const auto end = std::upper_bound(sleeve_probe_z.begin(), sleeve_probe_z.end(),
                                    targets[i].bottom_z + EPSILON);
                                const size_t count = size_t(end - sleeve_probe_z.begin());
                                ExPolygons near;
                                if (count > base + 1) {
                                    const double run = std::max(0., sleeve_reach[count - 1] - sleeve_reach[base] - resolution);
                                    if (targets[i].run <= run) {
                                        reachable_heights.push_back(targets[i].bottom_z);
                                        continue;
                                    }
                                    const auto reach = run > 0. ? offset_ex(head->second, scale_(run), jtRound) : head->second;
                                    near = intersection_ex(target_regions[i], reach);
                                }
                                if (area(near) <= sqr(scale_(resolution))) near.clear();
                                if (!near.empty()) reachable_heights.push_back(targets[i].bottom_z);
                                deferred_area += area(diff_ex(target_regions[i], near));
                                target_regions[i] = std::move(near);
                            }
                            if (reachable_heights.size() >= 2) {
                                const auto range = std::minmax_element(reachable_heights.begin(), reachable_heights.end());
                                if (*range.second - *range.first > EPSILON) sleeve_z = *min_anchor;
                            }
                        }
                        size_t viable_slices = 0;
                        size_t max_shell_walls = 0;
                        bool shell_backed = false;
                        size_t brace_layers = 0, lightning_paths = 0;
                        if (sleeve_z) {
                            const size_t base = std::lower_bound(sleeve_probe_z.begin(), sleeve_probe_z.end(), *sleeve_z) - sleeve_probe_z.begin();
                            const size_t end = std::upper_bound(sleeve_probe_z.begin(), sleeve_probe_z.end(), hi->bottom_z + EPSILON) - sleeve_probe_z.begin();
                            std::vector<IonianSleeveSlice> slices;
                            slices.reserve(end > base ? end - base - 1 : 0);
                            ExPolygons envelope = head->second;
                            for (const auto &region : target_regions) append(envelope, region);
                            envelope = intersection_ex(offset_ex(union_ex(envelope),
                                scale_((hi->bottom_z - *sleeve_z) * 1.7320508075688772), jtRound),
                                ExPolygons{m_machine_border});
                            auto capital = diff_ex(intersection_ex(head->second, envelope),
                                m_ts_data->get_collision(0., heights[base].obj_layer_nr));
                            for (size_t i = base + 1; i < end; ++i) {
                                const auto &h = heights[i];
                                const double bottom = h.print_z - h.height;
                                if (std::abs(bottom - heights[i - 1].print_z) > EPSILON) {
                                    ionian_trace("[IONIAN] sleeve slab gap z=" + std::to_string(h.print_z) +
                                        " previous_z=" + std::to_string(heights[i - 1].print_z) +
                                        " bottom_z=" + std::to_string(bottom) + board_identity());
                                    slices.clear();
                                    break;
                                }
                                auto allowed = diff_ex(envelope, m_ts_data->get_collision(0., h.obj_layer_nr));
                                Polygons beads;
                                for (const auto &layer : ordinary)
                                    if (layer->print_z > bottom + EPSILON && layer->bottom_z() < h.print_z - EPSILON)
                                        append(beads, layer->support_fills.polygons_covered_by_width());
                                if (!beads.empty()) allowed = diff_ex(allowed, offset_ex(union_ex(beads), scale_(resolution), jtRound));
                                slices.push_back({h.print_z, {}, std::move(allowed), sleeve_bead_runs[i]});
                            }
                            bool exact_grid = !slices.empty();
                            for (size_t i = 0; exact_grid && i < targets.size(); ++i) {
                                const auto at = std::lower_bound(slices.begin(), slices.end(), targets[i].bottom_z - EPSILON,
                                    [](const auto &slice, double z) { return slice.print_z < z; });
                                exact_grid = at != slices.end() && std::abs(at->print_z - targets[i].bottom_z) <= EPSILON;
                                if (exact_grid) at->required = union_ex(at->required, target_regions[i]);
                                else ionian_trace("[IONIAN] sleeve target off grid z=" +
                                    std::to_string(targets[i].bottom_z) + board_identity());
                            }
                            if (exact_grid) {
                                std::vector<ExPolygons> accepted;
                                if (const auto sections = ionian_sleeve_footprints(*sleeve_z, capital, slices, resolution,
                                        [&](double z, const char *reason) {
                                            ionian_trace(std::string("[IONIAN] sleeve footprint rejected: ") + reason +
                                                " z=" + std::to_string(z) + board_identity());
                                        }, &accepted)) {
                                    for (size_t i = 0; i < slices.size(); ++i)
                                        deferred_area += i < accepted.size() ? area(diff_ex(slices[i].required, accepted[i])) :
                                            area(slices[i].required);
                                    viable_slices = sections->size();
                                    Polylines upper_walls;
                                    std::vector<Polylines> selected_wall_paths(viable_slices);
                                    std::vector<ExPolygons> selected_wall_bearing(viable_slices);
                                    std::vector<size_t> wall_counts(viable_slices);
                                    std::vector<double> wall_pitches(viable_slices);
                                    const auto backed = [&](const Polylines &walls, const ExPolygons &material) {
                                        for (const auto &wall : walls)
                                            for (const auto &gap : diff_pl(wall, to_polygons(material)))
                                                if (gap.length() > scale_(resolution)) return false;
                                        return true;
                                    };
                                    bool complete = true;
                                    for (size_t layer = viable_slices; layer-- > 0;) {
                                        const Flow flow = support_material_flow(m_object, heights[base + 1 + layer].height);
                                        const double width = flow.scaled_width();
                                        const double spacing = flow.scaled_spacing();
                                        if (width <= 0. || spacing <= 0.) { complete = false; break; }
                                        const auto &section = (*sections)[layer];
                                        ExPolygons centers = offset_ex(section, -0.5 * width - scale_(resolution), jtRound);
                                        Polylines walls;
                                        ExPolygons coverage;
                                        size_t rings = 0;
                                        bool layer_backed = false;
                                        while (!centers.empty()) {
                                            if (m_object->print()->canceled()) throw CanceledException();
                                            Polylines ring;
                                            for (const auto &part : centers) {
                                                ring.push_back(to_polyline(part.contour));
                                                for (const auto &hole : part.holes) ring.push_back(to_polyline(hole));
                                            }
                                            // Require the next wall center to sit inside the lower
                                            // bead footprint, not merely touch its projected edge.
                                            coverage = union_ex(coverage, union_ex(offset(ring, 0.5 * width, jtRound)));
                                            append(walls, std::move(ring));
                                            ++rings;
                                            if (backed(upper_walls, coverage)) { layer_backed = true; break; }
                                            centers = offset_ex(section, -0.5 * width - scale_(resolution) - rings * spacing, jtRound);
                                        }
                                        if (!layer_backed && rings > 0) {
                                            // Try alternate wall pitches before adding disconnected
                                            // lines. An emitter must match inner-ring flow to the
                                            // selected pitch rather than stack full-volume beads.
                                            for (const double factor : {0.95, 0.90, 0.85}) {
                                                Polylines alternative;
                                                ExPolygons material;
                                                size_t count = 0;
                                                const double pitch = factor * spacing;
                                                auto ring_centers = offset_ex(section, -0.5 * width - scale_(resolution), jtRound);
                                                while (!ring_centers.empty()) {
                                                    if (m_object->print()->canceled()) throw CanceledException();
                                                    Polylines ring;
                                                    for (const auto &part : ring_centers) {
                                                        ring.push_back(to_polyline(part.contour));
                                                        for (const auto &hole : part.holes) ring.push_back(to_polyline(hole));
                                                    }
                                                    // Use the reduced effective width for inner rings.
                                                    const double bead = count == 0 ? width : width - (spacing - pitch);
                                                    material = union_ex(material, union_ex(offset(ring, 0.5 * bead, jtRound)));
                                                    append(alternative, std::move(ring));
                                                    ++count;
                                                    if (backed(upper_walls, material)) {
                                                        walls = std::move(alternative);
                                                        coverage = std::move(material);
                                                        rings = count;
                                                        wall_pitches[layer] = pitch;
                                                        layer_backed = true;
                                                        break;
                                                    }
                                                    ring_centers = offset_ex(section,
                                                        -0.5 * width - scale_(resolution) - count * pitch, jtRound);
                                                }
                                                if (layer_backed) break;
                                            }
                                        }
                                        if (!layer_backed && rings > 0) {
                                            // A short local rib can back an offset corner where
                                            // another closed inset cannot fit. It must itself
                                            // be backed on the next iteration down.
                                            const auto safe = offset_ex(section, -0.5 * width - scale_(resolution), jtRound);
                                            const auto keepout = offset(walls, spacing, jtRound);
                                            const auto free = diff_ex(safe, keepout);
                                            Polylines ribs;
                                            const auto covered = to_polygons(coverage);
                                            for (const auto &wall : upper_walls)
                                                for (const auto &gap : diff_pl(wall, covered))
                                                    for (auto &part : intersection_pl(Polylines{gap}, free))
                                                        if (part.length() >= width) ribs.push_back(std::move(part));
                                            if (!ribs.empty()) {
                                                auto reinforced = union_ex(coverage, union_ex(offset(ribs, 0.5 * width, jtRound)));
                                                if (backed(upper_walls, reinforced)) {
                                                    append(walls, std::move(ribs));
                                                    coverage = std::move(reinforced);
                                                    layer_backed = true;
                                                }
                                            }
                                        }
                                        if (!layer_backed) {
                                            const auto physical = to_polygons(section);
                                            const auto printable = to_polygons(offset_ex(section,
                                                -0.5 * width - scale_(resolution), jtRound));
                                            double total_gap = 0., outside_section = 0., outside_center_domain = 0.;
                                            const auto covered = to_polygons(coverage);
                                            for (const auto &wall : upper_walls)
                                                for (const auto &gap : diff_pl(wall, covered)) {
                                                    total_gap += gap.length();
                                                    for (const auto &outside : diff_pl(gap, physical))
                                                        outside_section += outside.length();
                                                    for (const auto &outside : diff_pl(gap, printable))
                                                        outside_center_domain += outside.length();
                                                }
                                            ionian_trace("[IONIAN] sleeve wall bearing failed z=" +
                                                std::to_string(slices[layer].print_z) + " rings=" + std::to_string(rings) +
                                                " gap_mm=" + std::to_string(unscale_(total_gap)) +
                                                " outside_section_mm=" + std::to_string(unscale_(outside_section)) +
                                                " outside_center_domain_mm=" + std::to_string(unscale_(outside_center_domain)) +
                                                board_identity());
                                            complete = false;
                                            break;
                                        }
                                        wall_counts[layer] = rings;
                                        if (wall_pitches[layer] == 0.) wall_pitches[layer] = spacing;
                                        max_shell_walls = std::max(max_shell_walls, rings);
                                        upper_walls = std::move(walls);
                                        selected_wall_paths[layer] = upper_walls;
                                        selected_wall_bearing[layer] = std::move(coverage);
                                    }
                                    // Capital is nominal area here; the emitter must still
                                    // verify this seam against actual capital beads.
                                    shell_backed = complete && backed(upper_walls, capital);
                                    if (shell_backed) {
                                        std::vector<Polygons> domains(viable_slices), loads(viable_slices);
                                        std::vector<ExPolygons> exclusions(viable_slices), structural_bearing(viable_slices);
                                        std::vector<Polylines> brace_paths(viable_slices);
                                        const auto plan_braces = [&](bool prefer_outer_wall, bool preserve_corridor = false) {
                                            brace_layers = 0;
                                            for (auto &paths : brace_paths) paths.clear();
                                            std::optional<std::array<Point, 3>> previous;
                                            ExPolygons previous_bearing = capital;
                                            ExPolygons brace_corridor;
                                            for (size_t i = 0; i < viable_slices; ++i) {
                                                if (m_object->print()->canceled()) throw CanceledException();
                                                const Flow flow = support_material_flow(m_object, heights[base + 1 + i].height);
                                                const double width = flow.scaled_width();
                                                const double step2 = sqr(std::min(0.5 * width,
                                                    std::max(0., scale_(flow.height() * std::sqrt(3.) - resolution))));
                                                const auto &section = (*sections)[i];
                                                const size_t anchor_ring = prefer_outer_wall ? 0 : wall_counts[i] - 1;
                                                auto anchors = offset_ex(section, -0.5 * width - scale_(resolution) -
                                                    anchor_ring * wall_pitches[i], jtRound);
                                                for (size_t ring = anchor_ring; anchors.size() != 1 && ring > 0;) {
                                                    --ring;
                                                    anchors = offset_ex(section, -0.5 * width - scale_(resolution) -
                                                        ring * wall_pitches[i], jtRound);
                                                }
                                                if (anchors.size() != 1) {
                                                    ionian_trace("[IONIAN] sleeve brace has no single wall domain z=" +
                                                        std::to_string(slices[i].print_z) + board_identity());
                                                    break;
                                                }
                                                const auto &pts = anchors.front().contour.points;
                                                if (pts.size() < 3) break;
                                                std::array<Point, 3> triangle;
                                                for (size_t k = 0; k < triangle.size(); ++k) {
                                                    const double angle = TAU * double(k) / 3.;
                                                    const Vec2d direction(std::cos(angle), std::sin(angle));
                                                    triangle[k] = previous ? *std::min_element(pts.begin(), pts.end(),
                                                        [&](const Point &a, const Point &b) {
                                                            return (a - (*previous)[k]).cast<double>().squaredNorm() <
                                                                (b - (*previous)[k]).cast<double>().squaredNorm();
                                                        }) : *std::max_element(pts.begin(), pts.end(), [&](const Point &a, const Point &b) {
                                                            return a.cast<double>().dot(direction) < b.cast<double>().dot(direction);
                                                        });
                                                }
                                                bool legal = true;
                                                for (size_t k = 0; k < triangle.size(); ++k) {
                                                    const Point &a = triangle[k], &b = triangle[(k + 1) % triangle.size()];
                                                    legal &= (b - a).cast<double>().squaredNorm() > sqr(width) &&
                                                        anchors.front().contains(Line(a, b));
                                                    if (previous)
                                                        legal &= (a - (*previous)[k]).cast<double>().squaredNorm() <=
                                                            step2;
                                                }
                                                const auto center_domain = offset_ex(section, -0.5 * width - scale_(resolution), jtRound);
                                                const auto shell_keepout = offset_ex(selected_wall_bearing[i], 0.5 * width, jtRound);
                                                const auto shell_interior = diff_ex(center_domain, shell_keepout);
                                                const auto incoming_corridor = preserve_corridor
                                                    ? intersection_ex(shell_interior, union_ex(previous_bearing, brace_corridor)) : ExPolygons{};
                                                const auto triangle_supported = [&](const Point &a, const Point &b, const Point &c) {
                                                    const Polylines lines{Polyline(Points{a, b, c, a})};
                                                    if (preserve_corridor && !incoming_corridor.empty() &&
                                                        diff_ex(incoming_corridor, union_ex(offset(lines, width + scale_(resolution), jtRound))).empty())
                                                        return false;
                                                    return backed(lines, previous_bearing);
                                                };
                                                if (legal) legal = triangle_supported(triangle[0], triangle[1], triangle[2]);
                                                std::array<size_t, 3> reachable_counts{};
                                                size_t admissible_first_edges = 0;
                                                if (!legal && previous) {
                                                    std::array<Points, 3> candidates;
                                                    const double outer_inset = 0.5 * width + scale_(resolution);
                                                    const auto outer_domain = offset_ex(section, -outer_inset, jtRound);
                                                    // Use all of the selected wall paths, including split inner rings
                                                    // and hole boundaries, instead of reconstructing a subset.
                                                    const auto &wall_paths = selected_wall_paths[i];
                                                    for (size_t k = 0; k < 3; ++k) {
                                                        auto &near = candidates[k];
                                                        const auto distance = [&](const Point &p) {
                                                            return (p - (*previous)[k]).cast<double>().squaredNorm();
                                                        };
                                                        const Vec2d vertex = (*previous)[k].cast<double>();
                                                        std::vector<Vec2d> origins{vertex};
                                                        if (i + 1 == viable_slices) {
                                                            // Continue an existing bead along either incident edge;
                                                            // a corner need not map vertex-to-vertex at the final neck.
                                                            for (const size_t adjacent : {(k + 1) % 3, (k + 2) % 3}) {
                                                                const Vec2d edge = (*previous)[adjacent].cast<double>() - vertex;
                                                                const double length = edge.norm();
                                                                if (length <= 0.) continue;
                                                                for (const double shift : {0.25 * width, 0.5 * width})
                                                                    origins.push_back(vertex + std::min(1., shift / length) * edge);
                                                            }
                                                        }
                                                        for (const Vec2d &from : origins) {
                                                            const auto sample_path = [&](const Polyline &path) {
                                                                const auto &points = path.points;
                                                                for (size_t j = 1; j < points.size(); ++j) {
                                                                    const Vec2d a = points[j - 1].cast<double>();
                                                                    const Vec2d edge = points[j].cast<double>() - a;
                                                                    const double len2 = edge.squaredNorm();
                                                                    if (len2 <= 0.) continue;
                                                                    const double t = (from - a).dot(edge) / len2;
                                                                    const double spare = step2 - (a + t * edge - from).squaredNorm();
                                                                    if (spare < 0.) continue;
                                                                    const double dt = std::sqrt(spare / len2);
                                                                    const double lo = std::max(0., t - dt), hi = std::min(1., t + dt);
                                                                    if (lo > hi) continue;
                                                                    const double center = std::clamp(t, lo, hi);
                                                                    for (const double u : {center, 0.1 * center + 0.9 * lo,
                                                                            0.1 * center + 0.9 * hi}) {
                                                                        const Vec2d q = a + u * edge;
                                                                        const Point p(coord_t(std::llround(q.x())), coord_t(std::llround(q.y())));
                                                                        if ((p.cast<double>() - from).squaredNorm() <= step2) near.push_back(p);
                                                                    }
                                                                }
                                                            };
                                                            for (const auto &path : wall_paths) sample_path(path);
                                                        }
                                                        std::sort(near.begin(), near.end(), [](const Point &a, const Point &b) {
                                                            return a.x() != b.x() ? a.x() < b.x() : a.y() < b.y();
                                                        });
                                                        near.erase(std::unique(near.begin(), near.end()), near.end());
                                                        reachable_counts[k] = near.size();
                                                        const size_t limit = std::min<size_t>(near.size(), 12);
                                                        std::partial_sort(near.begin(), near.begin() + limit, near.end(),
                                                            [&](const Point &a, const Point &b) { return distance(a) < distance(b); });
                                                        near.resize(limit);
                                                    }
                                                    const auto fits = [&](const Point &a, const Point &b) {
                                                        return (a - b).cast<double>().squaredNorm() > sqr(width) &&
                                                            std::any_of(outer_domain.begin(), outer_domain.end(),
                                                                [&](const ExPolygon &part) { return part.contains(Line(a, b)); });
                                                    };
                                                    // If any vertex cannot reach a wall, no triangle can close.
                                                    if (std::none_of(candidates.begin(), candidates.end(),
                                                            [](const Points &points) { return points.empty(); })) {
                                                        bool found = false;
                                                        for (const Point &a : candidates[0]) {
                                                            for (const Point &b : candidates[1]) {
                                                                if (!fits(a, b)) continue;
                                                                ++admissible_first_edges;
                                                                for (const Point &c : candidates[2]) {
                                                                    if (!fits(b, c) || !fits(c, a) || !triangle_supported(a, b, c)) continue;
                                                                    triangle = {a, b, c};
                                                                    legal = true;
                                                                    found = true;
                                                                    break;
                                                                }
                                                                if (found) break;
                                                            }
                                                            if (found) break;
                                                        }
                                                    }
                                                }
                                                if (!legal) {
                                                    if (previous) {
                                                        std::string wall_distances;
                                                        for (const Point &anchor : *previous) {
                                                            double best2 = std::numeric_limits<double>::infinity();
                                                            const Vec2d from = anchor.cast<double>();
                                                            for (const auto &wall : selected_wall_paths[i]) {
                                                                for (size_t j = 1; j < wall.points.size(); ++j) {
                                                                    const Vec2d a = wall.points[j - 1].cast<double>();
                                                                    const Vec2d d = wall.points[j].cast<double>() - a;
                                                                    if (d.squaredNorm() == 0.) continue;
                                                                    const double t = std::clamp((from - a).dot(d) / d.squaredNorm(), 0., 1.);
                                                                    best2 = std::min(best2, (from - a - t * d).squaredNorm());
                                                                }
                                                            }
                                                            wall_distances += " " + std::to_string(unscale_(std::sqrt(best2)));
                                                        }
                                                        const auto &prior = (*sections)[i - 1];
                                                        ionian_trace("[IONIAN] sleeve brace wall transition z=" + std::to_string(slices[i].print_z) +
                                                            " rings_before=" + std::to_string(wall_counts[i - 1]) +
                                                            " rings_after=" + std::to_string(wall_counts[i]) +
                                                            " area_lost_mm2=" + std::to_string(area(diff_ex(prior, section)) * sqr(unscale_(1.))) +
                                                            " step_mm=" + std::to_string(unscale_(std::sqrt(step2))) +
                                                            " nearest_wall_mm=" + wall_distances + board_identity());
                                                    }
                                                    ionian_trace("[IONIAN] sleeve brace has no continuous triangle z=" +
                                                        std::to_string(slices[i].print_z) + " wall_count=" +
                                                        std::to_string(wall_counts[i]) +
                                                        " outer_trial=" + std::to_string(prefer_outer_wall) +
                                                        " predecessor=" + std::to_string(previous.has_value()) +
                                                        " reachable_anchors=" + std::to_string(reachable_counts[0]) + "," +
                                                        std::to_string(reachable_counts[1]) + "," + std::to_string(reachable_counts[2]) +
                                                        " tested_pairs_fitting=" + std::to_string(admissible_first_edges) + board_identity());
                                                    break;
                                                }
                                                const Polyline brace(Points{triangle[0], triangle[1], triangle[2], triangle[0]});
                                                if (native_trial) brace_paths[i].push_back(brace);
                                                // Use the exact shell coverage checked above, including
                                                // the reduced bead width of any tighter inner rings.
                                                previous_bearing = union_ex(selected_wall_bearing[i],
                                                    union_ex(offset(Polylines{brace}, 0.5 * width, jtRound)));
                                                structural_bearing[i] = previous_bearing;
                                                previous = triangle;
                                                ++brace_layers;
                                                exclusions[i] = union_ex(offset(Polylines{brace}, width, jtRound));
                                                // Erode for bead containment, then remove the selected shell's
                                                // actual extrusion footprint plus the new bead radius.
                                                if (preserve_corridor)
                                                    brace_corridor = diff_ex(incoming_corridor, exclusions[i]);
                                                domains[i] = to_polygons(shell_interior);
                                                loads[i] = to_polygons(intersection_ex(accepted[i], domains[i]));
                                            }
                                        };
                                        plan_braces(false, true);
                                        const size_t corridor_trial_layers = brace_layers;
                                        if (brace_layers != viable_slices) plan_braces(false);
                                        ionian_trace("[IONIAN] sleeve corridor brace trial layers=" +
                                            std::to_string(corridor_trial_layers) + "/" + std::to_string(viable_slices) + board_identity());
                                        if (brace_layers != viable_slices) {
                                            const size_t inner_trial_layers = brace_layers;
                                            auto inner_domains = std::move(domains);
                                            auto inner_loads = std::move(loads);
                                            auto inner_exclusions = std::move(exclusions);
                                            auto inner_bearing = std::move(structural_bearing);
                                            auto inner_brace_paths = std::move(brace_paths);
                                            brace_paths.resize(viable_slices);
                                            domains.resize(viable_slices);
                                            loads.resize(viable_slices);
                                            exclusions.resize(viable_slices);
                                            structural_bearing.resize(viable_slices);
                                            plan_braces(true);
                                            if (brace_layers < inner_trial_layers) {
                                                brace_layers = inner_trial_layers;
                                                domains = std::move(inner_domains);
                                                loads = std::move(inner_loads);
                                                exclusions = std::move(inner_exclusions);
                                                structural_bearing = std::move(inner_bearing);
                                                brace_paths = std::move(inner_brace_paths);
                                            }
                                        }
                                        // Keep only the connected prefix. Later contact patches cannot
                                        // be claimed by this candidate and stay with ordinary support.
                                        const auto retained_end = accepted.begin() + brace_layers;
                                        const auto retained_levels = std::count_if(accepted.begin(), retained_end,
                                            [](const ExPolygons &patch) { return !patch.empty(); });
                                        for (auto it = retained_end; it != accepted.end(); ++it)
                                            deferred_area += area(*it);
                                        ionian_trace("[IONIAN] sleeve braced prefix contact_levels=" +
                                            std::to_string(retained_levels) + " layers=" + std::to_string(brace_layers) + board_identity());
                                        if (retained_levels >= 2) {
                                            domains.resize(brace_layers);
                                            loads.resize(brace_layers);
                                            exclusions.resize(brace_layers);
                                            std::vector<Points> roots(brace_layers);
                                            size_t rooted_load_layers = 0, load_layers = 0;
                                            size_t roots_before_braces = 0, roots_after_braces = 0, clipped_load_layers = 0;
                                            size_t propagated_root_layers = 0;
                                            ExPolygons reachable_roots;
                                            std::vector<ExPolygons> direct_backing(brace_layers), legal_roots(brace_layers);
                                            std::vector<double> root_steps(brace_layers);
                                            for (size_t i = 0; i < brace_layers; ++i) {
                                                const auto &lower = i == 0 ? capital : structural_bearing[i - 1];
                                                const auto shell_interior = union_ex(domains[i]);
                                                const auto free = diff_ex(shell_interior, exclusions[i]);
                                                if (!intersection_ex(shell_interior, lower).empty()) ++roots_before_braces;
                                                const auto supported = intersection_ex(free, lower);
                                                if (!supported.empty()) ++roots_after_braces;
                                                // Project potential roots with bounded lateral drift.
                                                // These are potential roots only: the bottom-up bead audit
                                                // still requires the generated lower path to actually exist.
                                                // Apply the G-code resolution clearance at every layer, not
                                                // just where the final anchor is sampled. A candidate must
                                                // not cross a boundary-only connection on the way down.
                                                const auto root_domain = offset_ex(free, -scale_(resolution), jtRound);
                                                direct_backing[i] = intersection_ex(root_domain, lower);
                                                const Flow root_flow = support_material_flow(m_object, heights[base + 1 + i].height);
                                                const double root_step = std::min(0.5 * root_flow.scaled_width(),
                                                    scale_(std::max(0., root_flow.height() * std::sqrt(3.) - resolution)));
                                                root_steps[i] = root_step;
                                                if (!reachable_roots.empty() && root_step > 0.)
                                                    reachable_roots = offset_ex(reachable_roots, root_step, jtRound);
                                                reachable_roots = union_ex(direct_backing[i], intersection_ex(root_domain, reachable_roots));
                                                legal_roots[i] = reachable_roots;
                                                for (const auto &patch : reachable_roots) {
                                                    const Points &points = patch.contour.points;
                                                    const size_t stride = std::max<size_t>(1, (points.size() + 15) / 16);
                                                    for (size_t j = 0; j < points.size(); j += stride)
                                                        roots[i].push_back(points[j]);
                                                }
                                                if (!roots[i].empty()) ++propagated_root_layers;
                                                const bool had_load = !loads[i].empty();
                                                domains[i] = to_polygons(free);
                                                loads[i] = intersection(loads[i], domains[i]);
                                                if (!loads[i].empty()) {
                                                    ++load_layers;
                                                    if (!roots[i].empty()) ++rooted_load_layers;
                                                } else if (had_load) {
                                                    ++clipped_load_layers;
                                                }
                                            }
                                            // Keep only sampled load anchors with a witnessed chain to
                                            // structural backing; dilation alone does not give the generator that chain.
                                            const auto contains_root = [](const ExPolygons &region, const Point &point) {
                                                return std::any_of(region.begin(), region.end(), [&](const ExPolygon &patch) {
                                                    return patch.contains(point);
                                                });
                                            };
                                            std::vector<Polygons> root_boundaries;
                                            root_boundaries.reserve(brace_layers);
                                            for (const auto &region : legal_roots) root_boundaries.push_back(to_polygons(region));
                                            auto samples = std::move(roots);
                                            roots = std::vector<Points>(brace_layers);
                                            size_t witnessed_chains = 0;
                                            for (size_t i = brace_layers; i-- > 0;) {
                                                if (loads[i].empty()) continue;
                                                for (const Point &sample : samples[i]) {
                                                    if (m_object->print()->canceled()) throw CanceledException();
                                                    Points chain{sample};
                                                    size_t j = i;
                                                    for (; j > 0 && !contains_root(direct_backing[j], chain.back()); --j) {
                                                        const Point from = chain.back();
                                                        if (contains_root(legal_roots[j - 1], from)) {
                                                            chain.push_back(from);
                                                            continue;
                                                        }
                                                        std::optional<Point> closest;
                                                        double best2 = sqr(root_steps[j]);
                                                        for (const auto &boundary : root_boundaries[j - 1]) {
                                                            for (const auto &edge : boundary.lines()) {
                                                                const Vec2d start = edge.a.cast<double>();
                                                                const Vec2d d = edge.b.cast<double>() - start;
                                                                if (d.squaredNorm() <= 0.) continue;
                                                                const Vec2d p = start + std::clamp((from.cast<double>() - start).dot(d) / d.squaredNorm(), 0., 1.) * d;
                                                                const Point q(coord_t(std::llround(p.x())), coord_t(std::llround(p.y())));
                                                                const double dist2 = (from - q).cast<double>().squaredNorm();
                                                                if (dist2 <= best2 && contains_root(legal_roots[j - 1], q)) {
                                                                    closest = q;
                                                                    best2 = dist2;
                                                                }
                                                            }
                                                        }
                                                        if (!closest) break;
                                                        chain.push_back(*closest);
                                                    }
                                                    if (!contains_root(direct_backing[j], chain.back())) continue;
                                                    ++witnessed_chains;
                                                    for (size_t k = 0; k < chain.size(); ++k) {
                                                        auto &layer_roots = roots[i - k];
                                                        if (std::find(layer_roots.begin(), layer_roots.end(), chain[k]) == layer_roots.end())
                                                            layer_roots.push_back(chain[k]);
                                                    }
                                                }
                                            }
                                            FillLightning::Generator lightning(m_object, domains, loads,
                                                [&] { if (m_object->print()->canceled()) throw CanceledException(); }, 0.3f, &roots, /*retain_candidates_for_backing_audit=*/true);
                                            ionian_trace("[IONIAN] sleeve lightning rooted load layers=" +
                                                std::to_string(rooted_load_layers) + "/" + std::to_string(load_layers) +
                                                " clipped_load_layers=" + std::to_string(clipped_load_layers) +
                                                " backing_before_braces=" + std::to_string(roots_before_braces) +
                                                " backing_after_braces=" + std::to_string(roots_after_braces) +
                                                " reachable_root_layers=" + std::to_string(propagated_root_layers) +
                                                " witnessed_chains=" + std::to_string(witnessed_chains) +
                                                " tree_layers=" + std::to_string(lightning.layer_count()) + board_identity());
                                            const size_t tree_layers = lightning.layer_count();
                                            std::vector<Polylines> proposed(tree_layers);
                                            double candidate_mm = 0., clearance_mm = 0., feeder_mm = 0., retained_mm = 0.;
                                            for (size_t i = 0; i < tree_layers; ++i) {
                                                const auto keepout = to_polygons(exclusions[i]);
                                                for (const auto &line : lightning.getTreesForLayer(i).convertToLines(domains[i], 0)) {
                                                    candidate_mm += unscale<double>(line.length());
                                                    for (auto &part : diff_pl(line, keepout)) {
                                                        const double length = part.length();
                                                        clearance_mm += unscale<double>(length);
                                                        if (length > scale_(resolution)) proposed[i].push_back(std::move(part));
                                                    }
                                                }
                                            }
                                            // Carry a verified feeder upward, gradually moving it toward the
                                            // next native branch. Each accepted position becomes the next seed.
                                            std::vector<const Polyline*> next_branch(tree_layers, nullptr);
                                            const Polyline *target = nullptr;
                                            for (size_t i = tree_layers; i-- > 0;) {
                                                if (!proposed[i].empty()) target = &proposed[i].front();
                                                next_branch[i] = target;
                                            }
                                            std::optional<Polyline> feeder;
                                            const bool preview = std::getenv("MKPSUPPORT_SLEEVE_PREVIEW") != nullptr;
                                            const auto preview_lines = [&](const char *kind, size_t i, const Polylines &lines) {
                                                if (!preview) return;
                                                for (const auto &line : lines) {
                                                    std::string row = std::string("SLEEVE_PREVIEW ") + kind + " " + std::to_string(slices[i].print_z);
                                                    for (const auto &p : line.points)
                                                        row += " " + std::to_string(unscale<double>(p.x())) + "," + std::to_string(unscale<double>(p.y()));
                                                    ionian_trace(row);
                                                }
                                            };
                                            ExPolygons lightning_bearing = capital;
                                            std::vector<ExPolygons> contact_bearing = structural_bearing;
                                            size_t rejected_lightning = 0;
                                            for (size_t i = 0; i < tree_layers; ++i) {
                                                if (m_object->print()->canceled()) throw CanceledException();
                                                const Flow flow = support_material_flow(m_object, heights[base + 1 + i].height);
                                                Polylines retained;
                                                for (const auto &part : proposed[i]) {
                                                    if (backed(Polylines{part}, lightning_bearing)) {
                                                        retained.push_back(part);
                                                        continue;
                                                    }
                                                    ++rejected_lightning;
                                                    // Split only at the real lower-bead boundary. Isolated
                                                    // sub-bead scraps cannot act as a Lightning branch.
                                                    for (auto &segment : intersection_pl(Polylines{part}, to_polygons(lightning_bearing)))
                                                        if (segment.length() >= flow.scaled_width())
                                                            retained.push_back(std::move(segment));
                                                }
                                                if (next_branch[i]) {
                                                    const auto &native = *next_branch[i];
                                                    const auto midpoint = [](const Polyline &line) -> Point {
                                                        return ((line.points.front().cast<double>() + line.points.back().cast<double>()) * .5).cast<coord_t>();
                                                    };
                                                    const Point goal = midpoint(native);
                                                    const auto occupied = union_ex(offset(retained, flow.scaled_width(), jtRound));
                                                    const auto legal = intersection_ex(diff_ex(union_ex(domains[i]), occupied), lightning_bearing);
                                                    const auto legal_polys = to_polygons(legal);
                                                    std::optional<Polyline> next;
                                                    double best = std::numeric_limits<double>::infinity();
                                                    const auto consider = [&](Polyline candidate) {
                                                        for (auto &part : intersection_pl(Polylines{candidate}, legal_polys)) {
                                                            if (part.length() < flow.scaled_width()) continue;
                                                            const double rank = (midpoint(part) - goal).cast<double>().squaredNorm();
                                                            if (rank < best) { best = rank; next = std::move(part); }
                                                        }
                                                    };
                                                    if (feeder) {
                                                        const Vec2d drift = (goal - midpoint(*feeder)).cast<double>();
                                                        const double length = drift.norm();
                                                        const double step = std::max(0., root_steps[i] - scale_(resolution));
                                                        for (double fraction : {1., 0.5, 0.}) {
                                                            auto candidate = *feeder;
                                                            const Point shift = length > 0. ? Point((drift * (fraction * std::min(step / length, 1.))).cast<coord_t>()) : Point(0, 0);
                                                            for (auto &p : candidate.points) p += shift;
                                                            consider(std::move(candidate));
                                                        }
                                                    } else {
                                                        // Start only on real lower material. Use native branch
                                                        // orientation, clipping the initial stroke to the backed patch.
                                                        for (const auto &patch : legal) {
                                                            const Point delta = get_extents(patch.contour).center() - goal;
                                                            auto candidate = native;
                                                            for (auto &p : candidate.points) p += delta;
                                                            consider(std::move(candidate));
                                                        }
                                                    }
                                                    feeder = std::move(next);
                                                    if (feeder) {
                                                        feeder_mm += unscale<double>(feeder->length());
                                                        retained.push_back(*feeder);
                                                    }
                                                }
                                                if (preview) {
                                                    preview_lines("wall", i, selected_wall_paths[i]);
                                                    Polylines brace_outline;
                                                    for (const auto &p : exclusions[i]) brace_outline.push_back(to_polyline(p.contour));
                                                    preview_lines("brace_keepout", i, brace_outline);
                                                    Polylines contact_outline;
                                                    for (const auto &p : accepted[i]) contact_outline.push_back(to_polyline(p.contour));
                                                    preview_lines("contact", i, contact_outline);
                                                    preview_lines("native_candidate", i, proposed[i]);
                                                    preview_lines("backed", i, retained);
                                                }
                                                if (native_trial) {
                                                    auto &trial = m_sleeve_trial_paths[slices[i].print_z];
                                                    trial.height = flow.height();
                                                    append(trial.structure, selected_wall_paths[i]);
                                                    append(trial.structure, brace_paths[i]);
                                                    append(trial.branches, proposed[i]);
                                                    if (feeder) trial.structure.push_back(*feeder);
                                                }
                                                for (const auto &line : retained) retained_mm += unscale<double>(line.length());
                                                lightning_paths += retained.size();
                                                lightning_bearing = union_ex(structural_bearing[i],
                                                    union_ex(offset(retained, 0.5 * flow.scaled_width(), jtRound)));
                                                if (!accepted[i].empty()) contact_bearing[i] = lightning_bearing;
                                            }
                                            for (size_t i = 0; i < brace_layers; ++i) {
                                                if (accepted[i].empty()) continue;
                                                const double scale_area = sqr(scale_(1.));
                                                const double requested = area(accepted[i]) / scale_area;
                                                const double uncovered = area(diff_ex(accepted[i], contact_bearing[i])) / scale_area;
                                                if (trim_blocked != nullptr) {
                                                    const double width = support_material_flow(m_object, heights[base + 1 + i].height).scaled_width();
                                                    const auto safe = offset_ex((*sections)[i], -0.5 * width - scale_(resolution), jtRound);
                                                    const auto free = diff_ex(safe, offset_ex(contact_bearing[i], 0.5 * width, jtRound));
                                                    const auto &lower = i == 0 ? capital : contact_bearing[i - 1];
                                                    m_sleeve_contact_audit.push_back({slices[i].print_z, width, accepted[i], contact_bearing[i],
                                                        intersection_ex(free, lower)});
                                                }
                                                ionian_trace("[IONIAN] sleeve contact bead coverage z=" +
                                                    std::to_string(slices[i].print_z) + " patch_mm2=" +
                                                    std::to_string(requested) + " uncovered_mm2=" +
                                                    std::to_string(uncovered) + board_identity());
                                            }
                                            ionian_trace("[IONIAN] sleeve lightning rejected unbacked=" +
                                                std::to_string(rejected_lightning) +
                                                " candidate_mm=" + std::to_string(candidate_mm) +
                                                " after_keepout_mm=" + std::to_string(clearance_mm) +
                                                " feeder_mm=" + std::to_string(feeder_mm) +
                                                " retained_mm=" + std::to_string(retained_mm) + board_identity());
                                        }
                                    }
                                }
                            }
                        }
                        ionian_trace("[IONIAN] sleeve probe targets=" + std::to_string(targets.size()) +
                            " bottom_z_min=" + std::to_string(lo->bottom_z) +
                            " bottom_z_max=" + std::to_string(hi->bottom_z) +
                            " anchor_z=" + (sleeve_z ? std::to_string(*sleeve_z) : "none") +
                            " limiting_z=" + std::to_string(limiting_z) +
                            " required_run_mm=" + std::to_string(limiting_run) +
                            " available_run_mm=" + std::to_string(limiting_available) +
                            " deferred_area_mm2=" + std::to_string(deferred_area / sqr(scale_(1.))) +
                            " viable_slices=" + std::to_string(viable_slices) +
                            " nominal_shell_backed=" + std::to_string(shell_backed) +
                            " max_shell_walls=" + std::to_string(max_shell_walls) +
                            " brace_layers=" + std::to_string(brace_layers) +
                            " lightning_paths=" + std::to_string(lightning_paths) + board_identity());
                        report_sleeve_failure();
                        continue; // Keep slicing; do not substitute a planar board.
                    }
                }
            }
        }
        const auto roof_top = std::prev(first_finish);
        const double min_wave_height = 0.1 * nozzle;
        auto schedule = IonianPlatformStackSchedule::make(nozzle, roof_top->print_z, nominal_height,
            size_t(std::max(0, config.ionian_board_roof_layers.value)),
            size_t(std::max(0, config.ionian_board_wall_layers.value)), config.ionian_board_wall_height.value,
            min_wave_height, heights.front().print_z);
        ionian_trace("[IONIAN] shared platform schedule contact_z=" + std::to_string(contact->print_z) +
            " first_finish_z=" + std::to_string(first_finish->print_z) +
            " roof_top_z=" + std::to_string(roof_top->print_z) +
            " minimum_anchor_z=" + std::to_string(heights.front().print_z) +
            " valid=" + std::to_string(schedule.valid) + board_identity());
        if (!schedule.valid) {
            reject("not enough Z for configured walls and roof");
            continue;
        }
        auto anchor = std::upper_bound(heights.begin(), roof_top, schedule.wave_print_z - min_wave_height + EPSILON,
            [](double z, const auto &h) { return z < h.print_z; });
        if (anchor == heights.begin()) {
            reject("no column layer immediately below wave");
            continue;
        }
        --anchor;
        schedule.wave_layer_height = schedule.wave_print_z - anchor->print_z;
        const double wave_width = config.ionian_wave_line_width.get_abs_value(nozzle);
        if (schedule.wave_layer_height > std::min(0.75 * nozzle, wave_width) + EPSILON) {
            reject("wave-to-anchor gap exceeds configured bead");
            continue;
        }
        const ExPolygons shaft{ExPolygon(ionian_fluted_polygon(ionian_column_center_at(*top, anchor->print_z), ionian_column_radius(*top),
            ionian_shaft_flute_count(config.ionian_flute_count.value, top->print_z), config.ionian_flute_depth.value))};
        auto anchor_shape = ionian_capital_section(head->second, 0., shaft, ionian_column_radius(*top));
        append(anchor_shape, shaft);
        anchor_shape = diff_ex(union_ex(anchor_shape), m_ts_data->get_collision(0., anchor->obj_layer_nr));
        ExPolygons outline = head->second;
        if (span != m_column_span_poly.end()) append(outline, span->second);
        if (emit_balcony) outline.emplace_back(balcony->second);
        outline = union_ex(outline);
        keep_ionian_axis_component(outline, axis, m_manual_columns.count(top));
        if (outline.empty() || (emit_balcony &&
            !diff_ex(ExPolygons{ExPolygon(balcony->second)}, outline).empty())) {
            reject("disconnected outline");
            continue;
        }
        const auto wave_support = std::lower_bound(anchor, contact, schedule.wave_print_z - EPSILON,
            [](const auto &h, double z) { return h.print_z < z; });
        // Check physical model layers spanning the independent Z band, not just
        // the nearest support samples (which can skip thin model layers).
        const auto &model_layers = m_object->layers();
        auto first_model = std::lower_bound(model_layers.begin(), model_layers.end(), anchor->print_z + EPSILON,
            [](const Layer *layer, double z) { return layer->print_z < z; });
        const double requested_area = area(outline);
        outline = intersection_ex(outline, ExPolygons{m_machine_border});
        for (auto i = first_model; i != model_layers.end() && !outline.empty(); ++i) {
            if ((*i)->print_z - (*i)->height >= contact->print_z - EPSILON)
                break;
            const size_t model_idx = size_t(i - model_layers.begin());
            const auto &collision = m_ts_data->get_collision(0., model_idx);
            if (!intersection_ex(outline, collision).empty())
                outline = diff_ex(outline, collision);
        }
        keep_ionian_axis_component(outline, axis, m_manual_columns.count(top));
        // Use one collision-free outline throughout the stack. Never leave an
        // unsupported lobe, or truncate the wipe surface behind its own job.
        if (outline.empty() || intersection_ex(outline, anchor_shape).empty() ||
            (emit_balcony &&
             !diff_ex(ExPolygons{ExPolygon(balcony->second)}, outline).empty())) {
            reject("model clearance removes the column connection or wipe surface");
            continue;
        }
        if (!ordinary.empty() && span != m_column_span_poly.end()) {
            Polygons beads;
            for (const auto &layer : ordinary) {
                if (layer->print_z <= anchor->print_z + EPSILON ||
                    layer->bottom_z() >= contact->print_z - EPSILON)
                    continue;
                append(beads, layer->support_fills.polygons_covered_by_width());
            }
            if (!beads.empty() && !intersection_ex(outline, beads).empty()) {
                // Reserve actual beads plus a small coordinate-resolution margin.
                const double margin = std::max(0.001, double(m_print_config->resolution.value));
                const auto keepout = offset_ex(union_ex(beads), scale_(margin), jtRound);
                auto clipped = diff_ex(outline, keepout);
                keep_ionian_axis_component(clipped, axis, m_manual_columns.count(top));
                const auto assigned_contact = m_column_contact_poly.find(top);
                auto required = assigned_contact == m_column_contact_poly.end() ?
                    intersection_ex(span->second, ExPolygons{ExPolygon(top->overhang)}) : assigned_contact->second;
                append(required, intersection_ex(outline, anchor_shape));
                if (emit_balcony) required.emplace_back(balcony->second);
                required = intersection_ex(union_ex(required), outline);
                if (!clipped.empty() && diff_ex(required, clipped).empty()) {
                    ionian_trace("[IONIAN] trimmed optional board spread around ordinary paths");
                    outline = std::move(clipped);
                } else {
                    if (trim_blocked) *trim_blocked = true;
                    if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
                        const auto removed = diff_ex(outline, clipped);
                        const auto lost_contact = intersection_ex(removed,
                            assigned_contact == m_column_contact_poly.end() ?
                                intersection_ex(span->second, ExPolygons{ExPolygon(top->overhang)}) : assigned_contact->second);
                        if (!lost_contact.empty()) {
                            // Inspect printed beads at each relevant height, not the
                            // pre-infill island or the support's XY projection.
                            const auto bounds = get_extents(lost_contact);
                            for (const auto &layer : ordinary) {
                                if (layer->print_z <= anchor->print_z + EPSILON ||
                                    layer->bottom_z() > contact->print_z + EPSILON)
                                    continue;
                                const auto beads_at_z = layer->support_fills.polygons_covered_by_width();
                                if (beads_at_z.empty() || !bounds.overlap(get_extents(beads_at_z))) continue;
                                const auto covered = intersection_ex(lost_contact, union_ex(beads_at_z));
                                if (covered.empty()) continue;
                                const auto missed = diff_ex(lost_contact, covered);
                                ionian_trace("[IONIAN] handoff probe contact_z=" + std::to_string(contact->print_z) +
                                    " normal_z=" + std::to_string(layer->print_z) +
                                    " normal_bottom=" + std::to_string(layer->bottom_z()) +
                                    " covered_mm2=" + std::to_string(area(covered) / sqr(scale_(1.))) +
                                    " uncovered_mm2=" + std::to_string(area(missed) / sqr(scale_(1.))));
                            }
                        }
                        const auto lost_mm2 = [&](const ExPolygons &region) {
                            return area(intersection_ex(region, removed)) / sqr(scale_(1.));
                        };
                        ionian_trace("[IONIAN] ordinary keepout prevents board trim: contact_z=" +
                            std::to_string(contact->print_z) +
                            " contact_mm2=" + std::to_string(lost_mm2(intersection_ex(span->second,
                                ExPolygons{ExPolygon(top->overhang)}))) +
                            " anchor_mm2=" + std::to_string(lost_mm2(anchor_shape)) +
                            " balcony_mm2=" + std::to_string(!emit_balcony ? 0. :
                                lost_mm2(ExPolygons{ExPolygon(balcony->second)})));
                    }
                }
            }
        }
        ionian_trace("[IONIAN] board clearance trim mm2=" +
            std::to_string((requested_area - area(outline)) / sqr(scale_(1.))));
        const size_t wave_object_layer = wave_support == contact ? roof_top->obj_layer_nr : wave_support->obj_layer_nr;
        const auto target = diff_ex(outline, anchor_shape);
        Polygons wave_obstacles;
        // A reconciliation pass uses the definitive, expansion-masked Normal
        // paths. Avoid those paths in the Wave slab, not their full Z shadow.
        if (!trim_blocked && !ordinary.empty() && !target.empty()) {
            const auto wave_flow = support_material_flow(m_object, schedule.wave_layer_height);
            const double margin = 0.5 * config.ionian_wave_line_width.get_abs_value(wave_flow.nozzle_diameter()) +
                std::max(0.001, m_print_config->resolution.value);
            // Native Wave runs on the target AND its seed, and can place
            // tracks on the seed side of that boundary. Do not discard a
            // neighboring bead merely because it misses the cantilever.
            const auto wave_box = get_extents(outline).inflated(scale_(margin));
            for (const auto &layer : ordinary) {
                if (layer->print_z <= anchor->print_z + EPSILON ||
                    layer->bottom_z() >= schedule.wave_print_z - EPSILON)
                    continue;
                for (auto &bead : layer->support_fills.polygons_covered_by_width())
                    if (wave_box.overlap(bead.bounding_box())) wave_obstacles.push_back(std::move(bead));
            }
        }
        auto paths = plan_wave_skin({axis, target, anchor_shape, m_manual_columns.count(top) != 0}, wave_object_layer,
                                    schedule.wave_print_z, schedule.wave_layer_height, wave_obstacles, top->overhang);
        if (!target.empty() && paths.empty()) {
            reject("wave does not cover the shared footprint");
            continue;
        }
        if (balcony != m_column_balcony.end())
            for (auto &jobs : m_glue_plan)
                for (auto &job : jobs)
                    if (!job.balcony_polygons.empty() && job.balcony_polygons.front().points == balcony->second.points) {
                        job.balcony_z = job.glue_z = contact->print_z;
                        job.local_balcony = !delegated;
                    }
        bool exclusive_branch_volume = false;
        if (!m_original_branch_slices.empty()) {
            std::unordered_set<const SupportNode*> fully_claimed;
            const auto claims = m_column_contact_sources.find(top);
            if (claims != m_column_contact_sources.end())
                for (const auto &[source, patch] : claims->second)
                    if (area(diff_ex(ExPolygons{source->overhang}, patch)) <= sqr(scale_(0.01)))
                        fully_claimed.insert(source);
            const auto bounds = get_extents(outline);
            size_t exclusive = 0, retained = 0;
            for (const auto &slice : m_original_branch_slices) {
                if (slice.layer >= heights.size()) continue;
                const double z = heights[slice.layer].print_z;
                if (z > schedule.roof_print_z.back() + EPSILON) continue;
                if (z <= schedule.anchor_print_z() + EPSILON) break;
                if (!bounds.inflated(scale_(slice.radius)).contains(slice.center)) continue;
                if (intersection_ex(outline, ExPolygons{ExPolygon(ionian_circle_polygon(slice.center, slice.radius))}).empty())
                    continue;
                // 归属未知的切片同样按本板独占处理：它们整段都落在本板轮廓内，
                // 会随板内分支一起删掉；若不这样，缺少来源记录的板永远退回到
                // 从底板长出的旧树，闪电就不会贴着侧壁生成。
                if (!slice.ownership_known || std::all_of(slice.sources.begin(), slice.sources.end(),
                    [&](const auto *source) { return fully_claimed.count(source) != 0; })) ++exclusive;
                else ++retained;
            }
            exclusive_branch_volume = exclusive > 0 && retained == 0;
            ionian_trace("[IONIAN] platform original routes exclusive=" + std::to_string(exclusive) +
                " retained=" + std::to_string(retained));
        }
        m_shared_platforms.emplace(top, SharedPlatform{std::move(schedule), std::move(outline), std::move(paths),
                                                      std::vector<LayerHeightData>(first_finish, std::next(contact)), exclusive_branch_volume});
    }
    if (rejected)
        m_object->active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
            "MKPSupport: A shared support board did not pass Wave, clearance, or height checks. Inspect the unsupported regions before printing.");
    // Always-on mode summary so a GUI slice can be audited from the log alone.
    size_t wall_rooted_boards = 0;
    for (const auto &entry : m_shared_platforms)
        if (entry.second.exclusive_branch_volume) ++wall_rooted_boards;
    ionian_notice(std::string("[IONIAN] mode straight_trunk=") + (ionian_straight_trunk_enabled() ? "1" : "0") +
        " captured_slices=" + std::to_string(m_original_branch_slices.size()) +
        " shared_platforms=" + std::to_string(m_shared_platforms.size()) +
        " wall_rooted_boards=" + std::to_string(wall_rooted_boards) +
        " fallback_contacts=" + std::to_string(m_normal_fallback_contacts.size()));
}

// Wall and roof deposition does not depend on a column axis. The caller must
// supply an already validated footprint and a fully backed bottom skin.
template<class Emit>
static void emit_ionian_box_shell(PrintObject *object, const IonianPlatformStackSchedule &sched,
                                  const ExPolygons &outline, double resolution, bool reinforce,
                                  const Emit &emit, bool wall_rooted, const ExPolygons *first_layer_backing)
{
    if (sched.walls.count > 0) {
        const Flow flow = support_material_flow(object, sched.walls.layer_height);
        // Keep the physical bead inside the boundary after G-code rounding.
        const double wall_inset = 0.5 * flow.scaled_width() +
            scale_(std::max(0.001, resolution));
        const auto wall_centerlines = offset_ex(outline, -wall_inset, jtRound);
        const ExPolygons interior = offset_ex(outline, -flow.scaled_spacing());
        std::vector<Polygons> outlines(sched.walls.count, to_polygons(outline));
        std::vector<Polygons> roof_load(sched.walls.count);
        Polylines ribs;
        ExPolygons lightning_domain = interior;
        if (reinforce) {
            for (const auto &shell : wall_centerlines) {
                const auto box = get_extents(shell);
                const Point center = box.center();
                if (!shell.contains(center, false)) continue;
                const coord_t reach = std::max(box.size().x(), box.size().y());
                if (reach < 4 * flow.scaled_width()) continue;
                Polylines diagonals;
                // The wiping surface is above the walls, not an XY keepout
                // within this stack. Try rotated pairs only when the wall
                // shape itself interrupts the original ribs.
                for (const int angle : {0, 15, -15, 30, -30, 45}) {
                    Polylines candidate;
                    const double radians = angle * (PI / 180.);
                    const double c = std::cos(radians), s = std::sin(radians);
                    for (const coord_t sign : {coord_t(1), coord_t(-1)}) {
                        const Point delta(coord_t(std::llround(reach * (c - sign * s))),
                                          coord_t(std::llround(reach * (s + sign * c))));
                        auto clipped = intersection_pl(Polyline(Points{center - delta, center + delta}), shell);
                        if (clipped.size() != 1 || clipped.front().length() < 4 * flow.scaled_width()) break;
                        candidate.push_back(std::move(clipped.front()));
                    }
                    if (candidate.size() != 2) continue;
                    if (angle != 0)
                        ionian_trace("[IONIAN] shared board X ribs rotated degrees=" + std::to_string(angle));
                    diagonals = std::move(candidate);
                    break;
                }
                if (diagonals.empty()) continue;
                // The first diagonal owns the junction. Butt the two arms of
                // the second diagonal against its bead instead of crossing it.
                // Clip the second centerline by both bead radii, not just the first bead radius.
                const auto junction = offset(Polylines{diagonals.front()}, float(flow.scaled_width()), jtRound);
                auto arms = diff_pl(diagonals.back(), junction);
                if (arms.size() != 2) continue;
                // Reserve both diagonal beads before moving the main rib into the output.
                lightning_domain = diff_ex(lightning_domain, offset(diagonals, flow.scaled_width(), jtRound));
                ribs.push_back(std::move(diagonals.front()));
                append(ribs, std::move(arms));
            }
        }
        roof_load.back() = to_polygons(lightning_domain);
        if (!ribs.empty())
            ionian_trace("[IONIAN] shared board X ribs paths_per_wall=" + std::to_string(ribs.size()) +
                " wave_z=" + std::to_string(sched.wave_print_z));
        std::unique_ptr<FillLightning::Generator> lightning;
        if (!lightning_domain.empty())
            lightning = std::make_unique<FillLightning::Generator>(object, outlines, roof_load,
                [&] { if (object->print()->canceled()) throw CanceledException(); }, 0.3f);
        std::vector<Polygons> wall_domains(sched.walls.count);
        std::vector<Points> wall_roots(sched.walls.count);
        ExPolygons wall_beads;
        std::unique_ptr<FillLightning::Generator> legacy_lightning;
        if (wall_rooted && lightning && first_layer_backing != nullptr) {
            // Generator boundaries follow the actual wall-toolpath centerline,
            // not the inset void edge. Seed roots just inside that boundary,
            // so the resulting bead still bonds to the already printed wall.
            const auto root_band = offset_ex(wall_centerlines, -scale_(std::max(0.002, resolution)), jtRound);
            wall_beads = diff_ex(outline, offset_ex(wall_centerlines, -0.5 * flow.scaled_width(), jtRound));
            Points roots;
            for (const auto &part : root_band) {
                const auto &pts = part.contour.points;
                for (size_t j = 0; j < pts.size(); ++j) {
                    const auto &a = pts[j];
                    const auto &b = pts[(j+1) % pts.size()];
                    const double length = (b-a).cast<double>().norm();
                    const int samples = std::max(1, int(std::ceil(length / (2. * flow.scaled_width()))));
                    for (int k = 0; k < samples; ++k)
                        roots.emplace_back(a + Point(((b-a).cast<double>() * (double(k)/samples)).cast<coord_t>()));
                }
            }
            if (!roots.empty()) {
                for (size_t i = 0; i < sched.walls.count; ++i) {
                    wall_domains[i] = to_polygons(wall_centerlines);
                    wall_roots[i] = roots;
                }
                legacy_lightning = std::move(lightning);
                lightning = std::make_unique<FillLightning::Generator>(object, wall_domains, roof_load,
                    [&] { if (object->print()->canceled()) throw CanceledException(); }, 0.3f, &wall_roots);
            } else {
                wall_rooted = false;
            }
        }
        std::vector<Polylines> rooted_paths(sched.walls.count);
        if (wall_rooted && legacy_lightning) {
            ExPolygons lower;
            const auto audit_forest = [&](bool carry_roof, bool prune) {
            bool viable = true;
            lower = *first_layer_backing;
            for (auto &paths : rooted_paths) paths.clear();
            const auto rib_beads = union_ex(offset(ribs, 0.5 * flow.scaled_width(), jtRound));
            const auto rib_clearance = offset(ribs, 0.9 * flow.scaled_width(), jtRound);
            for (size_t i = 0; i < sched.walls.count && viable; ++i) {
                if (object->print()->canceled()) throw CanceledException();
                Polylines pending;
                const auto &layer = lightning->getTreesForLayer(carry_roof ? sched.walls.count - 1 : i);
                for (const auto &line : layer.convertToLines(wall_domains[i], 0)) {
                    auto pieces = rib_clearance.empty() ? Polylines{line} : diff_pl(line, rib_clearance);
                    for (auto &piece : pieces)
                        if (piece.length() > flow.scaled_width()) pending.push_back(std::move(piece));
                }
                ExPolygons connected = wall_beads;
                ExPolygons printed = union_ex(wall_beads, rib_beads);
                const auto backing = offset_ex(lower, 0.5 * flow.scaled_width(), jtRound);
                const auto backing_contours = to_polygons(backing);
                for (bool progress = true; progress && !pending.empty();) {
                    progress = false;
                    for (auto it = pending.begin(); it != pending.end();) {
                        if (prune) {
                            double missing = 0.;
                            for (const auto &part : diff_pl(*it, backing_contours)) missing += part.length();
                            if (missing > scale_(std::max(0.001, resolution))) { ++it; continue; }
                        }
                        const auto bead = union_ex(offset(Polylines{*it}, 0.5 * flow.scaled_width(), jtRound));
                        if (intersection_ex(bead, connected).empty()) { ++it; continue; }
                        connected = union_ex(connected, bead);
                        printed = union_ex(printed, bead);
                        rooted_paths[i].push_back(std::move(*it));
                        it = pending.erase(it);
                        progress = true;
                    }
                }
                const auto supported = intersection_pl(rooted_paths[i], to_polygons(backing));
                const auto length = [](const Polylines &lines) {
                    double sum = 0.;
                    for (const auto &line : lines) sum += line.length();
                    return sum;
                };
                const double unsupported = length(rooted_paths[i]) - length(supported);
                viable = (prune || pending.empty()) && !rooted_paths[i].empty() && unsupported <= scale_(resolution);
                ionian_trace("[IONIAN] enclosure wall-rooted lines=" + std::to_string(rooted_paths[i].size()) +
                    " rejected_disconnected=" + std::to_string(pending.size()) +
                    " unsupported_mm=" + std::to_string(unscale_(unsupported)));
                lower = std::move(printed);
            }
            if (viable) {
                // Reject a forest that is rooted but leaves an excessive open
                // bay for the first roof layer. Check its actual extrusion
                // centerlines along the same direction used during emission.
                const Flow roof = support_material_flow(object, object->config().layer_height.value);
                std::unique_ptr<Fill> filler(Fill::new_from_type(ipRectilinear));
                filler->set_bounding_box(get_extents(outline));
                filler->spacing = roof.spacing();
                filler->angle = 0.f;
                ExtrusionEntityCollection roof_paths;
                for (const auto &poly : outline)
                    make_perimeter_and_infill(roof_paths.entities, poly, 1, roof,
                        erSupportMaterial, filler.get(), 1., false, scale_(std::max(0.001, resolution)));
                const auto backing = offset_ex(lower, 0.5 * roof.scaled_width(), jtRound);
                const auto max_span = scale_(object->config().max_bridge_length.value > 0.
                    ? object->config().max_bridge_length.value : 30.);
                const auto anchors = offset_ex(backing, scale_(std::max(0.001, resolution)), jtRound);
                Polylines lines;
                roof_paths.collect_polylines(lines);
                for (const auto &line : lines) {
                    const auto unsupported = diff_pl(line, to_polygons(backing));
                    for (const auto &span : unsupported)
                        if (span.length() > max_span ||
                            (span.length() > roof.scaled_width() &&
                             (!is_inside_ex(anchors, span.points.front()) ||
                              !is_inside_ex(anchors, span.points.back()))))
                            viable = false;
                }
                if (!viable) ionian_trace("[IONIAN] rooted lightning cannot carry first roof layer");
            }
            return viable;
            };
            const bool sparse = audit_forest(false, false);
            const bool carried = !sparse && audit_forest(true, true);
            const bool viable = sparse || carried;
            if (carried) ionian_trace("[IONIAN] enclosure uses vertically backed roof forest");
            if (!viable) {
                wall_rooted = false;
                lightning = std::move(legacy_lightning);
                ionian_trace("[IONIAN] enclosure wall-rooted stack rejected; keeping legacy Lightning");
            } else {
                ionian_trace("[IONIAN] enclosure wall-rooted stack accepted layers=" + std::to_string(rooted_paths.size()));
            }
        }
        for (size_t i = 0; i < sched.walls.count; ++i) {
            auto paths = std::make_unique<ExtrusionEntityCollection>();
            paths->no_sort = true;
            auto layer_centerlines = wall_centerlines;
            _make_loops(paths->entities, layer_centerlines, erSupportMaterial, 1, flow);
            extrusion_entities_append_paths(paths->entities, ribs, erSupportMaterial,
                float(flow.mm3_per_mm()), flow.width(), flow.height());
            if (wall_rooted && legacy_lightning) {
                extrusion_entities_append_paths(paths->entities, rooted_paths[i], erSupportMaterial,
                    float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));
            } else if (lightning) {
                const auto &branch_layer = lightning->getTreesForLayer(i);
                for (const auto &poly : lightning_domain) {
                    auto lines = branch_layer.convertToLines(to_polygons(poly), 0);
                    extrusion_entities_append_paths(paths->entities, lines, erSupportMaterial,
                        float(flow.mm3_per_mm()), float(flow.width()), float(flow.height()));
                }
            }
            emit(sched.walls.print_z[i], flow, outline, std::move(paths));
        }
    }

    const Flow roof = support_material_flow(object, object->config().layer_height.value);
    std::unique_ptr<Fill> filler(Fill::new_from_type(ipRectilinear));
    filler->set_bounding_box(get_extents(outline));
    filler->spacing = roof.spacing();
    for (size_t i = 0; i < sched.roof_print_z.size(); ++i) {
        filler->angle = float((i % 2) * M_PI / 2.);
        auto paths = std::make_unique<ExtrusionEntityCollection>();
        paths->no_sort = true;
        for (const auto &poly : outline)
            make_perimeter_and_infill(paths->entities, poly, 1, roof,
                erSupportMaterial, filler.get(), 1., false,
                scale_(std::max(0.001, resolution)));
        emit(sched.roof_print_z[i], roof, outline, std::move(paths));
    }
}

void IonianSupport::emit_shared_platforms()
{
    if (m_shared_platforms.empty())
        return;
    auto &layers = m_object->support_layers();
    auto &config = m_object->config();
    std::map<double, SupportLayer*> layer_by_z;
    for (auto *layer : layers)
        layer_by_z.emplace(layer->print_z, layer);
    const auto emit = [&](double z, const Flow &flow, const ExPolygons &outline,
                          std::unique_ptr<ExtrusionEntityCollection> paths) {
        if (paths->empty())
            return;
        const auto pos = layer_by_z.lower_bound(z - EPSILON);
        SupportLayer *layer = nullptr;
        if (pos != layer_by_z.end() && std::abs(pos->first - z) <= EPSILON) {
            layer = pos->second;
        } else {
            layer = m_object->add_support_layer(int(layers.size()), 0, flow.height(), z);
            layer_by_z.emplace(z, layer);
        }
        append(layer->lslices, outline);
        append(layer->support_islands, outline);
        layer->support_fills.entities.push_back(paths.release());
    };
    for (const auto &entry : m_shared_platforms) {
        const auto &board = entry.second;
        if (m_object->print()->canceled()) throw CanceledException();
        const auto &sched = board.schedule;
        const auto &outline = board.footprint;
        ionian_trace("[IONIAN] shared board emission anchor_z=" + std::to_string(sched.anchor_print_z()) +
            " wave_z=" + std::to_string(sched.wave_print_z) + " walls=" + std::to_string(sched.walls.count) +
            " wall_h=" + std::to_string(sched.walls.layer_height) + " roof=" +
            std::to_string(sched.roof_print_z.size()) + " roof_top_z=" + std::to_string(sched.roof_print_z.back()));
        const Flow wave_base = support_material_flow(m_object, sched.wave_layer_height);
        const Flow wave = wave_base.with_width(float(config.ionian_wave_line_width.get_abs_value(wave_base.nozzle_diameter())));
        auto skin = std::make_unique<ExtrusionEntityCollection>();
        skin->no_sort = true;
        // Native Wave generates the cantilever, not the material directly
        // above its seed. Close that part of the bottom with supported fill.
        auto seed = ExPolygons{};
        const auto anchor = layer_by_z.lower_bound(sched.anchor_print_z() - EPSILON);
        if (anchor != layer_by_z.end() && std::abs(anchor->first - sched.anchor_print_z()) <= EPSILON) {
            const auto actual = union_ex(anchor->second->support_fills.polygons_covered_by_width());
            seed = intersection_ex(outline, actual);
        }
        if (!seed.empty()) {
            std::unique_ptr<Fill> filler(Fill::new_from_type(ipRectilinear));
            filler->set_bounding_box(get_extents(seed));
            filler->spacing = wave_base.spacing();
            FillParams params;
            params.density = 1.;
            params.dont_adjust = true;
            fill_expolygons_generate_paths(skin->entities, seed, filler.get(), params, erSupportMaterial, wave_base);
        }
        const bool has_printed_seed = !skin->empty();
        for (const auto &line : board.wave) {
            auto path = std::make_unique<ExtrusionPathIonianWave>(wave.mm3_per_mm(), wave.width(), wave.height(),
                config.ionian_wave_speed.value, config.ionian_wave_fan.value);
            path->polyline = Polyline3(line);
            skin->entities.push_back(path.release());
        }
        if (!has_printed_seed) {
            record_column_fallback(*entry.first);
            ionian_trace("[IONIAN] board emission rejected: no printed column beneath Wave at z=" +
                         std::to_string(sched.wave_print_z));
            if (auto balcony = m_column_balcony.find(entry.first); balcony != m_column_balcony.end())
                for (auto *layer : layers) {
                    auto &jobs = layer->glue_jobs;
                    jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [&](const auto &job) {
                        return !job.balcony_polygons.empty() && job.balcony_polygons.front().points == balcony->second.points;
                    }), jobs.end());
                }
            m_object->active_step_add_warning(PrintStateBase::WarningLevel::CRITICAL,
                "MKPSupport: A shared board has no printed column backing on the preceding layer.");
            continue;
        }
        const bool wall_rooted = board.exclusive_branch_volume;
        const auto wave_backing = wall_rooted ? union_ex(skin->polygons_covered_by_width()) : ExPolygons{};
        emit(sched.wave_print_z, wave, outline, std::move(skin));

        // 支撑板封顶层（ionian_board_roof_layers）：墙顶到接触面之间预留的这几层必须补成
        // 实心，否则接触面下面直接悬空。原树在这几层可能还留着旧路径，只补没被覆盖的部分。
        {
            const Flow roof_flow = support_material_flow(m_object, m_object->config().layer_height.value);
            std::unique_ptr<Fill> roof_filler(Fill::new_from_type(ipRectilinear));
            roof_filler->set_bounding_box(get_extents(outline));
            roof_filler->spacing = roof_flow.spacing();
            for (size_t ri = 0; ri < sched.roof_print_z.size(); ++ri) {
                ExPolygons covered;
                const auto at = layer_by_z.lower_bound(sched.roof_print_z[ri] - EPSILON);
                if (at != layer_by_z.end() && std::abs(at->first - sched.roof_print_z[ri]) <= EPSILON)
                    covered = union_ex(at->second->support_fills.polygons_covered_by_width());
                ExPolygons to_fill = diff_ex(outline, covered);
                if (to_fill.empty()) continue;
                roof_filler->angle = float((ri % 2) * M_PI / 2.);
                auto paths = std::make_unique<ExtrusionEntityCollection>();
                paths->no_sort = true;
                for (const auto &poly : to_fill)
                    make_perimeter_and_infill(paths->entities, poly, 1, roof_flow,
                        erSupportMaterial, roof_filler.get(), 1., false,
                        scale_(std::max(0.001, m_print_config->resolution.value)));
                ionian_notice("[IONIAN] board roof fill z=" + std::to_string(sched.roof_print_z[ri]) +
                    " layers=" + std::to_string(sched.roof_print_z.size()) +
                    " area_mm2=" + std::to_string(area(to_fill) / sqr(scale_(1.))));
                emit(sched.roof_print_z[ri], roof_flow, to_fill, std::move(paths));
            }
            // 封顶层和接触面之间还可能夹着半层：按支撑层高等补满，接触面下面不能再空。
            const double roof_top = sched.roof_print_z.empty() ? 0. : sched.roof_print_z.back();
            const double contact_bottom = board.finish_layers.empty() ? roof_top : board.finish_layers.front().print_z;
            for (double z = roof_top + sched.walls.layer_height; z < contact_bottom - EPSILON;
                 z += sched.walls.layer_height) {
                ExPolygons covered;
                const auto at = layer_by_z.lower_bound(z - EPSILON);
                if (at != layer_by_z.end() && std::abs(at->first - z) <= EPSILON)
                    covered = union_ex(at->second->support_fills.polygons_covered_by_width());
                ExPolygons to_fill = diff_ex(outline, covered);
                if (to_fill.empty()) continue;
                auto paths = std::make_unique<ExtrusionEntityCollection>();
                paths->no_sort = true;
                for (const auto &poly : to_fill)
                    make_perimeter_and_infill(paths->entities, poly, 1, roof_flow,
                        erSupportMaterial, roof_filler.get(), 1., false,
                        scale_(std::max(0.001, m_print_config->resolution.value)));
                ionian_notice("[IONIAN] board roof gap fill z=" + std::to_string(z) +
                    " area_mm2=" + std::to_string(area(to_fill) / sqr(scale_(1.))));
                emit(z, roof_flow, to_fill, std::move(paths));
            }
        }

// BOX-DISABLED:         if (ionian_box_enclosure_enabled())
// BOX-DISABLED:             emit_ionian_box_shell(m_object, sched, outline, m_print_config->resolution.value,
// BOX-DISABLED:                                  m_column_span_poly.count(entry.first) != 0, emit,
// BOX-DISABLED:                                  wall_rooted, &wave_backing);
        if (wall_rooted) {
            // Branch-shaped enclosure: a closed wall ring follows the original
            // tree cross-section on every layer, the enclosed branch is removed,
            // and the void is filled with lightning rooted on that ring.
            const Flow wall_flow = support_material_flow(m_object, sched.walls.layer_height);
            const double gap = scale_(0.2);
            const auto &heights = m_ts_data->layer_heights;
            const auto bounds = get_extents(outline);
            {
                double min_z = std::numeric_limits<double>::max(), max_z = -std::numeric_limits<double>::max();
                size_t total = 0, near = 0, near_entities = 0;
                for (auto *l : layers) {
                    min_z = std::min(min_z, l->print_z);
                    max_z = std::max(max_z, l->print_z);
                    total += l->support_fills.entities.size();
                    if (std::abs(l->print_z - sched.walls.print_z.front()) <= 1.5) {
                        ++near;
                        near_entities += l->support_fills.entities.size();
                    }
                }
                ionian_notice("[IONIAN] enclosure diag support_layers=" + std::to_string(layers.size()) +
                    " min_z=" + std::to_string(min_z) + " max_z=" + std::to_string(max_z) +
                    " entities_total=" + std::to_string(total) +
                    " wall_z0=" + std::to_string(sched.walls.print_z.front()) +
                    " wall_z_last=" + std::to_string(sched.walls.print_z.back()) +
                    " near_layers=" + std::to_string(near) + " near_entities=" + std::to_string(near_entities));
            }            std::vector<ExPolygons> void_areas(sched.walls.count);
            std::vector<ExPolygons> ring_lines(sched.walls.count);
            size_t layers_with_branch = 0;
            for (size_t i = 0; i < sched.walls.count; ++i) {
                const double z = sched.walls.print_z[i];
                ExPolygons branch;
                const double band = sched.walls.layer_height + EPSILON;
                for (const auto &slice : m_original_branch_slices) {
                    if (slice.layer >= heights.size()) continue;
                    if (std::abs(heights[slice.layer].print_z - z) > band) continue;
                    if (!bounds.inflated(scale_(slice.radius)).contains(slice.center)) continue;
                    branch.emplace_back(ionian_circle_polygon(slice.center, slice.radius));
                }
                // 2026-11-30: the enclosure must follow the merged trunk, i.e.
                // the union of the original tree cross-section AND the Ionian
                // column cross-section sampled on the same tilted axis. Without
                // the column term the wall drifts away from the shaft it is
                // supposed to enclose.
                {
                    const SupportNode *top = entry.first;
                    const Point axis_at_z = ionian_column_center_at(*top, z);
                    branch.emplace_back(ionian_circle_polygon(axis_at_z, ionian_column_radius(*top)));
                }
                branch = intersection_ex(union_ex(branch), outline);
                if (branch.empty()) continue;
                if (i == 0 || i + 1 == sched.walls.count)
                    ionian_notice("[IONIAN] branch enclosure probe layer=" + std::to_string(i) +
                        " z=" + std::to_string(z) + " circles=" + std::to_string(branch.size()));
                void_areas[i] = offset_ex(branch, gap, jtRound);
                ring_lines[i] = offset_ex(branch, gap + 0.5 * wall_flow.scaled_width(), jtRound);
                ++layers_with_branch;
            }
            {
                std::string grid;
                for (auto *l : layers) {
                    if (l->print_z < 16.5 || l->print_z > 21.5) continue;
                    grid += " [" + std::to_string(l->print_z) + ":" + std::to_string(l->area_groups.size()) +
                        "/" + std::to_string(l->support_fills.entities.size()) + "]";
                }
                ionian_notice("[IONIAN] support grid" + grid);
                std::string obj;
                for (const Layer *l : m_object->layers()) {
                    if (l->print_z < 16.5 || l->print_z > 21.5) continue;
                    obj += " " + std::to_string(l->print_z);
                }
                ionian_notice("[IONIAN] object layers" + obj);
            }
            if (layers_with_branch > 0) {                // The generator only sees the layers that actually contain a
                // branch slice; empty layers are skipped instead of fed as
                // zero-area domains.
                std::vector<size_t> used;
                for (size_t i = 0; i < sched.walls.count; ++i)
                    if (!void_areas[i].empty() && !ring_lines[i].empty()) used.push_back(i);
                std::vector<Polygons> domains(used.size()), roof_load(used.size());
                std::vector<Points> roots_by_layer(used.size());
                for (size_t u = 0; u < used.size(); ++u) {
                    const size_t i = used[u];
                    domains[u] = to_polygons(void_areas[i]);
                    roof_load[u] = domains[u];
                    for (const auto &part : void_areas[i]) {
                        const auto &pts = part.contour.points;
                        for (size_t j = 0; j < pts.size(); ++j) {
                            const auto &a = pts[j];
                            const auto &b = pts[(j + 1) % pts.size()];
                            const double len = (b - a).cast<double>().norm();
                            const int samples = std::max(1, int(std::ceil(len / (2. * wall_flow.scaled_width()))));
                            for (int k = 0; k < samples; ++k)
                                roots_by_layer[u].emplace_back(a + Point(((b - a).cast<double>() * (double(k) / samples)).cast<coord_t>()));
                        }
                    }
                }
                FillLightning::Generator forest(m_object, domains, roof_load,
                    [&] { if (m_object->print()->canceled()) throw CanceledException(); }, 0.3f, &roots_by_layer);
                // Drop the enclosed branch: only entities fully inside the void
                // of their own layer belong to the replaced tree.
                size_t removed = 0, scanned = 0;
                const double layer_band = 0.5 * sched.walls.layer_height + EPSILON;
                for (size_t i = 0; i < sched.walls.count; ++i) {
                    if (void_areas[i].empty()) continue;
                    // Support layers sit on the tree grid; take the nearest one
                    // inside the wall layer band instead of demanding an exact z.
                    SupportLayer *target_layer = nullptr;
                    double best = std::numeric_limits<double>::max();
                    for (auto *layer : layers) {
                        const double dz = std::abs(layer->print_z - sched.walls.print_z[i]);
                        if (dz < best) { best = dz; target_layer = layer; }
                    }
                    if (i == 0 && target_layer != nullptr)
                        ionian_notice("[IONIAN] enclosure diag nearest layer dz=" + std::to_string(best) +
                            " entities=" + std::to_string(target_layer->support_fills.entities.size()) +
                            " area_groups=" + std::to_string(target_layer->area_groups.size()) +
                            " islands=" + std::to_string(target_layer->support_islands.size()) +
                            " base=" + std::to_string(target_layer->base_areas.size()) +
                            " roof=" + std::to_string(target_layer->roof_areas.size()) +
                            " floor=" + std::to_string(target_layer->floor_areas.size()) +
                            " void_polys=" + std::to_string(void_areas[i].size()) +
                            " ring_polys=" + std::to_string(ring_lines[i].size()));
                    if (target_layer == nullptr || best > layer_band) continue;

                    auto &entities = target_layer->support_fills.entities;
                    scanned += entities.size();
                    const auto allowed = void_areas[i];
                    entities.erase(std::remove_if(entities.begin(), entities.end(), [&](const ExtrusionEntity *entity) {
                        auto bead = entity->polygons_covered_by_width();
                        if (bead.empty() || !get_extents(allowed).overlap(get_extents(bead))) return false;
                        const auto outside = diff_ex(union_ex(bead), allowed);
                        if (!outside.empty() && area(outside) > sqr(scale_(0.01))) return false;
                        ++removed;
                        return true;
                    }), entities.end());
                }
                size_t ring_solid_layers = 0;
                for (size_t u = 0; u < used.size(); ++u) {
                    const size_t i = used[u];
                    if (ring_lines[i].empty()) continue;
                    auto paths = std::make_unique<ExtrusionEntityCollection>();
                    paths->no_sort = true;
                    // 圈闭墙体只要一层：两圈会在支撑板内部多出一整圈多余的墙。
                    _make_loops(paths->entities, ring_lines[i], erSupportMaterial, 1, wall_flow);
                    const auto &tree = forest.getTreesForLayer(u);
                    for (const auto &poly : void_areas[i]) {
                        auto lines = tree.convertToLines(to_polygons(poly), 0);
                        if (lines.empty()) {
                            // 窄空腔里闪电会被整棵剪掉；圈内不能因此空着，改实心补齐。
                            std::unique_ptr<Fill> solid(Fill::new_from_type(ipRectilinear));
                            solid->set_bounding_box(get_extents(poly));
                            solid->spacing = wall_flow.spacing();
                            solid->angle = float((i % 2) ? M_PI / 2. : 0.);
                            FillParams solid_params;
                            solid_params.density = 1.;
                            ExPolygons one{poly};
                            fill_expolygons_generate_paths(paths->entities, one, solid.get(), solid_params,
                                erSupportMaterial, wall_flow,
                                scale_(std::max(0.001, m_print_config->resolution.value)));
                            ++ring_solid_layers;
                        } else {
                            extrusion_entities_append_paths(paths->entities, lines, erSupportMaterial,
                                float(wall_flow.mm3_per_mm()), float(wall_flow.width()), float(wall_flow.height()));
                        }
                    }
                    emit(sched.walls.print_z[i], wall_flow, outline, std::move(paths));
                }
                size_t wall_paths = 0, lightning_paths = 0;
                for (size_t u = 0; u < used.size(); ++u) {
                    const size_t i = used[u];
                    wall_paths += ring_lines[i].size();

                    const auto &tree = forest.getTreesForLayer(u);
                    for (const auto &poly : void_areas[i])
                        lightning_paths += tree.convertToLines(to_polygons(poly), 0).size();
                }
                ionian_notice("[IONIAN] branch enclosure wall layers=" + std::to_string(layers_with_branch) +
                    " scanned_entities=" + std::to_string(scanned) +
                    " removed_branch_entities=" + std::to_string(removed) +
                    " ring_polys=" + std::to_string(wall_paths) +
                    " lightning_paths=" + std::to_string(lightning_paths) +
                    " ring_solid_layers=" + std::to_string(ring_solid_layers));
            }
        }

        std::unique_ptr<Fill> filler(Fill::new_from_type(ipRectilinear));
        filler->set_bounding_box(get_extents(outline));
        for (size_t i = 0; i < board.finish_layers.size(); ++i) {
            const auto &height = board.finish_layers[i];
            const auto pos = layer_by_z.lower_bound(height.print_z - EPSILON);
            ExPolygons occupied;
            const SupportLayer::GlueJob *return_job = nullptr;
            if (pos != layer_by_z.end() && std::abs(pos->first - height.print_z) <= EPSILON) {
                const auto *layer = pos->second;
                if (const auto balcony = m_column_balcony.find(entry.first); balcony != m_column_balcony.end()) {
                    const auto job = std::find_if(layer->glue_jobs.begin(), layer->glue_jobs.end(), [&](const auto &candidate) {
                        return candidate.local_balcony && std::abs(candidate.balcony_z - height.print_z) <= EPSILON &&
                            !candidate.balcony_polygons.empty() &&
                            candidate.balcony_polygons.front().points == balcony->second.points;
                    });
                    if (job != layer->glue_jobs.end())
                        return_job = &*job;
                }
                // Keep the stock contact surface and fill only the rest of the
                // common board, with no perimeter along the join.
                append(occupied, layer->roof_areas);
                append(occupied, layer->roof_1st_layer);
                append(occupied, layer->base_areas);
                append(occupied, layer->floor_areas);
            }
            auto exposed = diff_ex(outline, union_ex(occupied));
            if (exposed.empty())
                continue;
            const Flow flow = support_material_flow(m_object, height.height);
            FillParams params;
            params.density = 1.;
            params.dont_adjust = return_job == nullptr;
            filler->spacing = flow.spacing();
            filler->angle = float((i % 2) * M_PI / 2.);
            if (return_job != nullptr) {
                // Run the solid backing parallel to the return sweep's chords.
                // Keep normal contact paths and their ownership unchanged.
                const Vec2d &toward = return_job->toward_model;
                filler->angle = float(std::atan2(toward.x(), -toward.y()));
                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr)
                    ionian_trace("[IONIAN] return backing z=" + std::to_string(height.print_z) +
                        " fill_angle_rad=" + std::to_string(filler->angle) +
                        " exposed_mm2=" + std::to_string(area(exposed) / sqr(scale_(1.))));
            }
            if (return_job != nullptr && pos != layer_by_z.end()) {
                auto &entities = pos->second->support_fills.entities;
                // Replace only whole interface entities owned by this board.
                // Adjacent native support or another board must remain untouched.
                const auto bounds = get_extents(outline);
                const auto allowed = offset_ex(outline, scale_(std::max(0.001, m_print_config->resolution.value)), jtRound);
                const auto allowed_polys = to_polygons(allowed);
                const auto outline_polys = to_polygons(outline);
                std::set<const ExtrusionEntity*> replace;
                Polygons untouched;
                for (const auto *entity : entities) {
                    auto bead = entity->polygons_covered_by_width();
                    if (bead.empty() || !bounds.overlap(get_extents(bead))) continue;
                    if (entity->role() == erSupportMaterialInterface &&
                        !intersection(bead, outline_polys).empty() && diff(bead, allowed_polys).empty())
                        replace.insert(entity);
                    else append(untouched, std::move(bead));
                }
                if (!replace.empty()) {
                    auto merged = std::make_unique<ExtrusionEntityCollection>();
                    merged->no_sort = true;
                    auto common = outline;
                    fill_expolygons_generate_paths(merged->entities, common, filler.get(), params,
                        erSupportMaterialInterface, flow, scale_(std::max(0.001, m_print_config->resolution.value)));
                    if (!merged->empty() && intersection(merged->polygons_covered_by_width(), untouched).empty()) {
                        entities.erase(std::remove_if(entities.begin(), entities.end(), [&](auto *entity) {
                            if (!replace.count(entity)) return false;
                            delete entity;
                            return true;
                        }), entities.end());
                        emit(height.print_z, flow, outline, std::move(merged));
                        ionian_trace("[IONIAN] continuous balcony finish z=" + std::to_string(height.print_z));
                        continue;
                    }
                }
            }
            // 接触层这块板面本身已经有支撑面，剩下的“外圈”也必须用支撑面补齐，
            // 否则支撑面会在板缘处整排回缩，露出底下的普通支撑。
            const bool layer_has_interface = pos != layer_by_z.end() &&
                (!pos->second->roof_areas.empty() || !pos->second->roof_1st_layer.empty());
            auto paths = std::make_unique<ExtrusionEntityCollection>();
            paths->no_sort = true;
            fill_expolygons_generate_paths(paths->entities, exposed, filler.get(), params,
                layer_has_interface ? erSupportMaterialInterface : erSupportMaterial, flow);
            emit(height.print_z, flow, exposed, std::move(paths));
        }
    }
    std::stable_sort(layers.begin(), layers.end(), [](const auto *a, const auto *b) { return a->print_z < b->print_z; });
    for (size_t i = 0; i < layers.size(); ++i) {
        layers[i]->set_id(i);
        layers[i]->lower_layer = i > 0 ? layers[i - 1] : nullptr;
        layers[i]->upper_layer = i + 1 < layers.size() ? layers[i + 1] : nullptr;
    }
}

// Native cantilevered skin is planar; it must never grow down the shaft.
Polylines IonianSupport::plan_wave_skin(const ApronRegion &region, size_t object_layer, double z,
                                       double layer_height, const Polygons &ordinary_beads, const ExPolygon &contact, bool keep_all_backed_components,
                                       const std::function<bool(Polylines &, const Polygons &)> &accept, const Polygons *debug_seed_beads) const
{
    const bool use_kaiser = m_object->config().ionian_wave_algorithm.value == IonianWaveAlgorithm::Kaiser;
    const std::string method = use_kaiser ? "Kaiser LaSO" : "Andersons";
    WaveOverhangsKaiser::KaiserGenerator kaiser;
    const auto reject = [&](const char *reason) -> Polylines {
        ionian_trace("[IONIAN] " + method + " wave rejected: " + reason + " z=" + std::to_string(z));
        return {};
    };
    if (region.head.empty() || region.target.empty() || m_object->print()->canceled())
        return {};
    const Flow support_flow = support_material_flow(m_object, layer_height);
    const auto width_mm = float(m_object->config().ionian_wave_line_width.get_abs_value(support_flow.nozzle_diameter()));
    if (width_mm < support_flow.height())
        return reject("configured wave width below layer height");
    const Flow flow = support_flow.with_width(width_mm);
    const double width = flow.width();
    const double scaled_resolution = scale_(std::max(0.001, m_print_config->resolution.value));
    const Polygons shaft = to_polygons(region.head);
    const auto &collision = m_ts_data->get_collision(0., object_layer);
    auto clearance = diff(offset(ExPolygons{m_machine_border}, -scale_(width * 0.5)),
        offset(collision, scale_(width * 0.5)));
    Polygons normal_boundary;
    if (!ordinary_beads.empty()) {
        normal_boundary = offset(union_ex(ordinary_beads), scale_(width * 0.5) + scaled_resolution, jtRound);
        clearance = diff(clearance, normal_boundary);
        ionian_trace("[IONIAN] reserving ordinary beads in Wave slab z=" + std::to_string(z));
    }
    ExPolygons footprint = region.target;
    append(footprint, region.head);
    // Wave takes a physical outline. Keep the separate centreline mask for final extrusion.
    const auto physical_clearance = diff_ex(ExPolygons{m_machine_border}, collision);
    auto domain = intersection_ex(union_ex(footprint), physical_clearance);
    if (!ordinary_beads.empty()) {
        // Reserve the full bead envelope in the native generator's domain.
        // An obstacle can sit outside the board but still reach a boundary track.
        const auto before = area(domain);
        domain = diff_ex(domain, normal_boundary);
        ionian_trace("[IONIAN] Wave domain centerline exclusion mm2=" +
            std::to_string((before - area(domain)) / sqr(scale_(1.))));
    }
    auto rooted = std::find_if(domain.begin(), domain.end(), [&](const ExPolygon &area) {
        return area.contains(region.axis, false);
    });
    if (rooted == domain.end() && region.allow_clipped_axis) {
        // The manual axis is a placement reference, not printed material.
        // Follow the collision-clear component with the most surviving anchor.
        double max_backing = 0.;
        for (auto it = domain.begin(); it != domain.end(); ++it) {
            const double backing = area(intersection_ex(ExPolygons{*it}, region.head));
            if (backing > max_backing) {
                max_backing = backing;
                rooted = it;
            }
        }
        if (rooted != domain.end())
            ionian_trace("[IONIAN] Wave rooted on clipped manual capital backing_mm2=" +
                std::to_string(max_backing / sqr(scale_(1.))));
    }
    if (rooted == domain.end())
        return reject("no rooted collision-clear skin");
    if (keep_all_backed_components) {
        // An ordinary regional contact can contain several footprints on
        // the same slab. A region is a candidate only if it has its own seed.
        const auto unbacked = [&](const ExPolygon &part) {
            return intersection_ex(ExPolygons{part}, region.head).empty();
        };
        domain.erase(std::remove_if(domain.begin(), domain.end(), unbacked), domain.end());
        if (domain.empty()) return reject("no backed ordinary Wave component");
    } else {
        domain = ExPolygons{*rooted};
    }
    const auto try_pitch = [&](double pitch_scale, double seed_inset_fraction = 0.) -> Polylines {
        // Kaiser takes overlap rather than a fixed spacing in its native API.
        const double native_overlap = kaiser.overlap;
        kaiser.overlap = 1. - (1. - native_overlap) * pitch_scale;
        Polylines paths;
        const auto generate = [&](auto params, auto &&call) {
            params.overhang_flow = flow;
            params.line_width = flow.width();
            // Preserve the upstream pitch when the selected bead can sustain it.
            // Narrow beads need real overlap with the preceding unsupported wave.
            params.line_spacing = std::min(IonianNativeWaveProfile::line_spacing_mm, double(flow.spacing())) * pitch_scale;
            params.scaled_resolution = scaled_resolution;
            return call(params).paths;
        };
        auto groups = use_kaiser
            ? generate(WaveOverhangsKaiser::CommonParams{}, [&](const auto &params) {
                  return kaiser.generate(domain, shaft, params);
              })
            : generate(WaveOverhangs::CommonParams{}, [&](const auto &params) {
                  if (seed_inset_fraction > 0.) {
                      const auto seed = offset(shaft, -scale_(params.line_spacing * seed_inset_fraction), jtRound);
                      if (!seed.empty())
                          return WaveOverhangs::generate(domain, seed, params);
                  }
                  return WaveOverhangs::generate(domain, shaft, params);
              });
        for (const auto &group : groups)
            for (const auto &path : group) {
                Polyline line;
                for (const auto &point : path.polyline.points)
                    line.points.push_back(point.to_point());
                if (line.points.size() >= 2)
                    paths.push_back(std::move(line));
            }
        if (paths.empty())
            return reject("no outward skin wave");
        const bool debug_wave = std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr;
        const auto outside = diff_pl(paths, clearance);
        if (debug_wave) {
            auto raw_coverage = offset(paths, scale_(width * 0.5), jtRound, scaled_resolution, etOpenRound);
            polygons_append(raw_coverage, shaft);
            const auto raw_gaps = diff_ex(region.target, union_(raw_coverage));
            const auto raw_wide_gaps = offset_ex(raw_gaps, -scale_(width * 0.30));
            ionian_trace("[IONIAN] " + method + " pitch=" + std::to_string(pitch_scale) +
                " seed_inset=" + std::to_string(seed_inset_fraction) + " phase=" + std::to_string(use_kaiser ? kaiser.first_step_fraction : 1.) + " raw uncovered mm2=" + std::to_string(area(raw_gaps) / sqr(scale_(1.))) +
                " raw wide gaps=" + std::to_string(raw_wide_gaps.size()) +
                " outside tracks=" + std::to_string(outside.size()));
        }
        if (!outside.empty() || (keep_all_backed_components && domain.size() > 1)) {
            Polylines safe_paths;
            for (auto &path : paths) {
                if (m_object->print()->canceled()) return {};
                if (diff_pl(path, clearance).empty()) {
                    safe_paths.push_back(std::move(path));
                    continue;
                }
                auto fragments = intersection_pl(path, clearance);
                restore_source_path_order(path, fragments);
                append(safe_paths, std::move(fragments));
            }
            if (safe_paths.empty() || !diff_pl(safe_paths, clearance).empty())
                return reject("no safe native wave after clipping");
            // Clipping may disconnect a wave from its seed. Each emitted track must
            // still have positive-area bead overlap with the head or earlier tracks.
            struct BackingTrack { Polygons area; BoundingBox bounds; };
            std::vector<BackingTrack> backing;
            backing.reserve(safe_paths.size() + 1);
            backing.push_back({shaft, get_extents(shaft)});
            Polylines anchored;
            anchored.reserve(safe_paths.size());
            const auto accept_anchored = [&](Polyline &path) {
                auto bead = offset(Polylines{path}, scale_(width * 0.5), jtRound, scaled_resolution, etOpenRound);
                if (bead.empty()) return false;
                const auto bounds = get_extents(bead);
                // Positive overlap with the union is equivalent to positive
                // overlap with at least one contributing track. Keep each
                // track's full contour and holes; reject via bounds first.
                if (std::none_of(backing.rbegin(), backing.rend(), [&](const BackingTrack &track) {
                        return bounds.overlap(track.bounds) && !intersection(bead, track.area).empty();
                    })) return false;
                backing.push_back({std::move(bead), bounds});
                anchored.push_back(std::move(path));
                return true;
            };
            std::vector<size_t> deferred;
            for (size_t i = 0; i < safe_paths.size(); ++i) {
                if (m_object->print()->canceled()) return {};
                if (!accept_anchored(safe_paths[i]) && keep_all_backed_components)
                    deferred.push_back(i);
            }
            // A clipped fragment can precede its anchor in native output order.
            // Try once in reverse dependency order; never emit unanchored paths.
            if (!anchored.empty()) {
                const auto before = anchored.size();
                for (auto it = deferred.rbegin(); it != deferred.rend(); ++it) {
                    if (m_object->print()->canceled()) return {};
                    accept_anchored(safe_paths[*it]);
                }
                if (anchored.size() != before)
                    ionian_trace("[IONIAN] Wave recovered deferred anchored fragments=" +
                        std::to_string(anchored.size() - before));
            }
            if (anchored.empty())
                return reject("clipped native wave lost its anchor");
            if (debug_wave && anchored.size() != safe_paths.size())
                ionian_trace("[IONIAN] discarded unanchored Wave fragments=" +
                    std::to_string(safe_paths.size() - anchored.size()));
            // The full footprint coverage check below still applies.
            paths = std::move(anchored);
        }
        Polygons coverage = offset(paths, scale_(width * 0.5), jtRound, scaled_resolution, etOpenRound);
        polygons_append(coverage, shaft);
        auto covered = union_ex(coverage);
        auto uncovered = diff_ex(region.target, covered);
        auto wide_gaps = offset_ex(uncovered, -scale_(width * 0.30));
        // Only the final Andersons retry may repair a small local boundary gap.
        // At every point the candidate remains within 0.20 bead widths of
        // existing material, so the new bead overlaps by at least 0.30 widths.
        if (seed_inset_fraction > 0. && (!outside.empty() || keep_all_backed_components) && !wide_gaps.empty() &&
            wide_gaps.size() <= 2 && area(wide_gaps) < sqr(scale_(width))) {
            const auto support_limit = offset_ex(covered, scale_(width * 0.20), jtRound);
            const auto repair_near = offset_ex(wide_gaps, scale_(width * 0.75), jtRound);
            const auto repair_safe = intersection_ex(repair_near, offset_ex(union_ex(clearance), -scaled_resolution));
            const auto candidates = intersection_pl(to_polylines(support_limit), repair_safe);
            Polylines repairs;
            for (const auto &line : candidates) {
                if (line.points.size() < 2 || line.length() < scaled_resolution ||
                    !diff_pl(line, clearance).empty())
                    continue;
                repairs.push_back(line);
            }
            if (!repairs.empty()) {
                auto patched = coverage;
                polygons_append(patched, offset(repairs, scale_(width * 0.5), jtRound, scaled_resolution, etOpenRound));
                auto remaining = diff_ex(region.target, union_(patched));
                auto remaining_wide = offset_ex(remaining, -scale_(width * 0.30));
                if (remaining_wide.empty()) {
                    ionian_trace("[IONIAN] Wave local boundary repairs=" + std::to_string(repairs.size()));
                    append(paths, std::move(repairs));
                    uncovered = std::move(remaining);
                    wide_gaps.clear();
                }
            }
        }
        if (debug_wave && !uncovered.empty()) {
            if (debug_seed_beads != nullptr) {
                // Geometric reach only, not a guarantee that the native planner
                // can produce and order anchored tracks in these components.
                const auto center_domain = intersection_ex(domain, union_ex(clearance));
                ExPolygons reachable_center;
                const double radius = scale_(width * 0.5);
                const auto seed_beads = union_ex(*debug_seed_beads);
                for (const auto &part : center_domain) {
                    if (!intersection_ex(offset_ex(ExPolygons{part}, radius, jtRound),
                                         seed_beads).empty())
                        reachable_center.push_back(part);
                }
                const auto reachable_beads = offset_ex(reachable_center, radius, jtRound);
                const auto disconnected = diff_ex(uncovered, reachable_beads);
                const auto disconnected_real = intersection_ex(disconnected, ExPolygons{contact});
                const double unit = sqr(scale_(1.));
                ionian_trace("[IONIAN] Wave physical seed reach z=" + std::to_string(z) +
                    " components=" + std::to_string(center_domain.size()) +
                    " seeded=" + std::to_string(reachable_center.size()) +
                    " disconnected_contact_mm2=" + std::to_string(area(disconnected_real) / unit) +
                    " disconnected_expansion_mm2=" + std::to_string((area(disconnected) - area(disconnected_real)) / unit));
            }
            const auto required = intersection_ex(uncovered, ExPolygons{contact});
            const auto reachable = offset_ex(union_ex(clearance), scale_(width * 0.5), jtRound);
            const auto unreachable = diff_ex(uncovered, reachable);
            const auto required_unreachable = intersection_ex(unreachable, ExPolygons{contact});
            const auto mm2 = [](const ExPolygons &polys) { return std::to_string(area(polys) / sqr(scale_(1.))); };
            ionian_trace("[IONIAN] Wave uncovered partition: real_contact_mm2=" + mm2(required) +
                " optional_mm2=" + std::to_string((area(uncovered) - area(required)) / sqr(scale_(1.))) +
                " unreachable_mm2=" + mm2(unreachable) +
                " real_contact_unreachable_mm2=" + mm2(required_unreachable));
        }
        if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
            const auto filename = "ionian-wave-" + std::to_string(z) + "-" +
                std::to_string(region.axis.x()) + "-" + std::to_string(region.axis.y()) + "-pitch" + std::to_string(pitch_scale) +
                (seed_inset_fraction > 0. ? "-inset-seed.svg" :
                    (use_kaiser && kaiser.first_step_fraction != 1. ? "-half-phase.svg" : ".svg"));
            SVG svg(filename, get_extents(footprint));
            svg.draw(footprint, "lightgray");
            svg.draw(region.head, "seagreen", 0.62f);
            svg.draw(uncovered, "orange", 0.68f);
            svg.draw(wide_gaps, "crimson");
            svg.draw(outside, "darkviolet", scale_(0.035));
            svg.draw(paths, "royalblue", scale_(0.035));
            svg.Close();
        }
        if (wide_gaps.empty() && accept && !accept(paths, clearance)) {
            ionian_trace("[IONIAN] Wave pitch rejected by first wall backing z=" + std::to_string(z) +
                " pitch_scale=" + std::to_string(pitch_scale));
            return {};
        }
        const bool complete = wide_gaps.empty();
        if (!complete) {
            ionian_trace("[IONIAN] " + method + " uncovered mm2=" +
                std::to_string(area(uncovered) / sqr(scale_(1.))));
            return {};
        }
        ionian_trace("[IONIAN] " + method + " shared wave z=" + std::to_string(z) +
                     " paths=" + std::to_string(paths.size()));
        return paths;
    };
    const double native_overlap = kaiser.overlap;
    for (const double pitch_scale : {1., 0.85, 0.70}) {
        kaiser.overlap = native_overlap;
        if (auto paths = try_pitch(pitch_scale); !paths.empty())
            return paths;
        if (m_object->print()->canceled())
            return {};
    }
    if (use_kaiser) {
        kaiser.first_step_fraction = 0.5;
        for (const double pitch_scale : {0.85, 0.70}) {
            kaiser.overlap = native_overlap;
            if (auto paths = try_pitch(pitch_scale); !paths.empty())
                return paths;
            if (m_object->print()->canceled())
                return {};
        }
    }
    if (!use_kaiser && !m_object->print()->canceled()) {
        // Change the phase of the native wavefront using a smaller seed inside
        // the already backed head. Never enlarge the physical anchor.
        if (auto paths = try_pitch(0.70, 0.5); !paths.empty())
            return paths;
    }
    return reject("no collision-clear anchored pitch with complete skin coverage");
}

// MKPSupport Orca (Ionian): the shaft cross-section is the fluted one the user asked for -
// a ring of small CONCAVE arcs (the flutes carving inward) joined by short straight ridges,
// not a smooth round prism. It is what makes a thin printed column stiff against local
// buckling: the flutes act as longitudinal ribs. Every facet is a fraction of the radius, so a
// taller (fatter) column automatically gets proportionally wider and deeper flutes.
static Polygon ionian_fluted_polygon(const Point &c, double r_mm, int flutes, double depth_pct)
{
    const int    n     = std::clamp(flutes, 6, 96);
    const double r     = std::max(0.2, r_mm);
    const double depth = std::clamp(depth_pct, 0., 40.) * 0.01 * r;
    Polygon p;
    if (flutes <= 0 || depth < 0.02 * r) {
        constexpr size_t seg = 96;
        p.points.reserve(seg);
        for (size_t i = 0; i < seg; ++i) {
            const double a = TAU * double(i) / double(seg);
            p.points.emplace_back(c.x() + coord_t(std::llround(scale_(std::cos(a) * r))),
                                  c.y() + coord_t(std::llround(scale_(std::sin(a) * r))));
        }
        return p;
    }
    const double pitch = TAU / double(n);
    // Adjacent flutes meet at one crest; there is no flat land between arcs.
    const double half  = pitch * 0.5;
    const double r_in  = r - depth;                  // deepest point of the flute
    constexpr int arc_pts = 5;
    p.points.reserve(size_t(n) * (arc_pts + 1));
    for (int i = 0; i < n; ++i) {
        const double a0 = double(i) * pitch - half;  // flute start (on the ridge)
        const double am = a0 + half;                 // flute centre (deepest point)
        const double a1 = a0 + 2. * half;            // flute end
        const Vec2d  P0(std::cos(a0) * r, std::sin(a0) * r);
        const Vec2d  P1(std::cos(a1) * r, std::sin(a1) * r);
        const Vec2d  Pm(std::cos(am) * r_in, std::sin(am) * r_in);
        // Quadratic Bezier that passes exactly through Pm at t = 0.5.
        const Vec2d  C = 2. * Pm - 0.5 * (P0 + P1);
        for (int k = 0; k < arc_pts; ++k) {
            const double t  = double(k) / double(arc_pts);
            const double mt = 1. - t;
            const Vec2d  q  = mt * mt * P0 + 2. * mt * t * C + t * t * P1;
            p.points.emplace_back(c.x() + coord_t(std::llround(scale_(q.x()))),
                                  c.y() + coord_t(std::llround(scale_(q.y()))));
        }
    }
    p.remove_duplicate_points();
    return p;
}

indexed_triangle_set ionian_column_preview_mesh(double height, double radius, int flutes,
    double flute_depth, double base_height, double base_expansion)
{
    if (!(height > 0.01 && radius > 0.)) return {};
    const Point center(0, 0);
    const ExPolygons shaft{ExPolygon(ionian_fluted_polygon(center, radius, flutes, flute_depth))};
    const ExPolygons foot{ExPolygon(ionian_fluted_polygon(center, radius, flutes, 0.))};
    const double head = std::min(height, ionian_capital_height(radius));
    const coord_t wing = scale_(std::min(0.28 * radius, 0.8 * head * IONIAN_HEAD_RUN_PER_RISE));
    const ExPolygons ends{ExPolygon(ionian_fluted_polygon(Point(-wing, 0), radius, flutes, 0.)),
                          ExPolygon(ionian_fluted_polygon(Point(wing, 0), radius, flutes, 0.))};
    const ExPolygons plate{ExPolygon(Geometry::convex_hull(ends))};
    base_height = std::clamp(base_height, 0., height - head);
    const auto slab = offset_ex(foot, scale_(std::max(0., base_expansion)), jtRound);
    std::vector<ExPolygons> sections;
    std::vector<float> grid;
    const auto add = [&](double z, ExPolygons section) {
        if (section.empty() || (!grid.empty() && float(z) <= grid.back())) return;
        grid.push_back(float(z));
        sections.push_back(std::move(section));
    };
    if (base_height > EPSILON) {
        add(0.35 * base_height, slab);
        for (int i = 1; i <= 12; ++i) {
            const double t = i / 12.;
            const double lower = t < 0.17 ? 1.45 + 0.30 * (0.5 - 0.5 * std::cos(0.5 * TAU * t / 0.17)) :
                1.75 * (0.5 + 0.5 * std::cos(0.5 * TAU * std::min(1., (t - 0.17) / 0.37)));
            const double upper = 0.75 * std::max(0., 1. - sqr((t - 0.72) / 0.26));
            add(base_height * (0.35 + 0.65 * t), intersection_ex(slab,
                offset_ex(foot, scale_(0.20 * radius * std::max(lower, upper)), jtRound)));
        }
    }
    if (height > head + EPSILON) add(height - head, shaft);
    for (int i = 1; i <= 28; ++i) {
        const double depth = head * (28 - i) / 28.;
        auto section = ionian_capital_section(plate, depth, shaft, radius);
        append(section, shaft);
        add(height - depth, union_ex(section));
    }
    return slices_to_mesh(sections, 0., grid);
}

Point IonianSupport::ionian_column_center(const SupportNode& node) const
{
    const SupportNode *top = ionian_column_top(node);
    auto it = m_column_axis.find(top);
    return it != m_column_axis.end() ? it->second : top->position;
}

// MKPSupport Orca: the trumpet under the overhang. The flare has to reach the overhang this column
// carries, measured from the column axis. If the axis already sits under the overhang nothing has to
// open up (that area is filled by the hybrid area nodes). The reach is capped by the lightning quota
// (max_bridge_length) - beyond that a new column is needed instead of a wider plate.
Point IonianSupport::ionian_column_center_at(const SupportNode& node, double print_z) const
{
    const SupportNode *top = ionian_column_top(node);
    const Point head = ionian_column_center(*top);
    const auto foot = m_column_axis_foot.find(top);
    if (foot == m_column_axis_foot.end() || top->print_z <= EPSILON) return head;
    const Vec2d shift = (foot->second - head).cast<double>() * (1. - std::clamp(print_z / top->print_z, 0., 1.));
    return head + Point(coord_t(std::llround(shift.x())), coord_t(std::llround(shift.y())));
}

coordf_t IonianSupport::ionian_plate_radius_mm(const SupportNode& top, coordf_t r_col_top) const
{
    const PrintObjectConfig &config = m_object->config();
    const double cap = config.max_bridge_length.value > 0. ? config.max_bridge_length.value : 30.;
    double r = std::max<double>(config.ionian_plate_radius.value, 0.);
    if (r <= 0.) {
        double reach = 0.;
        const Point axis = ionian_column_center(top);
        const ExPolygon &overhang = top.overhang;
        if (!overhang.contour.points.empty()) {
            if (is_inside_ex(overhang, axis))
                reach = 0.;
            else {
                double best = std::numeric_limits<double>::max();
                auto scan = [&best, &axis](const Polygon &poly) {
                    for (const Point &pt : poly.points) {
                        const double d = unscale_((pt - axis).cast<double>().norm());
                        if (d < best)
                            best = d;
                    }
                };
                scan(overhang.contour);
                for (const Polygon &hole : overhang.holes)
                    scan(hole);
                if (best != std::numeric_limits<double>::max())
                    reach = std::max(0., best);
            }
            reach += m_ts_data->m_xy_distance;
        }
        r = reach;
    }
    // 喇叭口不是强制的：只长出去刚好够得着得的那一圈。柱轴已经在悬垂面下方时
    // reach 为 0，这时直接返回柱半径，柱头不扩口。远处的横向跨度交给闪电填充搭桥。
    const double flare_cap = std::min<double>(cap, std::clamp(1.5 * double(r_col_top), 2., 10.));
    return std::clamp(r, double(r_col_top), double(r_col_top) + flare_cap);
}

coordf_t IonianSupport::get_radius(const SupportNode* node)
{
    // Ionian: the column is a straight prism of uniform diameter, so the radius never follows
    // the tree's thick-trunk / thin-tip taper. Only the z envelope applies.
    if (node->radius == 0)
        node->radius = calc_radius(node->dist_mm_to_top);
    return ionian_column_radius(*node);
}

// Orca: drop_nodes() calls these several times per node per layer, so they return a reference into the
// TreeSupportData cache. The cache only ever inserts, so its entries never move while nodes drop in parallel.
const ExPolygons& IonianSupport::get_avoidance(coordf_t radius, size_t obj_layer_nr)
{
    return m_ts_data->get_avoidance(radius, obj_layer_nr);
}
const ExPolygons& IonianSupport::get_collision(coordf_t radius, size_t layer_nr)
{
    return m_ts_data->get_collision(radius, layer_nr);
}
Polygons IonianSupport::get_collision_polys(coordf_t radius, size_t layer_nr)
{
#if USE_SUPPORT_3D
    if (m_model_volumes) {
        bool on_build_plate = m_object_config->support_on_build_plate_only.value;
        const Polygons& collision_polys = m_model_volumes->getCollision(radius, layer_nr, true);
        return collision_polys;
    }
#else
    ExPolygons expolys = m_ts_data->get_collision(radius, layer_nr);
    Polygons polys;
    for (auto& expoly : expolys)
        for (int i = 0; i < expoly.num_contours(); i++)
            polys.emplace_back(std::move(expoly.contour_or_hole(i)));
    return polys;
#endif
    return Polygons();
}

Polygons IonianSupport::get_trim_support_regions(
    const PrintObject& object,
    SupportLayer* support_layer_ptr,
    const coordf_t       gap_extra_above,
    const coordf_t       gap_extra_below,
    const coordf_t       gap_xy)
{
    static const double sharp_tail_xy_gap = 0.2f;
    static const double no_overlap_xy_gap = 0.2f;
    double gap_xy_scaled = scale_(gap_xy);
    SupportLayer& support_layer = *support_layer_ptr;
    const PrintConfig& print_config = object.print()->config();

    size_t idx_object_layer_overlapping = size_t(-1);

    auto is_layers_overlap = [](const SupportLayer& support_layer, const Layer& object_layer, coordf_t bridging_height = 0.f) -> bool {
        if (std::abs(support_layer.print_z - object_layer.print_z) < EPSILON)
            return true;

        coordf_t object_lh = bridging_height > EPSILON ? bridging_height : object_layer.height;
        if (support_layer.print_z < object_layer.print_z && support_layer.print_z > object_layer.print_z - object_lh)
            return true;

        if (support_layer.print_z > object_layer.print_z && support_layer.bottom_z() < object_layer.print_z - EPSILON)
            return true;

        return false;
        };

    // Find the overlapping object layers including the extra above / below gap.
    coordf_t z_threshold = support_layer.bottom_z() - gap_extra_below + EPSILON;
    idx_object_layer_overlapping = Layer::idx_higher_or_equal(
        object.layers().begin(), object.layers().end(), idx_object_layer_overlapping,
        [z_threshold](const Layer* layer) { return layer->print_z >= z_threshold; });
    // Collect all the object layers intersecting with this layer.
    Polygons polygons_trimming;
    size_t i = idx_object_layer_overlapping;
    for (; i < object.layers().size(); ++i) {
        const Layer& object_layer = *object.layers()[i];
        if (object_layer.bottom_z() > support_layer.print_z + gap_extra_above - EPSILON)
            break;

        bool is_overlap = is_layers_overlap(support_layer, object_layer);
        for (const ExPolygon& expoly : object_layer.lslices) {
            // BBS
            bool is_sharptail = !intersection_ex({ expoly }, object_layer.sharp_tails).empty();
            coordf_t trimming_offset = is_sharptail ? scale_(sharp_tail_xy_gap) :
                is_overlap ? gap_xy_scaled :
                scale_(no_overlap_xy_gap);
            polygons_append(polygons_trimming, offset({ expoly }, trimming_offset, SUPPORT_SURFACES_OFFSET_PARAMETERS));
            }
        }
    if (!m_slicing_params.zero_gap_interface_top && m_object_config->thick_bridges) {
        // Collect all bottom surfaces, which will be extruded with a bridging flow.
        for (; i < object.layers().size(); ++i) {
            const Layer& object_layer = *object.layers()[i];
            bool some_region_overlaps = false;
            for (LayerRegion* region : object_layer.regions()) {
                coordf_t bridging_height = region->region().bridging_height_avg(print_config);
                if (object_layer.print_z - bridging_height > support_layer.print_z + gap_extra_above - EPSILON)
                    break;
                some_region_overlaps = true;

                bool is_overlap = is_layers_overlap(support_layer, object_layer, bridging_height);
                coordf_t trimming_offset = is_overlap ? gap_xy_scaled : scale_(no_overlap_xy_gap);
                polygons_append(polygons_trimming,
                    offset(region->fill_surfaces.filter_by_type(stBottomBridge), trimming_offset, SUPPORT_SURFACES_OFFSET_PARAMETERS));
                }
            if (!some_region_overlaps)
                break;
            }
        }

    return polygons_trimming;
}

// ---------------------------------------------------------------------------------------------
// MKPSupport Orca (Ionian): plinth + glue balcony geometry helpers.
// ---------------------------------------------------------------------------------------------
namespace {

// A circle polygon in scaled coordinates.
Polygon ionian_circle_polygon(const Point &c, coordf_t r_mm, size_t segments)
{
    Polygon poly;
    const double rs = scale_(r_mm);
    poly.points.reserve(segments);
    for (size_t i = 0; i < segments; ++i) {
        const double a = TAU * double(i) / double(segments);
        poly.points.emplace_back(c.x() + coord_t(std::llround(std::cos(a) * rs)),
                                 c.y() + coord_t(std::llround(std::sin(a) * rs)));
    }
    return poly;
}

// Glue strokes over an area: parallel strokes running towards the model, each one starting on the
// far side, laid down from far to near, so any ooze string is left on the support and never gets
// dragged onto the object.
Polylines ionian_glue_strokes(const ExPolygons &area, double spacing_mm, double inset_mm, const Vec2d &towards_model)
{
    Polylines result;
    ExPolygons target = offset_ex(area, -float(scale_(std::max(0., inset_mm))), jtRound);
    if (target.empty())
        target = area;
    if (target.empty())
        return result;

    Vec2d dir = towards_model;
    if (!(dir.norm() > EPSILON))
        dir = Vec2d(1., 0.);
    dir.normalize();
    const Vec2d perp(-dir.y(), dir.x());

    // MKPSupport Orca: BoundingBox::size() misbehaves on these scaled areas (it overflowed the same
    // way on the lightning skirt), which blew `diag` up to an astronomical value. Every clipped
    // stroke then degenerated and the glue job came out empty (`dry 0.0 mm`). Measure by hand.
    double x_lo = std::numeric_limits<double>::max(), x_hi = -std::numeric_limits<double>::max();
    double y_lo = std::numeric_limits<double>::max(), y_hi = -std::numeric_limits<double>::max();
    auto scan_pts = [&](const Polygon &poly) {
        for (const Point &pt : poly.points) {
            x_lo = std::min(x_lo, double(pt.x())); x_hi = std::max(x_hi, double(pt.x()));
            y_lo = std::min(y_lo, double(pt.y())); y_hi = std::max(y_hi, double(pt.y()));
        }
    };
    for (const ExPolygon &e : target) {
        scan_pts(e.contour);
        for (const Polygon &h : e.holes)
            scan_pts(h);
    }
    if (x_hi <= x_lo || y_hi <= y_lo)
        return result;
    // A probe line is placed on the perpendicular through one bbox corner and must still reach the
    // opposite corner, so its half length has to cover the FULL diagonal (0.75 * diagonal cut the
    // lines short and every single stroke came back empty: hit=0, glue length 0.0 mm).
    const double diag = std::hypot(x_hi - x_lo, y_hi - y_lo) + scale_(2.);
    const double xs[2] = { x_lo, x_hi };
    const double ys[2] = { y_lo, y_hi };
    double t_min = std::numeric_limits<double>::max();
    double t_max = -std::numeric_limits<double>::max();
    for (double cx : xs)
        for (double cy : ys) {
            const double tv = Vec2d(cx, cy).dot(perp);
            t_min = std::min(t_min, tv);
            t_max = std::max(t_max, tv);
        }
    // tv 是缩放坐标下的投影长度，步长必须同样换算到缩放单位；按 mm 直接加会变成 200 万分之一步，
    // 于是一个 10 mm 的阳台要跑上百万条线（实测整层涂胶规划 160 s）。
    const double  spacing = std::max<double>(scale_(spacing_mm), 1.0);
    const Polygons clip   = to_polygons(target);
    ionian_trace("[IONIAN] glue-strokes dbg targets=" + std::to_string(target.size())
        + " pts=" + std::to_string(clip.empty() ? 0 : clip.front().points.size())
        + " tmin=" + std::to_string(t_min) + " tmax=" + std::to_string(t_max)
        + " spacing=" + std::to_string(spacing) + " diag=" + std::to_string(diag)
        + " dir=" + std::to_string(dir.x()) + "," + std::to_string(dir.y())
        + " p0=" + std::to_string(clip.empty() ? 0 : clip.front().points.front().x())
        + "/" + std::to_string(clip.empty() ? 0 : clip.front().points.front().y())
        + " base0=" + std::to_string((perp * (t_min + 0.5 * spacing)).x())
        + "/" + std::to_string((perp * (t_min + 0.5 * spacing)).y()));
    const size_t line_count = std::max<size_t>(1, size_t(std::floor((t_max - t_min) / spacing)));
    const double first_line = 0.5 * (t_min + t_max - double(line_count - 1) * spacing);
    for (size_t line_index = 0; line_index < line_count; ++line_index) {
        const double tv = first_line + double(line_index) * spacing;
        // Center the finite scan segment along its tangent as well. A
        // contact far from the object origin can otherwise be missed.
        const Vec2d center(0.5 * (x_lo + x_hi), 0.5 * (y_lo + y_hi));
        const Vec2d base = perp * tv + dir * center.dot(dir);
        Polyline line;
        line.points.emplace_back(Point(base.x() - dir.x() * diag, base.y() - dir.y() * diag));
        line.points.emplace_back(Point(base.x() + dir.x() * diag, base.y() + dir.y() * diag));
        Polylines clipped = intersection_pl(line, clip);
        for (Polyline &pl : clipped)
            if (pl.length() > scale_(0.2))
                result.emplace_back(std::move(pl));
    }
    for (Polyline &pl : result) {
        if (pl.points.size() < 2)
            continue;
        if (pl.points.front().cast<double>().dot(dir) > pl.points.back().cast<double>().dot(dir))
            std::reverse(pl.points.begin(), pl.points.end());
    }
    ionian_trace("[IONIAN] glue-strokes result=" + std::to_string(result.size()));
    std::sort(result.begin(), result.end(), [&dir](const Polyline &a, const Polyline &b) {
        if (a.points.empty() || b.points.empty())
            return false;
        return a.points.front().cast<double>().dot(dir) < b.points.front().cast<double>().dot(dir);
    });
    return result;
}

} // namespace

// Ionian footing: a bottom slab with stacked mouldings above it.
void IonianSupport::plan_base_plate(const FallbackLayers &fallback)
{
    m_base_plate.clear();
    m_base_plate_layers = 0;
    m_base_slab_layers = 0;
    m_column_pedestal_last_layer.clear();
    const PrintObjectConfig &config = m_object->config();
    const double thickness = config.ionian_base_thickness.value;
    if (thickness <= EPSILON || m_raft_layers > 0 || m_ts_data->layer_heights.empty())
        return;
    if (contact_nodes.empty() || contact_nodes.front().empty())
        return;

    const auto &heights = m_ts_data->layer_heights;
    const double base_z = heights.front().print_z - heights.front().height;
    size_t n_layers = 1;
    while (n_layers < heights.size() && heights[n_layers - 1].print_z - base_z < thickness - EPSILON)
        ++n_layers;

    ExPolygons columns;
    std::vector<Point>  column_centers;
    std::vector<double> column_radii;
    std::set<const SupportNode*> footing_columns;
    std::vector<const SupportNode*> column_tops;
    for (const SupportNode *node : contact_nodes.front()) {
        if (node == nullptr)
            continue;
        const SupportNode *top = ionian_column_top(*node);
        // Match draw_circles: a hybrid polygon node with an assigned axis emits
        // a shaft, not a polygon. It must seed the footing like any other shaft.
        const bool polygon_only = (node->type == ePolygon ||
            (node->distance_to_top < 0 && !node->is_sharp_tail)) && !m_column_axis.count(top);
        if (polygon_only || m_column_skip.count(top) || !footing_columns.insert(top).second)
            continue;
        // Ionian：柱径只由离床高度决定，均匀直柱；不再取树状节点的渐细半径。
        const double r      = ionian_column_radius(*node);
        const Point  center = ionian_column_center_at(*node, 0.);
        columns.emplace_back(ionian_circle_polygon(center, r));
        column_centers.push_back(center);
        column_radii.push_back(r);
        column_tops.push_back(top);
    }
    ionian_trace("[IONIAN] footing shafts=" + std::to_string(columns.size()) +
        " bed_nodes=" + std::to_string(contact_nodes.front().size()));
    if (columns.empty())
        return;

    const size_t minimum_layers = n_layers;
    const auto moulding_relief = [](double t, double radius) {
        const double lower = t < 0.17
            ? 1.45 + 0.30 * (0.5 - 0.5 * std::cos((0.5 * TAU) * t / 0.17))
            : 1.75 * (0.5 + 0.5 * std::cos((0.5 * TAU) * std::min(1., (t - 0.17) / 0.37)));
        const double upper = 0.75 * std::max(0., 1. - sqr((t - 0.72) / 0.26));
        return 0.20 * radius * std::max(lower, upper);
    };
    std::vector<size_t> column_layers;
    std::vector<std::vector<ExPolygons>> tilted_sections(columns.size());
    column_layers.reserve(columns.size());
    for (size_t i = 0; i < columns.size(); ++i) {
        const double limit = std::min(0.33 * (double(column_tops[i]->print_z) - base_z),
            1.45 * column_radii[i]);
        size_t count = minimum_layers;
        while (count < heights.size() &&
               heights[count].print_z - base_z <= limit + EPSILON)
            ++count;
        if (m_column_axis_foot.count(column_tops[i])) {
            const auto *top = column_tops[i];
            const Point foot = column_centers[i];
            const auto delta = (ionian_column_center(*top) - foot).cast<double>();
            const Vec3d axis = Vec3d(unscale_(delta.x()), unscale_(delta.y()), top->print_z).normalized();
            const Vec3d u = Vec3d(-axis.y(), axis.x(), 0.).normalized();
            const Vec3d v = axis.cross(u);
            const double radius = column_radii[i];
            const double length = (heights[count-1].print_z - base_z) / axis.z();
            const double below = -1.4 * radius * std::hypot(axis.x(), axis.y()) / axis.z() - 0.05;
            const Vec3d origin(unscale_(foot.x()), unscale_(foot.y()), base_z);
            constexpr int sides = 96;
            constexpr int intervals = 48;
            indexed_triangle_set mesh;
            // Extend the lowest ring under the plate; only horizontal sections
            // on or above the plate are emitted. This is the bed-plane cut of
            // the rotated moulding, not a standing moulding under a sloped shaft.
            for (int ring = 0; ring <= intervals + 1; ++ring) {
                const double t = std::clamp(double(ring-1) / intervals, 0., 1.);
                const double axial = ring == 0 ? below : t * length;
                const double r = radius + moulding_relief(t, radius);
                for (int j = 0; j < sides; ++j) {
                    const double angle = TAU * j / sides;
                    mesh.vertices.emplace_back((origin + axial * axis + r * (std::cos(angle)*u + std::sin(angle)*v)).cast<float>());
                    if (ring > 0) {
                        const int a = (ring-1)*sides + j;
                        const int b = (ring-1)*sides + (j+1)%sides;
                        mesh.indices.emplace_back(a, b, a+sides);
                        mesh.indices.emplace_back(b, b+sides, a+sides);
                    }
                }
            }
            const int end = (intervals+1)*sides;
            for (int j = 1; j < sides-1; ++j) {
                mesh.indices.emplace_back(0, j+1, j);
                mesh.indices.emplace_back(end, end+j, end+j+1);
            }
            std::vector<float> planes;
            for (size_t l = 0; l < count; ++l)
                planes.push_back(l == 0 ? float(base_z + 1e-4) : float(heights[l].print_z - 0.5 * heights[l].height));
            tilted_sections[i] = slice_mesh_ex(mesh, planes, [&] {
                if (m_object->print()->canceled()) throw CanceledException();
            });
            if (tilted_sections[i].front().empty()) {
                tilted_sections[i].clear();
                column_layers.push_back(minimum_layers);
                ionian_trace("[IONIAN] rotated footing slice empty; keeping flat slab");
                continue;
            }
            columns[i] = ExPolygon(Geometry::convex_hull(union_ex(ExPolygons{columns[i]}, tilted_sections[i].front())));
            column_layers.push_back(count);
            n_layers = std::max(n_layers, count);
            ionian_trace("[IONIAN] rotated footing bed cut layers=" + std::to_string(count));
            continue;
        }
        column_layers.push_back(count);
        m_column_pedestal_last_layer.emplace(column_tops[i], count - 1);
        n_layers = std::max(n_layers, count);
    }
    const size_t slab_layers = std::min<size_t>(3, std::max<size_t>(1, minimum_layers / 2));

    const ExPolygons united = union_ex(columns);
    const double merge_distance = std::max<double>(0., config.ionian_base_merge_distance.value);
    // 合并基座：相距不超过合并距离的两根柱子之间铺一条等宽的“带子”（两圆的凸包）把它们焊住，
    // 而不是把整片空地 closing 成一块大圆饼 —— 后者会把基座糊成一个盖住整个模型的绿色圆盘。
    ExPolygons merged = united;
    if (merge_distance > EPSILON && columns.size() > 1) {
        ExPolygons bridges;
        for (size_t a = 0; a < columns.size(); ++a) {
            for (size_t b = a + 1; b < columns.size(); ++b) {
                const double d   = unscale_((Vec2d(column_centers[b].cast<double>()) - Vec2d(column_centers[a].cast<double>())).norm());
                const double gap = d - column_radii[a] - column_radii[b];
                if (d <= EPSILON || gap > merge_distance)
                    continue;
                // 两圆之间铺一条梯形带子（宽度取各自柱径），把两根柱子焊成一个基座。
                const Vec2d  dir = (Vec2d(column_centers[b].cast<double>()) - Vec2d(column_centers[a].cast<double>())).normalized();
                const Vec2d  perp(-dir.y(), dir.x());
                const double ra = column_radii[a];
                const double rb = column_radii[b];
                auto off = [&](const Point &c, const Vec2d &d, double r) {
                    return Point(c.x() + coord_t(std::llround(d.x() * scale_(r))),
                                 c.y() + coord_t(std::llround(d.y() * scale_(r))));
                };
                Polygon bar;
                bar.points = { off(column_centers[a], perp, ra), off(column_centers[a], perp, -ra),
                               off(column_centers[b], perp, -rb), off(column_centers[b], perp, rb) };
                bridges.emplace_back(std::move(bar));
            }
        }
        if (!bridges.empty()) {
            append(merged, bridges);
            merged = union_ex(merged);
        }
    }

    const double expansion = std::max<double>(0., config.ionian_base_expansion.value);
    ExPolygons plate = expansion > EPSILON ? offset_ex(merged, scale_(expansion), jtRound) : merged;
    // 基座不能压到模型：按底座这几层里模型的真实轮廓（已含 XY 间距）剪掉。
    {
        ExPolygons avoid;
        for (size_t i = 0; i < slab_layers; ++i)
            append(avoid, m_ts_data->get_collision(0., m_ts_data->layer_heights[i].obj_layer_nr));
        if (!avoid.empty())
            plate = diff_ex(plate, union_ex(avoid));
    }
    // Make room at the footing using the actual ordinary-support extrusions.
    // Only optional base spread is cut; a shaft still needs its own foundation.
    if (!fallback.empty()) {
        Polygons beads;
        const double footing_top = heights[n_layers - 1].print_z;
        for (const auto &layer : fallback)
            if (layer->bottom_z() < footing_top - EPSILON)
                append(beads, layer->support_fills.polygons_covered_by_width());
        if (!beads.empty()) {
            const auto occupied = union_ex(beads);
            // Distinguish a clash with the required shaft footprint from one
            // with optional base spread before any of the latter is clipped.
            if (!intersection_ex(united, occupied).empty())
                ionian_trace("[IONIAN] normal support enters required shaft footing");
            const double clearance = 0.5 * support_material_flow(m_object).width();
            const auto reserved = diff_ex(offset_ex(occupied, scale_(clearance), jtRound), united);
            plate = diff_ex(plate, reserved);
        }
    }
    plate = intersection_ex(union_ex(plate), m_machine_border);
    // Clipping can sever a connecting band. Discard residual islands without a shaft.
    plate.erase(std::remove_if(plate.begin(), plate.end(), [&](const ExPolygon &piece) {
        return intersection_ex({piece}, united).empty();
    }), plate.end());
    if (plate.empty()) {
        m_column_pedestal_last_layer.clear();
        return;
    }
    m_base_plate.reserve(n_layers);
    m_base_plate.push_back(plate);
    const double moulding_base_z = heights[slab_layers - 1].print_z;
    for (size_t layer = 1; layer < n_layers; ++layer) {
        // A broad lower roll, narrow waist and a smaller upper roll, ending at the shaft.
        // Limit positive growth against the actual previous printed footprint (45 degrees).
        const double z = heights[layer].print_z;
        const double dz = z - heights[layer - 1].print_z;
        if (layer < slab_layers) {
            m_base_plate.push_back(plate);
            continue;
        }
        ExPolygons profile;
        for (size_t i = 0; i < columns.size(); ++i) {
            if (layer >= column_layers[i]) continue;
            const double last_z = heights[column_layers[i] - 1].print_z;
            const double t = std::clamp((z - moulding_base_z) /
                std::max<double>(EPSILON, last_z - moulding_base_z), 0., 1.);
            if (!tilted_sections[i].empty()) {
                append(profile, tilted_sections[i][layer]);
                continue;
            }
            const double relief = moulding_relief(t, column_radii[i]);
            append(profile, relief > EPSILON ? offset_ex(ExPolygons{columns[i]}, scale_(relief), jtRound) : ExPolygons{columns[i]});
        }
        profile = diff_ex(intersection_ex(union_ex(profile), plate),
            m_ts_data->get_collision(0., heights[layer].obj_layer_nr));
        m_base_plate.push_back(intersection_ex(profile, offset_ex(m_base_plate.back(), scale_(dz), jtRound)));
    }
    m_base_plate_layers = n_layers;
    m_base_slab_layers = slab_layers;
    ionian_trace("[IONIAN] footing slab_layers=" + std::to_string(slab_layers) +
        " pedestal_layers=" + std::to_string(n_layers - slab_layers));
}

// MKPSupport Orca (Ionian): one glue balcony per column top. The balcony grows out of the column's
// trumpet rim at no flatter than 30 degrees, so it can always be printed; if no direction is free the
// balcony gets its own little column instead of cutting into the model.
static double ionian_plan_contact_coating(SupportLayer::GlueJob &job, const ExPolygons &contact_area,
                                          double spacing, double expand, double configured_width)
{
    const Vec2d &towards = job.toward_model;
    auto coat_area = expand > EPSILON
        ? offset_ex(contact_area, scale_(expand), jtRound, 0.1)
        : contact_area;
    job.glue_polygons    = to_polygons(coat_area);
    // Four rings is a ceiling, not a reason to pack the pen passes more tightly.
    const double glue_width = std::max(0.05, configured_width);
    const double pitch = std::max(spacing, glue_width);
    const double outer = expand - 0.5 * glue_width;
    job.glue_ring_paths.clear();
    for (int ring = 3; ring >= 0; --ring) {
        const double offset_mm = outer - ring * pitch;
        for (const Polygon &loop : to_polygons(offset_ex(contact_area, scale_(offset_mm), jtRound))) {
            if (loop.points.size() < 3)
                continue;
            Polyline path;
            path.points = loop.points;
            path.points.push_back(path.points.front());
            job.glue_ring_paths.push_back(std::move(path));
        }
    }
    // Fill only the true contact and leave a full line width between a fill
    // centerline and a ring centerline. Narrow gaps may take a longitudinal
    // stroke, but never create room by compressing the rings or fill pitch.
    auto fill_centers = offset_ex(contact_area, -scale_(0.5 * glue_width), jtRound);
    if (!job.glue_ring_paths.empty())
        fill_centers = diff_ex(fill_centers, offset(job.glue_ring_paths, scale_(glue_width), jtRound));
    job.glue_paths.clear();
    const Vec2d along_contact(-towards.y(), towards.x());
    for (const auto &piece : fill_centers) {
        auto fill = ionian_glue_strokes(ExPolygons{piece}, pitch, 0., towards);
        if (fill.empty())
            fill = ionian_glue_strokes(ExPolygons{piece}, pitch, 0., along_contact);
        append(job.glue_paths, std::move(fill));
    }
    return outer;
}

void IonianSupport::plan_glue_and_balconies()
{
    m_column_balcony.clear();
    m_glue_plan.clear();
    const PrintObjectConfig &config = m_object->config();
    if (!config.glue_enabled.value || m_raft_layers > 0 || m_ts_data->layer_heights.empty())
        return;

    const size_t n_layers = m_ts_data->layer_heights.size();
    m_glue_plan.assign(n_layers, {});

    const double r_b    = std::max(0.5, 0.5 * config.ionian_balcony_diameter.value);
    const double spacing = std::max<double>(0.05, config.glue_spacing.value);
    const double expand  = std::max(0., config.glue_inset.value);

    size_t planned_jobs = 0, n_skip_parent = 0, n_skip_tail = 0, n_skip_group = 0, n_nofree = 0, n_tops = 0, n_selftop = 0;

    // A column chain supplies a possible physical anchor, not its own balcony.
    // Walk each chain once to collect candidate anchors for the shared Z-level balcony.
    std::unordered_map<const SupportNode*, const SupportNode*> chain_top_node;
    for (size_t l = 0; l < contact_nodes.size() && l < n_layers; ++l) {
        for (const SupportNode *n : contact_nodes[l]) {
            if (n == nullptr)
                continue;
            const SupportNode *ct = ionian_column_top(*n);
            auto itc = chain_top_node.find(ct);
            if (itc == chain_top_node.end() || n->print_z > itc->second->print_z)
                chain_top_node[ct] = n;
        }
    }

    for (size_t layer_nr = 0; layer_nr < contact_nodes.size() && layer_nr < n_layers; ++layer_nr) {
        if (contact_nodes[layer_nr].empty())
            continue;
        if (layer_nr % 16 == 0)
            ionian_trace("[IONIAN] balcony layer " + std::to_string(layer_nr) + "/" + std::to_string(contact_nodes.size()));
        const size_t obj_layer_nr = m_ts_data->layer_heights[layer_nr].obj_layer_nr;
        // 用“阳台多边形和模型是否真相交”来判冲突。以前拿 r_b 膨胀过的碰撞区判圆心，
        // 柱子本来就贴着模型站，36 个方向全部判失败，结果一个阳台都长不出来、涂胶也就没有输出。
        const ExPolygons &model_collision = m_ts_data->get_collision(0., obj_layer_nr);
        const auto model_bounds = get_extents(model_collision);

        // contact_nodes inherits hash-table iteration order when axes are rebuilt.
        // Rank only eligible tops by geometry; prefer the centre of their group.
        std::vector<const SupportNode*> candidates;
        BoundingBox candidate_bounds;
        for (const SupportNode *node : contact_nodes[layer_nr]) {
            if (node == nullptr) { ++n_skip_parent; continue; }
            const SupportNode *top = ionian_column_top(*node);
            const auto it = chain_top_node.find(top);
            if (it == chain_top_node.end() || it->second != node) { ++n_skip_parent; continue; }
            if (node->is_sharp_tail) { ++n_skip_tail; continue; }
            if (m_column_skip.count(top)) { ++n_skip_group; continue; }
            candidates.push_back(node);
            candidate_bounds.merge(ionian_column_center(*node));
        }
        if (candidates.empty()) continue;
        // 同层的柱顶只算一次，内部循环就是纯算术，不用再反复走 parent 链和 Clipper。
        struct Sibling { BoundingBox bounds; ExPolygons footprint; const SupportNode *top; };
        std::vector<Sibling> siblings;
        siblings.reserve(contact_nodes[layer_nr].size());
        for (const SupportNode *other : contact_nodes[layer_nr]) {
            if (other == nullptr)
                continue;
            const SupportNode *otop = ionian_column_top(*other);
            if (otop->is_sharp_tail || m_column_skip.count(otop))
                continue;
            const Point axis = ionian_column_center(*other);
            const double sibling_radius = ionian_column_radius(*other);
            ExPolygons shaft{ ExPolygon(ionian_fluted_polygon(axis, sibling_radius,
                ionian_shaft_flute_count(config.ionian_flute_count.value, other->print_z), config.ionian_flute_depth.value)) };
            const auto head = m_column_plate_poly.find(otop);
            const double dz = double(otop->print_z) - std::max(0., config.ionian_plate_thickness.value) -
                double(other->print_z);
            if (head != m_column_plate_poly.end() && dz < ionian_capital_height(sibling_radius))
                shaft = ionian_capital_section(head->second, dz, shaft, sibling_radius);
            if (!shaft.empty())
                siblings.push_back({get_extents(shaft), std::move(shaft), otop});
        }

        const Point group_center = candidate_bounds.center();
        std::sort(candidates.begin(), candidates.end(), [&](const SupportNode *a, const SupportNode *b) {
            const Point ca = ionian_column_center(*a), cb = ionian_column_center(*b);
            const double da = (ca - group_center).cast<double>().squaredNorm();
            const double db = (cb - group_center).cast<double>().squaredNorm();
            if (da != db) return da < db;
            if (ca.x() != cb.x()) return ca.x() < cb.x();
            return ca.y() < cb.y();
        });
        ExPolygons layer_contact;
        for (const SupportNode *node : candidates) {
            const auto it = m_column_contact_poly.find(ionian_column_top(*node));
            if (it != m_column_contact_poly.end())
                append(layer_contact, it->second);
        }
        layer_contact = union_ex(layer_contact);
        std::vector<BoundingBox> contact_bounds;
        contact_bounds.reserve(layer_contact.size());
        for (const auto &piece : layer_contact)
            contact_bounds.push_back(piece.contour.bounding_box());
        for (const SupportNode *node : candidates) {
            ++n_tops;
            ++n_selftop;
            const coordf_t z_top   = node->print_z;
            const double   r_col   = ionian_column_radius(*node);
            auto         it_plate_node = m_column_plate.find(ionian_column_top(*node));
            const double r_plate = it_plate_node != m_column_plate.end()
                ? std::max(r_col, it_plate_node->second)
                : std::max(r_col, ionian_plate_radius_mm(*node, r_col));
            const Point    center  = ionian_column_center(*node);

            Point    balcony_center;
            Polygon  balcony;
            bool placed = false;
            // Use the printed shaft and local head, not the head's maximum radial extent.
            const Polygon shaft = ionian_fluted_polygon(center, r_col,
                ionian_shaft_flute_count(config.ionian_flute_count.value, z_top), config.ionian_flute_depth.value);
            const ExPolygons shaft_area{ ExPolygon(shaft) };
            auto it_head = m_column_plate_poly.find(ionian_column_top(*node));
            ExPolygons column_footprint = it_head == m_column_plate_poly.end() ? shaft_area : it_head->second;
            if (auto span = m_column_span_poly.find(ionian_column_top(*node)); span != m_column_span_poly.end())
                append(column_footprint, span->second);
            column_footprint = union_ex(column_footprint);
            // Match the substrate used by the board planner. A nearby island
            // in the span is not an attachment unless the axis supports it.
            keep_ionian_axis_component(column_footprint, center, m_manual_columns.count(ionian_column_top(*node)));
            if (column_footprint.empty())
                continue;
            // Keep only the circular wipe surface away from the actual support
            // contact. Its neck is deliberately allowed to overlap free capital.
            const auto contact = m_column_contact_poly.find(ionian_column_top(*node));
            if (contact == m_column_contact_poly.end() || contact->second.empty())
                continue; // Expansion-only support has no model contact to coat.
            // All real contacts at this Z share a single coating/wipe job.
            // Keep the balcony clear of all of them, not only its host column.
            const ExPolygons &contact_area = layer_contact;
            constexpr double wipe_contact_gap_mm = 2.;
            const double required_center_dist = scale_(r_b + std::max(wipe_contact_gap_mm, expand));
            const auto contact_dist_squared = [&](const Point &wipe) {
                double nearest = std::numeric_limits<double>::infinity();
                const auto inspect_ring = [&](const Polygon &ring) {
                    const auto &pts = ring.points;
                    for (size_t i = 0; i < pts.size(); ++i)
                        nearest = std::min(nearest, Line::distance_to_squared(wipe, pts[i], pts[(i + 1) % pts.size()]));
                };
                for (size_t i = 0; i < layer_contact.size(); ++i) {
                    const auto &box = contact_bounds[i];
                    const double dx = std::max({0., double(box.min.x()) - wipe.x(), double(wipe.x()) - box.max.x()});
                    const double dy = std::max({0., double(box.min.y()) - wipe.y(), double(wipe.y()) - box.max.y()});
                    const double lower_bound = sqr(dx) + sqr(dy);
                    if (lower_bound > nearest) continue;
                    const auto &piece = layer_contact[i];
                    if (lower_bound == 0. && piece.contains(wipe, true)) return 0.;
                    inspect_ring(piece.contour);
                    for (const Polygon &hole : piece.holes)
                        inspect_ring(hole);
                }
                return nearest;
            };
            double max_dist = r_plate + r_b;
            for (const ExPolygon &piece : column_footprint)
                for (const Point &p : piece.contour.points)
                    max_dist = std::max(max_dist, unscale_((p - center).cast<double>().norm()));
            const int radial_steps = std::clamp(int(std::ceil(max_dist / 0.25)), 1, 240);
            // First try the capital itself, then the existing connected support panel.
            for (int pass = 0; pass < 2 && !placed; ++pass) {
                if (pass == 0 && it_head == m_column_plate_poly.end())
                    continue;
                const ExPolygons &attachment = pass == 0 ? it_head->second : column_footprint;
                if (attachment.empty()) continue;
                const auto attachment_bounds = get_extents(attachment);
                const coord_t wipe_radius = coord_t(std::ceil(scale_(r_b))) + 1;
                const Point wipe_extent(wipe_radius, wipe_radius);
                const double search_dist = pass == 0 ? std::min(max_dist, r_plate + r_b) : max_dist;
                const int steps = std::max(1, int(std::ceil(radial_steps * search_dist / max_dist)));
                for (int i = 0; i <= steps && !placed; ++i) {
                    if (m_object->print()->canceled()) throw CanceledException();
                    const double dist = search_dist * i / steps;
                    for (int k = 0; k < 36 && !placed; ++k) {
                        const double ang = TAU * double(k) / 36.;
                        const Point wipe(center.x() + coord_t(std::llround(std::cos(ang) * scale_(dist))),
                                         center.y() + coord_t(std::llround(std::sin(ang) * scale_(dist))));
                        const Point wipe_min = wipe - wipe_extent;
                        const Point wipe_max = wipe + wipe_extent;
                        const BoundingBox wipe_bounds(wipe_min, wipe_max);
                        if (!wipe_bounds.overlap(attachment_bounds)) continue;
                        const double center_dist_squared = contact_dist_squared(wipe);
                        if (center_dist_squared < required_center_dist * required_center_dist)
                            continue;
                        Polygon cand = ionian_circle_polygon(wipe, r_b, 96);
                        const ExPolygons candidate{ExPolygon(cand)};
                        if (intersection_ex(candidate, attachment).empty() ||
                            (!model_collision.empty() && wipe_bounds.overlap(model_bounds) &&
                                !intersection_ex(candidate, model_collision).empty()))
                            continue;
                        bool clash = false;
                        for (const auto &sib : siblings) {
                            if (sib.top == ionian_column_top(*node))
                                continue;
                            if (wipe_bounds.overlap(sib.bounds) && !intersection_ex(candidate, sib.footprint).empty()) {
                                clash = true;
                                break;
                            }
                        }
                        if (clash)
                            continue;
                        auto connected = column_footprint;
                        connected.emplace_back(cand);
                        connected = union_ex(connected);
                        keep_ionian_axis_component(connected, center, m_manual_columns.count(ionian_column_top(*node)));
                        // The whole 10 mm circle must remain part of the board;
                        // touching or grazing a disconnected fragment is not enough.
                        if (!diff_ex(candidate, connected).empty())
                            continue;
                        ionian_trace("[IONIAN] wipe circle diameter_mm=" + std::to_string(2. * r_b)
                            + " contact_gap_mm=" + std::to_string(unscale_(std::sqrt(center_dist_squared)) - r_b)
                            + " center=" + std::to_string(unscale_(wipe.x())) + "/" + std::to_string(unscale_(wipe.y())));
                        balcony_center = wipe;
                        balcony        = std::move(cand);
                        placed         = true;
                    }
                }
            }
            if (!placed) {
                ++n_nofree;
                continue; // nowhere to put a balcony: leave this column without glue
            }
            m_column_balcony.insert_or_assign(ionian_column_top(*node), balcony);

            // Use the nearest model edge within a 40 mm diameter around the wipe disk.
            Vec2d towards = (center - balcony_center).cast<double>();
            if (towards.squaredNorm() > 1.) towards.normalize();
            else towards = Vec2d(1., 0.);
            const Vec2d origin = balcony_center.cast<double>();
            double nearest2 = sqr(scale_(20.));
            const auto scan = [&](const Polygon &ring) {
                for (size_t i = 0; i < ring.points.size(); ++i) {
                    const Vec2d a = ring.points[i].cast<double>() - origin;
                    const Vec2d b = ring.points[(i + 1) % ring.points.size()].cast<double>() - origin;
                    if (a.cwiseMin(b).maxCoeff() > scale_(20.) || a.cwiseMax(b).minCoeff() < -scale_(20.))
                        continue;
                    const Vec2d edge = b - a;
                    const double len2 = edge.squaredNorm();
                    const Vec2d d = a + (len2 > 0. ? std::clamp(-a.dot(edge) / len2, 0., 1.) : 0.) * edge;
                    const double dist2 = d.squaredNorm();
                    if (dist2 > 1. && dist2 < nearest2) {
                        nearest2 = dist2;
                        towards = d.normalized();
                    }
                }
            };
            for (const ExPolygon &e : model_collision) {
                scan(e.contour);
                for (const Polygon &h : e.holes) scan(h);
            }

            SupportLayer::GlueJob job;
            job.balcony_center   = balcony_center;
            job.toward_model     = towards;
            job.balcony_z        = z_top;
            job.glue_z           = z_top;
            job.balcony_polygons = Polygons{balcony};
            const double outer = ionian_plan_contact_coating(job, contact_area, spacing, expand,
                                                              config.glue_line_width.value);
            if (job.glue_paths.empty() && job.glue_ring_paths.empty())
                continue;
            {
                double glen = 0.;
                for (const Polyline &pl : job.glue_paths) glen += unscale_(pl.length());
                ionian_trace("[IONIAN] glue job layer=" + std::to_string(layer_nr)
                    + " r_plate=" + std::to_string(r_plate)
                    + " spacing=" + std::to_string(spacing)
                    + " expansion_mm=" + std::to_string(expand)
                    + " outer_ring_offset_mm=" + std::to_string(outer)
                    + " strokes=" + std::to_string(job.glue_paths.size())
                    + " len=" + std::to_string(glen));
            }
            m_glue_plan[layer_nr].emplace_back(std::move(job));
            ++planned_jobs;
            break; // One physical balcony at this Z, regardless of column count.
        }
    }
    ionian_trace("[IONIAN] balconies planned: " + std::to_string(planned_jobs)
        + " tops=" + std::to_string(n_tops)
        + " skip_parent=" + std::to_string(n_skip_parent)
        + " skip_tail/poly=" + std::to_string(n_skip_tail)
        + " skip_group=" + std::to_string(n_skip_group)
        + " nofree=" + std::to_string(n_nofree)
        + " selftop=" + std::to_string(n_selftop)
        + " chains=" + std::to_string(chain_top_node.size()));
}

void IonianSupport::draw_circles()
{
    m_shaft_cut_masks.clear();
    const PrintObjectConfig &config = m_object->config();
    const Print* print = m_object->print();
    bool has_brim = print->has_brim();
    const coordf_t bottom_gap_height = m_slicing_params.gap_object_support;
    const coordf_t branch_radius = config.tree_support_branch_diameter.value / 2;
    const coordf_t branch_radius_scaled = scale_(branch_radius);
    const int    ionian_flutes = std::max(0, config.ionian_flute_count.value);
    // Ionian: 凹槽深度按柱半径的百分比给出（20 % = 半径的两成），柱径一变，沟跟着等比变化，
    // 不会因为层高或柱高而变样。
    const double ionian_flute_depth_rel =
        std::clamp<double>(0.01 * config.ionian_flute_depth.value, 0., 0.35);
    bool on_buildplate_only = m_object_config->support_on_build_plate_only.value;
    Polygon branch_circle; //Pre-generate a circle with correct diameter so that we don't have to recompute those (co)sines every time.

    // Use square support if there are too many nodes per layer because circle support needs much longer time to compute
    // Hower circle support can be printed faster, so we prefer circle for fewer nodes case.
    const bool SQUARE_SUPPORT = avg_node_per_layer > 200;
    // 柱身要画 12 条以上的窄沟，100 边形根本表现不出来，会退化成齿轮状/星形。
    const int  CIRCLE_RESOLUTION = SQUARE_SUPPORT ? 4 : std::max(160, ionian_flutes * 32);


    for (int i = 0; i < CIRCLE_RESOLUTION; i++)
    {
        double angle;
        if (SQUARE_SUPPORT)
            angle = (double) i / CIRCLE_RESOLUTION * TAU + M_PI_4 + nodes_angle;
        else
            angle = (double) i / CIRCLE_RESOLUTION * TAU;
        branch_circle.append(Point(cos(angle) * branch_radius_scaled, sin(angle) * branch_radius_scaled));
    }
    // Ionian 柱身截面：一根圆截面柱身，每个节距挖一道"向内凹"的圆弧沟，沟与沟之间留一小段直线(land)。
    // 沟用真圆弧离散（弦高 <= 0.01mm）。方向必须是内凹：从上往下看应当是一圈凹槽，而不是一圈鼓包。
    if (!SQUARE_SUPPORT && ionian_flutes > 0 && ionian_flute_depth_rel > 0.) {
        branch_circle.points.clear();
        const double R      = branch_radius;
        const double sector = TAU / double(ionian_flutes);
        // 先由深度定沟口：沟口宽度 = 1.6 x 沟深（正好半圆槽），但不超过节距的 92 %，剩下的留给 land。
        double d      = ionian_flute_depth_rel * R;
        double half_a = std::asin(std::clamp(0.8 * d / std::max(R, 1e-6), 0., 1.));
        const double half_max = 0.46 * sector;
        if (half_a > half_max) {
            half_a = half_max;
            d      = std::min(d, R * std::sin(half_a) / 0.8);
        }
        // 沟口至少 0.7mm 宽，否则切片补偿会把沟填平。
        const double half_min = std::asin(std::min(1., 0.35 / std::max(R, 1e-3)));
        if (half_a < half_min)
            half_a = std::min(half_min, half_max);
        const double chord_half = R * std::sin(half_a);
        d = std::min(d, chord_half / 0.8);
        if (d > 1e-3 && chord_half > 1e-3) {
            // 过沟口两点 (R, ±half_a) 与径向最深点 (R-d) 的圆：圆心落在沟心线上，距柱轴 c。
            // 半圆槽时圆心在径向更深点之外 (c > R-d)，于是弧从柱面往里凹。
            const double den = 2. * (d - R * (1. - std::cos(half_a)));
            const double c   = std::abs(den) > 1e-9 ? d * (2. * R - d) / den : 0.;
            const double rg  = std::abs(R - d - c);
            auto norm = [](double x) { x = std::fmod(x, TAU); return x < 0. ? x + TAU : x; };
            for (int f = 0; f < ionian_flutes; ++f) {
                const double ac  = sector * (double(f) + 0.5);   // 沟心线角度
                const double a1  = ac - half_a;
                const double a2  = ac + half_a;
                const Vec2d  Cc(std::cos(ac) * c, std::sin(ac) * c);
                const Vec2d  p1(std::cos(a1) * R, std::sin(a1) * R);
                const Vec2d  p2(std::cos(a2) * R, std::sin(a2) * R);
                const Vec2d  pb(std::cos(ac) * (R - d), std::sin(ac) * (R - d));
                auto ang = [&](const Vec2d &p) { return std::atan2(p.y() - Cc.y(), p.x() - Cc.x()); };
                const double s1 = ang(p1);
                const double s2 = ang(p2);
                const double b  = ang(pb);
                const double sweep_ccw = norm(s2 - s1);
                const bool   ccw       = norm(b - s1) < sweep_ccw;
                const double span      = ccw ? sweep_ccw : norm(s1 - s2);
                // 弦高 0.01mm 的步长
                const double dphi = rg > 0.01 ? 2. * std::acos(std::max(-1., 1. - 0.01 / rg)) : 0.05;
                const int    nseg = std::max(4, int(std::ceil(span / std::max(1e-3, dphi))));
                for (int i = 0; i <= nseg; ++i) {
                    const double t  = double(i) / double(nseg);
                    const double ph = ccw ? (s1 + span * t) : (s1 - span * t);
                    const double x  = Cc.x() + std::cos(ph) * rg;
                    const double y  = Cc.y() + std::sin(ph) * rg;
                    branch_circle.append(Point(coord_t(std::llround(scale_(x))), coord_t(std::llround(scale_(y)))));
                }
                // 下一条沟的沟口起点 → 这一段不补点，Polygon 会自动连成直线 land。
            }
            branch_circle.remove_duplicate_points();
        }
    }

    // Performance optimization. Only generate lslices for brim and skirt.
    size_t brim_skirt_layers = has_brim ? 1 : 0;
    const PrintConfig& print_config = print->config();
    for (const PrintObject* object : print->objects())
    {
        size_t skirt_layers = print->has_infinite_skirt() ? object->layer_count() : std::min(size_t(print_config.skirt_height.value), object->layer_count());
        brim_skirt_layers = std::max(brim_skirt_layers, skirt_layers);
    }

    // generate areas
    const coordf_t layer_height = config.layer_height.value;
    const size_t top_interface_layers = m_support_params.num_top_interface_layers;
    const int top_base_interface_layers = std::min<int>(
        int(m_support_params.num_top_base_interface_layers),
        top_interface_layers > 0 ? int(top_interface_layers) - 1 : 0);
    const size_t bottom_interface_layers = number_of_support_interface_bottom_layers(config);
    const double nozzle_diameter = m_object->print()->config().nozzle_diameter.get_at(0);
    const coordf_t line_width = config.get_abs_value("support_line_width", nozzle_diameter);
    const coordf_t line_width_scaled           = scale_(line_width);
    const bool with_lightning_infill = m_support_params.base_fill_pattern == ipLightning;
    coordf_t support_extrusion_width = m_support_params.support_extrusion_width;
    const float tree_brim_width = config.tree_support_brim_width.value;
    // Reinforce branches moving more than half a support-line width between layers.
    // Square the threshold for comparison with the squared XY movement below.
    // Belt floor: the first object layer is not on a flat bed — it rests on the
    // tilted, moving belt. So the first-object-layer adhesion features (the tree
    // support brim, the hybrid first-layer base expansion) must be suppressed:
    // their expanded contact rings project to a stray brim/skirt loop sitting in
    // the Z=0 belt plane around the support footprint. false on non-belt printers,
    // so behavior there is unchanged.
    BeltFloorContext belt_ctx;
    const bool belt_floor_active = belt_ctx.init(m_slicing_params, *m_print_config);

    if (m_object->support_layer_count() <= m_raft_layers)
        return;
    BOOST_LOG_TRIVIAL(info) << "draw_circles for object: " << m_object->model_object()->name;

    std::vector<ExPolygons> shaft_cuts(m_ts_data->layer_heights.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_ts_data->layer_heights.size()),
        [&](const tbb::blocked_range<size_t>& range)
        {
            for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++)
            {
                if (print->canceled())
                    break;

                const std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
                SupportLayer* ts_layer = m_object->get_support_layer(layer_nr + m_raft_layers);
                assert(ts_layer != nullptr);

                // skip if current layer has no points. This fixes potential crash in get_collision (see jira BBL001-355)
                if (curr_layer_nodes.empty()) {
                    ts_layer->print_z = 0.0;
                    ts_layer->height = 0.0;
                    continue;
                }

                ts_layer->print_z = m_ts_data->layer_heights[layer_nr].print_z;
                ts_layer->height = m_ts_data->layer_heights[layer_nr].height;
                size_t obj_layer_nr = m_ts_data->layer_heights[layer_nr].obj_layer_nr;
                if (ts_layer->height < EPSILON) {
                    continue;
                }

                ExPolygons& base_areas = ts_layer->base_areas;
                ExPolygons& roof_areas = ts_layer->roof_areas;
                ExPolygons roof_base_areas;
                ExPolygons& roof_1st_layer = ts_layer->roof_1st_layer;
                ExPolygons& floor_areas = ts_layer->floor_areas;
                ExPolygons& roof_gap_areas = ts_layer->roof_gap_areas;
                coordf_t         max_layers_above_base = 0;
                coordf_t         max_layers_above_roof = 0;
                coordf_t         max_layers_above_roof1 = 0;
                size_t           first_base_roof_area = 0;
                bool             floor_interface_as_base = false;
                bool has_circle_node = false;
                ExPolygons capital_areas, column_shaft_areas;
                ExPolygons wave_anchor_areas;
                ExPolygons collision_sharp_tails;
                ExPolygons collision_base;
                auto             get_collision = [&](bool sharp_tail) -> ExPolygons             &{
                    ExPolygons &collision = sharp_tail ? collision_sharp_tails : collision_base;
                    if (collision.empty()) {
                        collision = offset_ex(m_ts_data->m_layer_outlines[obj_layer_nr],
                                              sharp_tail ? scale_(top_z_distance) :
                                                           scale_((obj_layer_nr == 0) ? config.support_object_first_layer_gap : m_ts_data->m_xy_distance));
                        // the top layers may be too close to interface with adaptive layer heights and very small overhang angle
                        if (top_z_distance > EPSILON) {
                            float accum_height = 0;
                            for (size_t layer_id = obj_layer_nr + 1;
                                 layer_id < m_ts_data->m_layer_outlines.size() && (accum_height += m_object->get_layer(layer_id)->height) && accum_height <= top_z_distance;
                                 layer_id++) {
                                collision = union_ex(collision, offset_ex(m_ts_data->m_layer_outlines[layer_id], scale_(top_z_distance)));
                            }
                        }
                    }
                    return collision;
                };

                BOOST_LOG_TRIVIAL(debug) << "circles at layer " << layer_nr << " contact nodes size=" << curr_layer_nodes.size();
                //Draw the support areas and add the roofs appropriately to the support roof instead of normal areas.
                ts_layer->lslices.reserve(curr_layer_nodes.size());
                ExPolygons area_poly;  // the polygon node area which will be printed as normal support
                for (const SupportNode* p_node : curr_layer_nodes)
                {
                    if (print->canceled())
                        break;

                    const SupportNode& node = *p_node;
                    ExPolygons area;
                    // Generate directly from overhang polygon if one of the following is true:
                    // 1) node is a normal part of hybrid support
                    // 2) node is virtual
                    // Ionian: a node whose chain was turned into a column must be printed as that
                    // column (prism + flare + plate), never as the flat hybrid area it came from.
                    // Without this the whole overhang collapses into one giant area node and the
                    // Ionian geometry is never drawn at all.
                    const bool node_is_column = m_column_axis.find(ionian_column_top(node)) != m_column_axis.end();
                    if ((node.type == ePolygon || (node.distance_to_top<0 && !node.is_sharp_tail)) && !node_is_column) {
                        if (node.overhang.contour.size() > 100 || node.overhang.holes.size()>1)
                            area.emplace_back(node.overhang);
                        else {
                            area = offset_ex({ node.overhang }, scale_(m_ts_data->m_xy_distance));
                        }
                        area = diff_clipped(area, get_collision(node.is_sharp_tail && node.distance_to_top <= 0));
                        if (node.type == ePolygon) append(area_poly, area);
                    }
                    else {
                        // Ionian: sample the same straight axis at every print Z.
                        // Legacy columns have identical head and foot XY.
                        const SupportNode* ionian_top = ionian_column_top(node);
                        if (m_column_skip.find(ionian_top) != m_column_skip.end())
                            continue;
                        const auto platform = m_shared_platforms.find(ionian_top);
                        if (platform != m_shared_platforms.end() &&
                            ts_layer->print_z > platform->second.schedule.anchor_print_z() + EPSILON &&
                            ts_layer->print_z <= platform->second.schedule.roof_print_z.back() + EPSILON)
                            continue; // The shared panel owns this volume.
                        const Point  ionian_center = ionian_column_center_at(*ionian_top, node.print_z);
                        // Ionian: one straight prism, the diameter only depends on how tall the whole
                        // column is, never tapering towards the head. Cross-section is fluted.
                        const double ionian_radius = ionian_column_radius(node);
                        const double scale = ionian_radius / branch_radius;
                        double flute_depth_pct = config.ionian_flute_depth.value;
                        const auto pedestal = std::as_const(m_column_pedestal_last_layer).find(ionian_top);
                        if (pedestal != m_column_pedestal_last_layer.end()) {
                            const double foot_z = m_ts_data->layer_heights[pedestal->second].print_z;
                            const double transition_height = std::clamp(0.45 * ionian_radius, 0.6, 1.6);
                            const double t = std::clamp((double(node.print_z) - foot_z) / transition_height, 0., 1.);
                            flute_depth_pct *= t * t * (3. - 2. * t);
                        }
                        Polygon circle = ionian_fluted_polygon(ionian_center, ionian_radius,
                            ionian_shaft_flute_count(config.ionian_flute_count.value, ionian_top->print_z), flute_depth_pct);
                        if (obj_layer_nr == 0 && m_raft_layers == 0 && !belt_floor_active) {
                            double brim_width = !config.tree_support_auto_brim ? tree_brim_width : std::max(MIN_BRANCH_RADIUS_FIRST_LAYER, std::min(ionian_radius + node.dist_mm_to_top / (scale * branch_radius) * 0.5, MAX_BRANCH_RADIUS_FIRST_LAYER) - ionian_radius);
                            auto tmp = offset(circle, scale_(brim_width));
                            if (!tmp.empty())
                                circle = tmp[0];
                        }

                        // The decorative capital is independent of the wider Lightning target.
                        ExPolygons column_area{ ExPolygon(circle) };
                        bool has_capital = false;
                        IonianCapitalClipAudit capital_clip;
                        if (!node.is_sharp_tail) {
                            auto it_poly = m_column_plate_poly.find(ionian_top);
                            if (it_poly != m_column_plate_poly.end() && !it_poly->second.empty()) {
                                const coordf_t z_top = platform != m_shared_platforms.end() &&
                                    ts_layer->print_z <= platform->second.schedule.anchor_print_z() + EPSILON
                                    ? platform->second.schedule.anchor_print_z() : ionian_top->print_z;
                                // The Wave skin is the board above the capital. Do not
                                // stack the standalone plate thickness beneath this skin.
                                const double   plate_thk  = platform != m_shared_platforms.end() ? 0. :
                                    std::max<double>(config.ionian_plate_thickness.value, 0.);
                                const coordf_t z_plate_bt = z_top - coordf_t(plate_thk);
                                const double   dz         = double(z_plate_bt - node.print_z);
                                ExPolygons head = ionian_capital_section(it_poly->second, dz, column_area, ionian_radius, &capital_clip);
                                if (!head.empty()) {
                                    if (dz <= EPSILON)
                                        append(head, column_area);
                                    column_area = union_ex(head);
                                    has_capital = true;
                                }
                            }
                        }
                        area = diff_clipped(column_area, get_collision(node.is_sharp_tail && node.distance_to_top <= 0));

                        // Record only the material actually removed from the shaft by
                        // model clearance, not flutes, capital relief or board outlines.
                        if (!has_capital && !area.empty() &&
                            Slic3r::area(column_area) - Slic3r::area(area) > sqr(scale_(0.01))) {
                            append(shaft_cuts[layer_nr], intersection_ex(column_area,
                                get_collision(node.is_sharp_tail && node.distance_to_top <= 0)));
                        }
                        const double after_collision = has_capital ? Slic3r::area(area) : 0.;
                        keep_ionian_axis_component(area, ionian_center, m_manual_columns.count(ionian_top));
                        if (has_capital && capital_clip.requested_area > 0.) {
                            const double mm2 = sqr(scale_(1.));
                            ionian_trace("[IONIAN] capital clip z=" + std::to_string(node.print_z)
                                + " axis=" + std::to_string(unscale_(ionian_center.x())) + "/" + std::to_string(unscale_(ionian_center.y()))
                                + " backing_mm2=" + std::to_string((capital_clip.requested_area - capital_clip.backed_area) / mm2)
                                + " relief_mm2=" + std::to_string((capital_clip.backed_area - Slic3r::area(column_area)) / mm2)
                                + " collision_mm2=" + std::to_string((Slic3r::area(column_area) - after_collision) / mm2)
                                + " disconnected_mm2=" + std::to_string((after_collision - Slic3r::area(area)) / mm2));
                        }
                        if (has_capital)
                            append(capital_areas, area);
                        else
                            append(column_shaft_areas, area);
                        if (platform != m_shared_platforms.end() &&
                            std::abs(ts_layer->print_z - platform->second.schedule.anchor_print_z()) <= EPSILON)
                            append(wave_anchor_areas, area);
                        if (!area.empty()) has_circle_node = true;

                        // merge overhang to get a smoother interface surface
                        // Do not merge when buildplate_only is on, because some underneath nodes may have been deleted.
                        if (top_interface_layers > 0 && node.support_roof_layers_below > 0 && !on_buildplate_only && !node.is_sharp_tail) {
                            ExPolygons overhang_expanded;
                            if (node.overhang.contour.size() > 100 || node.overhang.holes.size()>1)
                                overhang_expanded.emplace_back(node.overhang);
                            else {
                                overhang_expanded = offset_ex({ node.overhang }, scale_(m_ts_data->m_xy_distance));
                            }
                            const double expansion = scale_(config.support_expansion.value);
                            if (expansion > 0.) {
                                // Keep the original roof, and apply model clearance to added XY area.
                                auto added = diff_ex(offset_ex(overhang_expanded, expansion), overhang_expanded);
                                append(overhang_expanded, diff_clipped(added, get_collision(false)));
                            } else if (expansion < 0.) {
                                overhang_expanded = offset_ex(overhang_expanded, expansion);
                            }
                            append(area, overhang_expanded);
                        }
                        if (platform != m_shared_platforms.end() && ts_layer->print_z >
                            platform->second.schedule.roof_print_z.back() + EPSILON)
                            area = intersection_ex(union_ex(area), platform->second.footprint);
                    }


                    if (obj_layer_nr>0 && node.distance_to_top < 0)
                        append(roof_gap_areas, area);
                    else if (obj_layer_nr > 0 && node.support_roof_layers_below == 1 &&
                             node.is_sharp_tail == false)
                    {
                        append(roof_1st_layer, area);
                        max_layers_above_roof1 = std::max(max_layers_above_roof1, node.dist_mm_to_top);
                    }
                    else if (obj_layer_nr > 0 && node.support_roof_layers_below > 1 &&
                             node.is_sharp_tail == false)
                    {
                        append(node.support_roof_layers_below <= top_base_interface_layers ? roof_base_areas : roof_areas, area);
                        max_layers_above_roof = std::max(max_layers_above_roof, node.dist_mm_to_top);
                    }
                    else
                    {
                        append(base_areas, area);
                        max_layers_above_base = std::max(max_layers_above_base, node.dist_mm_to_top);
                    }

                }

                //m_object->print()->set_status(65, (boost::format( _u8L("Support: generate polygons at layer %d")) % layer_nr).str());

                // join roof segments
                roof_areas     = diff_clipped(closing_ex(roof_areas, line_width_scaled), get_collision(false));
                roof_areas     = intersection_ex(roof_areas, m_machine_border);
                roof_base_areas = diff_clipped(closing_ex(roof_base_areas, line_width_scaled), get_collision(false));
                roof_base_areas = intersection_ex(roof_base_areas, m_machine_border);
                if (!roof_base_areas.empty() && !roof_areas.empty())
                    roof_base_areas = diff_ex(roof_base_areas,
                        ClipperUtils::clip_clipper_polygons_with_subject_bbox(roof_areas, get_extents(roof_base_areas)));

                first_base_roof_area = roof_areas.size();
                append(roof_areas, std::move(roof_base_areas));
                roof_1st_layer = diff_clipped(closing_ex(roof_1st_layer, line_width_scaled), get_collision(false));

                // roof_1st_layer and roof_areas may intersect, so need to subtract roof_areas from roof_1st_layer
                roof_1st_layer = diff_ex(roof_1st_layer, ClipperUtils::clip_clipper_polygons_with_subject_bbox(roof_areas,get_extents(roof_1st_layer)));
                roof_1st_layer = intersection_ex(roof_1st_layer, m_machine_border);

                ExPolygons roofs; append(roofs, roof_1st_layer); append(roofs, roof_areas);append(roofs, roof_gap_areas);
                base_areas = diff_ex(base_areas, ClipperUtils::clip_clipper_polygons_with_subject_bbox(roofs, get_extents(base_areas)));
                base_areas = intersection_ex(base_areas, m_machine_border);

                // Belt floor: clip tree support polygons by the belt surface plane.
                // Non-organic tree support layers inherit their print_z from the
                // (already globally-offset) object layers — see plan_layer_heights()
                // and add_tree_support_layer(); only ORGANIC layers get the global
                // Z offset applied later in _generate_support_material(). So here
                // ts_layer->print_z is in the GLOBAL frame and we must use init()
                // (global), not init_local(): mixing a local-frame clip plane with
                // a global print_z displaces the cutoff line by belt_global_z_offset
                // along the shear axis, leaving an un-clipped wedge of support below
                // the belt floor. In per-object (non-global) mode belt_global_z_offset
                // is 0 so init() and init_local() coincide — this is a no-op there.
                {
                    BeltFloorContext ctx;
                    if (ctx.init(m_slicing_params, *m_print_config)) {
                        Polygons belt_surface = ctx.surface_polygon(ts_layer->print_z);
                        base_areas     = diff_ex(base_areas,     belt_surface);
                        roof_areas     = diff_ex(roof_areas,     belt_surface);
                        roof_1st_layer = diff_ex(roof_1st_layer, belt_surface);
                        floor_areas    = diff_ex(floor_areas,    belt_surface);
                        roof_gap_areas = diff_ex(roof_gap_areas, belt_surface);
                    }
                }

                if (SQUARE_SUPPORT) {
                    // simplify support contours
                    ExPolygons base_areas_simplified;
                    for (auto &area : base_areas) { area.simplify(scale_(line_width / 2), &base_areas_simplified); }
                    base_areas = std::move(base_areas_simplified);
                }
                // ORCA:
                // Bottom interface / bottom gap must be anchored to the *true* support-to-model contact surface.
                // Do NOT window the contact search by gap or interface height.
                // First find the real contact below, then enforce:
                //   - an empty gap below (contact_z + gap)
                //   - exactly N interface layers above that
                if (!base_areas.empty() && !m_object_config->support_on_build_plate_only.value &&
                    (bottom_gap_height > EPSILON || bottom_interface_layers > 0))
                {
                    const coordf_t interface_height =
                        bottom_interface_layers > 0 ? coordf_t(bottom_interface_layers) * m_slicing_params.layer_height : 0.0;

                    const coordf_t layer_top_z = ts_layer->print_z;
                    const coordf_t layer_bottom_z = ts_layer->bottom_z();
                    ExPolygons new_base_areas;
                    ExPolygons new_floor_areas;
                    struct ContactBand {
                        coordf_t z = 0.0;
                        Polygons surfaces;
                    };
                    for (const ExPolygon& comp : base_areas) {
                        ExPolygons comp_poly { comp };
                        bool found_contact = false;
                        std::vector<ContactBand> bands;

                        // Search downward for object layers whose TOP/BOTTOM surfaces intersect this component.
                        for (size_t idx = obj_layer_nr + 1; idx-- > 0;) {
                            const Layer* below_layer = m_object->get_layer(idx);
                            Polygons top_surfaces = collect_region_slices_by_type(*below_layer, stTop);
                            Polygons bottom_surfaces = collect_region_slices_by_type(*below_layer, stBottom);
                            Polygons surf_union = top_surfaces;
                            polygons_append(surf_union, bottom_surfaces);
                            if (surf_union.empty())
                                continue;

                            ExPolygons inter = intersection_ex(comp_poly, surf_union);
                            if (!inter.empty()) {
                                bands.push_back(ContactBand{ below_layer->print_z, std::move(surf_union) });
                                found_contact = true;
                            }
                        }

                        if (found_contact) {
                            std::sort(bands.begin(), bands.end(), [](const ContactBand &a, const ContactBand &b) {
                                return a.z < b.z;
                            });
                        }

                        if (!found_contact) {
                            append(new_base_areas, comp_poly);
                            continue;
                        }

                        bool interface_id_set = false;
                        bool any_gap_cleared = false;

                        for (const ContactBand &band : bands) {
                            const coordf_t band_gap_top = band.z + bottom_gap_height;
                            const coordf_t band_iface_start = band_gap_top;
                            const bool band_applies = layer_top_z >= band.z - EPSILON;
                            if (!band_applies)
                                continue;


                            // Inside the gap: remove only the part overlapping the contact surface, keep the rest.
                            if (bottom_gap_height > EPSILON && layer_bottom_z < band_gap_top - EPSILON) {
                                any_gap_cleared = true;
                                comp_poly = diff_ex(comp_poly, band.surfaces);
                            }

                            // Overlaps interface band
                            if (bottom_interface_layers > 0 &&
                                layer_bottom_z >= band_iface_start - EPSILON &&
                                layer_bottom_z < band_iface_start + interface_height - EPSILON) {
                                if (!interface_id_set) {
                                    size_t first_interface_layer = layer_nr;
                                    while (first_interface_layer > 0) {
                                        if (m_ts_data->layer_heights[first_interface_layer - 1].print_z <= band_iface_start + EPSILON)
                                            break;
                                        --first_interface_layer;
                                    }
                                    // ORCA: Use support-layer index for base-interface selection (robust with independent heights).
                                    if (m_support_params.num_bottom_base_interface_layers > 0) {
                                        const int bottom_interface_idx =
                                            std::max(0, int(layer_nr) - int(first_interface_layer));
                                        const int bottom_base_start_idx =
                                            std::max(0, int(bottom_interface_layers) - int(m_support_params.num_bottom_base_interface_layers));
                                        floor_interface_as_base = bottom_interface_idx >= bottom_base_start_idx;
                                    }
                                    interface_id_set = true;
                                }

                                ExPolygons band_ex = union_ex(band.surfaces);
                                if (!band_ex.empty()) {
                                    const coordf_t margin = scale_(m_support_params.support_extrusion_width);
                                    ExPolygons comp_margin = offset_ex(comp_poly, margin);
                                    ExPolygons band_clipped = intersection_ex(band_ex, comp_margin);
                                    band_ex = std::move(band_clipped);
                                }
                                ExPolygons comp_interface = band_ex.empty() ? ExPolygons {} : intersection_ex(comp_poly, band_ex);
                                if (!comp_interface.empty()) {
                                    append(new_floor_areas, comp_interface);
                                    comp_poly = diff_ex(comp_poly, offset_ex(comp_interface, 10));
                                }
                            }

                        }

                        if (any_gap_cleared && comp_poly.empty()) {
                            continue;
                        }

                        if (!comp_poly.empty())
                            append(new_base_areas, comp_poly);

                    }


                    base_areas  = std::move(new_base_areas);
                    floor_areas = std::move(new_floor_areas);
                }

                // Orca: Hybrid tree first-layer expansion belongs only to the normal-support
                // part. area_poly is collected from ePolygon nodes above, which are the normal
                // support nodes in Hybrid mode. Apply the expansion before area_groups and
                // lslices are built so toolpaths and brim avoidance use the same footprint.
                if (layer_nr == 0 && m_raft_layers == 0 && !belt_floor_active && m_support_params.support_style == smsTreeHybrid &&
                    m_object_config->raft_first_layer_expansion.value > 0.f) {
                    ExPolygons expanded_base_areas;
                    const float inflate_factor_1st_layer = float(scale_(m_object_config->raft_first_layer_expansion.value));
                    Polygons trimming = offset(m_object->layers().front()->lslices, float(scale_(m_support_params.gap_xy_first_layer)),
                                               SUPPORT_SURFACES_OFFSET_PARAMETERS);
                    // Orca: Match normal support expansion: grow in steps and re-trim against the object each time.
                    const int nsteps = std::max(5, int(ceil(inflate_factor_1st_layer / m_support_params.first_layer_flow.scaled_width())));
                    const float step = inflate_factor_1st_layer / nsteps;
                    for (const ExPolygon &expoly : ts_layer->base_areas) {
                        if (overlaps({ expoly }, area_poly)) { // normal support in Hybrid mode
                            Polygons expanded = to_polygons(expoly);
                            for (int i = 0; i < nsteps; ++i)
                                expanded = diff(expand(expanded, step), trimming);
                            append(expanded_base_areas, union_ex(expanded));
                        } else
                            expanded_base_areas.emplace_back(expoly);
                    }
                    ts_layer->base_areas = intersection_ex(expanded_base_areas, m_machine_border);
                }

                // Orca: Final tree base polygons may be too close above model surfaces.
                // Enforce bottom Z clearance for non-contact support layers as well.
                if (!ts_layer->base_areas.empty()) {
                    const Polygons trimming = get_trim_support_regions(
                        *m_object, ts_layer, 0., m_slicing_params.gap_object_support, 0);
                    if (!trimming.empty())
                        ts_layer->base_areas = diff_ex(ts_layer->base_areas, trimming);
                }

                // MKPSupport Orca (Ionian): the plinth replaces the plain column footprints for the
                // first layers, the glue balconies are welded onto the same support geometry.
                if (layer_nr < m_base_plate_layers) {
                    if (layer_nr < m_base_slab_layers)
                        ts_layer->base_areas = m_base_plate[layer_nr];
                    else
                        ts_layer->base_areas = union_ex(ts_layer->base_areas, diff_ex(m_base_plate[layer_nr], roofs));
                }
                if (layer_nr < m_glue_plan.size() && !m_glue_plan[layer_nr].empty())
                    ts_layer->glue_jobs = m_glue_plan[layer_nr];
                if (std::getenv("MKPSUPPORT_IONIAN_DEBUG") != nullptr) {
                    double rmin = 1e9, rmax = 0.;
                    int ncirc = 0, npoly = 0;
                    for (const SupportNode *n : curr_layer_nodes) {
                        if (n == nullptr) continue;
                        if (n->type == ePolygon) { ++npoly; continue; }
                        const double r = ionian_column_radius(*n);
                        rmin = std::min(rmin, r); rmax = std::max(rmax, r); ++ncirc;
                    }
                    double bw = 0., bh = 0.;
                    for (const ExPolygon &e : ts_layer->base_areas) {
                        const BoundingBox bb = get_extents(e);
                        bw = std::max(bw, unscale_(bb.size().x())); bh = std::max(bh, unscale_(bb.size().y()));
                    }
                    double flute_lo = 1e9, flute_hi = 0.; int biggest = 0;
                    for (const ExPolygon &e : ts_layer->base_areas) {
                        if (int(e.contour.points.size()) <= biggest) continue;
                        biggest = int(e.contour.points.size());
                        const Point c = get_extents(e).center();
                        flute_lo = 1e9; flute_hi = 0.;
                        for (const Point &pt : e.contour.points) {
                            const double r = unscale_((pt - c).cast<double>().norm());
                            flute_lo = std::min(flute_lo, r); flute_hi = std::max(flute_hi, r);
                        }
                    }
                    ionian_trace("[DBG] L" + std::to_string(layer_nr) + " z=" + std::to_string(ts_layer->print_z)
                        + " circ=" + std::to_string(ncirc) + " poly=" + std::to_string(npoly)
                        + " r=[" + std::to_string(rmin) + "," + std::to_string(rmax) + "]"
                        + " areas=" + std::to_string(ts_layer->base_areas.size())
                        + " box=" + std::to_string(bw) + "x" + std::to_string(bh)
                        + " vtx=" + std::to_string(biggest)
                        + " r=[" + std::to_string(flute_lo) + "," + std::to_string(flute_hi) + "]");
                }

                auto &area_groups = ts_layer->area_groups;

                for (auto& expoly : ts_layer->base_areas) {
                    //if (area(expoly) < SQ(scale_(1))) continue;
                    area_groups.emplace_back(&expoly, SupportLayer::BaseType, max_layers_above_base);
                    area_groups.back().need_infill = overlaps({ expoly }, area_poly);
                    // Here the flag marks a capital island, not an adaptive tree wall.
                    area_groups.back().need_extra_wall = !capital_areas.empty() && overlaps({expoly}, capital_areas);
                    area_groups.back().column_shaft = !column_shaft_areas.empty() && overlaps({expoly}, column_shaft_areas);
                    area_groups.back().ionian_wave_anchor = !wave_anchor_areas.empty() && overlaps({expoly}, wave_anchor_areas);
                }
                for (size_t roof_idx = 0; roof_idx < ts_layer->roof_areas.size(); ++roof_idx) {
                    auto &expoly = ts_layer->roof_areas[roof_idx];
                    //if (area(expoly) < SQ(scale_(1))) continue;
                    area_groups.emplace_back(&expoly, SupportLayer::RoofType, max_layers_above_roof);
                    area_groups.back().interface_as_base = roof_idx >= first_base_roof_area;
                }
                for (auto &expoly : ts_layer->floor_areas) {
                    //if (area(expoly) < SQ(scale_(1))) continue;
                    area_groups.emplace_back(&expoly, SupportLayer::FloorType, 10000);
                    area_groups.back().interface_as_base = floor_interface_as_base;
                }
                for (auto &expoly : ts_layer->roof_1st_layer) {
                    //if (area(expoly) < SQ(scale_(1))) continue;
                    area_groups.emplace_back(&expoly, SupportLayer::Roof1stLayer, max_layers_above_roof1);
                    area_groups.back().interface_as_base = top_base_interface_layers > 0;
                }

                for (auto &area_group : area_groups) {
                    auto& expoly = area_group.area;
                    expoly->holes.erase(std::remove_if(expoly->holes.begin(), expoly->holes.end(),
                                                       [](auto &hole) {
                                                           auto bbox_size = get_extents(hole).size();
                                                           return bbox_size[0] < scale_(2) && bbox_size[1] < scale_(2);
                                                       }),
                                        expoly->holes.end());

                    if (layer_nr < brim_skirt_layers)
                        ts_layer->lslices.emplace_back(*expoly);
                }

                ts_layer->lslices = union_ex(ts_layer->lslices);
                //Must update bounding box which is used in avoid crossing perimeter
                ts_layer->lslices_bboxes.clear();
                ts_layer->lslices_bboxes.reserve(ts_layer->lslices.size());

                for (const ExPolygon& expoly : ts_layer->lslices)
                    ts_layer->lslices_bboxes.emplace_back(get_extents(expoly));

                ts_layer->backup_untyped_slices();

            }
        });
        for (size_t i = 0; i < shaft_cuts.size(); ++i)
            if (!shaft_cuts[i].empty())
                m_shaft_cut_masks.emplace(m_object->get_support_layer(i + m_raft_layers), std::move(shaft_cuts[i]));
        // ORCA: normalize interface_id sequencing to follow printed interface layers only.
        const bool interlaced = m_object_config->support_interface_pattern == smipRectilinearInterlaced;
        int roof_interface_id = 0;
        int floor_interface_id = 0;
        bool has_roof_interface;
        bool has_floor_interface;

        for (size_t layer_nr = 0; layer_nr < m_ts_data->layer_heights.size(); ++layer_nr) {
            SupportLayer *ts_layer = m_object->get_support_layer(layer_nr + m_raft_layers);
            if (ts_layer == nullptr)
                continue;

            has_roof_interface = false;
            has_floor_interface = false;

            for (auto &area_group : ts_layer->area_groups) {
                if (area_group.type == SupportLayer::RoofType || area_group.type == SupportLayer::Roof1stLayer) {
                    if (interlaced)
                        area_group.interface_id = roof_interface_id;
                    has_roof_interface = true;
                } else if (area_group.type == SupportLayer::FloorType) {
                    if (interlaced)
                        area_group.interface_id = floor_interface_id;
                    has_floor_interface = true;
                }
            }

            if (has_roof_interface)
                ++roof_interface_id;

            if (has_floor_interface)
                ++floor_interface_id;
        }

        if (with_lightning_infill)
        {
            const bool global_lightning_infill = true;

            std::vector<Polygons> contours;
            std::vector<Polygons> overhangs;
            for (int layer_nr = 1; layer_nr < contact_nodes.size(); layer_nr++) {
                if (print->canceled()) break;
                const std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
                SupportLayer* ts_layer = m_object->get_support_layer(layer_nr + m_raft_layers);
                assert(ts_layer != nullptr);

                // skip if current layer has no points. This fixes potential crash in get_collision (see jira BBL001-355)
                if (curr_layer_nodes.empty()) continue;
                if (ts_layer->height < EPSILON) continue;
                if (ts_layer->area_groups.empty()) continue;

                ExPolygons& base_areas = ts_layer->base_areas;

                int layer_nr_lower = layer_nr - 1;
                for (; layer_nr_lower >= 0; layer_nr_lower--) {
                    if (!m_object->get_support_layer(layer_nr_lower + m_raft_layers)->area_groups.empty()) break;
                }
                if (layer_nr_lower <= 0) continue;

                SupportLayer* lower_layer = m_object->get_support_layer(layer_nr_lower + m_raft_layers);
                ExPolygons& base_areas_lower = lower_layer->base_areas;

                ExPolygons overhang;
                if (global_lightning_infill)
                {
                    //search overhangs globally
                    overhang = diff_ex(offset_ex(base_areas_lower, -2.0 * scale_(support_extrusion_width)), base_areas);
                }
                else
                {
                    //search overhangs only on floating islands
                    for (auto& base_area : base_areas)
                        for (auto& hole : base_area.holes)
                        {
                            Polygon rev_hole = hole;
                            rev_hole.make_counter_clockwise();
                            ExPolygons ex_hole;
                            ex_hole.emplace_back(ExPolygon(rev_hole));
                            for (auto& other_area : base_areas)
                                //if (&other_area != &base_area)
                                    ex_hole = diff_ex(ex_hole, other_area);
                            overhang = union_ex(overhang, ex_hole);
                        }
                    overhang = intersection_ex(overhang, offset_ex(base_areas_lower, -0.5 * scale_(support_extrusion_width)));
                }

                overhangs.emplace_back(to_polygons(overhang));
                contours.emplace_back(to_polygons(base_areas_lower));
                printZ_to_lightninglayer[lower_layer->print_z] = overhangs.size() - 1;
            }


            auto m_support_material_flow = support_material_flow(m_object, m_slicing_params.layer_height);
            coordf_t support_spacing = m_object_config->support_base_pattern_spacing.value + m_support_material_flow.spacing();
            coordf_t support_density = std::min(1., m_support_material_flow.spacing() / support_spacing * 2); // for lightning infill the density is defined differently, so need to double it
            generator = std::make_unique<FillLightning::Generator>(m_object, contours, overhangs, []() {}, support_density);
        }

        else if (!with_infill) {
            // move the holes to contour so they can be well supported

            // check if poly's contour intersects with expoly's contour
            auto intersects_contour = [](Polygon poly, ExPolygon expoly, Point& pt_on_poly, Point& pt_on_expoly, Point& pt_far_on_poly, float dist_thresh = 0.01) {
                Polylines pl_out = intersection_pl(to_polylines(expoly), ExPolygon(poly));
                if (pl_out.empty()) return false;
                float min_dist = std::numeric_limits<float>::max();
                float max_dist = 0;
                for (auto from : poly.points) {
                    for (int i = 0; i < expoly.num_contours(); i++) {
                        const Point* candidate = expoly.contour_or_hole(i).closest_point(from);
                        double       dist2 = vsize2_with_unscale(*candidate - from);
                        if (dist2 < min_dist) {
                            min_dist = dist2;
                            pt_on_poly = from;
                            pt_on_expoly = *candidate;
                            }
                        if (dist2 > max_dist) {
                            max_dist = dist2;
                            pt_far_on_poly = from;
                            }
                        if (dist2 < dist_thresh) { return true; }
                        }
                    }
                return false;
                };

            // polygon pointer: depth, direction, farPoint
            std::map<const Polygon*, std::tuple<int, Point, Point>> holePropagationInfos;
            for (int layer_nr = contact_nodes.size() - 1; layer_nr > 0; layer_nr--) {
                if (print->canceled()) break;
                //m_object->print()->set_status(66, (boost::format(_u8L("Support: fix holes at layer %d")) % layer_nr).str());

                const std::vector<SupportNode*>& curr_layer_nodes = contact_nodes[layer_nr];
                SupportLayer* ts_layer = m_object->get_support_layer(layer_nr + m_raft_layers);
                assert(ts_layer != nullptr);

                // skip if current layer has no points. This fixes potential crash in get_collision (see jira BBL001-355)
                if (curr_layer_nodes.empty()) continue;
                if (ts_layer->height < EPSILON) continue;
                if (ts_layer->area_groups.empty()) continue;

                int layer_nr_lower = layer_nr - 1;
                for (; layer_nr_lower >= 0; layer_nr_lower--) {
                    if (!m_object->get_support_layer(layer_nr_lower + m_raft_layers)->area_groups.empty()) break;
                }
                if (layer_nr_lower < 0) continue;
                auto& area_groups_lower = m_object->get_support_layer(layer_nr_lower + m_raft_layers)->area_groups;

                for (const auto& area_group : ts_layer->area_groups) {
                    if (area_group.type != SupportLayer::BaseType) continue;
                    const auto& area = area_group.area;
                    for (const auto& hole : area->holes) {
                        // auto hole_bbox = get_extents(hole).polygon();
                        for (auto& area_group_lower : area_groups_lower) {
                            if (area_group.type != SupportLayer::BaseType) continue;
                            auto& base_area_lower = *area_group_lower.area;
                            Point pt_on_poly, pt_on_expoly, pt_far_on_poly;
                            // if a hole doesn't intersect with lower layer's contours, add a hole to lower layer and move it slightly to the contour
                            if (base_area_lower.contour.contains(hole.points.front()) && !intersects_contour(hole, base_area_lower, pt_on_poly, pt_on_expoly, pt_far_on_poly)) {
                                Polygon hole_lower = hole;
                                Point   direction = normal(pt_on_expoly - pt_on_poly, line_width_scaled / 2);
                                hole_lower.translate(direction);
                                // note to expand a hole, we need to do negative offset
                                auto hole_expanded = offset(hole_lower, -line_width_scaled / 4, jtSquare);
                                if (!hole_expanded.empty()) {
                                    base_area_lower.holes.push_back(std::move(hole_expanded[0]));
                                    holePropagationInfos.insert({ &base_area_lower.holes.back(), {25, direction, pt_far_on_poly} });
                                    }
                                break;
                                }
                            else if (holePropagationInfos.find(&hole) != holePropagationInfos.end() && std::get<0>(holePropagationInfos[&hole]) > 0 &&
                                base_area_lower.contour.contains(std::get<2>(holePropagationInfos[&hole]))) {
                                Polygon hole_lower = hole;
                                auto&& direction = std::get<1>(holePropagationInfos[&hole]);
                                hole_lower.translate(direction);
                                // note to shrink a hole, we need to do positive offset
                                auto  hole_expanded = offset(hole_lower, line_width_scaled / 2, jtSquare);
                                Point farPoint = std::get<2>(holePropagationInfos[&hole]) + direction * 2;
                                if (!hole_expanded.empty()) {
                                    base_area_lower.holes.push_back(std::move(hole_expanded[0]));
                                    holePropagationInfos.insert({ &base_area_lower.holes.back(), {std::get<0>(holePropagationInfos[&hole]) - 1, direction, farPoint} });
                                    }
                                break;
                                }
                            }
                        {
                        // if roof1 interface is inside a hole, need to expand the interface
                        for (auto& roof1 : ts_layer->roof_1st_layer) {
                            //if (hole.contains(roof1.contour.points.front()) && hole.contains(roof1.contour.bounding_box().center()))
                            bool is_inside_hole = std::all_of(roof1.contour.points.begin(), roof1.contour.points.end(), [&hole](Point& pt) { return hole.contains(pt); });
                            if (is_inside_hole) {
                                Polygon hole_reoriented = hole;
                                if (roof1.contour.is_counter_clockwise())
                                    hole_reoriented.make_counter_clockwise();
                                else if (roof1.contour.is_clockwise())
                                    hole_reoriented.make_clockwise();
                                auto tmp = union_({ roof1.contour }, { hole_reoriented });
                                if (!tmp.empty()) roof1.contour = tmp[0];

                                // make sure 1) roof1 and object 2) roof1 and roof, won't intersect
                                // Note: We can't replace roof1 directly, as we have recorded its address.
                                //       So instead we need to replace its members one by one.
                                auto tmp1 = diff_ex(roof1, get_collision(0, m_ts_data->layer_heights[layer_nr].obj_layer_nr));
                                tmp1 = diff_ex(tmp1, ts_layer->roof_areas);
                                if (!tmp1.empty()) {
                                    roof1.contour = std::move(tmp1[0].contour);
                                    roof1.holes = std::move(tmp1[0].holes);
                                    }
                                break;
                                }
                            }
                        }
                        }
                    }
                }
            }


#ifdef SUPPORT_TREE_DEBUG_TO_SVG
    for (int layer_nr = m_object->support_layer_count() - 1; layer_nr >= 0; layer_nr--) {
        SupportLayer* ts_layer = m_object->get_support_layer(layer_nr + m_raft_layers);
        ExPolygons& base_areas = ts_layer->base_areas;
        ExPolygons& roof_areas = ts_layer->roof_areas;
        ExPolygons& roof_1st_layer = ts_layer->roof_1st_layer;
        ExPolygons roofs = roof_areas; append(roofs, roof_1st_layer);
        if (base_areas.empty() && roof_areas.empty() && roof_1st_layer.empty()) continue;
        draw_contours_and_nodes_to_svg(debug_out_path("circles_%d_%.2f.svg", layer_nr, ts_layer->print_z), base_areas, roofs, ts_layer->lslices_extrudable, {}, {}, {"base", "roof", "lslices"}, {"blue","red","black"});
    }
#endif  // SUPPORT_TREE_DEBUG_TO_SVG

    SupportLayerPtrs& ts_layers = m_object->support_layers();
    // Orca: the vector owns its layers, so the dropped ones are deleted before they are erased.
    // std::stable_partition (unlike std::remove_if) leaves exactly the dropped layers in the tail.
    // Only heights below EPSILON are dropped; written as !(height < EPSILON), a NaN height is kept.
    auto iter = std::stable_partition(ts_layers.begin(), ts_layers.end(), [](SupportLayer* ts_layer) { return !(ts_layer->height < EPSILON); });
    for (auto it = iter; it != ts_layers.end(); ++it)
        delete *it;
    ts_layers.erase(iter, ts_layers.end());
    for (int layer_nr = 0; layer_nr < ts_layers.size(); layer_nr++) {
        ts_layers[layer_nr]->upper_layer = layer_nr != ts_layers.size() - 1 ? ts_layers[layer_nr + 1] : nullptr;
        ts_layers[layer_nr]->lower_layer = layer_nr > 0 ? ts_layers[layer_nr - 1] : nullptr;
    }
}

// MKPSupport Orca: SupportNode::diameter_angle_scale_factor is defined once in TreeSupport.cpp.

void IonianSupport::drop_nodes()
{
    const PrintObjectConfig &config = m_object->config();
    // Use Minimum Spanning Tree to connect the points on each layer and move them while dropping them down.
    const coordf_t support_extrusion_width = m_support_params.support_extrusion_width;
    const coordf_t layer_height = config.layer_height.value;
    const double angle = config.tree_support_branch_angle.value * M_PI / 180.;
    const int wall_count = std::max(1, config.tree_support_wall_count.value);
    double tan_angle = tan(angle); // when nodes are thick, they can move further. this is the max angle
    const coordf_t max_move_distance = (angle < M_PI / 2) ? (coordf_t)(tan_angle * layer_height)*wall_count : std::numeric_limits<coordf_t>::max();
    const double max_move_distance2 = max_move_distance * max_move_distance;
    const size_t tip_layers = base_radius / layer_height; //The number of layers to be shrinking the circle to create a tip. This produces a 45 degree angle.
    const coordf_t radius_sample_resolution = m_ts_data->m_radius_sample_resolution;
    const bool support_on_buildplate_only = config.support_on_build_plate_only.value;
    const bool has_belt_floor = std::abs(m_slicing_params.belt_floor_shear_factor) > EPSILON;
    const size_t bottom_interface_layers = number_of_support_interface_bottom_layers(config);
    SupportNode::diameter_angle_scale_factor = diameter_angle_scale_factor;
    float        DO_NOT_MOVER_UNDER_MM       = is_slim ? 0 : 5;                     // do not move contact points under 5mm

    auto get_max_move_dist = [this, tan_angle, support_extrusion_width](const SupportNode *node, int power = 1) {
        if (node->max_move_dist == 0) {
            node->radius        = get_radius(node);
            node->max_move_dist = std::min(tan_angle * node->height, support_extrusion_width);
        }
        double move_dist = node->max_move_dist;
        if (power == 2) move_dist = SQ(move_dist);
        return move_dist;
    };

    std::vector<LayerHeightData> &layer_heights = m_ts_data->layer_heights;
    if (layer_heights.empty()) return;

    // precalculate avoidance of all possible radii.
    // This will cause computing more (radius, layer_nr) pairs, but it's worth to do so since we are doning this in parallel.
    if (1) {
        typedef std::chrono::high_resolution_clock clock_;
        typedef std::chrono::duration<double, std::ratio<1> > second_;
        std::chrono::time_point<clock_> t0{ clock_::now() };

        // get all the possible radiis
        std::vector<std::set<coordf_t> > all_layer_radius(contact_nodes.size());
        std::vector<std::set<coordf_t>> all_layer_node_dist(contact_nodes.size());
        for (size_t layer_nr = contact_nodes.size() - 1; layer_nr > 0; layer_nr--) {
            auto& layer_radius = all_layer_radius[layer_nr];
            auto& layer_node_dist = all_layer_node_dist[layer_nr];
            for (auto* p_node : contact_nodes[layer_nr]) {
                layer_node_dist.emplace(p_node->dist_mm_to_top);
            }
            size_t layer_nr_next = layer_nr - 1;
            if (layer_nr_next <= contact_nodes.size() - 1 && layer_nr_next > 0) {
                for (auto node_dist : layer_node_dist)
                    all_layer_node_dist[layer_nr_next].emplace(node_dist + layer_heights[layer_nr].height);
            }
            for (auto node_dist : layer_node_dist) {
                layer_radius.emplace(calc_radius(node_dist));
            }
        }

        // parallel pre-compute avoidance
        tbb::parallel_for(tbb::blocked_range<size_t>(0, contact_nodes.size() - 1), [&](const tbb::blocked_range<size_t> &range) {
            for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
            for (auto node_radius : all_layer_radius[layer_nr]) {
                size_t obj_layer_nr= layer_heights[layer_nr].obj_layer_nr;
                m_ts_data->get_avoidance(node_radius, obj_layer_nr);
                get_collision(0, obj_layer_nr);
                get_collision(node_radius, obj_layer_nr);
            }
        }
        });

        double duration{ std::chrono::duration_cast<second_>(clock_::now() - t0).count() };
        BOOST_LOG_TRIVIAL(debug) << "finish pre calculate_avoidance. before m_avoidance_cache.size()=" << m_ts_data->m_avoidance_cache.size()
            << ", takes " << duration << " secs.";
    }

    m_spanning_trees.resize(contact_nodes.size());
    //m_mst_line_x_layer_contour_caches.resize(contact_nodes.size());

    for (size_t layer_nr = contact_nodes.size() - 1; layer_nr > 0; layer_nr--) // Skip layer 0, since we can't drop down the vertices there.
    {
        if (m_object->print()->canceled())
            break;

        auto& layer_contact_nodes = contact_nodes[layer_nr];
        if (layer_contact_nodes.empty())
            continue;

        int layer_nr_next = layer_nr - 1;
        coordf_t print_z = layer_heights[layer_nr].print_z;
        coordf_t print_z_next = layer_heights[layer_nr_next].print_z;
        coordf_t height_next   = layer_heights[layer_nr_next].height;
        size_t   obj_layer_nr  = layer_heights[layer_nr].obj_layer_nr;
        size_t   obj_layer_nr_next = layer_heights[layer_nr_next].obj_layer_nr;

        std::deque<std::pair<size_t, SupportNode*>> unsupported_branch_leaves; // All nodes that are leaves on this layer that would result in unsupported ('mid-air') branches.

        if (layer_nr % 16 == 0)
            ionian_trace("[IONIAN] drop_nodes layer " + std::to_string(layer_nr) + "/" + std::to_string(contact_nodes.size())
                          + " nodes=" + std::to_string(contact_nodes[layer_nr].size()));
        m_object->print()->set_status(60 + int(10 * (1 - float(layer_nr) / contact_nodes.size())), _u8L("Generating support"));// (boost::format(_u8L("Support: propagate branches at layer %d")) % layer_nr).str());

        Polygons layer_contours = m_ts_data->get_contours_with_holes(obj_layer_nr);
        //std::unordered_map<Line, bool, LineHash>& mst_line_x_layer_contour_cache = m_mst_line_x_layer_contour_caches[layer_nr];
        tbb::concurrent_unordered_map<Line, bool, LineHash> mst_line_x_layer_contour_cache;
        auto is_line_cut_by_contour = [&mst_line_x_layer_contour_cache,&layer_contours](Point a, Point b)
        {
            auto iter = mst_line_x_layer_contour_cache.find({ a, b });
            if (iter != mst_line_x_layer_contour_cache.end()) {
                if (iter->second)
                    return true;
            }
            else {
                ionian_profiler.tic();
                Line ln(b, a);
                Lines pls_intersect = intersection_ln(ln, layer_contours);
                mst_line_x_layer_contour_cache.insert({ {a, b}, !pls_intersect.empty() });
                mst_line_x_layer_contour_cache.insert({ ln, !pls_intersect.empty() });
                ionian_profiler.stage_add(STAGE_intersection_ln);
                if (!pls_intersect.empty())
                    return true;
            }
            return false;
        };

        //Group together all nodes for each part.
        const ExPolygons& parts = m_ts_data->m_layer_outlines_below[obj_layer_nr];
        std::vector<std::unordered_map<Point, SupportNode*, PointHash>> nodes_per_part(1 + parts.size()); //All nodes that aren't inside a part get grouped together in the 0th part.
        for (SupportNode* p_node : layer_contact_nodes)
        {
            const SupportNode& node = *p_node;

            if (support_on_buildplate_only && !node.to_buildplate) //Can't rest on model and unable to reach the build plate. Then we must drop the node and leave parts unsupported.
            {
                unsupported_branch_leaves.push_front({ layer_nr, p_node });
                continue;
            }
            if (node.to_buildplate || parts.empty()) //It's outside, so make it go towards the build plate.
            {
                nodes_per_part[0][node.position] = p_node;
                continue;
            }

            /* Find which part this node is located in and group the nodes in
             * the same part together. Since nodes have a radius and the
             * avoidance areas are offset by that radius, the set of parts may
             * be different per node. Here we consider a node to be inside the
             * part that is closest. The node may be inside a bigger part that
             * is actually two parts merged together due to an offset. In that
             * case we may incorrectly keep two nodes separate, but at least
             * every node falls into some group.
             */
            coordf_t closest_part_distance2 = std::numeric_limits<coordf_t>::max();
            size_t closest_part = -1;
            for (size_t part_index = 0; part_index < parts.size(); part_index++)
            {
                //constexpr bool border_result = true;
                if (is_inside_ex(parts[part_index], node.position)) //If it's inside, the distance is 0 and this part is considered the best.
                {
                    closest_part = part_index;
                    closest_part_distance2 = 0;
                    break;
                }

                Point closest_point = *parts[part_index].contour.closest_point(node.position);
                const coordf_t distance2 = vsize2_with_unscale(node.position - closest_point);
                if (distance2 < closest_part_distance2)
                {
                    closest_part_distance2 = distance2;
                    closest_part = part_index;
                }
            }
            //Put it in the best one.
            nodes_per_part[closest_part + 1][node.position] = p_node; //Index + 1 because the 0th index is the outside part.
        }

        //Create a MST for every part.
        ionian_profiler.tic();
        //std::vector<MinimumSpanningTree>& spanning_trees = m_spanning_trees[layer_nr];
        std::vector<MinimumSpanningTree> spanning_trees;
        for (const std::unordered_map<Point, SupportNode*, PointHash>& group : nodes_per_part)
        {
            std::vector<Point> points_to_buildplate;
            for (const std::pair<const Point, SupportNode*>& entry : group)
            {
                points_to_buildplate.emplace_back(entry.first); //Just the position of the node.
            }
            spanning_trees.emplace_back(points_to_buildplate);
        }
        ionian_profiler.stage_add(STAGE_MinimumSpanningTree);

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
        coordf_t branch_radius_temp = 0;
        coordf_t max_y = std::numeric_limits<coordf_t>::min();
        draw_layer_mst(debug_out_path("mtree_%.2f.svg", print_z), spanning_trees, m_object->get_layer(obj_layer_nr)->lslices_extrudable);
#endif
        for (size_t group_index = 0; group_index < nodes_per_part.size(); group_index++)
        {
            auto& nodes_this_part = nodes_per_part[group_index];
            const MinimumSpanningTree& mst = spanning_trees[group_index];
            //In the first pass, merge all nodes that are close together.
            std::vector<std::pair<const Point, SupportNode*>> nodes_vec(nodes_this_part.begin(), nodes_this_part.end());
            // Sequential: nodes merge into and invalidate each other in place, so parallel execution
            // makes the merge order (and thus the result) depend on thread scheduling.
            std::for_each(nodes_vec.begin(), nodes_vec.end(), [&](const std::pair<const Point, SupportNode*>& entry) {
                SupportNode* p_node = entry.second;
                SupportNode& node = *p_node;
                if (!p_node->valid)
                {
                    return; //Delete this node (don't create a new node for it on the next layer).
                }
                const std::vector<Point>& neighbours = mst.adjacent_nodes(node.position);
                if (node.type == ePolygon) {
                    // Remove all circle neighbours that are completely inside the polygon and merge them into this node.
                    for (const Point &neighbour : neighbours) {
                        SupportNode *    neighbour_node          = nodes_this_part[neighbour];
                        if (neighbour_node->valid == false) continue;
                        if (neighbour_node->type == ePolygon) continue;
                        coord_t    neighbour_radius = scale_(neighbour_node->radius);
                        Point     pt_north = neighbour + Point(0, neighbour_radius), pt_south = neighbour - Point(0, neighbour_radius),
                              pt_west = neighbour - Point(neighbour_radius, 0), pt_east = neighbour + Point(neighbour_radius, 0);
                        if (is_inside_ex(node.overhang, neighbour) && is_inside_ex(node.overhang, pt_north) && is_inside_ex(node.overhang, pt_south)
                            && is_inside_ex(node.overhang, pt_west) && is_inside_ex(node.overhang, pt_east)){
                            node.distance_to_top           = std::max(node.distance_to_top, neighbour_node->distance_to_top);
                            node.support_roof_layers_below = std::max(node.support_roof_layers_below, neighbour_node->support_roof_layers_below);
                            node.dist_mm_to_top            = std::max(node.dist_mm_to_top, neighbour_node->dist_mm_to_top);
                            node.merged_neighbours.push_front(neighbour_node);
                            node.merged_neighbours.insert(node.merged_neighbours.end(), neighbour_node->merged_neighbours.begin(), neighbour_node->merged_neighbours.end());
                            neighbour_node->valid = false;
                        }
                    }
                } else if (neighbours.size() == 1 && vsize2_with_unscale(neighbours[0] - node.position) < get_max_move_dist(p_node, 2) &&
                           mst.adjacent_nodes(neighbours[0]).size() == 1 &&
                           nodes_this_part[neighbours[0]]->type!=ePolygon) // We have just two nodes left, and they're very close, and the only neighbor is not ePolygon
                {
                    //Insert a completely new node and let both original nodes fade.
                    Point next_position = (node.position + neighbours[0]) / 2; //Average position of the two nodes.
                    coordf_t next_radius = calc_radius(node.dist_mm_to_top+height_next);
                    const ExPolygons& avoid_layer = get_avoidance(next_radius, obj_layer_nr_next);
                    if (group_index == 0)
                    {
                        //Avoid collisions.
                        const coordf_t max_move_between_samples = max_move_distance + radius_sample_resolution + EPSILON; //100 micron extra for rounding errors.
                        move_out_expolys(avoid_layer, next_position, radius_sample_resolution + EPSILON, max_move_between_samples);
                    }

                    SupportNode* neighbour = nodes_this_part[neighbours[0]];
                    SupportNode* node_parent;
                    if (p_node->parent && neighbour->parent)
                        node_parent = (node.dist_mm_to_top >= neighbour->dist_mm_to_top) ? p_node : neighbour;
                    else
                        node_parent = p_node->parent ? p_node : neighbour;
                    // Make sure the next pass doesn't drop down either of these (since that already happened).
                    node_parent->merged_neighbours.push_front(node_parent == p_node ? neighbour : p_node);
                    // Belt floor: a merged node ends once its whole circle is in the belt
                    // (its slices are clipped to the belt plane in draw_circles(), so it
                    // tapers to a tip on the belt).  Treat as object-surface termination
                    // (not buildplate) so the node gets floor/interface areas instead of
                    // base pads.
                    if (has_belt_floor && belt_node_landed(next_position, std::max(node.radius, neighbour->radius), print_z_next)) {
                        std::scoped_lock lock(m_ts_data->m_mutex);
                        node_parent->to_buildplate = false;
                        neighbour->valid = false;
                        p_node->valid = false;
                    } else {
                        const bool to_buildplate = !is_inside_ex(get_collision(0, obj_layer_nr_next), next_position);
                        SupportNode* next_node = m_ts_data->create_node(next_position, node_parent->distance_to_top + 1, obj_layer_nr_next,
                            node_parent->support_roof_layers_below - (node_parent->distance_to_top >= 0 ? 1 : 0),
                            to_buildplate, node_parent, print_z_next, height_next);
                        get_max_move_dist(next_node);
                        std::scoped_lock lock(m_ts_data->m_mutex);
                        contact_nodes[layer_nr_next].push_back(next_node);
                        neighbour->valid = false;
                        p_node->valid = false;
                    }
                }
                else if (neighbours.size() > 1) //Don't merge leaf nodes because we would then incur movement greater than the maximum move distance.
                {
                    //Remove all neighbours that are too close and merge them into this node.
                    for (const Point& neighbour : neighbours)
                    {
                        if (vsize2_with_unscale(neighbour - node.position) < get_max_move_dist(&node,2))
                        {
                            SupportNode* neighbour_node = nodes_this_part[neighbour];
                            if (neighbour_node->type == ePolygon) continue;
                            // only allow bigger node to merge smaller nodes. See STUDIO-6326
                            if(node.dist_mm_to_top < neighbour_node->dist_mm_to_top) continue;

                            m_ts_data->m_mutex.lock();
                            if (p_node->valid)
                            {  // since we are processing all nodes in parallel, p_node may have been deleted by another thread. In this case, we should not delete neighbour_node.
                                node.merged_neighbours.push_front(neighbour_node);
                                node.merged_neighbours.insert(node.merged_neighbours.end(), neighbour_node->merged_neighbours.begin(), neighbour_node->merged_neighbours.end());
                                neighbour_node->valid = false;
                            }
                            m_ts_data->m_mutex.unlock();
                        }
                    }
                }
            }
            );

            //In the second pass, move all middle nodes.
            // Still parallel: this pass only reads other nodes. Side effects (invalidation, new
            // nodes, contact_nodes/unsupported_branch_leaves updates) are recorded per node and
            // applied afterwards in node order. Node creation must be deferred too, since
            // SupportNode's constructor writes `parent->child = this` on other nodes.
            struct PendingNode {
                Point        position;
                int          distance_to_top           = 0;
                int          support_roof_layers_below = 0;
                bool         to_buildplate             = false;
                SupportNode *parent                    = nullptr;
                bool         zero_max_move             = false;
                bool         has_overhang              = false;
                ExPolygon    overhang;
                bool         clamp_radius              = false;
                coordf_t     parent_radius             = 0;
                double       dist_to_outer             = 0;
            };
            struct PassTwoResult {
                bool                     invalidate       = false;
                bool                     unsupported_leaf = false;
                std::vector<PendingNode> pending;
            };
            std::vector<PassTwoResult> pass2_results(nodes_vec.size());
            auto pass2_body = [&](size_t node_idx) {
                const std::pair<const Point, SupportNode*>& entry = nodes_vec[node_idx];
                PassTwoResult& pass2_out = pass2_results[node_idx];

                SupportNode* p_node = entry.second;
                const SupportNode& node = *p_node;
                if (!p_node->valid)
                {
                    return;
                }
                if (node.type == ePolygon) {
                    // polygon node do not merge or move
                    const bool to_buildplate = true;
                    // keep only the part that won't be removed by the next layer
                    ExPolygons overhangs_next = diff_clipped({ node.overhang }, get_collision(0, obj_layer_nr_next));
                    for(auto& overhang:overhangs_next) {
                        Point        next_pt     = overhang.contour.centroid();
                        // Belt floor: a polygon node ends once all of it is in the belt.
                        // Treat as object-surface termination (not buildplate).
                        if (has_belt_floor && belt_polygon_landed(overhang, print_z_next)) {
                            p_node->to_buildplate = false;
                            continue;
                        }
                        PendingNode pending;
                        pending.position                  = next_pt;
                        pending.distance_to_top           = p_node->distance_to_top + 1;
                        pending.support_roof_layers_below = p_node->support_roof_layers_below - (p_node->distance_to_top >= 0 ? 1 : 0);
                        pending.to_buildplate             = to_buildplate;
                        pending.parent                    = p_node;
                        pending.zero_max_move             = true;
                        pending.has_overhang              = true;
                        pending.overhang                  = std::move(overhang);
                        pass2_out.pending.emplace_back(std::move(pending));

                    }
                    return;
                }

                //If the branch falls completely inside a collision area (the entire branch would be removed by the X/Y offset), delete it.
                if (group_index > 0 && is_inside_ex(get_collision(0, obj_layer_nr), node.position))
                {
                    std::scoped_lock lock(m_ts_data->m_mutex);
                    const coordf_t branch_radius_node = get_radius(p_node);
                    Point to_outside = projection_onto(get_collision(0, obj_layer_nr), node.position);
                    double dist2_to_outside = vsize2_with_unscale(node.position - to_outside);
                    if (dist2_to_outside >= branch_radius_node * branch_radius_node) //Too far inside.
                    {
                        if (support_on_buildplate_only)
                        {
                            pass2_out.unsupported_leaf = true;
                        }
                        else {
                            pass2_out.invalidate = true;
                        }
                        return;
                    }
                    // if the link between parent and current is cut by contours, mark current as bottom contact node
                    if (p_node->parent && intersection_ln({p_node->position, p_node->parent->position}, layer_contours).empty()==false)
                    {
                        pass2_out.invalidate = true;
                        return;
                    }
                }
                Point next_layer_vertex = node.position;
                Point move_to_neighbor_center;
                std::vector<Point>       moves;
                std::vector<float>       weights;
                const std::vector<Point>& neighbours = mst.adjacent_nodes(node.position);
                // 1. do not merge neighbors under 5mm
                // 2. Only merge node with single neighbor in distance between [max_move_distance, 10mm/layer_height]
                float dist2_to_first_neighbor = neighbours.empty() ? 0 : vsize2_with_unscale(neighbours[0] - node.position);
                if (node.print_z > DO_NOT_MOVER_UNDER_MM &&
                    (neighbours.size() > 1 || (neighbours.size() == 1 && dist2_to_first_neighbor >= get_max_move_dist(p_node, 2)))) // Only nodes that aren't about to collapse.
                {
                    // Move towards the average position of all neighbours.
                    Point sum_direction(0, 0);
                    for (const Point &neighbour : neighbours) {
                        // do not move to the neighbor to be deleted
                        SupportNode *neighbour_node = nodes_this_part[neighbour];
                        if (!neighbour_node->valid) continue;

                        Point direction = neighbour - node.position;
                        // do not move to neighbor that's too far away (即使以最大速度移动，在接触热床之前都无法汇聚)
                        float dist2_to_neighbor = vsize2_with_unscale(direction);

                        coordf_t branch_bottom_radius = calc_radius(node.dist_mm_to_top + node.print_z);
                        coordf_t neighbour_bottom_radius = calc_radius(neighbour_node->dist_mm_to_top + neighbour_node->print_z);
                        double max_converge_distance = tan_angle * (p_node->print_z - DO_NOT_MOVER_UNDER_MM) + std::max(branch_bottom_radius, neighbour_bottom_radius);
                        if (dist2_to_neighbor > max_converge_distance * max_converge_distance) continue;

                        if (is_line_cut_by_contour(node.position, neighbour)) continue;

                        if (!is_strong)
                            sum_direction += direction * (1 / dist2_to_neighbor);
                        else
                            sum_direction += direction;
                    }

                    if (!is_strong)
                        move_to_neighbor_center = sum_direction;
                    else {
                        if (vsize2_with_unscale(sum_direction) <= get_max_move_dist(p_node, 2)) {
                            move_to_neighbor_center = sum_direction;
                        } else {
                            move_to_neighbor_center = normal(sum_direction, scale_(get_max_move_dist(p_node)));
                        }
                    }
                }

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
                if (node.position(1) > max_y) {
                    max_y              = node.position(1);
                    branch_radius_temp = get_radius(p_node);
                }
#endif
                coordf_t next_radius = calc_radius(node.dist_mm_to_top + height_next);
                const ExPolygons& avoidance_next = get_avoidance(next_radius, obj_layer_nr_next);

                Point  to_outside         = projection_onto(avoidance_next, node.position);
                Point  direction_to_outer = to_outside - node.position;
                double dist2_to_outer     = vsize2_with_unscale(direction_to_outer);
                // don't move if
                // 1) line of node and to_outside is cut by contour (means supports may intersect with object)
                // 2) it's impossible to move to build plate
                if (is_line_cut_by_contour(node.position, to_outside) || dist2_to_outer > max_move_distance2 * SQ(obj_layer_nr) ||
                    !is_inside_ex(avoidance_next, node.position)) {
                    // try move to outside of lower layer instead
                    Point candidate_vertex = node.position;
                    const coordf_t max_move_between_samples = max_move_distance + radius_sample_resolution + EPSILON; // 100 micron extra for rounding errors.
                    // use get_collision instead of get_avoidance here (See STUDIO-4252)
                    bool           is_outside               = move_out_expolys(get_collision(next_radius,obj_layer_nr_next), candidate_vertex, max_move_between_samples, max_move_between_samples);
                    if (is_outside) {
                        direction_to_outer = candidate_vertex - node.position;
                        dist2_to_outer    = vsize2_with_unscale(direction_to_outer);
                    } else {
                        direction_to_outer = Point(0, 0);
                        dist2_to_outer     = 0;
                    }
                }
                // move to the averaged direction of neighbor center and contour edge if they are roughly same direction
                Point movement;
                if (!is_strong)
                    movement = move_to_neighbor_center*2 + (dist2_to_outer > EPSILON ? direction_to_outer * (1 / dist2_to_outer) : Point(0, 0));
                else {
                    if (movement.dot(move_to_neighbor_center) >= 0.2 || move_to_neighbor_center == Point(0, 0))
                        movement = direction_to_outer + move_to_neighbor_center;
                    else
                        movement = move_to_neighbor_center; // otherwise move to neighbor center first
                }

                if (node.is_sharp_tail && node.dist_mm_to_top < 3) {
                    movement = normal(node.skin_direction, scale_(get_max_move_dist(&node)));
                }
                else if (dist2_to_outer > 0)
                    movement = normal(direction_to_outer, scale_(get_max_move_dist(&node)));
                else
                    movement = normal(move_to_neighbor_center, scale_(get_max_move_dist(&node)));

                next_layer_vertex += movement;

                if (group_index == 0 && 0) {
                    // Avoid collisions.
                    const coordf_t max_move_between_samples = get_max_move_dist(&node, 1) + radius_sample_resolution + EPSILON; // 100 micron extra for rounding errors.
                    bool           is_outside               = move_out_expolys(avoidance_next, next_layer_vertex, radius_sample_resolution + EPSILON, max_move_between_samples);
                    if (!is_outside) {
                        Point candidate_vertex = node.position;
                        is_outside             = move_out_expolys(avoidance_next, candidate_vertex, radius_sample_resolution + EPSILON, max_move_between_samples);
                        if (is_outside) { next_layer_vertex = candidate_vertex; }
                    }
                }
                // Belt floor: a node ends once its whole circle is in the belt; until
                // then it keeps dropping and draw_circles() clips each layer's circle
                // to the belt plane, so the branch tapers to a tip on the belt.
                // Treat as object-surface termination (not buildplate).
                if (has_belt_floor && belt_node_landed(next_layer_vertex, node.radius, print_z_next)) {
                    p_node->to_buildplate = false;
                    return; // from parallel_for_each lambda
                }
                const ExPolygons& next_collision = get_collision(0, obj_layer_nr_next);
                const bool to_buildplate = !is_inside_ex(next_collision, next_layer_vertex);
                // don't increase radius if next node will collide partially with the object (STUDIO-7883)
                to_outside             = projection_onto(next_collision, next_layer_vertex);
                direction_to_outer     = to_outside - node.position;
                double dist_to_outer   = unscale_(direction_to_outer.cast<double>().norm());
                PendingNode pending;
                pending.position                  = next_layer_vertex;
                pending.distance_to_top           = node.distance_to_top + 1;
                pending.support_roof_layers_below = node.support_roof_layers_below - (node.distance_to_top >= 0 ? 1 : 0);
                pending.to_buildplate             = to_buildplate;
                pending.parent                    = p_node;
                pending.clamp_radius              = true;
                pending.parent_radius             = node.radius;
                pending.dist_to_outer             = dist_to_outer;
                pass2_out.pending.emplace_back(std::move(pending));
            };
            tbb::parallel_for(tbb::blocked_range<size_t>(0, nodes_vec.size()),
                [&pass2_body](const tbb::blocked_range<size_t>& node_range) {
                    for (size_t node_idx = node_range.begin(); node_idx < node_range.end(); ++ node_idx)
                        pass2_body(node_idx);
                });
            // Apply the recorded side effects in node order.
            for (size_t node_idx = 0; node_idx < nodes_vec.size(); ++ node_idx) {
                PassTwoResult& pass2_out = pass2_results[node_idx];
                for (PendingNode& pending : pass2_out.pending) {
                    SupportNode* next_node = m_ts_data->create_node(pending.position, pending.distance_to_top, obj_layer_nr_next,
                        pending.support_roof_layers_below, pending.to_buildplate, pending.parent, print_z_next, height_next);
                    if (pending.zero_max_move)
                        next_node->max_move_dist = 0;
                    if (pending.has_overhang)
                        next_node->overhang = std::move(pending.overhang);
                    if (pending.clamp_radius) {
                        next_node->radius = std::max(pending.parent_radius, std::min(next_node->radius, pending.dist_to_outer));
                        get_max_move_dist(next_node);
                    }
                    contact_nodes[layer_nr_next].push_back(next_node);
                }
                if (pass2_out.unsupported_leaf)
                    unsupported_branch_leaves.push_front({ layer_nr, nodes_vec[node_idx].second });
                if (pass2_out.invalidate)
                    nodes_vec[node_idx].second->valid = false;
            }
        }

#ifdef SUPPORT_TREE_DEBUG_TO_SVG
        if (contact_nodes[layer_nr].empty() == false) {
            draw_contours_and_nodes_to_svg(debug_out_path("contact_points_%.2f.svg", contact_nodes[layer_nr][0]->print_z), get_collision(0,obj_layer_nr_next),
                                           get_avoidance(branch_radius_temp, obj_layer_nr),
                                           m_ts_data->m_layer_outlines[obj_layer_nr],
            contact_nodes[layer_nr], contact_nodes[layer_nr_next], { "overhang","avoid","outline" }, { "blue","red","yellow" });

            BOOST_LOG_TRIVIAL(debug) << "drop_nodes layer->next " << layer_nr << "->" << layer_nr_next << ", print_z=" << print_z
                << ", num points: " << contact_nodes[layer_nr].size() << "->" << contact_nodes[layer_nr_next].size();
            for (size_t i = 0; i < std::min(size_t(5), contact_nodes[layer_nr].size()); i++) {
                auto &node = contact_nodes[layer_nr][i];
                BOOST_LOG_TRIVIAL(debug) << "\t node " << i << ", pos=" << node->position << ", move = " << node->movement;
            }
        }
#endif

        // Prune all branches that couldn't find support on either the model or the buildplate (resulting in 'mid-air' branches).
        for (;! unsupported_branch_leaves.empty(); unsupported_branch_leaves.pop_back())
        {
            const auto& entry = unsupported_branch_leaves.back();
            SupportNode* i_node = entry.second;
            for (; i_node != nullptr; i_node = i_node->parent)
            {
                size_t i_layer = i_node->obj_layer_nr;
                {
                    // update the parent-child chain
                    if (i_node->parent) {
                        i_node->parent->child = i_node->child;
                        for (SupportNode* parent : i_node->parents) {
                        if (parent->child==i_node)
                            parent->child = i_node->child;
                        }
                    }
                    if (i_node->child) {
                        i_node->child->parent = i_node->parent;
                        i_node->child->parents.erase(std::find(i_node->child->parents.begin(), i_node->child->parents.end(), i_node));
                        append(i_node->child->parents, i_node->parents);
                    }
                    i_node->is_processed = true;  // mark to be deleted later

                    for (SupportNode* neighbour : i_node->merged_neighbours)
                    {
                        if (neighbour && !neighbour->is_processed)
                            unsupported_branch_leaves.push_front({ i_layer, neighbour });
                    }
                }
            }
        }
        for (auto &layer_contact_nodes : contact_nodes) {
            if (!layer_contact_nodes.empty())
                layer_contact_nodes.erase(std::remove_if(layer_contact_nodes.begin(), layer_contact_nodes.end(), [](SupportNode *node) { return node->is_processed; }),
                                          layer_contact_nodes.end());
        }
    }

    BOOST_LOG_TRIVIAL(debug) << "after m_avoidance_cache.size()=" << m_ts_data->m_avoidance_cache.size();
}

void IonianSupport::smooth_nodes()
{
    for (int layer_nr = 0; layer_nr < contact_nodes.size(); layer_nr++) {
        std::vector<SupportNode *> &curr_layer_nodes = contact_nodes[layer_nr];
        if (curr_layer_nodes.empty()) continue;
        for (SupportNode *node : curr_layer_nodes) {
            node->is_processed = false;
        }
    }
    
    for (int layer_nr = 0; layer_nr< contact_nodes.size(); layer_nr++) {
        std::vector<SupportNode *> &curr_layer_nodes = contact_nodes[layer_nr];
        if (curr_layer_nodes.empty()) continue;
        for (SupportNode *node : curr_layer_nodes) {
            if (!node->is_processed) {
                std::vector<Point> pts;
                std::vector<double> radii;
                std::vector<SupportNode *>   branch;
                SupportNode *              p_node = node;
                // add a fixed head if it's not a polygon node, see STUDIO-4403
                // Polygon node can't be added because the move distance might be huge, making the nodes in between jump and dangling
                if (node->child && node->child->type!=ePolygon) {
                    pts.push_back(p_node->child->position);
                    radii.push_back(p_node->child->radius);
                    branch.push_back(p_node->child);
                }
                do {
                    pts.push_back(p_node->position);
                    radii.push_back(p_node->radius);
                    branch.push_back(p_node);
                    p_node = p_node->parent;
                } while (p_node && !p_node->is_processed);
                if (pts.size() < 3) continue;

                std::vector<Point> pts1 = pts;
                std::vector<double> radii1 = radii;
                // TODO here we assume layer height gap is constant. If not true, need to consider height jump
                const int iterations = 100;
                for (size_t k = 0; k < iterations; k++) {
                    for (size_t i = 1; i < pts.size() - 1; i++) {
                        Point pt = ( pts[i - 1] + pts[i] + pts[i + 1] ) / 3;
                        pts1[i] = pt;
                        radii1[i] = (radii[i - 1] + radii[i] + radii[i + 1] ) / 3;
                        if (k == iterations - 1) {
                            branch[i]->position = pt;
                            branch[i]->radius = radii1[i];
                            branch[i]->movement = (pts[i + 1] - pts[i - 1]) / 2;
                            branch[i]->is_processed = true;
                            BOOST_LOG_TRIVIAL(info) << "smooth_nodes: layer_nr=" << layer_nr << ", i=" << i << ", pt=" << pt << ", movement=" << branch[i]->movement << ", radius=" << branch[i]->radius;
                        }
                    }
                    if (k < iterations - 1) {
                        std::swap(pts, pts1);
                        std::swap(radii, radii1);
                    }
                }
            }
        }
    }
}

std::vector<LayerHeightData> IonianSupport::plan_layer_heights()
{
    std::vector<LayerHeightData> layer_heights;
    std::map<coordf_t, coordf_t> z_heights; // print_z:height
    if (!m_support_params.independent_layer_height) {
        layer_heights.resize(m_object->layer_count());
        for (int layer_nr = 0; layer_nr < m_object->layer_count(); layer_nr++) {
            z_heights[m_object->get_layer(layer_nr)->print_z] = m_object->get_layer(layer_nr)->height;
            layer_heights[layer_nr] = {m_object->get_layer(layer_nr)->print_z, m_object->get_layer(layer_nr)->height, size_t(layer_nr)};
        }
    } else {
        const coordf_t               max_layer_height = m_slicing_params.max_suport_layer_height;
        const coordf_t               min_layer_height = m_slicing_params.min_layer_height;
        std::map<coordf_t, coordf_t> bounds; // print_z: height
        // Keep first layer still
        bounds[m_object->get_layer(0)->print_z] = {m_object->get_layer(0)->height};
        std::vector<float> obj_layer_zs;
        obj_layer_zs.reserve(m_object->layer_count());
        for (const Layer *l : m_object->layers()) obj_layer_zs.emplace_back((float) l->print_z);
        z_heights[m_object->get_layer(0)->print_z] = m_object->get_layer(0)->height;
        const coordf_t min_print_z = m_object->get_layer(0)->print_z;
        // Collect top contact layers
        for (int layer_nr = 1; layer_nr < contact_nodes.size(); layer_nr++) {
            if (!contact_nodes[layer_nr].empty()) {
                coordf_t print_z = contact_nodes[layer_nr].front()->print_z;
                coordf_t height = contact_nodes[layer_nr].front()->height;
                // insertion will fail if there is already a key of print_z, so no need to check
                bounds.insert({print_z, height});
                bounds.insert({std::max(min_print_z, print_z - height), 0}); // the bottom_z of the layer
            }
        }

        auto it1 = bounds.begin();
        auto it2 = std::next(it1);
        for (; it2 != bounds.end(); it2++) {
            coordf_t z2   = it2->first;
            coordf_t h2   = it2->second;
            coordf_t z1   = it1->first;
            coordf_t h1   = it1->second;
            coordf_t dist = z2 - z1;
            if (dist < min_layer_height - EPSILON) continue;

            BOOST_LOG_TRIVIAL(trace) << format("plan_layer_heights0 (%.2f,%.2f)->(%.2f,%.2f): ", z1, h1, z2, h2);

            // Insert intermediate layers.
            size_t   n_layers_extra = size_t(ceil(dist / max_layer_height));
            coordf_t step = dist / coordf_t(n_layers_extra);
            coordf_t print_z        = z1 + step;
            for (int i = 0; i < n_layers_extra; i++, print_z += step) {
                z_heights[print_z] = step;
                BOOST_LOG_TRIVIAL(debug) << "plan_layer_heights add entry print_z, height: " << print_z << " " << step;
            }
            it1=it2;
        }

        // map z_heights to layer_heights
        int i                = 0;
        size_t obj_layer_nr     = 0;
        layer_heights.resize(z_heights.size());
        for (auto it = z_heights.begin(); it != z_heights.end(); it++, i++) {
            coordf_t print_z         = it->first;
            coordf_t height          = it->second;
            while (obj_layer_nr < obj_layer_zs.size() && obj_layer_zs[obj_layer_nr] < print_z - height / 2) obj_layer_nr++;
            layer_heights[i]       = {print_z, height, obj_layer_nr};

        }
    }

    // add support layers according to layer_heights
    int support_layer_nr = m_raft_layers;
    for (size_t i = 0; i < layer_heights.size(); i++, support_layer_nr++) {
        // SupportLayer *ts_layer = m_object->add_tree_support_layer(support_layer_nr, layer_heights[i].print_z, layer_heights[i].height, layer_heights[i].print_z);

        // ORCA: add_tree_support_layer() argument order is (id, height, print_z, slice_z).
        // Passing print_z as height breaks support layer geometry.
        SupportLayer *ts_layer = m_object->add_tree_support_layer(support_layer_nr, layer_heights[i].height, layer_heights[i].print_z, layer_heights[i].print_z);

        if (ts_layer->id() > m_raft_layers) {
            SupportLayer *lower_layer = m_object->get_support_layer(ts_layer->id() - 1);
            if (lower_layer) {
                lower_layer->upper_layer = ts_layer;
                ts_layer->lower_layer    = lower_layer;
            }
        }
    }


    // re-distribute contact_nodes to support layers
    decltype(contact_nodes) contact_nodes2(support_layer_nr);
    for (int layer_nr = 0; layer_nr < contact_nodes.size(); layer_nr++) {
        if (contact_nodes[layer_nr].empty()) continue;
        SupportNode *node1 = contact_nodes[layer_nr].front();
        auto         it    = std::min_element(layer_heights.begin(), layer_heights.end(), [node1](const LayerHeightData &l1, const LayerHeightData &l2) {
            return std::abs(l1.print_z - node1->print_z) < std::abs(l2.print_z - node1->print_z);
        });
        if (it == layer_heights.end()) it = std::prev(it);
        int layer_nr2 = std::distance(layer_heights.begin(), it);
        contact_nodes2[layer_nr2].insert(contact_nodes2[layer_nr2].end(), contact_nodes[layer_nr].begin(), contact_nodes[layer_nr].end());
    }
    contact_nodes = contact_nodes2;

    // adjust contact nodes' distance_to_top and support_roof_layers_below according to layer_heights
    // In case of very large top z distance, one gap layer is not enough, we need to split it into multiple layers
    for (int layer_nr = 0; layer_nr < contact_nodes.size(); layer_nr++) {
        if (contact_nodes[layer_nr].empty()) continue;
        SupportNode *node1 = contact_nodes[layer_nr].front();
        BOOST_LOG_TRIVIAL(debug) << format("plan_layer_heights node1->layer_nr,printz,height,distance_to_top: %d, %.2f,%.2f, %d", layer_nr, node1->print_z, node1->height, node1->distance_to_top)
                                 << ", object_layer_zs[" << layer_heights[layer_nr].obj_layer_nr << "]=" << m_object->get_layer(layer_heights[layer_nr].obj_layer_nr)->print_z;
        coordf_t new_height = layer_heights[layer_nr].height;
        if (std::abs(node1->height - new_height) < EPSILON) continue;
        if (top_z_distance < EPSILON && node1->height < EPSILON) continue; // top_z_distance==0, this is soluable interface
        coordf_t              accum_height = 0;
        int                   num_layers   = 0;
        for (int i=layer_nr;i>=0;i--){
            if (layer_heights[i].height > EPSILON) {
                accum_height += layer_heights[i].height;
                num_layers++;
                if (accum_height > node1->height - EPSILON) break;
            }
        }
        BOOST_LOG_TRIVIAL(debug) << format("plan_layer_heights adjust node's height print_z[%d]=%.2f: (%.3f,%d)->(%.3f,%.3f,%d)", layer_nr, node1->print_z,
            node1->height, node1->distance_to_top, new_height, accum_height, -num_layers);
        for (SupportNode *node : contact_nodes[layer_nr]) {
            node->height          = new_height;
            node->distance_to_top = -num_layers;
        }
    }

    // log layer_heights
    for (size_t i = 0; i < layer_heights.size(); i++) {
        //if (layer_heights[i].height > EPSILON)
            BOOST_LOG_TRIVIAL(trace) << format("plan_layer_heights[%d] print_z, height: %.2f, %.2f",i, layer_heights[i].print_z, layer_heights[i].height);
    }
    return layer_heights;
}

void IonianSupport::generate_contact_points()
{
    const PrintObjectConfig &config = m_object->config();
    const coordf_t point_spread = scale_(config.tree_support_branch_distance.value);
    const coordf_t max_bridge_length = scale_(config.max_bridge_length.value);
    coord_t    radius_scaled         = scale_(base_radius);
    bool       on_buildplate_only    = m_object_config->support_on_build_plate_only.value;
    const bool has_belt_floor = std::abs(m_slicing_params.belt_floor_shear_factor) > EPSILON;

    //First generate grid points to cover the entire area of the print.
    BoundingBox bounding_box = m_object->bounding_box();
    const Point bounding_box_size = bounding_box.max - bounding_box.min;
    constexpr double rotate_angle = 22.0 / 180.0 * M_PI;

    const auto center = bounding_box_middle(bounding_box);
    const auto sin_angle = std::sin(rotate_angle);
    const auto cos_angle = std::cos(rotate_angle);
    const Point rotated_dims = Point(
        bounding_box_size(0) * cos_angle + bounding_box_size(1) * sin_angle,
        bounding_box_size(0) * sin_angle + bounding_box_size(1) * cos_angle) / 2;

    std::vector<Point> grid_points;
    coordf_t sample_step = std::max(point_spread, max_bridge_length / 2);
    for (auto x = -rotated_dims(0); x < rotated_dims(0); x += sample_step) {
        for (auto y = -rotated_dims(1); y < rotated_dims(1); y += sample_step) {
            Point pt(x, y);
            pt.rotate(cos_angle, sin_angle);
            pt += center;
            if (bounding_box.contains(pt)) {
                grid_points.push_back(pt);
            }
        }
    }

    const coordf_t layer_height = config.layer_height.value;
    coordf_t       z_distance_top = this->top_z_distance;
  //  if (!m_support_params.independent_layer_height) {
  //      z_distance_top = round(z_distance_top / layer_height) * layer_height;
  //  // BBS: add extra distance if thick bridge is enabled
  //  // Note: normal support uses print_z, but tree support uses integer layers, so we need to subtract layer_height
  //  if (!m_slicing_params.zero_gap_interface_top && m_object_config->thick_bridges) {
  //      z_distance_top += m_object->layers()[0]->regions()[0]->region().bridging_height_avg(m_object->print()->config()) - layer_height;
		//}
  //  }
    const int z_distance_top_layers = round_up_divide(scale_(z_distance_top), scale_(layer_height)) + 1; //Support must always be 1 layer below overhang.
    int gap_layers = z_distance_top == 0 ? 0 : 1;

    size_t support_roof_layers = config.support_interface_top_layers.value;
    coordf_t  thresh_angle = std::min(89.f, config.support_threshold_angle.value < EPSILON ? 30.f : config.support_threshold_angle.value);
    coordf_t  half_overhang_distance = scale_(tan(thresh_angle * M_PI / 180.0) * layer_height / 2);

    // fix bug of generating support for very thin objects
    if (m_object->layers().size() <= z_distance_top_layers + 1)
        return;

    contact_nodes.clear();
    contact_nodes.resize(m_object->layers().size());

    tbb::spin_mutex mtx;

    // add vertical enforcer points
    std::vector<float> zs = zs_from_layers(m_object->layers());
    std::vector<std::vector<std::pair<Point,Point>>> vertical_enforcer_points_by_layers(m_object->layer_count());
    for (auto& pt_and_normal : m_vertical_enforcer_points) {
        auto pt = pt_and_normal.first;
        auto normal = pt_and_normal.second;  // normal seems useless
        auto iter = std::lower_bound(zs.begin(), zs.end(), pt.z());
        if (iter != zs.end()) {
            size_t layer_nr = iter - zs.begin();
            if (layer_nr > 0 && layer_nr < contact_nodes.size()) {
                vertical_enforcer_points_by_layers[layer_nr].push_back({ to_2d(pt).cast<coord_t>(),scaled(to_2d(normal)) });
            }
        }
    }

    int      nonempty_layers = 0;
    tbb::concurrent_vector<Slic3r::Vec3f> all_nodes;
    tbb::parallel_for(tbb::blocked_range<size_t>(1, m_object->layers().size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t layer_nr = range.begin(); layer_nr < range.end(); layer_nr++) {
            if (m_object->print()->canceled())
                break;
            Layer* layer = m_object->get_layer(layer_nr);
            auto& curr_nodes = contact_nodes[layer_nr-1];

            std::unordered_set<Point, PointHash> already_inserted;
            auto                                 bottom_z = m_object->get_layer(layer_nr)->bottom_z();
            bool                                 added = false; // Did we add a point this way?
            bool                                 is_sharp_tail = false;

            // take the least restrictive avoidance possible
            ExPolygons relevant_forbidden = offset_ex(m_ts_data->m_layer_outlines[layer_nr - 1], scale_(MIN_BRANCH_RADIUS));
            // prevent rounding errors down the line, points placed directly on the line of the forbidden area may not be added otherwise.
            relevant_forbidden = offset_ex(union_ex(relevant_forbidden), scaled<float>(0.005), jtMiter, 1.2);


            auto insert_point = [&](Point pt, const ExPolygon& overhang, double radius, bool force_add = false, bool add_interface=true) {
                // Belt floor: skip contact points whose bottom_z is at or below
                // the belt floor at this XY position (overhang rests on the belt).
                if (has_belt_floor && bottom_z <= belt_floor_print_z(pt))
                    return (SupportNode*) nullptr;
                Point        hash_pos = pt / ((radius_scaled + 1) / 1);
                SupportNode* contact_node = nullptr;
                if (force_add || !already_inserted.count(hash_pos)) {
                    already_inserted.emplace(hash_pos);
                    bool to_buildplate = true;
                    size_t roof_layers = add_interface ? support_roof_layers : 0;
                    // add a new node as a virtual node which acts as the invisible gap between support and object
                    // distance_to_top=-1: it's virtual
                    // print_z=object_layer->bottom_z: it directly contacts the bottom
                    // height=z_distance_top: it's height is exactly the gap distance
                    // dist_mm_to_top=0: it directly contacts the bottom
                    contact_node = m_ts_data->create_node(pt, -gap_layers, layer_nr-1, roof_layers, to_buildplate, SupportNode::NO_PARENT, bottom_z, z_distance_top, 0,
                                                          radius);
                    contact_node->overhang = overhang;
                    contact_node->is_sharp_tail = is_sharp_tail;
                    curr_nodes.emplace_back(contact_node);
                    added = true;
                };
                return contact_node;
                };

            for (const auto& overhang_part : layer->loverhangs)  {
                const auto& overhang_type = this->overhang_types[&overhang_part];
                is_sharp_tail = overhang_type == OverhangType::SharpTail;
                ExPolygons overhangs_regular;
                if (m_support_params.support_style == smsTreeHybrid && overhang_part.area() > m_support_params.thresh_big_overhang && !is_sharp_tail) {
                    overhangs_regular           = offset_ex(intersection_ex({overhang_part}, m_ts_data->m_layer_outlines_below[layer_nr - 1]), radius_scaled);
                    ExPolygons overhangs_normal = diff_ex({overhang_part}, overhangs_regular);
                    if (area(overhangs_normal) > m_support_params.thresh_big_overhang) {
                        // if the outside area is still big, we can need normal nodes
                        for (auto &overhang : overhangs_normal) {
                            BoundingBox  overhang_bounds = get_extents(overhang);
                            double       radius          = unscale_(overhang_bounds.radius());
                            Point        candidate       = overhang_bounds.center();
                            SupportNode *contact_node    = insert_point(candidate, overhang, radius, true, true);
                            if (contact_node) {
                                contact_node->type           = ePolygon;
                                curr_nodes.emplace_back(contact_node);
                            }
                        }
                    }else{
                        // otherwise, all nodes should be circle nodes
                        overhangs_regular = ExPolygons{overhang_part};
                    }
                } else {
                    overhangs_regular = ExPolygons{overhang_part};
                }

                for (auto &overhang : overhangs_regular) {
                    bool add_interface = area(overhang) > minimum_roof_area && !is_sharp_tail;
                    BoundingBox overhang_bounds = get_extents(overhang);
                    double      radius          = std::clamp(unscale_(overhang_bounds.radius()), MIN_BRANCH_RADIUS, base_radius);
                    // add supports at corners for both auto and manual overhangs, github #2008
                    auto &points = overhang.contour.points;
                    int   nSize = points.size();
                    for (int i = 0; i < nSize; i++) {
                        auto pt = points[i];
                        Vec2d v1 = (pt - points[(i - 1 + nSize) % nSize]).cast<double>().normalized();
                        Vec2d v2 = (pt - points[(i + 1) % nSize]).cast<double>().normalized();
                        if (v1.dot(v2) > -0.7) { // angle smaller than 135 degrees
                            SupportNode *contact_node = insert_point(pt, overhang, radius, false, add_interface);
                            if (contact_node) {
                                contact_node->is_corner = true;
                            }
                        }
                    }

                    // add supports along contours
                    ExPolygon closed_overhang = overhang; // make a copy to add closing point for edge cache
                    if (closed_overhang.contour.points.size() > 1)
                        closed_overhang.contour.points.emplace_back(closed_overhang.contour.points.front());
                    for (Polygon &hole : closed_overhang.holes)
                        if (hole.points.size() > 1)
                            hole.points.emplace_back(hole.points.front());

                    libnest2d::placers::EdgeCache<ExPolygon> edge_cache(closed_overhang);
                    for (size_t i = 0; i < edge_cache.holeCount() + 1; i++) {
                        double step     = point_spread / (i == 0 ? edge_cache.circumference() : edge_cache.circumference(i - 1));
                        // Ionian: point_spread 来自「树状支撑分支距离」，Ionian 页面把这个参数收起来了。它变成
                        // 0（或者轮廓退化）时 step 就是 0 / NaN，这个 while 会原地转圈，整盘切片卡死在「生成支撑」。
                        if (!(step > 1e-9))
                            continue;
                        double distance = 0;
                        while (distance < 1) {
                            auto         pt           = i == 0 ? edge_cache.coords(distance) : edge_cache.coords(i - 1, distance);
                            SupportNode *contact_node = insert_point(pt, overhang,radius, false, add_interface);
                            distance += step;
                        }
                    }

                    // don't add inner supports for sharp tails
                    if (is_sharp_tail) continue;

                    // add inner supports
                    overhang_bounds.inflated(-radius_scaled);
                    ExPolygons overhang_inner = offset_ex(overhang, -radius_scaled);
                    for (Point candidate : grid_points) {
                        if (overhang_bounds.contains(candidate)) {
                            // BBS: move_inside_expoly shouldn't be used if candidate is already inside, as it moves point to boundary and the inside is not well supported!
                            bool is_inside = is_inside_ex(overhang_inner, candidate);
                            if (is_inside) { SupportNode *contact_node = insert_point(candidate, overhang,radius, false, add_interface); }
                        }
                    }
                }
            }
            for (auto& pt_and_normal : vertical_enforcer_points_by_layers[layer_nr]) {
                is_sharp_tail = true;// fake it as sharp tail point so the contact distance will be 0
                auto vertical_enforcer_point= pt_and_normal.first;
                auto node=insert_point(vertical_enforcer_point, ExPolygon(), false);
                if (node)
                    node->skin_direction = pt_and_normal.second;
            }
            if (!curr_nodes.empty()) nonempty_layers++;
            for (auto node : curr_nodes) { all_nodes.emplace_back(node->position(0), node->position(1), scale_(node->print_z)); }
#ifdef SUPPORT_TREE_DEBUG_TO_SVG
            if (!curr_nodes.empty())
            draw_contours_and_nodes_to_svg(debug_out_path("init_contact_points_%.2f.svg", bottom_z), layer->loverhangs,layer->lslices_extrudable, m_ts_data->m_layer_outlines_below[layer_nr],
                contact_nodes[layer_nr], contact_nodes[layer_nr - 1], { "overhang","lslices","outlines_below"});
#endif
        }}
    ); // end tbb::parallel_for



    int nNodes = all_nodes.size();
    avg_node_per_layer = nodes_angle = 0;
    if (nNodes > 0) {
        avg_node_per_layer = nNodes / nonempty_layers;
        // get orientation of nodes by line fitting
        // line: y=kx+b, where
        //       k=tan(nodes_angle)=(n\sum{xy}-\sum{x}\sum{y})/(n\sum{x^2}-\sum{x}^2)
        float mx = 0, my = 0, mxy = 0, mx2 = 0;
        for (auto &pt : all_nodes) {
            float x = unscale_(pt(0));
            float y = unscale_(pt(1));
            mx += x;
            my += y;
            mxy += x * y;
            mx2 += x * x;
        }
        nodes_angle = atan2(nNodes * mxy - mx * my, nNodes * mx2 - SQ(mx));

        BOOST_LOG_TRIVIAL(info) << "avg_node_per_layer=" << avg_node_per_layer << ", nodes_angle=" << nodes_angle;
    }
}

void IonianSupport::insert_dropped_node(std::vector<SupportNode*>& nodes_layer, SupportNode* p_node)
{
    std::vector<SupportNode*>::iterator conflicting_node_it = std::find(nodes_layer.begin(), nodes_layer.end(), p_node);
    if (conflicting_node_it == nodes_layer.end()) //No conflict.
    {
        nodes_layer.emplace_back(p_node);
        return;
    }

    SupportNode* conflicting_node = *conflicting_node_it;
    conflicting_node->distance_to_top = std::max(conflicting_node->distance_to_top, p_node->distance_to_top);
    conflicting_node->support_roof_layers_below = std::max(conflicting_node->support_roof_layers_below, p_node->support_roof_layers_below);
}

} //namespace Slic3r
