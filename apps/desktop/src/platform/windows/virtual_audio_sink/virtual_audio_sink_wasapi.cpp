/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "virtual_audio_sink_wasapi.h"

#include <windows.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rd_log.h"

namespace crossdesk {

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kBitsPerSample = 16;
constexpr int kBlockAlign = kChannels * kBitsPerSample / 8;
// 400 ms of slack absorbs network jitter; anything beyond that is stale voice
// and gets dropped rather than accumulating delay.
constexpr size_t kRingCapacity = static_cast<size_t>(kSampleRate) * kBlockAlign * 4 / 10;

// PKEY_Device_FriendlyName, spelled out locally. Pulling the header in would
// drag a link dependency on the property-key definitions for a single key.
const PROPERTYKEY kFriendlyNameKey = {
    {0xa45c254e,
     0xdf1c,
     0x4efd,
     {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14};

// Names are matched case-insensitively. The list covers VB-CABLE's standard and
// A/B variants, VoiceMeeter's virtual inputs and Virtual Audio Cable.
bool LooksLikeVirtualCable(const std::wstring& name) {
  if (name.empty()) return false;
  std::wstring lower = name;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
  static const wchar_t* const kHints[] = {
      L"cable input",   L"cable-a input",      L"cable-b input",
      L"voicemeeter input", L"voicemeeter vaio", L"virtual audio cable",
      L"virtual cable", L"vb-audio",
  };
  for (const wchar_t* hint : kHints) {
    if (lower.find(hint) != std::wstring::npos) return true;
  }
  // Fallback for cables with a custom name: a render endpoint is only the
  // feeding half of the pair, so "output" excludes the recording side.
  return lower.find(L"cable") != std::wstring::npos &&
         lower.find(L"output") == std::wstring::npos;
}

std::string Utf8FromWide(const std::wstring& value) {
  if (value.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(),
                                       static_cast<int>(value.size()), nullptr,
                                       0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string result(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()),
                      result.data(), size, nullptr, nullptr);
  return result;
}

// COM is initialised on both the caller thread (discovery) and the feeder
// thread (streaming). Either may already be initialised in another apartment,
// which is reported as RPC_E_CHANGED_MODE and is not a failure for us.
class ComApartment {
 public:
  ComApartment() {
    result_ = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    usable_ = SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE;
  }
  ~ComApartment() {
    if (SUCCEEDED(result_)) CoUninitialize();
  }
  bool usable() const { return usable_; }

 private:
  HRESULT result_ = E_FAIL;
  bool usable_ = false;
};

// Finds the first render endpoint that looks like a virtual cable. Returns the
// persistent device id, not an interface pointer: the feeder thread reopens it
// by id so nothing is shared across apartments.
bool FindCableDevice(std::wstring* device_id, std::wstring* device_name) {
  ComApartment com;
  if (!com.usable()) return false;

  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.GetAddressOf())))) {
    return false;
  }
  ComPtr<IMMDeviceCollection> collection;
  if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE,
                                            collection.GetAddressOf()))) {
    return false;
  }
  UINT count = 0;
  if (FAILED(collection->GetCount(&count))) return false;

  for (UINT index = 0; index < count; ++index) {
    ComPtr<IMMDevice> device;
    if (FAILED(collection->Item(index, device.GetAddressOf()))) continue;

    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.GetAddressOf()))) {
      continue;
    }
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring friendly;
    if (SUCCEEDED(store->GetValue(kFriendlyNameKey, &value)) &&
        value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
      friendly = value.pwszVal;
    }
    PropVariantClear(&value);

    if (!LooksLikeVirtualCable(friendly)) continue;

    LPWSTR id = nullptr;
    if (FAILED(device->GetId(&id)) || id == nullptr) continue;
    *device_id = id;
    *device_name = friendly;
    CoTaskMemFree(id);
    return true;
  }
  return false;
}

}  // namespace

// A cable installs itself as the default playback device, which sends every
// system sound into the cable and leaves the speakers silent. Detecting it here
// lets the app explain the symptom instead of letting the user think audio
// broke.
bool IsDefaultRenderDevice(const std::wstring& device_id) {
  ComApartment com;
  if (!com.usable()) return false;
  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.GetAddressOf())))) {
    return false;
  }
  ComPtr<IMMDevice> device;
  if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole,
                                                 device.GetAddressOf()))) {
    return false;
  }
  LPWSTR id = nullptr;
  if (FAILED(device->GetId(&id)) || id == nullptr) return false;
  const bool same = device_id == id;
  CoTaskMemFree(id);
  return same;
}

struct VirtualAudioSinkWasapi::Impl {
  std::wstring device_id;
  std::wstring device_name;
  std::string device_name_utf8;

  ByteRing ring;
  std::thread feeder;
  std::atomic<bool> stop{false};
  std::atomic<bool> available{false};
  std::atomic<bool> running{false};
  std::atomic<bool> cable_is_default_output{false};
  std::atomic<uint64_t> written{0};
  std::atomic<uint64_t> dropped{0};

  // Serialises Start/Stop/Destroy against each other. The feeder thread never
  // takes it, so a stuck device cannot deadlock shutdown beyond the join.
  std::mutex lifecycle;

  void Run();
};

void VirtualAudioSinkWasapi::Impl::Run() {
  ComApartment com;
  if (!com.usable()) {
    LOG_WARN("Virtual audio sink: COM unavailable in feeder thread");
    running = false;
    return;
  }

  ComPtr<IMMDeviceEnumerator> enumerator;
  ComPtr<IMMDevice> device;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioRenderClient> render;
  HANDLE audio_event = nullptr;

  auto release_all = [&]() {
    if (client) client->Stop();
    if (audio_event != nullptr) {
      CloseHandle(audio_event);
      audio_event = nullptr;
    }
    render.Reset();
    client.Reset();
    device.Reset();
    enumerator.Reset();
  };

  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.GetAddressOf())))) {
    LOG_WARN("Virtual audio sink: enumerator creation failed");
    running = false;
    return;
  }
  if (FAILED(enumerator->GetDevice(device_id.c_str(),
                                   device.GetAddressOf()))) {
    LOG_WARN("Virtual audio sink: device disappeared before streaming");
    running = false;
    return;
  }
  if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(
                                  client.GetAddressOf())))) {
    LOG_WARN("Virtual audio sink: IAudioClient activation failed");
    running = false;
    return;
  }

  WAVEFORMATEX format{};
  format.wFormatTag = WAVE_FORMAT_PCM;
  format.nChannels = static_cast<WORD>(kChannels);
  format.nSamplesPerSec = kSampleRate;
  format.wBitsPerSample = static_cast<WORD>(kBitsPerSample);
  format.nBlockAlign = static_cast<WORD>(kBlockAlign);
  format.nAvgBytesPerSec = kSampleRate * kBlockAlign;
  format.cbSize = 0;

  // The controller always sends 48 kHz stereo s16. Asking the engine to
  // convert keeps the cable's own format out of our code: whatever the user
  // configured, the mixer resamples for us.
  const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                      AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
  // Size the device buffer from the engine period instead of a fixed number: a
  // shared-mode buffer that is too large adds delay to every syllable, and one
  // that is too small underruns whenever the network hiccups.
  REFERENCE_TIME default_period = 0;
  REFERENCE_TIME min_period = 0;
  if (FAILED(client->GetDevicePeriod(&default_period, &min_period)) ||
      default_period <= 0) {
    default_period = 100000;  // 10 ms, the value every engine uses in practice
  }
  const REFERENCE_TIME duration = default_period * 3;
  const HRESULT init = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                                          duration, 0, &format, nullptr);
  if (FAILED(init)) {
    LOG_WARN("Virtual audio sink: Initialize failed, hr=0x{:08x}",
             static_cast<unsigned>(init));
    running = false;
    return;
  }

  audio_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (audio_event == nullptr || FAILED(client->SetEventHandle(audio_event)) ||
      FAILED(client->GetService(__uuidof(IAudioRenderClient),
                                reinterpret_cast<void**>(
                                    render.GetAddressOf())))) {
    LOG_WARN("Virtual audio sink: render client setup failed");
    release_all();
    running = false;
    return;
  }

  UINT32 buffer_frames = 0;
  if (FAILED(client->GetBufferSize(&buffer_frames)) || buffer_frames == 0) {
    LOG_WARN("Virtual audio sink: buffer size unavailable");
    release_all();
    running = false;
    return;
  }

  if (FAILED(client->Start())) {
    LOG_WARN("Virtual audio sink: Start failed");
    release_all();
    running = false;
    return;
  }

  LOG_INFO("Virtual audio sink streaming to '{}' ({} frames)",
           device_name_utf8, buffer_frames);

  while (!stop.load(std::memory_order_relaxed)) {
    // A timeout keeps the loop responsive to Stop() even if the cable stops
    // signalling, which some virtual drivers do when no application records.
    WaitForSingleObject(audio_event, 100);
    if (stop.load(std::memory_order_relaxed)) break;

    UINT32 padding = 0;
    if (FAILED(client->GetCurrentPadding(&padding))) break;
    const UINT32 available = buffer_frames - std::min(padding, buffer_frames);
    if (available == 0) continue;

    BYTE* buffer = nullptr;
    if (FAILED(render->GetBuffer(available, &buffer)) || buffer == nullptr) {
      break;
    }
    const size_t bytes = static_cast<size_t>(available) * kBlockAlign;
    const size_t copied = ring.Read(buffer, bytes);
    // Underrun means the network has not delivered yet. Silence is valid
    // audio; leaving the buffer unwritten would play whatever was there.
    if (copied < bytes) std::memset(buffer + copied, 0, bytes - copied);
    render->ReleaseBuffer(available, 0);
    written += copied;
  }

  release_all();
  running = false;
  LOG_INFO("Virtual audio sink stopped: written={} dropped={}",
           static_cast<unsigned long long>(written.load()),
           static_cast<unsigned long long>(dropped.load()));
}

VirtualAudioSinkWasapi::VirtualAudioSinkWasapi() : impl_(new Impl) {}

VirtualAudioSinkWasapi::~VirtualAudioSinkWasapi() { Destroy(); }

int VirtualAudioSinkWasapi::EnsureDeviceLocked() {
  if (impl_->available.load() && !impl_->device_id.empty()) return 0;
  std::wstring id;
  std::wstring name;
  if (!FindCableDevice(&id, &name)) {
    impl_->available = false;
    impl_->cable_is_default_output = false;
    impl_->device_id.clear();
    impl_->device_name.clear();
    impl_->device_name_utf8.clear();
    LOG_INFO("Virtual audio sink: no virtual cable found");
    return -1;
  }
  impl_->device_id = std::move(id);
  impl_->device_name = std::move(name);
  impl_->device_name_utf8 = Utf8FromWide(impl_->device_name);
  impl_->available = true;
  impl_->cable_is_default_output = IsDefaultRenderDevice(impl_->device_id);
  LOG_INFO("Virtual audio sink: using '{}'", impl_->device_name_utf8);
  if (impl_->cable_is_default_output.load()) {
    LOG_WARN(
        "Virtual audio sink: '{}' is the default playback device, so system "
        "sound no longer reaches the speakers; set the default output back to "
        "the real device",
        impl_->device_name_utf8);
  }
  return 0;
}

int VirtualAudioSinkWasapi::Init() {
  std::lock_guard<std::mutex> lock(impl_->lifecycle);
  if (impl_->running.load()) return 0;
  return EnsureDeviceLocked();
}

int VirtualAudioSinkWasapi::Start() {
  std::lock_guard<std::mutex> lock(impl_->lifecycle);
  if (impl_->running.load()) return 0;
  if (EnsureDeviceLocked() != 0) return -1;
  // A previous session can end on its own (the cable disappeared, the device
  // was reconfigured). Its thread object must be reaped before the slot is
  // reused, otherwise assigning to a joinable std::thread terminates.
  if (impl_->feeder.joinable()) impl_->feeder.join();
  impl_->ring.Reset(kRingCapacity);
  impl_->stop = false;
  impl_->running = true;
  impl_->feeder = std::thread([this] { impl_->Run(); });
  return 0;
}

int VirtualAudioSinkWasapi::Stop() {
  {
    std::lock_guard<std::mutex> lock(impl_->lifecycle);
    if (!impl_->running.load() && !impl_->feeder.joinable()) return 0;
    impl_->stop = true;
    if (impl_->feeder.joinable()) impl_->feeder.join();
    impl_->running = false;
    impl_->ring.Reset(0);
  }
  return 0;
}

int VirtualAudioSinkWasapi::Destroy() {
  Stop();
  std::lock_guard<std::mutex> lock(impl_->lifecycle);
  impl_->available = false;
  impl_->device_id.clear();
  impl_->device_name.clear();
  impl_->device_name_utf8.clear();
  return 0;
}

int VirtualAudioSinkWasapi::Write(const unsigned char* data, size_t size) {
  if (data == nullptr || size == 0) return 0;
  if (!impl_->running.load(std::memory_order_relaxed)) return -1;
  uint64_t dropped = 0;
  impl_->ring.Write(data, size, &dropped);
  if (dropped != 0) impl_->dropped += dropped;
  return 0;
}

VirtualAudioSinkStatus VirtualAudioSinkWasapi::Status() const {
  VirtualAudioSinkStatus status;
  status.available = impl_->available.load();
  status.running = impl_->running.load();
  status.device_name = impl_->device_name_utf8;
  status.cable_is_default_output = impl_->cable_is_default_output.load();
  status.sample_rate = status.running ? kSampleRate : 0;
  status.channels = status.running ? kChannels : 0;
  status.written_bytes = impl_->written.load();
  status.dropped_bytes = impl_->dropped.load();
  return status;
}

}  // namespace crossdesk
