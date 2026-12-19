#include "McpPreferences.hpp"

#include <string>

#include <wx/clipbrd.h>
#include <wx/dataobj.h>
#include <wx/window.h>

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MsgDialog.hpp"

#include "McpProtocol.hpp"
#include "McpService.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

const char *const PreferencesKeyEnabled = "mcp_server_enabled";

namespace {

// The form most MCP clients accept in their configuration file.
std::string client_settings(const std::string &url, const std::string &token)
{
    const json settings{
        {"mcpServers", json{{"bambustudio", json{{"type", "http"}, {"url", url}, {"headers", json{{"Authorization", "Bearer " + token}}}}}}}};
    return dump_json(settings, 2);
}

} // namespace

void on_preferences_toggled(wxWindow *parent)
{
    Service &mcp = service();
    mcp.apply_settings();

    std::string url, token;
    if (!mcp.connection_info(url, token)) {
        if (!mcp.last_error().empty()) {
            MessageDialog dialog(parent, _L("The MCP server could not be started:") + "\n" + from_u8(mcp.last_error()), _L("MCP server"), wxOK | wxICON_WARNING);
            dialog.ShowModal();
        }
        return;
    }

    const wxString message = _L("The MCP server is running at") + " " + from_u8(url) + "\n\n" +
                             _L("An AI assistant connected to it can read and change what is open in this window.") + "\n\n" +
                             _L("Copy the connection settings, which include the access token, to the clipboard?");
    MessageDialog dialog(parent, message, _L("MCP server"), wxYES_NO | wxICON_QUESTION);
    if (dialog.ShowModal() != wxID_YES)
        return;

    if (wxTheClipboard->Open()) {
        wxTheClipboard->SetData(new wxTextDataObject(from_u8(client_settings(url, token))));
        wxTheClipboard->Close();
    }
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
