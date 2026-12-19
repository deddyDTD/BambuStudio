#ifndef slic3r_GUI_Mcp_McpTools_hpp_
#define slic3r_GUI_Mcp_McpTools_hpp_

// The tools the server offers. Each one calls the same application functions
// the window calls, on the UI thread.

#include <functional>

#include "McpProtocol.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

// Runs a function on the UI thread and returns its result to the caller.
using UiRunner = std::function<json(std::function<json()>)>;

void register_app_tools(ToolRegistry &registry, const UiRunner &run_on_ui);

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
