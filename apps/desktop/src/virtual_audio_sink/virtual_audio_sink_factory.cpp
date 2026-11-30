/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "virtual_audio_sink_factory.h"

#if defined(_WIN32)
#include "platform/windows/virtual_audio_sink/virtual_audio_sink_wasapi.h"
#endif

namespace crossdesk {
namespace {

// Stand-in for platforms where a cable sink does not exist yet. Callers treat
// it exactly like a Windows machine with no cable installed, so no code has to
// special-case the platform.
class UnavailableVirtualAudioSink : public VirtualAudioSink {
 public:
  int Init() override { return -1; }
  int Destroy() override { return 0; }
  int Start() override { return -1; }
  int Stop() override { return 0; }
  int Write(const unsigned char*, size_t) override { return -1; }
  VirtualAudioSinkStatus Status() const override { return {}; }
};

}  // namespace

VirtualAudioSink* VirtualAudioSinkFactory::Create() {
#if defined(_WIN32)
  return new VirtualAudioSinkWasapi();
#else
  return new UnavailableVirtualAudioSink();
#endif
}

}  // namespace crossdesk
