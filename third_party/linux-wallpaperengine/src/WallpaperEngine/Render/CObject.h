#pragma once

#include <optional>
#include <string>
#include <vector>

#include "WallpaperEngine/Render/Helpers/ContextAware.h"

#include "WallpaperEngine/Render/Wallpapers/CScene.h"

namespace WallpaperEngine::Render::Wallpapers {
class CScene;
}

namespace WallpaperEngine::Render {
class CObject : public Helpers::ContextAware, public TypeCaster {
public:
    CObject (Wallpapers::CScene& scene, const Object& object);
    virtual ~CObject () override = default;

    virtual void setup ();
    virtual void render ();

    [[nodiscard]] Wallpapers::CScene& getScene () const;
    [[nodiscard]] const AssetLocator& getAssetLocator () const;
    [[nodiscard]] int getId () const;
    [[nodiscard]] const Object& getObject () const;
    /** Altpaper Engine: whether a layer this one is parented to is hidden, which hides it too. */
    [[nodiscard]] bool isHiddenByParent () const;

private:
    Wallpapers::CScene& m_scene;
    const Object& m_object;
    mutable std::optional<std::vector<const Object*>> m_ancestors;
};
} // namespace WallpaperEngine::Render