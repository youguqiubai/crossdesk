/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 *
 * Console probe for the virtual audio cable sink.
 *
 *   virtual_audio_sink_probe            report whether a cable was found
 *   virtual_audio_sink_probe --tone 5   stream a 440 Hz tone for 5 seconds
 *
 * The tone path exists so the whole chain can be verified without a controller
 * attached: start the tone, then record from the cable's paired capture device
 * with any recorder and look at the waveform.
 */

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "virtual_audio_sink/virtual_audio_sink.h"
#include "virtual_audio_sink/virtual_audio_sink_factory.h"

namespace {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kChunkMs = 10;

void PrintStatus(const char* label, const crossdesk::VirtualAudioSinkStatus& s) {
  std::printf("%s: available=%d running=%d default_output=%d device=\"%s\" "
              "rate=%u channels=%u written=%llu dropped=%llu\n",
              label, s.available ? 1 : 0, s.running ? 1 : 0,
              s.cable_is_default_output ? 1 : 0, s.device_name.c_str(),
              static_cast<unsigned>(s.sample_rate),
              static_cast<unsigned>(s.channels),
              static_cast<unsigned long long>(s.written_bytes),
              static_cast<unsigned long long>(s.dropped_bytes));
}

// 440 Hz sine, stereo, signed 16-bit. Amplitude is deliberately modest so a
// recorder's own gain staging cannot clip the reference tone.
std::vector<int16_t> MakeToneChunk(size_t frames, size_t* phase) {
  std::vector<int16_t> samples(frames * kChannels);
  constexpr double kTwoPi = 6.283185307179586;
  for (size_t frame = 0; frame < frames; ++frame) {
    const double value =
        std::sin(kTwoPi * 440.0 * static_cast<double>(*phase + frame) /
                 static_cast<double>(kSampleRate)) *
        0.2 * 32767.0;
    const int16_t sample = static_cast<int16_t>(value);
    samples[frame * kChannels] = sample;
    samples[frame * kChannels + 1] = sample;
  }
  *phase += frames;
  return samples;
}

}  // namespace

int main(int argc, char** argv) {
  int seconds = 0;
  for (int index = 1; index < argc; ++index) {
    if (std::strcmp(argv[index], "--tone") == 0) {
      seconds = (index + 1 < argc) ? std::atoi(argv[index + 1]) : 5;
      if (seconds <= 0) seconds = 5;
    }
  }

  crossdesk::VirtualAudioSink* sink =
      crossdesk::VirtualAudioSinkFactory::Create();
  if (sink == nullptr) {
    std::printf("sink: factory returned null\n");
    return 2;
  }

  const int init = sink->Init();
  PrintStatus("after Init", sink->Status());
  if (init != 0) {
    std::printf(
        "No virtual cable render endpoint was found.\n"
        "Install VB-CABLE (or an equivalent cable), then run this probe "
        "again.\n");
    sink->Destroy();
    delete sink;
    return 2;
  }

  if (seconds == 0) {
    std::printf("Pass --tone <seconds> to stream a test tone.\n");
    sink->Destroy();
    delete sink;
    return 0;
  }

  if (sink->Start() != 0) {
    std::printf("sink Start failed\n");
    sink->Destroy();
    delete sink;
    return 3;
  }
  PrintStatus("after Start", sink->Status());
  std::printf("Streaming 440 Hz for %d s; record the cable's capture side "
              "now.\n",
              seconds);

  const size_t frames_per_chunk =
      static_cast<size_t>(kSampleRate) * kChunkMs / 1000;
  size_t phase = 0;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < deadline) {
    const auto chunk = MakeToneChunk(frames_per_chunk, &phase);
    sink->Write(reinterpret_cast<const unsigned char*>(chunk.data()),
                chunk.size() * sizeof(int16_t));
    // Pace the feed like the network would, so the ring's back-pressure path
    // is exercised rather than being filled in one burst.
    std::this_thread::sleep_for(std::chrono::milliseconds(kChunkMs));
  }

  sink->Stop();
  PrintStatus("after Stop", sink->Status());
  sink->Destroy();
  delete sink;
  return 0;
}
