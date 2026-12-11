#include "audio_spectrum.h"

#include <pulse/pulseaudio.h>

#include <kiss_fftr.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <string>

namespace {

constexpr int kRate = 44100;
constexpr int kFrames = 1024;  // one analysis window, as the scene engine's
constexpr int kStaleUpdates = 6;
constexpr double kPi = std::numbers::pi;

void logSilence(const char *why) {
  static bool logged = false;
  if (logged) return;
  logged = true;
  std::fprintf(stderr, "ALTPAPER_AUDIO %s: the page hears silence\n", why);
}

}  // namespace

// shortcut: a restarted sound server is only picked up by the next capture
// (pause and resume, or a reload); reconnect here if that proves a nuisance.
struct AudioSpectrum::Capture {
  pa_mainloop *loop = nullptr;
  pa_context *context = nullptr;
  pa_stream *stream = nullptr;
  std::string monitor;
  std::array<float, kFrames * 2> samples{};  // the latest window, interleaved
  int quiet = kStaleUpdates;                 // updates since sound last arrived
  kiss_fftr_cfg fft = kiss_fftr_alloc(kFrames, 0, nullptr, nullptr);

  Capture() {
    // ALTPAPER_FAKE_AUDIO="<left Hz>,<right Hz>": a test tone instead of capture.
    if (const char *fake = std::getenv("ALTPAPER_FAKE_AUDIO")) {
      double hz[2] = {};
      std::sscanf(fake, "%lf,%lf", &hz[0], &hz[1]);
      for (int i = 0; i < kFrames * 2; ++i) {
        samples[i] = static_cast<float>(0.05 * std::sin(2 * kPi * hz[i % 2] * (i / 2) / kRate));
      }
      quiet = 0;
      return;
    }
    loop = pa_mainloop_new();
    context = pa_context_new(pa_mainloop_get_api(loop), "Altpaper Engine");
    pa_context_set_state_callback(context, &Capture::onContext, this);
    if (pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
      logSilence("PulseAudio unavailable");
    }
  }

  ~Capture() {
    dropStream();
    if (context) {
      pa_context_set_state_callback(context, nullptr, nullptr);
      pa_context_set_subscribe_callback(context, nullptr, nullptr);
      pa_context_disconnect(context);
      pa_context_unref(context);
    }
    if (loop) pa_mainloop_free(loop);
    kiss_fftr_free(fft);
  }

  void dropStream() {
    if (!stream) return;
    pa_stream_set_read_callback(stream, nullptr, nullptr);
    pa_stream_set_state_callback(stream, nullptr, nullptr);
    pa_stream_disconnect(stream);
    pa_stream_unref(stream);
    stream = nullptr;
  }

  void poll() {
    if (!loop) return;  // the test tone stays
    ++quiet;
    for (int i = 0; i < 100 && pa_mainloop_iterate(loop, 0, nullptr) > 0; ++i) {
    }
  }

  void queryServer() {
    if (pa_operation *op = pa_context_get_server_info(context, &Capture::onServer, this)) {
      pa_operation_unref(op);
    }
  }

  static void onContext(pa_context *context, void *data) {
    auto *self = static_cast<Capture *>(data);
    switch (pa_context_get_state(context)) {
      case PA_CONTEXT_READY: {
        // A new default output moves the capture along.
        pa_context_set_subscribe_callback(
            context,
            [](pa_context *, pa_subscription_event_type_t, uint32_t, void *capture) {
              static_cast<Capture *>(capture)->queryServer();
            },
            self);
        const auto mask = static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SERVER |
                                                              PA_SUBSCRIPTION_MASK_SINK);
        if (pa_operation *op = pa_context_subscribe(context, mask, nullptr, nullptr)) {
          pa_operation_unref(op);
        }
        self->queryServer();
        break;
      }
      case PA_CONTEXT_FAILED:
        logSilence("PulseAudio unavailable");
        break;
      default:
        break;
    }
  }

  static void onServer(pa_context *context, const pa_server_info *info, void *data) {
    auto *self = static_cast<Capture *>(data);
    if (!info || !info->default_sink_name) return;
    const std::string monitor = std::string(info->default_sink_name) + ".monitor";
    if (self->stream) {
      const pa_stream_state_t state = pa_stream_get_state(self->stream);
      // Not to be disconnected before it is ready; onStream asks again then.
      if (state == PA_STREAM_CREATING) return;
      if (state == PA_STREAM_READY && monitor == self->monitor) return;
    }
    self->dropStream();
    self->monitor = monitor;
    const pa_sample_spec spec{PA_SAMPLE_FLOAT32NE, kRate, 2};
    self->stream = pa_stream_new(context, "Wallpaper audio visualiser", &spec, nullptr);
    if (!self->stream) return;
    pa_stream_set_read_callback(self->stream, &Capture::onData, self);
    pa_stream_set_state_callback(self->stream, &Capture::onStream, self);
    pa_buffer_attr attr;
    attr.maxlength = attr.tlength = attr.prebuf = attr.minreq = static_cast<uint32_t>(-1);
    attr.fragsize = static_cast<uint32_t>(pa_bytes_per_second(&spec) / 30);
    // DONT_MOVE: losing the output must never move the capture to a microphone.
    // Not DONT_INHIBIT_AUTO_SUSPEND: on an idle output such a stream is not
    // created until something plays, and would miss a change of output.
    const auto flags =
        static_cast<pa_stream_flags_t>(PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_MOVE);
    if (pa_stream_connect_record(self->stream, monitor.c_str(), &attr, flags) < 0) {
      logSilence("capture failed");
    }
  }

  static void onStream(pa_stream *stream, void *data) {
    switch (pa_stream_get_state(stream)) {
      case PA_STREAM_READY:  // the default output may have changed meanwhile
        static_cast<Capture *>(data)->queryServer();
        break;
      case PA_STREAM_FAILED:  // refused, or its output is gone
        logSilence("capture failed");
        break;
      default:
        break;
    }
  }

  static void onData(pa_stream *stream, size_t, void *data) {
    auto *self = static_cast<Capture *>(data);
    while (pa_stream_readable_size(stream) > 0) {
      const void *chunk = nullptr;
      size_t bytes = 0;
      if (pa_stream_peek(stream, &chunk, &bytes) < 0 || bytes == 0) return;
      if (chunk) {  // null with a size is a hole: dropped unread
        auto &window = self->samples;
        const auto *in = static_cast<const float *>(chunk);
        const size_t count = std::min(bytes / sizeof(float), window.size());
        std::copy(window.begin() + count, window.end(), window.begin());
        std::copy_n(in + bytes / sizeof(float) - count, count, window.end() - count);
        self->quiet = 0;
      }
      pa_stream_drop(stream);
    }
  }
};

AudioSpectrum::AudioSpectrum() : capture_(std::make_unique<Capture>()) {}

AudioSpectrum::~AudioSpectrum() = default;

// The scaling is the scene engine's (PulseAudioPlaybackRecorder), so scenes and
// web pages react alike: bands cover the lowest 5.5 kHz, highs are boosted and
// a value moves at most 0.3 per update.  A Hann window is added so a tone does
// not smear over every band.
const AudioSpectrum::Bands &AudioSpectrum::update() {
  capture_->poll();
  const bool heard = capture_->quiet < kStaleUpdates;
  std::array<kiss_fft_scalar, kFrames> in;
  std::array<kiss_fft_cpx, kFrames / 2 + 1> out;
  for (int channel = 0; channel < 2; ++channel) {
    for (int i = 0; i < kFrames; ++i) {
      const double hann = 1.0 - std::cos(2 * kPi * i / kFrames);  // mean 1
      in[i] = heard ? static_cast<float>(capture_->samples[i * 2 + channel] * hann) : 0.0f;
    }
    kiss_fftr(capture_->fft, in.data(), out.data());
    for (int band = 0; band < 64; ++band) {
      float power = 0.0f;  // two bins a band, from the first above DC
      for (int bin = band * 2 + 1; bin <= band * 2 + 2; ++bin) {
        power = std::max(power, out[bin].r * out[bin].r + out[bin].i * out[bin].i);
      }
      const double boost = 2.0 - std::exp(0.5 - band / 63.0);
      const float target =
          power > 1.0f
              ? static_cast<float>(std::min(1.0, 0.35 * std::log10(power) * boost))
              : 0.0f;
      float &value = bands_[channel * 64 + band];
      value += std::clamp(target - value, -0.3f, 0.3f);
    }
  }
  return bands_;
}
