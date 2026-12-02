#pragma once

class ItemSchema;

namespace EditorCatalog
{
// Writes an isolated, read-only HTTP snapshot under mods/_build/editor. Empty when mods are off.
// Returns the mount directory, or an empty string if generation failed.
std::string Build(const ItemSchema &schema);
}
