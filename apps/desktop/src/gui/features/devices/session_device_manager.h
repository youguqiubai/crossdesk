/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-09
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _SESSION_DEVICE_MANAGER_H_
#define _SESSION_DEVICE_MANAGER_H_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <remote_action.h>

#include "device_controller.h"
#include "display_info.h"
#include "features/input/captured_keyboard_queue.h"
#include "features/input/remote_mouse_buttons.h"
#include "screen_sharing_power.h"
#include "speaker_capture_controller.h"
#include "virtual_audio_sink/virtual_audio_sink.h"

struct SDL_AudioStream;

namespace crossdesk {

class GuiRuntime;
class DeviceControllerFactory;
class ScreenCapturerFactory;
class ScreenCapturer;
#ifdef _WIN32
class TouchController;
#endif

// Owns media capture/playback and remote input devices for the active GUI
// session. GuiRuntime supplies application intent; this class handles device
// creation, updates and teardown.
class SessionDeviceManager {
public:
  explicit SessionDeviceManager(GuiRuntime &owner);
  ~SessionDeviceManager();

  void Initialize();
  void UpdateInteractions();
  // Call after changing the controller map. UpdateInteractions consumes this
  // notification on the UI thread before reading the map under its mutex.
  void OnControllerConnectionsChanged() {
    cursor_capture_dirty_.store(true, std::memory_order_relaxed);
  }
  void DestroyDevices();
  void DestroyFactories();

  int InitializeScreenCapturer();
  int EnsureCaptureReady();
  int StartScreenCapturer();
  int StopScreenCapturer();
  bool ReleaseRemoteMouseButtons();
  bool ReleaseRemoteMouseButtons(const std::string& remote_id,
                                 unsigned mask = 7);
  template <typename Send>
  InputOutcome ApplyRemoteMouse(const std::string& remote_id, MouseFlag flag,
                                 Send send) {
    return remote_mouse_buttons_.Apply(remote_id, flag, std::move(send));
  }
#ifdef _WIN32
  bool OwnsNativeCursor() const;
  void SetNativeCursorPolicy(bool default_enabled, bool current_enabled);
  std::string SendServiceMouseCommand(int x, int y, int wheel, int flag);
#endif
  // Requests are asynchronous; Stop drains/revokes audio delivery before
  // returning so the connection peer can be destroyed safely.
  void StartSpeakerCapturer();
  void StopSpeakerCapturer();
  int StartMouseController();
  // Returns 1 while background releases are pending. force is only used
  // during final destruction after the input dispatcher has been stopped.
  int StopMouseController(bool force = false);
  int StartKeyboardCapturer();
  int StopKeyboardCapturer();

  int DestroyAudioOutput();
  // Serialized by GuiRuntime::audio_delivery_mutex_. Each peer has its own
  // stream so SDL mixes simultaneous playback and muting clears only that peer.
  // Open the output on the first frame and close it after the last stream ends.
  void ClearAudio(const std::string& remote_id);
  void PushAudio(const std::string& remote_id, const char *data, size_t size);

  // Feeds the controller's microphone into a virtual audio cable the user
  // installed, so host applications can use it as a microphone. Discovery runs
  // once per session on a background thread; until it finishes, frames are
  // dropped rather than stalling the transport thread. A machine without a
  // cable simply never starts.
  void WriteRemoteMic(const char* data, size_t size);
  // Finds the cable without waiting for audio, so the settings page can report
  // the device state before a session exists.
  void EnsureRemoteMicProbed();
  // Stops feeding the cable. Called when the last peer stops needing audio.
  void StopRemoteMic();
  VirtualAudioSinkStatus RemoteMicStatus() const;
  // Whether the controller's voice should also play on the host's speakers.
  // Off means the virtual cable is the only consumer.
  void SetRemoteMicLocalPlayback(bool enabled);
  bool ShouldPlayRemoteAudioLocally() const;
  // True while the host is writing the controller's voice into a cable that is
  // also the default playback device: the loopback capture then contains the
  // controller's own voice, so forwarding it back would echo.
  bool CableLoopsBackToController() const;
#ifdef _WIN32
  // Points the default recording device at the virtual cable while a session is
  // up, and restores it when the session ends. Applications read the default
  // when they start recording, so this has to happen before they do.
  void StartCaptureRouting();
  void StopCaptureRouting();
  // Called from the UI tick: watches the cable for capture sessions to decide
  // whether the controller's microphone should be running at all.
  void PollCaptureUsage();
#endif

  bool SupportsTextInput() const;
  bool SendTextCommand(const std::string& text);
  bool SendKeyboardCommand(int key_code, bool is_down, uint32_t scan_code,
                           bool extended);
  bool SendMouseCommand(const RemoteAction &action, int selected_display);
  // Native touch injection (Windows only). Callers fall back to mouse events
  // when this reports failure.
  bool SendTouchCommand(const Touch &touch, int selected_display);
  int SwitchDisplay(int display_id);
  InputOutcome ResetToInitialDisplay();

  // Snapshot of the capture displays. The UI thread refreshes the list every
  // tick while transport threads build host information and map mouse input
  // from it, so callers get a copy taken under the lock.
  std::vector<DisplayInfo> display_info_list() const;
  // The same snapshot in the wire's host information form.
  std::vector<HostDisplay> host_display_list() const;

private:
  int InitializeAudioOutput();
  unsigned ReleaseMouseButtonMask(unsigned mask);
  void DrainCapturedKeyboardInput();
  bool ShouldSendCapturedFrame(std::chrono::steady_clock::time_point now,
                               int fps);
  bool ShouldCaptureCursor() const;
  bool SyncDisplayInfo();
  void SetDisplayInfoList(std::vector<DisplayInfo> displays);
  void ResetCaptureMetrics();
  uint64_t RecordCaptureCadence(std::chrono::steady_clock::time_point now,
                                int fps, bool from_secure_desktop);

  GuiRuntime &owner_;
  uint32_t output_device_ = 0;
  std::unordered_map<std::string, SDL_AudioStream*> output_streams_;
  std::chrono::steady_clock::time_point next_audio_output_retry_{};
  // Controller microphone feeding a virtual cable. The probe runs once per
  // session because installing the cable mid-session is rare and re-enumerating
  // on every frame would be wasteful.
  //   0 idle, 1 probing, 2 streaming, 3 no cable installed
  std::atomic<int> remote_mic_state_{0};
  std::thread remote_mic_probe_;
  // Guards remote_mic_probe_ only. The probe thread never takes this lock, so
  // it is safe to join while holding it; a single mutex for both the thread
  // and the sink would deadlock against the thread's own final lock.
  mutable std::mutex remote_mic_thread_mutex_;
  mutable std::mutex remote_mic_mutex_;
  mutable std::atomic<bool> loop_guard_logged_{false};
#ifdef _WIN32
  std::wstring saved_capture_endpoint_;
  std::wstring cable_capture_endpoint_;
  bool capture_routed_ = false;
  bool mic_requested_ = false;
  int capture_idle_ticks_ = 0;
  std::chrono::steady_clock::time_point last_capture_poll_{};
#endif
  std::unique_ptr<VirtualAudioSink> remote_mic_sink_;
  std::atomic<bool> remote_mic_local_playback_{true};
  std::atomic<bool> remote_mic_started_{false};
  // Host audio arrives in whatever block size the sound device reports, which
  // is 10 ms on most machines and 20 ms on others. The Opus encoder accepts one
  // frame size only, so blocks are re-cut here.
  std::mutex capture_audio_mutex_;
  std::vector<unsigned char> capture_audio_pending_;
  ScreenCapturerFactory *screen_capturer_factory_ = nullptr;
  ScreenCapturer *screen_capturer_ = nullptr;
  ScreenSharingPower screen_sharing_power_;
  std::atomic<bool> cursor_capture_dirty_{true};
  SpeakerCaptureController speaker_capture_;
  DeviceControllerFactory *device_controller_factory_ = nullptr;
  MouseController *mouse_controller_ = nullptr;
#ifdef _WIN32
  std::unique_ptr<TouchController> touch_controller_;
#endif
  RemoteMouseButtons remote_mouse_buttons_;
  // Input is executed on a worker while the UI starts/stops this controller.
  std::mutex mouse_controller_mutex_;
  KeyboardCapturer *keyboard_capturer_ = nullptr;
  // Guards display_info_list_ (UI thread writes, transport threads read).
  mutable std::mutex display_info_mutex_;
  std::vector<DisplayInfo> display_info_list_;
  size_t registered_display_stream_count_ = 0;
  CapturedKeyboardQueue captured_keyboard_inputs_;
#if defined(_WIN32) || defined(__OHOS__)
  std::chrono::steady_clock::time_point next_keyboard_capture_retry_{};
#endif
#ifdef _WIN32
  std::mutex service_mouse_mutex_;
  unsigned service_mouse_buttons_ = 0;
  int service_mouse_x_ = 0, service_mouse_y_ = 0;
#endif
  std::chrono::steady_clock::time_point last_frame_time_{};
  std::chrono::steady_clock::time_point next_frame_deadline_{};
  std::chrono::steady_clock::time_point next_capture_start_retry_{};
  std::mutex capture_metrics_mutex_;
  uint64_t capture_metrics_generation_ = 0;
  std::chrono::steady_clock::time_point capture_metrics_started_{};
  std::chrono::steady_clock::time_point last_capture_callback_{};
  uint64_t capture_callbacks_ = 0, capture_rate_drops_ = 0;
  uint64_t capture_secure_callbacks_ = 0;
  uint64_t capture_forwarded_ = 0, capture_send_errors_ = 0;
  int64_t capture_max_gap_us_ = 0;
  int64_t capture_send_us_ = 0, capture_max_send_us_ = 0;
  std::string last_video_frame_stream_id_;
  bool invalid_video_stream_id_logged_ = false;
};

} // namespace crossdesk

#endif
