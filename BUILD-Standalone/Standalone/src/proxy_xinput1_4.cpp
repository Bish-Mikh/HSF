#include <windows.h>

#include <cwchar>

namespace {
INIT_ONCE xinput_once = INIT_ONCE_STATIC_INIT;
HMODULE system_xinput = nullptr;

BOOL CALLBACK ResolveXInput(PINIT_ONCE, PVOID, PVOID*) {
  wchar_t path[MAX_PATH]{};
  const UINT length = GetSystemDirectoryW(path, MAX_PATH);
  constexpr wchar_t suffix[] = L"\\xinput1_4.dll";
  if (length == 0 || length + sizeof(suffix) / sizeof(*suffix) > MAX_PATH) return FALSE;
  std::wcscat(path, suffix);
  system_xinput = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  return system_xinput != nullptr;
}

template<class Function>
Function ResolveXInputExport(const char* name_or_ordinal) {
  if (!InitOnceExecuteOnce(&xinput_once, ResolveXInput, nullptr, nullptr)) return nullptr;
  return reinterpret_cast<Function>(GetProcAddress(system_xinput, name_or_ordinal));
}
}  // namespace

extern "C" DWORD WINAPI ForwardGetState(DWORD index, void* state) {
  using Fn = DWORD(WINAPI*)(DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>("XInputGetState");
  return original ? original(index, state) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardSetState(DWORD index, void* vibration) {
  using Fn = DWORD(WINAPI*)(DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>("XInputSetState");
  return original ? original(index, vibration) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetCapabilities(DWORD index, DWORD flags, void* capabilities) {
  using Fn = DWORD(WINAPI*)(DWORD, DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>("XInputGetCapabilities");
  return original ? original(index, flags, capabilities) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" void WINAPI ForwardEnable(BOOL enabled) {
  using Fn = void(WINAPI*)(BOOL);
  static const auto original = ResolveXInputExport<Fn>("XInputEnable");
  if (original) original(enabled);
}

extern "C" DWORD WINAPI ForwardGetBatteryInformation(DWORD index, BYTE device, void* battery) {
  using Fn = DWORD(WINAPI*)(DWORD, BYTE, void*);
  static const auto original = ResolveXInputExport<Fn>("XInputGetBatteryInformation");
  return original ? original(index, device, battery) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetKeystroke(DWORD index, DWORD reserved, void* keystroke) {
  using Fn = DWORD(WINAPI*)(DWORD, DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>("XInputGetKeystroke");
  return original ? original(index, reserved, keystroke) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetAudioDeviceIds(DWORD index, LPWSTR render_id, UINT* render_count,
                                                 LPWSTR capture_id, UINT* capture_count) {
  using Fn = DWORD(WINAPI*)(DWORD, LPWSTR, UINT*, LPWSTR, UINT*);
  static const auto original = ResolveXInputExport<Fn>("XInputGetAudioDeviceIds");
  return original ? original(index, render_id, render_count, capture_id, capture_count)
                  : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetStateEx(DWORD index, void* state) {
  using Fn = DWORD(WINAPI*)(DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>(MAKEINTRESOURCEA(100));
  return original ? original(index, state) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardWaitForGuideButton(DWORD index, DWORD flags, void* unknown) {
  using Fn = DWORD(WINAPI*)(DWORD, DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>(MAKEINTRESOURCEA(101));
  return original ? original(index, flags, unknown) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardCancelGuideButtonWait(DWORD index) {
  using Fn = DWORD(WINAPI*)(DWORD);
  static const auto original = ResolveXInputExport<Fn>(MAKEINTRESOURCEA(102));
  return original ? original(index) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardPowerOffController(DWORD index) {
  using Fn = DWORD(WINAPI*)(DWORD);
  static const auto original = ResolveXInputExport<Fn>(MAKEINTRESOURCEA(103));
  return original ? original(index) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetBaseBusInformation(DWORD index, void* bus_info) {
  using Fn = DWORD(WINAPI*)(DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>(MAKEINTRESOURCEA(104));
  return original ? original(index, bus_info) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" DWORD WINAPI ForwardGetCapabilitiesEx(DWORD reserved, DWORD index, DWORD flags, void* capabilities) {
  using Fn = DWORD(WINAPI*)(DWORD, DWORD, DWORD, void*);
  static const auto original = ResolveXInputExport<Fn>(MAKEINTRESOURCEA(108));
  return original ? original(reserved, index, flags, capabilities) : ERROR_DEVICE_NOT_CONNECTED;
}
