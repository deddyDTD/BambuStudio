#ifndef slic3r_GUI_Mcp_McpView_hpp_
#define slic3r_GUI_Mcp_McpView_hpp_

// Pictures of a plate drawn by the server itself, without the graphics card:
// the same camera serves the picture and the tools that take positions on it,
// so the two cannot drift apart.

#include <limits>
#include <string>
#include <vector>

#include "McpToolHelpers.hpp"

#include "libslic3r/Point.hpp"
#include "libslic3r/TriangleMesh.hpp"

namespace Slic3r {

class ModelVolume;

namespace GUI {

class Plater;

namespace Mcp {

// A camera without perspective looking at a square of the scene.
struct ViewFrame
{
    Vec3d  centre{Vec3d::Zero()};        // world point shown at the middle of the picture
    Vec3d  right{Vec3d::UnitX()};        // world direction of the picture x axis
    Vec3d  up{Vec3d::UnitZ()};           // world direction towards the top of the picture
    Vec3d  to_camera{-Vec3d::UnitY()};   // world direction from the scene to the camera
    double extent{100.};                 // width and height of the picture in mm
    double azimuth{0.};
    double elevation{0.};

    // Position in the picture as fractions: x from the left edge, y from the top edge.
    Vec2d to_image(const Vec3d &world) const
    {
        const Vec3d local = world - centre;
        return Vec2d(0.5 + local.dot(right) / extent, 0.5 - local.dot(up) / extent);
    }
    // Distance along the viewing direction in mm. Larger is farther from the camera.
    double depth(const Vec3d &world) const { return -(world - centre).dot(to_camera); }
    Vec3d  to_world(const Vec2d &image, double depth_mm) const
    {
        return centre + right * ((image.x() - 0.5) * extent) - up * ((image.y() - 0.5) * extent) - to_camera * depth_mm;
    }
};

// Schema properties that describe a picture; shared by view_render and the tools that work on a picture.
void add_view_properties(json &properties);
extern const char *const ViewHelp;

// Reads the plate and the frame from the arguments: either "frame" as returned by
// view_render, or "view" / "azimuth_deg" / "elevation_deg" / "focus" / "zoom".
ViewFrame frame_argument(Plater &plater, const json &arguments, size_t &plate_idx);
json      frame_json(const ViewFrame &frame, size_t plate_idx);

// Nearest surface per cell of a picture, with the model part and the triangle it belongs to.
struct GridOwner
{
    size_t      object_idx;
    size_t      instance_idx;
    size_t      volume_idx;
    Transform3d world;
};

struct DepthGrid
{
    int                    size;
    std::vector<float>     depth;
    std::vector<int>       owner;
    std::vector<int>       facet;
    std::vector<GridOwner> owners;

    explicit DepthGrid(int cells);
    size_t cell_of(const Vec2d &image) const;
    bool   inside(const Vec2d &image) const { return image.x() >= 0. && image.x() < 1. && image.y() >= 0. && image.y() < 1.; }
    int    owner_of(size_t object_idx, size_t instance_idx, size_t volume_idx) const;
};

// Draws the model parts standing on the plate into the grid.
void fill_depth_grid(DepthGrid &grid, Plater &plater, size_t plate_idx, const ViewFrame &frame);

// Number of object instances standing on the plate.
size_t instances_on_plate(Plater &plater, size_t plate_idx);

// Painting that is not stored yet, drawn in place of the stored painting of one model part.
struct PictureOverlay
{
    const ModelVolume *               volume{nullptr};
    std::vector<indexed_triangle_set> per_state;     // triangles per filament slot, index 0: not painted
    int                               highlight{-1}; // slot drawn in the highlight colour, a vivid green
};

struct PictureOptions
{
    bool                        colours{true};    // false: every object in one grey, to read the shape alone
    bool                        supports{false};  // draw the support painting in place of the colours: forced blue, blocked red
    bool                        overhangs{false}; // mark the surface that hangs over at less than overhang_angle_deg and is not on the plate
    bool                        sliced_supports{false}; // draw the supports the last slicing of the plate generated, in yellow
    double                      overhang_angle_deg{30.};
    bool                        edges{false};     // draw the edges of the model sharper than edge_angle_deg
    double                      edge_angle_deg{25.};
    std::vector<PictureOverlay> overlays;
};

// The picture of the frame as a PNG, base64 encoded, with painted colours.
std::string render_picture(Plater &plater, size_t plate_idx, const ViewFrame &frame, unsigned int size, const PictureOptions &options = PictureOptions());

// Number of support layers the last slicing of the plate generated; 0 when it is not sliced.
size_t sliced_support_layers(Plater &plater, size_t plate_idx);

// Reads "shading", "edges", "angle_deg", "overhangs" and "overhang_angle_deg" of a picture into the options.
void picture_options_argument(const json &arguments, PictureOptions &options);

// The angle of the process settings below which a surface counts as an overhang, in degrees from the plate.
double support_threshold_angle();

// Colour of a filament slot (counted from 1) as red, green, blue from 0 to 1.
Vec3d slot_colour(int slot);

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
