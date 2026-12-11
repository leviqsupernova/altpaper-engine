#include <SDL.h>

#include "CSound.h"

#include "WallpaperEngine/FileSystem/Container.h"
#include "WallpaperEngine/Logging/Log.h"

using namespace WallpaperEngine::Render::Objects;

CSound::CSound (Wallpapers::CScene& scene, const Sound& sound) : CObject (scene, sound), m_sound (sound) {
    if (this->getContext ().getApp ().getContext ().settings.audio.enabled) {
	this->load ();
    }
}

CSound::~CSound () {
    // free all the sound buffers and streams
    for (const auto& stream : this->m_audioStreams) {
	this->getScene ().getAudioContext ().removeStream (stream.first);
	delete stream.second;
    }

    this->m_audioStreams.clear ();
}

void CSound::load () {
    for (const auto& cur : this->m_sound.sounds) {
	// Altpaper Engine: one bad file used to throw out of the constructor, so the files
	// before it were never removed and their threads ran on during exit
	try {
	    auto stream
		= new Audio::AudioStream (this->getScene ().getAudioContext (), this->getAssetLocator ().read (cur));

	    stream->setRepeat (this->m_sound.playbackmode.has_value () && this->m_sound.playbackmode == "loop");

	    // add the stream to the context so it can be played
	    this->m_audioStreams.insert_or_assign (this->getScene ().getAudioContext ().addStream (stream), stream);
	} catch (const std::exception& e) {
	    sLog.error ("Altpaper Engine: skipping sound ", cur, ": ", e.what ());
	}
    }
}

void CSound::render () { }
