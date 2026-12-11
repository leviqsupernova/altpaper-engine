#include "ScriptModule.h"

#include "WallpaperEngine/Scripting/ScriptEngine.h"

using namespace WallpaperEngine::Scripting::Modules;

// Altpaper Engine: a C module's exports are declared when it is created but can only
// be given values while it initialises, so they wait on a global object named
// after the module.
static int module_init (JSContext* ctx, JSModuleDef* module) {
    const JSAtom name = JS_GetModuleName (ctx, module);
    const JSValue global = JS_GetGlobalObject (ctx);
    const JSValue values = JS_GetProperty (ctx, global, name);

    JSPropertyEnum* own = nullptr;
    uint32_t count = 0;

    if (JS_GetOwnPropertyNames (ctx, &own, &count, values, JS_GPN_STRING_MASK) == 0) {
	for (uint32_t i = 0; i < count; i++) {
	    const char* exported = JS_AtomToCString (ctx, own[i].atom);
	    JS_SetModuleExport (ctx, module, exported, JS_GetProperty (ctx, values, own[i].atom));
	    JS_FreeCString (ctx, exported);
	}
	JS_FreePropertyEnum (ctx, own, count);
    }

    JS_FreeValue (ctx, values);
    JS_FreeValue (ctx, global);
    JS_FreeAtom (ctx, name);

    return 0;
}

ScriptModule::ScriptModule (ScriptEngine& engine, const std::string& name) : m_name (name), m_engine (engine) {
    JSContext* ctx = this->m_engine.getContext ();
    this->m_definition = JS_NewCModule (ctx, this->m_name.c_str (), module_init);
    const JSValue global = JS_GetGlobalObject (ctx);
    JS_SetPropertyStr (ctx, global, this->m_name.c_str (), JS_NewObject (ctx));
    JS_FreeValue (ctx, global);
}

void ScriptModule::provide (const char* name, JSValue value) {
    JSContext* ctx = this->m_engine.getContext ();
    const JSValue global = JS_GetGlobalObject (ctx);
    const JSValue values = JS_GetPropertyStr (ctx, global, this->m_name.c_str ());

    JS_AddModuleExport (ctx, this->m_definition, name);
    JS_SetPropertyStr (ctx, values, name, value);

    JS_FreeValue (ctx, values);
    JS_FreeValue (ctx, global);
}

ScriptModule::~ScriptModule () { }