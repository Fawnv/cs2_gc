#pragma once

// the upgrader: cs2_gc's own window (mods\upgrader) and the catalog of priced items behind it.
// The window's JavaScript gets the catalog through @csforge:upgrader_*@, see mod_panorama.cpp.

namespace ModLoader
{

// what the window and the code expect from each other ("needs" "upgrader 2" in a mod's panorama.txt)
inline constexpr int UpgraderVersion = 2;

// the catalog as the window reads it: def, kit, tier, kind, tint, then 15 prices, per item
std::string UpgraderCatalogText();

// builds the catalog this run needs for its panorama.txt patches; once, on the first @csforge:...@
void EnsureUpgraderCatalog();
void ResetUpgraderCatalog();

} // namespace ModLoader
