#include "slic3r/GUI/I18N.hpp"

#include "McpView.hpp"
#include "McpAppHelpers.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include <boost/beast/core/detail/base64.hpp>

#include "miniz.h"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Tesselate.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

const char *const ViewHelp =
    "The picture is drawn without perspective. Choose the direction with view (front, rear, left, right, top, bottom, iso, iso_2, "
    "iso_3, iso_4; default iso) or with azimuth_deg and elevation_deg: azimuth 0 looks at the front, 90 at the right side, 180 at "
    "the rear, 270 at the left side; elevation 0 is level, 90 looks straight down, negative looks from below. The picture is "
    "framed on the objects of the plate, or on one object with focus. zoom [x0, y0, x1, y1] enlarges a rectangle of that picture, "
    "given as fractions from its top left corner. Positions on a picture are fractions too: [0, 0] is the top left corner, "
    "[1, 1] the bottom right corner.";

namespace {

constexpr double FrameMargin  = 1.08;
constexpr double ExtentLowest = 0.5;
constexpr double Pi           = 3.14159265358979323846;

struct NamedView
{
    const char *name;
    double      azimuth;
    double      elevation;
};

const NamedView NamedViews[] = {{"front", 0., 0.},   {"right", 90., 0.},  {"rear", 180., 0.},  {"left", 270., 0.}, {"top", 0., 90.},
                                {"bottom", 0., -90.}, {"iso", 35., 30.},   {"iso_2", 125., 30.}, {"iso_3", 215., 30.}, {"iso_4", 305., 30.}};

void set_direction(ViewFrame &frame, double azimuth, double elevation)
{
    const double a  = azimuth * Pi / 180.;
    const double e  = elevation * Pi / 180.;
    frame.azimuth   = azimuth;
    frame.elevation = elevation;
    frame.right     = Vec3d(std::cos(a), std::sin(a), 0.);
    frame.to_camera = Vec3d(std::cos(e) * std::sin(a), -std::cos(e) * std::cos(a), std::sin(e));
    frame.up        = frame.to_camera.cross(frame.right).normalized();
}

double finite_number(const json &value, const char *what)
{
    if (!value.is_number())
        throw ToolError(std::string(what) + " must be a number.");
    const double number = value.get<double>();
    if (!std::isfinite(number))
        throw ToolError(std::string(what) + " must be a finite number.");
    return number;
}

bool on_plate(PartPlateList &plates, size_t object_idx, size_t instance_idx, size_t plate_idx)
{
    const int home = plates.find_instance_belongs(static_cast<int>(object_idx), static_cast<int>(instance_idx));
    if (home >= 0)
        return home == static_cast<int>(plate_idx);
    // Partly outside every plate: show it with the plate it overlaps.
    PartPlate *plate = plates.get_plate(static_cast<int>(plate_idx));
    return plate != nullptr && plate->intersect_instance(static_cast<int>(object_idx), static_cast<int>(instance_idx));
}

// Calls back with every model part standing on the plate.
template<class Visitor> void for_each_part(Plater &plater, size_t plate_idx, int only_object, Visitor visit)
{
    const Model &  model  = plater.model();
    PartPlateList &plates = plater.get_partplate_list();
    for (size_t object_idx = 0; object_idx < model.objects.size(); ++object_idx) {
        const ModelObject *object = model.objects[object_idx];
        if (object == nullptr || (only_object >= 0 && static_cast<size_t>(only_object) != object_idx))
            continue;
        for (size_t instance_idx = 0; instance_idx < object->instances.size(); ++instance_idx) {
            const ModelInstance *instance = object->instances[instance_idx];
            if (instance == nullptr)
                continue;
            if (only_object < 0 && !on_plate(plates, object_idx, instance_idx, plate_idx))
                continue;
            for (size_t volume_idx = 0; volume_idx < object->volumes.size(); ++volume_idx) {
                const ModelVolume *volume = object->volumes[volume_idx];
                if (volume == nullptr || !volume->is_model_part())
                    continue;
                visit(object_idx, instance_idx, volume_idx, *volume, Transform3d(instance->get_matrix() * volume->get_matrix()));
            }
        }
    }
}

double cross2(const Vec2d &a, const Vec2d &b, const Vec2d &c)
{
    return (b.x() - a.x()) * (c.y() - a.y()) - (b.y() - a.y()) * (c.x() - a.x());
}

Vec3d parse_colour(const std::string &text)
{
    if (text.size() >= 7 && text[0] == '#') {
        char *      end   = nullptr;
        const long  value = std::strtol(text.substr(1, 6).c_str(), &end, 16);
        if (end != nullptr && *end == '\0')
            return Vec3d(((value >> 16) & 0xff) / 255., ((value >> 8) & 0xff) / 255., (value & 0xff) / 255.);
    }
    return Vec3d(0.7, 0.7, 0.7);
}

// A picture being drawn: colour and depth per pixel.
struct Canvas
{
    int                        size;
    std::vector<float>         depth;
    std::vector<unsigned char> pixels;
    std::vector<char>          marked; // cells a line has been drawn on

    explicit Canvas(int cells)
        : size(cells), depth(size_t(cells) * cells, std::numeric_limits<float>::max()), pixels(size_t(cells) * cells * 3, 0), marked(size_t(cells) * cells, 0)
    {}

    void clear(const Vec3d &colour)
    {
        for (size_t i = 0; i < pixels.size(); i += 3) {
            pixels[i]     = static_cast<unsigned char>(colour.x() * 255.);
            pixels[i + 1] = static_cast<unsigned char>(colour.y() * 255.);
            pixels[i + 2] = static_cast<unsigned char>(colour.z() * 255.);
        }
    }

    void put(int x, int y, float value, const unsigned char *colour)
    {
        if (x < 0 || y < 0 || x >= size || y >= size)
            return;
        const size_t cell = size_t(y) * size + x;
        if (value < depth[cell]) {
            depth[cell]         = value;
            pixels[cell * 3]     = colour[0];
            pixels[cell * 3 + 1] = colour[1];
            pixels[cell * 3 + 2] = colour[2];
        }
    }

    // A line over what is drawn already, where it is not hidden: light on dark surface, dark on light.
    void line(const Vec2d &a, const Vec2d &b, double da, double db, double bias, int thickness)
    {
        const Vec2d  ga = a * double(size), gb = b * double(size);
        const int    steps = std::max(1, static_cast<int>(std::ceil(std::max(std::abs(gb.x() - ga.x()), std::abs(gb.y() - ga.y())))));
        if (steps > 4 * size)
            return;
        for (int i = 0; i <= steps; ++i) {
            const double t = double(i) / steps;
            const int    cx = static_cast<int>(std::floor(ga.x() + (gb.x() - ga.x()) * t)), cy = static_cast<int>(std::floor(ga.y() + (gb.y() - ga.y()) * t));
            const float  value = static_cast<float>(da + (db - da) * t - bias);
            for (int dy = 0; dy < thickness; ++dy)
                for (int dx = 0; dx < thickness; ++dx) {
                    const int x = cx + dx, y = cy + dy;
                    if (x < 0 || y < 0 || x >= size || y >= size)
                        continue;
                    const size_t cell = size_t(y) * size + x;
                    if (value > depth[cell] || marked[cell])
                        continue;
                    marked[cell]             = 1;
                    const int           sum  = pixels[cell * 3] + pixels[cell * 3 + 1] + pixels[cell * 3 + 2];
                    const unsigned char tone = sum < 330 ? 245 : 15;
                    pixels[cell * 3] = pixels[cell * 3 + 1] = pixels[cell * 3 + 2] = tone;
                }
        }
    }

    void triangle(const Vec2d &a, const Vec2d &b, const Vec2d &c, double da, double db, double dc, const Vec3d &colour)
    {
        const unsigned char rgb[3] = {static_cast<unsigned char>(std::min(1., std::max(0., colour.x())) * 255.),
                                      static_cast<unsigned char>(std::min(1., std::max(0., colour.y())) * 255.),
                                      static_cast<unsigned char>(std::min(1., std::max(0., colour.z())) * 255.)};
        const Vec2d ga = a * double(size), gb = b * double(size), gc = c * double(size);
        const Vec2d centre = (ga + gb + gc) / 3.;
        put(static_cast<int>(std::floor(centre.x())), static_cast<int>(std::floor(centre.y())), static_cast<float>((da + db + dc) / 3.), rgb);

        const double area = cross2(ga, gb, gc);
        if (std::abs(area) < 1e-12)
            return;
        const int x0 = std::max(0, static_cast<int>(std::floor(std::min({ga.x(), gb.x(), gc.x()}))));
        const int x1 = std::min(size - 1, static_cast<int>(std::ceil(std::max({ga.x(), gb.x(), gc.x()}))));
        const int y0 = std::max(0, static_cast<int>(std::floor(std::min({ga.y(), gb.y(), gc.y()}))));
        const int y1 = std::min(size - 1, static_cast<int>(std::ceil(std::max({ga.y(), gb.y(), gc.y()}))));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const Vec2d  p(x + 0.5, y + 0.5);
                const double wa = cross2(gb, gc, p) / area, wb = cross2(gc, ga, p) / area, wc = cross2(ga, gb, p) / area;
                if (wa < 0. || wb < 0. || wc < 0.)
                    continue;
                put(x, y, static_cast<float>(wa * da + wb * db + wc * dc), rgb);
            }
    }
};

// overhang_cos above 0 marks the faces that look down more steeply than that cosine and do not lie on the plate.
void draw_mesh(Canvas &canvas, const ViewFrame &frame, const indexed_triangle_set &its, const Transform3d &world, const Vec3d &colour, double overhang_cos = -1.)
{
    // With overhangs marked the other colours are paled, so that the mark stands out on any filament colour.
    const Vec3d  overhang_colour(1.0, 0.0, 0.75);
    const Vec3d  usual = overhang_cos > 0. ? Vec3d(colour * 0.3 + Vec3d(0.5, 0.5, 0.5)) : colour;
    const double outward = world.linear().determinant() < 0. ? -1. : 1.;
    // Light from the upper left of the camera, with enough ambient light to keep shadows readable.
    const Vec3d light = (frame.to_camera + 0.35 * frame.up - 0.25 * frame.right).normalized();
    std::vector<Vec3d> points(its.vertices.size());
    for (size_t i = 0; i < its.vertices.size(); ++i)
        points[i] = world * its.vertices[i].cast<double>();
    for (const auto &tri : its.indices) {
        const Vec3d &a = points[tri(0)], &b = points[tri(1)], &c = points[tri(2)];
        Vec3d        normal = (b - a).cross(c - a);
        const double length = normal.norm();
        if (length < 1e-12)
            continue;
        normal /= length;
        // The added light keeps the relief readable on dark colours, where scaling alone gives flat black.
        const double lit   = std::abs(normal.dot(light));
        const double shade = 0.38 + 0.62 * lit;
        const double added = 0.16 * lit * lit;
        const bool   overhang = overhang_cos > 0. && -outward * normal.z() > overhang_cos && std::min({a.z(), b.z(), c.z()}) > 0.3;
        canvas.triangle(frame.to_image(a), frame.to_image(b), frame.to_image(c), frame.depth(a), frame.depth(b), frame.depth(c),
                        (overhang ? overhang_colour : usual) * shade + Vec3d(added, added, added));
    }
}

// Draws the edges of a mesh where the surface turns by more than an angle, and its open borders.
void draw_edges(Canvas &canvas, const ViewFrame &frame, const indexed_triangle_set &its, const Transform3d &world, double angle_deg, int thickness)
{
    struct Side
    {
        uint64_t key;
        int      face;
    };
    std::vector<Vec3d> points(its.vertices.size());
    for (size_t i = 0; i < its.vertices.size(); ++i)
        points[i] = world * its.vertices[i].cast<double>();
    std::vector<Vec3d> normals(its.indices.size(), Vec3d::Zero());
    std::vector<Side>  sides;
    sides.reserve(its.indices.size() * 3);
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const auto & tri    = its.indices[f];
        const Vec3d  normal = (points[tri(1)] - points[tri(0)]).cross(points[tri(2)] - points[tri(0)]);
        const double length = normal.norm();
        if (length < 1e-12)
            continue;
        normals[f] = normal / length;
        for (int side = 0; side < 3; ++side) {
            const uint64_t a = static_cast<uint64_t>(tri(side)), b = static_cast<uint64_t>(tri((side + 1) % 3));
            sides.push_back(Side{(std::min(a, b) << 32) | std::max(a, b), static_cast<int>(f)});
        }
    }
    std::sort(sides.begin(), sides.end(), [](const Side &l, const Side &r) { return l.key < r.key; });

    const double limit = std::cos(angle_deg * Pi / 180.);
    const double bias  = 0.3 + 3. * frame.extent / canvas.size;
    for (size_t i = 0; i < sides.size();) {
        size_t next = i + 1;
        while (next < sides.size() && sides[next].key == sides[i].key)
            ++next;
        const bool sharp = next - i != 2 || normals[static_cast<size_t>(sides[i].face)].dot(normals[static_cast<size_t>(sides[i + 1].face)]) < limit;
        if (sharp) {
            const Vec3d &a = points[static_cast<size_t>(sides[i].key >> 32)], &b = points[static_cast<size_t>(sides[i].key & 0xffffffffu)];
            canvas.line(frame.to_image(a), frame.to_image(b), frame.depth(a), frame.depth(b), bias, thickness);
        }
        i = next;
    }
}

constexpr size_t SupportTrianglesHighest = 8000000;

// The supports the last slicing of a plate generated, layer by layer, as a mesh in world
// coordinates. Returns the number of support layers that hold something.
size_t sliced_supports_mesh(PartPlate &plate, indexed_triangle_set &its)
{
    size_t layers = 0;
    Print *print  = plate.fff_print();
    if (print == nullptr)
        return 0;
    const auto corner = [&its](double x, double y, double z) {
        its.vertices.emplace_back(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z));
        return static_cast<int>(its.vertices.size()) - 1;
    };
    for (const PrintObject *object : print->objects()) {
        if (object == nullptr)
            continue;
        for (const PrintInstance &instance : object->instances()) {
            const double dx = unscale<double>(instance.shift.x()), dy = unscale<double>(instance.shift.y());
            for (const SupportLayer *layer : object->support_layers()) {
                if (layer == nullptr)
                    continue;
                const double top = layer->print_z, bottom = layer->print_z - layer->height;
                bool         any = false;
                for (const ExPolygons *areas : {&layer->support_islands, &layer->base_areas})
                    for (const ExPolygon &area : *areas) {
                        any = true;
                        const std::vector<Vec3d> flat = triangulate_expolygon_3d(area, top);
                        for (size_t i = 0; i + 2 < flat.size(); i += 3) {
                            const int a = corner(flat[i].x() + dx, flat[i].y() + dy, top), b = corner(flat[i + 1].x() + dx, flat[i + 1].y() + dy, top),
                                      c = corner(flat[i + 2].x() + dx, flat[i + 2].y() + dy, top);
                            its.indices.emplace_back(a, b, c);
                        }
                        // The sides, so that the layers show from a level view too.
                        const auto wall = [&](const Polygon &outline) {
                            for (size_t i = 0; i < outline.points.size(); ++i) {
                                const Point &p = outline.points[i], &q = outline.points[(i + 1) % outline.points.size()];
                                const double px = unscale<double>(p.x()) + dx, py = unscale<double>(p.y()) + dy, qx = unscale<double>(q.x()) + dx, qy = unscale<double>(q.y()) + dy;
                                const int    a = corner(px, py, bottom), b = corner(qx, qy, bottom), c = corner(qx, qy, top), d = corner(px, py, top);
                                its.indices.emplace_back(a, b, c);
                                its.indices.emplace_back(a, c, d);
                            }
                        };
                        if (its.indices.size() < SupportTrianglesHighest) {
                            wall(area.contour);
                            for (const Polygon &hole : area.holes)
                                wall(hole);
                        }
                    }
                if (any)
                    ++layers;
            }
        }
    }
    return layers;
}

} // namespace

size_t sliced_support_layers(Plater &plater, size_t plate_idx)
{
    PartPlate *plate = plater.get_partplate_list().get_plate(static_cast<int>(plate_idx));
    if (plate == nullptr || !plate->is_slice_result_valid())
        return 0;
    indexed_triangle_set its;
    return sliced_supports_mesh(*plate, its);
}

void picture_options_argument(const json &arguments, PictureOptions &options)
{
    if (has_argument(arguments, "shading")) {
        const std::string shading = string_argument(arguments, "shading");
        if (shading != "colours" && shading != "shape" && shading != "supports")
            throw ToolError("Argument \"shading\" must be \"colours\", \"shape\" or \"supports\".");
        options.colours  = shading == "colours";
        options.supports = shading == "supports";
    }
    options.sliced_supports    = bool_argument(arguments, "sliced_supports", false);
    options.overhangs          = bool_argument(arguments, "overhangs", false);
    options.overhang_angle_deg = support_threshold_angle();
    if (has_argument(arguments, "overhang_angle_deg")) {
        options.overhang_angle_deg = finite_number(arguments.at("overhang_angle_deg"), "Argument \"overhang_angle_deg\"");
        if (options.overhang_angle_deg < 1. || options.overhang_angle_deg > 89.)
            throw ToolError("Argument \"overhang_angle_deg\" must be between 1 and 89.");
    }
    options.edges = bool_argument(arguments, "edges", false);
    if (has_argument(arguments, "angle_deg")) {
        options.edge_angle_deg = finite_number(arguments.at("angle_deg"), "Argument \"angle_deg\"");
        if (options.edge_angle_deg <= 0. || options.edge_angle_deg > 180.)
            throw ToolError("Argument \"angle_deg\" must be larger than 0 and at most 180.");
    }
}

double support_threshold_angle()
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle != nullptr)
        if (const ConfigOption *option = bundle->prints.get_edited_preset().config.option("support_threshold_angle")) {
            const double angle = std::atof(option->serialize().c_str());
            if (angle >= 1. && angle <= 89.)
                return angle;
        }
    return 30.;
}

Vec3d slot_colour(int slot)
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle != nullptr && slot >= 1) {
        const auto *colours = bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        if (colours != nullptr && static_cast<size_t>(slot) <= colours->values.size())
            return parse_colour(colours->values[static_cast<size_t>(slot) - 1]);
    }
    return Vec3d(0.7, 0.7, 0.7);
}

void add_view_properties(json &properties)
{
    properties["plate"]         = json{{"type", "integer"}, {"minimum", 1}, {"description", "Plate number, counted from 1. Default: the plate of frame, else the plate open in the window."}};
    properties["view"]          = json{{"type", "string"},
                                       {"enum", json::array({"iso", "iso_2", "iso_3", "iso_4", "top", "bottom", "front", "rear", "left", "right"})}};
    properties["azimuth_deg"]   = json{{"type", "number"}, {"description", "Direction around the vertical axis; replaces view."}};
    properties["elevation_deg"] = json{{"type", "number"}, {"minimum", -90}, {"maximum", 90}, {"description", "Height of the camera; replaces view."}};
    properties["focus"]         = json{{"type", "integer"}, {"minimum", 1}, {"description", "Object number to frame the picture on. Default: all objects of the plate."}};
    properties["zoom"]          = json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 4}, {"maxItems", 4},
                                       {"description", "Rectangle [x0, y0, x1, y1] of the picture to enlarge, as fractions."}};
    properties["frame"]         = json{{"type", "object"}, {"description", "The frame object view_render returned; replaces view, azimuth_deg, elevation_deg, focus and zoom."}};
}

json frame_json(const ViewFrame &frame, size_t plate_idx)
{
    return json{{"plate", plate_idx + 1},
                {"azimuth_deg", round3(frame.azimuth)},
                {"elevation_deg", round3(frame.elevation)},
                {"centre", json::array({round3(frame.centre.x()), round3(frame.centre.y()), round3(frame.centre.z())})},
                {"extent_mm", round3(frame.extent)}};
}

ViewFrame frame_argument(Plater &plater, const json &arguments, size_t &plate_idx)
{
    PartPlateList &plates = plater.get_partplate_list();
    // The frame object carries its plate, so it can be passed back on its own.
    json with_plate = arguments;
    if (!has_argument(arguments, "plate")) {
        if (has_argument(arguments, "frame") && arguments.at("frame").is_object() && arguments.at("frame").contains("plate"))
            with_plate["plate"] = arguments.at("frame").at("plate");
        else
            with_plate["plate"] = std::max(0, plates.get_curr_plate_index()) + 1;
    }
    PartPlate &plate = plate_argument(plates, with_plate, plate_idx);

    ViewFrame frame;
    if (has_argument(arguments, "frame")) {
        const json &given = arguments.at("frame");
        if (!given.is_object() || !given.contains("azimuth_deg") || !given.contains("elevation_deg") || !given.contains("centre") ||
            !given.contains("extent_mm") || !given.at("centre").is_array() || given.at("centre").size() != 3)
            throw ToolError("Argument \"frame\" must be the frame object view_render returned.");
        set_direction(frame, finite_number(given.at("azimuth_deg"), "frame.azimuth_deg"), finite_number(given.at("elevation_deg"), "frame.elevation_deg"));
        frame.centre = Vec3d(finite_number(given.at("centre")[0], "frame.centre"), finite_number(given.at("centre")[1], "frame.centre"),
                             finite_number(given.at("centre")[2], "frame.centre"));
        frame.extent = finite_number(given.at("extent_mm"), "frame.extent_mm");
        if (frame.extent < ExtentLowest || frame.extent > 100000.)
            throw ToolError("Argument \"frame\" has an extent_mm out of range.");
        return frame;
    }

    double azimuth = 35., elevation = 30.;
    if (has_argument(arguments, "view")) {
        const std::string name  = string_argument(arguments, "view");
        bool              found = false;
        for (const NamedView &view : NamedViews)
            if (name == view.name) {
                azimuth   = view.azimuth;
                elevation = view.elevation;
                found     = true;
            }
        if (!found)
            throw ToolError("Argument \"view\" must be one of: front, rear, left, right, top, bottom, iso, iso_2, iso_3, iso_4.");
    }
    if (has_argument(arguments, "azimuth_deg"))
        azimuth = finite_number(arguments.at("azimuth_deg"), "Argument \"azimuth_deg\"");
    if (has_argument(arguments, "elevation_deg")) {
        elevation = finite_number(arguments.at("elevation_deg"), "Argument \"elevation_deg\"");
        if (elevation < -90. || elevation > 90.)
            throw ToolError("Argument \"elevation_deg\" must be between -90 and 90.");
    }
    set_direction(frame, azimuth, elevation);

    int focus = -1;
    if (has_argument(arguments, "focus"))
        focus = static_cast<int>(index_argument(arguments, "focus", plater.model().objects.size(), "object"));

    // Fit the frame around what is shown.
    Vec2d lowest(std::numeric_limits<double>::max(), std::numeric_limits<double>::max());
    Vec2d highest(-std::numeric_limits<double>::max(), -std::numeric_limits<double>::max());
    bool  any = false;
    for_each_part(plater, plate_idx, focus, [&](size_t, size_t, size_t, const ModelVolume &volume, const Transform3d &world) {
        for (const Vec3f &vertex : volume.mesh().its.vertices) {
            const Vec3d point = world * vertex.cast<double>();
            const Vec2d flat(point.dot(frame.right), point.dot(frame.up));
            lowest  = lowest.cwiseMin(flat);
            highest = highest.cwiseMax(flat);
            any     = true;
        }
    });
    if (!any) {
        const BoundingBoxf3 box = plate.get_build_volume();
        for (int corner = 0; corner < 4; ++corner) {
            const Vec3d point((corner & 1) ? box.max.x() : box.min.x(), (corner & 2) ? box.max.y() : box.min.y(), 0.);
            const Vec2d flat(point.dot(frame.right), point.dot(frame.up));
            lowest  = lowest.cwiseMin(flat);
            highest = highest.cwiseMax(flat);
        }
    }
    const Vec2d middle = (lowest + highest) / 2.;
    frame.centre       = frame.right * middle.x() + frame.up * middle.y();
    frame.extent       = std::max(ExtentLowest, std::max(highest.x() - lowest.x(), highest.y() - lowest.y()) * FrameMargin);

    if (has_argument(arguments, "zoom")) {
        const json &zoom = arguments.at("zoom");
        if (!zoom.is_array() || zoom.size() != 4)
            throw ToolError("Argument \"zoom\" must be [x0, y0, x1, y1], fractions of the picture.");
        const double x0 = finite_number(zoom[0], "Argument \"zoom\""), y0 = finite_number(zoom[1], "Argument \"zoom\"");
        const double x1 = finite_number(zoom[2], "Argument \"zoom\""), y1 = finite_number(zoom[3], "Argument \"zoom\"");
        if (x0 < 0. || y0 < 0. || x1 > 1. || y1 > 1. || x1 <= x0 || y1 <= y0)
            throw ToolError("Argument \"zoom\" must be a rectangle inside the picture: 0 <= x0 < x1 <= 1 and 0 <= y0 < y1 <= 1.");
        const Vec2d middle_image((x0 + x1) / 2., (y0 + y1) / 2.);
        const Vec3d centre = frame.to_world(middle_image, 0.);
        frame.extent       = std::max(ExtentLowest, std::max(x1 - x0, y1 - y0) * frame.extent);
        frame.centre       = centre;
    }
    return frame;
}

DepthGrid::DepthGrid(int cells)
    : size(cells), depth(size_t(cells) * cells, std::numeric_limits<float>::max()), owner(size_t(cells) * cells, -1), facet(size_t(cells) * cells, -1)
{}

size_t DepthGrid::cell_of(const Vec2d &image) const
{
    const int x = std::min(size - 1, std::max(0, static_cast<int>(std::floor(image.x() * size))));
    const int y = std::min(size - 1, std::max(0, static_cast<int>(std::floor(image.y() * size))));
    return size_t(y) * size + x;
}

int DepthGrid::owner_of(size_t object_idx, size_t instance_idx, size_t volume_idx) const
{
    for (size_t i = 0; i < owners.size(); ++i)
        if (owners[i].object_idx == object_idx && owners[i].instance_idx == instance_idx && owners[i].volume_idx == volume_idx)
            return static_cast<int>(i);
    return -1;
}

void fill_depth_grid(DepthGrid &grid, Plater &plater, size_t plate_idx, const ViewFrame &frame)
{
    const int size = grid.size;
    auto      put  = [&grid, size](int x, int y, float value, int owner_id, int facet_id) {
        if (x < 0 || y < 0 || x >= size || y >= size)
            return;
        const size_t cell = size_t(y) * size + x;
        if (value < grid.depth[cell]) {
            grid.depth[cell] = value;
            grid.owner[cell] = owner_id;
            grid.facet[cell] = facet_id;
        }
    };

    for_each_part(plater, plate_idx, -1, [&](size_t object_idx, size_t instance_idx, size_t volume_idx, const ModelVolume &volume, const Transform3d &world) {
        const indexed_triangle_set &its = volume.mesh().its;
        std::vector<Vec2d>          image(its.vertices.size());
        std::vector<double>         depth(its.vertices.size());
        for (size_t i = 0; i < its.vertices.size(); ++i) {
            const Vec3d point = world * its.vertices[i].cast<double>();
            image[i]          = frame.to_image(point) * double(size);
            depth[i]          = frame.depth(point);
        }
        const int owner_id = static_cast<int>(grid.owners.size());
        grid.owners.push_back(GridOwner{object_idx, instance_idx, volume_idx, world});
        for (size_t f = 0; f < its.indices.size(); ++f) {
            const auto & tri = its.indices[f];
            const Vec2d &ga = image[tri(0)], &gb = image[tri(1)], &gc = image[tri(2)];
            const double da = depth[tri(0)], db = depth[tri(1)], dc = depth[tri(2)];
            const Vec2d  centre = (ga + gb + gc) / 3.;
            put(static_cast<int>(std::floor(centre.x())), static_cast<int>(std::floor(centre.y())), static_cast<float>((da + db + dc) / 3.), owner_id, static_cast<int>(f));
            const double area = cross2(ga, gb, gc);
            if (std::abs(area) < 1e-12)
                continue;
            const int x0 = std::max(0, static_cast<int>(std::floor(std::min({ga.x(), gb.x(), gc.x()}))));
            const int x1 = std::min(size - 1, static_cast<int>(std::ceil(std::max({ga.x(), gb.x(), gc.x()}))));
            const int y0 = std::max(0, static_cast<int>(std::floor(std::min({ga.y(), gb.y(), gc.y()}))));
            const int y1 = std::min(size - 1, static_cast<int>(std::ceil(std::max({ga.y(), gb.y(), gc.y()}))));
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    const Vec2d  p(x + 0.5, y + 0.5);
                    const double wa = cross2(gb, gc, p) / area, wb = cross2(gc, ga, p) / area, wc = cross2(ga, gb, p) / area;
                    if (wa < 0. || wb < 0. || wc < 0.)
                        continue;
                    put(x, y, static_cast<float>(wa * da + wb * db + wc * dc), owner_id, static_cast<int>(f));
                }
        }
    });
}

size_t instances_on_plate(Plater &plater, size_t plate_idx)
{
    size_t         count  = 0;
    const Model &  model  = plater.model();
    PartPlateList &plates = plater.get_partplate_list();
    for (size_t object_idx = 0; object_idx < model.objects.size(); ++object_idx)
        if (model.objects[object_idx] != nullptr)
            for (size_t instance_idx = 0; instance_idx < model.objects[object_idx]->instances.size(); ++instance_idx)
                if (on_plate(plates, object_idx, instance_idx, plate_idx))
                    ++count;
    return count;
}

std::string render_picture(Plater &plater, size_t plate_idx, const ViewFrame &frame, unsigned int size, const PictureOptions &options)
{
    // Drawn at twice the size and averaged down, for smooth edges.
    const int factor = size <= 1024 ? 2 : 1;
    Canvas    canvas(static_cast<int>(size) * factor);
    canvas.clear(Vec3d(0.93, 0.93, 0.93));

    // The plate, unless the camera is below it.
    PartPlate *plate = plater.get_partplate_list().get_plate(static_cast<int>(plate_idx));
    if (plate != nullptr && frame.elevation > 0.5) {
        const BoundingBoxf3 box = plate->get_build_volume();
        const Vec3d corners[4] = {Vec3d(box.min.x(), box.min.y(), -0.05), Vec3d(box.max.x(), box.min.y(), -0.05), Vec3d(box.max.x(), box.max.y(), -0.05),
                                  Vec3d(box.min.x(), box.max.y(), -0.05)};
        const Vec3d plate_colour(0.80, 0.82, 0.84);
        canvas.triangle(frame.to_image(corners[0]), frame.to_image(corners[1]), frame.to_image(corners[2]), frame.depth(corners[0]), frame.depth(corners[1]),
                        frame.depth(corners[2]), plate_colour);
        canvas.triangle(frame.to_image(corners[0]), frame.to_image(corners[2]), frame.to_image(corners[3]), frame.depth(corners[0]), frame.depth(corners[2]),
                        frame.depth(corners[3]), plate_colour);
    }

    const Vec3d  highlight_colour(0.10, 1.00, 0.25);
    const Vec3d  grey(0.72, 0.72, 0.72);
    const double overhang_cos = options.overhangs ? std::cos(options.overhang_angle_deg * Pi / 180.) : -1.;
    for_each_part(plater, plate_idx, -1, [&](size_t, size_t, size_t, const ModelVolume &volume, const Transform3d &world) {
        const int base = std::max(1, volume.extruder_id());
        const PictureOverlay *overlay = nullptr;
        for (const PictureOverlay &candidate : options.overlays)
            if (candidate.volume == &volume)
                overlay = &candidate;
        const FacetsAnnotation &stored_painting = options.supports ? volume.supported_facets : volume.mmu_segmentation_facets;
        const bool              plain           = !options.supports && !options.colours;
        if (overlay == nullptr && (plain || stored_painting.empty())) {
            draw_mesh(canvas, frame, volume.mesh().its, world, options.colours && !options.supports ? slot_colour(base) : grey, overhang_cos);
            return;
        }
        std::vector<indexed_triangle_set>        stored;
        const std::vector<indexed_triangle_set> *per_state = overlay != nullptr ? &overlay->per_state : &stored;
        if (overlay == nullptr)
            stored_painting.get_facets(volume, stored);
        for (size_t state = 0; state < per_state->size(); ++state) {
            if ((*per_state)[state].indices.empty())
                continue;
            Vec3d colour = grey;
            if (overlay != nullptr && overlay->highlight == static_cast<int>(state))
                colour = highlight_colour;
            else if (options.supports)
                colour = state == 1 ? Vec3d(0.20, 0.45, 1.0) : (state == 2 ? Vec3d(1.0, 0.22, 0.18) : grey);
            else if (options.colours)
                colour = slot_colour(state == 0 ? base : static_cast<int>(state));
            draw_mesh(canvas, frame, (*per_state)[state], world, colour, overhang_cos);
        }
    });
    if (options.sliced_supports && plate != nullptr && plate->is_slice_result_valid()) {
        indexed_triangle_set supports;
        if (sliced_supports_mesh(*plate, supports) > 0)
            draw_mesh(canvas, frame, supports, Transform3d::Identity(), Vec3d(1.0, 0.88, 0.10));
    }
    if (options.edges)
        for_each_part(plater, plate_idx, -1, [&](size_t, size_t, size_t, const ModelVolume &volume, const Transform3d &world) {
            draw_edges(canvas, frame, volume.mesh().its, world, options.edge_angle_deg, factor);
        });

    std::vector<unsigned char> image(size_t(size) * size * 3);
    for (unsigned int y = 0; y < size; ++y)
        for (unsigned int x = 0; x < size; ++x)
            for (int channel = 0; channel < 3; ++channel) {
                int sum = 0;
                for (int dy = 0; dy < factor; ++dy)
                    for (int dx = 0; dx < factor; ++dx)
                        sum += canvas.pixels[(size_t(y * factor + dy) * canvas.size + (x * factor + dx)) * 3 + channel];
                image[(size_t(y) * size + x) * 3 + channel] = static_cast<unsigned char>(sum / (factor * factor));
            }

    size_t png_size = 0;
    void * png_data = tdefl_write_image_to_png_file_in_memory_ex(static_cast<const void *>(image.data()), static_cast<int>(size), static_cast<int>(size), 3,
                                                                 &png_size, MZ_DEFAULT_COMPRESSION, 0);
    if (png_data == nullptr || png_size == 0) {
        if (png_data != nullptr)
            mz_free(png_data);
        throw ToolError("The image could not be encoded.");
    }
    std::string encoded;
    encoded.resize(boost::beast::detail::base64::encoded_size(png_size));
    encoded.resize(boost::beast::detail::base64::encode(static_cast<void *>(&encoded[0]), static_cast<const void *>(png_data), png_size));
    mz_free(png_data);
    return encoded;
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
