#include "ScriptableObjectAdapter.h"

#include <utility>

#include "WallpaperEngine/Data/Utils/ScopeGuard.h"
#include "WallpaperEngine/Scripting/ScriptEngine.h"
#include "WallpaperEngine/Scripting/ScriptableObject.h"

using namespace WallpaperEngine::Data::Model;
using namespace WallpaperEngine::Data::Utils;
using namespace WallpaperEngine::Scripting::Adapters;

#define SCRIPTABLE_OPAQUE_MAGIC 0xdeadbeef

struct OpaqueScriptableObjectAdapter {
    unsigned int magic;
    ScriptableObjectAdapter& adapter;
    WallpaperEngine::Scripting::ScriptableObject& object;
};

JSValue scriptableobject_property_get (JSContext* ctx, JSValueConst obj_val, JSAtom atom, JSValueConst receiver) {
    JSClassID classId = 0;

    auto* container = static_cast<OpaqueScriptableObjectAdapter*> (JS_GetAnyOpaque (obj_val, &classId));

    if (!container || container->magic != SCRIPTABLE_OPAQUE_MAGIC) {
	return JS_EXCEPTION;
    }

    const char* name = JS_AtomToCString (ctx, atom);

    if (name == nullptr) {
	return JS_EXCEPTION;
    }

    ScopeGuard guard ([=] { JS_FreeCString (ctx, name); });

    try {
	// find the property inside, otherwise return undefined
	auto& property = container->object.getProperty (name);

	return container->adapter.getEngine ().dynamicToJs (property);
    } catch (const std::exception& e) {
	return JS_UNDEFINED;
    }
}

int scriptableobject_property_set (
    JSContext* ctx, JSValueConst obj_val, JSAtom atom, JSValueConst val, JSValueConst receiver, int flags
) {
    JSClassID classId = 0;

    auto* container = static_cast<OpaqueScriptableObjectAdapter*> (JS_GetAnyOpaque (obj_val, &classId));

    if (!container || container->magic != SCRIPTABLE_OPAQUE_MAGIC) {
	return -1;
    }

    const char* name = JS_AtomToCString (ctx, atom);

    if (name == nullptr) {
	return -1;
    }

    return 0;
}

// Altpaper Engine (upstream 5da50734): getLayer() runs every frame, so free its record.
static void scriptableobject_finalizer (JSRuntime* rt, JSValueConst val) {
    JSClassID classId = 0;
    delete static_cast<OpaqueScriptableObjectAdapter*> (JS_GetAnyOpaque (val, &classId));
}

// Altpaper Engine: the property hooks above are never installed (m_exoticMethods stays
// empty), so `visible`, the one scripts need to work, is an ordinary accessor.
static WallpaperEngine::Scripting::ScriptableObject* layer_of (JSValueConst value) {
    JSClassID classId = 0;
    auto* container = static_cast<OpaqueScriptableObjectAdapter*> (JS_GetAnyOpaque (value, &classId));

    return container && container->magic == SCRIPTABLE_OPAQUE_MAGIC ? &container->object : nullptr;
}

static JSValue layer_visible_get (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    const auto* layer = layer_of (this_val);

    if (layer == nullptr) {
	return JS_UNDEFINED;
    }

    const auto it = layer->getProperties ().find ("visible");

    return it == layer->getProperties ().end () ? JS_UNDEFINED : JS_NewBool (ctx, it->second.value.getBool ());
}

static JSValue layer_visible_set (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    if (auto* layer = layer_of (this_val); layer != nullptr && argc > 0) {
	layer->setVisible (JS_ToBool (ctx, argv[0]) > 0);
    }

    return JS_UNDEFINED;
}

ScriptableObjectAdapter::ScriptableObjectAdapter (ScriptEngine& engine, std::string name) :
    ObjectAdapter (engine), m_exoticMethods (), m_name (std::move (name)) {
    this->registerType (
	{
	    .class_name = m_name.c_str (),
	    .finalizer = scriptableobject_finalizer,
	    .exotic = &m_exoticMethods,
	}
    );

    JSContext* ctx = engine.getContext ();
    const JSValue prototype = JS_NewObjectProto (ctx, JS_NULL);
    const JSAtom visible = JS_NewAtom (ctx, "visible");
    JS_DefinePropertyGetSet (
	ctx, prototype, visible, JS_NewCFunction (ctx, layer_visible_get, "visible", 0),
	JS_NewCFunction (ctx, layer_visible_set, "visible", 1), JS_PROP_ENUMERABLE
    );
    JS_FreeAtom (ctx, visible);
    JS_SetClassProto (ctx, this->m_classId, prototype);
}

JSValue ScriptableObjectAdapter::instantiate (ScriptableObject& object) {
    JSValue result = this->ObjectAdapter::instantiate (object);
    JS_SetOpaque (
	result,
	new OpaqueScriptableObjectAdapter { .magic = SCRIPTABLE_OPAQUE_MAGIC, .adapter = *this, .object = object }
    );

    return result;
}

JSValue ScriptableObjectAdapter::instantiate (DynamicValue& value) {
    throw std::runtime_error ("Cannot create a ScriptableObject instance from a DynamicValue");
}