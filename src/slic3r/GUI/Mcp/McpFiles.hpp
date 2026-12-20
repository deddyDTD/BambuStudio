#ifndef slic3r_GUI_Mcp_McpFiles_hpp_
#define slic3r_GUI_Mcp_McpFiles_hpp_

// File access rules for the tools. A tool may read or write a file only inside
// a folder the user allowed: the default folder "BambuStudio MCP" in the
// user's documents, plus the folders listed in the application configuration
// under "mcp_allowed_folders" (separated by ';').
// These functions read the application configuration: call them on the UI thread.

#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>

namespace Slic3r {
namespace GUI {
namespace Mcp {

extern const char *const AllowedFoldersKey;

// The folders tools may use, as absolute normalised paths. The default folder
// is created when it does not exist yet.
std::vector<boost::filesystem::path> allowed_folders();

// Returns the normalised path of an existing file inside an allowed folder whose
// name ends with one of the suffixes (lower case, with the dot). Throws ToolError.
boost::filesystem::path checked_input_file(const std::string &text, const std::vector<std::string> &suffixes);

// Returns the normalised path of a file to write inside an allowed folder. The
// folder must exist. An existing file is refused unless overwrite is true.
boost::filesystem::path checked_output_file(const std::string &text, const std::vector<std::string> &suffixes, bool overwrite);

// True when the file name ends with the suffix, ignoring ASCII case.
bool has_suffix(const boost::filesystem::path &file, const std::string &suffix);

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r

#endif
