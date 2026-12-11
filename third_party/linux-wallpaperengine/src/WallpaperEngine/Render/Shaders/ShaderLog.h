#pragma once

// Altpaper Engine: Workshop shaders fail often, and a driver log plus the whole source
// per failure floods the user journal.

#include <cstdlib>
#include <sstream>
#include <string>

namespace WallpaperEngine::Render::Shaders {

inline bool shaderDebug () { return std::getenv ("ALTPAPER_SCENE_DEBUG") != nullptr; }

/** The first line of a compiler log that names an error, else its first line. */
inline std::string firstErrorLine (const std::string& log) {
    std::istringstream lines (log);
    std::string line, first;
    while (std::getline (lines, line)) {
	if (line.find_first_not_of (" \t\r") == std::string::npos) {
	    continue;
	}
	if (line.find ("error") != std::string::npos || line.find ("ERROR") != std::string::npos) {
	    return line.substr (0, 300);
	}
	if (first.empty ()) {
	    first = line.substr (0, 300);
	}
    }
    return first;
}

} // namespace WallpaperEngine::Render::Shaders
