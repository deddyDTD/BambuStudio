// First, so that its translation macros are defined before wxWidgets defines its own.
#include "slic3r/GUI/I18N.hpp"

#include "McpAppHelpers.hpp"

#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include <wx/colour.h>
#include <wx/event.h>

#include "libslic3r/libslic3r.h"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Tab.hpp"

// Tools that change settings: option values, preset selection, filament slots
// and colours, filament of an object. Each one calls the functions the window
// calls. Everything here runs on the UI thread.

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace {

const size_t ValuesPerCallHighest = 50;

PresetBundle &require_bundle()
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        throw ToolError("Presets are not loaded yet.");
    return *bundle;
}

// G-code fields and post-processing scripts are text the printer or the
// computer executes. Writing them needs a separate permission that does not
// exist yet, so they are refused.
bool is_executable_option(const ConfigOptionDef &def)
{
    return def.is_code || def.opt_key.find("gcode") != std::string::npos || def.opt_key.find("post_process") != std::string::npos;
}

// Parses one value into "changes" and checks it against the definition and the
// value it replaces. Throws ToolError with a message the caller can act on.
void parse_value(DynamicPrintConfig &changes, const std::string &key, const json &value, const DynamicPrintConfig &reference, const std::string &preset_scope)
{
    const ConfigOptionDef *def = is_secret_option(key) ? nullptr : print_config_def.get(key);
    if (def == nullptr)
        throw ToolError("Unknown option \"" + key + "\". Use option_search to find option keys.");
    if (is_executable_option(*def))
        throw ToolError("Option \"" + key + "\" holds G-code or a script; changing those through the server is not allowed.");
    if (def->readonly)
        throw ToolError("Option \"" + key + "\" is read-only.");
    if (!option_stored_in(key, preset_scope))
        throw ToolError("Option \"" + key + "\" is not a " + preset_scope + " setting. option_describe lists the kinds of preset that store it.");
    if (!value.is_string())
        throw ToolError("The value of \"" + key + "\" must be a string in the format config_get returns.");

    try {
        changes.set_deserialize_strict(key, value.get<std::string>());
    } catch (const std::exception &) {
        throw ToolError("Invalid value for \"" + key + "\". Use option_describe to see the type and the allowed values.");
    }
    const ConfigOption *parsed = changes.option(key);
    if (parsed == nullptr)
        throw ToolError("Option \"" + key + "\" cannot be set.");

    const ConfigOption *old_value = reference.option(key);
    if (parsed->is_vector()) {
        const size_t new_size = static_cast<const ConfigOptionVectorBase *>(parsed)->size();
        if (old_value != nullptr && old_value->is_vector()) {
            const size_t old_size = static_cast<const ConfigOptionVectorBase *>(old_value)->size();
            if (new_size != old_size)
                throw ToolError("Option \"" + key + "\" is a list of " + std::to_string(old_size) + " value(s); give the same number, as config_get shows it.");
        }
    } else if (def->type == coFloat || def->type == coPercent || def->type == coInt) {
        const double number = def->type == coInt ? double(parsed->getInt()) : parsed->getFloat();
        if (def->min != ConfigOptionDef::min_default && number < def->min)
            throw ToolError("The value of \"" + key + "\" is below the lowest allowed value. See option_describe.");
        if (def->max != ConfigOptionDef::max_default && number > def->max)
            throw ToolError("The value of \"" + key + "\" is above the highest allowed value. See option_describe.");
    }
}

const json &values_argument(const json &arguments)
{
    if (!has_argument(arguments, "values") || !arguments.at("values").is_object() || arguments.at("values").empty())
        throw ToolError("Argument \"values\" must be an object with at least one option key and its value.");
    if (arguments.at("values").size() > ValuesPerCallHighest)
        throw ToolError("Too many values in one call; the limit is " + std::to_string(ValuesPerCallHighest) + ".");
    return arguments.at("values");
}

json read_back(const DynamicPrintConfig &config, const json &values)
{
    json result = json::object();
    for (auto it = values.begin(); it != values.end(); ++it) {
        const ConfigOption *option = config.option(it.key());
        if (option == nullptr) {
            result[it.key()] = nullptr;
            continue;
        }
        try {
            result[it.key()] = option->serialize();
        } catch (const std::exception &) {
            result[it.key()] = nullptr;
        }
    }
    return result;
}

json config_set_preset(const std::string &scope, const json &arguments)
{
    PresetBundle &bundle = require_bundle();
    const json &  values = values_argument(arguments);

    Preset::Type      type       = Preset::TYPE_PRINT;
    PresetCollection *collection = &bundle.prints;
    json              source     = json::object();
    if (scope == "printer") {
        type       = Preset::TYPE_PRINTER;
        collection = &bundle.printers;
    } else if (scope == "filament") {
        type       = Preset::TYPE_FILAMENT;
        collection = &bundle.filaments;
        size_t slot = 0;
        if (has_argument(arguments, "filament"))
            slot = index_argument(arguments, "filament", bundle.filament_presets.size(), "filament slot");
        else if (bundle.filament_presets.empty())
            throw ToolError("There is no filament slot in the project.");
        if (bundle.filament_presets[slot] != collection->get_selected_preset_name())
            throw ToolError("Only the filament preset open in the filament settings of the window can be changed, and it is not the "
                            "preset of this slot. Changing other slots is not supported yet.");
        source["filament"] = slot + 1;
    }

    const DynamicPrintConfig &current = collection->get_edited_preset().config;
    DynamicPrintConfig        changes;
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (current.option(it.key()) == nullptr && print_config_def.get(it.key()) != nullptr && !is_secret_option(it.key()) && option_stored_in(it.key(), scope))
            throw ToolError("Option \"" + it.key() + "\" has no value in the selected preset and cannot be set.");
        parse_value(changes, it.key(), it.value(), current, scope);
    }

    Tab *tab = wxGetApp().get_tab(type);
    if (tab == nullptr)
        throw ToolError("The settings page is not ready yet.");
    tab->load_config(changes);

    source["preset"]   = collection->get_selected_preset_name();
    source["modified"] = collection->current_is_dirty();
    return json{{"scope", scope},
                {"source", std::move(source)},
                {"values", read_back(collection->get_edited_preset().config, values)},
                {"note", "The values returned are the ones now in effect; the application may adjust a value that conflicts with "
                         "another setting. The change is kept with the project when it is saved, not written into the preset."}};
}

json config_set_object(const std::string &scope, const json &arguments)
{
    PresetBundle &bundle = require_bundle();
    Plater &      plater = require_plater();
    const json &  values = values_argument(arguments);

    size_t       object_idx = 0;
    ModelObject &object     = object_argument(plater, arguments, object_idx);
    ModelVolume *volume     = nullptr;
    json         source     = json{{"object", object_idx + 1}, {"name", object.name}};
    if (scope == "part") {
        const size_t part_idx = index_argument(arguments, "part", object.volumes.size(), "part");
        volume                = object.volumes[part_idx];
        if (volume == nullptr)
            throw ToolError("The part is not available.");
        source["part"]      = part_idx + 1;
        source["part_name"] = volume->name;
    }

    const DynamicPrintConfig &process = bundle.prints.get_edited_preset().config;
    DynamicPrintConfig        changes;
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (it.value().is_null()) {
            if (is_secret_option(it.key()) || print_config_def.get(it.key()) == nullptr)
                throw ToolError("Unknown option \"" + it.key() + "\".");
            continue;
        }
        if (it.key() == "extruder")
            throw ToolError("Use object_set_filament to choose the filament of an object or a part.");
        parse_value(changes, it.key(), it.value(), process, "process");
    }

    plater.take_snapshot("Change Object Settings");
    ModelConfigObject &config = volume != nullptr ? volume->config : object.config;
    for (auto it = values.begin(); it != values.end(); ++it) {
        if (it.value().is_null())
            config.erase(it.key());
        else if (const ConfigOption *option = changes.option(it.key()))
            config.set_key_value(it.key(), option->clone());
    }

    if (ObjectList *list = wxGetApp().obj_list())
        list->object_config_options_changed(ObjectVolumeID{&object, volume});
    if (TabPrintModel *tab = dynamic_cast<TabPrintModel *>(wxGetApp().get_model_tab(volume != nullptr)))
        tab->update_model_config();
    plater.changed_object(static_cast<int>(object_idx));

    return json{{"scope", scope}, {"source", std::move(source)}, {"values", read_back(config.get(), values)}};
}

json config_set(const json &arguments)
{
    require_idle(require_plater());
    const std::string scope = string_argument(arguments, "scope");
    if (scope == "printer" || scope == "process" || scope == "filament")
        return config_set_preset(scope, arguments);
    if (scope == "object" || scope == "part")
        return config_set_object(scope, arguments);
    throw ToolError("Argument \"scope\" must be \"printer\", \"process\", \"filament\", \"object\" or \"part\".");
}

void invalidate_slices(Plater &plater)
{
    PartPlateList &plates = plater.get_partplate_list();
    const size_t   count  = plate_count_of(plates);
    for (size_t i = 0; i < count; ++i)
        if (PartPlate *plate = plates.get_plate(static_cast<int>(i)))
            plate->update_slice_result_valid_state(false);
}

const Preset &preset_argument(const PresetCollection &collection, const std::string &name, bool need_compatible)
{
    const Preset *preset = collection.find_preset(name, false);
    if (preset == nullptr || preset->is_default || !preset->is_visible || preset->name != name)
        throw ToolError("No preset with this name can be chosen. Use preset_list to see the names.");
    if (need_compatible && !preset->is_compatible)
        throw ToolError("This preset does not fit the selected printer.");
    return *preset;
}

json preset_select(const json &arguments)
{
    PresetBundle &bundle = require_bundle();
    Plater &      plater = require_plater();
    require_idle(plater);

    const std::string type    = string_argument(arguments, "type");
    const std::string name    = string_argument(arguments, "name");
    const bool        discard = bool_argument(arguments, "discard_changes", false);

    if (type == "process" || type == "printer") {
        const bool        printer    = type == "printer";
        PresetCollection &collection = printer ? static_cast<PresetCollection &>(bundle.printers) : bundle.prints;
        preset_argument(collection, name, !printer);

        if (collection.get_selected_preset_name() == name) {
            if (collection.current_is_dirty())
                throw ToolError("This preset is already selected and has unsaved changes. Reverting them is not supported yet.");
            return json{{"type", type}, {"selected", name}, {"changed", false}};
        }
        const bool dirty = printer ? (bundle.printers.current_is_dirty() || bundle.prints.current_is_dirty() || bundle.filaments.current_is_dirty())
                                   : bundle.prints.current_is_dirty();
        if (dirty && !discard)
            throw ToolError("The current settings have unsaved changes that would be lost. Pass discard_changes true to lose them.");
        if (printer) {
            bundle.printers.discard_current_changes();
            bundle.filaments.discard_current_changes();
        }
        bundle.prints.discard_current_changes();

        Tab *tab = wxGetApp().get_tab(printer ? Preset::TYPE_PRINTER : Preset::TYPE_PRINT);
        if (tab == nullptr)
            throw ToolError("The settings page is not ready yet.");
        bool selected = false;
        if (printer)
            plater.update_objects_position_when_select_preset([&]() {
                selected = tab->select_preset(name);
                plater.on_config_change(bundle.full_config());
            });
        else {
            selected = tab->select_preset(name);
            plater.on_config_change(bundle.full_config());
        }
        if (!selected || collection.get_selected_preset_name() != name)
            throw ToolError("The preset was not selected.");
        invalidate_slices(plater);
        return json{{"type", type}, {"selected", name}, {"changed", true}};
    }

    if (type != "filament")
        throw ToolError("Argument \"type\" must be \"printer\", \"process\" or \"filament\".");

    size_t slot = 0;
    if (has_argument(arguments, "filament"))
        slot = index_argument(arguments, "filament", bundle.filament_presets.size(), "filament slot");
    else if (bundle.filament_presets.empty())
        throw ToolError("There is no filament slot in the project.");
    preset_argument(bundle.filaments, name, true);
    if (bundle.filament_presets[slot] == name)
        return json{{"type", type}, {"filament", slot + 1}, {"selected", name}, {"changed", false}};

    if (bundle.filament_presets.size() == 1) {
        if (bundle.filaments.current_is_dirty() && !discard)
            throw ToolError("The filament settings have unsaved changes that would be lost. Pass discard_changes true to lose them.");
        bundle.filaments.discard_current_changes();
        Tab *tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT);
        if (tab == nullptr)
            throw ToolError("The settings page is not ready yet.");
        bundle.set_filament_preset(0, name);
        if (!tab->select_preset(name))
            throw ToolError("The preset was not selected.");
    } else {
        bundle.set_filament_preset(slot, name);
        std::vector<PlaterPresetComboBox *> &combos = plater.sidebar().combos_filament();
        if (slot < combos.size() && combos[slot] != nullptr)
            combos[slot]->update();
    }
    plater.on_config_change(bundle.full_config());
    plater.update_project_dirty_from_presets();
    if (AppConfig *config = wxGetApp().app_config)
        bundle.export_selections(*config);
    invalidate_slices(plater);

    if (bundle.filament_presets[slot] != name)
        throw ToolError("The preset was not selected.");
    return json{{"type", type}, {"filament", slot + 1}, {"selected", name}, {"changed", true}};
}

std::string colour_argument(const json &arguments, const char *name)
{
    std::string text = string_argument(arguments, name);
    bool        ok   = text.size() == 7 && text[0] == '#';
    for (size_t i = 1; ok && i < text.size(); ++i)
        ok = std::isxdigit(static_cast<unsigned char>(text[i])) != 0;
    if (!ok)
        throw ToolError(std::string("Argument \"") + name + "\" must be a colour written as #RRGGBB.");
    for (char &c : text)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

json filament_set_colour(const json &arguments)
{
    PresetBundle &bundle = require_bundle();
    Plater &      plater = require_plater();
    require_idle(plater);

    const size_t      slot   = index_argument(arguments, "filament", bundle.filament_presets.size(), "filament slot");
    const std::string colour = colour_argument(arguments, "colour");

    DynamicPrintConfig &project = bundle.project_config;
    const ConfigOptionStrings *colours = dynamic_cast<const ConfigOptionStrings *>(project.option("filament_colour"));
    if (colours == nullptr)
        throw ToolError("The project has no filament colours.");

    // Same three options the colour picker of the window writes.
    DynamicPrintConfig changes;
    {
        ConfigOptionStrings *value = static_cast<ConfigOptionStrings *>(colours->clone());
        if (value->values.size() <= slot)
            value->values.resize(slot + 1);
        value->values[slot] = colour;
        changes.set_key_value("filament_colour", value);
    }
    if (const ConfigOptionStrings *multi = dynamic_cast<const ConfigOptionStrings *>(project.option("filament_multi_colour"))) {
        ConfigOptionStrings *value = static_cast<ConfigOptionStrings *>(multi->clone());
        if (value->values.size() <= slot)
            value->values.resize(slot + 1);
        value->values[slot] = colour;
        changes.set_key_value("filament_multi_colour", value);
    }
    if (const ConfigOptionStrings *kind = dynamic_cast<const ConfigOptionStrings *>(project.option("filament_colour_type"))) {
        ConfigOptionStrings *value = static_cast<ConfigOptionStrings *>(kind->clone());
        if (value->values.size() <= slot)
            value->values.resize(slot + 1);
        value->values[slot] = "1";
        changes.set_key_value("filament_colour_type", value);
    }

    plater.take_snapshot("Change Filament Colour");
    project.apply(changes);
    plater.update_project_dirty_from_presets();
    if (AppConfig *config = wxGetApp().app_config)
        bundle.export_selections(*config);
    std::vector<PlaterPresetComboBox *> &combos = plater.sidebar().combos_filament();
    if (slot < combos.size() && combos[slot] != nullptr)
        combos[slot]->update();
    plater.on_config_change(project);

    wxCommandEvent *event = new wxCommandEvent(EVT_FILAMENT_COLOR_CHANGED);
    event->SetInt(static_cast<int>(slot));
    wxQueueEvent(&plater, event);

    return json{{"filament", slot + 1}, {"colour", colour}};
}

json filament_add(const json &arguments)
{
    PresetBundle &bundle = require_bundle();
    Plater &      plater = require_plater();
    require_idle(plater);

    std::string preset_name;
    if (has_argument(arguments, "preset")) {
        preset_name = string_argument(arguments, "preset");
        preset_argument(bundle.filaments, preset_name, true);
    }
    wxColour colour = Plater::get_next_color_for_filament();
    if (has_argument(arguments, "colour"))
        colour = wxColour(from_u8(colour_argument(arguments, "colour")));

    const size_t before = bundle.filament_presets.size();
    plater.sidebar().add_custom_filament(colour, preset_name);
    const size_t after = bundle.filament_presets.size();
    if (after <= before)
        throw ToolError("The filament slot was not added. The project may already have the highest number of slots.");
    return json{{"filament", after}, {"preset", bundle.filament_presets[after - 1]}, {"filament_count", after}};
}

json filament_remove(const json &arguments)
{
    PresetBundle &bundle = require_bundle();
    Plater &      plater = require_plater();
    require_idle(plater);

    const size_t before = bundle.filament_presets.size();
    if (before <= 1)
        throw ToolError("The only filament slot cannot be removed.");
    const size_t slot = index_argument(arguments, "filament", before, "filament slot");
    int          replacement = -1;
    if (has_argument(arguments, "replace_with")) {
        const size_t other = index_argument(arguments, "replace_with", before, "filament slot");
        if (other == slot)
            throw ToolError("Argument \"replace_with\" must be another slot than the one removed.");
        replacement = static_cast<int>(other);
    }

    // No question in the window: the caller chose what replaces the slot.
    plater.sidebar().delete_filament(slot, replacement, false);
    const size_t after = bundle.filament_presets.size();
    if (after >= before)
        throw ToolError("The filament slot was not removed.");
    return json{{"removed", slot + 1},
                {"filament_count", after},
                {"note", "Slots after the removed one moved down by one: read project_info again before using slot numbers."}};
}

json object_set_filament(const json &arguments)
{
    PresetBundle &bundle = require_bundle();
    Plater &      plater = require_plater();
    require_idle(plater);

    size_t       object_idx = 0;
    ModelObject &object     = object_argument(plater, arguments, object_idx);
    const size_t slot       = index_argument(arguments, "filament", bundle.filament_presets.size(), "filament slot");
    const int    filament   = static_cast<int>(slot) + 1;

    ModelVolume *volume = nullptr;
    json         result = json{{"object", object_idx + 1}, {"filament", filament}};
    if (has_argument(arguments, "part")) {
        const size_t part_idx = index_argument(arguments, "part", object.volumes.size(), "part");
        volume                = object.volumes[part_idx];
        if (volume == nullptr)
            throw ToolError("The part is not available.");
        result["part"] = part_idx + 1;
    }

    plater.take_snapshot("Change Filaments");
    if (volume != nullptr)
        volume->config.set_key_value("extruder", new ConfigOptionInt(filament));
    else {
        object.config.set_key_value("extruder", new ConfigOptionInt(filament));
        // Like the window: the parts follow the object again.
        for (ModelVolume *part : object.volumes)
            if (part != nullptr && part->type() == ModelVolumeType::MODEL_PART && part->config.has("extruder"))
                part->config.erase("extruder");
    }

    if (ObjectList *list = wxGetApp().obj_list())
        list->update_filament_values_for_items(bundle.filament_presets.size());
    plater.get_partplate_list().reset_thumbnail_assembly_view_data();
    plater.update();
    plater.sidebar().update_incompatible_nozzle_notifications();
    result["note"] = "Colour painted on the surface of the object, if any, is not changed by this.";
    return result;
}

} // namespace

void register_settings_tools(ToolRegistry &registry, const UiRunner &run_on_ui)
{
    const json object_property   = json{{"type", "integer"}, {"minimum", 1}, {"description", "Object number from project_info, counted from 1."}};
    const json part_property     = json{{"type", "integer"}, {"minimum", 1}, {"description", "Part number from object_info, counted from 1."}};
    const json filament_property = json{{"type", "integer"}, {"minimum", 1}, {"description", "Filament slot from project_info, counted from 1."}};
    const json colour_property   = json{{"type", "string"}, {"description", "Colour written as #RRGGBB."}};

    registry.add(Tool{
        "config_set",
        "Changes setting values. Scopes printer, process and filament change the selected preset the way typing in the "
        "settings pages does: the change stays unsaved in the preset and is stored with the project. Scope filament works "
        "only for the slot whose preset is open in the filament settings. Scopes object and part set an override for one "
        "object or one part of it; a null value removes the override so that the process value applies again. Values are "
        "strings in the format config_get returns; a list option needs the same number of values it has now. Options holding "
        "G-code, scripts or print host credentials cannot be changed. Returns the values now in effect. Changing a setting "
        "invalidates slice results. If the application shows a question about the new value, this call waits for the answer.",
        make_schema(json{{"scope", json{{"type", "string"}, {"enum", json::array({"printer", "process", "filament", "object", "part"})}}},
                         {"values", json{{"type", "object"}, {"description", "Option key to value, for example {\"sparse_infill_density\": \"20%\"}."}}},
                         {"filament", filament_property},
                         {"object", object_property},
                         {"part", part_property}},
                    json::array({"scope", "values"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return config_set(arguments); }); }});

    registry.add(Tool{
        "preset_select",
        "Chooses a preset by name, as listed by preset_list: the process preset, the printer preset, or the filament preset "
        "of one slot (default slot 1). Unsaved changes of the settings being replaced are refused unless discard_changes is "
        "true; changing the printer also drops unsaved process and filament changes. Changing the printer can move objects "
        "and may make the window ask questions, in which case this call waits for the answers. Invalidates slice results.",
        make_schema(json{{"type", json{{"type", "string"}, {"enum", json::array({"printer", "process", "filament"})}}},
                         {"name", json{{"type", "string"}, {"description", "Exact preset name from preset_list."}}},
                         {"filament", filament_property},
                         {"discard_changes", json{{"type", "boolean"}, {"description", "Lose unsaved setting changes. Default false."}}}},
                    json::array({"type", "name"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return preset_select(arguments); }); }});

    registry.add(Tool{
        "filament_set_colour",
        "Sets the colour of a project filament slot. Objects printed with that slot are shown in the new colour. It does not "
        "change which spool the printer uses: that is decided when the print is sent.",
        make_schema(json{{"filament", filament_property}, {"colour", colour_property}}, json::array({"filament", "colour"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return filament_set_colour(arguments); }); }});

    registry.add(Tool{
        "filament_add",
        "Adds a filament slot to the project, with an optional colour and an optional filament preset name from preset_list. "
        "Returns the number of the new slot.",
        make_schema(json{{"colour", colour_property}, {"preset", json{{"type", "string"}, {"description", "Exact filament preset name."}}}}),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return filament_add(arguments); }); }});

    registry.add(Tool{
        "filament_remove",
        "Removes a filament slot from the project. Objects, parts and painted areas that used it are moved to the slot "
        "given as replace_with; without it the application chooses. The slots after the removed one get a number one "
        "lower. The only slot cannot be removed.",
        make_schema(json{{"filament", filament_property},
                         {"replace_with", json{{"type", "integer"}, {"minimum", 1}, {"description", "Slot that takes over what used the removed one, numbered as before the removal."}}}},
                    json::array({"filament"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return filament_remove(arguments); }); }});

    registry.add(Tool{
        "object_set_filament",
        "Chooses the filament slot an object is printed with, or one part of it when part is given. Setting it for the whole "
        "object makes all its parts follow. Can be undone.",
        make_schema(json{{"object", object_property}, {"part", part_property}, {"filament", filament_property}}, json::array({"object", "filament"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return object_set_filament(arguments); }); }});
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
