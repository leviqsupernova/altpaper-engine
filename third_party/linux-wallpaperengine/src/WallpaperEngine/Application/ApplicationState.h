#pragma once

#include <atomic>

#include "ApplicationContext.h"

namespace WallpaperEngine::Application {
/**
 * Represents current application state
 */
class ApplicationState {
public:
    // Altpaper Engine: atomic, the stdin thread and the signal handler write these while
    // the render, audio and reader threads read them
    struct {
	std::atomic<bool> keepRunning;
    } general {};

    struct {
	std::atomic<bool> enabled;
	std::atomic<int> volume;
    } audio {};

    struct {
	bool enabled;
    } mouse {};
};
} // namespace WallpaperEngine::Application