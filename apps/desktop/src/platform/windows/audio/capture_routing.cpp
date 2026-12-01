#include "capture_routing.h"

#include <windows.h>

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <cwctype>

#include "rd_log.h"

namespace crossdesk {
namespace {

using Microsoft::WRL::ComPtr;

// PKEY_Device_FriendlyName, spelled out here: the SDK header that defines it
// does not survive being included next to mmdeviceapi.h in this toolchain.
const PROPERTYKEY kFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14};

// Undocumented but stable since Windows 7: the object that owns the default
// endpoint policy. There is no public API for changing the default device.
const CLSID CLSID_PolicyConfigClient = {
    0x870af99c,
    0x171d,
    0x4f9e,
    {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

const IID IID_IPolicyConfig = {
    0xf8679f50,
    0x850a,
    0x41cf,
    {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

struct IPolicyConfig : public IUnknown {
  virtual HRESULT GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
  virtual HRESULT GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
  virtual HRESULT ResetDeviceFormat(PCWSTR) = 0;
  virtual HRESULT SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
  virtual HRESULT GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
  virtual HRESULT SetProcessingPeriod(PCWSTR, PINT64) = 0;
  virtual HRESULT GetShareMode(PCWSTR, void*) = 0;
  virtual HRESULT SetShareMode(PCWSTR, void*) = 0;
  virtual HRESULT GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
  virtual HRESULT SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
  virtual HRESULT SetDefaultEndpoint(PCWSTR, ERole) = 0;
  virtual HRESULT SetEndpointVisibility(PCWSTR, INT) = 0;
};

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

std::string ToUtf8(const std::wstring& value) {
  if (value.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                       static_cast<int>(value.size()), nullptr,
                                       0, nullptr, nullptr);
  std::string out(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                      out.data(), size, nullptr, nullptr);
  return out;
}

std::wstring FriendlyName(IMMDevice* device) {
  ComPtr<IPropertyStore> store;
  if (FAILED(device->OpenPropertyStore(STGM_READ, store.GetAddressOf()))) {
    return {};
  }
  PROPVARIANT value{};
  PropVariantInit(&value);
  std::wstring name;
  if (SUCCEEDED(store->GetValue(kFriendlyName, &value)) &&
      value.vt == VT_LPWSTR && value.pwszVal) {
    name = value.pwszVal;
  }
  PropVariantClear(&value);
  return name;
}

std::wstring Lower(std::wstring value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return value;
}

}  // namespace

std::wstring CaptureRouting::FindCaptureEndpoint(const char* hint) {
  if (hint == nullptr || *hint == '\0') return {};
  ComApartment com;
  if (!com.usable()) return {};

  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.GetAddressOf())))) {
    return {};
  }
  ComPtr<IMMDeviceCollection> collection;
  if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE,
                                            collection.GetAddressOf()))) {
    return {};
  }
  UINT count = 0;
  if (FAILED(collection->GetCount(&count))) return {};

  const std::wstring wanted = Lower(std::wstring(hint, hint + strlen(hint)));
  for (UINT index = 0; index < count; ++index) {
    ComPtr<IMMDevice> device;
    if (FAILED(collection->Item(index, device.GetAddressOf()))) continue;
    const std::wstring name = FriendlyName(device.Get());
    if (name.empty() || Lower(name).find(wanted) == std::wstring::npos) continue;
    LPWSTR id = nullptr;
    if (FAILED(device->GetId(&id)) || id == nullptr) continue;
    const std::wstring result = id;
    CoTaskMemFree(id);
    return result;
  }
  return {};
}

std::wstring CaptureRouting::DefaultEndpoint() {
  ComApartment com;
  if (!com.usable()) return {};
  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.GetAddressOf())))) {
    return {};
  }
  ComPtr<IMMDevice> device;
  if (FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole,
                                                 device.GetAddressOf()))) {
    return {};
  }
  LPWSTR id = nullptr;
  if (FAILED(device->GetId(&id)) || id == nullptr) return {};
  std::wstring result = id;
  CoTaskMemFree(id);
  return result;
}

std::wstring CaptureRouting::GuessPhysicalEndpoint() {
  ComApartment com;
  if (!com.usable()) return {};

  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.GetAddressOf())))) {
    return {};
  }
  ComPtr<IMMDeviceCollection> collection;
  if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE,
                                            collection.GetAddressOf()))) {
    return {};
  }
  UINT count = 0;
  if (FAILED(collection->GetCount(&count))) return {};

  std::wstring fallback;
  for (UINT index = 0; index < count; ++index) {
    ComPtr<IMMDevice> device;
    if (FAILED(collection->Item(index, device.GetAddressOf()))) continue;
    const std::wstring name = Lower(FriendlyName(device.Get()));
    // Virtual cables are the one thing that must not be restored: pointing the
    // default back at a cable is what makes a working mic look broken.
    if (name.find(L"cable") != std::wstring::npos ||
        name.find(L"voicemeeter") != std::wstring::npos ||
        name.find(L"virtual") != std::wstring::npos) {
      continue;
    }
    LPWSTR id = nullptr;
    if (FAILED(device->GetId(&id)) || id == nullptr) continue;
    std::wstring candidate = id;
    CoTaskMemFree(id);
    if (fallback.empty()) fallback = candidate;
    if (name.find(L"麦克风") != std::wstring::npos ||
        name.find(L"microphone") != std::wstring::npos ||
        name.find(L"mic") != std::wstring::npos) {
      return candidate;
    }
  }
  return fallback;
}

bool CaptureRouting::SetDefaultEndpoint(const std::wstring& id) {
  if (id.empty()) return false;
  ComApartment com;
  if (!com.usable()) return false;

  ComPtr<IPolicyConfig> policy;
  if (FAILED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL,
                              IID_IPolicyConfig,
                              reinterpret_cast<void**>(policy.GetAddressOf())))) {
    LOG_ERROR("Capture routing: policy config unavailable");
    return false;
  }

  const ERole roles[] = {eConsole, eMultimedia, eCommunications};
  bool all = true;
  for (ERole role : roles) {
    const HRESULT hr = policy->SetDefaultEndpoint(id.c_str(), role);
    if (FAILED(hr)) {
      LOG_WARN("Capture routing: set default role {} failed, hr=0x{:08x}",
               static_cast<int>(role), static_cast<unsigned>(hr));
      all = false;
    }
  }
  return all;
}

bool CaptureRouting::AnyActiveSession(const std::wstring& id) {
  if (id.empty()) return false;
  ComApartment com;
  if (!com.usable()) return false;

  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.GetAddressOf())))) {
    return false;
  }
  ComPtr<IMMDevice> device;
  if (FAILED(enumerator->GetDevice(id.c_str(), device.GetAddressOf()))) {
    return false;
  }
  ComPtr<IAudioSessionManager2> manager;
  if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL,
                              nullptr,
                              reinterpret_cast<void**>(manager.GetAddressOf())))) {
    return false;
  }
  ComPtr<IAudioSessionEnumerator> sessions;
  if (FAILED(manager->GetSessionEnumerator(sessions.GetAddressOf()))) {
    return false;
  }
  int count = 0;
  if (FAILED(sessions->GetCount(&count))) return false;
  for (int index = 0; index < count; ++index) {
    ComPtr<IAudioSessionControl> control;
    if (FAILED(sessions->GetSession(index, control.GetAddressOf()))) continue;
    AudioSessionState state = AudioSessionStateInactive;
    if (FAILED(control->GetState(&state))) continue;
    if (state == AudioSessionStateActive) return true;
  }
  return false;
}

}  // namespace crossdesk
