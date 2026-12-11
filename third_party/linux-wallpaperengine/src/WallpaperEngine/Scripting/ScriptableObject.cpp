#include "ScriptableObject.h"

#include "ScriptEngine.h"
#include "WallpaperEngine/Data/Utils/ScopeGuard.h"

#include <ranges>

using namespace WallpaperEngine::Render;
using namespace WallpaperEngine::Scripting;

ScriptableObject::ScriptableObject (Wallpapers::CScene& scene, const Object& object) : CObject (scene, object) {
    // register common dynamic values
    this->registerProperty ("origin", *object.origin->value);
    this->registerProperty ("scale", *object.groupScale->value);
    this->registerProperty ("angles", *object.groupAngles->value);
    this->registerProperty ("visible", *object.groupVisible->value);
}

DynamicValue& ScriptableObject::getProperty (const std::string& name) {
    const auto it = this->m_properties.find (name);

    if (it == this->m_properties.end ()) {
	sLog.exception ("Property '" + name + "' not found on object '" + this->getObject ().name + "'");
    }

    return it->second.value;
}

const std::map<std::string, ScriptableObject::PropertyEntry>& ScriptableObject::getProperties () const {
    return this->m_properties;
}

void ScriptableObject::setVisible (bool visible) {
    const auto it = this->m_properties.find ("visible");

    if (it == this->m_properties.end ()) {
	return;
    }

    it->second.value.update (visible, DynamicValue::UpdateSource::Script);

    for (DynamicValue* copy : it->second.copies) {
	copy->update (visible, DynamicValue::UpdateSource::Script);
    }
}

void ScriptableObject::registerProperty (const std::string& name, DynamicValue& value) {
    const std::string key = name + "_" + std::to_string (this->getId ());

    if (const auto [it, added] = this->m_properties.emplace (name, PropertyEntry { .key = key, .value = value });
	!added) {
	it->second.copies.push_back (&value);
    }

    // Altpaper Engine: text scripts write thisLayer.text and are run by CText instead.
    // A second registration of a name is the layer's own copy of the value; the
    // script engine drives both.
    if (name != "text") {
	this->getScene ().getScriptEngine ().queueScript (key, value, *this);
    }
}
