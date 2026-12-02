// MKPSupport Orca: Ionian support generator.
//
// M1: this is a straight clone of the hybrid tree support generator
// (src/libslic3r/Support/TreeSupport.cpp/.hpp). It is kept behaviourally identical to the
// original on purpose: the support it produces has to match hybrid layer by layer before the
// Ionian geometry (fluted shaft, >=30 deg flared head with contact plate, 0.6 mm base and
// per-layer glue balconies) is written into it.
#pragma once

#include <functional>
#include <set>

#include "TreeSupport.hpp"
#include "IonianPlatformWallSchedule.hpp"

namespace Slic3r {

class IonianSupport
{
public:
    /*!
     * \brief Creates an instance of the tree support generator.
     *
     * \param storage The data storage to get global settings from.
     */
    IonianSupport(PrintObject& object, const SlicingParameters &slicing_params,
                  const std::set<double> *delegated_balcony_z = nullptr);

    void move_bounds_to_contact_nodes(std::vector<TreeSupport3D::SupportElements> &move_bounds,
                                      PrintObject                                 &print_object,
                                      const TreeSupport3D::TreeSupportSettings    &config);

    /*!
     * \brief Create the areas that need support.
     *
     * These areas are stored inside the given SliceDataStorage object.
     * \param storage The data storage where the mesh data is gotten from and
     * where the resulting support areas are stored.
     */
    void generate();

    void detect_overhangs(bool check_support_necessity = false);

    SupportNode* create_node(const Point  position,
        const int    distance_to_top,
        const int    obj_layer_nr,
        const int    support_roof_layers_below,
        const bool   to_buildplate,
        SupportNode* parent,
        coordf_t     print_z_,
        coordf_t     height_,
        coordf_t     dist_mm_to_top_ = 0,
        coordf_t     radius_ = 0)
    {
        return m_ts_data->create_node(position, distance_to_top, obj_layer_nr, support_roof_layers_below, to_buildplate, parent, print_z_, height_, dist_mm_to_top_, radius_);
    }

    int  avg_node_per_layer = 0;
    float nodes_angle = 0;
    bool  has_sharp_tails = false;
    bool  has_cantilever = false;
    double max_cantilever_dist = 0;
    SupportType support_type;

    std::unique_ptr<FillLightning::Generator> generator;
    std::unordered_map<double, size_t> printZ_to_lightninglayer;

    std::function<void()> throw_on_cancel;
    const PrintConfig* m_print_config;
    const std::set<double> *m_delegated_balcony_z;
    /*!
     * \brief Polygons representing the limits of the printable area of the
     * machine
     */
    ExPolygon m_machine_border;

    enum OverhangType { Detected = 0, Enforced, SharpTail };
    std::map<const ExPolygon*, OverhangType> overhang_types;
    std::vector<std::pair<Vec3f, Vec3f>>      m_vertical_enforcer_points;

private:
    /*!
     * \brief Generator for model collision, avoidance and internal guide volumes
     *
     * Lazily computes volumes as needed.
     *  \warning This class is NOT currently thread-safe and should not be accessed in OpenMP blocks
     */
    std::vector<std::vector<SupportNode*>> contact_nodes;
    std::shared_ptr<TreeSupportData> m_ts_data;
    std::unique_ptr<TreeSupport3D::TreeModelVolumes> m_model_volumes;
    PrintObject    *m_object;
    const PrintObjectConfig* m_object_config;
    SlicingParameters        m_slicing_params;
    // Various precomputed support parameters to be shared with external functions.
    SupportParameters   m_support_params;
    size_t          m_raft_layers = 0;  // number of raft layers, including raft base, raft interface, raft gap
    size_t          m_highest_overhang_layer = 0;
    std::vector<std::vector<MinimumSpanningTree>> m_spanning_trees;
    std::vector< std::unordered_map<Line, bool, LineHash>> m_mst_line_x_layer_contour_caches;
    coordf_t base_radius                        = 0.0;
    const coordf_t MAX_BRANCH_RADIUS = 10.0;
    const coordf_t MIN_BRANCH_RADIUS = 0.4;
    const coordf_t MAX_BRANCH_RADIUS_FIRST_LAYER = 12.0;
    const coordf_t MIN_BRANCH_RADIUS_FIRST_LAYER = 2.0;
    double diameter_angle_scale_factor = tan(5.0*M_PI/180.0);
    // minimum roof area (1 mm^2), area smaller than this value will not have interface
    const double minimum_roof_area{SQ(scaled<double>(1.))};
    float        top_z_distance = 0.0;

    // MKPSupport Orca (Ionian): plinth and glue balcony plan, indexed by support layer number.
    // One straight column per chain: top node -> the XY the column is printed at.
    std::unordered_map<const SupportLayer*, ExPolygons> m_shaft_cut_masks;
    std::unordered_map<const SupportNode*, Point>   m_column_axis;
    std::unordered_map<const SupportNode*, Point>   m_column_axis_foot;
    // Top node -> plate radius (mm) of the column that serves it.
    std::unordered_map<const SupportNode*, double>  m_column_plate;
    // 每根柱子真正负责接住的悬垂面（顶板形状，叶片状，不是整圈圆盘）。
    std::unordered_map<const SupportNode*, ExPolygons> m_column_plate_poly;
    // Everything the overhang of a column can possibly touch, uncapped by the trumpet quota.
    std::unordered_map<const SupportNode*, ExPolygons> m_column_span_poly;
    std::unordered_map<const SupportNode*, ExPolygons> m_column_contact_poly;
    std::unordered_map<const SupportNode*, std::vector<std::pair<const SupportNode*, ExPolygons>>> m_column_contact_sources;
    // Owned by the original tree, before install_column_chains rewires it.
    struct OriginalBranchSlice {
        Point center;
        double radius;
        size_t layer;
        std::vector<const SupportNode*> sources;
        bool ownership_known;
    };
    std::vector<OriginalBranchSlice> m_original_branch_slices;
    void capture_original_branches();
    // MKPSupport Orca (Ionian): support layer index -> lightning skirt area. The area is already
    // clear of the model and of the machine border, and it is emitted as sparse branches, never
    // as a sheath wall.
    // support layer -> ((column axis, lightning region), ...); the axis is needed so the fan is
    // cast from the column and not from the bounding box of the region.
    struct ApronRegion { Point axis; ExPolygons target; ExPolygons head; bool allow_clipped_axis = false; };
    struct SharedPlatform {
        IonianPlatformStackSchedule schedule;
        ExPolygons footprint;
        Polylines wave;
        std::vector<LayerHeightData> finish_layers;
        bool exclusive_branch_volume = false;
    };
    std::unordered_map<const SupportNode*, SharedPlatform> m_shared_platforms;
    // Failed overhang footprints, indexed by the original model layer.
    std::vector<ExPolygons> m_normal_fallback_contacts;
    static void delete_fallback_layer(SupportLayer *layer);
    using FallbackLayers = std::vector<std::unique_ptr<SupportLayer, decltype(&delete_fallback_layer)>>;
    FallbackLayers generate_normal_fallback(bool *box_installed = nullptr);
    bool emit_normal_fallback(FallbackLayers fallback);
    void record_normal_fallback(const SupportNode &contact, const ExPolygons &footprint);
    void record_column_fallback(const SupportNode &column);
    // Top nodes whose overhang is already served by another column: draw no column for them.
    std::unordered_set<const SupportNode*>          m_manual_columns;
    std::unordered_set<const SupportNode*>          m_column_skip;
    std::vector<ExPolygons>                         m_base_plate;
    struct FootingPaths { const ExtrusionEntity *entity; ExPolygon outline; };
    std::vector<std::vector<FootingPaths>>                 m_footing_paths;
    void prune_unbacked_footing();
    size_t                                          m_base_plate_layers = 0;
    size_t                                          m_base_slab_layers = 0;
    std::map<const SupportNode*, size_t>              m_column_pedestal_last_layer;
    std::unordered_map<const SupportNode*, Polygon> m_column_balcony;
    std::vector<std::vector<SupportLayer::GlueJob>> m_glue_plan;

    bool  is_strong = false;
    bool  is_slim                            = false;
    bool  with_infill                        = false;

    // Belt printer: compute the belt floor print_z at a given XY position (in slicing coords).
    // Returns -infinity if belt floor is not active.
    double belt_floor_print_z(const Point &pos_slicing) const;
    // Whether a node's whole circle (radius in mm) sits at or below the belt at
    // print_z.  The belt is a tilted plane, so the circle's leading edge crosses it
    // |shear| * radius lower than its centre; stopping a node when its centre crosses
    // would leave that edge floating a radius above the belt.
    bool belt_node_landed(const Point &pos_slicing, double radius, double print_z) const;
    // The same for a polygon: every point of it is at or below the belt.
    bool belt_polygon_landed(const ExPolygon &poly, double print_z) const;



    /*!
     * \brief Draws circles around each node of the tree into the final support.
     *
     * This also handles the areas that have to become support roof, support
     * bottom, the Z distances, etc.
     *
     * \param storage[in, out] The settings storage to get settings from and to
     * save the resulting support polygons to.
     * \param contact_nodes The nodes to draw as support.
     */
    void draw_circles();

    /*!
     * \brief Drops down the nodes of the tree support towards the build plate.
     *
     * This is where the cleverness of tree support comes in: The nodes stay on
     * their 2D layers but on the next layer they are slightly shifted. This
     * causes them to move towards each other as they are copied to lower layers
     * which ultimately results in a 3D tree.
     *
     * \param contact_nodes[in, out] The nodes in the space that need to be
     * dropped down. The nodes are dropped to lower layers inside the same
     * vector of layers.
     */
    void drop_nodes();

    void smooth_nodes();

    /*! BBS: MusangKing: maximum layer height
     * \brief Optimize the generation of tree support by pre-planning the layer_heights
     *
    */

    std::vector<LayerHeightData> plan_layer_heights();
    /*!
     * \brief Creates points where support contacts the model.
     *
     * A set of points is created for each layer.
     * \param mesh The mesh to get the overhang areas to support of.
     * \param contact_nodes[out] A vector of mappings from contact points to
     * their tree nodes.
     * \param collision_areas For every layer, the areas where a generated
     * contact point would immediately collide with the model due to the X/Y
     * distance.
     * \return For each layer, a list of points where the tree should connect
     * with the model.
     */
    void generate_contact_points();

    /*!
     * \brief Add a node to the next layer.
     *
     * If a node is already at that position in the layer, the nodes are merged.
     */
    void insert_dropped_node(std::vector<SupportNode*>& nodes_layer, SupportNode* node);
    void create_tree_support_layers();
    void generate_toolpaths(const FallbackLayers &ordinary);
    // get unscaled radius of node
    coordf_t calc_branch_radius(coordf_t base_radius, size_t layers_to_top, size_t tip_layers, double diameter_angle_scale_factor);
    // get unscaled radius(mm) of node based on the distance mm to top
    coordf_t calc_branch_radius(coordf_t base_radius, coordf_t mm_to_top, double diameter_angle_scale_factor, bool use_min_distance=true);
    coordf_t   calc_radius(coordf_t mm_to_top);
    coordf_t get_radius(const SupportNode* node);
    // Ionian: minimum radius the column must have at this print_z (linear taper from the plate).
    coordf_t ionian_min_radius_at(coordf_t print_z) const;
    coordf_t ionian_column_radius(const SupportNode& node) const;
    // Ionian: a column is a straight prism standing in free space. Every layer of one column is
    // drawn at the XY of the LOWEST node of its chain (where the tree meets the bed and is
    // therefore clear of the model), not at the node under the overhang: that one usually sits
    // on top of the model wall, and drawing the column there just clips it into a ribbon.
    void  plan_column_axes(const ExPolygons &ordinary_paths = {});
    void  install_column_chains();
    struct SleeveContactAudit { double bottom_z, width; ExPolygons patch, bearing, rib_domain; };
    std::vector<SleeveContactAudit> m_sleeve_contact_audit;
    struct SleeveTrialLayer { double height{}; Polylines structure, branches; };
    std::map<double, SleeveTrialLayer> m_sleeve_trial_paths;
    void  plan_shared_platform_wave(const FallbackLayers &ordinary, bool *trim_blocked = nullptr);
    void  emit_shared_platforms();
    Point ionian_column_center(const SupportNode& node) const;
    Point ionian_column_center_at(const SupportNode& node, double print_z) const;
    // Ionian: the top of a column's chain - the node that actually touches the overhang.
    const SupportNode* ionian_column_top(const SupportNode& node) const;
    // Ionian: how far the trumpet has to open to reach the overhang this column carries (radius, mm).
    // 0 return value means "no flare needed".
    coordf_t ionian_plate_radius_mm(const SupportNode& top, coordf_t r_col_top) const;
    // Ionian: the sparse lightning branches of one skirt layer (dash pattern, no wall).
    Polylines plan_wave_skin(const ApronRegion &region, size_t object_layer, double z,
                             double layer_height, const Polygons &ordinary_beads, const ExPolygon &contact, bool keep_all_backed_components = false, const std::function<bool(Polylines &, const Polygons &)> &accept = {},
                             const Polygons *debug_seed_beads = nullptr) const;
    // Ionian plinth: one merged, non-expanding 0.6 mm plate under all columns for the first layers.
    void plan_base_plate(const FallbackLayers &fallback);
    // Ionian glue: one balcony per column top plus the glue strokes on the contact surface.
    void plan_glue_and_balconies();
    const ExPolygons& get_avoidance(coordf_t radius, size_t obj_layer_nr);
    // layer's expolygon expanded by radius+m_xy_distance
    const ExPolygons& get_collision(coordf_t radius, size_t layer_nr);
    // get Polygons instead of ExPolygons
    Polygons get_collision_polys(coordf_t radius, size_t layer_nr);

    // similar to SupportMaterial::trim_support_layers_by_object
    Polygons get_trim_support_regions(
        const PrintObject& object,
        SupportLayer* support_layer_ptr,
        const coordf_t       gap_extra_above,
        const coordf_t       gap_extra_below,
        const coordf_t       gap_xy);
};

}
