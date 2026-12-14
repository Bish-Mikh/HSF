#include <windows.h>

#include <cstdio>
#include <vector>

namespace {
bool TestXInput13(const wchar_t* path) {
  HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!mod) {
    std::printf("FAIL: LoadLibraryW(%ls) err=%lu\n", path, GetLastError());
    return false;
  }
  using GetStateFn = DWORD(WINAPI*)(DWORD, void*);
  auto fn = reinterpret_cast<GetStateFn>(GetProcAddress(mod, "XInputGetState"));
  if (!fn) {
    std::printf("FAIL: xinput1_3 XInputGetState missing\n");
    return false;
  }
  BYTE state[64]{};
  const DWORD res = fn(0, state);
  std::printf("PASS: xinput1_3 XInputGetState(0) -> %lu\n", res);
  return res == ERROR_SUCCESS || res == ERROR_DEVICE_NOT_CONNECTED;
}

bool TestXInput14(const wchar_t* path) {
  HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!mod) {
    std::printf("FAIL: LoadLibraryW(%ls) err=%lu\n", path, GetLastError());
    return false;
  }
  using GetStateFn = DWORD(WINAPI*)(DWORD, void*);
  using GetAudioFn = DWORD(WINAPI*)(DWORD, LPWSTR, UINT*, LPWSTR, UINT*);
  auto fn_state = reinterpret_cast<GetStateFn>(GetProcAddress(mod, "XInputGetState"));
  auto fn_audio = reinterpret_cast<GetAudioFn>(GetProcAddress(mod, "XInputGetAudioDeviceIds"));
  auto fn_ord100 = reinterpret_cast<GetStateFn>(GetProcAddress(mod, MAKEINTRESOURCEA(100)));
  if (!fn_state || !fn_audio || !fn_ord100) {
    std::printf("FAIL: xinput1_4 exports missing (%p %p %p)\n", fn_state, fn_audio, fn_ord100);
    return false;
  }
  BYTE state[64]{};
  const DWORD r1 = fn_state(0, state);
  UINT rc = 0, cc = 0;
  const DWORD r2 = fn_audio(0, nullptr, &rc, nullptr, &cc);
  const DWORD r3 = fn_ord100(0, state);
  std::printf("PASS: xinput1_4 XInputGetState=%lu, GetAudioDeviceIds=%lu, Ord100=%lu\n", r1, r2, r3);
  return (r1 == ERROR_SUCCESS || r1 == ERROR_DEVICE_NOT_CONNECTED) &&
         (r3 == ERROR_SUCCESS || r3 == ERROR_DEVICE_NOT_CONNECTED);
}

bool TestVersion(const wchar_t* path) {
  HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!mod) {
    std::printf("FAIL: LoadLibraryW(%ls) err=%lu\n", path, GetLastError());
    return false;
  }
  using GetSizeWFn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
  using GetInfoWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
  using VerQueryWFn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
  using VerLangWFn = DWORD(WINAPI*)(DWORD, LPWSTR, DWORD);
  auto fn_size = reinterpret_cast<GetSizeWFn>(GetProcAddress(mod, "GetFileVersionInfoSizeW"));
  auto fn_info = reinterpret_cast<GetInfoWFn>(GetProcAddress(mod, "GetFileVersionInfoW"));
  auto fn_query = reinterpret_cast<VerQueryWFn>(GetProcAddress(mod, "VerQueryValueW"));
  auto fn_lang = reinterpret_cast<VerLangWFn>(GetProcAddress(mod, "VerLanguageNameW"));
  if (!fn_size || !fn_info || !fn_query || !fn_lang) {
    std::printf("FAIL: version exports missing\n");
    return false;
  }
  DWORD handle = 0;
  const wchar_t* target = L"C:\\Windows\\System32\\kernel32.dll";
  const DWORD size = fn_size(target, &handle);
  if (size == 0) {
    std::printf("FAIL: GetFileVersionInfoSizeW returned 0 (err=%lu)\n", GetLastError());
    return false;
  }
  std::vector<BYTE> buf(size);
  if (!fn_info(target, handle, size, buf.data())) {
    std::printf("FAIL: GetFileVersionInfoW failed (err=%lu)\n", GetLastError());
    return false;
  }
  VS_FIXEDFILEINFO* ffi = nullptr;
  UINT ffi_len = 0;
  if (!fn_query(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffi_len) || !ffi || ffi_len == 0) {
    std::printf("FAIL: VerQueryValueW failed\n");
    return false;
  }
  wchar_t lang[64]{};
  const DWORD lang_len = fn_lang(0x0409, lang, 64);
  if (lang_len == 0) {
    std::printf("FAIL: VerLanguageNameW returned 0\n");
    return false;
  }
  std::printf("PASS: version.dll size=%lu, ffi_len=%u, lang='%ls'\n", size, ffi_len, lang);
  return true;
}
}  // namespace

int main() {
  SetEnvironmentVariableW(L"NATIVE_FRACTIONAL_TARGET_EXE", L"C:\\nonexistent.exe");
  const bool ok1 = TestXInput13(L"D:\\HSF-0.10-Standalone-BundledSub2-Test\\Standalone\\Binaries\\xinput1_3.dll");
  const bool ok2 = TestXInput14(L"D:\\HSF-0.10-Standalone-BundledSub2-Test\\Standalone\\Binaries\\xinput1_4.dll");
  const bool ok3 = TestVersion(L"D:\\HSF-0.10-Standalone-BundledSub2-Test\\Standalone\\Binaries\\version.dll");
  return (ok1 && ok2 && ok3) ? 0 : 1;
}
