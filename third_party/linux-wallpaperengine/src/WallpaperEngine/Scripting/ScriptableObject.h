#pragma once

#include <vector>
#include "WallpaperEngine/Data/Model/Types.h"
#include "WallpaperEngine/Render/CObject.h"

namespace WallpaperEngine::Render::Wallpapers {
class CScene;
}

namespace WallpaperEngine::Scripting {
class ScriptableObject : virtual public CObject {
public:
    struct PropertyEntry {
	std::string key;
	DynamicValue& value;
	std::vector<DynamicValue*> copies = {}; // the same property, kept again by a subclass
    };

    ScriptableObject (Wallpapers::CScene& scene, const Object& object);
    virtual ~ScriptableObject () = default;

    DynamicValue& getProperty (const std::string& name);

    const std::map<std::string, PropertyEntry>& getProperties () const;

    /** What a script's `thisLayer.visible = x` does. */
    void setVisible (bool visible);

protected:
    void registerProperty (const std::string& name, DynamicValue& value);

private:
    std::map<std::string, PropertyEntry> m_properties;
};
}