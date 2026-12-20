#include "slic3r/GUI/I18N.hpp"

#include "McpView.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/BuildVolume.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/PartPlate.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

const char *const ViewNames = "iso, iso_2, iso_3, iso_4, top, bottom, front, rear, left, right";

Vec2d ViewFrame::to_image(const Vec3d &world) const
{
    const Vec3d ndc = projection * (view * world);
    return Vec2d(0.5 * ndc.x() + 0.5, 0.5 - 0.5 * ndc.y());
}

double ViewFrame::depth(const Vec3d &world) const
{
    return -(view * world).z();
}

double ViewFrame::extent_mm() const
{
    const double scale = projection.matrix()(0, 0);
    return scale > 0. ? 2. / scale : 0.;
}

Camera::ViewAngleType view_argument(const json &arguments, std::string &name)
{
    name = "iso";
    if (has_argument(arguments, "view"))
        name = string_argument(arguments, "view");
    if (name == "iso")
        return Camera::ViewAngleType::Iso_3;
    if (name == "iso_2")
        return Camera::ViewAngleType::Iso;
    if (name == "iso_3")
        return Camera::ViewAngleType::Iso_1;
    if (name == "iso_4")
        return Camera::ViewAngleType::Iso_2;
    if (name == "top")
        return Camera::ViewAngleType::Top_Plate;
    if (name == "bottom")
        return Camera::ViewAngleType::Bottom;
    if (name == "front")
        return Camera::ViewAngleType::Front;
    if (name == "rear")
        return Camera::ViewAngleType::Rear;
    if (name == "left")
        return Camera::ViewAngleType::Left;
    if (name == "right")
        return Camera::ViewAngleType::Right;
    throw ToolError(std::string("Argument \"view\" must be one of: ") + ViewNames + ".");
}

// Keep in step with GLCanvas3D::_render_thumbnail_internal: the pictures of
// view_render come from there, with use_plate_box and parts_only set.
ViewFrame view_frame(GLCanvas3D &canvas, PartPlateList &plates, size_t plate_idx, Camera::ViewAngleType angle)
{
    PartPlate *plate = plates.get_plate(static_cast<int>(plate_idx));
    if (plate == nullptr)
        throw ToolError("The plate is not available.");
    const BoundingBoxf3 plate_box = plate->get_build_volume();

    BoundingBoxf3 limit = plate_box;
    limit.min(2)        = -1e10;

    BoundingBoxf3 volumes_box;
    volumes_box.min.z() = 0;
    volumes_box.max.z() = 0;
    for (const GLVolume *volume : canvas.get_volumes().volumes) {
        if (volume == nullptr || volume->is_modifier || volume->is_wipe_tower || volume->composite_id.volume_id < 0)
            continue;
        bool inside = volume->partly_inside;
        if (!inside && volume->printable) {
            const BoundingBoxf3 &hull_box = volume->transformed_convex_hull_bounding_box();
            inside                        = limit.contains(hull_box) && hull_box.max(2) > 0;
        }
        if (inside)
            volumes_box.merge(volume->transformed_bounding_box());
    }
    volumes_box.min.z() = -Slic3r::BuildVolume::SceneEpsilon;
    const double width  = volumes_box.max.x() - volumes_box.min.x();
    const double depth  = volumes_box.max.y() - volumes_box.min.y();
    const double height = volumes_box.max.z() - volumes_box.min.z();
    volumes_box.max.x() = volumes_box.max.x() + width * 0.1f;
    volumes_box.min.x() = volumes_box.min.x() - width * 0.1f;
    volumes_box.max.y() = volumes_box.max.y() + depth * 0.1f;
    volumes_box.min.y() = volumes_box.min.y() - depth * 0.1f;
    volumes_box.max.z() = volumes_box.max.z() + height * 0.2f;
    volumes_box.min.z() = volumes_box.min.z() - height * 0.2f;

    // The frame does not depend on the size of the picture, as long as it is square.
    const unsigned int size = 512;

    Camera camera;
    camera.set_type(Camera::EType::Ortho);
    camera.set_scene_box(plate_box);
    camera.apply_viewport(0, 0, size, size);

    if (angle == Camera::ViewAngleType::Top_Plate) {
        const float  center_x   = (plate_box.max(0) + plate_box.min(0)) / 2;
        const float  center_y   = (plate_box.max(1) + plate_box.min(1)) / 2;
        const float  distance_z = plate_box.max(2) - plate_box.min(2);
        const Vec3d  center(center_x, center_y, 0.f);
        const double scale_x = static_cast<double>(size) / (plate_box.max(0) - plate_box.min(0));
        const double scale_y = static_cast<double>(size) / (plate_box.max(1) - plate_box.min(1));
        camera.look_at(center + distance_z * Vec3d::UnitZ(), center, Vec3d::UnitY());
        camera.set_zoom(scale_x <= scale_y ? scale_x : scale_y);
    } else {
        camera.select_view(angle);
        camera.zoom_to_box(volumes_box);
    }
    camera.apply_projection(plate_box);

    ViewFrame frame;
    frame.view       = camera.get_view_matrix();
    frame.projection = camera.get_projection_matrix();

    // The viewport was changed on the context of the canvas: have it drawn again.
    canvas.set_as_dirty();
    return frame;
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
