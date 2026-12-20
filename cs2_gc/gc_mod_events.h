#pragma once

// Loads optional mods\<folder>\events.json files and subscribes their declarative handlers to
// GcEventBus. Called once when the client GC starts.
void LoadModEvents();
