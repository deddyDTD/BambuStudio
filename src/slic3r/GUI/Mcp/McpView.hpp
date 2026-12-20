#ifndef slic3r_GUI_Mcp_McpView_hpp_
#define slic3r_GUI_Mcp_McpView_hpp_

// The camera of the pictures view_render returns, rebuilt outside the renderer
// so that a position in such a picture can be mapped back onto the models.

#include <string>

#include "McpToolHelpers.hpp"

#include "libslic3r/Point.hpp"
#include "slic3r/GUI/Camera.hpp"

namespace Slic3r {
namespace GUI {

class GLCanvas3D;
class PartPlateList;

namespace Mcp {

struct ViewFrame
{
    Transform3d view{Transform3d::Identity()};
    Transform3d projection{Transform3d::Identity()};

    // Position in the picture as fractions: x from the left edge, y from the top edge.
    Vec2d to_image(const Vec3d &world) const;
    // Distance from the camera along the viewing direction, in mm. Larger is farther.
    double depth(const Vec3d &world) const;
    // Width and height of the picture in mm.
    double extent_mm() const;
};

// The names view_render accepts.
extern const char *const ViewNames;

// Reads the optional "view" argument; the default is "iso".
Camera::ViewAngleType view_argument(const json &arguments, std::string &name);

// The same camera GLCanvas3D uses for the thumbnail of a plate. Needs the OpenGL
// context of the canvas to be current.
ViewFrame view_frame(GLCanvas3D &canvas, PartPlateList &plates, size_t plate_idx, Camera::ViewAngleType angle);

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
