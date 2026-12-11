// anis-paper-scene-engine — offscreen Wallpaper Engine scene renderer child.
//
// Renders a "scene" wallpaper offscreen using the vendored
// almamu/linux-wallpaperengine engine (hidden GLFW X11 window, never mapped).
// Frames are streamed to the AnisPaper daemon through a binary shared-memory
// transport (triple-buffered RGBA8888, latest-frame-wins); the JSON-lines
// channel carries only small control/notification messages.  A JPEG/base64
// fallback remains available for debugging (ANISPAPER_SCENE_JPEG=1) or when
// the transport cannot be created.  Plasma only displays the resulting
// frames; all engine complexity (shaders, particles, GL) stays inside this
// isolated process.

#include "WallpaperEngine/Input/MouseInput.h"
#include "WallpaperEngine/Application/ApplicationContext.h"
#include "WallpaperEngine/Application/WallpaperApplication.h"
#include "WallpaperEngine/Logging/Log.h"
#include "WallpaperEngine/Render/CWallpaper.h"
#include "WallpaperEngine/Render/RenderContext.h"
#include "WallpaperEngine/Render/WallpaperState.h"

#include <GL/glew.h>

extern float g_TimeScale;  // the scene clock's speed, in WallpaperApplication.cpp

#include "../common/picture_size.h"
#include "dmabuf_export.h"

#include <jpeglib.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace WallpaperEngine::Application;
using namespace WallpaperEngine::Render;

// ANISPAPER_SCENE_PROFILE=1 enables per-stage frame profiling.  Samples are
// collected in small ring vectors and reported to stderr every kProfileWindow
// frames with average + P95 so hot-path costs can be measured without
// polluting the JSON control channel.
constexpr int kProfileWindow = 120;

struct StageProfiler {
    using Clock = ::std::chrono::steady_clock;

    bool enabled = ::getenv ("ANISPAPER_SCENE_PROFILE") != nullptr;
    Clock::time_point callbackStart;
    Clock::time_point prevCallback;
    bool havePrev = false;
    ::std::vector<double> periodMs, submitMs, waitMs, copyMs, jpegMs, b64Ms, ipcWriteMs, callbackMs;
    uint64_t captureSubmitted = 0;
    uint64_t readbackMisses = 0;
    uint64_t publishedShm = 0;
    uint64_t publishedFallback = 0;
    uint64_t publishedDmabuf = 0;

    void count (uint64_t& counter) {
        if (enabled) ++counter;
    }

    static double ms (Clock::time_point a, Clock::time_point b) {
        return ::std::chrono::duration<double, ::std::milli> (b - a).count ();
    }
    void begin (Clock::time_point now) {
        if (!enabled) return;
        callbackStart = now;
        if (havePrev) {
            periodMs.push_back (ms (prevCallback, now));
        }
        prevCallback = now;
        havePrev = true;
    }
    void sample (::std::vector<double>& bucket, Clock::time_point a, Clock::time_point b) {
        if (enabled) bucket.push_back (ms (a, b));
    }
    void end (Clock::time_point now) {
        if (!enabled) return;
        callbackMs.push_back (ms (callbackStart, now));
        if (callbackMs.size () >= kProfileWindow) {
            report ();
        }
    }
    static void stats (const ::std::vector<double>& v, double& avg, double& p95, double& maxv) {
        if (v.empty ()) { avg = p95 = maxv = 0.0; return; }
        ::std::vector<double> sorted = v;
        ::std::sort (sorted.begin (), sorted.end ());
        double sum = 0.0;
        for (double d : sorted) sum += d;
        avg = sum / static_cast<double> (sorted.size ());
        p95 = sorted [static_cast<size_t> ((sorted.size () - 1) * 95 / 100)];
        maxv = sorted.back ();
    }
    void report () {
        auto print = [] (const char* name, const ::std::vector<double>& v) {
            double avg, p95, maxv;
            stats (v, avg, p95, maxv);
            ::fprintf (stderr, "  %-14s avg=%6.2f ms  p95=%6.2f ms  max=%6.2f ms  n=%zu\n",
                       name, avg, p95, maxv, v.size ());
        };
        ::fprintf (stderr, "[scene-profile] window of %zu callbacks:\n", callbackMs.size ());
        ::fprintf (stderr,
                   "  frames capture_submitted=%llu readback_misses=%llu published_shm=%llu published_fallback=%llu published_dmabuf=%llu\n",
                   static_cast<unsigned long long> (captureSubmitted),
                   static_cast<unsigned long long> (readbackMisses),
                   static_cast<unsigned long long> (publishedShm),
                   static_cast<unsigned long long> (publishedFallback),
                   static_cast<unsigned long long> (publishedDmabuf));
        print ("period", periodMs);
        print ("submit", submitMs);
        print ("wait", waitMs);
        print ("map+copy", copyMs);
        if (!jpegMs.empty ()) print ("jpeg", jpegMs);
        if (!b64Ms.empty ()) print ("base64", b64Ms);
        print ("ipc-write", ipcWriteMs);
        print ("callback", callbackMs);
        ::fflush (stderr);
        periodMs.clear (); submitMs.clear (); waitMs.clear (); copyMs.clear ();
        jpegMs.clear (); b64Ms.clear (); ipcWriteMs.clear (); callbackMs.clear ();
        captureSubmitted = 0;
        readbackMisses = 0;
        publishedShm = 0;
        publishedFallback = 0;
        publishedDmabuf = 0;
    }
};

StageProfiler g_profiler;

std::atomic<bool> g_paused { false };
// False while the scene loads. Loading never looks at keepRunning, and a large
// scene takes longer than the daemon waits for a stop.
std::atomic<bool> g_loaded { false };
std::atomic<int> g_targetFps { 60 };
ApplicationContext* g_context = nullptr;

void emitJson (const ::std::string& line) {
    ::fwrite (line.c_str (), 1, line.size (), stdout);
    ::fputc ('\n', stdout);
    ::fflush (stdout);
}

::std::string jsonEscape (const ::std::string& in) {
    ::std::string out;
    out.reserve (in.size () + 16);
    for (const char c : in) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += c; break;
        }
    }
    return out;
}

void emitFatal (const ::std::string& message) {
    emitJson ("{\"event\":\"fatal\",\"message\":\"" + jsonEscape (message) + "\"}");
}

void emitReady (const ::std::string& renderer) {
    emitJson ("{\"event\":\"ready\",\"renderer\":\"" + jsonEscape (renderer) + "\"}");
}

::std::string base64Encode (const unsigned char* data, size_t length) {
    static const char* table
        = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    ::std::string out;
    out.reserve (((length + 2) / 3) * 4);
    for (size_t i = 0; i < length; i += 3) {
        const unsigned int triple
            = (data[i] << 16) | (i + 1 < length ? data[i + 1] << 8 : 0) | (i + 2 < length ? data[i + 2] : 0);
        out += table[(triple >> 18) & 0x3F];
        out += table[(triple >> 12) & 0x3F];
        out += (i + 1 < length) ? table[(triple >> 6) & 0x3F] : '=';
        out += (i + 2 < length) ? table[triple & 0x3F] : '=';
    }
    return out;
}

::std::string jpegEncode (const unsigned char* rgb, int width, int height, int quality) {
    jpeg_compress_struct cinfo {};
    jpeg_error_mgr jerr {};
    cinfo.err = jpeg_std_error (&jerr);
    jpeg_create_compress (&cinfo);

    unsigned char* outBuffer = nullptr;
    unsigned long outSize = 0;
    jpeg_mem_dest (&cinfo, &outBuffer, &outSize);

    cinfo.image_width = static_cast<JDIMENSION> (width);
    cinfo.image_height = static_cast<JDIMENSION> (height);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults (&cinfo);
    jpeg_set_quality (&cinfo, quality, TRUE);
    jpeg_start_compress (&cinfo, TRUE);

    const int rowStride = width * 3;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW> (rgb + cinfo.next_scanline * static_cast<unsigned long> (rowStride));
        jpeg_write_scanlines (&cinfo, &row, 1);
    }
    jpeg_finish_compress (&cinfo);

    ::std::string result (reinterpret_cast<char*> (outBuffer), outSize);
    jpeg_destroy_compress (&cinfo);
    ::free (outBuffer);
    return result;
}

uint64_t fnv1aSample (const unsigned char* data, size_t length, size_t step) {
    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < length; i += step) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

// ---------------------------------------------------------------------------
// Binary scene transport (child -> daemon)
//
// POSIX shm object named /anispaper-scene-<pid>, owned by this child. Layout:
// SceneTransportHeader followed by `buffers` RGBA8888 slots. Publication is
// latest-frame-wins: the writer never blocks; the reader skips to the newest
// published slot and retries if the index moves mid-copy. No image bytes are
// ever sent through the JSON channel.

constexpr uint32_t kTransportVersion = 1;
constexpr uint32_t kTransportBuffers = 3;

struct SceneTransportHeader {
    char magic [4];            // "ANST"
    uint32_t version;
    uint64_t frameNo;          // acquire/release publication counter
    uint64_t timestampNs;
    uint32_t writeIndex;       // slot that holds frameNo
    uint32_t width;
    uint32_t height;
    uint32_t stride;           // bytes per row
    uint32_t format;           // 1 = RGBA8888
    uint32_t buffers;          // slot count
    uint32_t reserved [4];
};

static_assert (sizeof (SceneTransportHeader) == 64,
               "Scene transport ABI drifted from src/bridge/frame_protocol.h");

uint64_t monotonicNs () {
    timespec stamp {};
    ::clock_gettime (CLOCK_MONOTONIC, &stamp);
    return static_cast<uint64_t> (stamp.tv_sec) * 1000000000ULL
           + static_cast<uint64_t> (stamp.tv_nsec);
}

struct SceneTransport {
    ::std::string name;
    int fd = -1;
    void* mapping = nullptr;
    size_t mappingSize = 0;
    SceneTransportHeader* header = nullptr;
    unsigned char* slotBase = nullptr;
    size_t slotBytes = 0;

    bool create (int width, int height) {
        destroy ();
        slotBytes = static_cast<size_t> (width) * static_cast<size_t> (height) * 4;
        mappingSize = sizeof (SceneTransportHeader) + slotBytes * kTransportBuffers;
        name = "/anispaper-scene-" + ::std::to_string (::getpid ());
        fd = ::shm_open (name.c_str (), O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 && errno == EEXIST) {
            // Stale object from a crashed previous run; reclaim the name.
            ::shm_unlink (name.c_str ());
            fd = ::shm_open (name.c_str (), O_RDWR | O_CREAT | O_EXCL, 0600);
        }
        if (fd < 0 || ::ftruncate (fd, static_cast<off_t> (mappingSize)) != 0) {
            destroy ();
            return false;
        }
        mapping = ::mmap (nullptr, mappingSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapping == MAP_FAILED) {
            mapping = nullptr;
            destroy ();
            return false;
        }
        header = static_cast<SceneTransportHeader*> (mapping);
        ::memset (header, 0, sizeof (*header));
        ::memcpy (header->magic, "ANST", 4);
        header->version = kTransportVersion;
        header->width = static_cast<uint32_t> (width);
        header->height = static_cast<uint32_t> (height);
        header->stride = static_cast<uint32_t> (width) * 4;
        header->format = 1;
        header->buffers = kTransportBuffers;
        __atomic_store_n (&header->frameNo, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n (&header->writeIndex, 0u, __ATOMIC_RELEASE);
        header->timestampNs = monotonicNs ();
        slotBase = static_cast<unsigned char*> (mapping) + sizeof (SceneTransportHeader);
        return true;
    }

    // Writer side only (this child): the mapped PBO is memcpy'ed straight
    // into the slot, then finishWrite publishes atomically.
    unsigned char* slotFor (uint64_t seq) const {
        return slotBase + static_cast<size_t> (seq % kTransportBuffers) * slotBytes;
    }
    void finishWrite (uint64_t seq) {
        header->timestampNs = monotonicNs ();
        __atomic_store_n (&header->writeIndex, static_cast<uint32_t> (seq % kTransportBuffers),
                          __ATOMIC_RELEASE);
        __atomic_store_n (&header->frameNo, seq, __ATOMIC_RELEASE);
    }

    void destroy () {
        if (mapping) {
            ::munmap (mapping, mappingSize);
            mapping = nullptr;
        }
        header = nullptr;
        slotBase = nullptr;
        if (fd >= 0) {
            ::close (fd);
            fd = -1;
        }
        if (!name.empty ()) {
            ::shm_unlink (name.c_str ());
            name.clear ();
        }
        mappingSize = 0;
        slotBytes = 0;
    }
};

// ---------------------------------------------------------------------------
// GPU crop/flip/scale + asynchronous readback
//
// The engine renders each wallpaper into its own FBO, whose backing texture
// may include UV padding and whose orientation follows the GL bottom-up
// convention.  Instead of reading that FBO synchronously and remapping ~6M
// pixels on the CPU, the region of interest is blitted (glBlitFramebuffer,
// GPU-side crop + scale + vertical flip) into a scratch FBO of exactly the
// transport size, and the scratch FBO is read through a ring of pixel buffer
// objects with fences.  CPU work per frame is a single memcpy of a mapped
// PBO straight into the transport slot; there is no glFinish() in the hot
// path and the GPU pipeline is never stalled by the read.

struct AsyncReadback {
    static constexpr int kPboCount = static_cast<int> (kTransportBuffers);
    int width = 0;
    int height = 0;
    size_t bytes = 0;
    GLuint scratchFbo = 0;
    GLuint scratchTex = 0;
    GLuint pbos [kPboCount] = {};
    ::std::vector<GLuint> freePbos;

    struct Inflight {
        GLuint pbo;
        GLsync fence;
        uint64_t seq;
    };
    ::std::deque<Inflight> inflight;

    bool initialize (int w, int h) {
        width = w;
        height = h;
        bytes = static_cast<size_t> (w) * static_cast<size_t> (h) * 4;
        glGenTextures (1, &scratchTex);
        glBindTexture (GL_TEXTURE_2D, scratchTex);
        glTexImage2D (GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri (GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindTexture (GL_TEXTURE_2D, 0);
        glGenFramebuffers (1, &scratchFbo);
        glBindFramebuffer (GL_FRAMEBUFFER, scratchFbo);
        glFramebufferTexture2D (GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scratchTex, 0);
        const bool ok = glCheckFramebufferStatus (GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        glBindFramebuffer (GL_FRAMEBUFFER, 0);
        if (!ok) {
            return false;
        }
        glGenBuffers (kPboCount, pbos);
        for (int i = 0; i < kPboCount; ++i) {
            glBindBuffer (GL_PIXEL_PACK_BUFFER, pbos [i]);
            glBufferData (GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr> (bytes), nullptr, GL_STREAM_READ);
            freePbos.push_back (pbos [i]);
        }
        glBindBuffer (GL_PIXEL_PACK_BUFFER, 0);
        return true;
    }

    // GPU-side crop/flip/scale of `sourceFbo`'s content into the scratch FBO
    // followed by an asynchronous readPixels into a PBO.  Returns false when
    // no free PBO is available (consumer side is falling behind).
    bool submit (GLuint sourceFbo, int sx0, int sy0, int sx1, int sy1, uint64_t seq) {
        if (scratchFbo == 0 || freePbos.empty ()) {
            return false;
        }
        glBindFramebuffer (GL_READ_FRAMEBUFFER, sourceFbo);
        glBindFramebuffer (GL_DRAW_FRAMEBUFFER, scratchFbo);
        glBlitFramebuffer (sx0, sy0, sx1, sy1, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer (GL_DRAW_FRAMEBUFFER, 0);
        const GLuint pbo = freePbos.back ();
        freePbos.pop_back ();
        // glReadPixels samples GL_READ_FRAMEBUFFER, which is still the source
        // wallpaper FBO at this point.  Point it at the scratch FBO or the read
        // silently returns the raw, uncropped, unflipped scene FBO plus
        // undefined pixels wherever the requested rectangle exceeds it.
        glBindFramebuffer (GL_READ_FRAMEBUFFER, scratchFbo);
        glBindBuffer (GL_PIXEL_PACK_BUFFER, pbo);
        glPixelStorei (GL_PACK_ALIGNMENT, 4);
        glReadPixels (0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer (GL_PIXEL_PACK_BUFFER, 0);
        glBindFramebuffer (GL_READ_FRAMEBUFFER, 0);

        GLsync fence = glFenceSync (GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (fence == nullptr) {
            freePbos.push_back (pbo);
            return false;
        }
        inflight.push_back ({pbo, fence, seq});
        // In offscreen mode the hidden GLFW swap is skipped, so flush here to
        // submit the readback and fence without waiting for a backbuffer swap.
        glFlush ();
        return true;
    }

    // Non-blocking fence poll for the oldest read.  Returns false when the
    // GPU has not finished it yet.  The wait has a zero timeout: the read is
    // one frame old at steady state, so the GPU is normally already done.
    bool frontReady () {
        if (inflight.empty ()) {
            return false;
        }
        const GLenum status = glClientWaitSync (inflight.front ().fence, 0, 0);
        if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) {
            return true;
        }
        if (status == GL_WAIT_FAILED) {
            // Broken fence: drop the read rather than stalling the ring.
            glDeleteSync (inflight.front ().fence);
            freePbos.push_back (inflight.front ().pbo);
            inflight.pop_front ();
        }
        return false;
    }

    // Copies the mapped PBO of the oldest read into `dst`.  Call only after
    // frontReady() returned true.
    bool consume (unsigned char* dst) {
        if (inflight.empty ()) {
            return false;
        }
        const Inflight front = inflight.front ();
        glDeleteSync (front.fence);
        inflight.pop_front ();
        bool copied = false;
        glBindBuffer (GL_PIXEL_PACK_BUFFER, front.pbo);
        void* mapped = glMapBufferRange (GL_PIXEL_PACK_BUFFER, 0,
                                         static_cast<GLsizeiptr> (bytes), GL_MAP_READ_BIT);
        if (mapped) {
            ::memcpy (dst, mapped, bytes);
            glUnmapBuffer (GL_PIXEL_PACK_BUFFER);
            copied = true;
        }
        glBindBuffer (GL_PIXEL_PACK_BUFFER, 0);
        freePbos.push_back (front.pbo);
        return copied;
    }

    uint64_t frontSeq () const { return inflight.empty () ? 0 : inflight.front ().seq; }

    void shutdown () {
        // GL object destruction is intentionally skipped: at shutdown the SDL
        // context may already be gone, and the driver reclaims everything at
        // process exit anyway.  Only the CPU-side ring state is reset.
        inflight.clear ();
        freePbos.clear ();
    }
};

AsyncReadback g_readback;
SceneTransport g_transport;
// Zero-copy path: buffers shared with the daemon (and through it with Plasma).
anispaper::DmabufRing g_ring;
anispaper::dmabuf::Server g_frames;

// Rectangle of the wallpaper's own framebuffer to blit into an output frame,
// already ordered so that the blit produces a top-down picture.
struct CaptureSource {
    GLuint fbo = 0;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

// Output the whole picture instead of the engine's crop for the window.
bool g_wholePicture = false;

// False until the wallpaper framebuffer is available.
bool captureSource (WallpaperApplication& app, int width, int height, CaptureSource& out) {
    auto& renderContext = app.getRenderContext ();
    const auto& wallpapers = renderContext.getWallpapers ();
    const auto wallpaperIt = wallpapers.find ("default");
    if (wallpaperIt == wallpapers.end () || !wallpaperIt->second) {
        return false;
    }
    const auto& wallpaper = wallpaperIt->second;
    const int srcWidth = wallpaper->getWidth ();
    const int srcHeight = wallpaper->getHeight ();
    if (srcWidth <= 0 || srcHeight <= 0) {
        return false;
    }
    auto [ustart, uend, vstart, vend] = wallpaper->getState ().getTextureUVs ();
    if (g_wholePicture) {
        // The views place and crop the picture.
        ustart = vstart = 0.0f;
        uend = vend = 1.0f;
    }
    const bool vflip = renderContext.getOutput ().renderVFlip ();
    const int sx0 = ::std::clamp (static_cast<int> (ustart * srcWidth), 0, srcWidth - 1);
    const int sx1 = ::std::clamp (static_cast<int> (uend * srcWidth + 0.5f), 1, srcWidth);
    const int sy0 = ::std::clamp (static_cast<int> (vstart * srcHeight), 0, srcHeight - 1);
    const int sy1 = ::std::clamp (static_cast<int> (vend * srcHeight + 0.5f), 1, srcHeight);
    // ANISPAPER_SCENE_GEOMETRY=1 dumps the full coordinate chain once so the
    // scene source resolution, the UV crop, the hidden GLFW viewport and the
    // transport size can be compared without guessing.
    static bool geometryLogged = false;
    if (!geometryLogged && ::getenv ("ANISPAPER_SCENE_GEOMETRY") != nullptr) {
        geometryLogged = true;
        const auto& output = renderContext.getOutput ();
        const auto& viewports = output.getViewports ();
        ::fprintf (stderr,
                   "[scene-geometry] transport=%dx%d wallpaper=%dx%d vflip=%d\n"
                   "[scene-geometry] UVs u=[%.6f,%.6f] v=[%.6f,%.6f]\n"
                   "[scene-geometry] blitSrc=(%d,%d)-(%d,%d) -> %dx%d\n"
                   "[scene-geometry] output full=%dx%d viewports=%zu\n",
                   width, height, srcWidth, srcHeight, vflip ? 1 : 0, ustart, uend,
                   vstart, vend, sx0, sy0, sx1, sy1, width, height,
                   output.getFullWidth (), output.getFullHeight (), viewports.size ());
        for (const auto& [name, viewport] : viewports) {
            ::fprintf (stderr, "[scene-geometry]   viewport %s = (%d,%d,%d,%d) single=%d\n",
                       name.c_str (), viewport->viewport.x, viewport->viewport.y,
                       viewport->viewport.z, viewport->viewport.w, viewport->single ? 1 : 0);
        }
        GLint drawFboWidth = 0, drawFboHeight = 0;
        glBindFramebuffer (GL_READ_FRAMEBUFFER, wallpaper->getWallpaperFramebuffer ());
        GLint attachedTexture = 0;
        glGetFramebufferAttachmentParameteriv (GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                               GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                               &attachedTexture);
        if (attachedTexture > 0) {
            glBindTexture (GL_TEXTURE_2D, static_cast<GLuint> (attachedTexture));
            glGetTexLevelParameteriv (GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &drawFboWidth);
            glGetTexLevelParameteriv (GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &drawFboHeight);
            glBindTexture (GL_TEXTURE_2D, 0);
        }
        glBindFramebuffer (GL_READ_FRAMEBUFFER, 0);
        ::fprintf (stderr, "[scene-geometry] wallpaper FBO texture = %dx%d\n",
                   drawFboWidth, drawFboHeight);
        ::fflush (stderr);
    }
    if (sx0 == sx1 || sy0 == sy1) {
        return false;
    }

    // GL textures are bottom-up; the bridge/plasma pipeline is top-down.
    // Inverting the blit's source rectangle flips on the GPU for free.
    out = {wallpaper->getWallpaperFramebuffer (), sx0, vflip ? sy0 : sy1, sx1, vflip ? sy1 : sy0};
    return true;
}

// Queues the asynchronous CPU readback of the current frame into the PBO ring.
bool captureFrame (WallpaperApplication& app, int width, int height, uint64_t seq) {
    CaptureSource source;
    return captureSource (app, width, height, source)
        && g_readback.submit (source.fbo, source.x0, source.y0, source.x1, source.y1, seq);
}

// Draws the current frame into a free shared buffer and announces its index.
// No CPU copy: consumers sample the same memory.
bool publishDmabuf (WallpaperApplication& app, int width, int height, uint64_t seq) {
    CaptureSource source;
    const int slot = g_frames.acquire ();
    if (slot < 0 || !captureSource (app, width, height, source)) {
        return false;
    }
    glBindFramebuffer (GL_READ_FRAMEBUFFER, source.fbo);
    glBindFramebuffer (GL_DRAW_FRAMEBUFFER, g_ring.fbo [slot]);
    glBlitFramebuffer (source.x0, source.y0, source.x1, source.y1, 0, 0, width, height,
                       GL_COLOR_BUFFER_BIT, GL_LINEAR);
    // Consumers treat the buffer as opaque; force alpha so a scene that leaves
    // it at 0 is not shown see-through.
    const GLfloat opaque [4] = {0.0f, 0.0f, 0.0f, 1.0f};
    glColorMask (GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
    glClearBufferfv (GL_COLOR, 0, opaque);
    glColorMask (GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer (GL_FRAMEBUFFER, 0);
    // Announce the buffer only once the GPU has finished it.  This is also the
    // back-pressure: without a readback nothing else stops a heavy scene from
    // queueing GPU work faster than it completes, which starves the compositor.
    if (const GLsync done = glFenceSync (GL_SYNC_GPU_COMMANDS_COMPLETE, 0)) {
        glClientWaitSync (done, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000);
        glDeleteSync (done);
    }
    g_frames.publish (static_cast<uint32_t> (slot), seq);
    return true;
}

// Makes a filled transport slot visible and tells the daemon.
void announceShmFrame (uint64_t seq) {
    g_transport.finishWrite (seq);
    emitJson ("{\"event\":\"frame\",\"shm\":true,\"seq\":" + ::std::to_string (seq) + "}");
}

// preview.frame / sddm.snapshot: one synchronous readback into the transport,
// used while no per-frame readback is running.
void readbackNow (WallpaperApplication& app, int width, int height, uint64_t seq) {
    captureFrame (app, width, height, seq);
    while (!g_readback.inflight.empty ()) {
        glClientWaitSync (g_readback.inflight.front ().fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000);
        const uint64_t readSeq = g_readback.frontSeq ();
        if (g_readback.consume (g_transport.slotFor (readSeq))) {
            announceShmFrame (readSeq);
        }
    }
}


// Locates the wallpaper_engine "assets" folder derived from the project path
// (.../steamapps/workshop/content/431960/<id> -> .../steamapps/common/wallpaper_engine/assets).
::std::optional<::std::filesystem::path> findAssetsDir (const ::std::filesystem::path& projectDir) {
    const char* env = ::getenv ("ANISPAPER_WE_ASSETS");
    if (env && *env && ::std::filesystem::is_directory (env)) {
        return ::std::filesystem::path (env);
    }
    ::std::filesystem::path current = projectDir.lexically_normal ();
    while (current.has_parent_path () && current.filename () != ::std::string ("steamapps")) {
        current = current.parent_path ();
    }
    if (current.filename () == ::std::string ("steamapps")) {
        const auto candidate = current / "common" / "wallpaper_engine" / "assets";
        if (::std::filesystem::is_directory (candidate)) {
            return candidate;
        }
    }
    const char* home = ::getenv ("HOME");
    if (home) {
        const auto candidate = ::std::filesystem::path (home) / ".local/share/Steam" / "steamapps"
            / "common" / "wallpaper_engine" / "assets";
        if (::std::filesystem::is_directory (candidate)) {
            return candidate;
        }
    }
    return ::std::nullopt;
}

// Before the first frame nothing is shared with the daemon yet (the transport and
// the frame socket come after the warm-up frames), so leaving at once is clean.
// _exit is async-signal-safe.
void stopEngine (ApplicationContext* context) {
    context->state.general.keepRunning = false;
    if (!g_loaded) {
        ::_exit (0);
    }
}

void stdinCommandLoop (ApplicationContext* context) {
    char buffer [4096];
    ::std::string input;
    int heldVolume = -1;  // the volume to restore on resume, while paused
    while (context->state.general.keepRunning) {
        // One command per line: a pause and a resume may arrive together.
        const size_t newline = input.find ('\n');
        if (newline == ::std::string::npos) {
            const ssize_t count = ::read (STDIN_FILENO, buffer, sizeof (buffer));
            if (count == 0) {
                // The daemon is gone: no stop can ever arrive, and an orphan
                // would play its sound for good.
                stopEngine (context);
                break;
            }
            if (count < 0) {
                ::std::this_thread::sleep_for (::std::chrono::milliseconds (50));
                continue;
            }
            input.append (buffer, static_cast<size_t> (count));
            continue;
        }
        const ::std::string pending = input.substr (0, newline);
        input.erase (0, newline + 1);
        if (pending.find ("\"pause\"") != ::std::string::npos) {
            g_paused = true;
            if (heldVolume < 0) heldVolume = context->state.audio.volume;
            context->state.audio.volume = 0;
        } else if (pending.find ("\"resume\"") != ::std::string::npos) {
            g_paused = false;
            if (heldVolume >= 0) context->state.audio.volume = heldVolume;
            heldVolume = -1;
        } else if (pending.find ("\"pointer\"") != ::std::string::npos) {
            // {"command":"pointer","x":0.25,"y":0.5}, from the top-left
            const auto number = [&pending] (const char* key) {
                const auto pos = pending.find (key);
                const auto colon = pos == ::std::string::npos ? pos : pending.find (':', pos);
                if (colon == ::std::string::npos) return -1.0;
                try { return ::std::clamp (::std::stod (pending.substr (colon + 1)), 0.0, 1.0); }
                catch (...) { return -1.0; }
            };
            const double y = number ("\"y\"");
            const double x = number ("\"x\"");
            if (x >= 0.0 && y >= 0.0) {
                WallpaperEngine::Input::g_forwardedY = y;
                WallpaperEngine::Input::g_forwardedX = x;
            }
        } else if (pending.find ("\"stop\"") != ::std::string::npos) {
            stopEngine (context);
        } else if (pending.find ("\"configure\"") != ::std::string::npos) {
            const auto extractNumber = [&pending] (const char* key) -> double {
                const auto pos = pending.find (key);
                if (pos == ::std::string::npos) return -1.0;
                const auto colon = pending.find (':', pos);
                if (colon == ::std::string::npos) return -1.0;
                try {
                    return ::std::stod (pending.substr (colon + 1));
                } catch (...) {
                    return -1.0;
                }
            };
            const double fpsValue = extractNumber ("\"fps\"");
            const double volumeValue = extractNumber ("\"volume\"");
            if (fpsValue >= 1.0) {
                const int fps = ::std::clamp (static_cast<int> (::std::lround (fpsValue)), 1, 60);
                g_targetFps = fps;  // the render thread copies it into the settings
            }
            if (volumeValue >= 0.0) {
                const int volume = volumeValue <= 1.0
                    ? ::std::clamp (static_cast<int> (::std::lround (volumeValue * 128.0)), 0, 128)
                    : ::std::clamp (static_cast<int> (::std::lround (volumeValue)), 0, 128);
                // Held back while paused, applied on resume.
                if (heldVolume >= 0) heldVolume = volume;
                else context->state.audio.volume = volume;
                context->state.audio.enabled = volume > 0;
            }
        }
    }
}

// Only sets the flag: logging or allocating in a signal handler can deadlock.
void signalHandler (int) {
    if (g_context) {
        stopEngine (g_context);
    }
}
} // namespace

int main (int argc, char* argv []) {
    // The upstream engine may parse a malformed Workshop project from an
    // internal callback/thread.  Letting that reach std::terminate turns a
    // useful nlohmann diagnostic into SIGABRT and deprives the parent of its
    // structured fatal event.  The child is disposable, so emit the bounded
    // JSON protocol error and exit; the parent watchdog then retains a static
    // bridge fallback and applies its normal retry/safe-mode policy.
    ::std::set_terminate ([] {
        try {
            const ::std::exception_ptr pending = ::std::current_exception ();
            if (pending) ::std::rethrow_exception (pending);
        } catch (const ::std::exception& error) {
            emitFatal (::std::string ("uncaught scene exception: ") + error.what ());
        } catch (...) {
            emitFatal ("uncaught non-standard scene exception");
        }
        ::fflush (nullptr);
        ::_Exit (1);
    });
    sLog.addOutput (new ::std::ostream (::std::cerr.rdbuf ()));
    sLog.addError (new ::std::ostream (::std::cerr.rdbuf ()));

    // Parse our own child protocol arguments first.
    ::std::filesystem::path projectDir;
    int width = 1920, height = 1080, fps = 60, volume = 0;
    ::std::string scaling = "fill";
    ::std::vector<::std::string> setProperties;
    int coverW = 0, coverH = 0;
    float pictureScale = 1.0f;
    for (int i = 1; i < argc; ++i) {
        const ::std::string arg = argv [i];
        if (arg == "--file" && i + 1 < argc) {
            projectDir = argv [++i];
        } else if (arg == "--width" && i + 1 < argc) {
            width = ::std::stoi (argv [++i]);
        } else if (arg == "--height" && i + 1 < argc) {
            height = ::std::stoi (argv [++i]);
        } else if (arg == "--fps" && i + 1 < argc) {
            fps = ::std::stoi (argv [++i]);
        } else if (arg == "--volume" && i + 1 < argc) {
            volume = ::std::stoi (argv [++i]);
        } else if (arg == "--speed" && i + 1 < argc) {
            g_TimeScale = ::std::clamp (::std::stof (argv [++i]), 0.1f, 4.0f);
        } else if (arg == "--scaling" && i + 1 < argc) {
            scaling = argv [++i];
        } else if (arg == "--set-property" && i + 1 < argc) {
            setProperties.emplace_back (argv [++i]);
        } else if (arg == "--picture" && i + 1 < argc) {
            g_wholePicture = ::std::sscanf (argv [++i], "%dx%d", &coverW, &coverH) == 2;
        } else if (arg == "--picture-scale" && i + 1 < argc) {
            pictureScale = ::std::clamp (::std::stof (argv [++i]), 0.5f, 1.0f);
        }
    }

    if (projectDir.empty () || !::std::filesystem::is_directory (projectDir) || width < 64 || height < 64) {
        emitFatal ("invalid renderer child arguments");
        return 2;
    }

    if (::std::getenv ("ANISPAPER_TEST_CRASH_ON_START") != nullptr) {
        ::kill (::getpid (), SIGKILL);
    }

    const auto assetsDir = findAssetsDir (projectDir);
    if (!assetsDir) {
        emitFatal ("cannot locate wallpaper_engine assets directory (set ANISPAPER_WE_ASSETS)");
        return 2;
    }

    // Build the upstream engine context from a synthesized command line.
    fps = ::std::clamp (fps, 1, 60);
    volume = ::std::clamp (volume, 0, 128);
    g_targetFps = fps;
    ::std::vector<::std::string> engineArgs {
        "anis-paper-scene-engine",
        "--fps",
        ::std::to_string (fps),
        "--volume",
        ::std::to_string (volume),
        "--noautomute",
        "--window",
        "0x0x" + ::std::to_string (width) + "x" + ::std::to_string (height),
        "--scaling",
        scaling,
        "--assets-dir",
        assetsDir->string (),
        projectDir.string (),
    };
    for (const auto& assignment : setProperties) {
        engineArgs.insert (engineArgs.end () - 1, "--set-property");
        engineArgs.insert (engineArgs.end () - 1, assignment);
    }
    // The daemon owns evidence-based Gaming Mode.  A generic fullscreen
    // geometry match (for example an IDE) is not enough to pause a wallpaper;
    // the child receives --no-fullscreen-pause through the environment below.
    if (::getenv ("ANISPAPER_SCENE_NO_FULLSCREEN_PAUSE")) {
        // Keep option/value pairs intact: inserting between --fps and its
        // value makes argparse treat the numeric FPS as the wallpaper ID.
        engineArgs.insert (engineArgs.end () - 1, "--no-fullscreen-pause");
    }
    // Debug-only: ANISPAPER_SCENE_SCREENSHOT=<file.png> asks the upstream
    // engine to write the frame through its own CPU screenshot path.  That
    // path is independent of our GPU capture, so it is the ground truth used
    // to validate crop/scale/orientation of the SHM frames.
    if (const char* shot = ::getenv ("ANISPAPER_SCENE_SCREENSHOT"); shot && *shot) {
        const auto projectIndex = engineArgs.size () - 1;
        engineArgs.insert (engineArgs.begin () + projectIndex, "--screenshot");
        engineArgs.insert (engineArgs.begin () + projectIndex + 1, shot);
        engineArgs.insert (engineArgs.begin () + projectIndex + 2, "--screenshot-delay");
        engineArgs.insert (engineArgs.begin () + projectIndex + 3, "5");
    }

    // Debug-only: ANISPAPER_SCENE_RENDER_DEBUG=object=184,skip-effect=5 hands
    // the engine's --render-debug modes through, one per comma.
    if (const char* modes = ::getenv ("ANISPAPER_SCENE_RENDER_DEBUG"); modes && *modes) {
        ::std::string all = modes;
        for (size_t start = 0; start <= all.size ();) {
            const size_t end = ::std::min (all.find (',', start), all.size ());
            if (end > start) {
                engineArgs.insert (engineArgs.end () - 1, "--render-debug");
                engineArgs.insert (engineArgs.end () - 1, all.substr (start, end - start));
            }
            start = end + 1;
        }
    }

    ::std::vector<char*> engineArgv;
    for (auto& arg : engineArgs) {
        engineArgv.push_back (arg.data ());
    }

    try {
        // Never freed: the signal handler and the detached stdin thread use it
        // while the process exits. It was on the stack, and they wrote into it
        // after it was gone.
        ApplicationContext& context
            = *new ApplicationContext (static_cast<int> (engineArgv.size ()), engineArgv.data ());
        context.loadSettingsFromArgv ();
        // AnisPaper patch: keep the GLFW window hidden; we read the wallpaper framebuffer.
        context.settings.render.offscreen = true;

        WallpaperApplication app (context);
        g_context = &context;
        ::std::signal (SIGTERM, signalHandler);
        ::std::signal (SIGINT, signalHandler);

        ::std::thread stdinThread (stdinCommandLoop, &context);
        stdinThread.detach ();

        const bool debug = ::getenv ("ANISPAPER_SCENE_DEBUG") != nullptr;
        // ANISPAPER_SCENE_JPEG=1 forces the legacy JPEG/base64 diagnostic path.
        const bool jpegFallback = ::getenv ("ANISPAPER_SCENE_JPEG") != nullptr;
        uint64_t frameNo = 0;
        uint64_t submitSeq = 0;
        bool readyEmitted = false;
        bool readbackReady = false;
        bool useTransport = false;
        bool useDmabuf = false;
        bool bridgeSeeded = false;
        ::std::vector<unsigned char> fallbackPixels;  // JPEG fallback only
        ::std::vector<unsigned char> fallbackRgb;     // JPEG fallback only

        // A paused scene still needs its first picture.
        const auto held = [&] { return g_paused.load () && submitSeq >= 3; };
        bool heldInShm = false;
        app.setFrameCallback ([&] (WallpaperApplication& application) {
            g_loaded = true;
            // Here and not on the stdin thread: this thread is the one that reads it.
            context.settings.render.maximumFPS = g_targetFps.load ();
            g_profiler.begin (StageProfiler::Clock::now ());
            constexpr int kWarmupFrames = 10;
            ++frameNo;
            if (!readyEmitted) {
                // Give the engine a handful of warm-up frames so textures,
                // shaders and particle systems are fully initialized.
                if (frameNo <= kWarmupFrames) {
                    return;
                }
                readyEmitted = true;
                // From here on width x height is the output picture; the
                // window (and the engine's own framebuffer) stay as they are.
                if (g_wholePicture) {
                    const auto& all = application.getRenderContext ().getWallpapers ();
                    const auto it = all.find ("default");
                    if (it != all.end () && it->second) {
                        const auto size = anispaper::pictureSize (
                            it->second->getWidth (), it->second->getHeight (), coverW, coverH);
                        if (size.width > 0) {
                            width = static_cast<int> (size.width * pictureScale);
                            height = static_cast<int> (size.height * pictureScale);
                        }
                    }
                }
                // The scratch FBO and PBO ring must be created on the render
                // thread, once the GL context is fully initialized.
                readbackReady = g_readback.initialize (width, height);
                useTransport = readbackReady && !jpegFallback
                    && g_transport.create (width, height);
                if (useTransport) {
                    emitJson ("{\"event\":\"transport\",\"path\":\"" + g_transport.name
                              + "\",\"width\":" + ::std::to_string (width)
                              + ",\"height\":" + ::std::to_string (height)
                              + ",\"stride\":" + ::std::to_string (width * 4)
                              + ",\"buffers\":" + ::std::to_string (kTransportBuffers) + "}");
                } else {
                    ::fprintf (stderr, "scene-engine: binary transport unavailable, "
                                       "falling back to JPEG over JSON\n");
                    ::fflush (stderr);
                }
                if (useTransport && ::getenv ("ANISPAPER_SCENE_NO_DMABUF") == nullptr) {
                    ::std::vector<anispaper::dmabuf::Buffer> buffers;
                    const ::std::string path
                        = anispaper::dmabuf::socketPath ("producer-" + ::std::to_string (::getpid ()));
                    if (g_ring.initialize (width, height, buffers) && g_frames.listen (path)) {
                        g_frames.setBuffers (::std::move (buffers));
                        useDmabuf = true;
                        // The daemon derives the socket path from our pid.
                        emitJson ("{\"event\":\"dmabuf\"}");
                    } else {
                        anispaper::dmabuf::closeFds (buffers);
                        ::fprintf (stderr, "scene-engine: dmabuf export unavailable, using shared memory\n");
                        ::fflush (stderr);
                    }
                }
                emitReady ("scene");
                return;
            }
            if (useDmabuf) {
                g_frames.service ();
                // Answered even while paused, so previews stay current.
                if (g_frames.takeSnapshotRequest ()) {
                    readbackNow (application, width, height, ++submitSeq);
                }
            }
            if (held ()) {
                // Leave the held picture in shared memory too, once.
                if (useDmabuf && !heldInShm) readbackNow (application, width, height, ++submitSeq);
                heldInShm = true;
                return;
            }
            heldInShm = false;
            const int targetFps = ::std::clamp (g_targetFps.load (), 1, 60);
            static auto lastCapture = StageProfiler::Clock::time_point {};
            const auto now = StageProfiler::Clock::now ();
            if (lastCapture.time_since_epoch ().count () != 0) {
                const auto minInterval = ::std::chrono::milliseconds (1000 / targetFps);
                if (now - lastCapture < minInterval) {
                    return;
                }
            }
            lastCapture = now;
            // 1) GPU crop/flip/scale + asynchronous readPixels submit.
            const auto t0 = StageProfiler::Clock::now ();
            ++submitSeq;
            if (useDmabuf && publishDmabuf (application, width, height, submitSeq)) {
                g_profiler.count (g_profiler.publishedDmabuf);
                // One CPU copy at start-up: a snapshot that times out must find
                // a real picture of this wallpaper, not the placeholder.
                if (!bridgeSeeded) {
                    bridgeSeeded = true;
                    readbackNow (application, width, height, submitSeq);
                    ++submitSeq;  // the capture below must not reuse that number
                }
            }
            // CPU frames only while somebody reads them.
            const bool wantCpu = !useDmabuf || g_frames.cpuNeeded ();
            const bool captureSubmitted =
                wantCpu && captureFrame (application, width, height, submitSeq);
            if (captureSubmitted) g_profiler.count (g_profiler.captureSubmitted);
            const auto t1 = StageProfiler::Clock::now ();
            // 2) The oldest readback (one frame old) should already be done.
            if (!g_readback.frontReady ()) {
                if (wantCpu) g_profiler.count (g_profiler.readbackMisses);
                g_profiler.sample (g_profiler.submitMs, t0, t1);
                g_profiler.sample (g_profiler.waitMs, t1, t1);
                g_profiler.end (t1);
                return;
            }
            const uint64_t readSeq = g_readback.frontSeq ();
            unsigned char* dst = useTransport
                ? g_transport.slotFor (readSeq)
                : (fallbackPixels.resize (static_cast<size_t> (width) * height * 4),
                   fallbackPixels.data ());
            const auto t2 = StageProfiler::Clock::now ();
            const bool copied = g_readback.consume (dst);
            const auto t3 = StageProfiler::Clock::now ();
            if (copied) {
                if (useTransport) {
                    announceShmFrame (readSeq);
                    g_profiler.count (g_profiler.publishedShm);
                } else {
                    g_profiler.count (g_profiler.publishedFallback);
                    const auto tj0 = StageProfiler::Clock::now ();
                    const size_t count = static_cast<size_t> (width) * height;
                    fallbackRgb.resize (count * 3);
                    for (size_t i = 0; i < count; ++i) {
                        fallbackRgb [i * 3 + 0] = fallbackPixels [i * 4 + 0];
                        fallbackRgb [i * 3 + 1] = fallbackPixels [i * 4 + 1];
                        fallbackRgb [i * 3 + 2] = fallbackPixels [i * 4 + 2];
                    }
                    const ::std::string jpeg = jpegEncode (fallbackRgb.data (), width, height, 82);
                    const ::std::string b64 = base64Encode (
                        reinterpret_cast<const unsigned char*> (jpeg.data ()), jpeg.size ());
                    const auto tj1 = StageProfiler::Clock::now ();
                    emitJson ("{\"event\":\"frame\",\"jpeg\":\"" + b64
                              + "\",\"width\":" + ::std::to_string (width)
                              + ",\"height\":" + ::std::to_string (height)
                              + ",\"fallback\":false}");
                    const auto tj2 = StageProfiler::Clock::now ();
                    g_profiler.sample (g_profiler.jpegMs, tj0, tj1);
                    g_profiler.sample (g_profiler.b64Ms, tj1, tj2);
                }
            }
            const auto t4 = StageProfiler::Clock::now ();
            g_profiler.sample (g_profiler.submitMs, t0, t1);
            g_profiler.sample (g_profiler.waitMs, t1, t2);
            g_profiler.sample (g_profiler.copyMs, t2, t3);
            g_profiler.sample (g_profiler.ipcWriteMs, t3, t4);
            g_profiler.end (t4);
            if (debug && frameNo % 30 == 0) {
                const size_t bytes = static_cast<size_t> (width) * height * 4;
                const size_t step = bytes / 4000 ? bytes / 4000 : 1;
                const uint64_t hash = fnv1aSample (dst, bytes, step);
                ::fprintf (stderr, "scene-engine frame=%llu pixelHash=%016llx\n",
                           static_cast<unsigned long long> (readSeq),
                           static_cast<unsigned long long> (hash));
                ::fflush (stderr);
            }
        });

        app.setExternalPause (held);
        app.show ();
        g_readback.shutdown ();
        g_transport.destroy ();
        ::fflush (nullptr);
        return 0;
    } catch (const ::std::exception& e) {
        g_transport.destroy ();
        emitFatal (::std::string ("scene initialization failed: ") + e.what ());
        return 1;
    } catch (...) {
        g_transport.destroy ();
        emitFatal ("scene initialization failed with a non-standard exception");
        return 1;
    }
}
