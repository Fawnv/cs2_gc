#include "stdafx.h"
#include "mod_internal.h"
#include "platform.h"

namespace ModLoader
{

// ------------------------------------------------------------------ installing and deleting from the editor

constexpr const char *InstallFolder = "_install";
constexpr const char *TrashFolder = "_trash";
constexpr uint64_t MaxInstallBytes = 8ull << 30;
constexpr size_t MaxInstallFiles = 50000;

static std::string s_installing; // the mod folder an install is writing, empty: none
static uint64_t s_installBytes;
static size_t s_installFiles;

// a mod folder's name as the loader takes it: one path component, not hidden from ListMods
static bool ValidModFolder(std::string_view folder)
{
    if (folder.empty() || folder.size() > 64 || folder[0] == '_' || folder[0] == '.' || folder.back() == '.' || folder.back() == ' ')
    {
        return false;
    }

    return std::all_of(folder.begin(), folder.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == ' ';
    });
}

// a file's path inside a mod, from the editor: relative, no "..", nothing Windows reads as a drive
// or a stream
static bool ValidModFilePath(std::string_view path)
{
    if (path.empty() || path.size() > 400)
    {
        return false;
    }

    size_t start = 0;
    int depth = 0;
    while (start <= path.size())
    {
        size_t end = path.find('/', start);
        std::string_view part = path.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ' || ++depth > 24)
        {
            return false;
        }

        for (char c : part)
        {
            if (static_cast<unsigned char>(c) < 32 || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            {
                return false;
            }
        }

        if (end == std::string_view::npos)
        {
            break;
        }
        start = end + 1;
    }

    return true;
}

static std::filesystem::path ModsPath(std::string_view folder, std::string_view inside = {})
{
    std::string path = Platform::DataPath("mods");
    for (std::string_view part : { folder, inside })
    {
        if (!part.empty())
        {
#ifdef _WIN32
            path += "\\";
#else
            path += "/";
#endif
            path += part;
        }
    }
    return Utf8Path(path);
}

// to <data>\mods\_trash\<folder>, replacing what the trash has under that name
static bool MoveToTrash(std::string_view folder, std::string &error)
{
    std::error_code ec;
    std::filesystem::create_directories(ModsPath(TrashFolder), ec);
    std::filesystem::remove_all(ModsPath(TrashFolder, folder), ec);
    std::filesystem::rename(ModsPath(folder), ModsPath(TrashFolder, folder), ec);
    if (ec)
    {
        error = std::format("can't move mods\\{} to mods\\{} ({}): is a file of it open?", folder, TrashFolder, ec.message());
        return false;
    }
    return true;
}

bool InstallBegin(std::string_view folder, std::string &error)
{
    std::error_code ec;
    std::filesystem::remove_all(ModsPath(InstallFolder), ec);
    s_installing.clear();
    s_installBytes = 0;
    s_installFiles = 0;

    if (!ValidModFolder(folder))
    {
        error = std::format("'{}' can't be a mod folder's name (letters, digits, space, _ - . only, not starting with _ or .)", folder);
        return false;
    }

    std::filesystem::create_directories(ModsPath(InstallFolder, folder), ec);
    if (ec)
    {
        error = std::format("can't create mods\\{}\\{} ({})", InstallFolder, folder, ec.message());
        return false;
    }

    s_installing = folder;
    return true;
}

bool InstallWrite(std::string_view path, bool first, const void *data, size_t size, std::string &error)
{
    if (s_installing.empty())
    {
        error = "no install is going on";
        return false;
    }

    if (!ValidModFilePath(path))
    {
        error = std::format("'{}' isn't a path a mod's file can have", path);
        return false;
    }

    s_installBytes += size;
    s_installFiles += first ? 1 : 0;
    if (s_installBytes > MaxInstallBytes || s_installFiles > MaxInstallFiles)
    {
        error = "the archive is too big (over 8 GB or 50000 files)";
        return false;
    }

    std::filesystem::path full = ModsPath(InstallFolder, s_installing) / Utf8Path(path);
    std::error_code ec;
    std::filesystem::create_directories(full.parent_path(), ec);
    FILE *f = Platform::OpenFile(PathUtf8(full), first ? "wb" : "ab");
    if (!f)
    {
        error = std::format("can't write {}", path);
        return false;
    }

    bool written = fwrite(data, 1, size, f) == size;
    written = (fclose(f) == 0) && written;
    if (!written)
    {
        error = std::format("can't write {} (disk full?)", path);
    }
    return written;
}

bool InstallEnd(bool commit, std::string &summary, std::string &error)
{
    std::string folder = std::move(s_installing);
    s_installing.clear();

    std::error_code ec;
    bool done = false;
    if (folder.empty())
    {
        error = "no install is going on";
    }
    else if (!commit)
    {
        error = "stopped";
    }
    else if (!s_installFiles)
    {
        error = "the archive has no files";
    }
    else
    {
        bool replaced = std::filesystem::exists(ModsPath(folder), ec);
        if (!replaced || MoveToTrash(folder, error))
        {
            std::filesystem::rename(ModsPath(InstallFolder, folder), ModsPath(folder), ec);
            if (ec)
            {
                error = std::format("can't move the files to mods\\{} ({})", folder, ec.message());
            }
            else
            {
                summary = std::format("{}: {} files, {:.1f} MB{}", folder, s_installFiles, s_installBytes / 1048576.0,
                    replaced ? std::format(", the mod that was there is in mods\\{}", TrashFolder) : std::string{});
                Platform::Print("CSForge: installed {} (from the inventory editor, next game start)\n", summary);
                done = true;
            }
        }
    }

    std::filesystem::remove_all(ModsPath(InstallFolder), ec);
    return done;
}

bool DeleteMod(std::string_view folder, std::string &error)
{
    // only folders ListMods knows: the name comes from the editor's websocket
    std::vector<ModInfo> mods = ListMods();
    if (std::none_of(mods.begin(), mods.end(), [&](const ModInfo &m) { return m.folder == folder; }))
    {
        error = "no mod folder named " + std::string{ folder };
        return false;
    }

    if (!MoveToTrash(folder, error))
    {
        return false;
    }

    Platform::Print("CSForge: {} moved to mods\\{} (from the inventory editor)\n", folder, TrashFolder);
    return true;
}

} // namespace ModLoader
