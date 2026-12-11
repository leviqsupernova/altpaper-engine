#include <vector>
#include "EngineObject.h"
#include "ScriptEngine.h"
#include "WallpaperEngine/Logging/Log.h"
#include "WallpaperEngine/Render/Wallpapers/CScene.h"
#include "WallpaperEngine/Audio/AudioContext.h"
#include "WallpaperEngine/Audio/Drivers/Recorders/PlaybackRecorder.h"

#include <ranges>

using namespace WallpaperEngine::Scripting;

extern float g_Time;
extern float g_TimeLast;
extern float g_Daytime;

static uint32_t EngineInstanceId = 0;
std::map<uint32_t, EngineObject&> engineInstances;

JSValue engine_set_value (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return JS_EXCEPTION; }

JSValue engine_open_user_shortcut (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return JS_UNDEFINED;
}

JSValue engine_get_frametime (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return JS_NewFloat64 (ctx, g_Time - g_TimeLast);
}

JSValue engine_get_runtime (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return JS_NewFloat64 (ctx, g_Time);
}

JSValue engine_get_daytime (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    return JS_NewFloat64 (ctx, g_Daytime);
}

// Altpaper Engine: engine.registerAudioBuffers.  The returned object is a live view:
// each read of left, right or average copies the spectrum of this frame.  The
// recorder mixes both channels, so all three carry the same values.
static JSValue engine_audio_buffer_get (
    JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data
) {
    const auto it = engineInstances.find (magic);
    int resolution = 16;
    JS_ToInt32 (ctx, &resolution, func_data[0]);
    JSValue array = JS_NewArray (ctx);
    if (it == engineInstances.end ()) {
	return array;
    }
    const auto& recorder = it->second.getScene ().getAudioContext ().getRecorder ();
    const float* values = resolution >= 64 ? recorder.audio64 : resolution >= 32 ? recorder.audio32 : recorder.audio16;
    const int count = resolution >= 64 ? 64 : resolution >= 32 ? 32 : 16;
    for (int i = 0; i < count; ++i) {
	JS_SetPropertyUint32 (ctx, array, i, JS_NewFloat64 (ctx, values[i]));
    }
    return array;
}

static JSValue engine_register_audio_buffers (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic) {
    int resolution = 16;
    if (argc >= 1) {
	JS_ToInt32 (ctx, &resolution, argv[0]);
    }
    resolution = resolution >= 64 ? 64 : resolution >= 32 ? 32 : 16;
    JSValue buffers = JS_NewObject (ctx);
    JSValue data[] = { JS_NewInt32 (ctx, resolution) };
    for (const char* name : { "left", "right", "average" }) {
	const JSAtom atom = JS_NewAtom (ctx, name);
	JS_DefinePropertyGetSet (
	    ctx, buffers, atom, JS_NewCFunctionData (ctx, engine_audio_buffer_get, 0, magic, 1, data), JS_UNDEFINED,
	    JS_PROP_ENUMERABLE
	);
	JS_FreeAtom (ctx, atom);
    }
    JS_DefinePropertyValueStr (ctx, buffers, "resolution", JS_NewInt32 (ctx, resolution), JS_PROP_ENUMERABLE);
    return buffers;
}

JSValue engine_stop_interval (
    JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data
) {
    const auto it = engineInstances.find (magic);

    if (it == engineInstances.end ()) {
	return JS_EXCEPTION;
    }

    int id = 0;

    JS_ToInt32 (ctx, &id, func_data[0]);

    it->second.clearInterval (id);

    return JS_UNDEFINED;
}

JSValue engine_stop_timeout (
    JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic, JSValueConst* func_data
) {
    const auto it = engineInstances.find (magic);

    if (it == engineInstances.end ()) {
	return JS_EXCEPTION;
    }

    int id = 0;

    JS_ToInt32 (ctx, &id, func_data[0]);

    it->second.clearTimeout (id);

    return JS_UNDEFINED;
}

JSValue engine_set_interval (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic) {
    if (argc < 1) {
	return JS_EXCEPTION;
    }

    int delay = 0;

    if (argc > 1) {
	JS_ToInt32 (ctx, &delay, argv[1]);
    }

    JSValue function = argv[0];

    if (!JS_IsFunction (ctx, function)) {
	return JS_EXCEPTION;
    }

    const auto it = engineInstances.find (magic);

    if (it == engineInstances.end ()) {
	return JS_EXCEPTION;
    }

    // Altpaper Engine: timers that each start another would double every frame
    if (it->second.timerCount () >= 1000) {
	return JS_ThrowRangeError (ctx, "more than 1000 timers");
    }

    int id = it->second.reserveNextIntervalId (function, delay);

    JSValue args[] = { JS_NewInt32 (ctx, id) };

    return JS_NewCFunctionData (ctx, engine_stop_interval, 2, magic, 1, args);
}

JSValue engine_set_timeout (JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic) {
    if (argc < 1) {
	return JS_EXCEPTION;
    }

    int delay = 0;

    if (argc > 1) {
	JS_ToInt32 (ctx, &delay, argv[1]);
    }

    JSValue function = argv[0];

    if (!JS_IsFunction (ctx, function)) {
	return JS_EXCEPTION;
    }

    const auto it = engineInstances.find (magic);

    if (it == engineInstances.end ()) {
	return JS_EXCEPTION;
    }

    // Altpaper Engine: timers that each start another would double every frame
    if (it->second.timerCount () >= 1000) {
	return JS_ThrowRangeError (ctx, "more than 1000 timers");
    }

    int id = it->second.reserveNextTimeoutId (function, delay);

    JSValue args[] = { JS_NewInt32 (ctx, id) };

    return JS_NewCFunctionData (ctx, engine_stop_timeout, 2, magic, 1, args);
}

EngineObject::EngineObject (ScriptEngine& engine, Render::Wallpapers::CScene& scene) :
    m_scene (scene), m_engine (engine), m_instanceId (++EngineInstanceId), m_classId (0) {
    this->m_definition = { .class_name = "IEngine" };
    JS_NewClassID (this->m_engine.getRuntime (), &this->m_classId);
    JS_NewClass (this->m_engine.getRuntime (), this->m_classId, &this->m_definition);
    this->m_instance = JS_NewObjectClass (this->m_engine.getContext (), this->m_classId);

    JS_DupValue (this->m_engine.getContext (), this->m_instance);

    // set properties
    JS_SetOpaque (this->m_instance, this);
    JS_DefinePropertyGetSet (
	this->m_engine.getContext (), this->m_instance, JS_NewAtom (this->m_engine.getContext (), "frametime"),
	JS_NewCFunction (this->m_engine.getContext (), engine_get_frametime, "get", 0),
	JS_NewCFunction (this->m_engine.getContext (), engine_set_value, "set", 1), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyGetSet (
	this->m_engine.getContext (), this->m_instance, JS_NewAtom (this->m_engine.getContext (), "runtime"),
	JS_NewCFunction (this->m_engine.getContext (), engine_get_runtime, "get", 0),
	JS_NewCFunction (this->m_engine.getContext (), engine_set_value, "set", 1), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyGetSet (
	this->m_engine.getContext (), this->m_instance, JS_NewAtom (this->m_engine.getContext (), "timeOfDay"),
	JS_NewCFunction (this->m_engine.getContext (), engine_get_daytime, "get", 0),
	JS_NewCFunction (this->m_engine.getContext (), engine_set_value, "set", 1), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_engine.getContext (), this->m_instance, "AUDIO_RESOLUTION_16",
	JS_NewInt32 (this->m_engine.getContext (), 16), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_engine.getContext (), this->m_instance, "AUDIO_RESOLUTION_32",
	JS_NewInt32 (this->m_engine.getContext (), 32), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_engine.getContext (), this->m_instance, "AUDIO_RESOLUTION_64",
	JS_NewInt32 (this->m_engine.getContext (), 64), JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_engine.getContext (), this->m_instance, "setInterval",
	JS_NewCFunctionMagic (
	    this->m_engine.getContext (), engine_set_interval, "setInterval", 2, JS_CFUNC_generic_magic, this->m_instanceId
	),
	JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_engine.getContext (), this->m_instance, "setTimeout",
	JS_NewCFunctionMagic (
	    this->m_engine.getContext (), engine_set_timeout, "setTimeout", 2, JS_CFUNC_generic_magic, this->m_instanceId
	),
	JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_engine.getContext (), this->m_instance, "registerAudioBuffers",
	JS_NewCFunctionMagic (
	    this->m_engine.getContext (), engine_register_audio_buffers, "registerAudioBuffers", 1,
	    JS_CFUNC_generic_magic, this->m_instanceId
	),
	JS_PROP_ENUMERABLE
    );
    JS_DefinePropertyValueStr (
	this->m_engine.getContext (), this->m_instance, "openUserShortcut",
	JS_NewCFunction (this->m_engine.getContext (), engine_open_user_shortcut, "openUserShortcut", 0),
	JS_PROP_ENUMERABLE
    );
    // TODO: ADD THE REST OF THE DEFINITION!

    // Altpaper Engine: the timer functions find this object here; without it they all failed
    engineInstances.emplace (this->m_instanceId, *this);
}

EngineObject::~EngineObject () {
    // clear all the timeouts and intervals
    for (const auto& [id, timeout] : this->m_timeouts) {
	JS_FreeValue (this->m_engine.getContext (), timeout.callback);
    }
    for (const auto& [id, interval] : this->m_intervals) {
	JS_FreeValue (this->m_engine.getContext (), interval.callback);
    }

    engineInstances.erase (this->m_instanceId);
    this->m_intervals.clear ();
    this->m_timeouts.clear ();

    JS_FreeValue (this->m_engine.getContext (), this->m_instance);
}

uint32_t EngineObject::reserveNextTimeoutId (JSValue function, uint64_t duration) {
    const auto id = ++this->m_nextTimeoutId;

    this->m_timeouts[id] = Timeout { .callback = JS_DupValue (this->m_engine.getContext (), function),
				     .duration = std::chrono::milliseconds (duration),
				     .next = std::chrono::steady_clock::now () + std::chrono::milliseconds (duration) };

    if (const auto* running = this->m_engine.getRunningModule (); running != nullptr) {
	this->m_timeouts[id].module = running->key;
    }

    return id;
}

uint32_t EngineObject::reserveNextIntervalId (JSValue function, uint64_t duration) {
    const auto id = ++this->m_nextIntervalId;

    this->m_intervals[id]
	= Timeout { .callback = JS_DupValue (this->m_engine.getContext (), function),
		    .duration = std::chrono::milliseconds (duration),
		    .next = std::chrono::steady_clock::now () + std::chrono::milliseconds (duration) };

    if (const auto* running = this->m_engine.getRunningModule (); running != nullptr) {
	this->m_intervals[id].module = running->key;
    }

    return id;
}

void EngineObject::clearInterval (uint32_t id) {
    const auto it = this->m_intervals.find (id);

    if (it == this->m_intervals.end ()) {
	return;
    }

    JS_FreeValue (this->getEngine ().getContext (), it->second.callback);

    this->m_intervals.erase (id);
}

void EngineObject::clearTimeout (uint32_t id) {
    const auto it = this->m_timeouts.find (id);

    if (it == this->m_timeouts.end ()) {
	return;
    }

    JS_FreeValue (this->getEngine ().getContext (), it->second.callback);

    this->m_timeouts.erase (id);
}

// Altpaper Engine: a callback may set or clear timers, its own included, so walk a list
// of ids and hold a reference to whatever is being called.
void EngineObject::tick () {
    const auto now = std::chrono::steady_clock::now ();
    JSContext* ctx = this->m_engine.getContext ();

    // each callback has its own budget; true when it used it up
    const auto call = [this, ctx] (JSValue callback, const std::string module) {
	this->m_engine.enter (module);
	// its overrun is charged to its script, so one left without time by others
	// still gets a moment: only a runaway one needs more
	this->m_engine.allow (std::chrono::milliseconds (module.empty () ? 0 : 5));
	const JSValue result = JS_Call (ctx, callback, JS_NULL, 0, nullptr);
	this->m_engine.leave ();
	const bool failed = JS_IsException (result);
	if (failed) {
	    JS_FreeValue (ctx, JS_GetException (ctx));
	}
	JS_FreeValue (ctx, result);
	JS_FreeValue (ctx, callback);
	int overruns = 0;
	if (failed) {
	    this->m_engine.overran (overruns);
	}
	if (overruns > 0) {
	    this->m_engine.charge (module); // else a new timer each frame is never given up on
	}
	return overruns > 0;
    };
    // a dropped script's timers go at once: they count toward the limit
    const auto due = [this, now] (const std::map<uint32_t, Timeout>& timers) {
	std::vector<uint32_t> ids;
	for (const auto& [id, timer] : timers) {
	    if (timer.next <= now || this->m_engine.dropped (timer.module)) {
		ids.push_back (id);
	    }
	}
	return ids;
    };

    for (const auto id : due (this->m_intervals)) {
	if (this->m_engine.frameOver ()) {
	    break; // the 5 ms each adds up: the rest stay due
	}
	if (const auto it = this->m_intervals.find (id); it != this->m_intervals.end ()) {
	    if (this->m_engine.dropped (it->second.module)) {
		this->clearInterval (id);
		continue;
	    }
	    it->second.next = now + it->second.duration;
	    if (call (JS_DupValue (ctx, it->second.callback), it->second.module)) {
		// found again: the callback may have cleared it
		const auto late = this->m_intervals.find (id);
		if (late != this->m_intervals.end () && ++late->second.overruns >= 3) {
		    this->clearInterval (id);
		}
	    }
	}
    }

    for (const auto id : due (this->m_timeouts)) {
	if (this->m_engine.frameOver ()) {
	    break;
	}
	if (const auto it = this->m_timeouts.find (id); it != this->m_timeouts.end ()) {
	    const JSValue callback = it->second.callback; // the entry's own reference
	    const std::string module = it->second.module;
	    this->m_timeouts.erase (it);
	    if (this->m_engine.dropped (module)) {
		JS_FreeValue (ctx, callback);
		continue;
	    }
	    call (callback, module);
	}
    }
}
