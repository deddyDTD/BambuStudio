#ifndef slic3r_GUI_Mcp_McpPreferences_hpp_
#define slic3r_GUI_Mcp_McpPreferences_hpp_

class wxWindow;

namespace Slic3r {
namespace GUI {
namespace Mcp {

// Key of the Preferences switch in the application configuration.
extern const char *const PreferencesKeyEnabled;

// Called by the Preferences dialog after the user changed the switch. Starts
// or stops the server and, when it is on, offers to copy the connection
// settings for an MCP client.
void on_preferences_toggled(wxWindow *parent);

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
