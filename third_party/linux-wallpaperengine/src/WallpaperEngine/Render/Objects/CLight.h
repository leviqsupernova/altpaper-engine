#pragma once

#include "WallpaperEngine/Scripting/ScriptableObject.h"

namespace WallpaperEngine::Render::Objects {
using namespace WallpaperEngine::Data::Model;

/** Altpaper Engine: a scene light.  It draws nothing; registering its values runs their scripts. */
class CLight final : public Scripting::ScriptableObject {
public:
    CLight (Wallpapers::CScene& scene, const Light& light) :
	CObject (scene, light), ScriptableObject (scene, light) {
	this->registerProperty ("color", *light.color->value);
	this->registerProperty ("intensity", *light.intensity->value);
	this->registerProperty ("radius", *light.radius->value);
    }
};
} // namespace WallpaperEngine::Render::Objects
