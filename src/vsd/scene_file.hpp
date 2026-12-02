#pragma once

#include "scene.hpp"

#include <string>
#include <vector>

namespace vsd {

struct SceneDescription {
    std::string              name;
    std::vector<SceneObject> objects;
};

// Parses a JSON scene file into fully resolved objects, expanding any
// "scatter" blocks. Throws std::runtime_error with the offending field named.
//
// `scatterCountOverride` / `scatterSeedOverride` come from --boxes / --seed and
// are applied to every scatter block when non-zero.
SceneDescription loadSceneFile(const std::string& path, uint32_t scatterCountOverride = 0,
                               uint32_t scatterSeedOverride = 0);

// Search order for a scene given on the command line or by default:
// as given, then <assets>/scenes/<name>, with ".json" appended if absent.
std::string resolveScenePath(const std::string& nameOrPath);

// The .json files in whichever scenes directory resolveScenePath would search,
// by bare name and sorted. Empty if none is found - the UI shows that rather
// than pretending there is nothing to load.
std::vector<std::string> availableSceneNames();

}  // namespace vsd
