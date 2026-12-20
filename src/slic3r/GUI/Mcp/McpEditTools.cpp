#include "McpAppHelpers.hpp"
#include "McpFiles.hpp"

#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

// Tools that change the project: open, save, import, transform, copy, delete,
// plates, arrange, orient, undo and redo. Each one calls the functions the
// window calls. Everything here runs on the UI thread.

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

namespace fs = boost::filesystem;

const int    CopiesHighest    = 100;
const size_t ImportFilesHighest = 50;
const double ScaleLowest      = 0.0001;
const double ScaleHighest     = 10000.0;
const double PositionHighest  = 100000.0;

const char *const DialogNote = "If the window shows a question, this call waits until the user answers it.";

bool project_has_unsaved_work(Plater &plater)
{
    return !plater.model().objects.empty() && plater.is_project_dirty();
}

bool presets_modified()
{
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    return bundle != nullptr && (bundle->printers.current_is_dirty() || bundle->prints.current_is_dirty() || bundle->filaments.current_is_dirty());
}

// Makes sure replacing the project asks nothing: refuses unless the caller
// accepted to lose unsaved work, then drops unsaved preset changes.
void prepare_to_replace_project(Plater &plater, const json &arguments)
{
    const bool discard = bool_argument(arguments, "discard_unsaved", false);
    if (!discard) {
        if (project_has_unsaved_work(plater))
            throw ToolError("The project has unsaved changes. Call project_save first, or pass discard_unsaved true to lose them.");
        if (presets_modified())
            throw ToolError("Printer, process or filament settings have unsaved changes. Pass discard_unsaved true to lose them.");
    }
    if (PresetBundle *bundle = wxGetApp().preset_bundle) {
        bundle->printers.discard_current_changes();
        bundle->prints.discard_current_changes();
        bundle->filaments.discard_current_changes();
    }
}

json object_brief(Plater &plater, size_t index)
{
    const Model &model = plater.model();
    json item;
    item["object"] = index + 1;
    item["name"]   = index < model.objects.size() && model.objects[index] != nullptr ? json(model.objects[index]->name) : json(nullptr);
    return item;
}

json project_new(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    prepare_to_replace_project(plater, arguments);
    if (plater.new_project(true) == wxID_CANCEL)
        throw ToolError("The new project was not created.");
    return json{{"name", into_u8(plater.get_project_name())}};
}

json project_open(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    const fs::path file = checked_input_file(string_argument(arguments, "path"), {".3mf"});
    if (has_suffix(file, ".gcode.3mf"))
        throw ToolError("This is a sliced file, not a project. Open a project .3mf file.");
    prepare_to_replace_project(plater, arguments);
    // Start from an empty project so that opening asks nothing about the old one.
    if (plater.new_project(true) == wxID_CANCEL)
        throw ToolError("The current project could not be closed.");
    if (plater.load_project(from_u8(file.string())) == wxID_CANCEL)
        throw ToolError("The project was not opened.");
    if (plater.model().objects.empty())
        throw ToolError("The file was read but the project has no object. See the messages in the window.");
    return json{{"name", into_u8(plater.get_project_name())},
                {"file", into_u8(plater.get_project_filename(".3mf"))},
                {"object_count", plater.model().objects.size()},
                {"plate_count", plater.get_partplate_list().get_plate_count()}};
}

json project_save(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    if (plater.model().objects.empty())
        throw ToolError("The project has no object to save.");

    if (has_argument(arguments, "path")) {
        const fs::path file = checked_output_file(string_argument(arguments, "path"), {".3mf"}, bool_argument(arguments, "overwrite", false));
        if (has_suffix(file, ".gcode.3mf"))
            throw ToolError("A project file must end with .3mf, not .gcode.3mf. Use export_sliced_3mf for sliced files.");
        plater.set_project_filename(from_u8(file.string()));
    } else if (plater.get_project_filename(".3mf").IsEmpty())
        throw ToolError("The project was never saved. Give a \"path\".");

    if (plater.save_project(false) != wxID_YES)
        throw ToolError("The project was not saved.");
    return json{{"file", into_u8(plater.get_project_filename(".3mf"))}};
}

json model_import(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);

    if (!has_argument(arguments, "paths") || !arguments.at("paths").is_array() || arguments.at("paths").empty())
        throw ToolError("Argument \"paths\" must be a list with at least one file path.");
    if (arguments.at("paths").size() > ImportFilesHighest)
        throw ToolError("Too many files in one call; the limit is " + std::to_string(ImportFilesHighest) + ".");

    std::vector<fs::path> files;
    for (const json &entry : arguments.at("paths")) {
        if (!entry.is_string())
            throw ToolError("Argument \"paths\" must be a list of file paths.");
        const fs::path file = checked_input_file(entry.get<std::string>(), {".stl", ".step", ".stp", ".obj", ".3mf"});
        if (has_suffix(file, ".gcode.3mf"))
            throw ToolError("A sliced file cannot be imported as a model.");
        files.push_back(file);
    }

    if (has_argument(arguments, "plate")) {
        size_t index = 0;
        plate_argument(plates, arguments, index);
        if (static_cast<int>(index) != plates.get_curr_plate_index() && plater.select_plate(static_cast<int>(index)) != 0)
            throw ToolError("The plate could not be selected.");
    }

    std::vector<size_t> added;
    {
        Plater::TakeSnapshot snapshot(&plater, "Import Objects");
        added = plater.load_files(files, LoadStrategy::LoadModel, false);
    }
    if (added.empty())
        throw ToolError("Nothing was imported. The file may hold no geometry, or the import was cancelled in the window.");

    json objects = json::array();
    bool outside = false;
    for (size_t index : added) {
        json       item     = object_brief(plater, index);
        const int  home     = plates.find_instance_belongs(static_cast<int>(index), 0);
        item["plate"]       = home >= 0 ? json(home + 1) : json(nullptr);
        outside            |= home < 0;
        objects.push_back(std::move(item));
    }
    return json{{"plate", plates.get_curr_plate_index() + 1},
                {"objects", std::move(objects)},
                {"note", outside ? "At least one new object does not stand fully on a plate (plate is null). Move it with object_transform and its plate "
                                   "argument, or call plate_arrange and wait with app_status, then check with project_info."
                                 : "New objects are placed at the centre of the plate and may overlap others: call plate_arrange, wait with app_status, "
                                   "then check with project_info."}};
}

json object_transform(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);

    size_t       object_idx = 0;
    ModelObject &object     = object_argument(plater, arguments, object_idx);

    size_t instance_idx = 0;
    if (has_argument(arguments, "instance"))
        instance_idx = index_argument(arguments, "instance", object.instances.size(), "instance");
    else if (object.instances.empty())
        throw ToolError("The object has no instance.");
    ModelInstance *instance = object.instances[instance_idx];
    if (instance == nullptr)
        throw ToolError("The instance is not available.");

    const bool has_position = has_argument(arguments, "position");
    const bool has_move     = has_argument(arguments, "move_by");
    const bool has_rotation = has_argument(arguments, "rotation_deg");
    const bool has_scale    = has_argument(arguments, "scale");
    if (!has_position && !has_move && !has_rotation && !has_scale)
        throw ToolError("Give at least one of \"position\", \"move_by\", \"rotation_deg\" or \"scale\".");
    if (has_position && has_move)
        throw ToolError("Give either \"position\" or \"move_by\", not both.");

    Vec3d offset   = instance->get_offset();
    Vec3d rotation = instance->get_rotation();
    Vec3d scale    = instance->get_scaling_factor();

    if (has_position) {
        offset = vec3_argument(arguments, "position");
        if (has_argument(arguments, "plate")) {
            size_t     plate_idx = 0;
            PartPlate &plate     = plate_argument(plates, arguments, plate_idx);
            const Vec3d origin   = plate.get_origin();
            offset.x() += origin.x();
            offset.y() += origin.y();
        }
    } else if (has_argument(arguments, "plate"))
        throw ToolError("\"plate\" is only used together with \"position\".");
    if (has_move)
        offset += vec3_argument(arguments, "move_by");
    for (int axis = 0; axis < 3; ++axis)
        if (!std::isfinite(offset[axis]) || std::abs(offset[axis]) > PositionHighest)
            throw ToolError("The position is out of range.");

    if (has_rotation) {
        const Vec3d degrees = vec3_argument(arguments, "rotation_deg");
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(degrees[axis]) || std::abs(degrees[axis]) > 36000.0)
                throw ToolError("The rotation is out of range.");
            rotation[axis] = Geometry::deg2rad(degrees[axis]);
        }
    }

    if (has_scale) {
        const json &value = arguments.at("scale");
        if (value.is_number())
            scale = Vec3d(value.get<double>(), value.get<double>(), value.get<double>());
        else
            scale = vec3_argument(arguments, "scale");
        for (int axis = 0; axis < 3; ++axis)
            if (!std::isfinite(scale[axis]) || scale[axis] < ScaleLowest || scale[axis] > ScaleHighest)
                throw ToolError("Scale factors must be between 0.0001 and 10000 (1 keeps the size).");
    }

    const bool drop = bool_argument(arguments, "drop_to_plate", true);

    plater.take_snapshot("Transform Object");
    instance->set_offset(offset);
    if (has_rotation)
        instance->set_rotation(rotation);
    if (has_scale)
        instance->set_scaling_factor(scale);
    object.invalidate_bounding_box();
    if (drop) {
        const double min_z = object.get_instance_min_z(instance_idx);
        if (std::abs(min_z) > EPSILON)
            object.translate_instance(instance_idx, Vec3d(0.0, 0.0, -min_z));
        object.invalidate_bounding_box();
    }

    plates.notify_instance_update(static_cast<int>(object_idx), static_cast<int>(instance_idx));
    if (ObjectList *list = wxGetApp().obj_list()) {
        list->update_info_items(object_idx);
        list->update_plate_values_for_items();
    }
    plater.update();
    plater.object_list_changed();

    const int plate = plates.find_instance(static_cast<int>(object_idx), static_cast<int>(instance_idx));
    const Vec3d final_rotation = instance->get_rotation();
    const BoundingBoxf3 box    = object.instance_bounding_box(instance_idx);
    json result;
    result["object"]       = object_idx + 1;
    result["instance"]     = instance_idx + 1;
    result["plate"]        = plate < 0 ? json(nullptr) : json(plate + 1);
    result["position"]     = vec3_json(instance->get_offset());
    result["rotation_deg"] = json::array({round3(Geometry::rad2deg(final_rotation.x())), round3(Geometry::rad2deg(final_rotation.y())),
                                          round3(Geometry::rad2deg(final_rotation.z()))});
    result["scale"]        = vec3_json(instance->get_scaling_factor());
    result["bounding_box"] = box.defined ? json{{"min", vec3_json(box.min)}, {"max", vec3_json(box.max)}, {"size", vec3_json(box.size())}} : json(nullptr);
    if (plate < 0)
        result["note"] = "The object is now outside every plate.";
    return result;
}

json object_delete(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    size_t            index = 0;
    const std::string name  = object_argument(plater, arguments, index).name;
    plater.take_snapshot("Delete Object");
    plater.remove(index);
    return json{{"deleted", name},
                {"object_count", plater.model().objects.size()},
                {"note", "Objects after the deleted one moved up by one number: call project_info."}};
}

json object_copy(const json &arguments)
{
    Plater &plater = require_plater();
    require_idle(plater);
    size_t index = 0;
    object_argument(plater, arguments, index);

    int copies = 1;
    if (has_argument(arguments, "copies")) {
        const json &value = arguments.at("copies");
        if (!value.is_number_integer() || value.get<long long>() < 1 || value.get<long long>() > CopiesHighest)
            throw ToolError("Argument \"copies\" must be a whole number between 1 and " + std::to_string(CopiesHighest) + ".");
        copies = static_cast<int>(value.get<long long>());
    }

    GLCanvas3D *canvas = plater.get_view3D_canvas3D();
    if (canvas == nullptr)
        throw ToolError("The 3D view is not available.");

    const size_t before = plater.model().objects.size();
    Selection &  selection = canvas->get_selection();
    selection.add_object(static_cast<unsigned int>(index), true);
    if (selection.is_empty())
        throw ToolError("The object could not be selected. Switch the window to the Prepare view and try again.");
    // Same as the Clone command: copies become new objects.
    selection.clone(copies);
    if (ObjectList *list = wxGetApp().obj_list())
        list->update_selections();

    const size_t after = plater.model().objects.size();
    if (after <= before)
        throw ToolError("No copy was made.");
    json objects = json::array();
    for (size_t i = before; i < after; ++i)
        objects.push_back(object_brief(plater, i));
    return json{{"objects", std::move(objects)}, {"note", "Copies may overlap other objects: call plate_arrange."}};
}

json plate_add()
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);
    if (!plater.can_add_plate())
        throw ToolError("No more plates can be added.");
    const int before = plates.get_plate_count();
    plates.add_plate();
    plater.update();
    if (plates.get_plate_count() <= before)
        throw ToolError("The plate was not added.");
    return json{{"plate", plates.get_plate_count()}, {"plate_count", plates.get_plate_count()}, {"current_plate", plates.get_curr_plate_index() + 1}};
}

json plate_remove(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);
    size_t index = 0;
    plate_argument(plates, arguments, index);
    if (plates.get_plate_count() <= 1)
        throw ToolError("The only plate cannot be removed.");
    if (plater.delete_plate(static_cast<int>(index)) != 0)
        throw ToolError("The plate was not removed.");
    return json{{"plate_count", plates.get_plate_count()},
                {"object_count", plater.model().objects.size()},
                {"note", "Plates after the removed one moved up by one number, and object numbers may have changed: call project_info."}};
}

json plate_select(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);
    size_t index = 0;
    plate_argument(plates, arguments, index);
    if (plater.select_plate(static_cast<int>(index)) != 0)
        throw ToolError("The plate could not be selected.");
    return json{{"current_plate", plates.get_curr_plate_index() + 1}};
}

// Shared by arrange and orient: selects the plate when one is given.
bool select_scope(Plater &plater, PartPlateList &plates, const json &arguments, json &result)
{
    const bool all = bool_argument(arguments, "all", false);
    if (all && has_argument(arguments, "plate"))
        throw ToolError("Give either \"plate\" or \"all\", not both.");
    if (all) {
        result["scope"] = "all plates";
        return true;
    }
    size_t index = static_cast<size_t>(plates.get_curr_plate_index());
    if (has_argument(arguments, "plate")) {
        plate_argument(plates, arguments, index);
        if (static_cast<int>(index) != plates.get_curr_plate_index() && plater.select_plate(static_cast<int>(index)) != 0)
            throw ToolError("The plate could not be selected.");
    }
    PartPlate *plate = plates.get_plate(static_cast<int>(index));
    if (plate == nullptr || plate->empty())
        throw ToolError("The plate has no object.");
    if (plate->is_locked())
        throw ToolError("The plate is locked.");
    result["scope"] = "plate";
    result["plate"] = index + 1;
    return false;
}

json plate_arrange(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);
    if (plater.model().objects.empty())
        throw ToolError("The project has no object to arrange.");

    json       result;
    const bool all = select_scope(plater, plates, arguments, result);
    if (!plater.last_arrange_job_is_finished())
        throw ToolError("An arrange job is already running.");
    plater.set_prepare_state(all ? Job::PREPARE_STATE_DEFAULT : Job::PREPARE_STATE_MENU);
    plater.arrange();
    result["note"] = "Arranging runs in the background. Call app_status until busy.job and busy.arranging are false, then project_info or object_info "
                     "to read the new positions. Objects that do not fit are placed outside the plate.";
    return result;
}

json plate_orient(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);
    if (plater.model().objects.empty())
        throw ToolError("The project has no object to orient.");

    json result;
    if (select_scope(plater, plates, arguments, result))
        throw ToolError("Auto orient works on one plate at a time: give a \"plate\".");
    plater.set_prepare_state(Job::PREPARE_STATE_MENU);
    plater.orient();
    result["note"] = "Orienting runs in the background. Call app_status until busy.job is false, then object_info to read the new rotation.";
    return result;
}

bool bed_type_from_name(const std::string &name, BedType &type)
{
    static const std::pair<const char *, BedType> names[] = {{"Default Plate", btDefault},     {"Cool Plate", btPC},
                                                             {"Engineering Plate", btEP},      {"High Temp Plate", btPEI},
                                                             {"Textured PEI Plate", btPTE},    {"Supertack Plate", btSuperTack},
                                                             {"3D Effect Plate", bt3DEffect}};
    for (const std::pair<const char *, BedType> &entry : names)
        if (name == entry.first) {
            type = entry.second;
            return true;
        }
    return false;
}

json plate_set(const json &arguments)
{
    Plater &       plater = require_plater();
    PartPlateList &plates = plater.get_partplate_list();
    require_idle(plater);
    size_t     index = 0;
    PartPlate &plate = plate_argument(plates, arguments, index);

    const bool has_name   = has_argument(arguments, "name");
    const bool has_bed    = has_argument(arguments, "bed_type");
    const bool has_locked = has_argument(arguments, "locked");
    if (!has_name && !has_bed && !has_locked)
        throw ToolError("Give at least one of \"name\", \"bed_type\" or \"locked\".");

    std::string name;
    if (has_name) {
        name = string_argument(arguments, "name");
        if (name.size() > 250 || Plater::has_illegal_filename_characters(name))
            throw ToolError("The plate name is too long or holds characters that are not allowed in file names.");
    }
    BedType bed = btDefault;
    if (has_bed && !bed_type_from_name(string_argument(arguments, "bed_type"), bed))
        throw ToolError("Unknown bed type. Use one of: Default Plate, Cool Plate, Engineering Plate, High Temp Plate, "
                        "Textured PEI Plate, Supertack Plate, 3D Effect Plate.");
    const bool locked = bool_argument(arguments, "locked", false);

    json changed = json::object();
    if (has_name) {
        // Takes its own undo snapshot.
        plate.set_plate_name(name);
        changed["name"] = plate.get_plate_name();
    }
    if (has_bed) {
        plater.take_snapshot("Change Bed Type");
        plate.set_bed_type(bed);
        plater.update_project_dirty_from_presets();
        plater.set_plater_dirty(true);
        changed["bed_type"] = string_argument(arguments, "bed_type");
    }
    if (has_locked) {
        plater.take_snapshot("lock partplate");
        plates.lock_plate(static_cast<int>(index), locked);
        changed["locked"] = plate.is_locked();
    }
    plater.update();
    return json{{"plate", index + 1}, {"changed", std::move(changed)}};
}

json undo_redo(bool undo)
{
    Plater &plater = require_plater();
    require_idle(plater);
    if (undo) {
        if (!plater.can_undo())
            throw ToolError("Nothing to undo, or the window is not showing the Prepare view.");
        plater.undo();
    } else {
        if (!plater.can_redo())
            throw ToolError("Nothing to redo, or the window is not showing the Prepare view.");
        plater.redo();
    }
    return json{{"can_undo", plater.can_undo()}, {"can_redo", plater.can_redo()}, {"object_count", plater.model().objects.size()}};
}

} // namespace

void register_edit_tools(ToolRegistry &registry, const UiRunner &run_on_ui)
{
    const json plate_property   = json{{"type", "integer"}, {"minimum", 1}, {"description", "Plate number, counted from 1."}};
    const json object_property  = json{{"type", "integer"}, {"minimum", 1}, {"description", "Object number from project_info, counted from 1."}};
    const json discard_property = json{{"type", "boolean"}, {"description", "Lose unsaved changes of the open project and of the settings. Default false."}};
    const json vec3_property    = json{{"type", "array"}, {"items", json{{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}};
    const json all_property     = json{{"type", "boolean"}, {"description", "Work on every plate. Default false."}};

    registry.add(Tool{
        "project_new",
        std::string("Closes the open project and starts an empty one. Refused when the project or the settings have unsaved "
                    "changes, unless discard_unsaved is true. ") + DialogNote,
        make_schema(json{{"discard_unsaved", discard_property}}),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return project_new(arguments); }); }});

    registry.add(Tool{
        "project_open",
        std::string("Opens a project file (.3mf), replacing the open project. Refused when the project or the settings have "
                    "unsaved changes, unless discard_unsaved is true. The path must be inside a folder listed by file_list. "
                    "The window may show its usual messages for a project made with other printers or versions. ") + DialogNote,
        make_schema(json{{"path", json{{"type", "string"}, {"description", "Absolute path of a .3mf project."}}}, {"discard_unsaved", discard_property}},
                    json::array({"path"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return project_open(arguments); }); }});

    registry.add(Tool{
        "project_save",
        "Saves the project. Without a path it saves to the file the project was opened from or last saved to. With a path "
        "(.3mf, inside a folder listed by file_list) it saves there and the project keeps that file.",
        make_schema(json{{"path", json{{"type", "string"}, {"description", "Absolute path of the .3mf file to write."}}},
                         {"overwrite", json{{"type", "boolean"}, {"description", "Replace an existing file at path. Default false."}}}}),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return project_save(arguments); }); }});

    registry.add(Tool{
        "model_import",
        std::string("Adds model files (.stl, .step, .stp, .obj, .3mf) to the project as new objects on the current plate, or on "
                    "the given plate, which becomes current. Paths must be inside a folder listed by file_list. Returns the "
                    "numbers of the new objects. The window may ask about units for a very small or very large model. ") + DialogNote,
        make_schema(json{{"paths", json{{"type", "array"}, {"items", json{{"type", "string"}}}, {"minItems", 1}, {"description", "Absolute file paths."}}},
                         {"plate", plate_property}},
                    json::array({"paths"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return model_import(arguments); }); }});

    registry.add(Tool{
        "object_transform",
        "Moves, rotates or scales an object. position is the new place of the object origin in mm, in world coordinates, or "
        "relative to the origin of a plate when plate is given (z is the height above the plate); move_by shifts it instead. "
        "rotation_deg sets the rotation angles around x, y and z in degrees. scale sets the scale factors, one number or "
        "[x, y, z], where 1 is the original size. By default the object is then lowered or raised to rest on the plate "
        "(drop_to_plate). Returns the new position, rotation, scale and bounding box. Can be undone.",
        make_schema(json{{"object", object_property},
                         {"instance", json{{"type", "integer"}, {"minimum", 1}, {"description", "Instance number, default 1."}}},
                         {"position", vec3_property},
                         {"plate", plate_property},
                         {"move_by", vec3_property},
                         {"rotation_deg", vec3_property},
                         {"scale", json{{"description", "One factor for all axes, or [x, y, z]."}}},
                         {"drop_to_plate", json{{"type", "boolean"}, {"description", "Rest the object on the plate afterwards. Default true."}}}},
                    json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return object_transform(arguments); }); }});

    registry.add(Tool{
        "object_delete",
        "Removes an object from the project. Objects after it get a number one lower. Can be undone.",
        make_schema(json{{"object", object_property}}, json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return object_delete(arguments); }); }});

    registry.add(Tool{
        "object_copy",
        "Makes copies of an object, like the Clone command: each copy is a new object with the same settings. Returns the "
        "numbers of the new objects. Can be undone.",
        make_schema(json{{"object", object_property}, {"copies", json{{"type", "integer"}, {"minimum", 1}, {"maximum", CopiesHighest}, {"description", "Default 1."}}}},
                    json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return object_copy(arguments); }); }});

    registry.add(Tool{
        "plate_add",
        "Adds an empty plate at the end and makes it the current plate. Can be undone.",
        empty_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return plate_add(); }); }});

    registry.add(Tool{
        "plate_remove",
        "Removes a plate. The objects that were on it stay in the project, outside the plates. The only plate cannot be "
        "removed. Can be undone.",
        make_schema(json{{"plate", plate_property}}, json::array({"plate"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return plate_remove(arguments); }); }});

    registry.add(Tool{
        "plate_select",
        "Makes a plate the current one, the plate the window shows and slices by default.",
        make_schema(json{{"plate", plate_property}}, json::array({"plate"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return plate_select(arguments); }); }});

    registry.add(Tool{
        "plate_arrange",
        "Arranges objects automatically so that they do not touch, like the Arrange command, with the arrange settings of "
        "the window: one plate (default: the current plate; giving a plate selects it) or all plates, where objects may move "
        "to other plates. Returns at once; follow it with app_status. Can be undone.",
        make_schema(json{{"plate", plate_property}, {"all", all_property}}),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return plate_arrange(arguments); }); }});

    registry.add(Tool{
        "plate_orient",
        "Rotates the objects of one plate to the orientation the application judges best for printing, like the Auto Orient "
        "command (default: the current plate; giving a plate selects it). Returns at once; follow it with app_status. Can be "
        "undone.",
        make_schema(json{{"plate", plate_property}}),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return plate_orient(arguments); }); }});

    registry.add(Tool{
        "plate_set",
        "Changes properties of a plate: its name, its bed type (Default Plate follows the project setting; or Cool Plate, "
        "Engineering Plate, High Temp Plate, Textured PEI Plate, Supertack Plate, 3D Effect Plate) and whether it is locked "
        "against arranging.",
        make_schema(json{{"plate", plate_property},
                         {"name", json{{"type", "string"}}},
                         {"bed_type", json{{"type", "string"}}},
                         {"locked", json{{"type", "boolean"}}}},
                    json::array({"plate"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return plate_set(arguments); }); }});

    registry.add(Tool{
        "undo",
        "Undoes the last change of the project, like Ctrl+Z in the window.",
        empty_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return undo_redo(true); }); }});

    registry.add(Tool{
        "redo",
        "Redoes the change that was undone last, like Ctrl+Y in the window.",
        empty_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return undo_redo(false); }); }});
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
