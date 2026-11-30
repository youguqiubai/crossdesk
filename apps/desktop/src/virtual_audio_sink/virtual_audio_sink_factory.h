/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIRTUAL_AUDIO_SINK_FACTORY_H_
#define _VIRTUAL_AUDIO_SINK_FACTORY_H_

#include "virtual_audio_sink.h"

namespace crossdesk {

class VirtualAudioSinkFactory {
 public:
  // Never returns null. Platforms without an implementation return an object
  // whose Init() fails and whose Status().available stays false, so callers
  // do not need to special-case them.
  static VirtualAudioSink* Create();
};

}  // namespace crossdesk

#endif
