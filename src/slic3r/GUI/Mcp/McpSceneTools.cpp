#include "McpToolHelpers.hpp"

#include <set>
#include <string>
#include <utility>

#include "libslic3r/libslic3r.h"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

// Read-only tools that describe the project: plates, objects, parts, instances.
// Everything here must run on the UI thread.

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

Plater &require_plater()
{
    Plater *plater = wxGetApp().plater();
    if (plater == nullptr)
        throw ToolError("The project view is not available.");
    return *plater;
}

const char *bed_type_name(BedType type)
{
    switch (type) {
    case btDefault: return "Default Plate";
    case btPC: return "Cool Plate";
    case btEP: return "Engineering Plate";
    case btPEI: return "High Temp Plate";
    case btPTE: return "Textured PEI Plate";
    case btSuperTack: return "Supertack Plate";
    case bt3DEffect: return "3D Effect Plate";
    default: return "unknown";
    }
}

const char *print_sequence_name(PrintSequence sequence)
{
    switch (sequence) {
    case PrintSequence::ByLayer: return "by layer";
    case PrintSequence::ByObject: return "by object";
    case PrintSequence::ByDefault: return "same as global";
    default: return "unknown";
    }
}

const char *volume_type_name(ModelVolumeType type)
{
    switch (type) {
    case ModelVolumeType::MODEL_PART: return "part";
    case ModelVolumeType::NEGATIVE_VOLUME: return "negative_part";
    case ModelVolumeType::PARAMETER_MODIFIER: return "modifier";
    case ModelVolumeType::SUPPORT_BLOCKER: return "support_blocker";
    case ModelVolumeType::SUPPORT_ENFORCER: return "support_enforcer";
    default: return "unknown";
    }
}

json box_json(const BoundingBoxf3 &box)
{
    if (!box.defined)
        return nullptr;
    return json{{"min", vec3_json(box.min)}, {"max", vec3_json(box.max)}, {"size", vec3_json(box.size())}};
}

json plate_number(PartPlateList &plates, size_t object_idx, size_t instance_idx)
{
    const int plate = plates.find_instance(static_cast<int>(object_idx), static_cast<int>(instance_idx));
    return plate < 0 ? json(nullptr) : json(plate + 1);
}

json serialized_options(const DynamicPrintConfig &config)
{
    json values = json::object();
    for (const std::string &key : config.keys()) {
        const ConfigOption *option = config.option(key);
        if (option == nullptr)
            continue;
        try {
            values[key] = option->serialize();
        } catch (const std::exception &) {
            values[key] = nullptr;
        }
    }
    return values;
}

json filament_slots()
{
    json slots = json::array();
    const PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return slots;

    const ConfigOptionStrings *colours = dynamic_cast<const ConfigOptionStrings *>(bundle->project_config.option("filament_colour"));
    for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
        const std::string &name = bundle->filament_presets[i];
        json slot;
        slot["slot"]   = i + 1;
        slot["preset"] = name;
        slot["colour"] = (colours != nullptr && i < colours->values.size()) ? json(colours->values[i]) : json(nullptr);
        slot["type"]   = nullptr;
        if (const Preset *preset = bundle->filaments.find_preset(name)) {
            const ConfigOptionStrings *types = dynamic_cast<const ConfigOptionStrings *>(preset->config.option("filament_type"));
            if (types != nullptr && !types->values.empty())
                slot["type"] = types->values.front();
        }
        slots.push_back(std::move(slot));
    }
    return slots;
}

json project_info()
{
    Plater &       plater = require_plater();
    const Model &  model  = plater.model();
    PartPlateList &plates = plater.get_partplate_list();

    const std::string project_file = into_u8(plater.get_project_filename(".3mf"));

    json info;
    info["name"] = into_u8(plater.get_project_name());
    info["file"] = project_file.empty() ? json(nullptr) : json(project_file);
    // Same rule as the window: an empty project has nothing worth saving.
    info["unsaved_changes"] = !model.objects.empty() && plater.is_project_dirty();

    json plate_items = json::array();
    const int plate_count = plates.get_plate_count();
    for (int i = 0; i < plate_count; ++i) {
        PartPlate *plate = plates.get_plate(i);
        if (plate == nullptr)
            continue;
        json item;
        item["plate"]          = i + 1;
        item["name"]           = plate->get_plate_name();
        item["instance_count"] = plate->get_obj_and_inst_set().size();
        item["sliced"]         = plate->is_slice_result_valid();
        plate_items.push_back(std::move(item));
    }
    info["plates"]        = std::move(plate_items);
    info["current_plate"] = plates.get_curr_plate_index() + 1;

    json object_items = json::array();
    for (size_t i = 0; i < model.objects.size(); ++i) {
        const ModelObject *object = model.objects[i];
        if (object == nullptr)
            continue;
        json item;
        item["object"]         = i + 1;
        item["name"]           = object->name;
        item["part_count"]     = object->volumes.size();
        item["instance_count"] = object->instances.size();
        item["printable"]      = object->printable;
        item["size"]           = nullptr;
        if (!object->instances.empty()) {
            const BoundingBoxf3 box = object->instance_bounding_box(0);
            if (box.defined)
                item["size"] = vec3_json(box.size());
        }
        json on_plates = json::array();
        std::set<int> seen;
        for (size_t k = 0; k < object->instances.size(); ++k) {
            const int plate = plates.find_instance(static_cast<int>(i), static_cast<int>(k));
            if (plate >= 0 && seen.insert(plate).second)
                on_plates.push_back(plate + 1);
        }
        item["plates"] = std::move(on_plates);
        object_items.push_back(std::move(item));
    }
    info["objects"]   = std::move(object_items);
    info["filaments"] = filament_slots();
    return info;
}

json plate_list()
{
    Plater &       plater = require_plater();
    const Model &  model  = plater.model();
    PartPlateList &plates = plater.get_partplate_list();

    json items = json::array();
    const int plate_count = plates.get_plate_count();
    for (int i = 0; i < plate_count; ++i) {
        PartPlate *plate = plates.get_plate(i);
        if (plate == nullptr)
            continue;

        const Vec3d origin = plate->get_origin();
        const Vec2d size   = plate->get_size();

        json item;
        item["plate"]     = i + 1;
        item["name"]      = plate->get_plate_name();
        item["current"]   = i == plates.get_curr_plate_index();
        item["locked"]    = plate->is_locked();
        item["printable"] = plate->is_printable();
        item["origin"]    = json::array({round3(origin.x()), round3(origin.y())});
        item["size"]      = json::array({round3(size.x()), round3(size.y())});

        item["bed_type"]                 = bed_type_name(plate->get_bed_type(false));
        item["effective_bed_type"]       = bed_type_name(plate->get_bed_type(true));
        item["print_sequence"]           = print_sequence_name(plate->get_print_seq());
        item["effective_print_sequence"] = print_sequence_name(plate->get_real_print_seq());

        json instances = json::array();
        for (const std::pair<int, int> &entry : plate->get_obj_and_inst_set()) {
            json instance;
            instance["object"]   = entry.first + 1;
            instance["instance"] = entry.second + 1;
            instance["name"]     = nullptr;
            if (entry.first >= 0 && static_cast<size_t>(entry.first) < model.objects.size() && model.objects[entry.first] != nullptr)
                instance["name"] = model.objects[entry.first]->name;
            instances.push_back(std::move(instance));
        }
        item["instances"] = std::move(instances);

        item["sliced"]         = plate->is_slice_result_valid();
        item["ready_to_print"] = plate->is_slice_result_ready_for_print();
        item["overrides"]      = serialized_options(*plate->config());
        items.push_back(std::move(item));
    }
    return json{{"plates", std::move(items)}};
}

json object_info(const json &arguments)
{
    Plater &       plater = require_plater();
    const Model &  model  = plater.model();
    PartPlateList &plates = plater.get_partplate_list();

    const size_t       object_idx = index_argument(arguments, "object", model.objects.size(), "object");
    const ModelObject *object     = model.objects[object_idx];
    if (object == nullptr)
        throw ToolError("The object is not available.");

    json info;
    info["object"]    = object_idx + 1;
    info["name"]      = object->name;
    info["printable"] = object->printable;

    const TriangleMeshStats stats = object->get_object_stl_stats();
    info["mesh"] = json{{"triangles", object->facets_count()},
                        {"volume_mm3", stats.volume < 0.f ? json(nullptr) : json(round3(stats.volume))},
                        {"open_edges", stats.open_edges}};

    json parts = json::array();
    for (size_t i = 0; i < object->volumes.size(); ++i) {
        const ModelVolume *volume = object->volumes[i];
        if (volume == nullptr)
            continue;
        json part;
        part["part"]      = i + 1;
        part["name"]      = volume->name;
        part["type"]      = volume_type_name(volume->type());
        part["filament"]  = volume->extruder_id();
        part["triangles"] = volume->mesh().facets_count();
        part["offset"]    = vec3_json(volume->get_offset());
        part["painted"]   = json{{"colour", volume->is_mm_painted()},
                                 {"support", volume->is_fdm_support_painted()},
                                 {"seam", volume->is_seam_painted()}};
        part["overrides"] = serialized_options(volume->config.get());
        parts.push_back(std::move(part));
    }
    info["parts"] = std::move(parts);

    json instances = json::array();
    for (size_t i = 0; i < object->instances.size(); ++i) {
        const ModelInstance *instance = object->instances[i];
        if (instance == nullptr)
            continue;
        const Vec3d rotation = instance->get_rotation();
        json item;
        item["instance"]     = i + 1;
        item["plate"]        = plate_number(plates, object_idx, i);
        item["printable"]    = object->printable && instance->printable;
        item["position"]     = vec3_json(instance->get_offset());
        item["rotation_deg"] = json::array({round3(Geometry::rad2deg(rotation.x())), round3(Geometry::rad2deg(rotation.y())),
                                            round3(Geometry::rad2deg(rotation.z()))});
        item["scale"]        = vec3_json(instance->get_scaling_factor());
        item["mirror"]       = vec3_json(instance->get_mirror());
        item["bounding_box"] = box_json(object->instance_bounding_box(i));
        instances.push_back(std::move(item));
    }
    info["instances"] = std::move(instances);

    info["painted"]   = json{{"colour", object->is_mm_painted()},
                             {"support", object->is_fdm_support_painted()},
                             {"seam", object->is_seam_painted()}};
    info["overrides"] = serialized_options(object->config.get());

    json ranges = json::array();
    for (const auto &range : object->layer_config_ranges) {
        json item;
        item["from_mm"]   = round3(range.first.first);
        item["to_mm"]     = round3(range.first.second);
        item["overrides"] = serialized_options(range.second.get());
        ranges.push_back(std::move(item));
    }
    info["layer_ranges"] = std::move(ranges);
    return info;
}

} // namespace

void register_scene_tools(ToolRegistry &registry, const UiRunner &run_on_ui)
{
    registry.add(Tool{
        "project_info",
        "Lists what the open project contains: plates (name, number of object instances, whether the "
        "slice result is valid), objects (name, number of parts and instances, printable flag, size in "
        "mm of the first instance, plates it sits on) and the project filament slots (preset, colour "
        "as #RRGGBB, material type). Objects, plates and filament slots are counted from 1; use those "
        "numbers with object_info, plate_list and config_get. Read-only.",
        empty_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return project_info(); }); }});

    registry.add(Tool{
        "plate_list",
        "Describes every plate: name, whether it is the current one, locked and printable flags, origin "
        "and size in mm in world coordinates (an instance at world position x,y is at x-origin.x, "
        "y-origin.y on its plate), bed type and print sequence (the plate's own setting and the "
        "effective one), the object instances on it, whether it is sliced and ready to print, and the "
        "settings overridden on the plate. Read-only.",
        empty_schema(),
        [run_on_ui](const json &) { return run_on_ui([] { return plate_list(); }); }});

    registry.add(Tool{
        "object_info",
        "Describes one object: mesh size (triangles, volume in mm3 before scaling, open edges), its "
        "parts (name, type, filament slot, painted data, per-part setting overrides), its instances "
        "(plate, world position in mm, rotation in degrees, scale factors, mirror, bounding box in "
        "world coordinates with min, max and size), per-object setting overrides and layer-range "
        "overrides. Setting values are strings in the format of the configuration files. Read-only.",
        make_schema(json{{"object", json{{"type", "integer"}, {"minimum", 1}, {"description", "Object number from project_info, counted from 1."}}}},
                    json::array({"object"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return object_info(arguments); }); }});
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
