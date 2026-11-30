/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIRTUAL_AUDIO_SINK_WASAPI_H_
#define _VIRTUAL_AUDIO_SINK_WASAPI_H_

#include <memory>

#include "virtual_audio_sink/virtual_audio_sink.h"

namespace crossdesk {

// Feeds a virtual audio cable the user installed (VB-CABLE and similar).
//
// Discovery and streaming run on separate threads on purpose: the device is
// opened inside the feeder thread so no COM interface pointer ever crosses an
// apartment boundary, and a stalled cable can never block the network thread
// that calls Write().
class VirtualAudioSinkWasapi : public VirtualAudioSink {
 public:
  VirtualAudioSinkWasapi();
  ~VirtualAudioSinkWasapi() override;

  VirtualAudioSinkWasapi(const VirtualAudioSinkWasapi&) = delete;
  VirtualAudioSinkWasapi& operator=(const VirtualAudioSinkWasapi&) = delete;

  int Init() override;
  int Destroy() override;
  int Start() override;
  int Stop() override;
  int Write(const unsigned char* data, size_t size) override;
  VirtualAudioSinkStatus Status() const override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  // Discovery shared by Init() and Start(). Callers must already hold the
  // lifecycle lock, which is why this is not simply Init(): Init() takes the
  // same non-recursive lock and calling it from Start() would deadlock.
  int EnsureDeviceLocked();
};

}  // namespace crossdesk

#endif
