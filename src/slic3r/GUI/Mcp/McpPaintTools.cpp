#include "slic3r/GUI/I18N.hpp"

#include "McpAppHelpers.hpp"
#include "McpView.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

// Tools that paint filament colours on the surface of an object, the data the
// "Color Painting" tool of the window edits.

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

using Coverage      = TriangleSelector::RegionCoverage;
using WorldTriangle = std::array<Vec3d, 3>;
using Classifier    = std::function<Coverage(const WorldTriangle &)>;

constexpr double DetailDefault = 0.3;
constexpr double DetailLowest  = 0.05;
constexpr double DetailHighest = 5.0;
constexpr size_t NodeBudget    = 3000000;
constexpr int    DepthHighest  = 14;
constexpr int    GridSize      = 1024;
constexpr size_t PolygonPointsHighest = 256;

struct Target
{
    size_t              object_idx{0};
    ModelObject *       object{nullptr};
    size_t              instance_idx{0};
    std::vector<size_t> parts;
    Transform3d         instance_matrix{Transform3d::Identity()};
};

GLCanvas3D &require_canvas(Plater &plater)
{
    GLCanvas3D *canvas = plater.get_view3D_canvas3D();
    if (canvas == nullptr)
        throw ToolError("The 3D view is not available.");
    if (canvas->get_gizmos_manager().get_current_type() != GLGizmosManager::Undefined)
        throw ToolError("A tool of the 3D view is open in the window. Close it, then try again.");
    return *canvas;
}

Target target_argument(Plater &plater, const json &arguments)
{
    Target target;
    target.object = &object_argument(plater, arguments, target.object_idx);
    if (target.object->instances.empty())
        throw ToolError("The object has no instance.");
    if (has_argument(arguments, "instance"))
        target.instance_idx = index_argument(arguments, "instance", target.object->instances.size(), "instance");
    const ModelInstance *instance = target.object->instances[target.instance_idx];
    if (instance == nullptr)
        throw ToolError("The instance is not available.");
    target.instance_matrix = instance->get_matrix();

    if (has_argument(arguments, "part")) {
        const size_t       part_idx = index_argument(arguments, "part", target.object->volumes.size(), "part");
        const ModelVolume *volume   = target.object->volumes[part_idx];
        if (volume == nullptr || !volume->is_model_part())
            throw ToolError("Only a model part can be painted. See object_info for the kinds of the parts.");
        target.parts.push_back(part_idx);
    } else {
        for (size_t i = 0; i < target.object->volumes.size(); ++i)
            if (target.object->volumes[i] != nullptr && target.object->volumes[i]->is_model_part())
                target.parts.push_back(i);
    }
    if (target.parts.empty())
        throw ToolError("The object has no model part to paint.");
    return target;
}

int filament_argument(const json &arguments)
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        throw ToolError("The presets are not loaded yet.");
    const size_t slot = index_argument(arguments, "filament", bundle->filament_presets.size(), "filament slot");
    if (slot + 1 > static_cast<size_t>(EnforcerBlockerType::ExtruderMax))
        throw ToolError("This filament slot cannot be used for painting.");
    return static_cast<int>(slot) + 1;
}

double number_argument(const json &arguments, const char *name)
{
    if (!has_argument(arguments, name) || !arguments.at(name).is_number())
        throw ToolError(std::string("Argument \"") + name + "\" must be a number.");
    const double value = arguments.at(name).get<double>();
    if (!std::isfinite(value))
        throw ToolError(std::string("Argument \"") + name + "\" must be a finite number.");
    return value;
}

double detail_argument(const json &arguments)
{
    if (!has_argument(arguments, "detail_mm"))
        return DetailDefault;
    const double value = number_argument(arguments, "detail_mm");
    if (value < DetailLowest || value > DetailHighest)
        throw ToolError("Argument \"detail_mm\" must be between 0.05 and 5.");
    return value;
}

double triangle_area(const Vec3d &a, const Vec3d &b, const Vec3d &c)
{
    return 0.5 * (b - a).cross(c - a).norm();
}

// ---- Shapes in space. Height range, box and sphere are convex, so a triangle
// is fully inside exactly when its three corners are.

Coverage classify_height(const WorldTriangle &t, double z_min, double z_max)
{
    int below = 0, above = 0;
    for (const Vec3d &p : t) {
        if (p.z() < z_min)
            ++below;
        else if (p.z() > z_max)
            ++above;
    }
    if (below == 0 && above == 0)
        return Coverage::Full;
    if (below == 3 || above == 3)
        return Coverage::None;
    return Coverage::Partial;
}

Coverage classify_box(const WorldTriangle &t, const Vec3d &lowest, const Vec3d &highest)
{
    bool all_inside = true;
    for (int axis = 0; axis < 3; ++axis) {
        int below = 0, above = 0;
        for (const Vec3d &p : t) {
            if (p(axis) < lowest(axis))
                ++below;
            else if (p(axis) > highest(axis))
                ++above;
        }
        if (below == 3 || above == 3)
            return Coverage::None;
        if (below != 0 || above != 0)
            all_inside = false;
    }
    return all_inside ? Coverage::Full : Coverage::Partial;
}

// Closest point of a triangle to a point (Ericson, Real-Time Collision Detection).
Vec3d closest_point_on_triangle(const Vec3d &p, const Vec3d &a, const Vec3d &b, const Vec3d &c)
{
    const Vec3d  ab = b - a, ac = c - a, ap = p - a;
    const double d1 = ab.dot(ap), d2 = ac.dot(ap);
    if (d1 <= 0. && d2 <= 0.)
        return a;
    const Vec3d  bp = p - b;
    const double d3 = ab.dot(bp), d4 = ac.dot(bp);
    if (d3 >= 0. && d4 <= d3)
        return b;
    const double vc = d1 * d4 - d3 * d2;
    if (vc <= 0. && d1 >= 0. && d3 <= 0.)
        return a + ab * (d1 / (d1 - d3));
    const Vec3d  cp = p - c;
    const double d5 = ab.dot(cp), d6 = ac.dot(cp);
    if (d6 >= 0. && d5 <= d6)
        return c;
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0. && d2 >= 0. && d6 <= 0.)
        return a + ac * (d2 / (d2 - d6));
    const double va = d3 * d6 - d5 * d4;
    if (va <= 0. && (d4 - d3) >= 0. && (d5 - d6) >= 0.)
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const double denom = va + vb + vc;
    if (std::abs(denom) < 1e-30)
        return a;
    return a + ab * (vb / denom) + ac * (vc / denom);
}

Coverage classify_sphere(const WorldTriangle &t, const Vec3d &center, double radius)
{
    const double limit = radius * radius;
    int          inside = 0;
    for (const Vec3d &p : t)
        if ((p - center).squaredNorm() <= limit)
            ++inside;
    if (inside == 3)
        return Coverage::Full;
    if (inside > 0)
        return Coverage::Partial;
    return (closest_point_on_triangle(center, t[0], t[1], t[2]) - center).squaredNorm() <= limit ? Coverage::Partial : Coverage::None;
}

// ---- A polygon drawn on a picture.

bool point_in_polygon(const std::vector<Vec2d> &polygon, const Vec2d &p)
{
    bool inside = false;
    for (size_t i = 0, j = polygon.size() - 1; i < polygon.size(); j = i++) {
        const Vec2d &a = polygon[i];
        const Vec2d &b = polygon[j];
        if ((a.y() > p.y()) != (b.y() > p.y()) && p.x() < (b.x() - a.x()) * (p.y() - a.y()) / (b.y() - a.y()) + a.x())
            inside = !inside;
    }
    return inside;
}

double cross2(const Vec2d &a, const Vec2d &b, const Vec2d &c)
{
    return (b.x() - a.x()) * (c.y() - a.y()) - (b.y() - a.y()) * (c.x() - a.x());
}

bool segments_cross(const Vec2d &a, const Vec2d &b, const Vec2d &c, const Vec2d &d)
{
    const double d1 = cross2(c, d, a), d2 = cross2(c, d, b), d3 = cross2(a, b, c), d4 = cross2(a, b, d);
    return ((d1 > 0.) != (d2 > 0.)) && ((d3 > 0.) != (d4 > 0.));
}

bool point_in_triangle(const Vec2d &p, const Vec2d &a, const Vec2d &b, const Vec2d &c)
{
    const double d1 = cross2(a, b, p), d2 = cross2(b, c, p), d3 = cross2(c, a, p);
    const bool   negative = d1 < 0. || d2 < 0. || d3 < 0.;
    const bool   positive = d1 > 0. || d2 > 0. || d3 > 0.;
    return !(negative && positive);
}

Coverage classify_polygon(const WorldTriangle &t, const ViewFrame &frame, const std::vector<Vec2d> &polygon, const Vec2d &lowest, const Vec2d &highest)
{
    const Vec2d a = frame.to_image(t[0]), b = frame.to_image(t[1]), c = frame.to_image(t[2]);
    if (std::max({a.x(), b.x(), c.x()}) < lowest.x() || std::min({a.x(), b.x(), c.x()}) > highest.x() ||
        std::max({a.y(), b.y(), c.y()}) < lowest.y() || std::min({a.y(), b.y(), c.y()}) > highest.y())
        return Coverage::None;

    const std::array<Vec2d, 7> samples = {a, b, c, (a + b) / 2., (b + c) / 2., (c + a) / 2., (a + b + c) / 3.};
    int                        inside  = 0;
    for (const Vec2d &sample : samples)
        if (point_in_polygon(polygon, sample))
            ++inside;

    bool crossing = false;
    for (size_t i = 0, j = polygon.size() - 1; i < polygon.size() && !crossing; j = i++)
        crossing = segments_cross(polygon[i], polygon[j], a, b) || segments_cross(polygon[i], polygon[j], b, c) ||
                   segments_cross(polygon[i], polygon[j], c, a);

    if (inside == static_cast<int>(samples.size()) && !crossing)
        return Coverage::Full;
    if (inside == 0 && !crossing && !point_in_triangle(polygon.front(), a, b, c))
        return Coverage::None;
    return Coverage::Partial;
}

// ---- What a picture shows: nearest surface per cell, to tell hidden faces.

struct DepthGrid
{
    std::vector<float> depth;
    std::vector<int>   owner;
    std::vector<int>   facet;

    DepthGrid() : depth(size_t(GridSize) * GridSize, std::numeric_limits<float>::max()), owner(size_t(GridSize) * GridSize, -1), facet(size_t(GridSize) * GridSize, -1) {}

    void put(int x, int y, float value, int owner_id, int facet_id)
    {
        if (x < 0 || y < 0 || x >= GridSize || y >= GridSize)
            return;
        const size_t cell = size_t(y) * GridSize + x;
        if (value < depth[cell]) {
            depth[cell] = value;
            owner[cell] = owner_id;
            facet[cell] = facet_id;
        }
    }

    void add(const Vec2d &a, const Vec2d &b, const Vec2d &c, double da, double db, double dc, int owner_id, int facet_id)
    {
        const Vec2d  ga = a * double(GridSize), gb = b * double(GridSize), gc = c * double(GridSize);
        const Vec2d  centre = (ga + gb + gc) / 3.;
        put(static_cast<int>(std::floor(centre.x())), static_cast<int>(std::floor(centre.y())), static_cast<float>((da + db + dc) / 3.), owner_id, facet_id);

        const double area = cross2(ga, gb, gc);
        if (std::abs(area) < 1e-12)
            return;
        const int x0 = std::max(0, static_cast<int>(std::floor(std::min({ga.x(), gb.x(), gc.x()}))));
        const int x1 = std::min(GridSize - 1, static_cast<int>(std::ceil(std::max({ga.x(), gb.x(), gc.x()}))));
        const int y0 = std::max(0, static_cast<int>(std::floor(std::min({ga.y(), gb.y(), gc.y()}))));
        const int y1 = std::min(GridSize - 1, static_cast<int>(std::ceil(std::max({ga.y(), gb.y(), gc.y()}))));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const Vec2d  p(x + 0.5, y + 0.5);
                const double wa = cross2(gb, gc, p) / area, wb = cross2(gc, ga, p) / area, wc = cross2(ga, gb, p) / area;
                if (wa < 0. || wb < 0. || wc < 0.)
                    continue;
                put(x, y, static_cast<float>(wa * da + wb * db + wc * dc), owner_id, facet_id);
            }
    }

    size_t cell_of(const Vec2d &image) const
    {
        const int x = std::min(GridSize - 1, std::max(0, static_cast<int>(std::floor(image.x() * GridSize))));
        const int y = std::min(GridSize - 1, std::max(0, static_cast<int>(std::floor(image.y() * GridSize))));
        return size_t(y) * GridSize + x;
    }
};

// One painted volume of the scene, as an entry of the depth grid.
struct GridOwner
{
    size_t object_idx;
    size_t volume_idx;
};

// Draws every model part standing on the plate into the grid.
std::vector<GridOwner> fill_depth_grid(DepthGrid &grid, Plater &plater, size_t plate_idx, const ViewFrame &frame)
{
    std::vector<GridOwner> owners;
    const Model &          model  = plater.model();
    PartPlateList &        plates = plater.get_partplate_list();
    for (size_t object_idx = 0; object_idx < model.objects.size(); ++object_idx) {
        const ModelObject *object = model.objects[object_idx];
        if (object == nullptr)
            continue;
        for (size_t instance_idx = 0; instance_idx < object->instances.size(); ++instance_idx) {
            const ModelInstance *instance = object->instances[instance_idx];
            if (instance == nullptr)
                continue;
            const int home = plates.find_instance_belongs(static_cast<int>(object_idx), static_cast<int>(instance_idx));
            if (home >= 0 && home != static_cast<int>(plate_idx))
                continue;
            for (size_t volume_idx = 0; volume_idx < object->volumes.size(); ++volume_idx) {
                const ModelVolume *volume = object->volumes[volume_idx];
                if (volume == nullptr || !volume->is_model_part())
                    continue;
                const Transform3d           world = instance->get_matrix() * volume->get_matrix();
                const indexed_triangle_set &its   = volume->mesh().its;
                std::vector<Vec2d>          image(its.vertices.size());
                std::vector<double>         depth(its.vertices.size());
                for (size_t i = 0; i < its.vertices.size(); ++i) {
                    const Vec3d point = world * its.vertices[i].cast<double>();
                    image[i]          = frame.to_image(point);
                    depth[i]          = frame.depth(point);
                }
                const int owner_id = static_cast<int>(owners.size());
                owners.push_back(GridOwner{object_idx, volume_idx});
                for (size_t f = 0; f < its.indices.size(); ++f) {
                    const auto &tri = its.indices[f];
                    grid.add(image[tri(0)], image[tri(1)], image[tri(2)], depth[tri(0)], depth[tri(1)], depth[tri(2)], owner_id, static_cast<int>(f));
                }
            }
        }
    }
    return owners;
}

// ---- Painting.

struct Outcome
{
    size_t triangles_touched{0};
    bool   changed{false};
    bool   detail_limited{false};
};

Outcome paint_volume(ModelVolume &volume, const Transform3d &world, int filament, double detail, const Classifier &classify, const std::vector<char> *paintable)
{
    Outcome             outcome;
    const TriangleMesh &mesh  = volume.mesh();
    const size_t        count = mesh.its.indices.size();
    if (count == 0)
        return outcome;

    TriangleSelector selector(mesh);
    selector.deserialize(volume.mmu_segmentation_facets.get_data(), false);

    std::vector<int> start(count);
    for (size_t i = 0; i < count; ++i)
        start[i] = static_cast<int>(i);

    const Transform3f                               trafo    = world.cast<float>();
    const TriangleSelector::RegionCoverageEvaluator coverage = [&world, &classify](const std::array<Vec3f, 3> &triangle) {
        const WorldTriangle moved = {world * triangle[0].cast<double>(), world * triangle[1].cast<double>(), world * triangle[2].cast<double>()};
        return classify(moved);
    };

    const TriangleSelector::RegionPaintResult result = selector.paint_region(start, coverage, static_cast<EnforcerBlockerType>(filament), static_cast<float>(detail),
                                                                             NodeBudget, DepthHighest, nullptr, paintable, &trafo);
    outcome.triangles_touched = result.facets_touched;
    outcome.detail_limited    = result.node_budget_exhausted;
    outcome.changed           = volume.mmu_segmentation_facets.set(selector);
    return outcome;
}

void refresh_after_paint(Plater &plater, GLCanvas3D &canvas, size_t object_idx)
{
    if (ObjectList *list = wxGetApp().obj_list())
        list->update_info_items(object_idx);
    plater.get_partplate_list().notify_instance_update(static_cast<int>(object_idx), 0);
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    canvas.set_as_dirty();
}

json outcome_json(const Target &target, int filament, size_t touched, bool changed, bool limited)
{
    json result;
    result["object"]            = target.object_idx + 1;
    result["filament"]          = filament;
    result["triangles_touched"] = touched;
    result["changed"]           = changed;
    if (limited)
        result["note"] = "The edge of the painted area is coarser than asked: the object reached the limit of subdivision. Paint smaller areas or use a larger detail_mm.";
    else if (!changed)
        result["note"] = "Nothing was painted: the area does not meet the surface of the object, or it already had this filament.";
    else
        result["note"] = "Look at the result with view_render. The painting invalidates slice results.";
    return result;
}

// Faces whose outward direction is within an angle of a given direction.
std::vector<char> facing_mask(const ModelVolume &volume, const Transform3d &world, const Vec3d &direction, double angle_deg)
{
    const indexed_triangle_set &its = volume.mesh().its;
    std::vector<char>           mask(its.indices.size(), 0);
    const double                limit   = std::cos(angle_deg * M_PI / 180.);
    const bool                  flipped = world.linear().determinant() < 0.;
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const auto &tri = its.indices[f];
        const Vec3d a = world * its.vertices[tri(0)].cast<double>(), b = world * its.vertices[tri(1)].cast<double>(), c = world * its.vertices[tri(2)].cast<double>();
        Vec3d       normal = (b - a).cross(c - a);
        const double length = normal.norm();
        if (length < 1e-12)
            continue;
        normal /= flipped ? -length : length;
        mask[f] = normal.dot(direction) >= limit ? 1 : 0;
    }
    return mask;
}

json paint_shape(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas   = require_canvas(plater);
    const Target target   = target_argument(plater, arguments);
    const int    filament = filament_argument(arguments);
    const double detail   = detail_argument(arguments);

    const std::string shape = string_argument(arguments, "shape");
    Classifier        classify;
    if (shape == "all") {
        classify = [](const WorldTriangle &) { return Coverage::Full; };
    } else if (shape == "height") {
        const double z_min = number_argument(arguments, "z_min");
        const double z_max = number_argument(arguments, "z_max");
        if (z_max <= z_min)
            throw ToolError("Argument \"z_max\" must be larger than \"z_min\".");
        classify = [z_min, z_max](const WorldTriangle &t) { return classify_height(t, z_min, z_max); };
    } else if (shape == "box") {
        const Vec3d lowest  = vec3_argument(arguments, "min");
        const Vec3d highest = vec3_argument(arguments, "max");
        if (highest.x() <= lowest.x() || highest.y() <= lowest.y() || highest.z() <= lowest.z())
            throw ToolError("Every value of \"max\" must be larger than the matching value of \"min\".");
        classify = [lowest, highest](const WorldTriangle &t) { return classify_box(t, lowest, highest); };
    } else if (shape == "sphere") {
        const Vec3d  center = vec3_argument(arguments, "center");
        const double radius = number_argument(arguments, "radius");
        if (radius <= 0.)
            throw ToolError("Argument \"radius\" must be larger than 0.");
        classify = [center, radius](const WorldTriangle &t) { return classify_sphere(t, center, radius); };
    } else
        throw ToolError("Argument \"shape\" must be \"all\", \"height\", \"box\" or \"sphere\".");

    const bool facing = has_argument(arguments, "facing");
    Vec3d      direction = Vec3d::UnitZ();
    double     angle     = 45.;
    if (facing) {
        direction = vec3_argument(arguments, "facing");
        if (direction.norm() < 1e-9)
            throw ToolError("Argument \"facing\" must not be the zero vector.");
        direction.normalize();
        if (has_argument(arguments, "facing_angle_deg")) {
            angle = number_argument(arguments, "facing_angle_deg");
            if (angle <= 0. || angle > 180.)
                throw ToolError("Argument \"facing_angle_deg\" must be larger than 0 and at most 180.");
        }
    }

    plater.take_snapshot("Color Painting");
    size_t touched = 0;
    bool   changed = false, limited = false;
    for (size_t part_idx : target.parts) {
        ModelVolume &     volume = *target.object->volumes[part_idx];
        const Transform3d world  = target.instance_matrix * volume.get_matrix();
        std::vector<char> mask;
        if (facing)
            mask = facing_mask(volume, world, direction, angle);
        const Outcome outcome = paint_volume(volume, world, filament, detail, classify, facing ? &mask : nullptr);
        touched += outcome.triangles_touched;
        changed |= outcome.changed;
        limited |= outcome.detail_limited;
    }
    if (changed)
        refresh_after_paint(plater, canvas, target.object_idx);
    return outcome_json(target, filament, touched, changed, limited);
}

std::vector<Vec2d> polygon_argument(const json &arguments)
{
    if (!has_argument(arguments, "polygon") || !arguments.at("polygon").is_array())
        throw ToolError("Argument \"polygon\" must be a list of [x, y] points.");
    const json &list = arguments.at("polygon");
    if (list.size() < 3 || list.size() > PolygonPointsHighest)
        throw ToolError("Argument \"polygon\" needs 3 to 256 points.");
    std::vector<Vec2d> polygon;
    polygon.reserve(list.size());
    for (const json &entry : list) {
        if (!entry.is_array() || entry.size() != 2 || !entry[0].is_number() || !entry[1].is_number())
            throw ToolError("Every point of \"polygon\" must be [x, y], two numbers.");
        const double x = entry[0].get<double>(), y = entry[1].get<double>();
        if (!std::isfinite(x) || !std::isfinite(y) || x < -0.5 || x > 1.5 || y < -0.5 || y > 1.5)
            throw ToolError("The points of \"polygon\" are fractions of the picture: 0 to 1, x from the left edge and y from the top edge.");
        polygon.emplace_back(x, y);
    }
    return polygon;
}

// The frame of the picture view_render gives for these arguments.
ViewFrame frame_argument(Plater &plater, GLCanvas3D &canvas, const json &arguments, size_t &plate_idx, std::string &view_name)
{
    PartPlateList &plates = plater.get_partplate_list();
    plate_argument(plates, arguments, plate_idx);
    const Camera::ViewAngleType angle = view_argument(arguments, view_name);
    if (!canvas.make_current_for_postinit())
        throw ToolError("The 3D view is not ready yet.");
    return view_frame(canvas, plates, plate_idx, angle);
}

// Faces of a volume that the picture shows: turned to the camera and not behind another surface.
std::vector<char> visible_mask(const ModelVolume &volume, const Transform3d &world, const ViewFrame &frame, const DepthGrid &grid, int owner_id)
{
    const indexed_triangle_set &its = volume.mesh().its;
    std::vector<char>           mask(its.indices.size(), 0);
    const double                tolerance = 2. * frame.extent_mm() / GridSize + 0.05;
    const bool                  flipped   = world.linear().determinant() < 0.;
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const auto &tri = its.indices[f];
        const Vec3d a = world * its.vertices[tri(0)].cast<double>(), b = world * its.vertices[tri(1)].cast<double>(), c = world * its.vertices[tri(2)].cast<double>();
        const Vec2d ia = frame.to_image(a), ib = frame.to_image(b), ic = frame.to_image(c);
        // In the picture y grows downwards, so a face turned to the camera runs clockwise.
        const double winding = cross2(ia, ib, ic);
        if ((winding < 0.) == flipped)
            continue;
        const Vec3d                centre  = (a + b + c) / 3.;
        const std::array<Vec3d, 4> samples = {centre, (a + centre) / 2., (b + centre) / 2., (c + centre) / 2.};
        for (const Vec3d &sample : samples) {
            const size_t cell = grid.cell_of(frame.to_image(sample));
            if ((grid.owner[cell] == owner_id && grid.facet[cell] == static_cast<int>(f)) || frame.depth(sample) <= double(grid.depth[cell]) + tolerance) {
                mask[f] = 1;
                break;
            }
        }
    }
    return mask;
}

int owner_of(const std::vector<GridOwner> &owners, size_t object_idx, size_t volume_idx)
{
    for (size_t i = 0; i < owners.size(); ++i)
        if (owners[i].object_idx == object_idx && owners[i].volume_idx == volume_idx)
            return static_cast<int>(i);
    return -1;
}

json paint_view_polygon(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas   = require_canvas(plater);
    const Target target   = target_argument(plater, arguments);
    const int    filament = filament_argument(arguments);
    const double detail   = detail_argument(arguments);
    const bool   through  = bool_argument(arguments, "through", false);

    const std::vector<Vec2d> polygon = polygon_argument(arguments);
    Vec2d                    lowest = polygon.front(), highest = polygon.front();
    for (const Vec2d &point : polygon) {
        lowest  = lowest.cwiseMin(point);
        highest = highest.cwiseMax(point);
    }

    size_t          plate_idx = 0;
    std::string     view_name;
    const ViewFrame frame = frame_argument(plater, canvas, arguments, plate_idx, view_name);

    DepthGrid              grid;
    std::vector<GridOwner> owners;
    if (!through)
        owners = fill_depth_grid(grid, plater, plate_idx, frame);

    const Classifier classify = [&frame, &polygon, &lowest, &highest](const WorldTriangle &t) { return classify_polygon(t, frame, polygon, lowest, highest); };

    plater.take_snapshot("Color Painting");
    size_t touched = 0;
    bool   changed = false, limited = false;
    for (size_t part_idx : target.parts) {
        ModelVolume &     volume = *target.object->volumes[part_idx];
        const Transform3d world  = target.instance_matrix * volume.get_matrix();
        std::vector<char> mask;
        if (!through)
            mask = visible_mask(volume, world, frame, grid, owner_of(owners, target.object_idx, part_idx));
        const Outcome outcome = paint_volume(volume, world, filament, detail, classify, through ? nullptr : &mask);
        touched += outcome.triangles_touched;
        changed |= outcome.changed;
        limited |= outcome.detail_limited;
    }
    if (changed)
        refresh_after_paint(plater, canvas, target.object_idx);

    json result     = outcome_json(target, filament, touched, changed, limited);
    result["plate"] = plate_idx + 1;
    result["view"]  = view_name;
    return result;
}

json paint_view_fill(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas   = require_canvas(plater);
    const Target target   = target_argument(plater, arguments);
    const int    filament = filament_argument(arguments);

    if (!has_argument(arguments, "point") || !arguments.at("point").is_array() || arguments.at("point").size() != 2 ||
        !arguments.at("point")[0].is_number() || !arguments.at("point")[1].is_number())
        throw ToolError("Argument \"point\" must be [x, y], fractions of the picture.");
    const Vec2d point(arguments.at("point")[0].get<double>(), arguments.at("point")[1].get<double>());
    if (!(point.x() >= 0. && point.x() <= 1. && point.y() >= 0. && point.y() <= 1.))
        throw ToolError("Argument \"point\" must be inside the picture: both numbers between 0 and 1.");

    double angle = 30.;
    if (has_argument(arguments, "angle_deg")) {
        angle = number_argument(arguments, "angle_deg");
        if (angle <= 0. || angle > 90.)
            throw ToolError("Argument \"angle_deg\" must be larger than 0 and at most 90.");
    }

    size_t          plate_idx = 0;
    std::string     view_name;
    const ViewFrame frame = frame_argument(plater, canvas, arguments, plate_idx, view_name);

    DepthGrid                    grid;
    const std::vector<GridOwner> owners = fill_depth_grid(grid, plater, plate_idx, frame);
    const size_t                 cell   = grid.cell_of(point);
    if (grid.owner[cell] < 0)
        throw ToolError("There is no object at this point of the picture.");
    const GridOwner &owner = owners[static_cast<size_t>(grid.owner[cell])];
    if (owner.object_idx != target.object_idx || std::find(target.parts.begin(), target.parts.end(), owner.volume_idx) == target.parts.end())
        throw ToolError("The point of the picture is on another object or part: object " + std::to_string(owner.object_idx + 1) + ", part " +
                        std::to_string(owner.volume_idx + 1) + ".");

    ModelVolume &               volume = *target.object->volumes[owner.volume_idx];
    const indexed_triangle_set &its    = volume.mesh().its;
    const int                   facet  = grid.facet[cell];
    if (facet < 0 || static_cast<size_t>(facet) >= its.indices.size())
        throw ToolError("The surface at this point could not be found.");
    const auto &tri = its.indices[static_cast<size_t>(facet)];
    const Vec3f hit = (its.vertices[tri(0)] + its.vertices[tri(1)] + its.vertices[tri(2)]) / 3.f;

    const ModelInstance *instance = target.object->instances[target.instance_idx];
    const Transform3d    no_translate = instance->get_matrix(true) * volume.get_matrix(true);

    TriangleSelector selector(volume.mesh());
    selector.deserialize(volume.mmu_segmentation_facets.get_data(), false);
    selector.seed_fill_select_triangles(hit, facet, no_translate, TriangleSelector::ClippingPlane(), static_cast<float>(angle), 0.f, true);
    selector.seed_fill_apply_on_triangles(static_cast<EnforcerBlockerType>(filament));

    plater.take_snapshot("Color Painting");
    const bool changed = volume.mmu_segmentation_facets.set(selector);
    if (changed)
        refresh_after_paint(plater, canvas, target.object_idx);

    json result;
    result["object"]   = target.object_idx + 1;
    result["part"]     = owner.volume_idx + 1;
    result["filament"] = filament;
    result["plate"]    = plate_idx + 1;
    result["view"]     = view_name;
    result["changed"]  = changed;
    result["note"]     = changed ? "Look at the result with view_render. A fill that spread too far can be taken back with undo; try a smaller angle_deg."
                                 : "Nothing changed: the surface at this point already had this filament.";
    return result;
}

json paint_clear(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas = require_canvas(plater);
    const Target target = target_argument(plater, arguments);

    bool painted = false;
    for (size_t part_idx : target.parts)
        painted |= !target.object->volumes[part_idx]->mmu_segmentation_facets.empty();
    if (painted) {
        plater.take_snapshot("Reset selection");
        for (size_t part_idx : target.parts)
            target.object->volumes[part_idx]->mmu_segmentation_facets.reset();
        refresh_after_paint(plater, canvas, target.object_idx);
    }
    return json{{"object", target.object_idx + 1}, {"changed", painted}};
}

json paint_info(const json &arguments)
{
    Plater &     plater = require_plater();
    const Target target = target_argument(plater, arguments);

    json parts = json::array();
    for (size_t part_idx : target.parts) {
        const ModelVolume &         volume = *target.object->volumes[part_idx];
        const Transform3d           world  = target.instance_matrix * volume.get_matrix();
        const indexed_triangle_set &its    = volume.mesh().its;

        double total = 0.;
        for (const auto &tri : its.indices)
            total += triangle_area(world * its.vertices[tri(0)].cast<double>(), world * its.vertices[tri(1)].cast<double>(), world * its.vertices[tri(2)].cast<double>());

        json   painted      = json::array();
        double painted_area = 0.;
        if (!volume.mmu_segmentation_facets.empty()) {
            std::vector<indexed_triangle_set> per_state;
            volume.mmu_segmentation_facets.get_facets(volume, per_state);
            for (size_t state = 1; state < per_state.size(); ++state) {
                const indexed_triangle_set &piece = per_state[state];
                if (piece.indices.empty())
                    continue;
                double area = 0.;
                for (const auto &tri : piece.indices)
                    area += triangle_area(world * piece.vertices[tri(0)].cast<double>(), world * piece.vertices[tri(1)].cast<double>(), world * piece.vertices[tri(2)].cast<double>());
                painted_area += area;
                painted.push_back(json{{"filament", state}, {"area_mm2", round3(area)}});
            }
        }

        json item;
        item["part"]              = part_idx + 1;
        item["name"]              = volume.name;
        item["triangles"]         = its.indices.size();
        item["surface_mm2"]       = round3(total);
        item["painted"]           = std::move(painted);
        item["unpainted_mm2"]     = round3(std::max(0., total - painted_area));
        parts.push_back(std::move(item));
    }
    return json{{"object", target.object_idx + 1},
                {"parts", std::move(parts)},
                {"note", "Unpainted surface is printed with the filament of the object or part, see object_info."}};
}

} // namespace

void register_paint_tools(ToolRegistry &registry, const UiRunner &run_on_ui)
{
    const json object_property   = json{{"type", "integer"}, {"minimum", 1}, {"description", "Object number from project_info, counted from 1."}};
    const json part_property     = json{{"type", "integer"}, {"minimum", 1}, {"description", "Part number from object_info. Default: every model part of the object."}};
    const json instance_property = json{{"type", "integer"}, {"minimum", 1}, {"description", "Instance whose position is used, default 1."}};
    const json filament_property = json{{"type", "integer"}, {"minimum", 1}, {"description", "Filament slot from project_info, counted from 1."}};
    const json plate_property    = json{{"type", "integer"}, {"minimum", 1}, {"description", "Plate number, counted from 1. Use the plate given to view_render."}};
    const json view_property     = json{{"type", "string"}, {"description", std::string("View of the picture, as given to view_render: ") + ViewNames + ". Default iso."}};
    const json detail_property   = json{{"type", "number"}, {"minimum", DetailLowest}, {"maximum", DetailHighest},
                                        {"description", "Finest size in mm the edge of the painted area is cut to. Default 0.3. Smaller is sharper and slower."}};
    const json vec3_property     = json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}};
    const json point_property    = json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}};

    registry.add(Tool{
        "paint_info",
        "Tells how the surface of an object is painted: for every model part its number of triangles, its surface in mm2 and "
        "the surface painted with each filament slot. Read-only.",
        make_schema(json{{"object", object_property}, {"part", part_property}}, json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_info(arguments); }); }});

    registry.add(Tool{
        "paint_shape",
        "Paints the surface of an object with a filament slot, like the Color Painting tool, inside a shape given in world "
        "coordinates in mm (the coordinates object_info reports; z is the height above the plate): all (the whole surface), "
        "height (between z_min and z_max), box (between the corners min and max) or sphere (center and radius). With facing, "
        "only faces turned towards that direction are painted, within facing_angle_deg (default 45): [0, 0, 1] is upwards. "
        "Triangles crossed by the edge of the shape are cut finer, down to detail_mm. Later painting covers earlier painting. "
        "Can be undone.",
        make_schema(json{{"object", object_property},
                         {"part", part_property},
                         {"instance", instance_property},
                         {"filament", filament_property},
                         {"shape", json{{"type", "string"}, {"enum", json::array({"all", "height", "box", "sphere"})}}},
                         {"z_min", json{{"type", "number"}}},
                         {"z_max", json{{"type", "number"}}},
                         {"min", vec3_property},
                         {"max", vec3_property},
                         {"center", vec3_property},
                         {"radius", json{{"type", "number"}}},
                         {"facing", vec3_property},
                         {"facing_angle_deg", json{{"type", "number"}}},
                         {"detail_mm", detail_property}},
                    json::array({"object", "filament", "shape"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_shape(arguments); }); }});

    registry.add(Tool{
        "paint_view_polygon",
        "Paints with a filament slot the part of an object that lies inside a polygon drawn on a picture from view_render. "
        "Give the same plate and view as for the picture. The points are fractions of the picture: [0, 0] is its top left "
        "corner, [1, 1] its bottom right corner. Only the surface the picture shows is painted; with through true the "
        "surface behind it is painted as well. Triangles crossed by the outline are cut finer, down to detail_mm. The "
        "picture changes when objects are added, moved or removed, so take a new one after that. Can be undone.",
        make_schema(json{{"object", object_property},
                         {"part", part_property},
                         {"instance", instance_property},
                         {"filament", filament_property},
                         {"plate", plate_property},
                         {"view", view_property},
                         {"polygon", json{{"type", "array"}, {"items", point_property}, {"minItems", 3}, {"maxItems", PolygonPointsHighest},
                                          {"description", "Outline as [x, y] points in order."}}},
                         {"through", json{{"type", "boolean"}, {"description", "Paint hidden surface too. Default false."}}},
                         {"detail_mm", detail_property}},
                    json::array({"object", "filament", "plate", "polygon"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_polygon(arguments); }); }});

    registry.add(Tool{
        "paint_view_fill",
        "Paints with a filament slot the smooth area around one point of a picture from view_render, like the Fill tool of "
        "Color Painting: it starts on the surface shown at that point and spreads over neighbouring faces while the angle "
        "between them stays below angle_deg (default 30). Good for flat or gently curved areas bounded by sharp edges; on a "
        "smooth figure it spreads everywhere. Give the same plate and view as for the picture. Can be undone.",
        make_schema(json{{"object", object_property},
                         {"part", part_property},
                         {"instance", instance_property},
                         {"filament", filament_property},
                         {"plate", plate_property},
                         {"view", view_property},
                         {"point", point_property},
                         {"angle_deg", json{{"type", "number"}}}},
                    json::array({"object", "filament", "plate", "point"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_fill(arguments); }); }});

    registry.add(Tool{
        "paint_clear",
        "Removes all colour painting from an object, or from one part of it. The surface is then printed with the filament "
        "of the object or part again. Can be undone.",
        make_schema(json{{"object", object_property}, {"part", part_property}}, json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_clear(arguments); }); }});
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
