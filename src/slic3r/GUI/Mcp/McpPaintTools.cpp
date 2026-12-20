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
constexpr unsigned int PictureSize    = 768;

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

std::vector<Vec2d> points_argument(const json &arguments, const char *name, size_t fewest)
{
    if (!has_argument(arguments, name) || !arguments.at(name).is_array())
        throw ToolError(std::string("Argument \"") + name + "\" must be a list of [x, y] points.");
    const json &list = arguments.at(name);
    if (list.size() < fewest || list.size() > PolygonPointsHighest)
        throw ToolError(std::string("Argument \"") + name + "\" needs " + std::to_string(fewest) + " to 256 points.");
    std::vector<Vec2d> points;
    points.reserve(list.size());
    for (const json &entry : list) {
        if (!entry.is_array() || entry.size() != 2 || !entry[0].is_number() || !entry[1].is_number())
            throw ToolError(std::string("Every point of \"") + name + "\" must be [x, y], two numbers.");
        const double x = entry[0].get<double>(), y = entry[1].get<double>();
        if (!std::isfinite(x) || !std::isfinite(y) || x < -0.5 || x > 1.5 || y < -0.5 || y > 1.5)
            throw ToolError("Positions are fractions of the picture: 0 to 1, x from the left edge and y from the top edge.");
        points.emplace_back(x, y);
    }
    return points;
}

Vec2d point_argument(const json &arguments)
{
    if (!has_argument(arguments, "point") || !arguments.at("point").is_array() || arguments.at("point").size() != 2 ||
        !arguments.at("point")[0].is_number() || !arguments.at("point")[1].is_number())
        throw ToolError("Argument \"point\" must be [x, y], fractions of the picture.");
    const Vec2d point(arguments.at("point")[0].get<double>(), arguments.at("point")[1].get<double>());
    if (!(point.x() >= 0. && point.x() < 1. && point.y() >= 0. && point.y() < 1.))
        throw ToolError("Argument \"point\" must be inside the picture: both numbers from 0 to below 1.");
    return point;
}

// Triangles of a volume a painting on a picture may reach. depth_mm 0: the surface the
// picture shows. depth_mm above 0: everything up to that far behind the shown surface,
// whichever way it faces, which closes folds and the sides of thin features.
std::vector<char> surface_mask(const ModelVolume &volume, const Transform3d &world, const ViewFrame &frame, const DepthGrid &grid, int owner_id, double depth_mm)
{
    const indexed_triangle_set &its = volume.mesh().its;
    std::vector<char>           mask(its.indices.size(), 0);
    const double                cell      = frame.extent / grid.size;
    const double                tolerance = (depth_mm > 0. ? depth_mm : 0.4) + 2. * cell;
    const bool                  flipped   = world.linear().determinant() < 0.;
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const auto &tri = its.indices[f];
        const Vec3d a = world * its.vertices[tri(0)].cast<double>(), b = world * its.vertices[tri(1)].cast<double>(), c = world * its.vertices[tri(2)].cast<double>();
        if (depth_mm <= 0.) {
            Vec3d        normal = (b - a).cross(c - a);
            const double length = normal.norm();
            if (length < 1e-12)
                continue;
            normal /= flipped ? -length : length;
            // Faces seen almost edge-on still count: they are the walls of folds.
            if (normal.dot(frame.to_camera) < -0.2)
                continue;
        }
        const Vec3d                centre  = (a + b + c) / 3.;
        const std::array<Vec3d, 7> samples = {centre, (a + centre) / 2., (b + centre) / 2., (c + centre) / 2., a, b, c};
        for (const Vec3d &sample : samples) {
            const Vec2d image = frame.to_image(sample);
            if (!grid.inside(image))
                continue;
            const size_t at = grid.cell_of(image);
            if ((grid.owner[at] == owner_id && grid.facet[at] == static_cast<int>(f)) || frame.depth(sample) <= double(grid.depth[at]) + tolerance) {
                mask[f] = 1;
                break;
            }
        }
    }
    return mask;
}

double depth_argument(const json &arguments)
{
    if (!has_argument(arguments, "depth_mm"))
        return 0.;
    const double value = number_argument(arguments, "depth_mm");
    if (value < 0. || value > 1000.)
        throw ToolError("Argument \"depth_mm\" must be between 0 and 1000.");
    return value;
}

void add_picture(json &result, Plater &plater, size_t plate_idx, const ViewFrame &frame, const json &arguments)
{
    if (bool_argument(arguments, "return_image", false))
        result["_image"] = json{{"data", render_picture(plater, plate_idx, frame, PictureSize)}, {"mimeType", "image/png"}};
}

// Paints what a region drawn on a picture covers. make_classifier gets the frame of the picture.
json paint_on_picture(const json &arguments, const std::function<Classifier(const ViewFrame &)> &make_classifier)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas   = require_canvas(plater);
    const Target target   = target_argument(plater, arguments);
    const int    filament = filament_argument(arguments);
    const double detail   = detail_argument(arguments);
    const bool   through  = bool_argument(arguments, "through", false);
    const double depth_mm = depth_argument(arguments);

    size_t          plate_idx = 0;
    const ViewFrame frame     = frame_argument(plater, arguments, plate_idx);
    const Classifier classify = make_classifier(frame);

    DepthGrid grid(GridSize);
    if (!through)
        fill_depth_grid(grid, plater, plate_idx, frame);

    plater.take_snapshot("Color Painting");
    size_t touched = 0;
    bool   changed = false, limited = false;
    for (size_t part_idx : target.parts) {
        ModelVolume &     volume = *target.object->volumes[part_idx];
        const Transform3d world  = target.instance_matrix * volume.get_matrix();
        std::vector<char> mask;
        if (!through)
            mask = surface_mask(volume, world, frame, grid, grid.owner_of(target.object_idx, target.instance_idx, part_idx), depth_mm);
        const Outcome outcome = paint_volume(volume, world, filament, detail, classify, through ? nullptr : &mask);
        touched += outcome.triangles_touched;
        changed |= outcome.changed;
        limited |= outcome.detail_limited;
    }
    if (changed)
        refresh_after_paint(plater, canvas, target.object_idx);

    json result     = outcome_json(target, filament, touched, changed, limited);
    result["plate"] = plate_idx + 1;
    result["frame"] = frame_json(frame);
    add_picture(result, plater, plate_idx, frame, arguments);
    return result;
}

json paint_view_polygon(const json &arguments)
{
    const std::vector<Vec2d> polygon = points_argument(arguments, "polygon", 3);
    Vec2d                    lowest = polygon.front(), highest = polygon.front();
    for (const Vec2d &point : polygon) {
        lowest  = lowest.cwiseMin(point);
        highest = highest.cwiseMax(point);
    }
    return paint_on_picture(arguments, [&polygon, lowest, highest](const ViewFrame &frame) {
        return Classifier([&frame, &polygon, lowest, highest](const WorldTriangle &t) { return classify_polygon(t, frame, polygon, lowest, highest); });
    });
}

double distance_to_segment(const Vec2d &p, const Vec2d &a, const Vec2d &b)
{
    const Vec2d  ab     = b - a;
    const double length = ab.squaredNorm();
    const double along  = length < 1e-24 ? 0. : std::min(1., std::max(0., (p - a).dot(ab) / length));
    return (p - (a + ab * along)).norm();
}

double distance_to_line(const Vec2d &p, const std::vector<Vec2d> &line)
{
    if (line.size() == 1)
        return (p - line.front()).norm();
    double best = std::numeric_limits<double>::max();
    for (size_t i = 0; i + 1 < line.size(); ++i)
        best = std::min(best, distance_to_segment(p, line[i], line[i + 1]));
    return best;
}

// A line drawn on a picture, with a width: the set of points within radius of the line.
Coverage classify_stroke(const WorldTriangle &t, const ViewFrame &frame, const std::vector<Vec2d> &line, double radius, const Vec2d &lowest, const Vec2d &highest)
{
    const Vec2d a = frame.to_image(t[0]), b = frame.to_image(t[1]), c = frame.to_image(t[2]);
    if (std::max({a.x(), b.x(), c.x()}) < lowest.x() || std::min({a.x(), b.x(), c.x()}) > highest.x() ||
        std::max({a.y(), b.y(), c.y()}) < lowest.y() || std::min({a.y(), b.y(), c.y()}) > highest.y())
        return Coverage::None;

    const std::array<Vec2d, 7> samples = {a, b, c, (a + b) / 2., (b + c) / 2., (c + a) / 2., (a + b + c) / 3.};
    int                        inside  = 0;
    for (const Vec2d &sample : samples)
        if (distance_to_line(sample, line) <= radius)
            ++inside;
    if (inside == static_cast<int>(samples.size()))
        return Coverage::Full;
    if (inside > 0)
        return Coverage::Partial;

    // No sample is covered: the line may still pass through, or end inside, the triangle.
    for (size_t i = 0; i < line.size(); ++i) {
        if (point_in_triangle(line[i], a, b, c))
            return Coverage::Partial;
        if (i + 1 < line.size()) {
            const Vec2d &p = line[i], &q = line[i + 1];
            if (segments_cross(p, q, a, b) || segments_cross(p, q, b, c) || segments_cross(p, q, c, a))
                return Coverage::Partial;
            if (std::min({distance_to_segment(a, p, q), distance_to_segment(b, p, q), distance_to_segment(c, p, q)}) <= radius)
                return Coverage::Partial;
        }
        if (std::min({distance_to_segment(line[i], a, b), distance_to_segment(line[i], b, c), distance_to_segment(line[i], c, a)}) <= radius)
            return Coverage::Partial;
    }
    return Coverage::None;
}

json paint_view_stroke(const json &arguments)
{
    const std::vector<Vec2d> line  = points_argument(arguments, "points", 1);
    const double             width = number_argument(arguments, "width_mm");
    if (width < 0.1 || width > 200.)
        throw ToolError("Argument \"width_mm\" must be between 0.1 and 200.");
    return paint_on_picture(arguments, [&line, width](const ViewFrame &frame) {
        const double radius = 0.5 * width / frame.extent;
        Vec2d        lowest = line.front(), highest = line.front();
        for (const Vec2d &point : line) {
            lowest  = lowest.cwiseMin(point);
            highest = highest.cwiseMax(point);
        }
        lowest -= Vec2d(radius, radius);
        highest += Vec2d(radius, radius);
        return Classifier([&frame, &line, radius, lowest, highest](const WorldTriangle &t) { return classify_stroke(t, frame, line, radius, lowest, highest); });
    });
}

// The model part and triangle a picture shows at a point.
struct Hit
{
    const GridOwner *owner{nullptr};
    int              facet{-1};
    Vec3d            world{Vec3d::Zero()};
};

Hit hit_argument(const DepthGrid &grid, const ViewFrame &frame, const Vec2d &point)
{
    const size_t cell = grid.cell_of(point);
    if (grid.owner[cell] < 0)
        throw ToolError("There is no object at this point of the picture.");
    Hit hit;
    hit.owner = &grid.owners[static_cast<size_t>(grid.owner[cell])];
    hit.facet = grid.facet[cell];
    hit.world = frame.to_world(point, double(grid.depth[cell]));
    return hit;
}

json paint_view_fill(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas   = require_canvas(plater);
    const Target target   = target_argument(plater, arguments);
    const int    filament = filament_argument(arguments);
    const Vec2d  point    = point_argument(arguments);

    double angle = 25.;
    if (has_argument(arguments, "angle_deg")) {
        angle = number_argument(arguments, "angle_deg");
        if (angle <= 0. || angle > 180.)
            throw ToolError("Argument \"angle_deg\" must be larger than 0 and at most 180.");
    }
    double radius = -1.;
    if (has_argument(arguments, "max_radius_mm")) {
        radius = number_argument(arguments, "max_radius_mm");
        if (radius <= 0.)
            throw ToolError("Argument \"max_radius_mm\" must be larger than 0.");
    }
    const bool stop_at_colour = bool_argument(arguments, "stop_at_colour", true);

    size_t          plate_idx = 0;
    const ViewFrame frame     = frame_argument(plater, arguments, plate_idx);
    DepthGrid       grid(GridSize);
    fill_depth_grid(grid, plater, plate_idx, frame);
    const Hit hit = hit_argument(grid, frame, point);
    if (hit.owner->object_idx != target.object_idx || std::find(target.parts.begin(), target.parts.end(), hit.owner->volume_idx) == target.parts.end())
        throw ToolError("The point of the picture is on another object or part: object " + std::to_string(hit.owner->object_idx + 1) + ", part " +
                        std::to_string(hit.owner->volume_idx + 1) + ".");

    ModelVolume &               volume = *target.object->volumes[hit.owner->volume_idx];
    const Transform3d           world  = target.instance_matrix * volume.get_matrix();
    const indexed_triangle_set &its    = volume.mesh().its;
    const int                   count  = static_cast<int>(its.indices.size());
    if (hit.facet < 0 || hit.facet >= count)
        throw ToolError("The surface at this point could not be found.");

    TriangleSelector selector(volume.mesh());
    selector.deserialize(volume.mmu_segmentation_facets.get_data(), false);
    const auto &triangles = selector.get_triangles();
    const auto &neighbors = selector.get_neighbors();

    // Normal and centre of every triangle, in world space.
    std::vector<Vec3d> normals(static_cast<size_t>(count), Vec3d::Zero()), centres(static_cast<size_t>(count));
    for (int f = 0; f < count; ++f) {
        const auto &tri = its.indices[static_cast<size_t>(f)];
        const Vec3d a = world * its.vertices[tri(0)].cast<double>(), b = world * its.vertices[tri(1)].cast<double>(), c = world * its.vertices[tri(2)].cast<double>();
        const Vec3d normal = (b - a).cross(c - a);
        const double length = normal.norm();
        if (length > 1e-12)
            normals[static_cast<size_t>(f)] = normal / length;
        centres[static_cast<size_t>(f)] = (a + b + c) / 3.;
    }

    // -1: the triangle holds more than one colour already.
    const auto state_of = [&triangles](int f) { return triangles[static_cast<size_t>(f)].is_split() ? -1 : static_cast<int>(triangles[static_cast<size_t>(f)].get_state()); };
    const int    seed_state = state_of(hit.facet);
    const double limit      = std::cos(angle * M_PI / 180.);
    const Vec3d  seed       = centres[static_cast<size_t>(hit.facet)];

    std::vector<char> taken(static_cast<size_t>(count), 0);
    std::vector<int>  queue = {hit.facet};
    taken[static_cast<size_t>(hit.facet)] = 1;
    for (size_t head = 0; head < queue.size(); ++head) {
        const int f = queue[head];
        for (int side = 0; side < 3; ++side) {
            const int next = neighbors[static_cast<size_t>(f)](side);
            if (next < 0 || next >= count || taken[static_cast<size_t>(next)])
                continue;
            if (normals[static_cast<size_t>(f)].dot(normals[static_cast<size_t>(next)]) < limit)
                continue;
            if (radius > 0. && (centres[static_cast<size_t>(next)] - seed).norm() > radius)
                continue;
            if (stop_at_colour && seed_state >= 0 && state_of(next) != seed_state)
                continue;
            taken[static_cast<size_t>(next)] = 1;
            queue.push_back(next);
        }
    }

    double area = 0.;
    for (int f : queue) {
        const auto &tri = its.indices[static_cast<size_t>(f)];
        area += triangle_area(world * its.vertices[tri(0)].cast<double>(), world * its.vertices[tri(1)].cast<double>(), world * its.vertices[tri(2)].cast<double>());
        selector.set_facet(f, static_cast<EnforcerBlockerType>(filament));
    }

    plater.take_snapshot("Color Painting");
    const bool changed = volume.mmu_segmentation_facets.set(selector);
    if (changed)
        refresh_after_paint(plater, canvas, target.object_idx);

    json result;
    result["object"]            = target.object_idx + 1;
    result["part"]              = hit.owner->volume_idx + 1;
    result["filament"]          = filament;
    result["plate"]             = plate_idx + 1;
    result["frame"]             = frame_json(frame);
    result["triangles_touched"] = queue.size();
    result["area_mm2"]          = round3(area);
    result["changed"]           = changed;
    result["note"]              = "The fill stops at edges sharper than angle_deg, at max_radius_mm from the point and, with stop_at_colour, where the "
                                  "colour changes. If it spread too far use undo and a smaller angle_deg or max_radius_mm.";
    add_picture(result, plater, plate_idx, frame, arguments);
    return result;
}

json view_pick(const json &arguments)
{
    Plater &        plater = require_plater();
    const Vec2d     point  = point_argument(arguments);
    size_t          plate_idx = 0;
    const ViewFrame frame     = frame_argument(plater, arguments, plate_idx);
    DepthGrid       grid(GridSize);
    fill_depth_grid(grid, plater, plate_idx, frame);
    const size_t cell = grid.cell_of(point);
    if (grid.owner[cell] < 0)
        return json{{"plate", plate_idx + 1}, {"hit", false}, {"note", "There is no object at this point of the picture."}};
    const Hit hit = hit_argument(grid, frame, point);

    const ModelObject *object = plater.model().objects[hit.owner->object_idx];
    const ModelVolume &volume = *object->volumes[hit.owner->volume_idx];
    const indexed_triangle_set &its = volume.mesh().its;

    json result;
    result["plate"]    = plate_idx + 1;
    result["hit"]      = true;
    result["object"]   = hit.owner->object_idx + 1;
    result["name"]     = object->name;
    result["instance"] = hit.owner->instance_idx + 1;
    result["part"]     = hit.owner->volume_idx + 1;
    result["position"] = vec3_json(hit.world);

    const int base = std::max(1, volume.extruder_id());
    int       slot = base;
    bool      painted = false;
    if (hit.facet >= 0 && static_cast<size_t>(hit.facet) < its.indices.size()) {
        const auto &tri = its.indices[static_cast<size_t>(hit.facet)];
        const Vec3d a = hit.owner->world * its.vertices[tri(0)].cast<double>(), b = hit.owner->world * its.vertices[tri(1)].cast<double>(),
                    c = hit.owner->world * its.vertices[tri(2)].cast<double>();
        Vec3d normal = (b - a).cross(c - a);
        if (normal.norm() > 1e-12) {
            normal.normalize();
            if (hit.owner->world.linear().determinant() < 0.)
                normal = -normal;
            result["facing"] = vec3_json(normal);
        }
        if (!volume.mmu_segmentation_facets.empty()) {
            TriangleSelector selector(volume.mesh());
            selector.deserialize(volume.mmu_segmentation_facets.get_data(), false);
            const Vec3f local = (hit.owner->world.inverse() * hit.world).cast<float>();
            int         leaf  = selector.select_unsplit_triangle(local, hit.facet);
            if (leaf < 0 && !selector.get_triangles()[static_cast<size_t>(hit.facet)].is_split())
                leaf = hit.facet;
            if (leaf >= 0) {
                const int state = static_cast<int>(selector.get_triangles()[static_cast<size_t>(leaf)].get_state());
                if (state > 0) {
                    slot    = state;
                    painted = true;
                }
            }
        }
    }
    result["filament"] = slot;
    result["painted"]  = painted;
    result["frame"]    = frame_json(frame);
    return result;
}

json paint_replace(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas = require_canvas(plater);
    const Target target = target_argument(plater, arguments);
    const int    to     = filament_argument(arguments);

    int from = 0;
    if (has_argument(arguments, "from")) {
        const json &value = arguments.at("from");
        if (!value.is_number_integer() || value.get<long long>() < 0 || value.get<long long>() > static_cast<long long>(EnforcerBlockerType::ExtruderMax))
            throw ToolError("Argument \"from\" must be a filament slot, or 0 for the surface that is not painted.");
        from = static_cast<int>(value.get<long long>());
    }
    if (from == to)
        throw ToolError("Arguments \"from\" and \"filament\" must differ.");

    plater.take_snapshot("Color Painting");
    bool changed = false;
    for (size_t part_idx : target.parts) {
        ModelVolume &volume = *target.object->volumes[part_idx];
        if (volume.mesh().its.indices.empty() || (from > 0 && volume.mmu_segmentation_facets.empty()))
            continue;
        TriangleSelector selector(volume.mesh());
        selector.deserialize(volume.mmu_segmentation_facets.get_data(), false);
        if (from == 0)
            selector.fill_unpainted(static_cast<EnforcerBlockerType>(to));
        else
            selector.replace_state(static_cast<EnforcerBlockerType>(from), static_cast<EnforcerBlockerType>(to));
        changed |= volume.mmu_segmentation_facets.set(selector);
    }
    if (changed)
        refresh_after_paint(plater, canvas, target.object_idx);
    return json{{"object", target.object_idx + 1}, {"from", from}, {"filament", to}, {"changed", changed}};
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
    const json detail_property   = json{{"type", "number"}, {"minimum", DetailLowest}, {"maximum", DetailHighest},
                                        {"description", "Finest size in mm the edge of the painted area is cut to. Default 0.3. Smaller is sharper and slower."}};
    const json vec3_property     = json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}};
    const json point_property    = json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 2}, {"maxItems", 2}};
    const json image_property    = json{{"type", "boolean"}, {"description", "Also return the picture of the same frame after the change. Default false."}};
    const json depth_property    = json{{"type", "number"}, {"minimum", 0},
                                        {"description", "How far behind the surface the picture shows the painting reaches, in mm. Default 0: only that surface. "
                                                        "1 to 3 closes folds and the sides of thin features."}};
    const json through_property  = json{{"type", "boolean"}, {"description", "Paint everything behind as well, with no limit. Default false."}};
    const std::string picture_note = std::string(" The picture is described as for view_render: pass the frame object it returned, or the same "
                                                 "plate, view, azimuth_deg, elevation_deg, focus and zoom. ");

    // Arguments shared by the tools that paint on a picture.
    const auto picture_schema = [&](json properties, json required) {
        properties["object"]       = object_property;
        properties["part"]         = part_property;
        properties["instance"]     = instance_property;
        properties["filament"]     = filament_property;
        properties["return_image"] = image_property;
        add_view_properties(properties);
        return make_schema(std::move(properties), std::move(required));
    };

    registry.add(Tool{
        "paint_info",
        "Tells how the surface of an object is painted: for every model part its number of triangles, its surface in mm2 and "
        "the surface painted with each filament slot. Read-only.",
        make_schema(json{{"object", object_property}, {"part", part_property}}, json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_info(arguments); }); }});

    registry.add(Tool{
        "paint_shape",
        "Paints the surface of an object with a filament slot, like the Color Painting tool, inside a shape given in world "
        "coordinates in mm (the coordinates object_info and view_pick report; z is the height above the plate): all (the whole "
        "surface), height (between z_min and z_max), box (between the corners min and max) or sphere (center and radius). With "
        "facing, only faces turned towards that direction are painted, within facing_angle_deg (default 45): [0, 0, 1] is "
        "upwards. Triangles crossed by the edge of the shape are cut finer, down to detail_mm. Later painting covers earlier "
        "painting. Can be undone.",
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
        "Paints with a filament slot the part of an object that lies inside a polygon drawn on a picture from view_render." + picture_note +
            "By default only the surface the picture shows is painted; depth_mm reaches a little behind it and through paints "
            "everything behind. Triangles crossed by the outline are cut finer, down to detail_mm. Can be undone.",
        picture_schema(json{{"polygon", json{{"type", "array"}, {"items", point_property}, {"minItems", 3}, {"maxItems", PolygonPointsHighest},
                                             {"description", "Outline as [x, y] points in order, fractions of the picture."}}},
                            {"depth_mm", depth_property},
                            {"through", through_property},
                            {"detail_mm", detail_property}},
                       json::array({"object", "filament", "polygon"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_polygon(arguments); }); }});

    registry.add(Tool{
        "paint_view_stroke",
        "Paints with a filament slot along a line drawn on a picture from view_render, like a brush stroke: points is the line "
        "as [x, y] fractions of the picture, one point for a dot, and width_mm its width on the object. Good for borders, thin "
        "bands and touching up." + picture_note + "depth_mm, through and detail_mm work as for paint_view_polygon. Can be undone.",
        picture_schema(json{{"points", json{{"type", "array"}, {"items", point_property}, {"minItems", 1}, {"maxItems", PolygonPointsHighest}}},
                            {"width_mm", json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 200}}},
                            {"depth_mm", depth_property},
                            {"through", through_property},
                            {"detail_mm", detail_property}},
                       json::array({"object", "filament", "points", "width_mm"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_stroke(arguments); }); }});

    registry.add(Tool{
        "paint_view_fill",
        "Paints with a filament slot the area around one point of a picture from view_render, up to its edges: it starts on the "
        "surface shown at the point and spreads from triangle to triangle while the angle between neighbours stays below "
        "angle_deg (default 25), within max_radius_mm of the point if given, and, unless stop_at_colour is false, only over "
        "surface of the colour found at the point. Whole triangles are painted. Good for areas bounded by real edges of the "
        "model, such as a belt or a cuff; on smooth surface give max_radius_mm." + picture_note + "Can be undone.",
        picture_schema(json{{"point", point_property},
                            {"angle_deg", json{{"type", "number"}}},
                            {"max_radius_mm", json{{"type", "number"}}},
                            {"stop_at_colour", json{{"type", "boolean"}, {"description", "Do not spread over surface of another colour. Default true."}}}},
                       json::array({"object", "filament", "point"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_fill(arguments); }); }});

    {
        json properties = json{{"point", point_property}};
        add_view_properties(properties);
        registry.add(Tool{
            "view_pick",
            "Tells what a picture from view_render shows at one point: the object, instance and part, the position on the surface "
            "in world coordinates in mm, the direction the surface faces, and the filament slot it is printed with there (painted "
            "or not)." + picture_note + "Read-only.",
            make_schema(std::move(properties), json::array({"point"})),
            [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return view_pick(arguments); }); }});
    }

    registry.add(Tool{
        "paint_replace",
        "Repaints everything painted with one filament slot with another: from is the slot to replace, or 0 for the surface "
        "that is not painted yet; filament is the new slot. Can be undone.",
        make_schema(json{{"object", object_property}, {"part", part_property}, {"from", json{{"type", "integer"}, {"minimum", 0}}}, {"filament", filament_property}},
                    json::array({"object", "filament"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_replace(arguments); }); }});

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
