#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace registry_fixture {
std::wstring path32, path64, executable;
std::vector<DWORD> reads;

DWORD WINAPI ModulePath(HMODULE, LPWSTR output, DWORD capacity) {
  if (executable.size() >= capacity) return 0;
  std::memcpy(output, executable.c_str(), (executable.size() + 1) * sizeof(wchar_t));
  return static_cast<DWORD>(executable.size());
}

LSTATUS WINAPI Read(HKEY key, LPCWSTR subkey, LPCWSTR value, DWORD flags,
    LPDWORD, PVOID data, LPDWORD bytes) {
  const DWORD view = flags & (RRF_SUBKEY_WOW6432KEY | RRF_SUBKEY_WOW6464KEY);
  if (key != HKEY_LOCAL_MACHINE || std::wstring_view(subkey) != L"SOFTWARE\\Bethesda Softworks\\Skyrim Special Edition" ||
      std::wstring_view(value) != L"Installed Path") return ERROR_INVALID_PARAMETER;
  reads.push_back(view);
  const auto& path = view == RRF_SUBKEY_WOW6432KEY ? path32 : path64;
  if (path.empty()) return ERROR_FILE_NOT_FOUND;
  const auto size = static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t));
  if (*bytes < size) return ERROR_MORE_DATA;
  std::memcpy(data, path.c_str(), size);
  *bytes = size;
  return ERROR_SUCCESS;
}
}  // namespace registry_fixture

#define MODLIST_PATCH_INSTALLER
#define RegGetValueW registry_fixture::Read
#define GetModuleFileNameW registry_fixture::ModulePath
#include "../src/ui/WinInstallerApp.cpp"
#undef GetModuleFileNameW
#undef RegGetValueW

namespace {
namespace fs = std::filesystem;

void Need(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}

struct RegistryFixtures {
  fs::path home, package, actual, other;
  RegistryFixtures() {
    home = fs::temp_directory_path() / (L"mi-patch-registry-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    Need(fs::create_directory(home), "Registry fixture directory already exists");
    package = home / L"Package";
    fs::create_directory(package);
    actual = home / L"\u041f\u0440\u0438\u043c\u0435\u0440 TRUEAE";
    other = home / L"Different installation name";
    Create(actual);
    Create(actual / L"Stock Game");
    Create(other);
  }
  ~RegistryFixtures() {
    std::error_code ec;
    fs::remove_all(home, ec); // Only this exclusively created fixture directory.
  }
  static void Create(const fs::path& root) {
    fs::create_directories(root / L"Stock Game" / L"Data");
    fs::create_directory(root / L"mods");
    std::ofstream(root / L"ModOrganizer.exe") << "dummy file";
  }
};

std::wstring observedMessage;

void CALLBACK ObserveDialog(HWND owner, UINT, UINT_PTR id, DWORD) {
  const HWND popup = GetWindow(owner, GW_ENABLEDPOPUP);
  if (popup == owner || !GetDlgItem(popup, kThemedMessageText)) return;
  KillTimer(owner, id);
  observedMessage = GetText(GetDlgItem(popup, kThemedMessageText));
  PostMessageW(popup, WM_COMMAND, GetDlgItem(popup, IDYES) ? IDYES : IDOK, 0);
}

void ObserveNextDialog(HWND window) {
  observedMessage.clear();
  Need(SetTimer(window, 42, 10, ObserveDialog) != 0, "Could not observe the patch dialog");
}

void RunPatchAction(HWND window) {
  SendMessageW(GetDlgItem(window, kStartButton), BM_CLICK, 0, 0);
  Need(g_workerRunning && g_patchWorker.joinable(), "Patch action did not start");
  const bool locked = !IsWindowEnabled(GetDlgItem(window, kAutomaticMode)) &&
      !IsWindowEnabled(GetDlgItem(window, kManualMode)) && !IsWindowEnabled(GetDlgItem(window, kInstallBrowse));
  const auto wait = WaitForSingleObject(g_patchWorker.native_handle(), 15000);
  if (wait != WAIT_OBJECT_0) {
    g_stopRequested = true;
    g_patchWorker.join();
    throw std::runtime_error("Patch worker timed out");
  }
  ObserveNextDialog(window);
  SendMessageW(window, WM_TIMER, kPatchPollTimer, 0);
  Need(locked && !g_workerRunning && !observedMessage.empty(), "Patch mode was editable or no result appeared");
}

void TestPatchWindow(const RegistryFixtures& f) {
  g_instance = GetModuleHandleW(nullptr);
  WNDCLASSW cls{};
  cls.lpfnWndProc = WindowProc;
  cls.hInstance = g_instance;
  cls.lpszClassName = L"ModlistPatchUiTest";
  Need(RegisterClassW(&cls) != 0, "Could not register patch window");
  const HWND window = CreateWindowExW(0, cls.lpszClassName, kPatchTitle,
      WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, 0, 0, 760, 600, nullptr, nullptr, g_instance, nullptr);
  Need(window != nullptr, "Could not create patch window");
  const auto automatic = FindWindowExW(window, nullptr, L"BUTTON", L"Автоматически");
  const auto manual = FindWindowExW(window, nullptr, L"BUTTON", L"Вручную");
  const auto start = GetDlgItem(window, kStartButton);
  Need(automatic && manual, "Patch window is missing the automatic/manual choice");
  Need(GetText(start) == L"Обновить" && !IsWindowEnabled(start), "Automatic mode requires a confirmed folder");
  SendMessageW(manual, BM_CLICK, 0, 0);
  Need(GetText(start) == L"Удалить по списку" && !IsWindowEnabled(start) && !g_workerRunning,
       "Switching to manual should only arm the deletion action");
  SendMessageW(automatic, BM_CLICK, 0, 0);
  Need(GetText(start) == L"Обновить" && !g_workerRunning, "Could not return to automatic mode");
  registry_fixture::path32 = (f.actual / L"Stock Game").native();
  registry_fixture::executable = (f.package / L"modlist-patch-installer.exe").native();
  const auto oldMod = f.actual / L"mods\\Retired Mod";
  fs::create_directory(oldMod);
  std::ofstream(oldMod / L"old.ini") << "obsolete";
  ObserveNextDialog(window);
  SelectPatchFolder(window, true);
  Need(observedMessage.find(f.actual.wstring()) != std::wstring::npos &&
       GetText(g_installEdit) == f.actual.native() && !g_workerRunning && IsWindowEnabled(start),
       "Confirming the registry selection must not start a patch");

  // Fail before extraction, then retry in the same window and with the same selected root.
  RunPatchAction(window);
  Need(!g_installCompleted && fs::exists(oldMod) && IsWindowEnabled(manual) &&
       observedMessage.find(L"распакуйте архив") == std::wstring::npos, "Failed update disabled or announced cleanup");
  std::ofstream(f.package / L"manifest.json") << R"({
    "schema":"modlist-manifest-chunks-v1","archive_name":"Example",
    "hash":{"algorithm":"sha256","chunk_size":32768},
    "files":[{"path":"Example.7z","size":1,
      "sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "chunks":["aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"]}],
    "delete_paths":["mods/Retired Mod"]})";
  SendMessageW(manual, BM_CLICK, 0, 0);
  Need(!g_workerRunning && fs::exists(oldMod) && IsWindowEnabled(start), "Choosing manual started deletion");
  RunPatchAction(window);
  Need(g_installCompleted && g_progressPercent == 100 && !fs::exists(oldMod) &&
       fs::exists(f.actual / L"ModOrganizer.exe"), "Manual action did not complete deletion only");
  Need(observedMessage == L"Патчер удалил файлы и папки теперь просто распакуйте архив с помощью 7zip и содержимое "
       L"положите в корень сборки, где лежит Modorganizer.exe", "Wrong manual completion instructions");
  Need(GetText(start) == L"Закрыть" && !IsWindowEnabled(manual), "Completed cleanup can be started again");
  SendMessageW(start, BM_CLICK, 0, 0);
  Need(!IsWindow(window), "Close after manual completion did not close the window");
  g_patchFolder.reset();
}
}  // namespace

int main() {
  try {
    RegistryFixtures f;
    using namespace registry_fixture;
    path32 = (f.actual / L"Stock Game").generic_wstring() + L"/";
    path64 = (f.other / L"Stock Game").native();
    auto preferred = FindRegisteredPatchFolder(f.package);
    Need(preferred && preferred->Root() == f.actual, "Registry must use exactly the parent of Stock Game");
    Need(reads == std::vector<DWORD>{RRF_SUBKEY_WOW6432KEY}, "Registry did not prefer the 32-bit view");
    preferred.reset();
    reads.clear();
    path32 = (f.home / L"ordinary Steam game directory").native();
    auto fallback = FindRegisteredPatchFolder(f.package);
    Need(fallback && fallback->Root() == f.other, "Valid 64-bit registry fallback ignored");
    Need(reads == std::vector<DWORD>{RRF_SUBKEY_WOW6432KEY, RRF_SUBKEY_WOW6464KEY}, "Wrong registry view order");
    path64.clear();
    Need(!FindRegisteredPatchFolder(f.package), "Unusable lookup did not fall back to manual selection");
    std::cout << "PASS registry root, 32-bit preference and manual fallback signal\n";
    TestPatchWindow(f);
    std::cout << "PASS patch window automatic failure, manual retry and completion dialog\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "Patch registry test failed: " << error.what() << '\n';
    return 1;
  }
}
