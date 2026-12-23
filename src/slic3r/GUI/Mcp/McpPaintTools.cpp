#include "slic3r/GUI/I18N.hpp"

#include "McpAppHelpers.hpp"
#include "McpView.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <queue>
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
constexpr size_t IslandsListed        = 15;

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

constexpr int StateHighest = static_cast<int>(EnforcerBlockerType::ExtruderMax);

// The selector of the Color Painting tool with access to its leaves: the pieces a triangle
// of the mesh has been cut into where two colours meet inside it.
class Painter : public TriangleSelector
{
public:
    Painter(const ModelVolume &volume, const FacetsAnnotation &data) : TriangleSelector(volume.mesh()) { deserialize(data.get_data(), false); }

    // Triangles of the mesh; they come first in the list of triangles.
    int  roots() const { return m_orig_size_indices; }
    bool split(int index) const { return m_triangles[static_cast<size_t>(index)].is_split(); }
    // Filament slot of a triangle that is not split, 0: not painted.
    int  state(int index) const { return static_cast<int>(m_triangles[static_cast<size_t>(index)].get_state()); }
    void set_leaf(int index, int new_state) { m_triangles[static_cast<size_t>(index)].set_state(static_cast<EnforcerBlockerType>(new_state)); }

    std::array<Vec3f, 3> corners(int index) const
    {
        const auto &ids = m_triangles[static_cast<size_t>(index)].verts_idxs;
        return {m_vertices[static_cast<size_t>(ids[0])].v, m_vertices[static_cast<size_t>(ids[1])].v, m_vertices[static_cast<size_t>(ids[2])].v};
    }

    template<class Visit> void for_each_leaf(int root, Visit visit) const
    {
        std::vector<int> open = {root};
        while (!open.empty()) {
            const int index = open.back();
            open.pop_back();
            const auto &triangle = m_triangles[static_cast<size_t>(index)];
            if (!triangle.valid())
                continue;
            if (!triangle.is_split()) {
                visit(index);
                continue;
            }
            for (int child = 0; child <= triangle.number_of_split_sides(); ++child)
                open.push_back(triangle.children[static_cast<size_t>(child)]);
        }
    }

    // The slot that covers most of a triangle of the mesh.
    int dominant_state(int root) const
    {
        if (!split(root))
            return state(root);
        std::array<double, StateHighest + 1> area{};
        for_each_leaf(root, [&](int leaf) {
            const std::array<Vec3f, 3> c = corners(leaf);
            const int                  s = state(leaf);
            if (s >= 0 && s <= StateHighest)
                area[static_cast<size_t>(s)] += double((c[1] - c[0]).cross(c[2] - c[0]).norm());
        });
        return static_cast<int>(std::max_element(area.begin(), area.end()) - area.begin());
    }
};

// One model part being painted.
struct Job
{
    size_t                   part_idx{0};
    ModelVolume *            volume{nullptr};
    FacetsAnnotation *       data{nullptr}; // the painting worked on: colours, or supports
    Transform3d              world{Transform3d::Identity()};
    std::unique_ptr<Painter> painter;
};

Job make_job(const Target &target, size_t part_idx, bool support = false)
{
    Job job;
    job.part_idx = part_idx;
    job.volume   = target.object->volumes[part_idx];
    job.data     = support ? &job.volume->supported_facets : &job.volume->mmu_segmentation_facets;
    job.world    = target.instance_matrix * job.volume->get_matrix();
    job.painter.reset(new Painter(*job.volume, *job.data));
    return job;
}

std::vector<Job> make_jobs(const Target &target, bool support = false)
{
    std::vector<Job> jobs;
    for (size_t part_idx : target.parts)
        if (!target.object->volumes[part_idx]->mesh().its.indices.empty())
            jobs.push_back(make_job(target, part_idx, support));
    return jobs;
}

// What a tool paints with: a filament slot, or a support mark.
struct Paint
{
    bool support{false};
    int  state{0}; // filament slot; for supports 1: forced, 2: blocked, 0: no mark
};

Paint paint_argument(const json &arguments)
{
    Paint paint;
    if (has_argument(arguments, "support")) {
        if (has_argument(arguments, "filament"))
            throw ToolError("Give either \"filament\", to paint a colour, or \"support\", to paint supports.");
        const std::string kind = string_argument(arguments, "support");
        paint.support          = true;
        if (kind == "enforce")
            paint.state = static_cast<int>(EnforcerBlockerType::ENFORCER);
        else if (kind == "block")
            paint.state = static_cast<int>(EnforcerBlockerType::BLOCKER);
        else if (kind == "none")
            paint.state = 0;
        else
            throw ToolError("Argument \"support\" must be \"enforce\", \"block\" or \"none\".");
        return paint;
    }
    if (!has_argument(arguments, "filament"))
        throw ToolError("Missing argument \"filament\" (or \"support\" to paint supports).");
    paint.state = filament_argument(arguments);
    return paint;
}

WorldTriangle world_triangle(const Transform3d &world, const std::array<Vec3f, 3> &corners)
{
    return {world * corners[0].cast<double>(), world * corners[1].cast<double>(), world * corners[2].cast<double>()};
}

// Reads the optional "only_over" argument: for every slot whether painting over it is
// allowed, index 0 being surface that is not painted. Empty when the argument is absent.
std::vector<char> only_over_argument(const json &arguments)
{
    std::vector<char> allowed;
    if (!has_argument(arguments, "only_over"))
        return allowed;
    const json &value = arguments.at("only_over");
    const json  list  = value.is_array() ? value : json::array({value});
    if (list.empty())
        throw ToolError("Argument \"only_over\" must name at least one filament slot, or 0 for the surface that is not painted.");
    allowed.assign(static_cast<size_t>(StateHighest) + 1, 0);
    for (const json &entry : list) {
        if (!entry.is_number_integer() || entry.get<long long>() < 0 || entry.get<long long>() > StateHighest)
            throw ToolError("Argument \"only_over\" must be a list of filament slots; 0 stands for the surface that is not painted.");
        allowed[static_cast<size_t>(entry.get<long long>())] = 1;
    }
    return allowed;
}

struct Tally
{
    size_t touched{0};
    bool   limited{false};
};

// Paints what the classifier covers. mask, when given, names the triangles of the mesh that
// may be painted. allowed, when not empty, names the slots that may be painted over.
void paint_job(Job &job, int state, double detail, const Classifier &classify, const std::vector<char> *mask, const std::vector<char> &allowed, Tally &tally)
{
    Painter & painter = *job.painter;
    const int count   = painter.roots();

    // Triangles holding one colour go the usual way, cut along the edge of the region. Triangles
    // that hold several colours already are repainted piece by piece, so that a stain is removed
    // without touching the colour next to it.
    std::vector<char>        narrowed;
    std::vector<int>         mixed;
    const std::vector<char> *paintable = mask;
    if (!allowed.empty()) {
        narrowed = mask != nullptr ? *mask : std::vector<char>(static_cast<size_t>(count), 1);
        for (int f = 0; f < count; ++f) {
            char &may = narrowed[static_cast<size_t>(f)];
            if (!may)
                continue;
            if (painter.split(f)) {
                mixed.push_back(f);
                may = 0;
            } else if (!allowed[static_cast<size_t>(painter.state(f))])
                may = 0;
        }
        paintable = &narrowed;
    }

    std::vector<int> start(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
        start[static_cast<size_t>(i)] = i;

    const Transform3d &                             world    = job.world;
    const Transform3f                               trafo    = world.cast<float>();
    const TriangleSelector::RegionCoverageEvaluator coverage = [&world, &classify](const std::array<Vec3f, 3> &triangle) {
        return classify(world_triangle(world, triangle));
    };
    const TriangleSelector::RegionPaintResult result = painter.paint_region(start, coverage, static_cast<EnforcerBlockerType>(state), static_cast<float>(detail),
                                                                            NodeBudget, DepthHighest, nullptr, paintable, &trafo);
    tally.touched += result.facets_touched;
    tally.limited |= result.node_budget_exhausted;

    for (int root : mixed) {
        bool any = false;
        painter.for_each_leaf(root, [&](int leaf) {
            if (!allowed[static_cast<size_t>(painter.state(leaf))])
                return;
            const WorldTriangle t     = world_triangle(world, painter.corners(leaf));
            const Coverage      cover = classify(t);
            if (cover == Coverage::None)
                return;
            if (cover == Coverage::Partial) {
                // A piece is not cut further: it goes with its middle.
                const Vec3d middle = (t[0] + t[1] + t[2]) / 3.;
                if (classify(WorldTriangle{middle, middle, middle}) == Coverage::None)
                    return;
            }
            painter.set_leaf(leaf, state);
            any = true;
        });
        if (any)
            ++tally.touched;
    }
}

void refresh_after_paint(Plater &plater, GLCanvas3D &canvas, size_t object_idx)
{
    if (ObjectList *list = wxGetApp().obj_list())
        list->update_info_items(object_idx);
    plater.get_partplate_list().notify_instance_update(static_cast<int>(object_idx), 0);
    canvas.post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
    canvas.set_as_dirty();
}

// A slot number no painting of these parts uses: a dry run paints with it, to tell the new
// painting from the stored one.
int unused_state(const std::vector<Job> &jobs)
{
    for (int state = StateHighest; state >= 1; --state) {
        bool used = false;
        for (const Job &job : jobs)
            used |= job.painter->has_facets(static_cast<EnforcerBlockerType>(state));
        if (!used)
            return state;
    }
    throw ToolError("A dry run is not possible here: the painting of the object uses every slot number.");
}

double state_area(const Job &job, int state)
{
    const indexed_triangle_set piece = job.painter->get_facets(static_cast<EnforcerBlockerType>(state));
    double                     area  = 0.;
    for (const auto &tri : piece.indices)
        area += triangle_area(job.world * piece.vertices[tri(0)].cast<double>(), job.world * piece.vertices[tri(1)].cast<double>(),
                              job.world * piece.vertices[tri(2)].cast<double>());
    return area;
}

// Hands the painting of the jobs to a picture, with one slot drawn in the highlight colour.
void add_overlays(const std::vector<Job> &jobs, int highlight, PictureOptions &picture)
{
    for (const Job &job : jobs) {
        PictureOverlay overlay;
        overlay.volume    = job.volume;
        overlay.highlight = highlight;
        job.painter->get_facets(overlay.per_state);
        picture.overlays.push_back(std::move(overlay));
    }
}

// Stores the painting of the jobs. In a dry run nothing is stored: the area painted with
// the dry state is measured and handed to the picture as an overlay.
json finish_painting(Plater &plater, GLCanvas3D &canvas, const Target &target, std::vector<Job> &jobs, const Paint &paint, int state, bool dry, const Tally &tally,
                     PictureOptions &picture)
{
    json result;
    result["object"] = target.object_idx + 1;
    if (paint.support)
        result["support"] = paint.state == 1 ? "enforce" : (paint.state == 2 ? "block" : "none");
    else
        result["filament"] = paint.state;
    result["triangles_touched"] = tally.touched;
    picture.supports            = paint.support;
    if (dry) {
        double area = 0.;
        for (const Job &job : jobs)
            area += state_area(job, state);
        add_overlays(jobs, state, picture);
        result["dry_run"]  = true;
        result["changed"]  = false;
        result["area_mm2"] = round3(area);
        result["note"]     = "Nothing was changed. area_mm2 is the surface the same call without dry_run would paint; the picture shows it in vivid green.";
        return result;
    }

    plater.take_snapshot(paint.support ? "Support painting" : "Color Painting");
    bool changed = false;
    for (Job &job : jobs)
        changed |= job.data->set(*job.painter);
    if (changed)
        refresh_after_paint(plater, canvas, target.object_idx);
    result["changed"] = changed;
    if (tally.limited)
        result["note"] = "The edge of the painted area is coarser than asked: the object reached the limit of subdivision. Paint smaller areas or use a larger detail_mm.";
    else if (!changed)
        result["note"] = "Nothing was painted: the area does not meet the surface of the object, or it already was painted so.";
    else if (paint.support)
        result["note"] = "Look at the result with view_render and shading supports. Forced areas get supports only while supports are enabled in the "
                         "settings (enable_support); with support_type normal(manual) or tree(manual) supports grow only there. The painting "
                         "invalidates slice results.";
    else
        result["note"] = "Look at the result with view_render. The painting invalidates slice results.";
    return result;
}

// Adds the picture of the frame when asked for; a dry run always shows what it would paint.
void add_picture(json &result, Plater &plater, size_t plate_idx, const ViewFrame &frame, const json &arguments, const PictureOptions &picture, bool dry)
{
    if (dry || bool_argument(arguments, "return_image", false))
        result["_image"] = json{{"data", render_picture(plater, plate_idx, frame, PictureSize, picture)}, {"mimeType", "image/png"}};
}

// The frame of a picture that goes with a tool working on one object: the one the arguments
// describe, framed on that object unless they say otherwise.
ViewFrame object_frame(Plater &plater, const json &arguments, const Target &target, size_t &plate_idx)
{
    json described = arguments;
    if (!has_argument(arguments, "frame") && !has_argument(arguments, "focus"))
        described["focus"] = target.object_idx + 1;
    return frame_argument(plater, described, plate_idx);
}

// A cylinder between two points: the band around a limb.
Coverage classify_cylinder(const WorldTriangle &t, const Vec3d &from, const Vec3d &to, double radius)
{
    const Vec3d  axis   = to - from;
    const double length = axis.squaredNorm();
    const auto   inside = [&](const Vec3d &p) {
        const double along = (p - from).dot(axis) / length;
        return along >= 0. && along <= 1. && (p - (from + axis * along)).norm() <= radius;
    };
    const std::array<Vec3d, 7> samples = {t[0], t[1], t[2], (t[0] + t[1]) / 2., (t[1] + t[2]) / 2., (t[2] + t[0]) / 2., (t[0] + t[1] + t[2]) / 3.};
    int                        count   = 0;
    for (const Vec3d &sample : samples)
        if (inside(sample))
            ++count;
    if (count == static_cast<int>(samples.size()))
        return Coverage::Full;
    if (count > 0)
        return Coverage::Partial;
    // No sample is inside: the triangle may still cross the cylinder. Its ends are flat, so only
    // points between the two end planes count.
    const std::array<double, 3> along = {(t[0] - from).dot(axis) / length, (t[1] - from).dot(axis) / length, (t[2] - from).dot(axis) / length};
    if (std::max({along[0], along[1], along[2]}) < 0. || std::min({along[0], along[1], along[2]}) > 1.)
        return Coverage::None;
    for (int step = 0; step <= 8; ++step) {
        const Vec3d on_axis = from + axis * (step / 8.);
        if (inside(closest_point_on_triangle(on_axis, t[0], t[1], t[2])))
            return Coverage::Partial;
    }
    // Where the sides of the triangle cross the end planes and the middle plane.
    for (int side = 0; side < 3; ++side) {
        const int    other = (side + 1) % 3;
        const double a = along[static_cast<size_t>(side)], b = along[static_cast<size_t>(other)];
        for (double plane : {0., 0.5, 1.}) {
            if ((a - plane) * (b - plane) >= 0. || std::abs(b - a) < 1e-12)
                continue;
            const Vec3d crossing = t[static_cast<size_t>(side)] + (t[static_cast<size_t>(other)] - t[static_cast<size_t>(side)]) * ((plane - a) / (b - a));
            if ((crossing - (from + axis * plane)).norm() <= radius)
                return Coverage::Partial;
        }
    }
    return Coverage::None;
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
    const Paint  paint    = paint_argument(arguments);
    const double detail   = detail_argument(arguments);
    const bool   dry      = bool_argument(arguments, "dry_run", false);

    const std::vector<char> allowed = only_over_argument(arguments);
    const std::string       shape   = string_argument(arguments, "shape");
    Classifier              classify;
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
    } else if (shape == "cylinder") {
        const Vec3d  from   = vec3_argument(arguments, "from");
        const Vec3d  to     = vec3_argument(arguments, "to");
        const double radius = number_argument(arguments, "radius");
        if ((to - from).norm() < 1e-6)
            throw ToolError("Arguments \"from\" and \"to\" must be two different points.");
        if (radius <= 0.)
            throw ToolError("Argument \"radius\" must be larger than 0.");
        classify = [from, to, radius](const WorldTriangle &t) { return classify_cylinder(t, from, to, radius); };
    } else
        throw ToolError("Argument \"shape\" must be \"all\", \"height\", \"box\", \"sphere\" or \"cylinder\".");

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

    std::vector<Job> jobs  = make_jobs(target, paint.support);
    const int        state = dry ? unused_state(jobs) : paint.state;
    Tally            tally;
    for (Job &job : jobs) {
        std::vector<char> mask;
        if (facing)
            mask = facing_mask(*job.volume, job.world, direction, angle);
        paint_job(job, state, detail, classify, facing ? &mask : nullptr, allowed, tally);
    }
    PictureOptions picture;
    json           result = finish_painting(plater, canvas, target, jobs, paint, state, dry, tally, picture);
    if (dry || bool_argument(arguments, "return_image", false)) {
        size_t          plate_idx = 0;
        const ViewFrame frame     = object_frame(plater, arguments, target, plate_idx);
        result["plate"]           = plate_idx + 1;
        result["frame"]           = frame_json(frame, plate_idx);
        add_picture(result, plater, plate_idx, frame, arguments, picture, dry);
    }
    return result;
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

// Reads "point", one position, or "points", several: positions inside the picture.
std::vector<Vec2d> seeds_argument(const json &arguments)
{
    std::vector<Vec2d> seeds;
    if (has_argument(arguments, "points"))
        seeds = points_argument(arguments, "points", 1);
    else if (has_argument(arguments, "point") && arguments.at("point").is_array() && arguments.at("point").size() == 2 && arguments.at("point")[0].is_number() &&
             arguments.at("point")[1].is_number())
        seeds.emplace_back(arguments.at("point")[0].get<double>(), arguments.at("point")[1].get<double>());
    else
        throw ToolError("Give \"point\" as [x, y], or \"points\" as a list of [x, y]: fractions of the picture.");
    for (const Vec2d &seed : seeds)
        if (!(seed.x() >= 0. && seed.x() < 1. && seed.y() >= 0. && seed.y() < 1.))
            throw ToolError("Every point must be inside the picture: both numbers from 0 to below 1.");
    return seeds;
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

// What a painting with depth_mm reaches: it wraps around the feature the picture shows.
// From the shown triangles (inside the region, when a classifier is given) it follows the
// surface for at most depth_mm, over triangles in reach. It does not step onto hidden surface
// that faces the camera from well behind: that is another layer of the model, such as the
// body behind a fist, even where the two are one mesh.
std::vector<char> wrap_mask(Job &job, const ViewFrame &frame, const DepthGrid &grid, const std::vector<char> &shown, const std::vector<char> &reach, double depth_mm,
                            const Classifier *classify)
{
    const indexed_triangle_set &its       = job.volume->mesh().its;
    const int                   count     = static_cast<int>(its.indices.size());
    const auto &                neighbors = job.painter->get_neighbors();
    const Transform3d &         world     = job.world;
    const double                outward   = world.linear().determinant() < 0. ? -1. : 1.;
    const double                layer_gap = 1.5 + 2. * frame.extent / grid.size;

    const auto corners = [&](int f) {
        const auto &tri = its.indices[static_cast<size_t>(f)];
        return WorldTriangle{world * its.vertices[tri(0)].cast<double>(), world * its.vertices[tri(1)].cast<double>(), world * its.vertices[tri(2)].cast<double>()};
    };
    // 0: not asked yet, 1: the region meets the triangle, 2: it does not.
    std::vector<char> met(static_cast<size_t>(count), 0);
    const auto        meets = [&](int f) {
        if (classify == nullptr)
            return true;
        char &known = met[static_cast<size_t>(f)];
        if (known == 0)
            known = (*classify)(corners(f)) != Coverage::None ? 1 : 2;
        return known == 1;
    };
    const auto another_layer = [&](const WorldTriangle &t) {
        const Vec3d  normal = (t[1] - t[0]).cross(t[2] - t[0]);
        const double length = normal.norm();
        if (length < 1e-12 || outward * normal.dot(frame.to_camera) / length < 0.3)
            return false; // turned sideways or away: a side or the back of the feature in front
        const Vec3d centre = (t[0] + t[1] + t[2]) / 3.;
        const Vec2d image  = frame.to_image(centre);
        if (!grid.inside(image))
            return true;
        return frame.depth(centre) - double(grid.depth[grid.cell_of(image)]) > layer_gap;
    };

    using Entry = std::pair<double, int>;
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> frontier;
    std::vector<float>                                                  distance(static_cast<size_t>(count), std::numeric_limits<float>::max());
    std::vector<Vec3d>                                                  centres(static_cast<size_t>(count));
    std::vector<char>                                                   mask(static_cast<size_t>(count), 0);
    for (int f = 0; f < count; ++f)
        if (shown[static_cast<size_t>(f)] && meets(f)) {
            const WorldTriangle t           = corners(f);
            centres[static_cast<size_t>(f)]  = (t[0] + t[1] + t[2]) / 3.;
            distance[static_cast<size_t>(f)] = 0.f;
            mask[static_cast<size_t>(f)]     = 1;
            frontier.emplace(0., f);
        }
    while (!frontier.empty()) {
        const Entry entry = frontier.top();
        frontier.pop();
        const int f = entry.second;
        if (entry.first > double(distance[static_cast<size_t>(f)]) + 1e-6)
            continue;
        for (int side = 0; side < 3; ++side) {
            const int next = neighbors[static_cast<size_t>(f)](side);
            if (next < 0 || next >= count || shown[static_cast<size_t>(next)] || !reach[static_cast<size_t>(next)] || !meets(next))
                continue;
            const WorldTriangle t = corners(next);
            if (!mask[static_cast<size_t>(next)]) {
                if (another_layer(t))
                    continue;
                centres[static_cast<size_t>(next)] = (t[0] + t[1] + t[2]) / 3.;
            }
            const double reached = entry.first + (centres[static_cast<size_t>(next)] - centres[static_cast<size_t>(f)]).norm();
            if (reached > depth_mm || reached >= double(distance[static_cast<size_t>(next)]))
                continue;
            distance[static_cast<size_t>(next)] = static_cast<float>(reached);
            mask[static_cast<size_t>(next)]     = 1;
            frontier.emplace(reached, next);
        }
    }
    return mask;
}

// The triangles of a part a tool working on a picture may touch.
std::vector<char> picture_mask(Job &job, const Target &target, const ViewFrame &frame, const DepthGrid &grid, double depth_mm, bool connected, const Classifier *classify)
{
    const int         owner_id = grid.owner_of(target.object_idx, target.instance_idx, job.part_idx);
    std::vector<char> mask     = surface_mask(*job.volume, job.world, frame, grid, owner_id, 0.);
    if (depth_mm > 0.) {
        const std::vector<char> reach = surface_mask(*job.volume, job.world, frame, grid, owner_id, depth_mm);
        mask                          = connected ? wrap_mask(job, frame, grid, mask, reach, depth_mm, classify) : reach;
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

// Paints what a region drawn on a picture covers. make_classifier gets the frame of the picture.
json paint_on_picture(const json &arguments, const std::function<Classifier(const ViewFrame &)> &make_classifier)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas    = require_canvas(plater);
    const Target target    = target_argument(plater, arguments);
    const Paint  paint     = paint_argument(arguments);
    const double detail    = detail_argument(arguments);
    const bool   through   = bool_argument(arguments, "through", false);
    const double depth_mm  = depth_argument(arguments);
    const bool   connected = bool_argument(arguments, "connected", true);
    const bool   dry       = bool_argument(arguments, "dry_run", false);
    const std::vector<char> allowed = only_over_argument(arguments);

    size_t          plate_idx = 0;
    const ViewFrame frame     = frame_argument(plater, arguments, plate_idx);
    const Classifier classify = make_classifier(frame);

    DepthGrid grid(GridSize);
    if (!through)
        fill_depth_grid(grid, plater, plate_idx, frame);

    std::vector<Job> jobs  = make_jobs(target, paint.support);
    const int        state = dry ? unused_state(jobs) : paint.state;
    Tally            tally;
    for (Job &job : jobs) {
        std::vector<char> mask;
        if (!through)
            mask = picture_mask(job, target, frame, grid, depth_mm, connected, &classify);
        paint_job(job, state, detail, classify, through ? nullptr : &mask, allowed, tally);
    }

    PictureOptions picture;
    json           result = finish_painting(plater, canvas, target, jobs, paint, state, dry, tally, picture);
    result["plate"]       = plate_idx + 1;
    result["frame"]       = frame_json(frame, plate_idx);
    add_picture(result, plater, plate_idx, frame, arguments, picture, dry);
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
    double           depth{0.};
    Vec3d            world{Vec3d::Zero()};
};

Hit hit_argument(const DepthGrid &grid, const ViewFrame &frame, const Vec2d &point)
{
    const size_t cell = grid.cell_of(point);
    if (grid.owner[cell] < 0)
        throw ToolError("There is no object at the point [" + std::to_string(point.x()) + ", " + std::to_string(point.y()) + "] of the picture.");
    Hit hit;
    hit.owner = &grid.owners[static_cast<size_t>(grid.owner[cell])];
    hit.facet = grid.facet[cell];
    hit.depth = double(grid.depth[cell]);
    hit.world = frame.to_world(point, hit.depth);
    return hit;
}

json paint_view_fill(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas   = require_canvas(plater);
    const Target target   = target_argument(plater, arguments);
    const int    filament = filament_argument(arguments);
    const bool   dry      = bool_argument(arguments, "dry_run", false);
    const std::vector<Vec2d> seeds   = seeds_argument(arguments);
    const std::vector<char>  allowed = only_over_argument(arguments);

    std::vector<Vec2d> within;
    if (has_argument(arguments, "within"))
        within = points_argument(arguments, "within", 3);
    // Inside an outline the outline does the stopping, so the fill may cross folds.
    double angle = within.empty() ? 25. : 180.;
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
    double turn = -1.;
    if (has_argument(arguments, "max_turn_deg")) {
        turn = number_argument(arguments, "max_turn_deg");
        if (turn <= 0. || turn > 180.)
            throw ToolError("Argument \"max_turn_deg\" must be larger than 0 and at most 180.");
    }
    const bool   through   = bool_argument(arguments, "through", false);
    const double depth_mm  = depth_argument(arguments);
    const bool   connected = bool_argument(arguments, "connected", true);

    size_t          plate_idx = 0;
    const ViewFrame frame     = frame_argument(plater, arguments, plate_idx);
    DepthGrid       grid(GridSize);
    fill_depth_grid(grid, plater, plate_idx, frame);

    std::vector<Hit> hits;
    for (const Vec2d &seed : seeds) {
        const Hit hit = hit_argument(grid, frame, seed);
        if (hit.owner->object_idx != target.object_idx || std::find(target.parts.begin(), target.parts.end(), hit.owner->volume_idx) == target.parts.end())
            throw ToolError("A point of the picture is on another object or part: object " + std::to_string(hit.owner->object_idx + 1) + ", part " +
                            std::to_string(hit.owner->volume_idx + 1) + ".");
        if (!hits.empty() && hit.owner->volume_idx != hits.front().owner->volume_idx)
            throw ToolError("The points are on different parts of the object. Fill one part per call.");
        hits.push_back(hit);
    }

    std::vector<Job> jobs;
    jobs.push_back(make_job(target, hits.front().owner->volume_idx));
    Job &                       job     = jobs.front();
    Painter &                   painter = *job.painter;
    const indexed_triangle_set &its     = job.volume->mesh().its;
    const int                   count   = static_cast<int>(its.indices.size());
    const auto &                neighbors = painter.get_neighbors();
    const int                   state     = dry ? unused_state(jobs) : filament;

    // Like the other tools that work on a picture, the fill stays on the surface the picture shows.
    std::vector<char> visible;
    if (!through)
        visible = picture_mask(job, target, frame, grid, depth_mm, connected, nullptr);
    const double turn_limit = turn > 0. ? std::cos(turn * M_PI / 180.) : -2.;

    // Normal and centre of every triangle, in world space.
    std::vector<Vec3d> normals(static_cast<size_t>(count), Vec3d::Zero()), centres(static_cast<size_t>(count));
    for (int f = 0; f < count; ++f) {
        const auto &tri = its.indices[static_cast<size_t>(f)];
        const Vec3d a = job.world * its.vertices[tri(0)].cast<double>(), b = job.world * its.vertices[tri(1)].cast<double>(), c = job.world * its.vertices[tri(2)].cast<double>();
        const Vec3d normal = (b - a).cross(c - a);
        const double length = normal.norm();
        if (length > 1e-12)
            normals[static_cast<size_t>(f)] = normal / length;
        centres[static_cast<size_t>(f)] = (a + b + c) / 3.;
    }

    // -1: the triangle holds more than one colour already.
    const auto   state_of = [&painter](int f) { return painter.split(f) ? -1 : painter.state(f); };
    const double limit    = std::cos(angle * M_PI / 180.);

    std::vector<char> taken(static_cast<size_t>(count), 0);
    std::vector<int>  queue;
    for (const Hit &hit : hits) {
        if (hit.facet < 0 || hit.facet >= count)
            throw ToolError("The surface at a point could not be found.");
        if (taken[static_cast<size_t>(hit.facet)])
            continue;
        const int   seed_state = state_of(hit.facet);
        const Vec3d seed       = centres[static_cast<size_t>(hit.facet)];
        size_t      head       = queue.size();
        queue.push_back(hit.facet);
        taken[static_cast<size_t>(hit.facet)] = 1;
        for (; head < queue.size(); ++head) {
            const int f = queue[head];
            for (int side = 0; side < 3; ++side) {
                const int next = neighbors[static_cast<size_t>(f)](side);
                if (next < 0 || next >= count || taken[static_cast<size_t>(next)])
                    continue;
                if (!visible.empty() && !visible[static_cast<size_t>(next)])
                    continue;
                if (normals[static_cast<size_t>(f)].dot(normals[static_cast<size_t>(next)]) < limit)
                    continue;
                if (normals[static_cast<size_t>(hit.facet)].dot(normals[static_cast<size_t>(next)]) < turn_limit)
                    continue;
                if (radius > 0. && (centres[static_cast<size_t>(next)] - seed).norm() > radius)
                    continue;
                const int next_state = state_of(next);
                if (!allowed.empty()) {
                    if (next_state < 0 || !allowed[static_cast<size_t>(next_state)])
                        continue;
                } else if (stop_at_colour && seed_state >= 0 && next_state != seed_state)
                    continue;
                if (!within.empty() && !point_in_polygon(within, frame.to_image(centres[static_cast<size_t>(next)])))
                    continue;
                taken[static_cast<size_t>(next)] = 1;
                queue.push_back(next);
            }
        }
    }

    double area = 0.;
    for (int f : queue) {
        const auto &tri = its.indices[static_cast<size_t>(f)];
        area += triangle_area(job.world * its.vertices[tri(0)].cast<double>(), job.world * its.vertices[tri(1)].cast<double>(), job.world * its.vertices[tri(2)].cast<double>());
        painter.set_facet(f, static_cast<EnforcerBlockerType>(state));
    }

    Tally tally;
    tally.touched = queue.size();
    PictureOptions picture;
    Paint paint;
    paint.state           = filament;
    json           result = finish_painting(plater, canvas, target, jobs, paint, state, dry, tally, picture);
    result["part"]        = job.part_idx + 1;
    result["plate"]       = plate_idx + 1;
    result["frame"]       = frame_json(frame, plate_idx);
    result["area_mm2"]    = round3(area);
    if (!dry)
        result["note"] = "The fill stays on the surface the picture shows and stops at edges sharper than angle_deg, at the outline given as within, "
                         "at max_radius_mm from its point, where the surface has turned by max_turn_deg and where the colour changes. If it spread "
                         "too far use undo and try again with dry_run, which shows the area without painting.";
    add_picture(result, plater, plate_idx, frame, arguments, picture, dry);
    return result;
}

json pick_json(Plater &plater, const DepthGrid &grid, const ViewFrame &frame, const Vec2d &point)
{
    json result;
    result["point"] = json::array({round3(point.x()), round3(point.y())});
    const size_t cell = grid.cell_of(point);
    if (grid.owner[cell] < 0) {
        result["hit"] = false;
        return result;
    }
    const Hit hit = hit_argument(grid, frame, point);

    const ModelObject *object = plater.model().objects[hit.owner->object_idx];
    const ModelVolume &volume = *object->volumes[hit.owner->volume_idx];
    const indexed_triangle_set &its = volume.mesh().its;

    result["hit"]      = true;
    result["object"]   = hit.owner->object_idx + 1;
    result["name"]     = object->name;
    result["instance"] = hit.owner->instance_idx + 1;
    result["part"]     = hit.owner->volume_idx + 1;
    result["position"] = vec3_json(hit.world);
    result["depth_mm"] = round3(hit.depth);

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
    return result;
}

json view_pick(const json &arguments)
{
    Plater &                 plater = require_plater();
    const std::vector<Vec2d> points = seeds_argument(arguments);
    size_t                   plate_idx = 0;
    const ViewFrame          frame     = frame_argument(plater, arguments, plate_idx);
    DepthGrid                grid(GridSize);
    fill_depth_grid(grid, plater, plate_idx, frame);

    json result;
    if (has_argument(arguments, "points")) {
        json picks = json::array();
        for (const Vec2d &point : points)
            picks.push_back(pick_json(plater, grid, frame, point));
        result["picks"] = std::move(picks);
    } else {
        result = pick_json(plater, grid, frame, points.front());
        if (!result.at("hit").get<bool>())
            result["note"] = "There is no object at this point of the picture.";
    }
    result["plate"] = plate_idx + 1;
    result["frame"] = frame_json(frame, plate_idx);
    result["depth_note"] = "depth_mm is the distance along the viewing direction, larger is farther from the camera: two points on one "
                           "body have close values, a jump tells another body behind.";
    return result;
}

// ---- Zones: patches of one colour.

struct Zone
{
    int    state{0};
    double area{0.};
    Vec3d  centre{Vec3d::Zero()};
    size_t triangles{0};
};

struct Zones
{
    std::vector<int>    state;  // per triangle of the mesh: the slot covering most of it
    std::vector<int>    label;  // per triangle of the mesh: its zone
    std::vector<double> area;   // per triangle of the mesh, mm2
    std::vector<Zone>   zones;
};

// Splits the surface of a part into zones: joined triangles of the same colour. A triangle
// holding several colours counts with the one covering most of it.
Zones find_zones(Job &job)
{
    Painter &                   painter   = *job.painter;
    const indexed_triangle_set &its       = job.volume->mesh().its;
    const int                   count     = painter.roots();
    const auto &                neighbors = painter.get_neighbors();

    Zones result;
    result.state.resize(static_cast<size_t>(count));
    result.area.resize(static_cast<size_t>(count));
    result.label.assign(static_cast<size_t>(count), -1);
    std::vector<Vec3d> centres(static_cast<size_t>(count));
    for (int f = 0; f < count; ++f) {
        const auto &tri = its.indices[static_cast<size_t>(f)];
        const Vec3d a = job.world * its.vertices[tri(0)].cast<double>(), b = job.world * its.vertices[tri(1)].cast<double>(), c = job.world * its.vertices[tri(2)].cast<double>();
        result.state[static_cast<size_t>(f)] = painter.dominant_state(f);
        result.area[static_cast<size_t>(f)]  = triangle_area(a, b, c);
        centres[static_cast<size_t>(f)]      = (a + b + c) / 3.;
    }

    std::vector<int> queue;
    for (int first = 0; first < count; ++first) {
        if (result.label[static_cast<size_t>(first)] >= 0)
            continue;
        const int id = static_cast<int>(result.zones.size());
        Zone      zone;
        zone.state = result.state[static_cast<size_t>(first)];
        Vec3d sum  = Vec3d::Zero();
        queue.assign(1, first);
        result.label[static_cast<size_t>(first)] = id;
        for (size_t head = 0; head < queue.size(); ++head) {
            const int    f = queue[head];
            const double a = result.area[static_cast<size_t>(f)];
            zone.area += a;
            sum += centres[static_cast<size_t>(f)] * a;
            ++zone.triangles;
            for (int side = 0; side < 3; ++side) {
                const int next = neighbors[static_cast<size_t>(f)](side);
                if (next < 0 || next >= count || result.label[static_cast<size_t>(next)] >= 0 || result.state[static_cast<size_t>(next)] != zone.state)
                    continue;
                result.label[static_cast<size_t>(next)] = id;
                queue.push_back(next);
            }
        }
        zone.centre = zone.area > 1e-12 ? Vec3d(sum / zone.area) : centres[static_cast<size_t>(first)];
        result.zones.push_back(zone);
    }
    return result;
}

struct Cleaning
{
    size_t removed{0};
    size_t kept{0};
    double area{0.};
    json   examples = json::array();
};

// Gives every zone smaller than largest the colour most of its border touches, counting only
// zones that stay. paint_with at 0 or above paints the removed zones with that slot instead,
// for a dry run.
void remove_small_zones(Job &job, double largest, const std::vector<char> &allowed, int paint_with, Cleaning &cleaning)
{
    const Zones zones     = find_zones(job);
    const auto &neighbors = job.painter->get_neighbors();
    const int   count     = job.painter->roots();
    const auto  tiny      = [&](int zone) {
        const Zone &z = zones.zones[static_cast<size_t>(zone)];
        return z.area < largest && (allowed.empty() || allowed[static_cast<size_t>(z.state)]);
    };

    std::map<int, std::map<int, int>> votes;
    for (int f = 0; f < count; ++f) {
        const int zone = zones.label[static_cast<size_t>(f)];
        if (!tiny(zone))
            continue;
        for (int side = 0; side < 3; ++side) {
            const int next = neighbors[static_cast<size_t>(f)](side);
            if (next < 0 || next >= count)
                continue;
            const int other = zones.label[static_cast<size_t>(next)];
            if (other != zone && !tiny(other))
                ++votes[zone][zones.state[static_cast<size_t>(next)]];
        }
    }
    std::vector<int> new_state(zones.zones.size(), -1);
    for (size_t zone = 0; zone < zones.zones.size(); ++zone) {
        if (!tiny(static_cast<int>(zone)))
            continue;
        const auto found = votes.find(static_cast<int>(zone));
        if (found == votes.end()) {
            ++cleaning.kept;
            continue;
        }
        int best = -1, best_votes = 0;
        for (const auto &vote : found->second)
            if (vote.second > best_votes) {
                best       = vote.first;
                best_votes = vote.second;
            }
        new_state[zone] = best;
        ++cleaning.removed;
        cleaning.area += zones.zones[zone].area;
        if (cleaning.examples.size() < 20)
            cleaning.examples.push_back(json{{"part", job.part_idx + 1},
                                             {"filament", zones.zones[zone].state},
                                             {"becomes", best},
                                             {"area_mm2", round3(zones.zones[zone].area)},
                                             {"position", vec3_json(zones.zones[zone].centre)}});
    }
    for (int f = 0; f < count; ++f) {
        const int to = new_state[static_cast<size_t>(zones.label[static_cast<size_t>(f)])];
        if (to >= 0)
            job.painter->set_facet(f, static_cast<EnforcerBlockerType>(paint_with >= 0 ? paint_with : to));
    }
}

json paint_despeckle(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas = require_canvas(plater);
    const Target target = target_argument(plater, arguments);
    const bool   dry    = bool_argument(arguments, "dry_run", false);
    const std::vector<char> allowed = only_over_argument(arguments);

    double largest = 2.;
    if (has_argument(arguments, "max_area_mm2")) {
        largest = number_argument(arguments, "max_area_mm2");
        if (largest <= 0. || largest > 10000.)
            throw ToolError("Argument \"max_area_mm2\" must be larger than 0 and at most 10000.");
    }

    std::vector<Job> jobs      = make_jobs(target);
    const int        dry_state = dry ? unused_state(jobs) : -1;
    Cleaning         cleaning;
    for (Job &job : jobs)
        if (!job.volume->mmu_segmentation_facets.empty())
            remove_small_zones(job, largest, allowed, dry_state, cleaning);

    bool changed = false;
    if (!dry && cleaning.removed > 0) {
        plater.take_snapshot("Color Painting");
        for (Job &job : jobs)
            changed |= job.volume->mmu_segmentation_facets.set(*job.painter);
        if (changed)
            refresh_after_paint(plater, canvas, target.object_idx);
    }
    json result;
    result["object"]        = target.object_idx + 1;
    result["max_area_mm2"]  = largest;
    result["zones_removed"] = cleaning.removed;
    result["area_mm2"]      = round3(cleaning.area);
    result["zones_left"]    = cleaning.kept;
    result["examples"]      = std::move(cleaning.examples);
    result["dry_run"]       = dry;
    result["changed"]       = changed;
    result["note"]          = "A removed zone took the colour most of its border touches; filament 0 is surface that is not painted. zones_left are small "
                              "zones touching only other small zones. Smooth the borders with paint_smooth.";
    if (dry || bool_argument(arguments, "return_image", false)) {
        PictureOptions picture;
        if (dry)
            add_overlays(jobs, dry_state, picture);
        size_t          plate_idx = 0;
        const ViewFrame frame     = object_frame(plater, arguments, target, plate_idx);
        result["plate"]           = plate_idx + 1;
        result["frame"]           = frame_json(frame, plate_idx);
        add_picture(result, plater, plate_idx, frame, arguments, picture, dry);
    }
    return result;
}

json paint_smooth(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    GLCanvas3D & canvas = require_canvas(plater);
    const Target target = target_argument(plater, arguments);
    const bool   dry    = bool_argument(arguments, "dry_run", false);
    const std::vector<char> allowed = only_over_argument(arguments);

    double radius = 1.;
    if (has_argument(arguments, "radius_mm")) {
        radius = number_argument(arguments, "radius_mm");
        if (radius < 0.1 || radius > 10.)
            throw ToolError("Argument \"radius_mm\" must be between 0.1 and 10.");
    }

    double clean_below = radius * radius;
    if (has_argument(arguments, "clean_below_mm2")) {
        clean_below = number_argument(arguments, "clean_below_mm2");
        if (clean_below < 0. || clean_below > 100.)
            throw ToolError("Argument \"clean_below_mm2\" must be between 0 and 100.");
    }

    std::vector<Job> jobs      = make_jobs(target);
    const int        dry_state = dry ? unused_state(jobs) : 0;
    Cleaning         cleaning;
    size_t           changed_triangles = 0, too_large = 0;
    double           area = 0.;
    for (Job &job : jobs) {
        if (job.volume->mmu_segmentation_facets.empty())
            continue;
        Painter &                   painter   = *job.painter;
        const indexed_triangle_set &its       = job.volume->mesh().its;
        const int                   count     = painter.roots();
        const auto &                neighbors = painter.get_neighbors();

        std::vector<int>    state(static_cast<size_t>(count));
        std::vector<double> size(static_cast<size_t>(count)), longest(static_cast<size_t>(count));
        std::vector<Vec3d>  centres(static_cast<size_t>(count));
        for (int f = 0; f < count; ++f) {
            const auto &tri = its.indices[static_cast<size_t>(f)];
            const Vec3d a = job.world * its.vertices[tri(0)].cast<double>(), b = job.world * its.vertices[tri(1)].cast<double>(), c = job.world * its.vertices[tri(2)].cast<double>();
            state[static_cast<size_t>(f)]   = painter.dominant_state(f);
            size[static_cast<size_t>(f)]    = triangle_area(a, b, c);
            longest[static_cast<size_t>(f)] = std::max({(b - a).norm(), (c - b).norm(), (a - c).norm()});
            centres[static_cast<size_t>(f)] = (a + b + c) / 3.;
        }

        // Every triangle on a border between colours takes the colour that covers most of the
        // surface within the radius around it. All decisions are taken on the painting as it was.
        std::vector<int> decided(static_cast<size_t>(count), -1), stamp(static_cast<size_t>(count), -1), queue;
        for (int f = 0; f < count; ++f) {
            const int own    = state[static_cast<size_t>(f)];
            bool      border = painter.split(f);
            for (int side = 0; side < 3 && !border; ++side) {
                const int next = neighbors[static_cast<size_t>(f)](side);
                border         = next >= 0 && next < count && state[static_cast<size_t>(next)] != own;
            }
            if (!border || (!allowed.empty() && !allowed[static_cast<size_t>(own)]))
                continue;
            // A triangle larger than the radius is left alone: recolouring it whole would move the border by more than asked.
            if (longest[static_cast<size_t>(f)] > 2. * radius) {
                ++too_large;
                continue;
            }
            std::array<double, StateHighest + 1> votes{};
            queue.assign(1, f);
            stamp[static_cast<size_t>(f)] = f;
            for (size_t head = 0; head < queue.size(); ++head) {
                const int at = queue[head];
                votes[static_cast<size_t>(state[static_cast<size_t>(at)])] += size[static_cast<size_t>(at)];
                for (int side = 0; side < 3; ++side) {
                    const int next = neighbors[static_cast<size_t>(at)](side);
                    if (next < 0 || next >= count || stamp[static_cast<size_t>(next)] == f || (centres[static_cast<size_t>(next)] - centres[static_cast<size_t>(f)]).norm() > radius)
                        continue;
                    stamp[static_cast<size_t>(next)] = f;
                    queue.push_back(next);
                }
            }
            const int winner = static_cast<int>(std::max_element(votes.begin(), votes.end()) - votes.begin());
            if (winner != own || painter.split(f))
                decided[static_cast<size_t>(f)] = winner;
        }
        for (int f = 0; f < count; ++f) {
            const int to = decided[static_cast<size_t>(f)];
            if (to < 0)
                continue;
            if (to != state[static_cast<size_t>(f)]) {
                ++changed_triangles;
                area += size[static_cast<size_t>(f)];
                painter.set_facet(f, static_cast<EnforcerBlockerType>(dry ? dry_state : to));
            } else if (!dry)
                painter.set_facet(f, static_cast<EnforcerBlockerType>(to));
        }
        // The votes leave crumbs behind: zones smaller than the smoothing itself go at once.
        if (!dry && clean_below > 0.)
            remove_small_zones(job, clean_below, allowed, -1, cleaning);
    }

    bool changed = false;
    if (!dry) {
        plater.take_snapshot("Color Painting");
        for (Job &job : jobs)
            changed |= job.volume->mmu_segmentation_facets.set(*job.painter);
        if (changed)
            refresh_after_paint(plater, canvas, target.object_idx);
    }
    json result;
    result["object"]            = target.object_idx + 1;
    result["radius_mm"]         = radius;
    result["triangles_changed"] = changed_triangles;
    result["area_mm2"]          = round3(area);
    result["triangles_skipped_as_large"] = too_large;
    result["crumbs_removed"]             = cleaning.removed;
    result["dry_run"]           = dry;
    result["changed"]           = changed;
    result["note"]              = "Border triangles took the colour covering most of the surface within radius_mm, and pieces of cut triangles were joined: "
                                  "the border now follows the edges of the mesh. On a coarse mesh little changes, see triangles_skipped_as_large. Repeat "
                                  "for a stronger effect; details narrower than the radius shrink.";
    if (dry || bool_argument(arguments, "return_image", false)) {
        PictureOptions picture;
        if (dry)
            add_overlays(jobs, dry_state, picture);
        size_t          plate_idx = 0;
        const ViewFrame frame     = object_frame(plater, arguments, target, plate_idx);
        result["plate"]           = plate_idx + 1;
        result["frame"]           = frame_json(frame, plate_idx);
        add_picture(result, plater, plate_idx, frame, arguments, picture, dry);
    }
    return result;
}

// Tells where an object hangs over, before slicing.
json support_check(const json &arguments)
{
    Plater &     plater = require_plater();
    const Target target = target_argument(plater, arguments);

    double angle = support_threshold_angle();
    if (has_argument(arguments, "overhang_angle_deg")) {
        angle = number_argument(arguments, "overhang_angle_deg");
        if (angle < 1. || angle > 89.)
            throw ToolError("Argument \"overhang_angle_deg\" must be between 1 and 89.");
    }
    const double limit = std::cos(angle * M_PI / 180.);

    struct Patch
    {
        size_t part{0};
        double area{0.};
        double lowest{0.};
        Vec3d  centre{Vec3d::Zero()};
    };
    std::vector<Patch> patches;
    double             total = 0.;
    bool               painted = false;
    for (size_t part_idx : target.parts) {
        const ModelVolume &volume = *target.object->volumes[part_idx];
        painted |= !volume.supported_facets.empty();
        if (volume.mesh().its.indices.empty())
            continue;
        Job                         job       = make_job(target, part_idx);
        const indexed_triangle_set &its       = volume.mesh().its;
        const int                   count     = job.painter->roots();
        const auto &                neighbors = job.painter->get_neighbors();
        const double                outward   = job.world.linear().determinant() < 0. ? -1. : 1.;

        std::vector<char>   hangs(static_cast<size_t>(count), 0);
        std::vector<double> size(static_cast<size_t>(count)), low(static_cast<size_t>(count));
        std::vector<Vec3d>  centres(static_cast<size_t>(count));
        for (int f = 0; f < count; ++f) {
            const auto &tri = its.indices[static_cast<size_t>(f)];
            const Vec3d a = job.world * its.vertices[tri(0)].cast<double>(), b = job.world * its.vertices[tri(1)].cast<double>(), c = job.world * its.vertices[tri(2)].cast<double>();
            const Vec3d  normal = (b - a).cross(c - a);
            const double length = normal.norm();
            size[static_cast<size_t>(f)]    = 0.5 * length;
            low[static_cast<size_t>(f)]     = std::min({a.z(), b.z(), c.z()});
            centres[static_cast<size_t>(f)] = (a + b + c) / 3.;
            // Looking down more steeply than the angle, and not lying on the plate.
            hangs[static_cast<size_t>(f)] = length > 1e-12 && -outward * normal.z() / length > limit && low[static_cast<size_t>(f)] > 0.3 ? 1 : 0;
        }
        std::vector<char> seen(static_cast<size_t>(count), 0);
        std::vector<int>  queue;
        for (int first = 0; first < count; ++first) {
            if (!hangs[static_cast<size_t>(first)] || seen[static_cast<size_t>(first)])
                continue;
            Patch patch;
            patch.part   = part_idx;
            patch.lowest = low[static_cast<size_t>(first)];
            Vec3d sum    = Vec3d::Zero();
            queue.assign(1, first);
            seen[static_cast<size_t>(first)] = 1;
            for (size_t head = 0; head < queue.size(); ++head) {
                const int f = queue[head];
                patch.area += size[static_cast<size_t>(f)];
                patch.lowest = std::min(patch.lowest, low[static_cast<size_t>(f)]);
                sum += centres[static_cast<size_t>(f)] * size[static_cast<size_t>(f)];
                for (int side = 0; side < 3; ++side) {
                    const int next = neighbors[static_cast<size_t>(f)](side);
                    if (next < 0 || next >= count || seen[static_cast<size_t>(next)] || !hangs[static_cast<size_t>(next)])
                        continue;
                    seen[static_cast<size_t>(next)] = 1;
                    queue.push_back(next);
                }
            }
            if (patch.area > 1e-9)
                patch.centre = sum / patch.area;
            total += patch.area;
            patches.push_back(patch);
        }
    }
    std::sort(patches.begin(), patches.end(), [](const Patch &l, const Patch &r) { return l.area > r.area; });

    json listed = json::array();
    for (size_t i = 0; i < patches.size() && i < IslandsListed; ++i)
        listed.push_back(json{{"part", patches[i].part + 1},
                              {"area_mm2", round3(patches[i].area)},
                              {"lowest_z", round3(patches[i].lowest)},
                              {"position", vec3_json(patches[i].centre)}});

    const auto setting = [&target](const char *key) {
        const ConfigOption *option = target.object->config.option(key);
        std::string         from   = "object";
        if (option == nullptr) {
            option = wxGetApp().preset_bundle->prints.get_edited_preset().config.option(key);
            from   = "process";
        }
        return option == nullptr ? json(nullptr) : json{{"value", option->serialize()}, {"from", from}};
    };

    json result;
    result["object"]             = target.object_idx + 1;
    result["overhang_angle_deg"] = round3(angle);
    result["overhang_mm2"]       = round3(total);
    result["overhang_patches"]   = patches.size();
    result["largest_patches"]    = std::move(listed);
    result["support_painted"]    = painted;
    result["settings"]           = json{{"enable_support", setting("enable_support")},
                                        {"support_type", setting("support_type")},
                                        {"support_threshold_angle", setting("support_threshold_angle")}};
    result["note"] = "overhang_mm2 is the surface that looks down at less than overhang_angle_deg from the plate and does not lie on it, measured on "
                     "the model in its present orientation; it does not know about bridges, which print without supports over short spans. "
                     "view_render with overhangs shows it. To decide: slice and read process_warnings of slice_result, turn supports on with "
                     "config_set, force or block them with the support argument of the painting tools, or turn the object.";
    if (bool_argument(arguments, "return_image", false)) {
        PictureOptions picture;
        picture.colours            = false;
        picture.overhangs          = true;
        picture.overhang_angle_deg = angle;
        json described             = arguments;
        if (!has_argument(arguments, "frame") && !has_argument(arguments, "view") && !has_argument(arguments, "elevation_deg"))
            described["elevation_deg"] = -25;
        size_t          plate_idx = 0;
        const ViewFrame frame     = object_frame(plater, described, target, plate_idx);
        result["plate"]           = plate_idx + 1;
        result["frame"]           = frame_json(frame, plate_idx);
        add_picture(result, plater, plate_idx, frame, arguments, picture, false);
    }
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

    const bool support = bool_argument(arguments, "support", false);
    const auto data    = [support](ModelVolume &volume) -> FacetsAnnotation & { return support ? volume.supported_facets : volume.mmu_segmentation_facets; };

    bool painted = false;
    for (size_t part_idx : target.parts)
        painted |= !data(*target.object->volumes[part_idx]).empty();
    if (painted) {
        plater.take_snapshot("Reset selection");
        for (size_t part_idx : target.parts)
            data(*target.object->volumes[part_idx]).reset();
        refresh_after_paint(plater, canvas, target.object_idx);
    }
    return json{{"object", target.object_idx + 1}, {"cleared", support ? "support painting" : "colour painting"}, {"changed", painted}};
}

json paint_info(const json &arguments)
{
    Plater &     plater = require_plater();
    const Target target = target_argument(plater, arguments);
    const bool   islands = bool_argument(arguments, "islands", false);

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
        if (!volume.supported_facets.empty()) {
            std::vector<indexed_triangle_set> marks;
            volume.supported_facets.get_facets(volume, marks);
            const auto mark_area = [&](size_t state) {
                double area = 0.;
                if (state < marks.size())
                    for (const auto &tri : marks[state].indices)
                        area += triangle_area(world * marks[state].vertices[tri(0)].cast<double>(), world * marks[state].vertices[tri(1)].cast<double>(),
                                              world * marks[state].vertices[tri(2)].cast<double>());
                return round3(area);
            };
            item["support_painted"] = json{{"enforce_mm2", mark_area(1)}, {"block_mm2", mark_area(2)}};
        }

        if (islands && !its.indices.empty()) {
            Job         job   = make_job(target, part_idx);
            const Zones zones = find_zones(job);
            std::map<int, size_t> per_slot;
            std::vector<size_t>   order(zones.zones.size());
            for (size_t i = 0; i < zones.zones.size(); ++i) {
                ++per_slot[zones.zones[i].state];
                order[i] = i;
            }
            std::sort(order.begin(), order.end(), [&zones](size_t l, size_t r) { return zones.zones[l].area < zones.zones[r].area; });
            json counts = json::array();
            for (const auto &entry : per_slot)
                counts.push_back(json{{"filament", entry.first}, {"zones", entry.second}});
            json smallest = json::array();
            for (size_t i = 0; i < order.size() && i < IslandsListed; ++i) {
                const Zone &zone = zones.zones[order[i]];
                smallest.push_back(json{{"filament", zone.state}, {"area_mm2", round3(zone.area)}, {"triangles", zone.triangles}, {"position", vec3_json(zone.centre)}});
            }
            item["zones"]          = std::move(counts);
            item["smallest_zones"] = std::move(smallest);
        }
        parts.push_back(std::move(item));
    }
    json result = json{{"object", target.object_idx + 1},
                       {"parts", std::move(parts)},
                       {"note", "Unpainted surface is printed with the filament of the object or part, see object_info."}};
    if (islands)
        result["zones_note"] = "A zone is a joined patch of one colour; filament 0 is surface that is not painted. Many zones of a slot, or very small "
                               "ones, are stains: look at their position with view_render, remove them with paint_despeckle.";
    return result;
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
                                        {"description", "How far the painting goes beyond the surface the picture shows, in mm. Default 0: only that "
                                                        "surface. It wraps around what is shown: it follows the surface for at most this far, so 1 to 3 "
                                                        "closes folds and a value above the thickness of an arm paints its back as well, and it does not "
                                                        "step onto another layer of the model lying behind, such as the body behind a fist."}};
    const json through_property  = json{{"type", "boolean"}, {"description", "Paint everything behind as well, with no limit. Default false."}};
    const json connected_property = json{{"type", "boolean"},
                                         {"description", "False turns the wrapping of depth_mm off: everything within depth_mm behind the shown surface is "
                                                         "painted, whatever it belongs to. Default true."}};
    const json only_property     = json{{"type", "array"}, {"items", json{{"type", "integer"}, {"minimum", 0}}}, {"minItems", 1},
                                        {"description", "Paint only where the surface has one of these filament slots now; 0 stands for surface that is "
                                                        "not painted. Example: filament 1 with only_over [4] turns what is slot 4 inside the area back into "
                                                        "slot 1 and touches nothing else. Use it to remove halos and stripes next to another colour."}};
    const json dry_property      = json{{"type", "boolean"},
                                        {"description", "Change nothing: answer with area_mm2, the surface that would be painted, and with a picture that "
                                                        "shows it in vivid green. Default false."}};
    const json support_property  = json{{"type", "string"}, {"enum", json::array({"enforce", "block", "none"})},
                                        {"description", "Instead of filament: paint supports, like the Support Painting tool. enforce asks for supports "
                                                        "under the area, block forbids them, none removes the mark."}};
    const std::string picture_note = std::string(" The picture is described as for view_render: pass the frame object it returned, or the same "
                                                 "plate, view, azimuth_deg, elevation_deg, focus and zoom. ");

    // Arguments shared by the tools that paint on a picture.
    const auto picture_schema = [&](json properties, json required) {
        properties["object"]       = object_property;
        properties["part"]         = part_property;
        properties["instance"]     = instance_property;
        properties["filament"]     = filament_property;
        properties["return_image"] = image_property;
        properties["only_over"]    = only_property;
        properties["dry_run"]      = dry_property;
        add_view_properties(properties);
        return make_schema(std::move(properties), std::move(required));
    };

    registry.add(Tool{
        "paint_info",
        "Tells how the surface of an object is painted: for every model part its number of triangles, its surface in mm2 and "
        "the surface painted with each filament slot. With islands true it also counts the zones, the separate patches, of every "
        "slot and lists the smallest ones with their position in mm: that is where stains are left. Painted supports are "
        "reported as support_painted. Read-only.",
        make_schema(json{{"object", object_property}, {"part", part_property}, {"instance", instance_property}, {"islands", json{{"type", "boolean"}}}},
                    json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_info(arguments); }); }});

    {
        json properties = json{{"object", object_property},
                               {"part", part_property},
                               {"instance", instance_property},
                               {"filament", filament_property},
                               {"support", support_property},
                               {"shape", json{{"type", "string"}, {"enum", json::array({"all", "height", "box", "sphere", "cylinder"})}}},
                               {"z_min", json{{"type", "number"}}},
                               {"z_max", json{{"type", "number"}}},
                               {"min", vec3_property},
                               {"max", vec3_property},
                               {"center", vec3_property},
                               {"radius", json{{"type", "number"}}},
                               {"from", vec3_property},
                               {"to", vec3_property},
                               {"facing", vec3_property},
                               {"facing_angle_deg", json{{"type", "number"}}},
                               {"only_over", only_property},
                               {"dry_run", dry_property},
                               {"return_image", image_property},
                               {"detail_mm", detail_property}};
        add_view_properties(properties);
        registry.add(Tool{
            "paint_shape",
            "Paints the surface of an object with a filament slot, like the Color Painting tool, inside a shape given in world "
            "coordinates in mm (the coordinates object_info and view_pick report; z is the height above the plate): all (the whole "
            "surface), height (between z_min and z_max), box (between the corners min and max), sphere (center and radius) or "
            "cylinder (everything within radius of the line from one point to another, with flat ends at the two points: a band "
            "around an arm or a leg as long as the line, with a clean edge all the way round; take the two points with view_pick "
            "and give a radius larger than the limb is thick). "
            "With facing, only faces turned towards that direction are painted, within facing_angle_deg (default 45): [0, 0, 1] "
            "is upwards. With support in place of filament it paints supports. Triangles crossed by the edge of the shape are "
            "cut finer, down to detail_mm. Later painting covers earlier painting. dry_run and return_image answer with a "
            "picture, framed on the object unless a view or frame is given. Can be undone.",
            make_schema(std::move(properties), json::array({"object", "shape"})),
            [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_shape(arguments); }); }});
    }

    registry.add(Tool{
        "paint_view_polygon",
        "Paints with a filament slot the part of an object that lies inside a polygon drawn on a picture from view_render." + picture_note +
            "By default only the surface the picture shows is painted; depth_mm wraps around it and through paints everything "
            "behind. only_over limits the painting to surface of given colours; dry_run shows the area without painting. With "
            "support in place of filament it paints supports. Triangles crossed by the outline are cut finer, down to "
            "detail_mm. Can be undone.",
        picture_schema(json{{"polygon", json{{"type", "array"}, {"items", point_property}, {"minItems", 3}, {"maxItems", PolygonPointsHighest},
                                             {"description", "Outline as [x, y] points in order, fractions of the picture."}}},
                            {"support", support_property},
                            {"depth_mm", depth_property},
                            {"connected", connected_property},
                            {"through", through_property},
                            {"detail_mm", detail_property}},
                       json::array({"object", "polygon"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_polygon(arguments); }); }});

    registry.add(Tool{
        "paint_view_stroke",
        "Paints with a filament slot along a line drawn on a picture from view_render, like a brush stroke: points is the line "
        "as [x, y] fractions of the picture, one point for a dot, and width_mm its width on the object. Good for borders, thin "
        "bands and touching up." + picture_note + "depth_mm, connected, through, only_over, dry_run, support and detail_mm work as for paint_view_polygon. Can be undone.",
        picture_schema(json{{"points", json{{"type", "array"}, {"items", point_property}, {"minItems", 1}, {"maxItems", PolygonPointsHighest}}},
                            {"width_mm", json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 200}}},
                            {"support", support_property},
                            {"depth_mm", depth_property},
                            {"connected", connected_property},
                            {"through", through_property},
                            {"detail_mm", detail_property}},
                       json::array({"object", "points", "width_mm"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_stroke(arguments); }); }});

    registry.add(Tool{
        "paint_view_fill",
        "Paints with a filament slot the area around one point of a picture from view_render, or around several given as points: "
        "it starts on the surface shown there and spreads from triangle to triangle while the angle between neighbours stays "
        "below angle_deg, within max_radius_mm of its point if given, and, unless stop_at_colour is false, only over surface of "
        "the colour found at the point (or of the colours in only_over). It stays on the surface the picture shows; depth_mm "
        "and through work as for paint_view_polygon. With within, an outline drawn on the picture, the fill never leaves the "
        "outline, and angle_deg defaults to 180 instead of 25: this is the sure way on smooth models, where no angle fits. "
        "max_turn_deg stops it where the surface has turned that far from the direction it faces at the point, which holds it "
        "on one side of a rounded shape. Whole triangles are painted. Try it with dry_run first; view_render with edges shows "
        "where a given angle_deg stops." + picture_note + "Can be undone.",
        picture_schema(json{{"point", point_property},
                            {"points", json{{"type", "array"}, {"items", point_property}, {"minItems", 1}, {"maxItems", PolygonPointsHighest},
                                            {"description", "Several starting points instead of point, all on one part."}}},
                            {"angle_deg", json{{"type", "number"}}},
                            {"max_radius_mm", json{{"type", "number"}}},
                            {"max_turn_deg", json{{"type", "number"}}},
                            {"depth_mm", depth_property},
                            {"connected", connected_property},
                            {"through", through_property},
                            {"stop_at_colour", json{{"type", "boolean"}, {"description", "Do not spread over surface of another colour. Default true."}}},
                            {"within", json{{"type", "array"}, {"items", point_property}, {"minItems", 3}, {"maxItems", PolygonPointsHighest},
                                            {"description", "Outline as [x, y] points on the picture that the fill must stay inside."}}}},
                       json::array({"object", "filament"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_view_fill(arguments); }); }});

    {
        json properties = json{{"point", point_property},
                               {"points", json{{"type", "array"}, {"items", point_property}, {"minItems", 1}, {"maxItems", PolygonPointsHighest},
                                               {"description", "Several positions instead of point; the answer then holds picks, one per position."}}}};
        add_view_properties(properties);
        registry.add(Tool{
            "view_pick",
            "Tells what a picture from view_render shows at one point: the object, instance and part, the position on the surface "
            "in world coordinates in mm, the direction the surface faces, the filament slot it is printed with there (painted "
            "or not), and depth_mm, the distance along the viewing direction: a jump of depth_mm between two points tells "
            "they are on different bodies." + picture_note + "Read-only.",
            make_schema(std::move(properties)),
            [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return view_pick(arguments); }); }});
    }

    registry.add(Tool{
        "paint_replace",
        "Repaints everything painted with one filament slot with another: from is the slot to replace, or 0 for the surface "
        "that is not painted yet; filament is the new slot. Can be undone.",
        make_schema(json{{"object", object_property}, {"part", part_property}, {"from", json{{"type", "integer"}, {"minimum", 0}}}, {"filament", filament_property}},
                    json::array({"object", "filament"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_replace(arguments); }); }});

    {
        json properties = json{{"object", object_property},
                               {"part", part_property},
                               {"instance", instance_property},
                               {"max_area_mm2", json{{"type", "number"}}},
                               {"only_over", only_property},
                               {"dry_run", dry_property},
                               {"return_image", image_property}};
        add_view_properties(properties);
        registry.add(Tool{
            "paint_despeckle",
            "Cleans the colour painting of an object: every zone, a joined patch of one colour, smaller than max_area_mm2 "
            "(default 2) takes the colour most of its border touches. only_over limits it to zones of given slots, 0 being "
            "surface left unpainted. dry_run only counts and lists them and shows them in a picture, framed on the object "
            "unless a view or frame is given. Small details painted on purpose, such as eyes, go too if they are below the "
            "size: check with dry_run or paint_info islands first. Can be undone.",
            make_schema(std::move(properties), json::array({"object"})),
            [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_despeckle(arguments); }); }});
    }

    {
        json properties = json{{"object", object_property},
                               {"part", part_property},
                               {"instance", instance_property},
                               {"radius_mm", json{{"type", "number"}, {"minimum", 0.1}, {"maximum", 10}, {"description", "Default 1."}}},
                               {"clean_below_mm2", json{{"type", "number"}, {"minimum", 0},
                                                        {"description", "Zones smaller than this left behind by the smoothing are removed at once, as "
                                                                        "paint_despeckle does. Default: radius_mm squared. 0 keeps them."}}},
                               {"only_over", only_property},
                               {"dry_run", dry_property},
                               {"return_image", image_property}};
        add_view_properties(properties);
        registry.add(Tool{
            "paint_smooth",
            "Smooths the jagged borders between colours of an object: every triangle on a border takes the colour that covers "
            "most of the surface within radius_mm around it. only_over limits it to triangles of given slots. dry_run shows "
            "in a picture what would change. Works on whole triangles, so it suits fine meshes; details narrower than the "
            "radius shrink. Can be undone.",
            make_schema(std::move(properties), json::array({"object"})),
            [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_smooth(arguments); }); }});
    }

    {
        json properties = json{{"object", object_property},
                               {"part", part_property},
                               {"instance", instance_property},
                               {"overhang_angle_deg", json{{"type", "number"}, {"description", "Default: support_threshold_angle of the process settings."}}},
                               {"return_image", json{{"type", "boolean"}, {"description", "Also return a picture from below with the overhangs in orange."}}}};
        add_view_properties(properties);
        registry.add(Tool{
            "support_check",
            "Tells, before slicing, where an object hangs over in its present orientation: the surface that looks down at less "
            "than overhang_angle_deg from the plate, the largest such patches with their position, the support settings in "
            "force and whether supports are painted on it. Use it to decide whether to enable supports, to force or block "
            "them with the support argument of the painting tools, or to turn the object. Read-only.",
            make_schema(std::move(properties), json::array({"object"})),
            [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return support_check(arguments); }); }});
    }

    registry.add(Tool{
        "paint_clear",
        "Removes all colour painting from an object, or from one part of it. The surface is then printed with the filament "
        "of the object or part again. With support true it removes the support painting instead. Can be undone.",
        make_schema(json{{"object", object_property}, {"part", part_property}, {"support", json{{"type", "boolean"}}}}, json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return paint_clear(arguments); }); }});
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
