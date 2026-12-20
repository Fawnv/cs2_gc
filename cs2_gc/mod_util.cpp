#include "stdafx.h"
#include "mod_internal.h"
#include "platform.h"

namespace ModLoader
{

// mod folder ("" = CSForge itself) -> what Build had to say, for the editor's Mods tab
static std::map<std::string, std::vector<ModProblem>> s_problems;

void Problem(std::string_view folder, bool error, std::string text)
{
    Platform::Print("CSForge: {}{}{}\n", folder, folder.empty() ? "" : ": ", text);

    // once: a token that can't be replaced comes up again for every language
    std::vector<ModProblem> &problems = s_problems[std::string{ folder }];
    if (std::none_of(problems.begin(), problems.end(), [&](const ModProblem &problem) { return problem.text == text; }))
    {
        problems.push_back({ error, std::move(text) });
    }
}

void ClearProblems()
{
    s_problems.clear();
}

std::vector<ModProblem> ProblemsOf(std::string_view folder)
{
    auto it = s_problems.find(std::string{ folder });
    return it != s_problems.end() ? it->second : std::vector<ModProblem>{};
}

std::vector<ModProblem> GeneralProblems()
{
    return ProblemsOf({});
}

std::string Lower(std::string_view text)
{
    std::string out{ text };
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::filesystem::path Utf8Path(std::string_view path)
{
#ifndef _WIN32
    std::string s{ path };
    for (char &c : s)
    {
        if (c == '\\') c = '/';
    }
    return std::filesystem::path{ std::u8string_view{ reinterpret_cast<const char8_t *>(s.data()), s.size() } };
#else
    return std::filesystem::path{ std::u8string_view{ reinterpret_cast<const char8_t *>(path.data()), path.size() } };
#endif
}

std::string PathUtf8(const std::filesystem::path &path)
{
    std::u8string text = path.u8string();
    return std::string{ reinterpret_cast<const char *>(text.data()), text.size() };
}

bool ReadWholeFile(const std::string &path, std::string &out)
{
    out.clear();
    FILE *f = Platform::OpenFile(path, "rb");
    if (!f)
    {
        return false;
    }

    char buffer[65536];
    size_t read;
    while ((read = fread(buffer, 1, sizeof(buffer), f)) > 0)
    {
        out.append(buffer, read);
    }

    fclose(f);
    return true;
}

bool FileExists(const std::string &path)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(Utf8Path(path), ec);
}

std::string ModPath(const ModInfo &mod, std::string_view file)
{
#ifdef _WIN32
    return Platform::DataPath("mods") + "\\" + mod.folder + "\\" + std::string{ file };
#else
    return Platform::DataPath("mods") + "/" + mod.folder + "/" + std::string{ file };
#endif
}

// every file under <mod>\files, game relative lowercase paths like vpk trees have
void CollectModFiles(const std::filesystem::path &filesDir, std::vector<std::pair<std::string, std::filesystem::path>> &out)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(filesDir, ec))
    {
        return;
    }

    for (auto it = std::filesystem::recursive_directory_iterator{ filesDir, ec }; !ec && it != std::filesystem::recursive_directory_iterator{}; it.increment(ec))
    {
        if (it->is_regular_file(ec))
        {
            std::u8string relative = std::filesystem::relative(it->path(), filesDir, ec).generic_u8string();
            out.emplace_back(Lower(std::string_view{ reinterpret_cast<const char *>(relative.data()), relative.size() }), it->path());
        }
    }
}

bool ValidResource(std::string_view data)
{
    auto read32 = [&](size_t at) {
        uint32_t value;
        memcpy(&value, data.data() + at, 4);
        return value;
    };

    if (data.size() < 16)
    {
        return false;
    }

    uint16_t headerVersion;
    memcpy(&headerVersion, data.data() + 4, 2);
    uint32_t size = read32(0), blockOffset = read32(8), blockCount = read32(12);
    if (headerVersion != 12 || size < 16 || size > data.size() || blockOffset != 8 || blockCount > 64 || 16 + blockCount * 12ull > data.size())
    {
        return false;
    }

    for (uint32_t i = 0; i < blockCount; i++)
    {
        size_t at = 16 + i * 12;
        if (at + 4 + static_cast<uint64_t>(read32(at + 4)) + read32(at + 8) > data.size())
        {
            return false;
        }
    }
    return true;
}

} // namespace ModLoader
