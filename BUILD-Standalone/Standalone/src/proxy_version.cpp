#include <windows.h>

#include <cwchar>

namespace {
INIT_ONCE version_once = INIT_ONCE_STATIC_INIT;
HMODULE system_version = nullptr;

BOOL CALLBACK ResolveVersion(PINIT_ONCE, PVOID, PVOID*) {
  wchar_t path[MAX_PATH]{};
  const UINT length = GetSystemDirectoryW(path, MAX_PATH);
  constexpr wchar_t suffix[] = L"\\version.dll";
  if (length == 0 || length + sizeof(suffix) / sizeof(*suffix) > MAX_PATH) return FALSE;
  std::wcscat(path, suffix);
  system_version = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  return system_version != nullptr;
}

template<class Function>
Function ResolveVersionExport(const char* name) {
  if (!InitOnceExecuteOnce(&version_once, ResolveVersion, nullptr, nullptr)) return nullptr;
  return reinterpret_cast<Function>(GetProcAddress(system_version, name));
}
}  // namespace

extern "C" BOOL WINAPI ForwardGetFileVersionInfoA(LPCSTR filename, DWORD handle, DWORD len, LPVOID data) {
  using Fn = BOOL(WINAPI*)(LPCSTR, DWORD, DWORD, LPVOID);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoA");
  return original ? original(filename, handle, len, data) : FALSE;
}

extern "C" DWORD WINAPI ForwardGetFileVersionInfoByHandle(DWORD flags, HANDLE file, LPVOID* data, LPDWORD len) {
  using Fn = DWORD(WINAPI*)(DWORD, HANDLE, LPVOID*, LPDWORD);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoByHandle");
  return original ? original(flags, file, data, len) : 0;
}

extern "C" BOOL WINAPI ForwardGetFileVersionInfoExA(DWORD flags, LPCSTR filename, DWORD handle, DWORD len, LPVOID data) {
  using Fn = BOOL(WINAPI*)(DWORD, LPCSTR, DWORD, DWORD, LPVOID);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoExA");
  return original ? original(flags, filename, handle, len, data) : FALSE;
}

extern "C" BOOL WINAPI ForwardGetFileVersionInfoExW(DWORD flags, LPCWSTR filename, DWORD handle, DWORD len, LPVOID data) {
  using Fn = BOOL(WINAPI*)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoExW");
  return original ? original(flags, filename, handle, len, data) : FALSE;
}

extern "C" DWORD WINAPI ForwardGetFileVersionInfoSizeA(LPCSTR filename, LPDWORD handle) {
  using Fn = DWORD(WINAPI*)(LPCSTR, LPDWORD);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoSizeA");
  return original ? original(filename, handle) : 0;
}

extern "C" DWORD WINAPI ForwardGetFileVersionInfoSizeExA(DWORD flags, LPCSTR filename, LPDWORD handle) {
  using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPDWORD);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoSizeExA");
  return original ? original(flags, filename, handle) : 0;
}

extern "C" DWORD WINAPI ForwardGetFileVersionInfoSizeExW(DWORD flags, LPCWSTR filename, LPDWORD handle) {
  using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPDWORD);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoSizeExW");
  return original ? original(flags, filename, handle) : 0;
}

extern "C" DWORD WINAPI ForwardGetFileVersionInfoSizeW(LPCWSTR filename, LPDWORD handle) {
  using Fn = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoSizeW");
  return original ? original(filename, handle) : 0;
}

extern "C" BOOL WINAPI ForwardGetFileVersionInfoW(LPCWSTR filename, DWORD handle, DWORD len, LPVOID data) {
  using Fn = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
  static const auto original = ResolveVersionExport<Fn>("GetFileVersionInfoW");
  return original ? original(filename, handle, len, data) : FALSE;
}

extern "C" DWORD WINAPI ForwardVerFindFileA(DWORD flags, LPCSTR filename, LPCSTR win_dir, LPCSTR app_dir,
                                            LPSTR cur_dir, PUINT cur_dir_len, LPSTR dest_dir, PUINT dest_dir_len) {
  using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT);
  static const auto original = ResolveVersionExport<Fn>("VerFindFileA");
  return original ? original(flags, filename, win_dir, app_dir, cur_dir, cur_dir_len, dest_dir, dest_dir_len) : 0;
}

extern "C" DWORD WINAPI ForwardVerFindFileW(DWORD flags, LPCWSTR filename, LPCWSTR win_dir, LPCWSTR app_dir,
                                            LPWSTR cur_dir, PUINT cur_dir_len, LPWSTR dest_dir, PUINT dest_dir_len) {
  using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
  static const auto original = ResolveVersionExport<Fn>("VerFindFileW");
  return original ? original(flags, filename, win_dir, app_dir, cur_dir, cur_dir_len, dest_dir, dest_dir_len) : 0;
}

extern "C" DWORD WINAPI ForwardVerInstallFileA(DWORD flags, LPCSTR src_name, LPCSTR dst_name, LPCSTR src_dir,
                                               LPCSTR dst_dir, LPCSTR cur_dir, LPSTR tmp_file, PUINT tmp_file_len) {
  using Fn = DWORD(WINAPI*)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT);
  static const auto original = ResolveVersionExport<Fn>("VerInstallFileA");
  return original ? original(flags, src_name, dst_name, src_dir, dst_dir, cur_dir, tmp_file, tmp_file_len) : 0;
}

extern "C" DWORD WINAPI ForwardVerInstallFileW(DWORD flags, LPCWSTR src_name, LPCWSTR dst_name, LPCWSTR src_dir,
                                               LPCWSTR dst_dir, LPCWSTR cur_dir, LPWSTR tmp_file, PUINT tmp_file_len) {
  using Fn = DWORD(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT);
  static const auto original = ResolveVersionExport<Fn>("VerInstallFileW");
  return original ? original(flags, src_name, dst_name, src_dir, dst_dir, cur_dir, tmp_file, tmp_file_len) : 0;
}

extern "C" DWORD WINAPI ForwardVerLanguageNameA(DWORD lang, LPSTR lang_name, DWORD lang_len) {
  using Fn = DWORD(WINAPI*)(DWORD, LPSTR, DWORD);
  static const auto original = ResolveVersionExport<Fn>("VerLanguageNameA");
  return original ? original(lang, lang_name, lang_len) : 0;
}

extern "C" DWORD WINAPI ForwardVerLanguageNameW(DWORD lang, LPWSTR lang_name, DWORD lang_len) {
  using Fn = DWORD(WINAPI*)(DWORD, LPWSTR, DWORD);
  static const auto original = ResolveVersionExport<Fn>("VerLanguageNameW");
  return original ? original(lang, lang_name, lang_len) : 0;
}

extern "C" BOOL WINAPI ForwardVerQueryValueA(LPCVOID block, LPCSTR sub_block, LPVOID* buffer, PUINT len) {
  using Fn = BOOL(WINAPI*)(LPCVOID, LPCSTR, LPVOID*, PUINT);
  static const auto original = ResolveVersionExport<Fn>("VerQueryValueA");
  return original ? original(block, sub_block, buffer, len) : FALSE;
}

extern "C" BOOL WINAPI ForwardVerQueryValueW(LPCVOID block, LPCWSTR sub_block, LPVOID* buffer, PUINT len) {
  using Fn = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
  static const auto original = ResolveVersionExport<Fn>("VerQueryValueW");
  return original ? original(block, sub_block, buffer, len) : FALSE;
}
