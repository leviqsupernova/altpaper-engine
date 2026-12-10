#pragma once

// A ring of GL colour textures exported as dmabufs.  Needs a current EGL
// context; initialize() returns false on GLX or on drivers without
// EGL_MESA_image_dma_buf_export, and the caller keeps the SHM path.

#include "../bridge/dmabuf_channel.h"

#ifndef ANISPAPER_GL_PROTOTYPES  // set by an includer that declared GL itself
#include <GL/glew.h>
#endif

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <vector>

namespace anispaper {

struct DmabufRing {
    static constexpr int kCount = 3;
    GLuint texture[kCount] = {};
    GLuint fbo[kCount] = {};

    // Fills `out` with one exported buffer per ring slot (fds owned by caller).
    bool initialize(int width, int height, std::vector<dmabuf::Buffer>& out) {
        const EGLDisplay display = eglGetCurrentDisplay();
        const EGLContext context = eglGetCurrentContext();
        if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT) return false;
        const auto createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
        const auto destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
        const auto query = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC>(
            eglGetProcAddress("eglExportDMABUFImageQueryMESA"));
        const auto exportImage = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEMESAPROC>(
            eglGetProcAddress("eglExportDMABUFImageMESA"));
        if (!createImage || !destroyImage || !query || !exportImage) return false;

        glGenTextures(kCount, texture);
        glGenFramebuffers(kCount, fbo);
        out.clear();
        bool ok = true;
        for (int i = 0; ok && i < kCount; ++i) {
            glBindTexture(GL_TEXTURE_2D, texture[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo[i]);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                   texture[i], 0);
            ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            if (!ok) break;
            glFinish();

            const EGLImageKHR image = createImage(
                display, context, EGL_GL_TEXTURE_2D_KHR,
                reinterpret_cast<EGLClientBuffer>(static_cast<uintptr_t>(texture[i])), nullptr);
            if (image == EGL_NO_IMAGE_KHR) {
                ok = false;
                break;
            }
            dmabuf::Buffer buffer;
            int fourcc = 0, planes = 0;
            // The query writes one modifier per plane, all of them equal.
            EGLuint64KHR modifiers[dmabuf::kMaxPlanes] = {dmabuf::kModifierInvalid};
            EGLint strides[dmabuf::kMaxPlanes] = {}, offsets[dmabuf::kMaxPlanes] = {};
            ok = query(display, image, &fourcc, &planes, nullptr) && planes > 0 &&
                 planes <= static_cast<int>(dmabuf::kMaxPlanes) &&
                 query(display, image, &fourcc, &planes, modifiers) &&
                 exportImage(display, image, buffer.fd, strides, offsets);
            destroyImage(display, image);
            if (ok) {
                buffer.info.width = static_cast<uint32_t>(width);
                buffer.info.height = static_cast<uint32_t>(height);
                buffer.info.fourcc = static_cast<uint32_t>(fourcc);
                buffer.info.planes = static_cast<uint32_t>(planes);
                buffer.info.modifier = modifiers[0];
                for (int p = 0; p < planes; ++p) {
                    ok = ok && buffer.fd[p] >= 0;
                    buffer.info.stride[p] = static_cast<uint32_t>(strides[p]);
                    buffer.info.offset[p] = static_cast<uint32_t>(offsets[p]);
                }
            }
            if (ok) {
                out.push_back(buffer);
            } else {
                dmabuf::closeFds(buffer);
            }
        }
        if (!ok) dmabuf::closeFds(out);
        return ok;
    }
};

}  // namespace anispaper
