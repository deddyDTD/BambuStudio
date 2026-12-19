#include "McpFiles.hpp"

#include <boost/filesystem.hpp>
#include <boost/system/error_code.hpp>

#include <wx/stdpaths.h>

#include "McpProtocol.hpp"

#include "libslic3r/AppConfig.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"

namespace Slic3r {
namespace GUI {
namespace Mcp {

namespace fs = boost::filesystem;

const char *const AllowedFoldersKey = "mcp_allowed_folders";

namespace {

const char *const DefaultFolderName = "BambuStudio MCP";

std::string lower_ascii(std::string text)
{
    for (char &c : text)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return text;
}

// Form used to compare paths: forward slashes, no trailing slash, and lower
// case on Windows where file names ignore case.
std::string comparable(const fs::path &path)
{
    std::string text = path.generic_string();
    while (text.size() > 1 && text.back() == '/')
        text.pop_back();
#ifdef _WIN32
    text = lower_ascii(text);
#endif
    return text;
}

fs::path normalised(const fs::path &path)
{
    boost::system::error_code ec;
    fs::path result = fs::weakly_canonical(path, ec);
    if (ec)
        throw ToolError("The path cannot be resolved.");
    return result;
}

bool is_inside(const fs::path &file, const fs::path &folder)
{
    const std::string inner = comparable(file);
    const std::string outer = comparable(folder);
    if (outer.empty() || inner.size() <= outer.size())
        return false;
    if (inner.compare(0, outer.size(), outer) != 0)
        return false;
    return outer.back() == '/' || inner[outer.size()] == '/';
}

std::string folder_hint()
{
    std::string hint = "Allowed folders: ";
    bool        first = true;
    for (const fs::path &folder : allowed_folders()) {
        if (!first)
            hint += "; ";
        hint += folder.string();
        first = false;
    }
    hint += ". The user can add folders under \"";
    hint += AllowedFoldersKey;
    hint += "\" in the application configuration file.";
    return hint;
}

fs::path checked_path(const std::string &text, const std::vector<std::string> &suffixes)
{
    if (text.empty())
        throw ToolError("The path is empty.");
    const fs::path given(text);
    if (!given.is_absolute())
        throw ToolError("The path must be absolute. " + folder_hint());

    const fs::path file = normalised(given);

    bool allowed = false;
    for (const fs::path &folder : allowed_folders())
        if (is_inside(file, folder)) {
            allowed = true;
            break;
        }
    if (!allowed)
        throw ToolError("The path is outside the folders the user allowed. " + folder_hint());

    bool suffix_ok = false;
    for (const std::string &suffix : suffixes)
        if (has_suffix(file, suffix)) {
            suffix_ok = true;
            break;
        }
    if (!suffix_ok) {
        std::string list;
        for (const std::string &suffix : suffixes)
            list += (list.empty() ? "" : ", ") + suffix;
        throw ToolError("The file name must end with one of: " + list + ".");
    }
    return file;
}

} // namespace

bool has_suffix(const fs::path &file, const std::string &suffix)
{
    const std::string name = lower_ascii(file.filename().string());
    return name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::vector<fs::path> allowed_folders()
{
    std::vector<fs::path> folders;
    boost::system::error_code ec;

    const std::string documents = into_u8(wxStandardPaths::Get().GetDocumentsDir());
    if (!documents.empty()) {
        const fs::path folder = fs::path(documents) / DefaultFolderName;
        fs::create_directories(folder, ec);
        ec.clear();
        if (fs::is_directory(folder, ec)) {
            const fs::path resolved = fs::weakly_canonical(folder, ec);
            if (!ec)
                folders.push_back(resolved);
        }
    }

    if (const AppConfig *config = wxGetApp().app_config) {
        const std::string listed = config->get(AllowedFoldersKey);
        size_t            start  = 0;
        while (start <= listed.size()) {
            size_t end = listed.find(';', start);
            if (end == std::string::npos)
                end = listed.size();
            const std::string item = listed.substr(start, end - start);
            start = end + 1;
            if (item.empty())
                continue;
            const fs::path folder(item);
            ec.clear();
            // Relative entries and drive or file system roots are ignored.
            if (!folder.is_absolute() || !fs::is_directory(folder, ec))
                continue;
            const fs::path resolved = fs::weakly_canonical(folder, ec);
            if (ec || !resolved.has_parent_path() || resolved == resolved.root_path())
                continue;
            folders.push_back(resolved);
        }
    }
    return folders;
}

fs::path checked_input_file(const std::string &text, const std::vector<std::string> &suffixes)
{
    const fs::path file = checked_path(text, suffixes);
    boost::system::error_code ec;
    if (!fs::is_regular_file(file, ec))
        throw ToolError("The file does not exist.");
    return file;
}

fs::path checked_output_file(const std::string &text, const std::vector<std::string> &suffixes, bool overwrite)
{
    const fs::path file = checked_path(text, suffixes);
    boost::system::error_code ec;
    if (!fs::is_directory(file.parent_path(), ec))
        throw ToolError("The folder of the output file does not exist.");
    ec.clear();
    if (fs::exists(file, ec)) {
        if (!fs::is_regular_file(file, ec))
            throw ToolError("The output path exists and is not a file.");
        if (!overwrite)
            throw ToolError("The file already exists. Pass overwrite true to replace it.");
    }
    return file;
}

} // namespace Mcp
} // namespace GUI
} // namespace Slic3r
