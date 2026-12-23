#include "McpAppHelpers.hpp"
#include "McpView.hpp"
#include "McpFiles.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem.hpp>
#include <boost/system/error_code.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ThumbnailData.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/Event.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GLToolbar.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

// Slicing, slice results, export of sliced files, a rendered view of a plate
// and the list of files the tools may use. Everything here runs on the UI thread.

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

namespace fs = boost::filesystem;

const unsigned int ImageSizeDefault = 768;
const unsigned int ImageSizeLowest  = 64;
const unsigned int ImageSizeHighest = 2048;
const size_t       FileListHighest  = 500;
const int          FileListDepth    = 3;

json slice_start(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);

    if (plater.model().objects.empty())
        throw ToolError("The project has no object to slice.");
    if (wxGetApp().is_slice_version_blocked())
        throw ToolError("This version of the application is not allowed to slice. See the message in the window.");

    const bool all = bool_argument(arguments, "all", false);
    if (all && has_argument(arguments, "plate"))
        throw ToolError("Give either \"plate\" or \"all\", not both.");

    json result;
    if (all) {
        plater.update(true, true);
        wxPostEvent(&plater, SimpleEvent(EVT_GLTOOLBAR_SLICE_ALL));
        result["started"] = "all plates";
    } else {
        size_t index = static_cast<size_t>(plates.get_curr_plate_index());
        if (has_argument(arguments, "plate")) {
            plate_argument(plates, arguments, index);
            if (static_cast<int>(index) != plates.get_curr_plate_index() && plater.select_plate(static_cast<int>(index)) != 0)
                throw ToolError("The plate could not be selected.");
        }
        PartPlate *plate = plates.get_plate(static_cast<int>(index));
        if (plate == nullptr || !plate->has_printable_instances())
            throw ToolError("The plate has no printable object.");
        plater.update(true, true);
        wxPostEvent(&plater, SimpleEvent(EVT_GLTOOLBAR_SLICE_PLATE));
        result["started"] = "plate";
        result["plate"]   = index + 1;
    }
    result["note"] = "Slicing runs in the background and the window switches to the preview. Call slice_status until "
                     "slicing is false, then slice_result. If a plate does not become sliced, the reason is shown in the window.";
    return result;
}

json slice_status()
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();

    json items = json::array();
    const size_t count = plate_count_of(plates);
    for (size_t i = 0; i < count; ++i) {
        PartPlate *plate = plates.get_plate(static_cast<int>(i));
        if (plate == nullptr)
            continue;
        const float percent = plate->get_slicing_percent();
        json item;
        item["plate"]            = i + 1;
        item["has_objects"]      = plate->has_printable_instances();
        item["sliced"]           = plate->is_slice_result_valid();
        item["progress_percent"] = percent < 0.f ? json(nullptr) : json(round3(percent));
        item["can_slice"]        = plate->can_slice();
        item["ready_to_print"]   = plate->is_slice_result_ready_for_print();
        items.push_back(std::move(item));
    }
    return json{{"slicing", plater.is_background_process_slicing()},
                {"current_plate", plates.get_curr_plate_index() + 1},
                {"plates", std::move(items)}};
}

json slice_result(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    size_t         index  = 0;
    PartPlate &    plate  = plate_argument(plates, arguments, index);

    GCodeProcessorResult *result = plate.get_slice_result();
    if (!plate.is_slice_result_valid() || result == nullptr)
        throw ToolError("The plate is not sliced. Call slice_start, wait with slice_status, then try again.");

    const PrintEstimatedStatistics &stats  = result->print_statistics;
    const PrintEstimatedStatistics::Mode &normal = stats.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)];

    json info;
    info["plate"]              = index + 1;
    info["ready_to_print"]     = plate.is_slice_result_ready_for_print();
    info["print_time_seconds"] = static_cast<long long>(normal.time);
    info["prepare_time_seconds"] = static_cast<long long>(normal.prepare_time);
    info["layer_count"]        = normal.layers_times.size();
    info["filament_changes"]   = stats.total_filament_changes;

    auto volume_of = [](const std::map<size_t, double> &volumes, size_t id) {
        const auto it = volumes.find(id);
        return it == volumes.end() ? 0.0 : it->second;
    };

    double total_grams  = 0.0;
    double total_metres = 0.0;
    json   filaments    = json::array();
    for (const std::pair<const size_t, double> &entry : stats.total_volumes_per_extruder) {
        const size_t id       = entry.first;
        const double volume   = entry.second;
        const double diameter = id < result->filament_diameters.size() ? double(result->filament_diameters[id]) : 0.0;
        const double density  = id < result->filament_densities.size() ? double(result->filament_densities[id]) : 0.0;
        const double area     = PI * 0.25 * diameter * diameter;
        const double metres   = area < EPSILON ? 0.0 : 0.001 * volume / area;
        const double grams    = volume * density * 0.001;
        total_grams += grams;
        total_metres += metres;
        json item;
        item["filament"]          = id + 1;
        item["metres"]            = round3(metres);
        item["grams"]             = round3(grams);
        item["model_mm3"]         = round3(volume_of(stats.model_volumes_per_extruder, id));
        item["support_mm3"]       = round3(volume_of(stats.support_volumes_per_extruder, id));
        item["prime_tower_mm3"]   = round3(volume_of(stats.wipe_tower_volumes_per_extruder, id));
        item["flushed_mm3"]       = round3(volume_of(stats.flush_per_filament, id));
        filaments.push_back(std::move(item));
    }
    info["filaments"]    = std::move(filaments);
    info["total_grams"]  = round3(total_grams);
    info["total_metres"] = round3(total_metres);

    json warnings = json::array();
    for (GCodeProcessorResult::SliceWarning &warning : result->warnings) {
        json item;
        item["level"]  = warning.level == 2 ? "error" : (warning.level == 1 ? "warning" : "tip");
        item["code"]   = warning.msg;
        item["text"]   = into_u8(Plater::get_slice_warning_string(warning));
        item["params"] = warning.params;
        warnings.push_back(std::move(item));
    }
    info["warnings"] = std::move(warnings);

    // What the slicing steps themselves reported, such as an object that needs supports: the
    // window shows these as notifications.
    json process = json::array();
    if (Print *print = plate.fff_print()) {
        const auto add = [&process](const PrintStateBase::StateWithWarnings &state, const std::string &object) {
            for (const PrintStateBase::Warning &warning : state.warnings) {
                if (!warning.current)
                    continue;
                json item;
                item["level"] = warning.level == PrintStateBase::WarningLevel::CRITICAL ? "error" : "warning";
                item["text"]  = warning.message;
                if (!object.empty())
                    item["object"] = object;
                process.push_back(std::move(item));
            }
        };
        for (int step = 0; step < static_cast<int>(psCount); ++step)
            add(print->step_state_with_warnings(static_cast<PrintStep>(step)), std::string());
        for (const PrintObject *object : print->objects())
            if (object != nullptr)
                for (int step = 0; step < static_cast<int>(posCount); ++step)
                    add(object->step_state_with_warnings(static_cast<PrintObjectStep>(step)), object->model_object() != nullptr ? object->model_object()->name : std::string());
    }
    info["process_warnings"] = std::move(process);

    // Per object what the slice holds, to tell where supports were made.
    json sliced_objects = json::array();
    if (Print *print = plate.fff_print())
        for (const PrintObject *object : print->objects()) {
            if (object == nullptr)
                continue;
            size_t support_layers = 0;
            double lowest = 0., highest = 0.;
            for (const SupportLayer *layer : object->support_layers()) {
                if (layer == nullptr || (layer->support_islands.empty() && layer->base_areas.empty()))
                    continue;
                if (support_layers == 0)
                    lowest = layer->print_z - layer->height;
                highest = layer->print_z;
                ++support_layers;
            }
            json item;
            item["object"]         = object->model_object() != nullptr ? object->model_object()->name : std::string();
            item["layers"]         = object->layer_count();
            item["support_layers"] = support_layers;
            if (support_layers > 0)
                item["support_z"] = json::array({round3(lowest), round3(highest)});
            sliced_objects.push_back(std::move(item));
        }
    info["sliced_objects"] = std::move(sliced_objects);

    info["toolpath_outside_plate"] = result->toolpath_outside;
    info["check_error_code"]       = result->gcode_check_result.error_code;
    if (result->conflict_result.has_value())
        info["conflict"] = json{{"object_1", result->conflict_result->_objName1},
                                {"object_2", result->conflict_result->_objName2},
                                {"height_mm", round3(result->conflict_result->_height)}};
    else
        info["conflict"] = nullptr;
    return info;
}

json export_gcode(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);
    size_t     index = 0;
    PartPlate &plate = plate_argument(plates, arguments, index);

    if (!plate.is_slice_result_valid())
        throw ToolError("The plate is not sliced. Call slice_start, wait with slice_status, then try again.");
    const std::string source = plate.get_gcode_filename();
    boost::system::error_code ec;
    if (source.empty() || !fs::is_regular_file(fs::path(source), ec))
        throw ToolError("The sliced G-code of this plate is not available. Slice the plate again.");

    const fs::path target = checked_output_file(string_argument(arguments, "path"), {".gcode"}, bool_argument(arguments, "overwrite", false));

    std::string error;
    if (copy_file(source, target.string(), error, false) != SUCCESS)
        throw ToolError("The G-code file could not be written" + (error.empty() ? std::string(".") : ": " + error));
    return json{{"plate", index + 1}, {"path", target.string()}};
}

json export_sliced_3mf(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);

    const bool all = bool_argument(arguments, "all", false);
    if (all && has_argument(arguments, "plate"))
        throw ToolError("Give either \"plate\" or \"all\", not both.");

    int    plate_id = PLATE_ALL_IDX;
    size_t index    = 0;
    if (all) {
        const size_t count = plate_count_of(plates);
        for (size_t i = 0; i < count; ++i) {
            PartPlate *plate = plates.get_plate(static_cast<int>(i));
            if (plate != nullptr && plate->has_printable_instances() && !plate->is_slice_result_valid())
                throw ToolError("Plate " + std::to_string(i + 1) + " is not sliced. Slice all plates first.");
        }
    } else {
        PartPlate &plate = plate_argument(plates, arguments, index);
        if (!plate.is_slice_result_valid())
            throw ToolError("The plate is not sliced. Call slice_start, wait with slice_status, then try again.");
        // The window always exports the current plate; do the same.
        if (static_cast<int>(index) != plates.get_curr_plate_index() && plater.select_plate(static_cast<int>(index)) != 0)
            throw ToolError("The plate could not be selected.");
        plate_id = static_cast<int>(index);
    }

    const fs::path target = checked_output_file(string_argument(arguments, "path"), {".gcode.3mf"}, bool_argument(arguments, "overwrite", false));

    const SaveStrategy strategy = SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::WithGcode | SaveStrategy::SkipModel;
    if (plater.export_3mf(target, strategy, plate_id) < 0)
        throw ToolError("The sliced file could not be written.");

    json result;
    result["path"] = target.string();
    if (all)
        result["plates"] = "all";
    else
        result["plate"] = index + 1;
    return result;
}

json view_render(const json &arguments)
{
    Plater &        plater    = require_plater();
    size_t          index     = 0;
    const ViewFrame frame     = frame_argument(plater, arguments, index);

    unsigned int size = ImageSizeDefault;
    if (has_argument(arguments, "size")) {
        const json &value = arguments.at("size");
        if (!value.is_number_integer() || value.get<long long>() < static_cast<long long>(ImageSizeLowest) ||
            value.get<long long>() > static_cast<long long>(ImageSizeHighest))
            throw ToolError("Argument \"size\" must be a whole number between " + std::to_string(ImageSizeLowest) + " and " +
                            std::to_string(ImageSizeHighest) + ".");
        size = static_cast<unsigned int>(value.get<long long>());
    }

    const size_t instances = instances_on_plate(plater, index);

    json result;
    result["plate"]        = index + 1;
    result["frame"]        = frame_json(frame, index);
    result["width"]        = size;
    result["height"]       = size;
    result["mm_per_pixel"] = round3(frame.extent / size);
    result["instances"]    = instances;
    if (instances == 0)
        result["note"] = "No object stands on this plate, so the picture shows the empty plate. See project_info for where the objects are; "
                         "object_transform with plate moves one onto a plate.";
    // Moved by the protocol layer into an image content block.
    PictureOptions options;
    picture_options_argument(arguments, options);
    if (options.sliced_supports) {
        const size_t layers      = sliced_support_layers(plater, index);
        result["support_layers"] = layers;
        if (layers == 0)
            result["supports_note"] = "No generated supports to draw: the plate is not sliced, its slice result came from a file, or the slice made none.";
    }
    result["_image"] = json{{"data", render_picture(plater, index, frame, size, options)}, {"mimeType", "image/png"}};
    return result;
}

void list_folder(const fs::path &folder, int depth, json &files, size_t &skipped)
{
    boost::system::error_code ec;
    fs::directory_iterator it(folder, ec);
    const fs::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        const fs::path path = it->path();
        boost::system::error_code item_ec;
        if (fs::is_directory(path, item_ec)) {
            if (depth > 1)
                list_folder(path, depth - 1, files, skipped);
            continue;
        }
        if (!fs::is_regular_file(path, item_ec))
            continue;
        const char *kind = nullptr;
        if (has_suffix(path, ".gcode.3mf"))
            kind = "sliced file";
        else if (has_suffix(path, ".3mf"))
            kind = "project or model";
        else if (has_suffix(path, ".stl") || has_suffix(path, ".step") || has_suffix(path, ".stp") || has_suffix(path, ".obj"))
            kind = "model";
        else if (has_suffix(path, ".gcode"))
            kind = "gcode";
        if (kind == nullptr)
            continue;
        if (files.size() >= FileListHighest) {
            ++skipped;
            continue;
        }
        const boost::uintmax_t bytes = fs::file_size(path, item_ec);
        files.push_back(json{{"path", path.string()}, {"kind", kind}, {"bytes", item_ec ? json(nullptr) : json(static_cast<unsigned long long>(bytes))}});
    }
}

json file_list()
{
    json   folders = json::array();
    json   files   = json::array();
    size_t skipped = 0;
    for (const fs::path &folder : allowed_folders()) {
        folders.push_back(folder.string());
        list_folder(folder, FileListDepth, files, skipped);
    }
    return json{{"folders", std::move(folders)}, {"files", std::move(files)}, {"not_listed", skipped}};
}

} // namespace

void register_slice_tools(ToolRegistry &registry, const UiRunner &run_on_ui)
{
    const json plate_property = json{{"type", "integer"}, {"minimum", 1}, {"description", "Plate number, counted from 1."}};
    const json path_property  = json{{"type", "string"}, {"description", "Absolute path inside a folder listed by file_list."}};
    const json overwrite_property = json{{"type", "boolean"}, {"description", "Replace an existing file. Default false."}};

    registry.add(Tool{
        "file_list",
        "Lists the folders the tools may read and write, and the model, project, sliced and G-code "
        "files found in them (up to three levels deep). Every path given to model_import, "
        "project_open, project_save, export_gcode or export_sliced_3mf must be inside one of these "
        "folders. Read-only.",
        empty_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return file_list(); }); }});

    registry.add(Tool{
        "slice_start",
        "Starts slicing, like the Slice button: one plate (default: the current plate; giving a plate "
        "selects it first) or all plates. Returns at once; slicing continues in the background and the "
        "window switches to the preview. Follow it with slice_status. Problems that stop slicing are "
        "shown as notifications in the window.",
        make_schema(json{{"plate", plate_property}, {"all", json{{"type", "boolean"}, {"description", "Slice every plate. Default false."}}}}),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return slice_start(arguments); }); }});

    registry.add(Tool{
        "slice_status",
        "Tells whether the application is slicing and, for every plate, whether it has printable "
        "objects, whether its slice result is valid, the progress in percent, whether it can be sliced "
        "and whether the result is ready to print. Read-only.",
        empty_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return slice_status(); }); }});

    registry.add(Tool{
        "slice_result",
        "Returns the result of a sliced plate: print time in seconds, number of layers, filament "
        "changes, filament use per slot (metres, grams, and volume in mm3 for the model, supports, "
        "prime tower and flushing), totals, the warnings and errors of the slice, whether toolpaths "
        "leave the plate and a detected collision between objects. Read-only.",
        make_schema(json{{"plate", plate_property}}, json::array({"plate"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return slice_result(arguments); }); }});

    registry.add(Tool{
        "export_gcode",
        "Writes the G-code of a sliced plate to a .gcode file. The plate must be sliced.",
        make_schema(json{{"plate", plate_property}, {"path", path_property}, {"overwrite", overwrite_property}}, json::array({"plate", "path"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return export_gcode(arguments); }); }});

    registry.add(Tool{
        "export_sliced_3mf",
        "Writes a sliced file (.gcode.3mf), the format Bambu printers print from: one plate (it "
        "becomes the current plate) or all plates. The plates must be sliced.",
        make_schema(json{{"plate", plate_property},
                         {"all", json{{"type", "boolean"}, {"description", "Export every plate. Default false."}}},
                         {"path", path_property},
                         {"overwrite", overwrite_property}},
                    json::array({"path"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return export_sliced_3mf(arguments); }); }});

    {
        json properties = json{{"size", json{{"type", "integer"}, {"minimum", ImageSizeLowest}, {"maximum", ImageSizeHighest}}},
                               {"shading", json{{"type", "string"}, {"enum", json::array({"colours", "shape", "supports"})},
                                                {"description", "shape draws every object in one grey, to read the relief alone; supports draws the "
                                                                "support painting, forced blue and blocked red. Default colours."}}},
                               {"overhangs", json{{"type", "boolean"},
                                                  {"description", "Mark in magenta the surface that hangs over at less than overhang_angle_deg from the plate "
                                                                  "and does not lie on it, where supports would be needed; the other colours are paled. "
                                                                  "Default false."}}},
                               {"sliced_supports", json{{"type", "boolean"},
                                                        {"description", "After slicing: draw in yellow the supports the slice generated, to see where they "
                                                                        "are. The answer holds support_layers. Default false."}}},
                               {"overhang_angle_deg", json{{"type", "number"}, {"description", "Default: support_threshold_angle of the process settings."}}},
                               {"edges", json{{"type", "boolean"},
                                              {"description", "Draw over the picture the edges of the model sharper than angle_deg, and its open borders: "
                                                              "where paint_view_fill stops with the same angle_deg. Default false."}}},
                               {"angle_deg", json{{"type", "number"}, {"description", "Angle for edges, default 25."}}}};
        add_view_properties(properties);
        registry.add(Tool{
            "view_render",
            std::string("Draws a picture of one plate with its objects and returns it as a PNG image, so the layout and the colours, "
                        "painted ones included, can be checked by looking. ") + ViewHelp +
                " Size is the width and height in pixels, 64 to 2048, default 768. The answer holds a frame object: pass it to "
                "view_pick and to the paint_view tools to work on exactly this picture. Use focus and zoom to look closely "
                "before painting details. Read-only.",
            make_schema(std::move(properties)),
            [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return view_render(arguments); }); }});
    }
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
