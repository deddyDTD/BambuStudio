#ifndef slic3r_GUI_Mcp_McpToolHelpers_hpp_
#define slic3r_GUI_Mcp_McpToolHelpers_hpp_

// Small helpers shared by the tool implementations: argument checks and
// conversions to JSON.

#include <cmath>
#include <string>

#include "McpTools.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

// Declared here, defined next to the tools they register.
void register_scene_tools(ToolRegistry &registry, const UiRunner &run_on_ui);
void register_config_tools(ToolRegistry &registry, const UiRunner &run_on_ui);
void register_slice_tools(ToolRegistry &registry, const UiRunner &run_on_ui);
void register_edit_tools(ToolRegistry &registry, const UiRunner &run_on_ui);
void register_settings_tools(ToolRegistry &registry, const UiRunner &run_on_ui);
void register_paint_tools(ToolRegistry &registry, const UiRunner &run_on_ui);

// Defined in McpConfigTools.cpp.
bool is_secret_option(const std::string &key);
// True when presets of the kind "printer", "process" or "filament" store the option.
bool option_stored_in(const std::string &key, const std::string &scope);

inline json empty_schema()
{
    return json{{"type", "object"}, {"properties", json::object()}, {"additionalProperties", false}};
}

inline json make_schema(json properties, json required_names = json::array())
{
    return json{{"type", "object"},
                {"properties", std::move(properties)},
                {"required", std::move(required_names)},
                {"additionalProperties", false}};
}

// Three decimals are enough for millimetres and degrees and keep results short.
inline double round3(double value) { return std::round(value * 1000.0) / 1000.0; }

template<class Vec> json vec3_json(const Vec &v)
{
    return json::array({round3(double(v[0])), round3(double(v[1])), round3(double(v[2]))});
}

inline bool has_argument(const json &arguments, const char *name)
{
    return arguments.is_object() && arguments.contains(name) && !arguments.at(name).is_null();
}

// Reads a position counted from 1 and returns it counted from 0.
inline size_t index_argument(const json &arguments, const char *name, size_t count, const char *what)
{
    if (!has_argument(arguments, name))
        throw ToolError(std::string("Missing argument \"") + name + "\".");
    const json &value = arguments.at(name);
    if (!value.is_number_integer())
        throw ToolError(std::string("Argument \"") + name + "\" must be a whole number.");
    const long long number = value.get<long long>();
    if (count == 0)
        throw ToolError(std::string("There is no ") + what + " in the project.");
    if (number < 1 || static_cast<unsigned long long>(number) > count)
        throw ToolError(std::string("Argument \"") + name + "\" must be between 1 and " + std::to_string(count) + ".");
    return static_cast<size_t>(number - 1);
}

inline std::string string_argument(const json &arguments, const char *name)
{
    if (!has_argument(arguments, name))
        throw ToolError(std::string("Missing argument \"") + name + "\".");
    const json &value = arguments.at(name);
    if (!value.is_string())
        throw ToolError(std::string("Argument \"") + name + "\" must be a string.");
    return value.get<std::string>();
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
