#ifndef slic3r_GUI_Mcp_McpAppHelpers_hpp_
#define slic3r_GUI_Mcp_McpAppHelpers_hpp_

// Helpers for tools that work on the open project. UI thread only.

#include <string>

#include "McpToolHelpers.hpp"

#include "libslic3r/Model.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

inline Plater &require_plater()
{
    Plater *plater = wxGetApp().plater();
    if (plater == nullptr)
        throw ToolError("The project view is not available.");
    return *plater;
}

// Refuses to start an action while the application is slicing or running a job.
inline void require_idle(Plater &plater)
{
    if (plater.is_loading_project())
        throw ToolError("The application is loading a project. Try again shortly.");
    if (plater.is_background_process_slicing())
        throw ToolError("The application is slicing. Wait until slice_status reports that slicing has ended.");
    if (plater.is_any_job_running())
        throw ToolError("The application is busy with another job (arrange, orient or similar). Try again shortly.");
}

inline size_t plate_count_of(PartPlateList &plates)
{
    const int count = plates.get_plate_count();
    return count < 0 ? 0 : static_cast<size_t>(count);
}

inline PartPlate &plate_argument(PartPlateList &plates, const json &arguments, size_t &index)
{
    index            = index_argument(arguments, "plate", plate_count_of(plates), "plate");
    PartPlate *plate = plates.get_plate(static_cast<int>(index));
    if (plate == nullptr)
        throw ToolError("The plate is not available.");
    return *plate;
}

inline ModelObject &object_argument(Plater &plater, const json &arguments, size_t &index)
{
    Model &model        = plater.model();
    index               = index_argument(arguments, "object", model.objects.size(), "object");
    ModelObject *object = model.objects[index];
    if (object == nullptr)
        throw ToolError("The object is not available.");
    return *object;
}

inline bool bool_argument(const json &arguments, const char *name, bool fallback)
{
    if (!has_argument(arguments, name))
        return fallback;
    if (!arguments.at(name).is_boolean())
        throw ToolError(std::string("Argument \"") + name + "\" must be true or false.");
    return arguments.at(name).get<bool>();
}

// Reads a list of exactly three numbers.
inline Vec3d vec3_argument(const json &arguments, const char *name)
{
    const json &value = arguments.at(name);
    if (!value.is_array() || value.size() != 3 || !value[0].is_number() || !value[1].is_number() || !value[2].is_number())
        throw ToolError(std::string("Argument \"") + name + "\" must be a list of three numbers [x, y, z].");
    return Vec3d(value[0].get<double>(), value[1].get<double>(), value[2].get<double>());
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
