#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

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
std::vector<std::filesystem::path> opened;

HINSTANCE WINAPI ShellOpen(HWND, LPCWSTR operation, LPCWSTR path, LPCWSTR, LPCWSTR, INT) {
  if (operation && std::wstring_view(operation) == L"open" && path) opened.emplace_back(path);
  return reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(42));
}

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
#define ShellExecuteW registry_fixture::ShellOpen
#include "../src/ui/WinInstallerApp.cpp"
#undef ShellExecuteW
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
std::vector<std::wstring> observedActions;
std::wstring nextAction;

bool HasAction(const wchar_t* caption) {
  return std::find(observedActions.begin(), observedActions.end(), caption) != observedActions.end();
}

bool buttonsFit = true;

void CALLBACK ObserveDialog(HWND owner, UINT, UINT_PTR id, DWORD) {
  const HWND popup = GetWindow(owner, GW_ENABLEDPOPUP);
  if (popup == owner || !GetDlgItem(popup, kThemedMessageText)) return;
  KillTimer(owner, id);
  observedMessage = GetText(GetDlgItem(popup, kThemedMessageText));
  observedActions.clear();
  registry_fixture::opened.clear();
  for (const auto buttonId : {kShowPackage, kShowModlist, kOpenLogButton}) {
    if (auto shortcut = GetDlgItem(popup, buttonId)) SendMessageW(shortcut, BM_CLICK, 0, 0);
  }
  buttonsFit &= IsWindow(popup) && GetWindow(owner, GW_ENABLEDPOPUP) == popup;
  int action = GetDlgItem(popup, IDYES) ? IDYES : IDOK;
  HWND button = nullptr;
  RECT area{};
  GetClientRect(popup, &area);
  std::vector<RECT> buttons;
  while ((button = FindWindowExW(popup, button, L"BUTTON", nullptr))) {
    RECT rect{};
    GetWindowRect(button, &rect);
    MapWindowPoints(nullptr, popup, reinterpret_cast<POINT*>(&rect), 2);
    buttonsFit &= rect.left >= 0 && rect.right <= area.right && rect.bottom <= area.bottom &&
                  rect.top > 0 && rect.right - rect.left > 50;
    for (const auto& other : buttons) {
      RECT overlap{};
      buttonsFit &= !IntersectRect(&overlap, &rect, &other);
    }
    buttons.push_back(rect);
    observedActions.push_back(GetText(button));
    if (!nextAction.empty() && observedActions.back() == nextAction) action = GetDlgCtrlID(button);
  }
  nextAction.clear();
  PostMessageW(popup, WM_COMMAND, action, 0);
}

void ObserveNextDialog(HWND window) {
  observedMessage.clear();
  Need(SetTimer(window, 42, 10, ObserveDialog) != 0, "Could not observe the patch dialog");
}

void FinishPatchAction(HWND window, const wchar_t* action = L"") {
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
  nextAction = action;
  SendMessageW(window, WM_TIMER, kPatchPollTimer, 0);
  Need(locked && !observedMessage.empty(), "Patch mode was editable or no result appeared");
}

void RunPatchAction(HWND window, const wchar_t* action = L"") {
  SendMessageW(GetDlgItem(window, kStartButton), BM_CLICK, 0, 0);
  FinishPatchAction(window, action);
}

void CheckRecoveryRetry(HWND window, const RegistryFixtures& f) {
  const auto start = GetDlgItem(window, kStartButton);
  const auto workspace = f.actual / modlist::patch::kWorkFolder;
  const auto journal = workspace / L"recovery.txt";
  const auto file = f.actual / L"conflict.ini";
  std::ofstream(file) << "original";
  // Occupy the original path during extraction to force a real rollback conflict.
  g_workerRunning = true;
  g_patchWorker = std::thread([&] {
    const std::vector<fs::path> paths{L"conflict.ini"};
    auto outcome = modlist::patch::ApplyPatchTransaction(*g_patchFolder, paths, [&](const fs::path&) {
      std::ofstream(file) << "external change";
      return modlist::Result<void>::Error("simulated extraction failure");
    });
    std::lock_guard lock(g_patchUpdateMutex);
    g_patchOutcome.emplace(std::move(outcome));
  });
  const auto wait = WaitForSingleObject(g_patchWorker.native_handle(), 15000);
  if (wait != WAIT_OBJECT_0) g_patchWorker.join();
  Need(wait == WAIT_OBJECT_0, "Recovery fixture worker timed out");
  ObserveNextDialog(window);
  SendMessageW(window, WM_TIMER, kPatchPollTimer, 0);
  Need(!g_patchFolder && !IsWindowEnabled(start) && GetText(g_installEdit).empty() &&
       observedMessage.find(workspace.native()) != std::wstring::npos,
       "Recovery must display its location and require fresh confirmation");
  for (const auto& path : {workspace, journal}) {
    const HANDLE probe = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    Need(probe != INVALID_HANDLE_VALUE, "The patch window still locks the recovery files");
    CloseHandle(probe);
  }
  ObserveNextDialog(window);
  SelectPatchFolder(window, true);
  FinishPatchAction(window);
  Need(!g_patchFolder && !IsWindowEnabled(start) && fs::exists(journal) &&
       !fs::is_empty(workspace / L"originals") && !HasAction(L"Восстановить") && !HasAction(L"Вручную"),
       "Retry ignored or changed pending recovery");
  fs::rename(file, f.home / L"external");
  ObserveNextDialog(window);
  SelectPatchFolder(window, true);
  FinishPatchAction(window);
  Need(HasAction(L"Восстановить") && fs::exists(journal) && !fs::exists(file) && !g_workerRunning,
       "Recovery must require explicit consent");
  ObserveNextDialog(window);
  SelectPatchFolder(window, true);
  FinishPatchAction(window, L"Восстановить");
  FinishPatchAction(window);
  Need(!g_patchFolder && !g_installCompleted && !IsWindowEnabled(start) && !fs::exists(workspace) &&
       fs::file_size(file) == 8, "Recovery did not restore the original and require a fresh selection");
  ObserveNextDialog(window);
  SelectPatchFolder(window, true);
  Need(g_patchFolder && IsWindowEnabled(start) && !g_patchFolder->RecoveryOnly(),
       "Could not re-confirm the repaired fixture");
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

  CheckRecoveryRetry(window, f);

  // Fail before extraction, then retry in the same window and with the same selected root.
  RunPatchAction(window, L"Повторить");
  FinishPatchAction(window);
  Need(HasAction(L"Открыть лог") && observedMessage.find(L"manifest.json") != std::wstring::npos,
       "Missing manifest error should identify the file and offer the log");
  Need(registry_fixture::opened == std::vector<fs::path>{g_patchLogPath}, "Wrong log shortcut");
  Need(!HasAction(L"Вручную"), "Do not suggest deleting files for an invalid package");
  Need(!g_installCompleted && fs::exists(oldMod) && IsWindowEnabled(manual) &&
       observedMessage.find(L"распакуйте архив") == std::wstring::npos, "Failed update disabled or announced cleanup");
  Need(PatchStatusText({PatchStage::Replacing, 241, 308}) == L"Замена файлов: 241 из 308",
       "File progress did not reach the Russian interface");
  PatchOutcome denied;
  denied.detail = "Rename pinned patch entry (Windows error 5)";
  denied.problemPath = L"mods\\Retired Mod";
  denied.originalsRestored = true;
  ObserveNextDialog(window);
  nextAction = L"Вручную";
  FinishPatch(window, denied, 92, 32);
  Need(HasAction(L"Повторить") && HasAction(L"Вручную") && HasAction(L"Открыть лог") &&
       observedMessage.find(L"Retired Mod") != std::wstring::npos &&
       observedMessage.find(L"Mod Organizer 2") != std::wstring::npos &&
       observedMessage.find(L"Исходные файлы восстановлены") != std::wstring::npos &&
       observedMessage.find(L"Rename pinned") == std::wstring::npos, "Incorrect file access guidance");
  Need(g_patchMode == PatchMode::Manual && !g_workerRunning && fs::exists(oldMod),
       "Manual fallback from a failure must not start deleting files");
  std::ofstream(f.package / L"manifest.json") << R"({
    "schema":"modlist-manifest-chunks-v1","archive_name":"Example",
    "hash":{"algorithm":"sha256","chunk_size":32768},
    "files":[{"path":"Example.7z","size":1,
      "sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "chunks":["aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"]}],
    "delete_paths":["mods/Retired Mod"]})";
  Need(!g_workerRunning && fs::exists(oldMod) && IsWindowEnabled(start), "Choosing manual started deletion");
  RunPatchAction(window);
  Need(g_installCompleted && g_progressPercent == 100 && !fs::exists(oldMod) &&
       fs::exists(f.actual / L"ModOrganizer.exe"), "Manual action did not complete deletion only");
  Need(observedMessage == L"Патчер удалил файлы и папки теперь просто распакуйте архив с помощью 7zip и содержимое "
       L"положите в корень сборки, где лежит Modorganizer.exe", "Wrong manual completion instructions");
  Need(HasAction(L"Открыть папку с архивом") && HasAction(L"Открыть папку сборки"), "Missing manual shortcuts");
  Need(registry_fixture::opened == std::vector<fs::path>{f.package, f.actual}, "Wrong manual folder shortcuts");
  Need(GetText(start) == L"Закрыть" && !IsWindowEnabled(manual), "Completed cleanup can be started again");
  g_installCompleted = false;
  g_patchMode = PatchMode::Automatic;
  ObserveNextDialog(window);
  nextAction = L"Закрыть";
  FinishPatch(window, {true, false, "Patch applied", {}}, 100, 134);
  Need(observedMessage.find(L"Обновление успешно установлено!") != std::wstring::npos &&
       observedMessage.find(L"2м 14с") != std::wstring::npos && observedMessage.find(f.actual.native()) != std::wstring::npos &&
       HasAction(L"Открыть папку сборки") && !IsWindow(window), "Automatic completion dialog or close action failed");
  Need(buttonsFit, "Themed popup buttons overlap or exceed the dialog");
  Need(registry_fixture::opened == std::vector<fs::path>{f.actual}, "Wrong installed modlist shortcut");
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
