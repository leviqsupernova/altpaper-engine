#include "CObject.h"

#include <utility>

using namespace WallpaperEngine;
using namespace WallpaperEngine::Render;
using namespace WallpaperEngine::Render::Wallpapers;

CObject::CObject (Wallpapers::CScene& scene, const Object& object) :
    Helpers::ContextAware (scene), m_scene (scene), m_object (object) { }

void CObject::setup () { }
void CObject::render () { }

Wallpapers::CScene& CObject::getScene () const { return this->m_scene; }

const AssetLocator& CObject::getAssetLocator () const { return this->getScene ().getAssetLocator (); }

int CObject::getId () const { return this->m_object.id; }

const Object& CObject::getObject () const { return this->m_object; }

bool CObject::isHiddenByParent () const {
    auto parent = this->m_object.parent;
    // bounded like CImage::resolveTransform, against parent cycles
    for (int depth = 0; parent.has_value () && depth < 32; depth++) {
	const CObject* object = this->getScene ().getObject (*parent);
	if (object == nullptr) {
	    break;
	}
	if (!object->getObject ().groupVisible->value->getBool ()) {
	    return true;
	}
	parent = object->getObject ().parent;
    }
    return false;
}
