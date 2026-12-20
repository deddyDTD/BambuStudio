#include "McpTools.hpp"
#include "McpToolHelpers.hpp"

#include <string>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

json no_arguments_schema()
{
    return json{{"type", "object"}, {"properties", json::object()}, {"additionalProperties", false}};
}

json preset_state(const PresetCollection &presets)
{
    return json{{"name", presets.get_selected_preset_name()}, {"modified", presets.current_is_dirty()}};
}

// Must run on the UI thread.
json app_status()
{
    GUI_App &app = wxGetApp();

    json status;
    status["application"] = json{{"name", SLIC3R_APP_NAME},
                                 {"version", SLIC3R_VERSION},
                                 {"mode", app.is_editor() ? "editor" : "gcode_viewer"}};

    json presets = json::object();
    if (const PresetBundle *bundle = app.preset_bundle) {
        presets["printer"] = preset_state(bundle->printers);
        presets["process"] = preset_state(bundle->prints);
        json filaments     = json::array();
        for (const std::string &name : bundle->filament_presets)
            filaments.push_back(name);
        presets["filaments"] = std::move(filaments);
    }
    status["presets"] = std::move(presets);

    Plater *plater = app.plater();
    if (plater == nullptr) {
        status["project"] = nullptr;
        status["busy"]    = json{{"slicing", false}, {"job", false}, {"arranging", false}, {"loading", false}, {"closing", app.is_closing()}};
        return status;
    }

    const std::string project_file = into_u8(plater->get_project_filename(".3mf"));
    const PartPlateList &plates    = plater->get_partplate_list();

    json project;
    project["name"]            = into_u8(plater->get_project_name());
    project["file"]            = project_file.empty() ? json(nullptr) : json(project_file);
    // Same rule as the window: an empty project has nothing worth saving.
    project["unsaved_changes"] = !plater->model().objects.empty() && plater->is_project_dirty();
    project["object_count"]    = plater->model().objects.size();
    project["plate_count"]     = plates.get_plate_count();
    project["current_plate"]   = plates.get_curr_plate_index() + 1;
    status["project"]          = std::move(project);

    status["busy"] = json{{"slicing", plater->is_background_process_slicing()},
                          {"job", plater->is_any_job_running()},
                          {"arranging", plater->m_arrange_running.load()},
                          {"loading", plater->is_loading_project()},
                          {"closing", app.is_closing()}};
    return status;
}

} // namespace

void register_app_tools(ToolRegistry &registry, const UiRunner &run_on_ui)
{
    registry.add(Tool{
        "app_status",
        "Returns the current state of Bambu Studio: application name and version, the open project "
        "(name, file path or null when it was never saved, whether it has unsaved changes, number of "
        "objects and plates, the selected plate counted from 1), the selected printer, process and "
        "filament presets with a flag telling whether they were modified, and whether the application "
        "is busy: slicing, running a job such as arrange or orient, arranging, loading a project or "
        "closing. Read-only. Call it first to learn what is open, and again to wait for a background "
        "action to end.",
        no_arguments_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return app_status(); }); }});

    register_scene_tools(registry, run_on_ui);
    register_config_tools(registry, run_on_ui);
    register_slice_tools(registry, run_on_ui);
    register_edit_tools(registry, run_on_ui);
    register_settings_tools(registry, run_on_ui);
    register_paint_tools(registry, run_on_ui);
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
