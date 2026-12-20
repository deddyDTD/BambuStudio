#include "McpToolHelpers.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/libslic3r.h"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

// Read-only tools for presets and settings. The option catalogue comes from the
// application's own definitions (print_config_def), so it follows upstream.
// Everything here must run on the UI thread.

namespace Slic3r {
namespace GUI {
namespace Mcp {

// Options that can hold credentials for a print host. Never returned, never set.
bool is_secret_option(const std::string &key)
{
    return key.rfind("printhost_", 0) == 0 || key.rfind("print_host", 0) == 0;
}

namespace {

const size_t SearchLimitDefault = 20;
const size_t SearchLimitHighest = 100;
const size_t KeysPerCallHighest = 200;

PresetBundle &require_bundle()
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        throw ToolError("Presets are not loaded yet.");
    return *bundle;
}

bool is_secret_key(const std::string &key) { return is_secret_option(key); }

std::string lower_ascii(std::string text)
{
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

const char *option_type_name(ConfigOptionType type)
{
    switch (type) {
    case coFloat: return "float";
    case coFloats: return "float list";
    case coInt: return "int";
    case coInts: return "int list";
    case coString: return "string";
    case coStrings: return "string list";
    case coPercent: return "percent";
    case coPercents: return "percent list";
    case coFloatOrPercent: return "float or percent";
    case coFloatsOrPercents: return "float or percent list";
    case coPoint: return "point";
    case coPoints: return "point list";
    case coPoint3: return "point3";
    case coBool: return "bool";
    case coBools: return "bool list";
    case coEnum: return "enum";
    case coEnums: return "enum list";
    case coPointsGroups: return "point group list";
    case coIntsGroups: return "int group list";
    default: return "unknown";
    }
}

const char *option_mode_name(ConfigOptionMode mode)
{
    switch (mode) {
    case comSimple: return "simple";
    case comAdvanced: return "advanced";
    case comDevelop: return "develop";
    default: return "unknown";
    }
}

struct OptionOwners
{
    std::set<std::string> printer;
    std::set<std::string> process;
    std::set<std::string> filament;
};

const OptionOwners &option_owners()
{
    static const OptionOwners owners = [] {
        OptionOwners out;
        out.printer.insert(Preset::printer_options().begin(), Preset::printer_options().end());
        out.process.insert(Preset::print_options().begin(), Preset::print_options().end());
        out.filament.insert(Preset::filament_options().begin(), Preset::filament_options().end());
        return out;
    }();
    return owners;
}

// Which preset kinds store the option. Empty for options kept elsewhere (project, command line).
json option_scopes(const std::string &key)
{
    const OptionOwners &owners = option_owners();
    json scopes = json::array();
    if (owners.printer.count(key) > 0)
        scopes.push_back("printer");
    if (owners.process.count(key) > 0)
        scopes.push_back("process");
    if (owners.filament.count(key) > 0)
        scopes.push_back("filament");
    return scopes;
}

} // namespace

bool option_stored_in(const std::string &key, const std::string &scope)
{
    const OptionOwners &owners = option_owners();
    if (scope == "printer")
        return owners.printer.count(key) > 0;
    if (scope == "process")
        return owners.process.count(key) > 0;
    if (scope == "filament")
        return owners.filament.count(key) > 0;
    return false;
}

namespace {

json option_summary(const ConfigOptionDef &def)
{
    return json{{"key", def.opt_key},
                {"label", def.full_label.empty() ? def.label : def.full_label},
                {"category", def.category},
                {"type", option_type_name(def.type)},
                {"scopes", option_scopes(def.opt_key)}};
}

json option_search(const json &arguments)
{
    const std::string query = lower_ascii(string_argument(arguments, "query"));

    size_t limit = SearchLimitDefault;
    if (has_argument(arguments, "limit")) {
        const json &value = arguments.at("limit");
        if (!value.is_number_integer() || value.get<long long>() < 1)
            throw ToolError("Argument \"limit\" must be a whole number, 1 or more.");
        const unsigned long long wanted = static_cast<unsigned long long>(value.get<long long>());
        limit = wanted > SearchLimitHighest ? SearchLimitHighest : static_cast<size_t>(wanted);
    }

    std::vector<std::string> words;
    {
        std::string word;
        for (char c : query) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!word.empty())
                    words.push_back(word);
                word.clear();
            } else
                word.push_back(c);
        }
        if (!word.empty())
            words.push_back(word);
    }
    if (words.empty())
        throw ToolError("Argument \"query\" must contain at least one word.");

    std::vector<std::pair<int, const ConfigOptionDef *>> hits;
    for (const auto &entry : print_config_def.options) {
        const ConfigOptionDef &def = entry.second;
        if (is_secret_key(def.opt_key))
            continue;
        const std::string key      = lower_ascii(def.opt_key);
        const std::string labels   = lower_ascii(def.label + " " + def.full_label);
        const std::string category = lower_ascii(def.category);
        const std::string tooltip  = lower_ascii(def.tooltip);

        int  score = 0;
        bool all   = true;
        for (const std::string &word : words) {
            int word_score = 0;
            if (key.find(word) != std::string::npos)
                word_score += 4;
            if (labels.find(word) != std::string::npos)
                word_score += 3;
            if (category.find(word) != std::string::npos)
                word_score += 1;
            if (tooltip.find(word) != std::string::npos)
                word_score += 1;
            if (word_score == 0) {
                all = false;
                break;
            }
            score += word_score;
        }
        if (all)
            hits.emplace_back(score, &def);
    }

    std::sort(hits.begin(), hits.end(), [](const std::pair<int, const ConfigOptionDef *> &a, const std::pair<int, const ConfigOptionDef *> &b) {
        if (a.first != b.first)
            return a.first > b.first;
        return a.second->opt_key < b.second->opt_key;
    });

    json options = json::array();
    for (size_t i = 0; i < hits.size() && i < limit; ++i)
        options.push_back(option_summary(*hits[i].second));
    return json{{"total_matches", hits.size()}, {"options", std::move(options)}};
}

json option_describe(const json &arguments)
{
    const std::string key = string_argument(arguments, "key");
    const ConfigOptionDef *def = is_secret_key(key) ? nullptr : print_config_def.get(key);
    if (def == nullptr)
        throw ToolError("Unknown option \"" + key + "\". Use option_search to find option keys.");

    json info = option_summary(*def);
    info["short_label"] = def->label;
    info["description"] = def->tooltip;
    info["unit"]        = def->sidetext;
    info["mode"]        = option_mode_name(def->mode);
    info["nullable"]    = def->nullable;
    info["read_only"]   = def->readonly;
    info["minimum"]     = def->min == ConfigOptionDef::min_default ? json(nullptr) : json(def->min);
    info["maximum"]     = def->max == ConfigOptionDef::max_default ? json(nullptr) : json(def->max);
    info["ratio_over"]  = def->ratio_over.empty() ? json(nullptr) : json(def->ratio_over);

    json allowed = json::array();
    for (size_t i = 0; i < def->enum_values.size(); ++i)
        allowed.push_back(json{{"value", def->enum_values[i]}, {"label", i < def->enum_labels.size() ? json(def->enum_labels[i]) : json(nullptr)}});
    info["allowed_values"] = std::move(allowed);

    info["default"] = nullptr;
    if (const ConfigOption *value = def->default_value.get()) {
        try {
            info["default"] = value->serialize();
        } catch (const std::exception &) {
        }
    }
    return info;
}

const PresetCollection &collection_argument(const PresetBundle &bundle, const json &arguments)
{
    const std::string type = string_argument(arguments, "type");
    if (type == "printer")
        return bundle.printers;
    if (type == "process")
        return bundle.prints;
    if (type == "filament")
        return bundle.filaments;
    throw ToolError("Argument \"type\" must be \"printer\", \"process\" or \"filament\".");
}

json preset_list(const json &arguments)
{
    const PresetBundle &    bundle     = require_bundle();
    const PresetCollection &collection = collection_argument(bundle, arguments);
    const bool              filaments  = &collection == &bundle.filaments;

    bool include_incompatible = false;
    if (has_argument(arguments, "include_incompatible")) {
        if (!arguments.at("include_incompatible").is_boolean())
            throw ToolError("Argument \"include_incompatible\" must be true or false.");
        include_incompatible = arguments.at("include_incompatible").get<bool>();
    }

    const std::string selected = collection.get_selected_preset_name();

    json   items  = json::array();
    size_t hidden = 0;
    for (const Preset &preset : collection()) {
        if (preset.is_default || !preset.is_visible)
            continue;
        if (!preset.is_compatible && !include_incompatible) {
            ++hidden;
            continue;
        }
        json item;
        item["name"]       = preset.name;
        item["kind"]       = preset.is_system ? "system" : (preset.is_project_embedded ? "project" : "user");
        item["compatible"] = preset.is_compatible;
        if (filaments) {
            json slots = json::array();
            for (size_t i = 0; i < bundle.filament_presets.size(); ++i)
                if (bundle.filament_presets[i] == preset.name)
                    slots.push_back(i + 1);
            item["used_in_slots"] = std::move(slots);
        } else
            item["selected"] = preset.name == selected;
        items.push_back(std::move(item));
    }
    return json{{"type", string_argument(arguments, "type")}, {"presets", std::move(items)}, {"incompatible_not_listed", hidden}};
}

json config_get(const json &arguments)
{
    PresetBundle &    bundle = require_bundle();
    const std::string scope  = string_argument(arguments, "scope");

    const DynamicPrintConfig *config = nullptr;
    json                      source = json::object();
    bool                      large  = false;

    if (scope == "printer") {
        config             = &bundle.printers.get_edited_preset().config;
        source["preset"]   = bundle.printers.get_selected_preset_name();
        source["modified"] = bundle.printers.current_is_dirty();
        large              = true;
    } else if (scope == "process") {
        config             = &bundle.prints.get_edited_preset().config;
        source["preset"]   = bundle.prints.get_selected_preset_name();
        source["modified"] = bundle.prints.current_is_dirty();
        large              = true;
    } else if (scope == "filament") {
        size_t slot = 0;
        if (has_argument(arguments, "filament"))
            slot = index_argument(arguments, "filament", bundle.filament_presets.size(), "filament slot");
        else if (bundle.filament_presets.empty())
            throw ToolError("There is no filament slot in the project.");
        const std::string &name = bundle.filament_presets[slot];
        source["filament"] = slot + 1;
        source["preset"]   = name;
        if (name == bundle.filaments.get_selected_preset_name()) {
            config             = &bundle.filaments.get_edited_preset().config;
            source["modified"] = bundle.filaments.current_is_dirty();
        } else {
            const Preset *preset = bundle.filaments.find_preset(name);
            if (preset == nullptr)
                throw ToolError("The preset of this filament slot was not found.");
            config             = &preset->config;
            source["modified"] = false;
        }
        large = true;
    } else if (scope == "project") {
        config = &bundle.project_config;
    } else if (scope == "plate" || scope == "object" || scope == "part") {
        Plater *plater = wxGetApp().plater();
        if (plater == nullptr)
            throw ToolError("The project view is not available.");
        if (scope == "plate") {
            PartPlateList &plates = plater->get_partplate_list();
            const int      count  = plates.get_plate_count();
            const size_t   idx    = index_argument(arguments, "plate", count < 0 ? 0 : static_cast<size_t>(count), "plate");
            PartPlate *    plate  = plates.get_plate(static_cast<int>(idx));
            if (plate == nullptr)
                throw ToolError("The plate is not available.");
            config          = plate->config();
            source["plate"] = idx + 1;
        } else {
            const Model &      model  = plater->model();
            const size_t       idx    = index_argument(arguments, "object", model.objects.size(), "object");
            const ModelObject *object = model.objects[idx];
            if (object == nullptr)
                throw ToolError("The object is not available.");
            source["object"] = idx + 1;
            source["name"]   = object->name;
            if (scope == "object")
                config = &object->config.get();
            else {
                const size_t       part_idx = index_argument(arguments, "part", object->volumes.size(), "part");
                const ModelVolume *volume   = object->volumes[part_idx];
                if (volume == nullptr)
                    throw ToolError("The part is not available.");
                source["part"]      = part_idx + 1;
                source["part_name"] = volume->name;
                config              = &volume->config.get();
            }
        }
    } else
        throw ToolError("Argument \"scope\" must be \"printer\", \"process\", \"filament\", \"project\", \"plate\", \"object\" or \"part\".");

    std::vector<std::string> keys;
    if (has_argument(arguments, "keys")) {
        const json &list = arguments.at("keys");
        if (!list.is_array())
            throw ToolError("Argument \"keys\" must be a list of option keys.");
        for (const json &entry : list) {
            if (!entry.is_string())
                throw ToolError("Argument \"keys\" must be a list of option keys.");
            keys.push_back(entry.get<std::string>());
        }
        if (keys.size() > KeysPerCallHighest)
            throw ToolError("Too many keys in one call; the limit is " + std::to_string(KeysPerCallHighest) + ".");
    } else if (large)
        throw ToolError("Argument \"keys\" is required for the scopes printer, process and filament. Use option_search to find option keys.");
    else
        keys = config->keys();

    json values   = json::object();
    json not_set  = json::array();
    json unknown  = json::array();
    json withheld = json::array();
    for (const std::string &key : keys) {
        if (is_secret_key(key)) {
            withheld.push_back(key);
            continue;
        }
        const ConfigOption *option = config->option(key);
        if (option == nullptr) {
            if (print_config_def.get(key) == nullptr)
                unknown.push_back(key);
            else
                not_set.push_back(key);
            continue;
        }
        try {
            values[key] = option->serialize();
        } catch (const std::exception &) {
            values[key] = nullptr;
        }
    }

    json result;
    result["scope"]             = scope;
    result["source"]            = std::move(source);
    result["values"]            = std::move(values);
    result["not_set_at_scope"]  = std::move(not_set);
    result["unknown_keys"]      = std::move(unknown);
    result["withheld_keys"]     = std::move(withheld);
    return result;
}

} // namespace

void register_config_tools(ToolRegistry &registry, const UiRunner &run_on_ui)
{
    registry.add(Tool{
        "option_search",
        "Finds settings by words, for example \"infill density\" or \"wall\". Every word must appear in "
        "the option key, its label, its category or its description (English). Returns for each match "
        "the key, label, category, value type and the preset kinds that store it (printer, process, "
        "filament), best matches first, plus the total number of matches. Use the key with "
        "option_describe and config_get. Read-only.",
        make_schema(json{{"query", json{{"type", "string"}, {"description", "One or more English words."}}},
                         {"limit", json{{"type", "integer"}, {"minimum", 1}, {"maximum", SearchLimitHighest}, {"description", "Highest number of options to return. Default 20."}}}},
                    json::array({"query"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return option_search(arguments); }); }});

    registry.add(Tool{
        "option_describe",
        "Explains one setting: label, category, description as shown in the window, unit, value type, "
        "lowest and highest value when defined, the allowed values of an enumeration with their labels, "
        "the default, the mode in which the window shows it and the preset kinds that store it. "
        "Read-only.",
        make_schema(json{{"key", json{{"type", "string"}, {"description", "Option key, for example sparse_infill_density."}}}}, json::array({"key"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return option_describe(arguments); }); }});

    registry.add(Tool{
        "preset_list",
        "Lists the presets the user can choose for the printer, the process or the filaments: name, "
        "kind (system, user, or stored in the project), whether it is compatible with the selected "
        "printer, and which one is selected (for filaments: the slots that use it). Presets not "
        "compatible with the selected printer are left out unless include_incompatible is true. "
        "Read-only.",
        make_schema(json{{"type", json{{"type", "string"}, {"enum", json::array({"printer", "process", "filament"})}}},
                         {"include_incompatible", json{{"type", "boolean"}, {"description", "Also list presets that do not fit the selected printer. Default false."}}}},
                    json::array({"type"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return preset_list(arguments); }); }});

    registry.add(Tool{
        "config_get",
        "Reads setting values at one scope. Scopes: printer, process and filament give the values of the "
        "selected preset including changes not saved yet (keys required; filament takes a slot number, "
        "default 1); project gives project-wide values such as filament colours; plate, object and part "
        "give only the values overridden there (keys optional: without them every override is "
        "returned). An object or part without an override uses the process value. Values are strings in "
        "the format of the configuration files: lists are separated by commas or semicolons, percentages "
        "end with %. Keys that exist but have no value at the scope are listed in not_set_at_scope. "
        "Options that can hold print host credentials are never returned. Read-only.",
        make_schema(json{{"scope", json{{"type", "string"}, {"enum", json::array({"printer", "process", "filament", "project", "plate", "object", "part"})}}},
                         {"keys", json{{"type", "array"}, {"items", json{{"type", "string"}}}, {"description", "Option keys, at most 200."}}},
                         {"filament", json{{"type", "integer"}, {"minimum", 1}, {"description", "Filament slot for scope filament, counted from 1."}}},
                         {"plate", json{{"type", "integer"}, {"minimum", 1}, {"description", "Plate number for scope plate, counted from 1."}}},
                         {"object", json{{"type", "integer"}, {"minimum", 1}, {"description", "Object number for scopes object and part, counted from 1."}}},
                         {"part", json{{"type", "integer"}, {"minimum", 1}, {"description", "Part number for scope part, counted from 1."}}}},
                    json::array({"scope"})),
        [run_on_ui](const json &arguments) { return run_on_ui([arguments] { return config_get(arguments); }); }});
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
