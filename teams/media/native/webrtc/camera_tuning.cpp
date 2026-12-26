// tune_windows_camera() of src/webrtc.cpp in LiveKit's webrtc-sys, unchanged but for the strings: it
// sets the power line filter to 50 Hz and stops the camera from lowering its frame rate in the dark.
#include "shim.h"

#ifdef _WIN32
#include <windows.h>
#include <dshow.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <string>

namespace rt {
namespace {

std::string TuneWindowsCamera(const std::string& target) {
  if (target.empty()) {
    return "no device path";
  }
  using Microsoft::WRL::ComPtr;

  static const GUID kPropSetVidCapVideoProcAmp = {
      0xC6E13360,
      0x30AC,
      0x11d0,
      {0xA1, 0x8C, 0x00, 0xA0, 0xC9, 0x11, 0x89, 0x56}};
  static const GUID kPropSetVidCapCameraControl = {
      0xC6E13370,
      0x30AC,
      0x11d0,
      {0xA1, 0x8C, 0x00, 0xA0, 0xC9, 0x11, 0x89, 0x56}};

  std::wstring wanted;
  int wide_len = MultiByteToWideChar(CP_UTF8, 0, target.data(),
                                     static_cast<int>(target.size()), nullptr,
                                     0);
  if (wide_len > 0) {
    wanted.resize(wide_len);
    MultiByteToWideChar(CP_UTF8, 0, target.data(),
                        static_cast<int>(target.size()), wanted.data(),
                        wide_len);
  }
  auto to_lower = [](std::wstring text) {
    for (wchar_t& ch : text) {
      if (ch >= L'A' && ch <= L'Z') {
        ch = static_cast<wchar_t>(ch - L'A' + L'a');
      }
    }
    return text;
  };
  // MSMF and DirectShow name the same device under different interface
  // class GUIDs ("#{e5323777-...}" vs "#{65e8773d-...}"): compare without it.
  auto without_interface = [](std::wstring path) {
    const size_t cut = path.rfind(L"#{");
    return cut == std::wstring::npos ? path : path.substr(0, cut);
  };
  const std::wstring wanted_lower = without_interface(to_lower(wanted));
  if (wanted_lower.empty()) {
    return "no device path";
  }
  auto hex = [](HRESULT hr) {
    char text[16];
    snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(text);
  };

  HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const bool com_owned = SUCCEEDED(hr_com);
  std::string result = "no matching DirectShow device";

  ComPtr<ICreateDevEnum> dev_enum;
  if (SUCCEEDED(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr,
                                 CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&dev_enum))) &&
      dev_enum) {
    ComPtr<IEnumMoniker> enum_moniker;
    if (SUCCEEDED(dev_enum->CreateClassEnumerator(
            CLSID_VideoInputDeviceCategory, &enum_moniker, 0)) &&
        enum_moniker) {
      ComPtr<IMoniker> moniker;
      ULONG fetched = 0;
      while (enum_moniker->Next(1, &moniker, &fetched) == S_OK && moniker) {
        bool matches = false;
        ComPtr<IPropertyBag> bag;
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr,
                                             IID_PPV_ARGS(&bag))) &&
            bag) {
          for (const wchar_t* prop : {L"DevicePath", L"FriendlyName"}) {
            VARIANT var;
            VariantInit(&var);
            if (SUCCEEDED(bag->Read(prop, &var, nullptr)) &&
                var.vt == VT_BSTR && var.bstrVal) {
              std::wstring value_lower =
                  without_interface(to_lower(var.bstrVal));
              if (!value_lower.empty() &&
                  (value_lower == wanted_lower ||
                  value_lower.find(wanted_lower) != std::wstring::npos ||
                  wanted_lower.find(value_lower) != std::wstring::npos)) {
                matches = true;
              }
            }
            VariantClear(&var);
            if (matches) {
              break;
            }
          }
        }

        if (matches) {
          ComPtr<IBaseFilter> filter;
          ComPtr<IKsPropertySet> ks;
          HRESULT bound = moniker->BindToObject(nullptr, nullptr,
                                                IID_PPV_ARGS(&filter));
          if (FAILED(bound) || !filter) {
            result = "bind " + hex(bound);
          } else if (FAILED(filter.As(&ks)) || !ks) {
            result = "no IKsPropertySet";
          } else {
            KSPROPERTY_VIDEOPROCAMP_S powerline = {};
            powerline.Property.Set = kPropSetVidCapVideoProcAmp;
            powerline.Property.Id = KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY;
            powerline.Property.Flags = KSPROPERTY_TYPE_SET;
            powerline.Value = 1;
            powerline.Flags = KSPROPERTY_VIDEOPROCAMP_FLAGS_MANUAL;
            HRESULT hr_powerline =
                ks->Set(kPropSetVidCapVideoProcAmp,
                        KSPROPERTY_VIDEOPROCAMP_POWERLINE_FREQUENCY,
                        &powerline.Value,
                        sizeof(powerline) - sizeof(KSPROPERTY), &powerline,
                        sizeof(powerline));

            KSPROPERTY_CAMERACONTROL_S priority = {};
            priority.Property.Set = kPropSetVidCapCameraControl;
            priority.Property.Id = KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY;
            priority.Property.Flags = KSPROPERTY_TYPE_SET;
            priority.Value = 0;
            priority.Flags = KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL;
            HRESULT hr_priority =
                ks->Set(kPropSetVidCapCameraControl,
                        KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY,
                        &priority.Value,
                        sizeof(priority) - sizeof(KSPROPERTY), &priority,
                        sizeof(priority));

            KSPROPERTY_CAMERACONTROL_S readback = {};
            readback.Property.Set = kPropSetVidCapCameraControl;
            readback.Property.Id = KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY;
            readback.Property.Flags = KSPROPERTY_TYPE_GET;
            DWORD returned = 0;
            HRESULT hr_read =
                ks->Get(kPropSetVidCapCameraControl,
                        KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY,
                        &readback.Value,
                        sizeof(readback) - sizeof(KSPROPERTY), &readback,
                        sizeof(readback), &returned);
            result = "powerline " + hex(hr_powerline) + ", exposure priority " +
                     hex(hr_priority) + ", read " +
                     (SUCCEEDED(hr_read) ? std::to_string(readback.Value)
                                         : hex(hr_read));
          }
          moniker.Reset();
          break;
        }
        moniker.Reset();
      }
    }
  }

  if (com_owned) {
    CoUninitialize();
  }
  return result;
}

}  // namespace

int32_t tune_windows_camera(RT_STR(target), uint64_t* out) {
  *out = PutBlob(TuneWindowsCamera(Text(target, target_len)));
  return RT_OK;
}

}  // namespace rt

#else

namespace rt {
int32_t tune_windows_camera(const uint8_t*, size_t, uint64_t*) { return RT_REFUSED; }
}  // namespace rt

#endif
