#ifndef _CAPTURE_ROUTING_H_
#define _CAPTURE_ROUTING_H_

#include <string>

namespace crossdesk {

// Repoints the default recording device at the virtual cable so applications
// that start recording later pick the controller's voice up without the user
// choosing a device by hand. Everything here is Windows-only and returns false
// rather than throwing when the audio stack refuses.
class CaptureRouting {
 public:
  // Endpoint id of a capture device whose friendly name contains `hint`
  // (case-insensitive). Empty when nothing matches.
  static std::wstring FindCaptureEndpoint(const char* hint);

  // Console default capture endpoint. Empty on failure.
  static std::wstring DefaultEndpoint();

  // Points console, multimedia and communications roles at `id`. All three are
  // needed: voice applications ask for the communications role specifically.
  static bool SetDefaultEndpoint(const std::wstring& id);

  // True while at least one program holds an active capture session on `id`,
  // which is how "the user pressed the microphone button in some app" is
  // detected.
  static bool AnyActiveSession(const std::wstring& id);
};

}  // namespace crossdesk

#endif
