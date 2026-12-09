// Standalone zero-copy producer: an animated test pattern at WxH@60 exported
// as dmabuf.  Usage: producer <name> [width height seconds]
#include "../src/scene_engine/dmabuf_export.h"

#include <GLFW/glfw3.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    const std::string name = argc > 1 ? argv[1] : "PROOF-1";
    const int width = argc > 3 ? std::stoi(argv[2]) : 2560;
    const int height = argc > 3 ? std::stoi(argv[3]) : 1440;
    const int seconds = argc > 4 ? std::stoi(argv[4]) : 60;

    if (!glfwInit()) return 1;
    glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    GLFWwindow* window = glfwCreateWindow(64, 64, "dmabuf-proof", nullptr, nullptr);
    if (!window) return 1;
    glfwMakeContextCurrent(window);
    glewExperimental = GL_TRUE;
    const GLenum glew = glewInit();
    std::fprintf(stderr, "glew: %s\n", reinterpret_cast<const char*>(glewGetErrorString(glew)));
    if (!glGenFramebuffers) return 1;

    anispaper::DmabufRing ring;
    std::vector<anispaper::dmabuf::Buffer> buffers;
    if (!ring.initialize(width, height, buffers)) {
        std::fprintf(stderr, "dmabuf export unavailable\n");
        return 2;
    }
    std::fprintf(stderr, "exported %zu buffers fourcc=0x%x planes=%u modifier=0x%llx\n",
                 buffers.size(), buffers[0].info.fourcc, buffers[0].info.planes,
                 static_cast<unsigned long long>(buffers[0].info.modifier));
    anispaper::dmabuf::Server server;
    if (!server.listen(anispaper::dmabuf::socketPath(name))) return 1;
    server.setBuffers(std::move(buffers));

    const auto start = std::chrono::steady_clock::now();
    auto next = start;
    uint64_t frame = 0, published = 0, dropped = 0;
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds)) {
        next += std::chrono::microseconds(16667);
        server.service();
        const int slot = server.acquire();
        ++frame;
        if (slot < 0) {
            ++dropped;
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, ring.fbo[slot]);
            glViewport(0, 0, width, height);
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0.05f, 0.08f, 0.14f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            glEnable(GL_SCISSOR_TEST);
            const auto box = [](int x, int y, int w, int h, float r, float g, float b) {
                glScissor(x, y, w, h);
                glClearColor(r, g, b, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
            };
            // Row 0 is the top of the picture on the consumer side.
            box(0, 0, 200, 200, 1.0f, 0.0f, 0.0f);                            // top-left red
            box(width - 200, height - 200, 200, 200, 0.0f, 0.0f, 1.0f);       // bottom-right blue
            box(static_cast<int>(frame * 12 % (width - 80)), 0, 80, height,    // moving bar
                1.0f, 0.82f, 0.0f);
            glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glFlush();
            server.publish(static_cast<uint32_t>(slot), ++published);
        }
        if (frame % 300 == 0) {
            std::fprintf(stderr, "published=%llu dropped=%llu cpuNeeded=%d\n",
                         static_cast<unsigned long long>(published),
                         static_cast<unsigned long long>(dropped), server.cpuNeeded());
        }
        std::this_thread::sleep_until(next);
    }
    server.close();
    glfwTerminate();
    return 0;
}
