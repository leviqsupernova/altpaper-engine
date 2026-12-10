#include "CObject.h"

#include <algorithm>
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
    if (!this->m_ancestors.has_value ()) {
	// looked up once, in the scene data: a parent that failed to build still hides
	const auto& objects = this->getScene ().getScene ().objects;
	auto parent = this->m_object.parent;
	this->m_ancestors.emplace ();
	// bounded like CImage::resolveTransform, against parent cycles
	while (parent.has_value () && this->m_ancestors->size () < 32) {
	    const auto it = std::ranges::find_if (objects, [&parent] (const auto& cur) { return cur->id == *parent; });
	    if (it == objects.end ()) {
		break;
	    }
	    this->m_ancestors->push_back (it->get ());
	    parent = (*it)->parent;
	}
    }
    return std::ranges::any_of (*this->m_ancestors, [] (const Object* ancestor) {
	return !ancestor->groupVisible->value->getBool ();
    });
}
