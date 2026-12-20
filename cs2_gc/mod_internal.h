#pragma once

// CSForge's parts, shared between its implementation files but not part of the public API
// (mod_loader.h). The loader was one file; now one job each:
//
//   mod_build.cpp      mods\ -> csforge_dir.vpk and the catalog of what got in
//   mod_install.cpp    installing an archive and deleting a mod (the editor's Mods tab)
//   mod_json.cpp       strict JSON reader/writer for mod.json
//   mod_keyvalue.cpp   KeyValues text scanning and the merge of a mod's sections
//   mod_manifest.cpp   mod.json/mod.txt, dependencies, load order, ModStatuses, SetModState
//   mod_mount.cpp      the filesystem hook that puts the vpk in front of the game's files
//   mod_panorama.cpp   code put into the game's compiled Panorama scripts
//   mod_upgrader.cpp   the upgrader's catalog of priced items
//   mod_util.cpp       paths, files, the per-mod problem list
//   mod_version.cpp    versions and version ranges for dependencies/game_build

#include "mod_loader.h"
#include "mod_json.h"

#include <filesystem>
#include <map>

namespace ModLoader
{

// deep merge used for generated localized tokens that have no preceding base text
bool MergeDeepSections(std::string &baseText, std::string_view customText, MergeReport &report, std::string &error);

// <data>\mods\_build\csforge_dir.vpk. Not pakNN: filesystem_stdio checks every vpk against
// bin\win64\vpk.signatures by name. A name in the list ("pak01") from a folder the list doesn't
// have is fatal ("unexpected"), an unlisted pakNN is fatal too ("pakxx=off"), any other unlisted
// name gets mounted unsigned.
inline constexpr const char *VpkName = "csforge";
inline constexpr const char *BuildFolder = "_build";

// ------------------------------------------------------------------ mod_util.cpp

// one line in gc_log.txt, and a problem of the mod ("" = CSForge itself) in the editor's Mods tab
void Problem(std::string_view folder, bool error, std::string text);
void ClearProblems();
std::vector<ModProblem> ProblemsOf(std::string_view folder);

std::string Lower(std::string_view text);
std::filesystem::path Utf8Path(std::string_view path);
std::string PathUtf8(const std::filesystem::path &path);
bool ReadWholeFile(const std::string &path, std::string &out);
bool FileExists(const std::string &path);
std::string ModPath(const ModInfo &mod, std::string_view file);
// Validate a mod's optional content.json and reserve its declared typed ids in build order.
void ValidateContent(const std::vector<ModInfo> &mods);
std::vector<std::pair<std::string, std::string>> GeneratedContent(const ModInfo &mod);
std::vector<std::pair<std::string, std::string>> GeneratedBinaryContent(const ModInfo &mod);

// every file under <mod>\files, game relative lowercase paths like vpk trees have
void CollectModFiles(const std::filesystem::path &filesDir, std::vector<std::pair<std::string, std::filesystem::path>> &out);

// a compiled Source 2 file (*_c) whose header and block table make sense: uint32 size, uint16 header
// version 12, uint16 type version, uint32 block table offset 8, uint32 block count, then per block
// char[4] type, uint32 offset (from where it's stored), uint32 size. The size can be less than the
// file (textures and sounds keep their data after the blocks). True for every *_c of the game
// (checked on 2500 of pak01): a file that fails is no such file or a damaged one, and the client may
// crash on it
bool ValidResource(std::string_view data);

// ------------------------------------------------------------------ mod_manifest.cpp

// folder -> enabled, priority as Build saw them, to tell the editor what changed since the game started
void ClearLoadedState();
void RecordLoadedState(const std::string &folder, bool enabled, int priority);

// every mod with its manifest read and its dependencies/conflicts/load order resolved: the final
// order, blocked flags set, and the problems to report (Build logs them, the Mods tab shows them)
struct ResolvedMods
{
    std::vector<ModInfo> mods;
    std::vector<std::pair<std::string, ModProblem>> problems; // folder, problem
};
ResolvedMods ResolveMods();

// ------------------------------------------------------------------ mod_panorama.cpp

// the mods' panorama.txt patches, after the built-in fixes: on top of what's going into the vpk
// already (a fixed script, another mod's patch or a whole file of a mod), else the game's file
void ApplyModPanoramaPatches(const std::vector<const ModInfo *> &enabled, std::vector<VpkFile> &out);

} // namespace ModLoader
