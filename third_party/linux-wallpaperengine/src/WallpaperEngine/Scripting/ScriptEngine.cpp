#include "ScriptEngine.h"

#include "Adapters/ScriptableObjectAdapter.h"
#include "Modules/ColorModule.h"
#include "Modules/MathModule.h"
#include "Modules/ScriptModule.h"
#include "ScriptPropertiesObject.h"
#include "ScriptableObject.h"
#include "WallpaperEngine/Audio/AudioContext.h"
#include "WallpaperEngine/Audio/Drivers/Recorders/PlaybackRecorder.h"
#include "WallpaperEngine/Data/Utils/ScopeGuard.h"
#include "WallpaperEngine/Logging/Log.h"
#include "WallpaperEngine/Render/CObject.h"
#include "WallpaperEngine/Render/Objects/CSound.h"
#include "WallpaperEngine/Render/Wallpapers/CScene.h"
#include "WallpaperEngine/Scripting/Builtins.generated.h"
#include "quickjs.h"
#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <future>
#include <optional>
#include <poll.h>
#include <ranges>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace WallpaperEngine::Render::Objects {
class CSound;
}
using namespace WallpaperEngine::Scripting;
using namespace WallpaperEngine::Data::Model;

extern char** environ;
extern float g_Time;
extern float g_TimeLast;

void scriptengine_dump (JSContext* ctx, JSValueConst obj) {
    JSPropertyEnum* props;
    uint32_t len;

    if (JS_GetOwnPropertyNames (ctx, &props, &len, obj, JS_GPN_STRING_MASK | JS_GPN_SYMBOL_MASK) < 0) {
	return;
    }

    for (uint32_t i = 0; i < len; ++i) {
	const char* name = JS_AtomToCString (ctx, props[i].atom);

	JSValue val = JS_GetProperty (ctx, obj, props[i].atom);

	const char* value_str = JS_ToCString (ctx, val);

	printf ("%s = %s\n", name, value_str ? value_str : "<non-string>");

	JS_FreeCString (ctx, value_str);
	JS_FreeValue (ctx, val);
	JS_FreeCString (ctx, name);
    }

    js_free (ctx, props);
}

JSModuleDef* scriptengine_module_loader (JSContext* ctx, const char* module, void* opaque) {
    const auto* scriptEngine = static_cast<ScriptEngine*> (opaque);

    const auto& modules = scriptEngine->getModules ();
    const auto it = modules.find (module);

    if (it == modules.end ()) {
	return nullptr;
    }

    return it->second->getDefinition ();
}

JSValue ScriptEngine::dynamicToJs (DynamicValue& value) const {
    switch (value.getType ()) {
	case DynamicValue::Null:
	    return JS_NULL;
	case DynamicValue::String:
	    return JS_NewString (this->m_context, value.getString ().c_str ());
	case DynamicValue::Float:
	    return JS_NewFloat64 (this->m_context, value.getFloat ());
	case DynamicValue::Int:
	    return JS_NewInt32 (this->m_context, value.getInt ());
	case DynamicValue::Boolean:
	    return JS_NewBool (this->m_context, value.getBool ());
	case DynamicValue::Vec2:
	    return this->m_adapters.vec2->instantiate (value);
	case DynamicValue::Vec3:
	    return this->m_adapters.vec3->instantiate (value);
	case DynamicValue::Vec4:
	    return this->m_adapters.vec4->instantiate (value);
	default:
	    return JS_UNDEFINED;
    }
}

// Altpaper Engine: a script's result is applied only when it fits the property's own
// type; anything else keeps the value the layer already has.
static void applyScriptResult (JSContext* ctx, JSValueConst result, DynamicValue& target, float degrees) {
    constexpr auto source = DynamicValue::UpdateSource::Script;
    const auto number = [ctx, degrees] (JSValueConst value, float& out) {
	if (!JS_IsNumber (value) && !JS_IsBool (value)) {
	    return false;
	}
	double read = 0.0;
	JS_ToFloat64 (ctx, &read, value);
	out = static_cast<float> (read) / degrees;
	return std::isfinite (out);
    };

    float scalar = 0.0f;
    int components = 0;

    switch (target.getType ()) {
	case DynamicValue::String:
	    if (JS_IsString (result)) {
		const char* text = JS_ToCString (ctx, result);
		target.update (std::string (text == nullptr ? "" : text), source);
		JS_FreeCString (ctx, text);
	    }
	    return;
	case DynamicValue::Boolean:
	    if (number (result, scalar)) {
		target.update (scalar != 0.0f, source);
	    }
	    return;
	case DynamicValue::Int:
	case DynamicValue::Float:
	    if (number (result, scalar)) {
		target.update (scalar, source);
	    }
	    return;
	case DynamicValue::Vec2:
	    components = 2;
	    break;
	case DynamicValue::Vec3:
	    components = 3;
	    break;
	case DynamicValue::Vec4:
	    components = 4;
	    break;
	default:
	    return;
    }

    glm::vec4 vector = target.getVec4 ();

    if (number (result, scalar)) {
	vector = glm::vec4 (scalar);
    } else if (JS_IsObject (result)) {
	constexpr const char* names[] = { "x", "y", "z", "w" };
	for (int i = 0; i < components; i++) {
	    const JSValue component = JS_GetPropertyStr (ctx, result, names[i]);
	    const bool usable = number (component, vector[i]);
	    JS_FreeValue (ctx, component);
	    if (!usable && i < 3) { // a Vec3 result leaves a colour's alpha alone
		return;
	    }
	}
    } else {
	return;
    }

    if (components == 2) {
	target.update (glm::vec2 (vector), source);
    } else if (components == 3) {
	target.update (glm::vec3 (vector), source);
    } else {
	target.update (vector, source);
    }
}

ScriptEngine::ScriptEngine (Wallpapers::CScene& scene, Media::MediaSource& mediaSource) :
    m_scene (scene), m_mediaSource (mediaSource) {
    this->m_unregisterMediaUpdateCallback
	= mediaSource.addMetadataListener ([this] (const Media::MediaSource::MediaInfo& info) {
	      this->notifyMediaUpdate (info);
	  });

    this->m_unregisterAlbumArtUpdateCallback
	= mediaSource.addAlbumArtListener ([this] (const Media::MediaSource::MediaInfo& info) {
	      // TODO: SEPARATE THESE INTO THEIR OWN UPDATES SO JS ONLY RECEIVES THE MEANINGFUL UPDATES
	      this->notifyMediaUpdate (info);
	  });

    this->m_runtime = JS_NewRuntime ();

    if (!this->m_runtime) {
	sLog.exception ("ScriptEngine: Failed to create JS runtime");
    }

    // Altpaper Engine: a script that loops forever must not freeze the wallpaper.
    JS_SetInterruptHandler (
	this->m_runtime,
	[] (JSRuntime*, void* opaque) -> int {
	    return std::chrono::steady_clock::now () > static_cast<ScriptEngine*> (opaque)->m_deadline ? 1 : 0;
	},
	this
    );
    // Altpaper Engine: nor may one that keeps what it allocates take the machine's memory.
    JS_SetMemoryLimit (this->m_runtime, 256 * 1024 * 1024);

    // debug leaks on termination
    JS_SetDumpFlags (this->m_runtime, JS_DUMP_LEAKS);

    this->m_context = JS_NewContext (this->m_runtime);

    if (!this->m_context) {
	JS_FreeRuntime (this->m_runtime);
	sLog.exception ("ScriptEngine: Failed to create JS context");
    }

    this->m_globalThis = JS_GetGlobalObject (this->m_context);

    this->m_adapters = {
	.vec4 = std::unique_ptr<Adapters::VectorAdapter<4>> (new Adapters::VectorAdapter<4> (*this)),
	.vec3 = std::unique_ptr<Adapters::VectorAdapter<3>> (new Adapters::VectorAdapter<3> (*this)),
	.vec2 = std::unique_ptr<Adapters::VectorAdapter<2>> (new Adapters::VectorAdapter<2> (*this)),
	.object
	= std::unique_ptr<Adapters::ScriptableObjectAdapter> (new Adapters::ScriptableObjectAdapter (*this, "ILayer")),
    };

    this->m_engineObject = std::make_unique<EngineObject> (*this, scene);
    this->m_inputObject = std::make_unique<InputObject> (*this, scene);
    this->m_sceneObject = std::make_unique<SceneObject> (*this, scene);
    this->m_consoleObject = std::make_unique<ConsoleObject> (*this, scene);
    this->m_scriptPropertiesObject = std::make_unique<ScriptPropertiesObject> (*this, scene);

    auto wemath = std::make_unique<Modules::MathModule> (*this);
    auto wecolor = std::make_unique<Modules::ColorModule> (*this);

    this->m_modules.emplace (wemath->getName (), std::move (wemath));
    this->m_modules.emplace (wecolor->getName (), std::move (wecolor));

    JS_SetModuleLoaderFunc (this->m_runtime, nullptr, scriptengine_module_loader, this);
    // setup scene objects and other things
    this->installBuiltins ();
    // add engine to the global
    JS_DefinePropertyValueStr (
	this->m_context, this->m_globalThis, "engine", this->m_engineObject->getInstance (), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_context, this->m_globalThis, "input", this->m_inputObject->getInstance (), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_context, this->m_globalThis, "thisScene", this->m_sceneObject->getInstance (), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_context, this->m_globalThis, "console", this->m_consoleObject->getInstance (), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_context, this->m_globalThis, "shared", JS_NewObject (this->m_context), JS_PROP_ENUMERABLE
    );
}

ScriptEngine::~ScriptEngine () {
    this->m_unregisterMediaUpdateCallback ();
    this->m_unregisterAlbumArtUpdateCallback ();

    for (const auto& module : this->m_scriptModules | std::views::values) {
	JS_FreeValue (this->m_context, module.module);
	JS_FreeValue (this->m_context, module.layer);
	JS_FreeValue (this->m_context, module.object);
    }

    JS_FreeValue (this->m_context, this->m_globalThis);

    this->m_adapters.vec4.reset ();
    this->m_adapters.vec3.reset ();
    this->m_adapters.vec2.reset ();
    this->m_adapters.object.reset ();

    this->m_consoleObject.reset ();
    this->m_engineObject.reset ();
    this->m_inputObject.reset ();
    this->m_sceneObject.reset ();
    this->m_scriptPropertiesObject.reset ();
    this->m_modules.clear ();
    this->m_scriptModules.clear ();

    if (this->m_context) {
	JS_FreeContext (this->m_context);
    }
    if (this->m_runtime) {
	JS_FreeRuntime (this->m_runtime);
    }
}

/// Helper to check for and log JS exceptions
static void logJSException (JSContext* ctx, const char* context) {
    JSValue exc = JS_GetException (ctx);
    if (!JS_IsNull (exc) && !JS_IsUndefined (exc)) {
	const char* str = JS_ToCString (ctx, exc);
	if (str) {
	    sLog.error ("ScriptEngine [", context, "]: ", str);
	    JS_FreeCString (ctx, str);
	}
    }
    JS_FreeValue (ctx, exc);
}

void ScriptEngine::installBuiltins () {
    if (this->m_builtinsInstalled || !this->m_context) {
	return;
    }

    JSValue result = JS_Eval (
	this->m_context, SCENE_SCRIPT_BUILTINS, strlen (SCENE_SCRIPT_BUILTINS), "<scene-script-builtins>",
	JS_EVAL_TYPE_GLOBAL
    );
    if (JS_IsException (result)) {
	logJSException (this->m_context, "installBuiltins");
    }
    JS_FreeValue (this->m_context, result);
    this->m_builtinsInstalled = true;
}

// ---------------------------------------------------------------------------
// Layer-script API (Phase 2)
// ---------------------------------------------------------------------------

void ScriptEngine::ensureLayerRegistry () {
    if (this->m_layerRegistryReady || !this->m_context) {
	return;
    }
    JSContext* ctx = this->m_context;
    JSValue globalObj = JS_GetGlobalObject (ctx);
    JS_SetPropertyStr (ctx, globalObj, "__textLayers", JS_NewObject (ctx));
    JS_FreeValue (ctx, globalObj);
    this->m_layerRegistryReady = true;
}

ScriptLayerHandle ScriptEngine::createLayerScript (
    const std::string& scriptSource, std::map<std::string, UserSettingUniquePtr>& initialScriptProps,
    const std::string& initialText
) {
    if (!this->m_context) {
	sLog.error ("ScriptEngine: No JS context available");
	return kInvalidLayerHandle;
    }

    this->ensureLayerRegistry ();

    JSContext* ctx = this->m_context;
    JSValue globalObj = JS_GetGlobalObject (ctx);

    // Seed initial scriptProperties and text as temporary globals the IIFE reads.
    JSValue seedProps = JS_NewObject (ctx);

    for (auto& [name, dynVal] : initialScriptProps) {
	JS_SetPropertyStr (ctx, seedProps, name.c_str (), this->dynamicToJs (*dynVal->value));
    }

    JS_SetPropertyStr (ctx, globalObj, "__layerSeedProps", seedProps);
    JS_SetPropertyStr (ctx, globalObj, "__layerSeedText", JS_NewString (ctx, initialText.c_str ()));

    const ScriptLayerHandle id = this->m_nextLayerId++;

    // Same stripping logic as evaluate(): WE scripts come as ES6 modules but
    // QuickJS is easier to drive as plain script evaluation.
    std::string body = scriptSource;
    size_t pos;
    while ((pos = body.find ("'use strict';")) != std::string::npos) {
	body.erase (pos, 13);
    }
    while ((pos = body.find ("\"use strict\";")) != std::string::npos) {
	body.erase (pos, 13);
    }
    while ((pos = body.find ("export ")) != std::string::npos) {
	body.erase (pos, 7);
    }

    // The IIFE gives every layer its own closure for top-level vars and
    // functions, so two layers that both define `function update()` or a
    // top-level `var scriptProperties` don't clobber each other. Lifecycle
    // hooks are captured into globalThis.__textLayers[id] so tick/destroy can
    // reach them later. `typeof init === 'function'` is safe even when
    // `init` was never declared — bare-identifier `typeof` never throws.
    std::ostringstream wrapper;
    wrapper
	<< "(function() {\n"
	<< "  var __id = " << id << ";\n"
	<< "  var __props = Object.assign({}, globalThis.__layerSeedProps || {});\n"
	<< "  var thisLayer = { text: String(globalThis.__layerSeedText || '') };\n"
	<< "  var thisScene = {\n"
	<< "    get time()        { var c = globalThis.__sceneCtx; return c ? c.time : 0; },\n"
	<< "    get currentTime() { var c = globalThis.__sceneCtx; return c ? c.time : 0; },\n"
	<< "    get dt()          { var c = globalThis.__sceneCtx; return c ? c.dt   : 0; },\n"
	<< "    get fps()         { var c = globalThis.__sceneCtx; return c ? c.fps  : 60; },\n"
	<< "  };\n"
	// Minimal WE `engine` shim. Real Wallpaper Engine exposes a broad API
	// (media events, audio buffer, user input); we provide just enough for
	// the common built-in text scripts to run without ReferenceError.
	// `frametime` is the per-frame delta in seconds (what InsertFPS reads).
	<< "  var engine = {\n"
	<< "    get frametime() { var c = globalThis.__sceneCtx; return c ? c.dt : 0; },\n"
	<< "    get time()      { var c = globalThis.__sceneCtx; return c ? c.time : 0; },\n"
	<< "  };\n"
	<< "  function createScriptProperties() {\n"
	<< "    var builder = {\n"
	<< "      addSlider:   function(o){ if (!(o.name in __props)) __props[o.name] = o.value; return builder; },\n"
	<< "      addCheckbox: function(o){ if (!(o.name in __props)) __props[o.name] = o.value; return builder; },\n"
	<< "      addCombo:    function(o){ if (!(o.name in __props)) __props[o.name] = o.value; return builder; },\n"
	<< "      addColor:    function(o){ if (!(o.name in __props)) __props[o.name] = o.value; return builder; },\n"
	<< "      addText:     function(o){ if (!(o.name in __props)) __props[o.name] = o.value; return builder; },\n"
	<< "      finish:      function(){ return __props; }\n"
	<< "    };\n"
	<< "    return builder;\n"
	<< "  }\n"
	<< body
	<< "\n"
	// `_tick` wraps the user's `update()` so both WE text conventions work:
	//   A) `export function update() { thisLayer.text = …; }` (mutates in place)
	//   B) `export function update(value) { …; return value; }` (returns new text)
	// We pass the current text in, and if the return value is a string we
	// adopt it as the new `thisLayer.text`. Non-string / undefined return
	// leaves `thisLayer.text` as whatever the function assigned itself.
	<< "  globalThis.__textLayers[__id] = {\n"
	<< "    thisLayer: thisLayer,\n"
	<< "    thisScene: thisScene,\n"
	<< "    _init:    (typeof init    === 'function') ? init    : null,\n"
	<< "    _destroy: (typeof destroy === 'function') ? destroy : null,\n"
	<< "    _tick:    (typeof update  === 'function')\n"
	<< "              ? function() {\n"
	<< "                  var r = update(thisLayer.text);\n"
	<< "                  if (typeof r === 'string') thisLayer.text = r;\n"
	<< "                }\n"
	<< "              : null,\n"
	<< "    _scriptProperties: (typeof scriptProperties !== 'undefined') ? scriptProperties : __props\n"
	<< "  };\n"
	<< "})();\n";

    const std::string evalScript = wrapper.str ();
    JSValue result = JS_Eval (ctx, evalScript.c_str (), evalScript.size (), "<layer-script>", JS_EVAL_TYPE_GLOBAL);

    // Unset seeds so they don't leak into the next createLayerScript call.
    JS_SetPropertyStr (ctx, globalObj, "__layerSeedProps", JS_UNDEFINED);
    JS_SetPropertyStr (ctx, globalObj, "__layerSeedText", JS_UNDEFINED);
    JS_FreeValue (ctx, globalObj);

    if (JS_IsException (result)) {
	logJSException (ctx, "createLayerScript");
	JS_FreeValue (ctx, result);
	return kInvalidLayerHandle;
    }
    JS_FreeValue (ctx, result);

    this->m_layerInitialized[id] = false;
    return id;
}

void ScriptEngine::tickLayer (ScriptLayerHandle handle, double time, double deltaTime, double fps) {
    if (!this->m_context || handle == kInvalidLayerHandle) {
	return;
    }
    JSContext* ctx = this->m_context;
    JSValue globalObj = JS_GetGlobalObject (ctx);

    JSValue sceneCtx = JS_NewObject (ctx);
    JS_SetPropertyStr (ctx, sceneCtx, "time", JS_NewFloat64 (ctx, time));
    JS_SetPropertyStr (ctx, sceneCtx, "dt", JS_NewFloat64 (ctx, deltaTime));
    JS_SetPropertyStr (ctx, sceneCtx, "fps", JS_NewFloat64 (ctx, fps));
    JS_SetPropertyStr (ctx, globalObj, "__sceneCtx", sceneCtx);

    JSValue layers = JS_GetPropertyStr (ctx, globalObj, "__textLayers");
    JSValue layerObj = JS_GetPropertyUint32 (ctx, layers, static_cast<uint32_t> (handle));
    JS_FreeValue (ctx, layers);

    if (JS_IsUndefined (layerObj) || JS_IsNull (layerObj)) {
	JS_FreeValue (ctx, layerObj);
	JS_FreeValue (ctx, globalObj);
	return;
    }

    int& overruns = this->m_textOverruns[handle];
    auto callHook = [&] (const char* prop, const char* tag) {
	JSValue fn = JS_GetPropertyStr (ctx, layerObj, prop);
	if (overruns < 3 && JS_IsFunction (ctx, fn)) {
	    this->allow ();
	    JSValue ret = JS_Call (ctx, fn, layerObj, 0, nullptr);
	    if (JS_IsException (ret)) {
		this->overran (overruns);
		logJSException (ctx, tag);
	    }
	    JS_FreeValue (ctx, ret);
	}
	JS_FreeValue (ctx, fn);
    };

    auto it = this->m_layerInitialized.find (handle);
    if (it != this->m_layerInitialized.end () && !it->second) {
	callHook ("_init", "layer.init");
	it->second = true;
    }
    callHook ("_tick", "layer.update");

    JS_FreeValue (ctx, layerObj);
    JS_FreeValue (ctx, globalObj);
}

std::string ScriptEngine::layerText (ScriptLayerHandle handle) {
    if (!this->m_context || handle == kInvalidLayerHandle) {
	return {};
    }
    JSContext* ctx = this->m_context;
    JSValue globalObj = JS_GetGlobalObject (ctx);
    JSValue layers = JS_GetPropertyStr (ctx, globalObj, "__textLayers");
    JSValue layerObj = JS_GetPropertyUint32 (ctx, layers, static_cast<uint32_t> (handle));

    std::string result;
    if (!JS_IsUndefined (layerObj) && !JS_IsNull (layerObj)) {
	JSValue thisLayer = JS_GetPropertyStr (ctx, layerObj, "thisLayer");
	JSValue textVal = JS_GetPropertyStr (ctx, thisLayer, "text");
	if (!JS_IsUndefined (textVal) && !JS_IsNull (textVal)) {
	    const char* cstr = JS_ToCString (ctx, textVal);
	    if (cstr) {
		result.assign (cstr);
		JS_FreeCString (ctx, cstr);
	    }
	}
	JS_FreeValue (ctx, textVal);
	JS_FreeValue (ctx, thisLayer);
    }

    JS_FreeValue (ctx, layerObj);
    JS_FreeValue (ctx, layers);
    JS_FreeValue (ctx, globalObj);
    return result;
}

void ScriptEngine::destroyLayer (ScriptLayerHandle handle) {
    if (!this->m_context || handle == kInvalidLayerHandle) {
	return;
    }
    JSContext* ctx = this->m_context;
    JSValue globalObj = JS_GetGlobalObject (ctx);
    JSValue layers = JS_GetPropertyStr (ctx, globalObj, "__textLayers");
    JSValue layerObj = JS_GetPropertyUint32 (ctx, layers, static_cast<uint32_t> (handle));

    if (!JS_IsUndefined (layerObj) && !JS_IsNull (layerObj)) {
	JSValue fn = JS_GetPropertyStr (ctx, layerObj, "_destroy");
	if (JS_IsFunction (ctx, fn)) {
	    this->allow ();
	    JSValue ret = JS_Call (ctx, fn, layerObj, 0, nullptr);
	    if (JS_IsException (ret)) {
		logJSException (ctx, "layer.destroy");
	    }
	    JS_FreeValue (ctx, ret);
	}
	JS_FreeValue (ctx, fn);
    }
    JS_FreeValue (ctx, layerObj);
    JS_FreeValue (ctx, layers);
    JS_FreeValue (ctx, globalObj);

    // Remove the entry from globalThis.__textLayers so GC can reclaim its closures.
    const std::string delScript = "delete globalThis.__textLayers[" + std::to_string (handle) + "];";
    JSValue delResult = JS_Eval (ctx, delScript.c_str (), delScript.size (), "<layer-destroy>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException (delResult)) {
	logJSException (ctx, "layer.destroy.delete");
    }
    JS_FreeValue (ctx, delResult);

    this->m_layerInitialized.erase (handle);
}

void ScriptEngine::allow (std::chrono::milliseconds least) {
    const auto now = std::chrono::steady_clock::now ();
    this->m_deadline = std::max (now + least, std::min (now + std::chrono::milliseconds (200), this->m_frameEnd));
}

bool ScriptEngine::dropped (const std::string& key) const {
    if (key.empty ()) {
	return false;
    }

    const auto it = this->m_scriptModules.find (key);
    return it == this->m_scriptModules.end () || it->second.overruns >= 3;
}

void ScriptEngine::charge (const std::string& key) {
    if (const auto it = this->m_scriptModules.find (key); it != this->m_scriptModules.end ()) {
	it->second.overruns++;
    }
}

bool ScriptEngine::frameOver () const {
    return std::chrono::steady_clock::now () - this->m_frameEnd >= std::chrono::milliseconds (200);
}

// a wallpaper may ask every frame, or for a new name every time: say little
void ScriptEngine::reportMissingLayer (const std::string& name, bool inScene) {
    if (this->m_missingLayers.size () >= 16) {
	return;
    }

    size_t cut = std::min<size_t> (name.size (), 100);
    while (cut > 0 && cut < name.size () && (static_cast<unsigned char> (name[cut]) & 0xC0) == 0x80) {
	cut--; // not inside a UTF-8 character
    }
    std::string shown = name.substr (0, cut);
    std::ranges::replace_if (shown, [] (unsigned char c) { return c < ' '; }, ' ');

    if (this->m_missingLayers.insert (shown).second) {
	if (inScene) { // a sound, or one not built yet when a module body asks
	    sLog.error ("ScriptEngine: getLayer cannot give scripts the layer '", shown, "' (yet)");
	} else {
	    sLog.error ("ScriptEngine: getLayer found no layer named '", shown, "'");
	}
    }
}

void ScriptEngine::enter (const std::string& key) {
    if (const auto it = this->m_scriptModules.find (key); it != this->m_scriptModules.end ()) {
	this->enter (it->second);
    }
}

void ScriptEngine::enter (LoadedModule& module) {
    JSContext* ctx = this->m_context;
    this->m_runningModule = &module;

    if (module.effectVisible) {
	JS_SetPropertyStr (ctx, module.object, "visible", JS_NewBool (ctx, module.value->getBool ()));
    }

    JS_SetPropertyStr (ctx, this->m_globalThis, "thisLayer", JS_DupValue (ctx, module.layer));
    JS_SetPropertyStr (ctx, this->m_globalThis, "thisObject", JS_DupValue (ctx, module.object));
}

void ScriptEngine::leave () {
    if (this->m_runningModule == nullptr || !this->m_runningModule->effectVisible) {
	return;
    }

    JSContext* ctx = this->m_context;
    const JSValue visible = JS_GetPropertyStr (ctx, this->m_runningModule->object, "visible");
    const bool wanted = JS_ToBool (ctx, visible) > 0;
    JS_FreeValue (ctx, visible);

    if (wanted != this->m_runningModule->value->getBool ()) {
	this->m_runningModule->value->update (wanted, DynamicValue::UpdateSource::Script);
    }
}

bool ScriptEngine::overran (int& overruns) const {
    if (std::chrono::steady_clock::now () > this->m_deadline) {
	overruns++;
    }

    return overruns >= 3;
}

void ScriptEngine::report (LoadedModule& module) {
    const JSValue exception = JS_GetException (this->m_context);

    if (!module.reported) {
	const char* text = JS_ToCString (this->m_context, exception);
	sLog.error ("ScriptEngine [property script]: ", text == nullptr ? "unknown error" : text);
	JS_FreeCString (this->m_context, text);
	module.reported = true; // one line per script, not one per frame
    }

    JS_FreeValue (this->m_context, exception);
    this->overran (module.overruns);
}

// Altpaper Engine: calls update(value) or init(value) and applies what it returns.
void ScriptEngine::run (LoadedModule& module, const char* hook) {
    JSContext* ctx = this->m_context;
    const JSValue function = JS_GetPropertyStr (ctx, module.module, hook);

    if (module.overruns >= 3 || !JS_IsFunction (ctx, function)) {
	JS_FreeValue (ctx, function);
	return;
    }

    this->enter (module);

    // vectors are handed over as copies, so writing to one changes nothing
    // until the script returns it
    DynamicValue input (*module.value);
    JSValue arg;

    switch (input.getType ()) {
	case DynamicValue::Vec2:
	    input.update (input.getVec2 () * module.degrees, DynamicValue::UpdateSource::Script);
	    arg = this->m_adapters.vec2->instantiate (input, true);
	    break;
	case DynamicValue::Vec3:
	    input.update (input.getVec3 () * module.degrees, DynamicValue::UpdateSource::Script);
	    arg = this->m_adapters.vec3->instantiate (input, true);
	    break;
	case DynamicValue::Vec4: { // colours: scripts know them as Vec3, alpha stays
	    DynamicValue colour (input.getVec3 ());
	    arg = this->m_adapters.vec3->instantiate (colour, true);
	    break;
	}
	case DynamicValue::Float:
	    arg = JS_NewFloat64 (ctx, input.getFloat () * module.degrees);
	    break;
	default:
	    arg = this->dynamicToJs (input);
	    break;
    }

    this->allow ();
    const JSValue result = JS_Call (ctx, function, module.module, 1, &arg);
    // Altpaper Engine: false when the frame's budget was spent before this script ran
    const bool inTime = std::chrono::steady_clock::now () <= this->m_deadline;
    this->leave ();

    if (JS_IsException (result)) {
	this->report (module);
    } else {
	applyScriptResult (ctx, result, *module.value, module.degrees);
	for (DynamicValue* mirror : module.mirrors) {
	    applyScriptResult (ctx, result, *mirror, module.degrees);
	}
	if (inTime) {
	    this->overran (module.overruns); // Altpaper Engine: a result's getters run script code too
	}
    }

    JS_FreeValue (ctx, result);
    JS_FreeValue (ctx, arg);
    JS_FreeValue (ctx, function);
}

void ScriptEngine::queueScript (
    const std::string& key, DynamicValue& currentValue, ScriptableObject& object, bool effectVisible
) {
    const auto source = currentValue.getScriptSource ();

    if (!source.has_value ()) {
	return;
    }

    if (const auto it = this->m_scriptModules.find (key); it != this->m_scriptModules.end ()) {
	// a layer keeps its own copy of what its base class registered first
	if (it->second.value != &currentValue && std::ranges::find (it->second.mirrors, &currentValue) == it->second.mirrors.end ()) {
	    it->second.mirrors.push_back (it->second.value);
	    it->second.value = &currentValue;
	}
	return;
    }

    JSContext* ctx = this->m_context;
    // Altpaper Engine: set here, not in the constructor: the scene has no size yet there
    if (this->m_scriptModules.empty ()) {
	const std::string size = std::to_string (this->m_scene.getWidth ()) + ", " + std::to_string (this->m_scene.getHeight ());
	const std::string setup = "engine.isScreensaver = () => false;"
				  "engine.canvasSize = new Vec2(" + size + ");"
				  "engine.screenResolution = new Vec2(" + size + ");";
	JS_FreeValue (ctx, JS_Eval (ctx, setup.c_str (), setup.size (), "<scene-size>", JS_EVAL_TYPE_GLOBAL));
    }

    // Altpaper Engine: evaluating a module yields a promise, not its exports, so
    // compile first and take the namespace of the module itself.
    const JSValue compiled = JS_Eval (
	ctx, source->c_str (), source->size (), key.c_str (), JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY
    );
    LoadedModule module {
	.value = &currentValue,
	.degrees = key.starts_with ("angles_") ? 180.0f / glm::pi<float> () : 1.0f,
    };

    if (JS_IsException (compiled)) {
	this->report (module);
	return;
    }

    auto* definition = static_cast<JSModuleDef*> (JS_VALUE_GET_PTR (compiled));
    module.layer = this->m_adapters.object->instantiate (object);
    module.object = effectVisible ? JS_NewObject (ctx) : JS_DupValue (ctx, module.layer);
    module.effectVisible = effectVisible;
    module.key = key;
    auto& loaded = this->m_scriptModules.emplace (key, std::move (module)).first->second;

    // createScriptProperties() reads the running module while the body runs
    this->enter (key);
    this->allow ();
    const JSValue promise = JS_EvalFunction (ctx, compiled); // consumes compiled

    JSContext* job = nullptr;
    while (JS_ExecutePendingJob (this->m_runtime, &job) > 0) { }

    if (JS_IsException (promise) || JS_PromiseState (ctx, promise) == JS_PROMISE_REJECTED) {
	if (!JS_IsException (promise)) {
	    JS_Throw (ctx, JS_PromiseResult (ctx, promise));
	}
	this->report (loaded);
	JS_FreeValue (ctx, promise);
	JS_FreeValue (ctx, loaded.layer);
	JS_FreeValue (ctx, loaded.object);
	this->m_runningModule = nullptr;
	this->m_scriptModules.erase (key);
	return;
    }

    this->leave (); // the body may have written thisObject
    JS_FreeValue (ctx, promise);
    loaded.module = JS_GetModuleNamespace (ctx, definition);
}

void ScriptEngine::tick () {
    // Altpaper Engine: past this, every call is interrupted and counts as an overrun, so
    // a thousand runaway timers or scripts are dropped within three frames
    this->m_frameEnd = std::chrono::steady_clock::now () + std::chrono::milliseconds (200);
    // run intervals
    this->m_engineObject->tick ();

    // run any pending notifications

    // every init() before the first update(), once all layers exist
    for (auto& module : this->m_scriptModules | std::views::values) {
	if (!module.started) {
	    module.started = true;
	    this->run (module, "init");
	}
    }

    // with or without a player, scripts hear the current state once: a wallpaper
    // hides its player parts on "stopped, no artwork"
    if (!this->m_mediaSent) {
	this->m_mediaSent = true;
	this->notifyMediaUpdate (this->m_mediaSource.getMediaInfo ());
    }

    for (auto& module : this->m_scriptModules | std::views::values) {
	this->run (module, "update");
    }

    this->m_frameEnd = std::chrono::steady_clock::time_point::max ();
}

void ScriptEngine::notifyMediaUpdate (const Media::MediaSource::MediaInfo& media) {
    JSContext* ctx = this->m_context;

    DynamicValue primaryColorValue (glm::vec3 (0.12f, 0.12f, 0.12f));
    DynamicValue secondaryColorValue (glm::vec3 (0.0f, 0.0f, 0.0f));
    DynamicValue tertiaryColorValue (glm::vec3 (0.25f, 0.25f, 0.25f));
    DynamicValue highContrastColorValue (glm::vec3 (1.0f, 1.0f, 1.0f));

    // TODO: PROCESS THESE COLORS INSTEAD OF HARDCODING THEM
    JSValue primaryColor = this->m_adapters.vec3->instantiate (primaryColorValue, true);
    JSValue secondaryColor = this->m_adapters.vec3->instantiate (secondaryColorValue, true);
    JSValue tertiaryColor = this->m_adapters.vec3->instantiate (tertiaryColorValue, true);
    JSValue highContrastColor = this->m_adapters.vec3->instantiate (highContrastColorValue, true);

    JSValue propertiesEvent = JS_NewObject (ctx);

    // set properties
    JS_SetPropertyStr (ctx, propertiesEvent, "title", JS_NewString (ctx, media.title.c_str ()));
    JS_SetPropertyStr (ctx, propertiesEvent, "artist", JS_NewString (ctx, media.artist.c_str ()));
    JS_SetPropertyStr (ctx, propertiesEvent, "albumTitle", JS_NewString (ctx, media.album.c_str ()));

    JSValue playbackEvent = JS_NewObject (ctx);

    JS_SetPropertyStr (ctx, playbackEvent, "state", JS_NewInt32 (ctx, media.playbackState));

    JSValue mediaTimelineEvent = JS_NewObject (ctx);

    JS_SetPropertyStr (ctx, mediaTimelineEvent, "position", JS_NewFloat64 (ctx, media.position));
    JS_SetPropertyStr (ctx, mediaTimelineEvent, "duration", JS_NewFloat64 (ctx, media.duration));

    JSValue mediaThumbnailEvent = JS_NewObject (ctx);

    JS_SetPropertyStr (ctx, mediaThumbnailEvent, "hasThumbnail", JS_NewBool (ctx, media.url.has_value ()));
    JS_SetPropertyStr (ctx, mediaThumbnailEvent, "primaryColor", primaryColor);
    JS_SetPropertyStr (ctx, mediaThumbnailEvent, "secondaryColor", secondaryColor);
    JS_SetPropertyStr (ctx, mediaThumbnailEvent, "tertiaryColor", tertiaryColor);
    JS_SetPropertyStr (ctx, mediaThumbnailEvent, "highContrastColor", highContrastColor);

    JSValue propertiesArgs[] = { propertiesEvent };
    JSValue playbackArgs[] = { playbackEvent };
    JSValue mediaTimelineArgs[] = { mediaTimelineEvent };
    JSValue mediaThumbnailArgs[] = { mediaThumbnailEvent };

    const std::pair<const char*, JSValue*> hooks[] = {
	{ "mediaPropertiesChanged", propertiesArgs },
	{ "mediaPlaybackChanged", playbackArgs },
	{ "mediaTimelineChanged", mediaTimelineArgs },
	{ "mediaThumbnailChanged", mediaThumbnailArgs },
    };

    for (auto& module : this->m_scriptModules | std::views::values) {
	for (const auto& [hook, args] : hooks) {
	    const JSValue function = JS_GetPropertyStr (ctx, module.module, hook);

	    if (module.overruns < 3 && JS_IsFunction (ctx, function)) {
		this->enter (module);
		this->allow ();
		const JSValue result = JS_Call (ctx, function, module.module, 1, args);
		this->leave ();
		if (JS_IsException (result)) {
		    this->report (module);
		}
		JS_FreeValue (ctx, result);
	    }

	    JS_FreeValue (ctx, function);
	}
    }

    // free all created objects as we don't keep a ref to them anymore
    JS_FreeValue (ctx, propertiesEvent);
    JS_FreeValue (ctx, playbackEvent);
    JS_FreeValue (ctx, mediaTimelineEvent);
    JS_FreeValue (ctx, mediaThumbnailEvent);
}