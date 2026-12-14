#include <windows.h>
#include <xinput.h>

#include <cwchar>

namespace {
INIT_ONCE xinput_once = INIT_ONCE_STATIC_INIT;
HMODULE system_xinput = nullptr;

BOOL CALLBACK ResolveXInput(PINIT_ONCE, PVOID, PVOID*) {
  wchar_t path[MAX_PATH]{};
  const UINT length = GetSystemDirectoryW(path, MAX_PATH);
  constexpr wchar_t suffix[] = L"\\xinput1_3.dll";
  if (length == 0 || length + sizeof(suffix) / sizeof(*suffix) > MAX_PATH) return FALSE;
  std::wcscat(path, suffix);
  system_xinput = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  return system_xinput != nullptr;
}

template<class Function>
Function ResolveXInputExport(const char* name) {
  if (!InitOnceExecuteOnce(&xinput_once, ResolveXInput, nullptr, nullptr)) return nullptr;
  return reinterpret_cast<Function>(GetProcAddress(system_xinput, name));
}
}  // namespace

extern "C" DWORD WINAPI ForwardGetState(DWORD index, XINPUT_STATE* state) {
  static const auto original = ResolveXInputExport<decltype(&XInputGetState)>("XInputGetState");
  return original ? original(index, state) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardSetState(DWORD index, XINPUT_VIBRATION* vibration) {
  static const auto original = ResolveXInputExport<decltype(&XInputSetState)>("XInputSetState");
  return original ? original(index, vibration) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetCapabilities(DWORD index, DWORD flags, XINPUT_CAPABILITIES* capabilities) {
  static const auto original = ResolveXInputExport<decltype(&XInputGetCapabilities)>("XInputGetCapabilities");
  return original ? original(index, flags, capabilities) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" void WINAPI ForwardEnable(BOOL enabled) {
  using Enable = void (WINAPI*)(BOOL);
  static const auto original = ResolveXInputExport<Enable>("XInputEnable");
  if (original) original(enabled);
}

extern "C" DWORD WINAPI ForwardGetDSoundAudioDeviceGuids(DWORD index, GUID* render, GUID* capture) {
  using GetGuids = DWORD (WINAPI*)(DWORD, GUID*, GUID*);
  static const auto original = ResolveXInputExport<GetGuids>("XInputGetDSoundAudioDeviceGuids");
  return original ? original(index, render, capture) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetBatteryInformation(DWORD index, BYTE device, XINPUT_BATTERY_INFORMATION* battery) {
  static const auto original = ResolveXInputExport<decltype(&XInputGetBatteryInformation)>("XInputGetBatteryInformation");
  return original ? original(index, device, battery) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetKeystroke(DWORD index, DWORD reserved, XINPUT_KEYSTROKE* keystroke) {
  static const auto original = ResolveXInputExport<decltype(&XInputGetKeystroke)>("XInputGetKeystroke");
  return original ? original(index, reserved, keystroke) : ERROR_DEVICE_NOT_CONNECTED;
}
