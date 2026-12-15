#define NOMINMAX

#include "app/PackageDiscovery.h"
#include "app/RuntimePaths.h"
#include "common/BuildIdentity.h"
#include "common/PathText.h"
#include "common/ProgressThrottle.h"
#include "extractor/PipelinedSevenZipExtractor.h"
#include "extractor/SevenZipExtractor.h"
#include "manifest/Manifest.h"
#include "paths/PathValidator.h"
#include "paths/FolderCleanup.h"
#include "paths/WindowsFileMove.h"
#include "paths/WindowsPath.h"
#include "resource.h"
#include "ui/NativeInstallerView.h"
#include "ui/NativeStrings.h"
#include "verifier/Sha256.h"
#ifdef MODLIST_PATCH_INSTALLER
#include "patch/PatchInstaller.h"
#endif

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <winioctl.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <cwctype>
#include <deque>
#ifdef MODLIST_PATCH_INSTALLER
#include <exception>
#endif
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr const wchar_t* kUnpackFolderName = L"Unpacking";
constexpr std::wstring_view kInstallerBuildLabel = L"Modlist Installer v0.3.13 by WallHead";
constexpr auto kPipelineLogInterval = std::chrono::seconds(60);

constexpr int kDownloadEdit = 1003;
constexpr int kDownloadBrowse = 1004;
constexpr int kInstallEdit = 1005;
constexpr int kInstallBrowse = 1006;
constexpr int kValidateButton = 1007;
constexpr int kStartButton = 1008;
constexpr int kLogEdit = 1009;
constexpr int kProgress = 1010;
constexpr int kStatusLabel = 1011;
constexpr int kPauseButton = 1012;
constexpr int kStopButton = 1013;
constexpr int kUnpackButton = 1014;
constexpr int kPreviousButton = 1015;
constexpr int kNextButton = 1016;
constexpr int kUnpackDriveCombo = 1017;
constexpr int kOpenLogButton = 1018;
constexpr int kDrivePickerButton = 1019;
constexpr int kThemedMessageText = 1020;

constexpr UINT kLogMessage = WM_APP + 1;
constexpr UINT kProgressMessage = WM_APP + 2;
constexpr UINT kWorkerFinishedMessage = WM_APP + 3;
constexpr UINT kStatusMessage = WM_APP + 4;
constexpr UINT kValidationFailedMessage = WM_APP + 5;
constexpr UINT kInstallFilesFailedMessage = WM_APP + 6;
constexpr UINT kExtractionPlanMessage = WM_APP + 7;

#ifdef MODLIST_PATCH_INSTALLER
constexpr int kAutomaticMode = 1021;
constexpr int kManualMode = 1022;
constexpr int kShowPackage = 1023;
constexpr int kShowModlist = 1024;
constexpr int kShowRecovery = 1025;
constexpr int kRestoreOriginals = 1026;
constexpr int kChooseManual = 1027;
constexpr int kClosePatchApp = 1028;
constexpr wchar_t kPatchTitle[] = L"Modlist Patch Installer";
constexpr wchar_t kPatchIdle[] = L"Выберите папку сборки";
constexpr wchar_t kManualWarning[] = L"Использовать, только если у вас ошибки при автоматической установке!!!";
constexpr wchar_t kManualInstructions[] =
    L"Патчер удалил файлы и папки теперь просто распакуйте архив с помощью 7zip и содержимое "
    L"положите в корень сборки, где лежит Modorganizer.exe";
constexpr UINT_PTR kPatchPollTimer = 1;
constexpr DWORD kPatchPathCapacity = 32768;
#endif

class InstallRunLog {
public:
  using Clock = std::chrono::steady_clock;

  InstallRunLog();
  ~InstallRunLog() { Finish(L"aborted"); }
  InstallRunLog(const InstallRunLog&) = delete;
  InstallRunLog& operator=(const InstallRunLog&) = delete;

  void Phase(std::wstring_view phase) noexcept;
  void EndPhase(Clock::time_point ended = Clock::now()) noexcept;
  int64_t ElapsedMs(Clock::time_point at = Clock::now()) const noexcept;
  void Record(std::wstring_view event, std::wstring_view fields = {}) const noexcept;
  void Finish(std::wstring_view result, bool stopRequested = false) noexcept;

private:
  Clock::time_point started_ = Clock::now();
  std::optional<Clock::time_point> phaseStarted_;
  std::wstring id_;
  std::wstring_view phase_;
  bool finished_ = false;
};

struct PreparedExtraction {
  modlist::PackageDiscovery package;
  std::filesystem::path installFolder;
  modlist::ExtractionPathPlan plan;
  std::string inspectionError;
  std::unique_ptr<InstallRunLog> runLog;
};

struct ManualInstallRequiredData {
  std::filesystem::path source;
  std::filesystem::path target;
};

enum class WizardPage {
  Welcome,
  Folders,
  Activity,
};

HINSTANCE g_instance = nullptr;
HWND g_stepLabel = nullptr;
HWND g_welcomeTitle = nullptr;
HWND g_welcomeBody = nullptr;
HWND g_downloadLabel = nullptr;
HWND g_unpackDriveLabel = nullptr;
HWND g_unpackTargetLabel = nullptr;
HWND g_installLabel = nullptr;
HWND g_downloadEdit = nullptr;
HWND g_unpackDriveCombo = nullptr;
HWND g_installEdit = nullptr;
HWND g_logEdit = nullptr;
HWND g_progress = nullptr;
HWND g_statusLabel = nullptr;
HWND g_previousButton = nullptr;
HWND g_nextButton = nullptr;
HWND g_hotButton = nullptr;
HWND g_mainWindow = nullptr;
modlist::NativeInstallerView g_nativeView;
modlist::NativeStrings g_strings;
std::wstring g_archiveFolderName;
std::mutex g_appLogMutex;
#ifdef MODLIST_PATCH_INSTALLER
using modlist::patch::PatchMode;
PatchMode g_patchMode = PatchMode::Automatic;
std::unique_ptr<modlist::patch::PatchLogFile> g_patchLogFile;
std::filesystem::path g_patchLogPath;
std::atomic_bool g_patchLogWriteFailed{false};
#endif
struct PendingFolderCleanup {
  std::filesystem::path unpackFolder;
  std::filesystem::path installFolder;
  std::optional<modlist::FolderCleanupTicket> unpackTicket;
  std::optional<modlist::FolderCleanupTicket> installTicket;
  std::unique_ptr<InstallRunLog> runLog;

  bool empty() const {
    return unpackFolder.empty() && installFolder.empty();
  }
};
std::optional<PendingFolderCleanup> g_pendingFolderCleanup;
std::wstring g_statusText = L"Ожидание | Ожидание проверки";
int g_progressPercent = 0;
WizardPage g_page = WizardPage::Folders;
HBRUSH g_contentBrush = nullptr;
HBRUSH g_headerBrush = nullptr;
HBRUSH g_panelBrush = nullptr;
HBRUSH g_footerBrush = nullptr;
HBRUSH g_editBrush = nullptr;
HFONT g_stepFont = nullptr;
HFONT g_titleFont = nullptr;
HFONT g_bodyFont = nullptr;
HFONT g_labelFont = nullptr;
std::atomic_bool g_workerRunning{false};
std::atomic_bool g_closeAfterWorker{false};
std::atomic_bool g_stopRequested{false};
bool g_installCompleted = false;

std::wstring UiText(std::string_view key, std::wstring_view fallback) {
  return g_strings.Get(key, fallback);
}

constexpr COLORREF kRailColor = RGB(23, 28, 31);
constexpr COLORREF kRailDarkColor = RGB(16, 20, 22);
constexpr COLORREF kContentColor = RGB(16, 20, 22);
constexpr COLORREF kHeaderColor = RGB(29, 36, 40);
constexpr COLORREF kPanelColor = RGB(23, 28, 31);
constexpr COLORREF kEditColor = RGB(18, 23, 25);
constexpr COLORREF kFooterColor = RGB(29, 36, 40);
constexpr COLORREF kLineColor = RGB(42, 50, 54);
constexpr COLORREF kStrongLineColor = RGB(58, 68, 74);
constexpr COLORREF kPrimaryTextColor = RGB(246, 247, 242);
constexpr COLORREF kMutedTextColor = RGB(194, 201, 203);
constexpr COLORREF kDimTextColor = RGB(146, 156, 160);
constexpr COLORREF kAccentTextColor = RGB(173, 216, 235);
constexpr COLORREF kAccentStrongColor = RGB(220, 241, 250);
constexpr COLORREF kDangerColor = RGB(168, 111, 111);
constexpr COLORREF kButtonTopColor = RGB(34, 41, 45);
constexpr COLORREF kButtonBottomColor = RGB(23, 28, 31);
constexpr COLORREF kButtonHoverTopColor = RGB(42, 51, 56);
constexpr COLORREF kButtonHoverBottomColor = RGB(27, 33, 37);
constexpr COLORREF kButtonPressedTopColor = RGB(18, 23, 25);
constexpr COLORREF kButtonPressedBottomColor = RGB(16, 20, 22);
constexpr COLORREF kButtonBorderColor = RGB(58, 68, 74);
constexpr COLORREF kButtonDisabledTextColor = RGB(102, 111, 115);

std::wstring Widen(const std::string& text) {
  if (text.empty()) {
    return {};
  }
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring wide(static_cast<size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
  return wide;
}

std::string Narrow(const std::wstring& text) {
  if (text.empty()) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  std::string narrow(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), narrow.data(), size, nullptr, nullptr);
  return narrow;
}

std::wstring JsonEscape(const std::wstring& text) {
  std::wostringstream out;
  for (const wchar_t ch : text) {
    switch (ch) {
      case L'\\':
        out << L"\\\\";
        break;
      case L'"':
        out << L"\\\"";
        break;
      case L'\b':
        out << L"\\b";
        break;
      case L'\f':
        out << L"\\f";
        break;
      case L'\n':
        out << L"\\n";
        break;
      case L'\r':
        out << L"\\r";
        break;
      case L'\t':
        out << L"\\t";
        break;
      default:
        if (ch < 0x20) {
          out << L"\\u" << std::hex << std::setw(4) << std::setfill(L'0') << static_cast<int>(ch)
              << std::dec << std::setfill(L' ');
        } else {
          out << ch;
        }
        break;
    }
  }
  return out.str();
}

std::wstring JsonString(const std::wstring& text) {
  return L"\"" + JsonEscape(text) + L"\"";
}

void PostUiJson(const std::wstring& json) {
  (void)json;
}

void SendUiProgress(int percent, const std::wstring& status);
void SendUiStatus(const std::wstring& status);
void SendUiLog(const std::wstring& message);
void SendUiStep(const std::wstring& stepName);
void SendUiPath(const std::wstring& fieldName, const std::wstring& path);
void SendUiOption(const std::wstring& optionName, bool value);
void SendUiError(const std::wstring& title, const std::wstring& message);
void SendUiCleanupConfirm(const PendingFolderCleanup& folders);
void SendUiButtonEnabled(const std::wstring& buttonName, bool enabled);
void SendUiState();
void ConfirmPendingFolderCleanup(HWND hwnd);
void CancelPendingFolderCleanup();

void SetDwmColorAttribute(HWND hwnd, DWORD attribute, COLORREF color) {
  HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
  if (dwm == nullptr) {
    return;
  }

  using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
  auto setWindowAttribute =
      reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
  if (setWindowAttribute != nullptr) {
    setWindowAttribute(hwnd, attribute, &color, sizeof(color));
  }
  FreeLibrary(dwm);
}

void ApplyWindowFrameTheme(HWND hwnd) {
  BOOL darkMode = TRUE;
  HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
  if (dwm != nullptr) {
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto setWindowAttribute =
        reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (setWindowAttribute != nullptr) {
      constexpr DWORD kUseImmersiveDarkMode = 20;
      setWindowAttribute(hwnd, kUseImmersiveDarkMode, &darkMode, sizeof(darkMode));
    }
    FreeLibrary(dwm);
  }

  constexpr DWORD kDwmwaBorderColor = 34;
  constexpr DWORD kDwmwaCaptionColor = 35;
  constexpr DWORD kDwmwaTextColor = 36;
  SetDwmColorAttribute(hwnd, kDwmwaBorderColor, kLineColor);
  SetDwmColorAttribute(hwnd, kDwmwaCaptionColor, kHeaderColor);
  SetDwmColorAttribute(hwnd, kDwmwaTextColor, kPrimaryTextColor);
}

void FillVerticalGradient(HDC dc, RECT rect, COLORREF top, COLORREF bottom) {
  const int height = rect.bottom - rect.top;
  if (height <= 0) {
    return;
  }

  for (int y = 0; y < height; ++y) {
    const int red = GetRValue(top) + (GetRValue(bottom) - GetRValue(top)) * y / height;
    const int green = GetGValue(top) + (GetGValue(bottom) - GetGValue(top)) * y / height;
    const int blue = GetBValue(top) + (GetBValue(bottom) - GetBValue(top)) * y / height;
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(red, green, blue));
    HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
    MoveToEx(dc, rect.left, rect.top + y, nullptr);
    LineTo(dc, rect.right, rect.top + y);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
  }
}

std::filesystem::path ModuleFolder() {
#ifdef MODLIST_PATCH_INSTALLER
  std::wstring buffer(kPatchPathCapacity, L'\0');
  const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), kPatchPathCapacity);
  if (size == 0 || size >= kPatchPathCapacity) return {};
  buffer.resize(size);
  return std::filesystem::path(buffer).parent_path();
#else
  wchar_t buffer[MAX_PATH]{};
  GetModuleFileNameW(nullptr, buffer, MAX_PATH);
  return std::filesystem::path(buffer).parent_path();
#endif
}

std::string Timestamp() {
  const auto now = std::chrono::system_clock::now();
  const auto time = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
  localtime_s(&tm, &time);
  std::ostringstream out;
  out << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
  return out.str();
}

std::filesystem::path AppLogPath() {
  const auto logFolder = ModuleFolder() / "logs";
  std::error_code ec;
  std::filesystem::create_directories(logFolder, ec);
  return logFolder / "modlist-installer.log";
}

#ifdef MODLIST_PATCH_INSTALLER
void SavePatchLog(std::string_view line) noexcept {
  if (g_patchLogFile && !g_patchLogFile->Append(line)) g_patchLogWriteFailed = true;
}
#endif

void AppendAppLog(const std::wstring& text) {
#ifdef MODLIST_PATCH_INSTALLER
  if (g_patchLogFile) SavePatchLog(Narrow(text));
#else
  std::lock_guard lock(g_appLogMutex);
  std::ofstream log(AppLogPath(), std::ios::binary | std::ios::app);
  if (log) {
    log << Timestamp() << " " << Narrow(text) << "\r\n";
  }
#endif
}

InstallRunLog::InstallRunLog() {
  static std::atomic_uint sequence{0};
  id_ = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) +
      L"-" + std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed) + 1);
  try {
    auto fields = L"schema=1 build=\"" + UiText("app_version", kInstallerBuildLabel) + L"\" build_id=";
    const auto buildId = modlist::BuildIdentity();
    fields.append(buildId.begin(), buildId.end());
    Record(L"run_start", fields);
  } catch (...) {
    Record(L"run_start", L"schema=1 build_id=unavailable");
  }
}

int64_t InstallRunLog::ElapsedMs(Clock::time_point at) const noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(at - started_).count();
}

void InstallRunLog::Record(std::wstring_view event, std::wstring_view fields) const noexcept {
  try {
    std::wostringstream line;
    line << L"INSTALL_PERF run=" << id_ << L" elapsed_ms=" << ElapsedMs()
         << L" event=" << event;
    if (!phase_.empty()) line << L" phase=" << phase_;
    if (!fields.empty()) line << L" " << fields;
    AppendAppLog(line.str());
  } catch (...) {
    // A diagnostic write must not interrupt installation.
  }
}

void InstallRunLog::EndPhase(Clock::time_point ended) noexcept {
  if (!phaseStarted_) return;
  const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(ended - *phaseStarted_);
  phaseStarted_.reset();
  try {
    Record(L"phase_end", L"duration_ms=" + std::to_wstring(duration.count()));
  } catch (...) {
  }
}

void InstallRunLog::Phase(std::wstring_view phase) noexcept {
  if (finished_) return;
  EndPhase();
  phase_ = phase;
  phaseStarted_ = Clock::now();
  Record(L"phase_start");
}

void InstallRunLog::Finish(std::wstring_view result, bool stopRequested) noexcept {
  if (finished_) return;
  finished_ = true;
  EndPhase();
  try {
    Record(L"run_end", L"result=" + std::wstring(result) +
        (stopRequested ? L" stop_requested=1" : L" stop_requested=0"));
  } catch (...) {
  }
}

std::wstring TailForLog(const std::string& text, size_t maxChars = 4000) {
  if (text.empty()) {
    return {};
  }
  if (text.size() <= maxChars) {
    return Widen(text);
  }
  return L"...\r\n" + Widen(text.substr(text.size() - maxChars));
}

std::wstring GetText(HWND hwnd) {
  const int length = GetWindowTextLengthW(hwnd);
  std::wstring text(static_cast<size_t>(length) + 1, L'\0');
  GetWindowTextW(hwnd, text.data(), length + 1);
  text.resize(static_cast<size_t>(length));
  return text;
}

void SetText(HWND hwnd, const std::wstring& text) {
  SetWindowTextW(hwnd, text.c_str());
}

void AppendLogToView(const std::wstring& text) {
  const int length = GetWindowTextLengthW(g_logEdit);
  SendMessageW(g_logEdit, EM_SETSEL, length, length);
  std::wstring line = text + L"\r\n";
  SendMessageW(g_logEdit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(line.c_str()));
  SendUiLog(text);
}

void AppendLog(const std::wstring& text) {
  AppendAppLog(text);
  AppendLogToView(text);
}

void PostLog(HWND hwnd, std::wstring text) {
  auto owned = std::make_unique<std::wstring>(std::move(text));
  if (PostMessageW(hwnd, kLogMessage, 0, reinterpret_cast<LPARAM>(owned.get()))) owned.release();
}

void PostProgress(HWND hwnd, int progress) {
  PostMessageW(hwnd, kProgressMessage, static_cast<WPARAM>(progress), 0);
}

void PostStatus(HWND hwnd, std::wstring text) {
  auto owned = std::make_unique<std::wstring>(std::move(text));
  if (PostMessageW(hwnd, kStatusMessage, 0, reinterpret_cast<LPARAM>(owned.get()))) owned.release();
}

void PostValidationFailed(HWND hwnd) {
  PostMessageW(hwnd, kValidationFailedMessage, 0, 0);
}

void PostManualInstallRequired(HWND hwnd,
                               const std::filesystem::path& source,
                               const std::filesystem::path& target) {
  auto* data = new ManualInstallRequiredData{source, target};
  if (!PostMessageW(hwnd, kInstallFilesFailedMessage, 0,
                    reinterpret_cast<LPARAM>(data))) {
    delete data;
  }
}

std::wstring PathToDisplay(const std::filesystem::path& path) {
  return path.wstring();
}

std::filesystem::path ExeFolder() {
  return ModuleFolder();
}

std::filesystem::path ArchiveFolder() {
  return modlist::LocateInstallerPackage(ExeFolder()).archiveFolder;
}

std::filesystem::path PackageFolder() {
  return modlist::LocateInstallerPackage(ExeFolder()).manifestPath.parent_path();
}

std::filesystem::path ManifestPath() {
  return modlist::LocateInstallerPackage(ExeFolder()).manifestPath;
}

std::wstring PackageOverlapMessage(const std::filesystem::path& target) {
  return L"Папка установки или распаковки пересекается с папкой установщика и архивов.\n\n"
      L"Пакет: " + PathToDisplay(ExeFolder()) + L"\nИтоговый путь: " + PathToDisplay(target) +
      L"\n\nВыберите другую папку установки или сначала переместите папку пакета в другое место. "
      L"Например, пакет D:\\Games\\Sky нельзя установить в D:\\Games\\Sky; выберите другой корневой каталог.";
}

std::optional<std::wstring> RuntimeOverlapError(const std::filesystem::path& folder) {
  if (!folder.empty() && modlist::InstallationOverlapsRuntime(folder)) {
    return L"Папка установки или распаковки пересекается со служебной папкой установщика.\n\n" +
        PathToDisplay(folder) + L"\n\nВыберите папку вне служебного кэша ModlistInstaller и не содержащую его.";
  }
  return std::nullopt;
}

bool PackageManifestFileExists() {
  std::error_code ec;
  return std::filesystem::exists(ManifestPath(), ec) && !ec;
}

void WriteLastSevenZipLog(const std::string& output) {
  if (output.empty()) {
    return;
  }
  std::error_code ec;
  const auto logFolder = AppLogPath().parent_path();
  std::filesystem::create_directories(logFolder, ec);
  std::ofstream log(logFolder / "last-7z-output.log", std::ios::binary);
  if (log) {
    log << output;
  }
}

std::optional<std::filesystem::path> PickFolder(HWND owner) {
  BROWSEINFOW browse{};
  browse.hwndOwner = owner;
  browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
#ifdef MODLIST_PATCH_INSTALLER
  browse.lpszTitle = L"Выберите папку сборки или её папку Stock Game.";
  browse.ulFlags |= BIF_NONEWFOLDERBUTTON;
#endif
  PIDLIST_ABSOLUTE idList = SHBrowseForFolderW(&browse);
  if (idList == nullptr) {
    return std::nullopt;
  }

#ifdef MODLIST_PATCH_INSTALLER
  std::wstring path(kPatchPathCapacity, L'\0');
  const bool ok = SHGetPathFromIDListEx(idList, path.data(), kPatchPathCapacity, GPFIDL_DEFAULT) != FALSE;
#else
  wchar_t path[MAX_PATH]{};
  const bool ok = SHGetPathFromIDListW(idList, path) != FALSE;
#endif
  CoTaskMemFree(idList);
  if (!ok) {
    return std::nullopt;
  }
#ifdef MODLIST_PATCH_INSTALLER
  return std::filesystem::path(path.c_str());
#else
  return std::filesystem::path(path);
#endif
}

HWND CreateLabel(HWND parent, const wchar_t* text, int x, int y, int width, int height) {
  return CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE,
                         x, y, width, height, parent, nullptr, g_instance, nullptr);
}

HWND CreateEdit(HWND parent, int id, int x, int y, int width, int height) {
  HWND edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                         x, y, width, height, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_instance, nullptr);
  SendMessageW(edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(8, 8));
  return edit;
}

HWND CreateCombo(HWND parent, int id, int x, int y, int width, int height) {
  return CreateWindowExW(0, L"COMBOBOX", L"",
                         WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST |
                             CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL,
                         x, y, width, height, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_instance, nullptr);
}

std::wstring ComboText(HWND combo) {
  const auto index = static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0));
  if (index == CB_ERR) {
    return {};
  }
  const auto length = static_cast<int>(SendMessageW(combo, CB_GETLBTEXTLEN, static_cast<WPARAM>(index), 0));
  if (length <= 0) {
    return {};
  }
  std::wstring text(static_cast<size_t>(length) + 1, L'\0');
  SendMessageW(combo, CB_GETLBTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(text.data()));
  text.resize(static_cast<size_t>(length));
  return text;
}

std::filesystem::path SelectedUnpackFolder() {
  return modlist::AutomaticUnpackFolder(
      std::filesystem::path(GetText(g_installEdit)));
}

void UpdateUnpackTargetLabel() {
  if (g_unpackTargetLabel == nullptr) {
    return;
  }
  const auto folder = SelectedUnpackFolder();
  if (folder.empty()) {
    const auto emptyText = UiText("unpack_target_empty", L"Выберите диск");
    SetText(g_unpackTargetLabel, emptyText);
    SendUiPath(L"unpackTarget", emptyText);
  } else {
    SetText(g_unpackTargetLabel, folder.wstring());
    SendUiPath(L"unpackTarget", folder.wstring());
  }
}

void PopulateDriveCombo() {
  if (g_unpackDriveCombo == nullptr) {
    return;
  }
  wchar_t drives[512]{};
  const DWORD length = GetLogicalDriveStringsW(static_cast<DWORD>(sizeof(drives) / sizeof(drives[0])), drives);
  int selected = -1;
  int index = 0;
  for (const wchar_t* drive = drives; length > 0 && *drive != L'\0'; drive += wcslen(drive) + 1) {
    const UINT type = GetDriveTypeW(drive);
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) {
      continue;
    }
    std::wstring item = drive;
    SendMessageW(g_unpackDriveCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
    if ((item.size() >= 2 && towupper(item[0]) == L'D') || selected < 0) {
      selected = index;
    }
    ++index;
  }
  if (selected >= 0) {
    SendMessageW(g_unpackDriveCombo, CB_SETCURSEL, static_cast<WPARAM>(selected), 0);
  }
  UpdateUnpackTargetLabel();
}

struct DrivePopupData {
  std::vector<std::wstring> drives;
  int selectedIndex = -1;
  int hotIndex = -1;
  int result = -1;
};

int DrivePopupIndexAt(HWND hwnd, const DrivePopupData& data, LPARAM lParam) {
  const int x = static_cast<short>(LOWORD(lParam));
  const int y = static_cast<short>(HIWORD(lParam));
  RECT client{};
  GetClientRect(hwnd, &client);
  if (x < 0 || y < 0 || x >= client.right || y >= client.bottom) {
    return -1;
  }
  const float dipY = static_cast<float>(y) * 96.0f /
                     static_cast<float>(GetDpiForWindow(hwnd));
  const int index = static_cast<int>((dipY - 1.0f) /
                                     g_nativeView.Theme().controlHeight);
  return index >= 0 && index < static_cast<int>(data.drives.size()) ? index : -1;
}

LRESULT CALLBACK DrivePopupProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
  auto* data = reinterpret_cast<DrivePopupData*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (message == WM_NCCREATE) {
    const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
    data = static_cast<DrivePopupData*>(create->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(data));
  }
  switch (message) {
    case WM_CREATE:
      SetCapture(hwnd);
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT paint{};
      BeginPaint(hwnd, &paint);
      if (data != nullptr) {
        g_nativeView.PaintDrivePopup(hwnd, data->drives, data->selectedIndex,
                                     data->hotIndex);
      }
      EndPaint(hwnd, &paint);
      return 0;
    }
    case WM_MOUSEMOVE:
      if (data != nullptr) {
        const int hotIndex = DrivePopupIndexAt(hwnd, *data, lParam);
        if (hotIndex != data->hotIndex) {
          data->hotIndex = hotIndex;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      }
      return 0;
    case WM_LBUTTONUP:
      if (data != nullptr) {
        data->result = DrivePopupIndexAt(hwnd, *data, lParam);
      }
      DestroyWindow(hwnd);
      return 0;
    case WM_KEYDOWN:
      if (data == nullptr || data->drives.empty()) {
        break;
      }
      if (wParam == VK_ESCAPE) {
        DestroyWindow(hwnd);
        return 0;
      }
      if (wParam == VK_RETURN || wParam == VK_SPACE) {
        data->result = data->hotIndex;
        DestroyWindow(hwnd);
        return 0;
      }
      if (wParam == VK_UP || wParam == VK_DOWN) {
        const int direction = wParam == VK_UP ? -1 : 1;
        const int count = static_cast<int>(data->drives.size());
        data->hotIndex = (data->hotIndex + direction + count) % count;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      break;
    case WM_DPICHANGED: {
      const auto* suggested = reinterpret_cast<const RECT*>(lParam);
      if (suggested != nullptr) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_CAPTURECHANGED:
      if (reinterpret_cast<HWND>(lParam) != hwnd && IsWindow(hwnd)) {
        DestroyWindow(hwnd);
      }
      return 0;
    case WM_NCDESTROY:
      if (GetCapture() == hwnd) {
        ReleaseCapture();
      }
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      return 0;
  }
  return DefWindowProcW(hwnd, message, wParam, lParam);
}

void ShowDriveMenu(HWND owner) {
  const int count = static_cast<int>(SendMessageW(g_unpackDriveCombo, CB_GETCOUNT, 0, 0));
  if (count <= 0) {
    SendUiError(UiText("drive_unavailable_title", L"Диск недоступен"),
                UiText("drive_unavailable_message", L"Не найден доступный диск для распаковки."));
    return;
  }
  DrivePopupData data;
  data.selectedIndex = static_cast<int>(SendMessageW(g_unpackDriveCombo, CB_GETCURSEL, 0, 0));
  data.hotIndex = data.selectedIndex >= 0 ? data.selectedIndex : 0;
  for (int i = 0; i < count; ++i) {
    const int length = static_cast<int>(SendMessageW(g_unpackDriveCombo, CB_GETLBTEXTLEN, i, 0));
    if (length <= 0) {
      continue;
    }
    std::wstring value(static_cast<size_t>(length) + 1, L'\0');
    SendMessageW(g_unpackDriveCombo, CB_GETLBTEXT, i, reinterpret_cast<LPARAM>(value.data()));
    value.resize(static_cast<size_t>(length));
    data.drives.push_back(std::move(value));
  }
  if (data.drives.empty()) {
    return;
  }

  constexpr const wchar_t* className = L"ModlistInstallerDrivePopup";
  WNDCLASSW windowClass{};
  windowClass.style = CS_DROPSHADOW;
  windowClass.lpfnWndProc = DrivePopupProc;
  windowClass.hInstance = g_instance;
  windowClass.lpszClassName = className;
  windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassW(&windowClass);

  HWND buttonWindow = GetDlgItem(owner, kDrivePickerButton);
  RECT button{};
  GetWindowRect(buttonWindow, &button);
  const UINT dpi = GetDpiForWindow(buttonWindow);
  const int popupWidth = button.right - button.left;
  const int popupHeight = MulDiv(
      static_cast<int>(std::lround(data.drives.size() *
                                   g_nativeView.Theme().controlHeight + 2.0f)),
      static_cast<int>(dpi), 96);
  MONITORINFO monitorInfo{};
  monitorInfo.cbSize = sizeof(monitorInfo);
  GetMonitorInfoW(MonitorFromRect(&button, MONITOR_DEFAULTTONEAREST), &monitorInfo);
  const int workLeft = static_cast<int>(monitorInfo.rcWork.left);
  const int workTop = static_cast<int>(monitorInfo.rcWork.top);
  const int workRight = static_cast<int>(monitorInfo.rcWork.right);
  const int workBottom = static_cast<int>(monitorInfo.rcWork.bottom);
  int x = std::clamp(static_cast<int>(button.left), workLeft,
                     std::max(workLeft, workRight - popupWidth));
  int y = button.bottom;
  if (y + popupHeight > workBottom) {
    y = button.top - popupHeight;
  }
  y = std::clamp(y, workTop, std::max(workTop, workBottom - popupHeight));

  HWND popup = CreateWindowExW(WS_EX_TOOLWINDOW, className, L"",
                               WS_POPUP, x, y, popupWidth, popupHeight,
                               owner, nullptr, g_instance, &data);
  if (popup == nullptr) {
    return;
  }
  ShowWindow(popup, SW_SHOWNORMAL);
  SetForegroundWindow(popup);
  SetFocus(popup);

  MSG popupMessage{};
  while (IsWindow(popup)) {
    const BOOL messageResult = GetMessageW(&popupMessage, nullptr, 0, 0);
    if (messageResult <= 0) {
      if (messageResult == 0) {
        PostQuitMessage(static_cast<int>(popupMessage.wParam));
      }
      break;
    }
    TranslateMessage(&popupMessage);
    DispatchMessageW(&popupMessage);
  }
  SetFocus(buttonWindow);
  if (data.result >= 0 && data.result < count) {
    SendMessageW(g_unpackDriveCombo, CB_SETCURSEL, data.result, 0);
    UpdateUnpackTargetLabel();
  }
}

LRESULT CALLBACK ButtonSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR refData) {
  (void)subclassId;
  (void)refData;
  switch (message) {
    case WM_MOUSEMOVE: {
      if (g_hotButton != hwnd) {
        if (g_hotButton != nullptr) {
          InvalidateRect(g_hotButton, nullptr, FALSE);
        }
        g_hotButton = hwnd;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      TRACKMOUSEEVENT track{};
      track.cbSize = sizeof(track);
      track.dwFlags = TME_LEAVE;
      track.hwndTrack = hwnd;
      TrackMouseEvent(&track);
      break;
    }
    case WM_MOUSELEAVE:
      if (g_hotButton == hwnd) {
        g_hotButton = nullptr;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      break;
    case WM_ENABLE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
      InvalidateRect(hwnd, nullptr, FALSE);
      break;
    case WM_NCDESTROY:
      if (g_hotButton == hwnd) {
        g_hotButton = nullptr;
      }
      RemoveWindowSubclass(hwnd, ButtonSubclassProc, 1);
      break;
  }
  return DefSubclassProc(hwnd, message, wParam, lParam);
}

HWND CreateButton(HWND parent, int id, const wchar_t* text, int x, int y, int width, int height) {
  HWND button = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                x, y, width, height, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                g_instance, nullptr);
  SetWindowSubclass(button, ButtonSubclassProc, 1, 0);
  return button;
}

HFONT CreateUiFont(int pointSize, UINT dpi, int weight = FW_NORMAL,
                   const wchar_t* family = L"Segoe UI") {
  const int height = -MulDiv(pointSize, static_cast<int>(dpi), 72);
  return CreateFontW(height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                      CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, family);
}

void SetControlFont(HWND hwnd, HFONT font) {
  if (hwnd != nullptr && font != nullptr) {
    SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
  }
}

void PaintInstallerChrome(HWND hwnd, HDC dc) {
  RECT rect{};
  GetClientRect(hwnd, &rect);
  const int width = rect.right - rect.left;
  const int height = rect.bottom - rect.top;
  constexpr int railWidth = 116;
  constexpr int headerHeight = 66;
  constexpr int footerHeight = 66;

  RECT content{0, 0, width, height};
  FillRect(dc, &content, g_contentBrush);

  RECT panel{railWidth, 0, width, height - footerHeight};
  FillRect(dc, &panel, g_panelBrush);

  RECT header{railWidth, 0, width, headerHeight};
  FillVerticalGradient(dc, header, RGB(31, 38, 42), kHeaderColor);

  RECT rail{0, 0, railWidth, height - footerHeight};
  HBRUSH railBrush = CreateSolidBrush(kRailColor);
  FillRect(dc, &rail, railBrush);
  DeleteObject(railBrush);

  RECT railDark{0, 0, 12, height - footerHeight};
  HBRUSH railDarkBrush = CreateSolidBrush(kRailDarkColor);
  FillRect(dc, &railDark, railDarkBrush);
  DeleteObject(railDarkBrush);

  RECT footer{0, height - footerHeight, width, height};
  FillVerticalGradient(dc, footer, kFooterColor, kPanelColor);

  HPEN linePen = CreatePen(PS_SOLID, 1, kLineColor);
  HPEN oldPen = static_cast<HPEN>(SelectObject(dc, linePen));
  MoveToEx(dc, railWidth, headerHeight, nullptr);
  LineTo(dc, width, headerHeight);
  MoveToEx(dc, 0, height - footerHeight, nullptr);
  LineTo(dc, width, height - footerHeight);
  MoveToEx(dc, railWidth, 0, nullptr);
  LineTo(dc, railWidth, height - footerHeight);
  SelectObject(dc, oldPen);
  DeleteObject(linePen);

  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, kMutedTextColor);
  HFONT oldFont = static_cast<HFONT>(SelectObject(dc, g_labelFont));
  RECT railText{18, 26, railWidth - 12, 88};
  DrawTextW(dc, L"MODLIST", -1, &railText, DT_LEFT | DT_TOP | DT_SINGLELINE);
  SelectObject(dc, g_titleFont);
  RECT railMark{18, 74, railWidth - 12, 132};
  DrawTextW(dc, L"III", -1, &railMark, DT_LEFT | DT_TOP | DT_SINGLELINE);
  SelectObject(dc, oldFont);
}

void DrawNsisButton(const DRAWITEMSTRUCT& item) {
  const int controlId = GetDlgCtrlID(item.hwndItem);
  modlist::NativeButtonStyle style = modlist::NativeButtonStyle::Normal;
  if (controlId == kDrivePickerButton) {
    style = modlist::NativeButtonStyle::Input;
  } else if (controlId == kStartButton || controlId == kNextButton ||
             controlId == IDOK || controlId == IDYES) {
    style = modlist::NativeButtonStyle::Primary;
  } else if (controlId == kStopButton) {
    style = modlist::NativeButtonStyle::Danger;
  }
#ifdef MODLIST_PATCH_INSTALLER
  if ((controlId == kAutomaticMode && g_patchMode == PatchMode::Automatic) ||
      (controlId == kManualMode && g_patchMode == PatchMode::Manual)) {
    style = modlist::NativeButtonStyle::Selected;
  }
#endif
  g_nativeView.DrawButton(item, style, item.hwndItem == g_hotButton);
}

void RecreateUiFonts(HWND hwnd) {
  const UINT dpi = GetDpiForWindow(hwnd);
  const int bodyPointSize = std::max(
      8, static_cast<int>(std::lround(g_nativeView.Theme().fontSize * 0.75f)));
  HFONT stepFont = CreateUiFont(10, dpi, FW_SEMIBOLD);
  HFONT titleFont = CreateUiFont(22, dpi, FW_NORMAL, L"Georgia");
  HFONT bodyFont = CreateUiFont(bodyPointSize, dpi, FW_NORMAL,
                                g_nativeView.Theme().fontFamily.c_str());
  HFONT labelFont = CreateUiFont(9, dpi, FW_SEMIBOLD);

  SetControlFont(g_stepLabel, stepFont);
  SetControlFont(g_welcomeTitle, titleFont);
  SetControlFont(g_welcomeBody, bodyFont);
  SetControlFont(g_downloadLabel, labelFont);
  SetControlFont(g_unpackDriveLabel, labelFont);
  SetControlFont(g_unpackTargetLabel, bodyFont);
  SetControlFont(g_installLabel, labelFont);
  SetControlFont(g_downloadEdit, bodyFont);
  SetControlFont(g_unpackDriveCombo, bodyFont);
  SetControlFont(GetDlgItem(hwnd, kDrivePickerButton), bodyFont);
  SetControlFont(g_installEdit, bodyFont);
  SetControlFont(g_statusLabel, bodyFont);
  SetControlFont(g_logEdit, bodyFont);
  SetControlFont(GetDlgItem(hwnd, kDownloadBrowse), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kInstallBrowse), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kValidateButton), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kStartButton), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kUnpackButton), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kPauseButton), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kStopButton), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kOpenLogButton), bodyFont);
#ifdef MODLIST_PATCH_INSTALLER
  SetControlFont(GetDlgItem(hwnd, kAutomaticMode), bodyFont);
  SetControlFont(GetDlgItem(hwnd, kManualMode), bodyFont);
#endif
  SetControlFont(g_previousButton, bodyFont);
  SetControlFont(g_nextButton, bodyFont);

  DeleteObject(g_stepFont);
  DeleteObject(g_titleFont);
  DeleteObject(g_bodyFont);
  DeleteObject(g_labelFont);
  g_stepFont = stepFont;
  g_titleFont = titleFont;
  g_bodyFont = bodyFont;
  g_labelFont = labelFont;
}

struct DialogAction {
  int id;
  std::wstring label;
  int width;
  std::function<void(HWND)> onClick = {};
};

struct ThemedDialogData {
  std::wstring title;
  std::wstring message;
  bool confirmation = false;
  int result = IDCANCEL;
  HWND disabledOwner = nullptr;
  HFONT messageFont = nullptr;
  std::vector<DialogAction> actions;
  int actionWidth = 0;
};

void SetThemedMessageFont(HWND dialog, ThemedDialogData* data) {
  if (data == nullptr) return;
  const auto& theme = g_nativeView.Theme();
  const int dpi = static_cast<int>(GetDpiForWindow(dialog));
  HFONT font = CreateFontW(-MulDiv(static_cast<int>(theme.fontSize), dpi, 96),
      0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
      CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, theme.fontFamily.c_str());
  SendMessageW(GetDlgItem(dialog, kThemedMessageText), WM_SETFONT,
      reinterpret_cast<WPARAM>(font != nullptr ? font : GetStockObject(DEFAULT_GUI_FONT)), TRUE);
  if (data->messageFont != nullptr) DeleteObject(data->messageFont);
  data->messageFont = font;
}

LONG ThemedMessageContentHeight(HWND dialog) {
  const HWND control = GetDlgItem(dialog, kThemedMessageText);
  const LONG lines = std::max(1L, static_cast<LONG>(SendMessageW(control, EM_GETLINECOUNT, 0, 0)));
  HDC dc = GetDC(control);
  const auto font = reinterpret_cast<HFONT>(SendMessageW(control, WM_GETFONT, 0, 0));
  const auto previous = SelectObject(dc, font != nullptr ? font : GetStockObject(DEFAULT_GUI_FONT));
  TEXTMETRICW metrics{};
  GetTextMetricsW(dc, &metrics);
  SelectObject(dc, previous);
  ReleaseDC(control, dc);
  return lines * std::max(1L, metrics.tmHeight) + MulDiv(4, static_cast<int>(GetDpiForWindow(dialog)), 96);
}

void LayoutThemedMessage(HWND dialog, int width, int height) {
  const HWND control = GetDlgItem(dialog, kThemedMessageText);
  if (control == nullptr) return;
  const int dpi = static_cast<int>(GetDpiForWindow(dialog));
  const int margin = MulDiv(28, dpi, 96);
  const int top = MulDiv(67, dpi, 96);
  const int available = std::max(1, height - top -
      MulDiv(static_cast<int>(g_nativeView.Theme().footerHeight) + 14, dpi, 96));
  const int contentWidth = std::max(1, width - 2 * margin);
  ShowScrollBar(control, SB_VERT, FALSE);
  MoveWindow(control, margin, top, contentWidth, available, FALSE);
  const LONG contentHeight = ThemedMessageContentHeight(dialog);
  const bool scroll = contentHeight > available;
  ShowScrollBar(control, SB_VERT, scroll);
  const int textHeight = scroll ? available : static_cast<int>(contentHeight);
  MoveWindow(control, margin, top + (available - textHeight) / 2,
             contentWidth, textHeight, TRUE);
}

void RestoreThemedDialogOwner(ThemedDialogData* data) {
  if (data != nullptr && data->disabledOwner != nullptr) {
    const HWND owner = std::exchange(data->disabledOwner, nullptr);
    if (IsWindow(owner)) EnableWindow(owner, TRUE);
  }
}

void EndThemedDialog(HWND hwnd, int result) {
  auto* data = reinterpret_cast<ThemedDialogData*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (data != nullptr) data->result = result;
  // Re-enable before destruction so Windows can reactivate the owner correctly.
  RestoreThemedDialogOwner(data);
  DestroyWindow(hwnd);
}

LRESULT CALLBACK ThemedDialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
  auto* data = reinterpret_cast<ThemedDialogData*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (message == WM_NCCREATE) {
    const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
    data = static_cast<ThemedDialogData*>(create->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(data));
  }
  switch (message) {
    case WM_CREATE: {
      ApplyWindowFrameTheme(hwnd);
      std::wstring text;
      if (data != nullptr) {
        for (const wchar_t ch : data->message) {
          if (ch == L'\n' && (text.empty() || text.back() != L'\r')) text += L'\r';
          text += ch;
        }
      }
      const HWND messageControl = CreateWindowExW(0, L"EDIT", L"",
          WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_CENTER | ES_AUTOVSCROLL,
          0, 0, 1, 1, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kThemedMessageText)),
          g_instance, nullptr);
      if (messageControl == nullptr) return -1;
      SetWindowTheme(messageControl, L"DarkMode_Explorer", nullptr);
      SetThemedMessageFont(hwnd, data);
      RECT client{};
      GetClientRect(hwnd, &client);
      LayoutThemedMessage(hwnd, client.right, client.bottom);
      SetWindowTextW(messageControl, text.c_str());
      if (data != nullptr && !data->actions.empty()) {
        for (const auto& action : data->actions) {
          if (!CreateButton(hwnd, action.id, action.label.c_str(), 0, 0, 1, 1)) return -1;
        }
      } else if (data != nullptr && data->confirmation) {
        CreateButton(hwnd, IDYES, UiText("button_yes", L"Да").c_str(), 0, 0, 96, 32);
        CreateButton(hwnd, IDNO, UiText("button_no", L"Нет").c_str(), 0, 0, 96, 32);
      } else {
        CreateButton(hwnd, IDOK, UiText("button_ok", L"OK").c_str(), 0, 0, 96, 32);
      }
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT paint{};
      BeginPaint(hwnd, &paint);
      if (data != nullptr) {
        g_nativeView.PaintDialog(hwnd, paint.hdc, data->title);
      }
      EndPaint(hwnd, &paint);
      return 0;
    }
    case WM_SIZE: {
      const int width = LOWORD(lParam);
      const int height = HIWORD(lParam);
      const int dpi = static_cast<int>(GetDpiForWindow(hwnd));
      const int buttonWidth = MulDiv(96, dpi, 96);
      const int buttonHeight = MulDiv(32, dpi, 96);
      const int bottom = MulDiv(13, dpi, 96);
      const int gap = MulDiv(8, dpi, 96);
      const int y = height - bottom - buttonHeight;
      LayoutThemedMessage(hwnd, width, height);
      if (data != nullptr && !data->actions.empty()) {
        const int gaps = (static_cast<int>(data->actions.size()) - 1) * gap;
        const int space = std::min(MulDiv(data->actionWidth, dpi, 96), std::max(1, width - gaps - gap * 2));
        int x = (width - space - gaps) / 2;
        for (const auto& action : data->actions) {
          const int w = MulDiv(action.width, space, data->actionWidth);
          MoveWindow(GetDlgItem(hwnd, action.id), x, y, w, buttonHeight, TRUE);
          x += w + gap;
        }
      } else if (data != nullptr && data->confirmation) {
        const int groupWidth = buttonWidth * 2 + gap;
        const int x = (width - groupWidth) / 2;
        MoveWindow(GetDlgItem(hwnd, IDNO), x, y, buttonWidth, buttonHeight, TRUE);
        MoveWindow(GetDlgItem(hwnd, IDYES), x + buttonWidth + gap, y,
                   buttonWidth, buttonHeight, TRUE);
      } else {
        MoveWindow(GetDlgItem(hwnd, IDOK), (width - buttonWidth) / 2, y,
                   buttonWidth, buttonHeight, TRUE);
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_DPICHANGED: {
      SetThemedMessageFont(hwnd, data);
      const auto* suggested = reinterpret_cast<const RECT*>(lParam);
      if (suggested != nullptr) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
      const auto dc = reinterpret_cast<HDC>(wParam);
      const auto& theme = g_nativeView.Theme();
      const auto color = [](uint32_t value) { return RGB((value >> 16) & 255, (value >> 8) & 255, value & 255); };
      SetTextColor(dc, color(theme.muted));
      SetBkColor(dc, color(theme.panel));
      SetDCBrushColor(dc, color(theme.panel));
      return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
    }
    case WM_DRAWITEM: {
      const auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
      if (item != nullptr && item->CtlType == ODT_BUTTON) {
        DrawNsisButton(*item);
        return TRUE;
      }
      break;
    }
    case WM_COMMAND: {
      const int id = LOWORD(wParam);
      if (data && HIWORD(wParam) == BN_CLICKED) {
        for (const auto& action : data->actions) {
          if (id != action.id) continue;
          if (action.onClick) action.onClick(hwnd);
          else EndThemedDialog(hwnd, id);
          return 0;
        }
      }
      if (id == IDOK || id == IDYES || id == IDNO || id == IDCANCEL) {
#ifdef MODLIST_PATCH_INSTALLER
        EndThemedDialog(hwnd, id);
#else
        EndThemedDialog(hwnd, id == IDCANCEL
            ? (data != nullptr && data->confirmation ? IDNO : IDOK) : id);
#endif
        return 0;
      }
      break;
    }
    case WM_KEYDOWN:
      if (wParam == VK_ESCAPE) {
        SendMessageW(hwnd, WM_COMMAND, IDCANCEL, 0);
        return 0;
      }
      break;
    case WM_CLOSE:
      SendMessageW(hwnd, WM_COMMAND, IDCANCEL, 0);
      return 0;
    case WM_DESTROY:
      RestoreThemedDialogOwner(data);
      return 0;
    case WM_NCDESTROY:
      if (data != nullptr && data->messageFont != nullptr) {
        DeleteObject(data->messageFont);
        data->messageFont = nullptr;
      }
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      break;
  }
  return DefWindowProcW(hwnd, message, wParam, lParam);
}

int ShowThemedMessage(HWND owner,
                      const std::wstring& title,
                      const std::wstring& message,
                      bool confirmation = false,
                      std::vector<DialogAction> actions = {}) {
  if (owner != nullptr && !IsWindow(owner)) owner = nullptr;
  const bool ownerMinimized = owner != nullptr && IsIconic(owner);
  AppendAppLog(L"UI: opening themed message; owner minimized=" +
               std::to_wstring(ownerMinimized) + L"; title=" + title);
  // Owned popups are hidden while their owner is minimized.
  if (ownerMinimized) ShowWindow(owner, SW_RESTORE);
  if (owner != nullptr) {
    RedrawWindow(owner, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
  }
  static bool registered = false;
  constexpr wchar_t className[] = L"ModlistInstallerThemedDialog";
  if (!registered) {
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = ThemedDialogProc;
    windowClass.hInstance = g_instance;
    windowClass.lpszClassName = className;
    windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    windowClass.hIcon = LoadIconW(g_instance, MAKEINTRESOURCEW(IDI_MODLIST_INSTALLER));
    windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    if (RegisterClassW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      AppendAppLog(L"UI: themed message class registration failed; Windows error=" +
                   std::to_wstring(GetLastError()));
#ifdef MODLIST_PATCH_INSTALLER
      return IDCANCEL;
#else
      return confirmation ? IDNO : IDOK;
#endif
    }
    registered = true;
  }

  ThemedDialogData data;
  data.title = title;
  data.message = message;
  data.confirmation = confirmation;
  data.actions = std::move(actions);
  for (const auto& action : data.actions) data.actionWidth += action.width;
#ifndef MODLIST_PATCH_INSTALLER
  data.result = confirmation ? IDNO : IDOK;
#endif

  const UINT dpi = owner != nullptr ? GetDpiForWindow(owner) : GetDpiForSystem();
  const int dialogWidth = std::max(480, data.actionWidth + 32 + static_cast<int>(data.actions.size()) * 8);
  RECT windowRect{0, 0, MulDiv(dialogWidth, static_cast<int>(dpi), 96),
                  MulDiv(250, static_cast<int>(dpi), 96)};
  constexpr DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
  AdjustWindowRectExForDpi(&windowRect, style, FALSE, WS_EX_DLGMODALFRAME, dpi);
  MONITORINFO monitor{sizeof(monitor)};
  const HMONITOR targetMonitor = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
  if (!GetMonitorInfoW(targetMonitor, &monitor)) {
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &monitor.rcWork, 0);
  }
  const RECT work = monitor.rcWork;
  const LONG width = std::min(windowRect.right - windowRect.left,
                              std::max(1L, work.right - work.left));
  LONG height = std::min(windowRect.bottom - windowRect.top,
                               std::max(1L, work.bottom - work.top));
  RECT anchor = work;
  RECT intersection{};
  RECT ownerRect{};
  if (owner != nullptr && GetWindowRect(owner, &ownerRect) &&
      IntersectRect(&intersection, &ownerRect, &work)) anchor = ownerRect;
  const LONG x = std::clamp(anchor.left + (anchor.right - anchor.left - width) / 2,
                             work.left, std::max(work.left, work.right - width));
  LONG y = std::clamp(anchor.top + (anchor.bottom - anchor.top - height) / 2,
                             work.top, std::max(work.top, work.bottom - height));
  HWND dialog = CreateWindowExW(
      WS_EX_DLGMODALFRAME, className, title.c_str(), style,
      x, y, width, height,
      owner, nullptr, g_instance, &data);
  if (dialog == nullptr) {
    AppendAppLog(L"UI: themed message creation failed; Windows error=" +
                 std::to_wstring(GetLastError()));
    return data.result;
  }
  RECT client{};
  GetClientRect(dialog, &client);
  // Use the native text control's actual wrapped lines, bounded by the monitor.
  const LONG desiredHeight = ThemedMessageContentHeight(dialog) + height - client.bottom +
      MulDiv(67 + 14 + static_cast<int>(g_nativeView.Theme().footerHeight),
             static_cast<int>(GetDpiForWindow(dialog)), 96);
  height = std::clamp(desiredHeight, height, std::max(height, work.bottom - work.top));
  y = std::clamp(anchor.top + (anchor.bottom - anchor.top - height) / 2,
                 work.top, std::max(work.top, work.bottom - height));
  SetWindowPos(dialog, nullptr, x, y, width, height, SWP_NOACTIVATE | SWP_NOZORDER);
  if (owner != nullptr && IsWindowEnabled(owner)) {
    data.disabledOwner = owner;
    EnableWindow(owner, FALSE);
  }
  ShowWindow(dialog, SW_SHOW);
  SetForegroundWindow(dialog);
  SetActiveWindow(dialog);
  SetFocus(GetDlgItem(dialog, confirmation ? IDNO : GetDlgItem(dialog, IDOK) ? IDOK : kThemedMessageText));
  UpdateWindow(dialog);
  AppendAppLog(L"UI: themed message shown; x=" + std::to_wstring(x) +
               L"; y=" + std::to_wstring(y));

  MSG messageData{};
  std::optional<int> quitCode;
  while (IsWindow(dialog)) {
    const BOOL messageResult = GetMessageW(&messageData, nullptr, 0, 0);
    if (messageResult <= 0) {
      AppendAppLog(L"UI: themed message loop stopped; result=" +
                   std::to_wstring(messageResult) + L"; code=" + std::to_wstring(messageData.wParam));
      if (messageResult == 0) {
        quitCode = static_cast<int>(messageData.wParam);
      } else {
        AppendAppLog(L"UI: themed message loop failed; Windows error=" +
                     std::to_wstring(GetLastError()));
      }
      break;
    }
    if (!IsDialogMessageW(dialog, &messageData)) {
      TranslateMessage(&messageData);
      DispatchMessageW(&messageData);
    }
  }
  if (IsWindow(dialog)) EndThemedDialog(dialog, data.result);
  RestoreThemedDialogOwner(&data);
  if (owner != nullptr && IsWindow(owner)) {
    if (IsWindowEnabled(owner)) SetForegroundWindow(owner);
  }
  AppendAppLog(L"UI: themed message closed; result=" + std::to_wstring(data.result));
  if (quitCode.has_value()) PostQuitMessage(*quitCode);
  return data.result;
}

void ShowControl(HWND hwnd, bool visible) {
  if (hwnd != nullptr) {
    ShowWindow(hwnd, visible ? SW_SHOW : SW_HIDE);
  }
}

void ShowControl(HWND parent, int id, bool visible) {
  ShowControl(GetDlgItem(parent, id), visible);
}

void HideNativeControls(HWND hwnd) {
  ShowControl(g_stepLabel, false);
  ShowControl(g_welcomeTitle, false);
  ShowControl(g_welcomeBody, false);
  ShowControl(g_downloadLabel, false);
  ShowControl(g_unpackDriveLabel, false);
  ShowControl(g_unpackTargetLabel, false);
  ShowControl(g_installLabel, false);
  ShowControl(g_downloadEdit, false);
  ShowControl(g_unpackDriveCombo, false);
  ShowControl(g_installEdit, false);
  ShowControl(g_logEdit, false);
  ShowControl(g_progress, false);
  ShowControl(g_statusLabel, false);
  ShowControl(g_previousButton, false);
  ShowControl(g_nextButton, false);
  ShowControl(hwnd, kDownloadBrowse, false);
  ShowControl(hwnd, kInstallBrowse, false);
  ShowControl(hwnd, kValidateButton, false);
  ShowControl(hwnd, kStartButton, false);
  ShowControl(hwnd, kUnpackButton, false);
  ShowControl(hwnd, kPauseButton, false);
  ShowControl(hwnd, kStopButton, false);
}

std::wstring WizardPageTitle(WizardPage page) {
  (void)page;
  return L"";
}

std::wstring UiStepForPage(WizardPage page) {
  switch (page) {
    case WizardPage::Welcome:
      return L"Добро пожаловать";
    case WizardPage::Folders:
      return L"Путь установки";
    case WizardPage::Activity:
      return g_workerRunning.load() ? L"Установка" : L"Проверка файлов";
  }
  return L"Добро пожаловать";
}

std::vector<std::wstring> AvailableDrives() {
  std::vector<std::wstring> drives;
  wchar_t buffer[512]{};
  const DWORD length = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(buffer)), buffer);
  for (const wchar_t* drive = buffer; length > 0 && *drive != L'\0'; drive += wcslen(drive) + 1) {
    const UINT type = GetDriveTypeW(drive);
    if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) {
      drives.emplace_back(drive);
    }
  }
  return drives;
}

std::wstring JsonArray(const std::vector<std::wstring>& values) {
  std::wostringstream out;
  out << L"[";
  for (size_t i = 0; i < values.size(); ++i) {
    if (i > 0) {
      out << L",";
    }
    out << JsonString(values[i]);
  }
  out << L"]";
  return out.str();
}

std::filesystem::path FinalInstallFolder(const std::filesystem::path& selectedRoot) {
  if (selectedRoot.empty() || g_archiveFolderName.empty()) {
    return {};
  }
  auto result = modlist::ResolveArchiveInstallFolder(
      selectedRoot, Narrow(g_archiveFolderName));
  return result.ok() ? result.value() : std::filesystem::path{};
}

bool IsWindowEnabledSafe(HWND hwnd) {
  return hwnd != nullptr && IsWindowEnabled(hwnd) != FALSE;
}

void InvalidateDipArea(const D2D1_RECT_F& dipArea) {
  if (g_mainWindow == nullptr) {
    return;
  }
  RECT area = g_nativeView.ToPixels(g_mainWindow, dipArea);
  const int padding = MulDiv(2, static_cast<int>(GetDpiForWindow(g_mainWindow)), 96);
  InflateRect(&area, padding, padding);
  InvalidateRect(g_mainWindow, &area, FALSE);
}

void InvalidateActivityArea() {
  if (g_mainWindow == nullptr) {
    return;
  }
  const auto layout = g_nativeView.CalculateLayout(g_mainWindow);
  D2D1_RECT_F area = layout.statusArea;
  area.bottom = layout.progressBar.bottom;
  InvalidateDipArea(area);
}

void SendUiProgress(int percent, const std::wstring& status) {
  const int nextProgress = std::clamp(percent, 0, 100);
  bool changed = nextProgress != g_progressPercent;
  g_progressPercent = nextProgress;
  if (!status.empty() && status != g_statusText) {
    g_statusText = status;
    changed = true;
  }
  if (changed) {
    InvalidateActivityArea();
  }
}

void SendUiStatus(const std::wstring& status) {
  if (status == g_statusText) {
    return;
  }
  g_statusText = status;
  InvalidateActivityArea();
}

void SendUiLog(const std::wstring& message) {
  (void)message;
}

void SendUiStep(const std::wstring& stepName) {
  (void)stepName;
}

void SendUiPath(const std::wstring& fieldName, const std::wstring& path) {
  (void)path;
  if (g_mainWindow != nullptr) {
    if (fieldName == L"installFolder") {
      InvalidateDipArea(g_nativeView.CalculateLayout(g_mainWindow).finalPath);
    } else {
      InvalidateRect(g_mainWindow, nullptr, FALSE);
    }
  }
}

void SendUiOption(const std::wstring& optionName, bool value) {
  (void)optionName;
  (void)value;
}

void SendUiError(const std::wstring& title, const std::wstring& message) {
  ShowThemedMessage(g_mainWindow, title, message);
}

void SendUiCleanupConfirm(const PendingFolderCleanup& folders) {
  std::wstring message = UiText(
      "cleanup_intro", L"Подтвердите удаление файлов из указанных папок:");
  if (!folders.unpackFolder.empty()) {
    message += L"\n\n" + UiText("cleanup_owned_staging", L"Рабочая папка этого пакета (подтверждена меткой владельца):") +
               L"\n" + PathToDisplay(folders.unpackFolder);
  }
  if (!folders.installFolder.empty()) {
    message += L"\n\n" + UiText("cleanup_explicit_final", L"Выбранная итоговая папка будет полностью перезаписана. Все её файлы будут удалены:") +
               L"\n" + PathToDisplay(folders.installFolder);
  }
  message += L"\n\n" + UiText("cleanup_question", L"Очистить указанные папки и продолжить установку?");
  if (ShowThemedMessage(g_mainWindow, UiText("cleanup_title", L"Очистить папки?"),
                        message, true) == IDYES) {
    ConfirmPendingFolderCleanup(g_mainWindow);
  } else {
    CancelPendingFolderCleanup();
  }
}

void SendUiButtonEnabled(const std::wstring& buttonName, bool enabled) {
  (void)buttonName;
  (void)enabled;
}

void SendUiState() {
  if (g_mainWindow != nullptr) {
    InvalidateRect(g_mainWindow, nullptr, FALSE);
  }
}

void Layout(HWND hwnd) {
  auto layout = g_nativeView.CalculateLayout(hwnd);
  const auto move = [hwnd](HWND control, const D2D1_RECT_F& dipRect) {
    if (control == nullptr) {
      return;
    }
    const RECT rect = g_nativeView.ToPixels(hwnd, dipRect);
    MoveWindow(control, rect.left, rect.top, rect.right - rect.left,
               rect.bottom - rect.top, TRUE);
  };
#ifdef MODLIST_PATCH_INSTALLER
  move(GetDlgItem(hwnd, kAutomaticMode), layout.automaticMode);
  move(GetDlgItem(hwnd, kManualMode), layout.manualMode);
  layout.startButton.left -= 56.0f;
#endif
  move(g_installEdit, layout.installEdit);
  move(GetDlgItem(hwnd, kInstallBrowse), layout.browseButton);
  move(g_logEdit, layout.logEdit);
  move(GetDlgItem(hwnd, kOpenLogButton), layout.openLogButton);
  move(GetDlgItem(hwnd, kStartButton), layout.startButton);
  move(GetDlgItem(hwnd, kStopButton), layout.stopButton);
}

std::wstring FormatBytes(uintmax_t bytes);
std::wstring FormatBytesPerSecond(uintmax_t bytesPerSecond);
std::wstring FormatEta(int seconds);
std::string HexDigest(const std::array<uint8_t, 32>& digest);
size_t SelectHashWorkerCount(const std::filesystem::path& folder, size_t fileCount);
std::optional<std::filesystem::path> FindFirstArchivePart(const std::filesystem::path& folder);
std::optional<modlist::Manifest> LoadPackageManifest(std::wstring& message,
                                                    std::string* manifestSha256 = nullptr);
std::optional<std::filesystem::path> ArchivePartFromManifest(const modlist::Manifest& manifest);

modlist::Result<modlist::PackageDiscovery> ReadPackageFromUi() {
  auto package = modlist::DiscoverPackageNear(PackageFolder(), false);
  if (package.ok() && !package.value().firstArchivePart.has_value()) {
    package.value().firstArchivePart = FindFirstArchivePart(ArchiveFolder());
  }
  if (package.ok() && !package.value().firstArchivePart.has_value()) {
    std::wstring message;
    auto manifest = LoadPackageManifest(message);
    if (manifest.has_value()) {
      package.value().firstArchivePart = ArchivePartFromManifest(*manifest);
    }
  }
  return package;
}

std::optional<modlist::Manifest> LoadPackageManifest(std::wstring& message,
                                                    std::string* manifestSha256) {
  std::error_code ec;
  const auto path = ManifestPath();
  if (!std::filesystem::exists(path, ec) || ec) {
    message = L"Файл проверки не обнаружен";
    return std::nullopt;
  }

  modlist::ManifestLoader loader;
  auto manifest = loader.LoadFromFile(path, manifestSha256);
  if (!manifest.ok()) {
    message = L"Файл проверки: " + Widen(manifest.error());
    return std::nullopt;
  }
  if (manifest.value().deletePaths) {
    message = L"Это пакет обновления. Запустите modlist-patch-installer.exe.";
    return std::nullopt;
  }

  message = L"Файл проверки загружен: " + PathToDisplay(path);
  return std::move(manifest.value());
}

uintmax_t ManifestRequiredBytes(const modlist::Manifest& manifest) {
  uintmax_t total = 0;
  for (const auto& file : manifest.files) {
    total += file.size;
  }
  return total;
}

std::optional<std::filesystem::path> ArchivePartFromManifest(const modlist::Manifest& manifest) {
  if (manifest.extract.firstArchivePart.empty()) {
    return std::nullopt;
  }
  return ArchiveFolder() / manifest.extract.firstArchivePart;
}

bool VerifyPackageManifest(HWND hwnd, const modlist::Manifest& manifest) {
  PostStatus(hwnd, L"Verifying manifest SHA-256");
  PostLog(hwnd, L"Проверка SHA-256 для " + std::to_wstring(manifest.files.size()) + L" архива(ов)...");

  const uintmax_t totalBytes = ManifestRequiredBytes(manifest);
  std::atomic<uintmax_t> doneBytes{0};
  std::atomic_bool failed{false};
  const auto startedAt = std::chrono::steady_clock::now();
  std::mutex jobsMutex;
  modlist::ProgressThrottle validationThrottle;
  std::deque<modlist::ManifestFile> jobs;
  for (const auto& file : manifest.files) {
    jobs.push_back(file);
  }

  auto reportFailure = [&](std::wstring message) {
    bool expected = false;
    if (failed.compare_exchange_strong(expected, true)) {
      PostLog(hwnd, std::move(message));
      PostValidationFailed(hwnd);
    }
  };

  auto postProgress = [&]() {
    if (!validationThrottle.ShouldReport()) return;
    const uintmax_t done = doneBytes.load();
    const int percent = totalBytes > 0 ? static_cast<int>((done * 100) / totalBytes) : 0;
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - startedAt).count();
    uintmax_t speed = 0;
    int eta = -1;
    if (elapsed > 0 && done > 0) {
      speed = done / static_cast<uintmax_t>(elapsed);
      if (speed > 0 && totalBytes > done) {
        eta = static_cast<int>((totalBytes - done) / speed);
      }
    }
    PostProgress(hwnd, (percent * 35) / 100);
    PostStatus(hwnd,
               L"Проверка " + std::to_wstring(percent) + L"% | " +
                   FormatBytes(done) + L" / " + FormatBytes(totalBytes) +
                   L" | " + FormatBytesPerSecond(speed) +
                   L" | Осталось: " + FormatEta(eta) +
                   L" | Прошло " + FormatEta(static_cast<int>(elapsed)));
  };

  const size_t workerCount = SelectHashWorkerCount(ArchiveFolder(), manifest.files.size());
  PostLog(hwnd, workerCount == 1
                    ? L"Manifest validation workers: 1 (sequential HDD-friendly read)"
                    : L"Manifest validation workers: " + std::to_wstring(workerCount) + L" (SSD parallel read)");

  auto worker = [&]() {
    std::vector<uint8_t> buffer(4 * 1024 * 1024);
    while (!g_stopRequested.load() && !failed.load()) {
      modlist::ManifestFile expected;
      {
        std::lock_guard<std::mutex> lock(jobsMutex);
        if (jobs.empty()) {
          return;
        }
        expected = jobs.front();
        jobs.pop_front();
      }

      if (!modlist::IsSafeManifestRelativePath(expected.path)) {
        reportFailure(L"Ошибка проверки для " + PathToDisplay(expected.path) + L": небезопасный путь");
        return;
      }

      const auto fullPath = ArchiveFolder() / expected.path;
      std::error_code ec;
      if (!std::filesystem::exists(fullPath, ec) || !std::filesystem::is_regular_file(fullPath, ec)) {
        reportFailure(L"Ошибка проверки для " + PathToDisplay(expected.path) + L": не хватает файла");
        return;
      }
      const auto actualSize = std::filesystem::file_size(fullPath, ec);
      if (ec || actualSize != expected.size) {
        reportFailure(L"Ошибка проверки для " + PathToDisplay(expected.path) + L": не совпадает размер");
        return;
      }

      PostLog(hwnd, L"Проверка " + PathToDisplay(expected.path));
      std::ifstream input(fullPath, std::ios::binary);
      if (!input) {
        reportFailure(L"Ошибка проверки для " + PathToDisplay(expected.path) + L": невозможно открыть файл");
        return;
      }

      modlist::Sha256 sha;
      while (input && !g_stopRequested.load() && !failed.load()) {
        input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto read = input.gcount();
        if (read <= 0) {
          break;
        }
        sha.Update(buffer.data(), static_cast<size_t>(read));
        doneBytes += static_cast<uintmax_t>(read);
        postProgress();
      }
      if (g_stopRequested.load() || failed.load()) {
        return;
      }

      const auto actualHash = HexDigest(sha.Final());
      if (actualHash != expected.sha256) {
        reportFailure(L"Ошибка проверки для " + PathToDisplay(expected.path) + L": не совпадает SHA256");
        return;
      }
    }
  };

  std::vector<std::thread> workers;
  workers.reserve(workerCount);
  for (size_t i = 0; i < workerCount; ++i) {
    workers.emplace_back(worker);
  }
  for (auto& thread : workers) {
    if (thread.joinable()) {
      thread.join();
    }
  }

  if (g_stopRequested.load()) {
    PostLog(hwnd, L"Проверка остановлена");
    return false;
  }
  if (failed.load()) {
    return false;
  }

  PostProgress(hwnd, 35);
  PostLog(hwnd, L"Проверка выполнена.");
  return true;
}

std::optional<std::filesystem::path> FindFirstArchivePart(const std::filesystem::path& folder) {
  std::error_code ec;
  if (!std::filesystem::exists(folder, ec) || !std::filesystem::is_directory(folder, ec)) {
    return std::nullopt;
  }
  for (const auto& entry : std::filesystem::recursive_directory_iterator(folder, ec)) {
    if (ec) {
      break;
    }
    if (!entry.is_regular_file()) {
      continue;
    }
    std::wstring name = entry.path().filename().wstring();
    for (auto& ch : name) {
      ch = static_cast<wchar_t>(towlower(ch));
    }
    if (name.ends_with(L".7z.001") || name.ends_with(L".zip.001") || name.ends_with(L".7z") || name.ends_with(L".zip")) {
      return entry.path();
    }
  }
  return std::nullopt;
}

bool IsArchiveVolume(const std::filesystem::path& path) {
  std::wstring name = path.filename().wstring();
  for (auto& ch : name) {
    ch = static_cast<wchar_t>(std::towlower(ch));
  }
  return name.find(L".7z.") != std::wstring::npos ||
         name.find(L".zip.") != std::wstring::npos ||
         name.ends_with(L".7z") ||
         name.ends_with(L".zip");
}

bool IsFirstSplitArchivePart(const std::filesystem::path& path) {
  std::wstring name = path.filename().wstring();
  for (auto& ch : name) {
    ch = static_cast<wchar_t>(std::towlower(ch));
  }
  return name.ends_with(L".001");
}

uintmax_t EstimateNearbyArchiveBytes(const std::filesystem::path& folder) {
  std::error_code ec;
  if (!std::filesystem::exists(folder, ec) || !std::filesystem::is_directory(folder, ec)) {
    return 0;
  }
  uintmax_t total = 0;
  for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
    if (ec || !entry.is_regular_file() || !IsArchiveVolume(entry.path())) {
      continue;
    }
    total += entry.file_size(ec);
    if (ec) {
      ec.clear();
    }
  }
  return total;
}

struct SpaceRequirements {
  uintmax_t archiveBytes{0};
  uintmax_t unpackedBytes{0};
  bool unpackedSizeKnown{false};
};

SpaceRequirements SpaceRequirementsFromManifest(const modlist::Manifest& manifest) {
  SpaceRequirements requirements;
  requirements.archiveBytes = ManifestRequiredBytes(manifest);
  requirements.unpackedBytes = manifest.unpackedSize > 0 ? manifest.unpackedSize : requirements.archiveBytes;
  requirements.unpackedSizeKnown = manifest.unpackedSize > 0;
  return requirements;
}

SpaceRequirements EstimateSpaceRequirements(const modlist::PackageDiscovery& package) {
  (void)package;
  std::wstring manifestMessage;
  auto manifest = LoadPackageManifest(manifestMessage);
  if (manifest.has_value()) {
    const auto requirements = SpaceRequirementsFromManifest(*manifest);
    AppendLog(manifestMessage);
    AppendLog(L"Размер архива по файлу проверки: " + FormatBytes(requirements.archiveBytes));
    if (requirements.unpackedSizeKnown) {
      AppendLog(L"Размер распакованной сборки: " + FormatBytes(requirements.unpackedBytes));
    } else {
      AppendLog(L"Размер распакованной сборки отсутствует в старом manifest; используется размер архива.");
    }
    return requirements;
  }

  SpaceRequirements requirements;
  requirements.archiveBytes = EstimateNearbyArchiveBytes(ArchiveFolder());
  requirements.unpackedBytes = requirements.archiveBytes;
  if (requirements.archiveBytes > 0) {
    AppendLog(L"Расчётный размер найденного архива: " + FormatBytes(requirements.archiveBytes));
  }
  return requirements;
}

uintmax_t FreeBytes(const std::filesystem::path& folder) {
  std::error_code ec;
  const auto ioFolder = modlist::WindowsIoPath(folder);
  std::filesystem::create_directories(ioFolder, ec);
  const auto space = std::filesystem::space(ioFolder, ec);
  return ec ? 0 : space.available;
}

std::wstring FormatBytesPerSecond(int bytesPerSecond) {
  if (bytesPerSecond <= 0) {
    return L"0 B/s";
  }
  return FormatBytes(static_cast<uintmax_t>(bytesPerSecond)) + L"/s";
}

std::wstring FormatBytesPerSecond(uintmax_t bytesPerSecond) {
  if (bytesPerSecond == 0) {
    return L"0 B/s";
  }
  return FormatBytes(bytesPerSecond) + L"/s";
}

std::wstring FormatBytes(uintmax_t bytes) {
  const wchar_t* units[] = {L"B", L"KB", L"MB", L"GB", L"TB"};
  double value = static_cast<double>(bytes);
  size_t unit = 0;
  while (value >= 1024.0 && unit < 4) {
    value /= 1024.0;
    ++unit;
  }
  std::wostringstream out;
  out << std::fixed << std::setprecision(unit == 0 ? 0 : 1) << value << L" " << units[unit];
  return out.str();
}

std::string HexDigest(const std::array<uint8_t, 32>& digest) {
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (const auto byte : digest) {
    out << std::setw(2) << static_cast<int>(byte);
  }
  return out.str();
}

std::optional<bool> DriveIncursSeekPenalty(const std::filesystem::path& path) {
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  const auto rootName = (ec ? path : absolute).root_name().wstring();
  if (rootName.empty()) {
    return std::nullopt;
  }

  const std::wstring volumePath = L"\\\\.\\" + rootName;
  HANDLE volume = CreateFileW(volumePath.c_str(),
                              0,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr,
                              OPEN_EXISTING,
                              0,
                              nullptr);
  if (volume == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }

  STORAGE_PROPERTY_QUERY query{};
  query.PropertyId = StorageDeviceSeekPenaltyProperty;
  query.QueryType = PropertyStandardQuery;
  DEVICE_SEEK_PENALTY_DESCRIPTOR descriptor{};
  DWORD bytesReturned = 0;
  const BOOL ok = DeviceIoControl(volume,
                                  IOCTL_STORAGE_QUERY_PROPERTY,
                                  &query,
                                  sizeof(query),
                                  &descriptor,
                                  sizeof(descriptor),
                                  &bytesReturned,
                                  nullptr);
  CloseHandle(volume);
  if (!ok || bytesReturned < sizeof(descriptor)) {
    return std::nullopt;
  }
  return descriptor.IncursSeekPenalty != FALSE;
}

size_t SelectHashWorkerCount(const std::filesystem::path& folder, size_t fileCount) {
  if (fileCount == 0) {
    return 1;
  }
  const auto incursSeekPenalty = DriveIncursSeekPenalty(folder);
  if (!incursSeekPenalty.has_value() || *incursSeekPenalty) {
    return 1;
  }
  const unsigned int hardwareThreads = std::max(1u, std::thread::hardware_concurrency());
  return std::max<size_t>(1, std::min<size_t>(fileCount, std::min<size_t>(4, hardwareThreads)));
}

std::wstring FormatEta(int seconds) {
  if (seconds < 0) {
    return L"неизвестно";
  }
  const int hours = seconds / 3600;
  const int minutes = (seconds % 3600) / 60;
  const int secs = seconds % 60;
  std::wostringstream out;
  if (hours > 0) {
    out << hours << L"ч " << minutes << L"м";
  } else if (minutes > 0) {
    out << minutes << L"м " << secs << L"с";
  } else {
    out << secs << L"с";
  }
  return out.str();
}

bool HasEnoughSpace(const std::filesystem::path& folder, uintmax_t requiredBytes, const std::wstring& label) {
  if (requiredBytes == 0) {
    AppendLog(label + L": необходимое место неизвестно, пока файлы сборки недоступны.");
    return true;
  }
  const uintmax_t free = FreeBytes(folder);
  AppendLog(label + L": свободно " + FormatBytes(free) + L"; минимум требуется " + FormatBytes(requiredBytes));
  return free >= requiredBytes;
}

std::optional<std::wstring> EnsureGameDocumentsFolders() {
  PWSTR documentsPath = nullptr;
  const HRESULT result =
      SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_CREATE, nullptr, &documentsPath);
  if (FAILED(result) || documentsPath == nullptr) {
    if (documentsPath != nullptr) {
      CoTaskMemFree(documentsPath);
    }
    std::wostringstream message;
    message << L"Невозможно определить папку «Документы». Код ошибки: 0x"
            << std::hex << std::uppercase << static_cast<unsigned long>(result);
    return message.str();
  }

  const std::filesystem::path myGames =
      std::filesystem::path(documentsPath) / L"My Games";
  CoTaskMemFree(documentsPath);

  constexpr const wchar_t* gameFolders[] = {
      L"Skyrim Special Edition",
      L"Fallout4",
  };
  for (const auto* gameFolderName : gameFolders) {
    const auto gameFolder = myGames / gameFolderName;
    std::error_code createError;
    std::filesystem::create_directories(gameFolder, createError);
    if (createError) {
      return L"Невозможно создать папку игры:\n" + PathToDisplay(gameFolder) +
             L"\n\n" + Widen(createError.message());
    }

    std::error_code directoryError;
    if (!std::filesystem::is_directory(gameFolder, directoryError) || directoryError) {
      return L"Путь папки игры недоступен или не является папкой:\n" +
             PathToDisplay(gameFolder) +
             (directoryError ? L"\n\n" + Widen(directoryError.message()) : L"");
    }
    AppendLog(L"Папка документов игры готова: " + PathToDisplay(gameFolder));
  }
  return std::nullopt;
}

std::optional<std::wstring> FolderMustBeEmptyError(const std::filesystem::path& folder,
                                                   const std::wstring& label) {
  std::error_code ec;
  const auto ioFolder = modlist::WindowsIoPath(folder);
  if (!std::filesystem::exists(ioFolder, ec)) {
    return ec ? std::optional<std::wstring>(label + L": невозможно проверить папку - " + Widen(ec.message()))
              : std::nullopt;
  }
  if (!std::filesystem::is_directory(ioFolder, ec) || ec) {
    return label + L": путь не является папкой.";
  }
  const bool empty = std::filesystem::is_empty(ioFolder, ec);
  if (ec) {
    return label + L": невозможно проверить содержимое - " + Widen(ec.message());
  }
  if (!empty) {
    return label + L" должна быть пустой. Выберите другую папку или проверьте её содержимое.";
  }
  return std::nullopt;
}

bool IsExistingNonEmptyDirectory(const std::filesystem::path& folder) {
  std::error_code existsEc;
  std::error_code directoryEc;
  std::error_code emptyEc;
  const auto ioFolder = modlist::WindowsIoPath(folder);
  return std::filesystem::exists(ioFolder, existsEc) && !existsEc &&
         std::filesystem::is_directory(ioFolder, directoryEc) && !directoryEc &&
         !std::filesystem::is_empty(ioFolder, emptyEc) && !emptyEc;
}

void ShowWizardPage(HWND hwnd, WizardPage page) {
  (void)page;
  g_page = WizardPage::Activity;
  const bool running = g_workerRunning.load();

  ShowControl(g_stepLabel, false);
  ShowControl(g_welcomeTitle, false);
  ShowControl(g_welcomeBody, false);
  ShowControl(g_downloadLabel, false);
  ShowControl(hwnd, kDownloadEdit, false);
  ShowControl(hwnd, kDownloadBrowse, false);
  ShowControl(g_unpackDriveLabel, false);
  ShowControl(g_unpackDriveCombo, false);
  ShowControl(hwnd, kDrivePickerButton, false);
  ShowControl(g_unpackTargetLabel, false);
  ShowControl(g_installLabel, false);
  ShowControl(hwnd, kInstallEdit, true);
  ShowControl(hwnd, kInstallBrowse, true);
  ShowControl(hwnd, kOpenLogButton, true);
  ShowControl(hwnd, kValidateButton, false);
  ShowControl(hwnd, kStartButton, true);
  ShowControl(hwnd, kUnpackButton, false);
  ShowControl(hwnd, kPauseButton, false);
  ShowControl(hwnd, kStopButton, true);
  ShowControl(g_progress, false);
  ShowControl(g_statusLabel, false);
  ShowControl(g_logEdit, true);
  ShowControl(g_previousButton, false);
  ShowControl(g_nextButton, false);

  EnableWindow(GetDlgItem(hwnd, kDrivePickerButton), FALSE);
  EnableWindow(GetDlgItem(hwnd, kInstallBrowse), !running);
  EnableWindow(g_installEdit, !running);
  EnableWindow(GetDlgItem(hwnd, kOpenLogButton), true);
  EnableWindow(GetDlgItem(hwnd, kStartButton), !running);
  EnableWindow(GetDlgItem(hwnd, kStopButton), running);

  SendUiStep(UiStepForPage(g_page));
  SendUiButtonEnabled(L"back", false);
  SendUiButtonEnabled(L"next", false);
  SendUiButtonEnabled(L"start", !running);
  SendUiButtonEnabled(L"cancel", running);
  SendUiButtonEnabled(L"browseInstall", !running);
  SendUiState();
  InvalidateRect(hwnd, nullptr, FALSE);
}

void GoToPreviousPage(HWND hwnd) {
  if (g_workerRunning) {
    return;
  }
  if (g_page == WizardPage::Folders) {
    ShowWizardPage(hwnd, WizardPage::Welcome);
  } else if (g_page == WizardPage::Activity) {
    ShowWizardPage(hwnd, WizardPage::Folders);
  }
}

void GoToNextPage(HWND hwnd) {
  if (g_workerRunning) {
    return;
  }
  if (g_page == WizardPage::Welcome) {
    ShowWizardPage(hwnd, WizardPage::Folders);
  } else if (g_page == WizardPage::Folders) {
    ShowWizardPage(hwnd, WizardPage::Activity);
  }
}

void FinishWorker(HWND hwnd, bool installSucceeded = false) {
  g_workerRunning = false;
  PostMessageW(hwnd, kWorkerFinishedMessage, installSucceeded ? 1 : 0, 0);
}

std::wstring FormatExtractionStatus(const std::wstring& label,
                                    int percent,
                                    uintmax_t bytesPerSecond = 0,
                                    int etaSeconds = -1,
                                    int elapsedSeconds = -1) {
  std::wostringstream out;
  out << label << L" " << percent << L"%";
  if (bytesPerSecond > 0) {
    out << L" | " << FormatBytesPerSecond(bytesPerSecond);
  }
  if (etaSeconds >= 0) {
    out << L" | Осталось: " << FormatEta(etaSeconds);
  }
  if (elapsedSeconds >= 0) {
    out << L" | Прошло " << FormatEta(elapsedSeconds);
  }
  return out.str();
}

bool RunExtractionStep(HWND hwnd,
                       modlist::SevenZipExtractor& extractor,
                       const modlist::ExtractionConfig& extraction,
                       const std::wstring& statusLabel,
                       int progressBase,
                       int progressSpan,
                       uintmax_t estimatedBytes) {
  PostLog(hwnd, L"Распаковка: " + PathToDisplay(extraction.archiveFirstPart));
  PostProgress(hwnd, progressBase);
  PostStatus(hwnd, FormatExtractionStatus(statusLabel, 0, 0, -1, 0));
  int lastPercent = -1;
  uintmax_t sampledSpeed = 0;
  int sampledEta = -1;
  const auto startedAt = std::chrono::steady_clock::now();
  auto etaSampledAt = startedAt;
  modlist::ProgressThrottle progressThrottle;
  const auto result = extractor.Extract(
      extraction,
      [hwnd, statusLabel, progressBase, progressSpan, estimatedBytes, startedAt,
       &lastPercent, &sampledSpeed, &sampledEta, &etaSampledAt, &progressThrottle](int percent) {
        if (!progressThrottle.ShouldReport()) return;
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - startedAt).count();
        if (percent != lastPercent) {
          lastPercent = percent;
          const int mapped = progressBase + (percent * progressSpan) / 100;
          PostProgress(hwnd, mapped);
          sampledSpeed = 0;
          sampledEta = -1;
          if (estimatedBytes > 0 && elapsed > 0 && percent > 0 && percent < 100) {
            const uintmax_t processed = (estimatedBytes * static_cast<uintmax_t>(percent)) / 100;
            sampledSpeed = processed / static_cast<uintmax_t>(elapsed);
            if (sampledSpeed > 0 && estimatedBytes > processed) {
              sampledEta = static_cast<int>((estimatedBytes - processed) / sampledSpeed);
            }
          }
          etaSampledAt = now;
        }

        int displayEta = sampledEta;
        if (displayEta >= 0) {
          const auto sinceSample = std::chrono::duration_cast<std::chrono::seconds>(now - etaSampledAt).count();
          displayEta = std::max(0, displayEta - static_cast<int>(sinceSample));
        }
        PostStatus(hwnd, FormatExtractionStatus(
                             statusLabel, std::max(0, lastPercent), sampledSpeed,
                             displayEta, static_cast<int>(elapsed)));
      });
  PostLog(hwnd, Widen(result.message));
  WriteLastSevenZipLog(result.output);
  if (!result.ok) {
    if (!result.outputLogPath.empty()) {
      PostLog(hwnd, L"Full 7-Zip output saved to: " + PathToDisplay(result.outputLogPath));
    }
    if (!result.output.empty()) {
      PostLog(hwnd, L"Ошибка 7-Zip, детали:");
      PostLog(hwnd, TailForLog(result.output, 2000));
    } else {
      PostLog(hwnd, L"7-Zip produced no captured output. Check the saved log path above.");
    }
  } else if (result.exitCode == 1 && !result.outputLogPath.empty()) {
    PostLog(hwnd, L"Warning details saved to: " + PathToDisplay(result.outputLogPath));
  }
  if (result.ok) {
    PostProgress(hwnd, progressBase + progressSpan);
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - startedAt).count();
    PostStatus(hwnd, FormatExtractionStatus(statusLabel, 100, 0, -1, static_cast<int>(elapsed)));
  }
  return result.ok;
}

class PipelineLogSampler {
public:
  explicit PipelineLogSampler(const InstallRunLog& runLog) : runLog_(runLog) {
    try {
      sampler_ = std::jthread([this](std::stop_token stop) {
        std::unique_lock lock(waitMutex_);
        while (!stop.stop_requested()) {
          // Sample even when 7-Zip is not issuing progress callbacks.
          wake_.wait_for(lock, stop, kPipelineLogInterval, [] { return false; });
          if (!stop.stop_requested()) {
            lastSampleElapsedMs_ = runLog_.ElapsedMs();
            WriteSnapshot(L"sample", lastSampleElapsedMs_);
          }
        }
      });
    } catch (const std::system_error&) {
      // A failed sampler start still permits the final counter summary.
    }
  }

  void Publish(const modlist::PipelineExtractionProgress& progress) noexcept {
    // Callbacks can arrive out of order. Keep high-water progress, not a part index.
    UpdateMaximum(validatedBytes_, progress.validatedBytes);
    UpdateMaximum(extractionPercent_, progress.extractionPercent);
  }

  void Finish(InstallRunLog::Clock::time_point extractedAt) {
    if (sampler_.joinable()) {
      sampler_.request_stop();
      sampler_.join();
    }
    // A tick may have observed the frozen counters between return and stop.
    WriteSnapshot(L"counters", std::max(runLog_.ElapsedMs(extractedAt), lastSampleElapsedMs_));
    WriteSdkTimings();
  }

  modlist::PipelineExtractionDiagnostics diagnostics;

private:
  template <typename T>
  static void UpdateMaximum(std::atomic<T>& counter, T value) noexcept {
    auto previous = counter.load(std::memory_order_relaxed);
    while (previous < value && !counter.compare_exchange_weak(previous, value, std::memory_order_relaxed)) {}
  }

  void WriteSnapshot(std::wstring_view event, int64_t sampleElapsedMs) const noexcept {
    try {
      const auto load = [](const auto& counter) { return counter.load(std::memory_order_relaxed); };
      const auto validated = load(validatedBytes_);
      const auto percent = load(extractionPercent_);
      const auto inputBytes = load(diagnostics.inputDiskBytes);
      const auto inputReads = load(diagnostics.inputReadOps);
      const auto loads = load(diagnostics.blockLoads);
      const auto reloads = load(diagnostics.blockReloads);
      const auto hits = load(diagnostics.cacheHits);
      const auto misses = load(diagnostics.cacheMisses);
      const auto blockWaitNs = load(diagnostics.blockWaitNanoseconds);
      const auto readWaitNs = load(diagnostics.diskWaitNanoseconds);
      const auto hashNs = load(diagnostics.hashNanoseconds);
      const auto outputBytes = load(diagnostics.outputBytesWritten);
      const auto outputFiles = load(diagnostics.outputFilesCreated);
      const auto writeCalls = load(diagnostics.outputWriteCalls);
      const auto directoryChecks = load(diagnostics.outputDirectoriesChecked);
      const auto createNs = load(diagnostics.outputCreateNanoseconds);
      const auto directoryNs = load(diagnostics.outputDirectoryNanoseconds);
      const auto closeNs = load(diagnostics.outputCloseNanoseconds);
      const auto writeNs = load(diagnostics.outputWriteNanoseconds);
      std::wostringstream fields;
      fields << L"basis=cumulative_nonadditive sample_elapsed_ms=" << sampleElapsedMs
             << L" validated_bytes=" << validated << L" extraction_percent=" << percent
             << L" input_read_bytes=" << inputBytes << L" input_read_ops=" << inputReads
             << L" output_bytes=" << outputBytes << L" output_files=" << outputFiles
             << L" output_write_calls=" << writeCalls << L" output_directory_checks=" << directoryChecks
             << L" block_loads=" << loads << L" block_reloads=" << reloads
             << L" cache_hits=" << hits << L" cache_misses=" << misses
             << L" block_wait_ms=" << blockWaitNs / 1000000 << L" read_wait_ms=" << readWaitNs / 1000000
             << L" hash_ms=" << hashNs / 1000000 << L" write_ms=" << writeNs / 1000000
             << L" output_create_ms=" << createNs / 1000000
             << L" output_directory_ms=" << directoryNs / 1000000
             << L" output_close_ms=" << closeNs / 1000000
             << L" output_metadata_ms=" << (createNs + directoryNs + closeNs) / 1000000;
      runLog_.Record(event, fields.str());
    } catch (...) {
    }
  }

  void WriteSdkTimings() const noexcept {
    try {
      std::wostringstream fields;
      const auto write = [&](std::wstring_view step, std::wstring_view durationField,
                             const modlist::PipelineStepTiming& timing) {
        using State = modlist::PipelineStepState;
        const wchar_t* state = L"skipped";
        switch (timing.state) {
          case State::Completed: state = L"completed"; break;
          case State::Failed: state = L"failed"; break;
          case State::Aborted: state = L"aborted"; break;
          case State::Cancelled: state = L"cancelled"; break;
          case State::Skipped: break;
        }
        fields << step << L"_state=" << state << L" " << durationField << L"=";
        if (timing.state == State::Skipped) fields << L"unavailable";
        else fields << timing.nanoseconds / 1000000;
      };
      write(L"sdk_open", L"sdk_open_ms", diagnostics.timings.open);
      fields << L" ";
      write(L"sdk_extract", L"sdk_extract_ms", diagnostics.timings.extract);
      fields << L" ";
      write(L"final_verify", L"final_verify_wait_ms", diagnostics.timings.finalVerification);
      runLog_.Record(L"sdk_timings", fields.str());
    } catch (...) {
    }
  }

  const InstallRunLog& runLog_;
  std::atomic<uint64_t> validatedBytes_{0};
  std::atomic<int> extractionPercent_{0};
  int64_t lastSampleElapsedMs_{0};  // Read by Finish only after joining the sampler.
  std::mutex waitMutex_;
  std::condition_variable_any wake_;
  std::jthread sampler_;
};

bool RunPipelinedExtractionStep(HWND hwnd,
                                const modlist::PipelinedExtractionConfig& extraction,
                                InstallRunLog& runLog,
                                int progressBase,
                                int progressSpan) {
  PostLog(hwnd, L"Асинхронная проверка и распаковка: " +
                    PathToDisplay(extraction.manifest->extract.firstArchivePart));
  PostLog(hwnd, L"Каждый блок SHA-256 проверяется до передачи данных в 7-Zip.");
  PostLog(hwnd, L"Потоки распаковки 7-Zip: " +
                    std::to_wstring(extraction.decoderThreads));
  PostProgress(hwnd, progressBase);
  const auto startedAt = std::chrono::steady_clock::now();
  struct PipelineActivityLogState {
    modlist::ProgressThrottle progressThrottle;
    bool completionReported{false};
    std::vector<bool> announcedArchives;
    std::vector<bool> completedArchives;
    std::vector<bool> extractedArchives;
    std::vector<std::filesystem::path> validationNames;
    std::vector<std::filesystem::path> extractionNames;
    size_t nextAnnouncedArchive{0};
    size_t nextCompletedArchive{0};
    size_t nextExtractedArchive{0};
  };
  const auto activityLog = std::make_shared<PipelineActivityLogState>();
  PipelineLogSampler sampler(runLog);
  auto measuredExtraction = extraction;
  measuredExtraction.diagnostics = &sampler.diagnostics;
  modlist::PipelinedSevenZipExtractor extractor;
  const auto result = extractor.Extract(
      measuredExtraction,
      [hwnd, progressBase, progressSpan, startedAt, activityLog, &sampler](const auto& progress) {
        sampler.Publish(progress);
        const int validationPercent = progress.validationTotalBytes > 0
            ? static_cast<int>(std::min<uint64_t>(
                  100, progress.validatedBytes * 100 / progress.validationTotalBytes))
            : 0;
        const int overallPercent = std::min(validationPercent, progress.extractionPercent);
        if (progress.validationArchiveCount > 0 &&
            activityLog->announcedArchives.size() != progress.validationArchiveCount) {
          activityLog->announcedArchives.assign(progress.validationArchiveCount, false);
          activityLog->completedArchives.assign(progress.validationArchiveCount, false);
          activityLog->validationNames.resize(progress.validationArchiveCount);
        }
        if (progress.validationArchiveIndex > 0 &&
            progress.validationArchiveIndex <= activityLog->announcedArchives.size()) {
          const size_t archiveIndex = progress.validationArchiveIndex - 1;
          activityLog->validationNames[archiveIndex] = progress.validationArchive;
          activityLog->announcedArchives[archiveIndex] = true;
          if (progress.validationArchiveTotalBytes > 0 &&
              progress.validationArchiveBytes >= progress.validationArchiveTotalBytes) {
            activityLog->completedArchives[archiveIndex] = true;
          }
          while (activityLog->nextAnnouncedArchive <
                     activityLog->announcedArchives.size() &&
                 activityLog->announcedArchives[activityLog->nextAnnouncedArchive]) {
            const size_t next = activityLog->nextAnnouncedArchive++;
            PostLog(hwnd, L"Проверка архива " +
                              std::to_wstring(next + 1) + L"/" +
                              std::to_wstring(progress.validationArchiveCount) + L": " +
                              PathToDisplay(activityLog->validationNames[next]));
          }
          while (activityLog->nextCompletedArchive <
                     activityLog->completedArchives.size() &&
                 activityLog->completedArchives[activityLog->nextCompletedArchive]) {
            const size_t next = activityLog->nextCompletedArchive++;
            PostLog(hwnd, L"Архив проверен: " +
                              PathToDisplay(activityLog->validationNames[next]));
          }
        }

        if (progress.extractionArchiveCount > 0 &&
            activityLog->extractedArchives.size() != progress.extractionArchiveCount) {
          activityLog->extractedArchives.assign(progress.extractionArchiveCount, false);
          activityLog->extractionNames.resize(progress.extractionArchiveCount);
        }
        if (progress.extractionArchiveIndex > 0 &&
            progress.extractionArchiveIndex <= activityLog->extractedArchives.size()) {
          const size_t archiveIndex = progress.extractionArchiveIndex - 1;
          activityLog->extractionNames[archiveIndex] = progress.extractionArchive;
          activityLog->extractedArchives[archiveIndex] = true;
          while (activityLog->nextExtractedArchive <
                     activityLog->extractedArchives.size() &&
                 activityLog->extractedArchives[activityLog->nextExtractedArchive]) {
            const size_t next = activityLog->nextExtractedArchive++;
            PostLog(hwnd, L"Распаковка архива " +
                              std::to_wstring(next + 1) + L"/" +
                              std::to_wstring(progress.extractionArchiveCount) + L": " +
                              PathToDisplay(activityLog->extractionNames[next]));
          }
        }

        const bool completed = validationPercent == 100 && progress.extractionPercent == 100;
        const bool force = completed && !activityLog->completionReported;
        if (!activityLog->progressThrottle.ShouldReport(force)) return;
        activityLog->completionReported = activityLog->completionReported || completed;
        PostProgress(hwnd, progressBase + overallPercent * progressSpan / 100);
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - startedAt).count();
        uintmax_t speed = 0;
        int eta = -1;
        if (elapsed > 0 && progress.validatedBytes > 0) {
          speed = progress.validatedBytes / static_cast<uintmax_t>(elapsed);
          if (speed > 0 && progress.validationTotalBytes > progress.validatedBytes) {
            eta = static_cast<int>(
                (progress.validationTotalBytes - progress.validatedBytes) / speed);
          }
        }
        std::wostringstream status;
        status << L"Проверка " << validationPercent << L"% | Распаковка "
               << progress.extractionPercent << L"%";
        if (speed > 0) {
          status << L" | " << FormatBytesPerSecond(speed);
        }
        if (eta >= 0) {
          status << L" | Осталось: " << FormatEta(eta);
        }
        status << L" | Прошло " << FormatEta(static_cast<int>(elapsed));
        PostStatus(hwnd, status.str());
      });

  const auto extractedAt = InstallRunLog::Clock::now();
  sampler.Finish(extractedAt);
  runLog.EndPhase(extractedAt);
  PostLog(hwnd, Widen(result.message));
  WriteLastSevenZipLog(result.output);
  if (!result.ok) {
    PostLog(hwnd, L"Ошибка асинхронной проверки/распаковки: " + Widen(result.message));
    if (result.message.find("SHA256 mismatch") != std::string::npos) {
      PostValidationFailed(hwnd);
    }
    return false;
  }
  PostProgress(hwnd, progressBase + progressSpan);
  const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::steady_clock::now() - startedAt).count();
  PostStatus(hwnd, L"Проверка 100% | Распаковка 100% | Прошло " +
                       FormatEta(static_cast<int>(elapsed)));
  return true;
}

bool ExtractArchiveChain(HWND hwnd,
                         modlist::SevenZipExtractor& extractor,
                         const std::filesystem::path& sevenZipExe,
                         std::filesystem::path archiveFirstPart,
                         std::filesystem::path installFolder,
                         int progressBase = 0,
                         int progressSpan = 100,
                         uintmax_t estimatedUnpackedBytes = 0) {
  modlist::ExtractionConfig extraction;
  extraction.sevenZipExe = sevenZipExe;
  extraction.archiveFirstPart = std::move(archiveFirstPart);
  extraction.installFolder = installFolder;
  extraction.cancelRequested = &g_stopRequested;

  const bool splitArchive = IsFirstSplitArchivePart(extraction.archiveFirstPart);
  std::error_code sizeEc;
  if (estimatedUnpackedBytes == 0) {
    if (splitArchive) {
      estimatedUnpackedBytes = EstimateNearbyArchiveBytes(extraction.archiveFirstPart.parent_path());
    } else {
      estimatedUnpackedBytes = std::filesystem::file_size(extraction.archiveFirstPart, sizeEc);
    }
    if (sizeEc) {
      estimatedUnpackedBytes = 0;
    }
  }
  if (!RunExtractionStep(
          hwnd, extractor, extraction, L"Распаковано",
          progressBase, progressSpan, estimatedUnpackedBytes)) {
    return false;
  }

  return true;
}

std::wstring NormalizedPathText(const std::filesystem::path& path) {
  std::error_code ec;
  auto normalized = std::filesystem::absolute(path, ec).lexically_normal().wstring();
  if (ec) {
    normalized = path.lexically_normal().wstring();
  }
  while (!normalized.empty() && (normalized.back() == L'\\' || normalized.back() == L'/')) {
    normalized.pop_back();
  }
  return normalized;
}

bool IsSameFolder(const std::filesystem::path& a, const std::filesystem::path& b) {
  return modlist::PathTextEqual(NormalizedPathText(a), NormalizedPathText(b));
}

bool IsChildFolder(const std::filesystem::path& child, const std::filesystem::path& parent) {
  const auto childText = NormalizedPathText(child);
  const auto parentText = NormalizedPathText(parent);
  return childText.size() > parentText.size() &&
         modlist::PathTextEqual(std::wstring_view(childText).substr(0, parentText.size()), parentText) &&
         (childText[parentText.size()] == L'\\' || childText[parentText.size()] == L'/');
}

struct InstallProgress {
  HWND hwnd{nullptr};
  uintmax_t totalBytes{0};
  uintmax_t doneBytes{0};
  int lastPercent{-1};
  std::chrono::steady_clock::time_point startedAt{std::chrono::steady_clock::now()};
};

bool ReadDirectoryEntries(const std::filesystem::path& folder,
                          std::vector<std::filesystem::path>& entries,
                          std::wstring& error) {
  std::error_code ec;
  auto iterator = std::filesystem::directory_iterator(modlist::WindowsIoPath(folder), ec);
  const auto end = std::filesystem::directory_iterator();
  if (ec) {
    error = L"Невозможно прочитать распакованную папку: " + Widen(ec.message());
    return false;
  }
  while (iterator != end) {
    entries.push_back(folder / iterator->path().filename());
    iterator.increment(ec);
    if (ec) {
      error = L"Невозможно прочитать распакованную папку: " + Widen(ec.message());
      return false;
    }
  }
  return true;
}

std::optional<uintmax_t> EstimateInstallBytes(const std::filesystem::path& path,
                                              std::wstring& error) {
  std::error_code ec;
  const auto ioPath = modlist::WindowsExtendedIoPath(path);
  if (!std::filesystem::exists(ioPath, ec)) {
    error = ec ? L"Невозможно прочитать распакованный файл: " + Widen(ec.message())
               : L"Невозможно прочитать распакованный файл: " + PathToDisplay(path);
    return std::nullopt;
  }
  if (std::filesystem::is_regular_file(ioPath, ec)) {
    const auto size = std::filesystem::file_size(ioPath, ec);
    if (ec) {
      error = L"Невозможно прочитать распакованный файл: " + PathToDisplay(path);
      return std::nullopt;
    }
    return size;
  }
  if (ec || !std::filesystem::is_directory(ioPath, ec)) {
    if (ec) {
      error = L"Невозможно прочитать распакованный файл: " + PathToDisplay(path);
      return std::nullopt;
    }
    return 0;
  }

  uintmax_t total = 0;
  auto iterator = std::filesystem::recursive_directory_iterator(ioPath, ec);
  const auto end = std::filesystem::recursive_directory_iterator();
  if (ec) {
    error = L"Невозможно прочитать распакованную папку: " + Widen(ec.message());
    return std::nullopt;
  }
  while (iterator != end) {
    const auto entry = *iterator;
    if (entry.is_regular_file(ec)) {
      const auto size = entry.file_size(ec);
      if (ec) {
        error = L"Невозможно прочитать распакованный файл: " +
                PathToDisplay(path / entry.path().lexically_relative(ioPath));
        return std::nullopt;
      }
      total += size;
    } else if (ec) {
      error = L"Невозможно прочитать распакованный файл: " +
              PathToDisplay(path / entry.path().lexically_relative(ioPath));
      return std::nullopt;
    }
    iterator.increment(ec);
    if (ec) {
      error = L"Невозможно прочитать распакованную папку: " + Widen(ec.message());
      return std::nullopt;
    }
  }
  return total;
}

void UpdateInstallProgress(InstallProgress& progress, uintmax_t bytes, bool force = false) {
  progress.doneBytes = std::min(progress.totalBytes, progress.doneBytes + bytes);
  const int percent = progress.totalBytes > 0
                          ? std::min(99, static_cast<int>((progress.doneBytes * 100) / progress.totalBytes))
                          : 0;
  if (!force && percent == progress.lastPercent) {
    return;
  }
  progress.lastPercent = percent;

  const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::steady_clock::now() - progress.startedAt).count();
  uintmax_t speed = 0;
  int eta = -1;
  if (elapsed > 0 && progress.doneBytes > 0) {
    speed = progress.doneBytes / static_cast<uintmax_t>(elapsed);
    if (speed > 0 && progress.totalBytes > progress.doneBytes) {
      eta = static_cast<int>((progress.totalBytes - progress.doneBytes) / speed);
    }
  }

  std::wostringstream status;
  status << L"Установка " << percent << L"%";
  if (progress.totalBytes > 0) {
    status << L" | " << FormatBytes(progress.doneBytes) << L" / " << FormatBytes(progress.totalBytes);
  }
  if (speed > 0) {
    status << L" | " << FormatBytesPerSecond(speed);
  }
  if (eta >= 0) {
    status << L" | Осталось: " << FormatEta(eta);
  }
  status << L" | Прошло " << FormatEta(static_cast<int>(elapsed));

  PostProgress(progress.hwnd, 95 + (percent * 5) / 100);
  PostStatus(progress.hwnd, status.str());
}

bool MoveWholeEntry(HWND hwnd,
                    const std::filesystem::path& source,
                    const std::filesystem::path& target,
                    bool& manualRecoveryRequired,
                    std::wstring& error) {
  if (g_stopRequested.load()) {
    error = L"Установка остановлена пользователем";
    return false;
  }
  std::error_code ec;
  std::filesystem::create_directories(modlist::WindowsIoPath(target.parent_path()), ec);
  if (ec) {
    error = L"Невозможно создать папку установки: " + Widen(ec.message());
    return false;
  }

  constexpr uint32_t kMoveAttempts = 3;
  constexpr auto kMoveRetryDelay = std::chrono::seconds(20);
  modlist::MoveTreeOptions options;
  options.maxAttempts = kMoveAttempts;
  options.retryDelay = kMoveRetryDelay;
  options.cancelRequested = [] { return g_stopRequested.load(); };
  options.retryCallback =
      [hwnd](const std::filesystem::path& retrySource,
             const std::filesystem::path& retryTarget,
             uint32_t attempt, uint32_t maxAttempts, unsigned long windowsError) {
        PostLog(hwnd, L"Невозможно переместить " + PathToDisplay(retrySource) + L" в " +
                          PathToDisplay(retryTarget) + L" (Windows error " +
                          std::to_wstring(windowsError) + L"). Повторная попытка " +
                          std::to_wstring(attempt + 1) + L"/" +
                          std::to_wstring(maxAttempts) + L" через 20 секунд.");
      };
  options.directoryFallbackCallback =
      [hwnd](const std::filesystem::path& fallbackSource,
             const std::filesystem::path&, unsigned long windowsError) {
        PostLog(hwnd, L"Не удалось переместить папку целиком (Windows error " +
                          std::to_wstring(windowsError) + L"): " +
                          PathToDisplay(fallbackSource) +
                          L". Файлы будут перемещены по отдельности.");
      };
  options.sourceCleanupFailureCallback =
      [hwnd](const std::filesystem::path& cleanupSource, unsigned long windowsError) {
        PostLog(hwnd, L"Все файлы перемещены, но не удалось удалить пустую исходную папку: " +
                          PathToDisplay(cleanupSource) + L" (Windows error " +
                          std::to_wstring(windowsError) + L").");
      };
  const auto result = modlist::MovePathTreeWithRetry(source, target, options);
  if (!result.ok) {
    if (g_stopRequested.load()) {
      error = L"Установка остановлена пользователем";
      return false;
    }
    manualRecoveryRequired = true;
    error = L"Невозможно переместить " + PathToDisplay(result.source) + L" в " +
            PathToDisplay(result.target) +
            L" (Windows error " + std::to_wstring(result.error) + L").";
    return false;
  }
  return true;
}

bool CopyFileWithProgress(const std::filesystem::path& source,
                          const std::filesystem::path& target,
                          InstallProgress& progress,
                          std::wstring& error) {
  constexpr size_t kBufferSize = 4 * 1024 * 1024;
  std::error_code ec;
  std::filesystem::create_directories(modlist::WindowsIoPath(target.parent_path()), ec);
  if (ec) {
    error = L"Невозможно создать папку установки: " + Widen(ec.message());
    return false;
  }

  const auto ioSource = modlist::WindowsIoPath(source);
  const auto ioTarget = modlist::WindowsIoPath(target);
  std::ifstream input(ioSource, std::ios::binary);
  if (!input) {
    error = L"Невозможно прочитать распакованный файл: " + PathToDisplay(source);
    return false;
  }
  std::ofstream output(ioTarget, std::ios::binary | std::ios::trunc);
  if (!output) {
    error = L"Невозможно записать файл: " + PathToDisplay(target);
    return false;
  }

  std::vector<char> buffer(kBufferSize);
  while (input) {
    if (g_stopRequested.load()) {
      error = L"Установка остановлена пользователем";
      return false;
    }
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto read = input.gcount();
    if (read <= 0) {
      break;
    }
    output.write(buffer.data(), read);
    if (!output) {
      error = L"Невозможно записать файл: " + PathToDisplay(target);
      return false;
    }
    UpdateInstallProgress(progress, static_cast<uintmax_t>(read));
  }
  if (!input.eof()) {
    error = L"Невозможно скопировать установочный файл: " + PathToDisplay(source);
    return false;
  }
  output.close();
  if (!output) {
    error = L"Невозможно завершить запись файла: " + PathToDisplay(target);
    return false;
  }
  const auto sourceTime = std::filesystem::last_write_time(ioSource, ec);
  if (!ec) {
    std::filesystem::last_write_time(ioTarget, sourceTime, ec);
  }
  return true;
}

bool InstallEntry(HWND hwnd,
                  const std::filesystem::path& source,
                  const std::filesystem::path& target,
                  bool sameDrive,
                  InstallProgress& progress,
                  bool& manualRecoveryRequired,
                  std::wstring& error) {
  if (g_stopRequested.load()) {
    error = L"Установка остановлена пользователем";
    return false;
  }
  std::error_code ec;
  const auto ioTarget = modlist::WindowsIoPath(target);
  const bool targetExists = std::filesystem::exists(ioTarget, ec);
  if (ec) {
    manualRecoveryRequired = true;
    error = L"Невозможно проверить папку назначения: " + Widen(ec.message());
    return false;
  }
  if (sameDrive && !targetExists) {
    const auto movedBytes = EstimateInstallBytes(source, error);
    if (!movedBytes.has_value()) {
      return false;
    }
    if (!MoveWholeEntry(hwnd, source, target, manualRecoveryRequired, error)) {
      return false;
    }
    UpdateInstallProgress(progress, *movedBytes, true);
    return true;
  }

  const auto ioSource = modlist::WindowsIoPath(source);
  if (std::filesystem::is_directory(ioSource, ec) && !ec) {
    std::filesystem::create_directories(ioTarget, ec);
    if (ec) {
      error = L"Невозможно создать папку установки: " + Widen(ec.message());
      return false;
    }
    std::vector<std::filesystem::path> entries;
    if (!ReadDirectoryEntries(source, entries, error)) {
      return false;
    }
    for (const auto& entry : entries) {
      if (g_stopRequested.load()) {
        error = L"Установка остановлена пользователем";
        return false;
      }
      if (!InstallEntry(hwnd, entry, target / entry.filename(), sameDrive, progress,
                        manualRecoveryRequired, error)) {
        return false;
      }
    }
    std::filesystem::remove(ioSource, ec);
    if (ec) {
      error = L"Невозможно удалить источник установки: " + Widen(ec.message());
      return false;
    }
    return true;
  }

  if (sameDrive) {
    const auto movedBytes = EstimateInstallBytes(source, error);
    if (!movedBytes.has_value()) {
      return false;
    }
    if (!MoveWholeEntry(hwnd, source, target, manualRecoveryRequired, error)) {
      return false;
    }
    UpdateInstallProgress(progress, *movedBytes, true);
    return true;
  }

  if (!CopyFileWithProgress(source, target, progress, error)) {
    if (!g_stopRequested.load()) {
      manualRecoveryRequired = true;
    }
    return false;
  }
  std::filesystem::remove(ioSource, ec);
  if (ec) {
    error = L"Невозможно удалить скопированные, распакованные файлы: " + Widen(ec.message());
    return false;
  }
  return true;
}

bool InstallExtractedFiles(HWND hwnd, const std::filesystem::path& unpackFolder, const std::filesystem::path& installFolder) {
  for (const auto& folder : {unpackFolder, installFolder}) {
    if (const auto error = RuntimeOverlapError(folder); error.has_value()) {
      PostLog(hwnd, *error);
      return false;
    }
  }
  PostProgress(hwnd, 95);
  PostStatus(hwnd, L"Установка 0%");
  if (IsSameFolder(unpackFolder, installFolder)) {
    PostLog(hwnd, L"Папка установки является папкой распаковки; перемещение не требуется");
    return true;
  }
  if (IsChildFolder(installFolder, unpackFolder)) {
    PostLog(hwnd, L"Папка установки не может располагаться в папке распаковки");
    return false;
  }
  if (const auto emptyError = FolderMustBeEmptyError(installFolder, L"Папка установки");
      emptyError.has_value()) {
    PostLog(hwnd, *emptyError);
    return false;
  }

  std::error_code ec;
  std::filesystem::create_directories(modlist::WindowsIoPath(installFolder), ec);
  if (ec) {
    PostLog(hwnd, L"Невозможно создать папку установки: " + Widen(ec.message()));
    return false;
  }

  modlist::PathValidator validator;
  const bool sameDrive = validator.IsSameDrive(unpackFolder, installFolder);
  PostLog(hwnd, sameDrive ? L"Installing with same-drive cut/move; files will not be copied."
                          : L"Установка между дисками; Windows должна скопировать файлы, затем удалить распакованные файлы");

  InstallProgress installProgress;
  installProgress.hwnd = hwnd;
  bool manualRecoveryRequired = false;
  std::wstring error;
  std::vector<std::filesystem::path> entries;
  if (!ReadDirectoryEntries(unpackFolder, entries, error)) {
    PostLog(hwnd, error);
    return false;
  }
  for (const auto& entry : entries) {
    const auto entryBytes = EstimateInstallBytes(entry, error);
    if (!entryBytes.has_value()) {
      PostLog(hwnd, error);
      return false;
    }
    installProgress.totalBytes += *entryBytes;
  }
  PostLog(hwnd, L"Размер сборки: " + FormatBytes(installProgress.totalBytes));
  if (!sameDrive) {
    const uintmax_t installFree = FreeBytes(installFolder);
    PostLog(hwnd, L"Свободное место: " + FormatBytes(installFree) + L"; распакованная сборка: " + FormatBytes(installProgress.totalBytes));
    if (installProgress.totalBytes > 0 && installFree < installProgress.totalBytes) {
      PostLog(hwnd, L"Не хватает места, чтобы установить распакованные файлы");
      return false;
    }
  }
  UpdateInstallProgress(installProgress, 0, true);

  for (const auto& entry : entries) {
    if (g_stopRequested.load()) {
      PostLog(hwnd, L"Установка остановлена пользователем");
      return false;
    }
    const auto target = installFolder / entry.filename();
    if (!InstallEntry(hwnd, entry, target, sameDrive, installProgress,
                      manualRecoveryRequired, error)) {
      PostLog(hwnd, error);
      if (manualRecoveryRequired) {
        PostManualInstallRequired(hwnd, unpackFolder, installFolder);
      }
      return false;
    }
  }

  return true;
}

void RunInstallWorker(HWND hwnd,
                      modlist::PackageDiscovery package,
                      std::filesystem::path unpackFolder,
                      std::filesystem::path installFolder,
                      std::unique_ptr<InstallRunLog> runLog = {}) {
  if (!runLog) runLog = std::make_unique<InstallRunLog>();
  const auto finish = [&](bool installed = false) {
    runLog->Finish(installed ? L"success" : L"failed", g_stopRequested.load());
    FinishWorker(hwnd, installed);
  };
  runLog->Phase(L"worker_preflight");
  g_workerRunning = true;
  PostProgress(hwnd, 0);
  PostLog(hwnd, L"Начало проверки...");
  for (const auto& folder : {unpackFolder, installFolder}) {
    if (const auto error = RuntimeOverlapError(folder); error.has_value()) {
      PostLog(hwnd, *error);
      finish();
      return;
    }
  }

  std::optional<modlist::Manifest> manifest;
  std::string manifestSha256;
  {
    std::wstring manifestMessage;
    manifest = LoadPackageManifest(manifestMessage, &manifestSha256);
    PostLog(hwnd, manifestMessage);
  }
  if (!manifest.has_value()) {
    runLog->Record(L"package", L"package_id=unavailable package_id_basis=unavailable");
    PostLog(hwnd, L"Необходим файл manifest.json рядом с установщиком.");
    PostValidationFailed(hwnd);
    finish();
    return;
  }
  modlist::PipelinedSevenZipExtractor pipelineExtractor;
  const auto pipelineLibrary = pipelineExtractor.LocateLibrary(ExeFolder());
  const bool usePipeline =
      modlist::PipelinedSevenZipExtractor::CanUse(*manifest) && pipelineLibrary.ok();
  const bool direct = IsSameFolder(unpackFolder, installFolder);
  try {
    const auto manifestBytes = ManifestRequiredBytes(*manifest);
    // The CLI resolves its own volume chain, which is not available to the log.
    const auto archive = usePipeline ? modlist::PipelinedSevenZipExtractor::DescribeArchive(*manifest)
                                     : std::nullopt;
    std::wostringstream configLog;
    configLog << L"mode=" << (direct ? L"direct" : L"staged")
              << L" verification=" << (usePipeline ? L"inline" : L"separate")
              << L" manifest_files=" << manifest->files.size()
              << L" archive_bytes=" << manifestBytes << L" manifest_bytes=" << manifestBytes;
    if (archive) {
      configLog << L" selected_archive_bytes=" << archive->bytes
                << L" selected_volumes=" << archive->volumeCount;
    } else {
      configLog << L" selected_archive_bytes=unavailable selected_volumes=unavailable";
    }
    if (archive && manifest->hashChunkSize > 0) {
      configLog << L" selected_chunks=" << archive->chunkCount
                << L" chunk_size_bytes=" << manifest->hashChunkSize;
    } else {
      configLog << L" selected_chunks=unavailable chunk_size_bytes=unavailable";
    }
    if (manifestSha256.empty()) {
      configLog << L" package_id=unavailable package_id_basis=unavailable";
    } else {
      configLog << L" package_id=" << Widen(manifestSha256) << L" package_id_basis=manifest_sha256";
    }
    configLog << L" unpacked_bytes=" << manifest->unpackedSize
              << L" source_root=\"" << ArchiveFolder().root_name().wstring()
              << L"\" extraction_root=\"" << unpackFolder.root_name().wstring()
              << L"\" final_root=\"" << installFolder.root_name().wstring() << L"\"";
    if (usePipeline) configLog << L" sample_interval_s=" << kPipelineLogInterval.count();
    runLog->Record(L"config", configLog.str());
  } catch (...) {
    // Diagnostics must not affect archive selection or installation.
    runLog->Record(L"config", L"telemetry=unavailable");
  }
  if (usePipeline) {
    PostLog(hwnd, L"Доступна асинхронная проверка SHA-256 во время распаковки.");
  } else {
    if (!pipelineLibrary.ok()) {
      PostLog(hwnd, L"Асинхронная проверка недоступна: " + Widen(pipelineLibrary.error()));
    } else {
      PostLog(hwnd, L"Manifest не содержит совместимые блоки SHA-256; используется обычная проверка.");
    }
    runLog->Phase(L"manifest_validation");
    if (!VerifyPackageManifest(hwnd, *manifest)) {
      finish();
      return;
    }
  }

  runLog->Phase(L"prepare_output");
  PostLog(hwnd, L"Поиск архива для распаковки...");
  auto firstArchivePart = package.firstArchivePart;
  firstArchivePart = ArchivePartFromManifest(*manifest);
  if (!firstArchivePart.has_value()) {
    firstArchivePart = FindFirstArchivePart(ArchiveFolder());
  }
  if (!firstArchivePart.has_value()) {
    PostLog(hwnd, L"Архив не найден/не скачан. Ошибка распаковки.");
    finish();
    return;
  }

  PostLog(hwnd, L"Выбранная папка установки: " + PathToDisplay(installFolder));

  if (const auto emptyError = FolderMustBeEmptyError(unpackFolder, L"Папка распаковки");
      emptyError.has_value()) {
    PostLog(hwnd, *emptyError);
    finish();
    return;
  }
  if (!direct) {
    if (const auto emptyError = FolderMustBeEmptyError(installFolder, L"Папка установки");
        emptyError.has_value()) {
      PostLog(hwnd, *emptyError);
      finish();
      return;
    }
  }

  modlist::PathValidator pathValidator;
  const bool sameVolume = pathValidator.IsSameDrive(unpackFolder, installFolder);
  const auto requirements = SpaceRequirementsFromManifest(*manifest);
  const auto plan = modlist::PlanInstallSpace(requirements.unpackedBytes, sameVolume);
  if (plan.unpackRequiredBytes > 0) {
    const uintmax_t unpackFree = FreeBytes(unpackFolder);
    PostLog(hwnd, L"Свободное место для распаковки: " + FormatBytes(unpackFree) +
                      L"; требуется с запасом: " + FormatBytes(plan.unpackRequiredBytes));
    if (unpackFree < plan.unpackRequiredBytes) {
      PostLog(hwnd, L"Не хватает места для распаковки архива");
      finish();
      return;
    }
  }
  if (plan.installRequiredBytes > 0) {
    const uintmax_t installFree = FreeBytes(installFolder);
    PostLog(hwnd, L"Свободное место для установки: " + FormatBytes(installFree) +
                      L"; требуется: " + FormatBytes(plan.installRequiredBytes));
    if (installFree < plan.installRequiredBytes) {
      PostLog(hwnd, L"Не хватает места для установки распакованных файлов");
      finish();
      return;
    }
  } else if (requirements.unpackedBytes > 0) {
    PostLog(hwnd, L"Распаковка и установка находятся на одном томе; вторая полная копия не требуется.");
  }

  std::unique_ptr<modlist::StagingSession> stagingSession;
  if (!direct) {
    const auto packageId = modlist::Sha256::FileHexDigest(ManifestPath());
    if (!packageId.ok()) {
      PostLog(hwnd, L"Не удалось определить владельца рабочей папки: " + Widen(packageId.error()));
      finish();
      return;
    }
    std::error_code createError;
    std::filesystem::create_directories(unpackFolder, createError);
    auto session = modlist::BeginOwnedStaging(unpackFolder, ExeFolder(), packageId.value());
    if (createError || !session.ok()) {
      PostLog(hwnd, L"Невозможно безопасно занять рабочую папку распаковки: " +
          Widen(createError ? createError.message() : session.error()));
      finish();
      return;
    }
    stagingSession = std::move(session.value());
  }

  bool extracted = false;
  if (usePipeline) {
    modlist::PipelinedExtractionConfig extraction;
    extraction.sevenZipLibrary = pipelineLibrary.value();
    extraction.archiveFolder = ArchiveFolder();
    extraction.installFolder = unpackFolder;
    extraction.maxOutputPathLength = direct ? modlist::kDirectExtractionPathBudget : 0;
    extraction.manifest = &*manifest;
    extraction.cancelRequested = &g_stopRequested;
    runLog->Phase(L"verified_extract");
    runLog->Record(L"decoder", L"threads=" + std::to_wstring(extraction.decoderThreads));
    extracted = RunPipelinedExtractionStep(hwnd, extraction, *runLog, 0, 95);
  } else {
    modlist::SevenZipExtractor extractor;
    auto sevenZip = extractor.LocateExecutable(ExeFolder());
    if (!sevenZip.ok()) {
      PostLog(hwnd, L"Ошибка 7-Zip: " + Widen(sevenZip.error()));
      finish();
      return;
    }
    runLog->Phase(L"extract");
    extracted = ExtractArchiveChain(
        hwnd, extractor, sevenZip.value(), *firstArchivePart, unpackFolder,
        35, 60, requirements.unpackedBytes);
  }
  if (!extracted) {
    PostProgress(hwnd, 0);
    finish();
    return;
  }

  runLog->Phase(L"finalize");
  bool installed = InstallExtractedFiles(hwnd, unpackFolder, installFolder);
  if (installed && stagingSession) {
    runLog->Phase(L"staging_cleanup");
    const auto completed = stagingSession->Complete();
    if (!completed.ok()) {
      PostLog(hwnd, L"Не удалось завершить рабочую сессию: " + Widen(completed.error()));
      installed = false;
    } else if (completed.value() == modlist::StagingCompletion::EmptyDirectoriesRetained) {
      PostLog(hwnd, L"Staging retained: only empty directories remain at " + PathToDisplay(unpackFolder));
    }
  }
  if (installed) {
    PostLog(hwnd, L"Установка выполнена");
    PostStatus(hwnd, L"Установка 100%");
  }
  PostProgress(hwnd, installed ? 100 : 0);
  finish(installed);
}

bool ValidateFolders(const SpaceRequirements& requirements = {},
                     bool allowCleanupPrompt = false,
                     const std::filesystem::path& extractionFolder = {},
                     std::unique_ptr<InstallRunLog>* runLog = nullptr) {
  modlist::PathValidator validator;
  bool ok = true;
  std::vector<std::wstring> errors;
  std::vector<std::wstring> cleanupErrors;
  PendingFolderCleanup pendingCleanup;
  g_pendingFolderCleanup.reset();
  const auto failRun = [&] {
    if (runLog && *runLog) (*runLog)->Finish(L"failed");
  };

  auto addError = [&](const std::wstring& message) {
    AppendLog(message);
    errors.push_back(message);
    ok = false;
  };
  auto queueCleanup = [&](const std::filesystem::path& folder, bool staging) {
    std::string packageIdentity;
    if (staging) {
      const auto packageId = modlist::Sha256::FileHexDigest(ManifestPath());
      if (!packageId.ok()) {
        addError(L"Не удалось проверить владельца рабочей папки распаковки: " + Widen(packageId.error()));
        return;
      }
      packageIdentity = packageId.value();
    }
    const auto ticket = modlist::PrepareFolderCleanup(folder, ExeFolder(), staging
        ? modlist::FolderCleanupKind::OwnedStaging
        : modlist::FolderCleanupKind::ExplicitFinalOverwrite, packageIdentity);
    if (!ticket.ok()) {
      addError((staging
          ? L"Рабочая папка не подтверждена как неактивная папка этого пакета. Автоматическая очистка запрещена. Выберите другой диск или проверьте файлы вручную:\n"
          : L"Небезопасно перезаписывать итоговую папку. Ссылки, точки подключения и изменившиеся пути не допускаются:\n") +
          PathToDisplay(folder) + L"\n\n" + Widen(ticket.error()));
      return;
    }
    if (staging) {
      pendingCleanup.unpackFolder = folder;
      pendingCleanup.unpackTicket = ticket.value();
    } else {
      pendingCleanup.installFolder = folder;
      pendingCleanup.installTicket = ticket.value();
    }
    ok = false;
  };

  const auto installText = GetText(g_installEdit);
  const auto selectedInstallRoot = std::filesystem::path(installText);
  const auto installFolder = FinalInstallFolder(selectedInstallRoot);
  const auto unpackFolder = extractionFolder.empty() ? SelectedUnpackFolder() : extractionFolder;
  for (const auto& folder : {unpackFolder, installFolder}) {
    if (const auto error = RuntimeOverlapError(folder); error.has_value()) {
      failRun();
      SendUiError(UiText("path_error_title", L"Ошибка пути"), *error);
      return false;
    }
  }
  if ((!installFolder.empty() && modlist::InstallationOverlapsPackage(installFolder, ExeFolder())) ||
      (!unpackFolder.empty() && modlist::InstallationOverlapsPackage(unpackFolder, ExeFolder()))) {
    failRun();
    SendUiError(UiText("path_error_title", L"Ошибка пути"),
                PackageOverlapMessage(installFolder));
    return false;
  }
  if (!unpackFolder.empty()) {
    const auto result = validator.ValidateInstallFolder(unpackFolder);
    AppendLog(L"Unpack folder: " + PathToDisplay(unpackFolder) + L" - " + Widen(result.message));
    if (result.warning) {
      AppendLog(L"Warning: " + Widen(result.message));
    }
    if (!result.ok) {
      addError(L"Папка распаковки недоступна: " + Widen(result.message));
    }
    if (result.ok) {
      if (const auto emptyError = FolderMustBeEmptyError(unpackFolder, L"Папка распаковки");
          emptyError.has_value()) {
        const auto message = *emptyError + L"\n" + PathToDisplay(unpackFolder);
        if (allowCleanupPrompt && IsExistingNonEmptyDirectory(unpackFolder)) {
          AppendLog(message);
          cleanupErrors.push_back(message);
          queueCleanup(unpackFolder, !IsSameFolder(unpackFolder, installFolder));
        } else {
          addError(message);
        }
      }
    }
  } else if (!installText.empty()) {
    addError(L"Не удалось определить диск для распаковки из папки установки.");
  }

  if (!installText.empty() && !installFolder.empty()) {
    const auto result = validator.ValidateInstallFolder(installFolder);
    AppendLog(L"Итоговая папка установки: " + PathToDisplay(installFolder) +
              L" - " + Widen(result.message));
    if (result.warning) {
      AppendLog(L"Warning: " + Widen(result.message));
    }
    if (!result.ok) {
      addError(L"Папка установки недоступна: " + Widen(result.message));
    }
    if (!unpackFolder.empty() && IsChildFolder(installFolder, unpackFolder)) {
      addError(L"Папка установки не может располагаться в папке распаковки.");
    }
    if (result.ok && (unpackFolder.empty() || !IsSameFolder(unpackFolder, installFolder))) {
      if (const auto emptyError = FolderMustBeEmptyError(installFolder, L"Папка установки");
          emptyError.has_value()) {
        const auto message = *emptyError + L"\n" + PathToDisplay(installFolder);
        if (allowCleanupPrompt && IsExistingNonEmptyDirectory(installFolder)) {
          AppendLog(message);
          cleanupErrors.push_back(message);
          queueCleanup(installFolder, false);
        } else {
          addError(message);
        }
      }
    }
  } else {
    addError(installText.empty()
                 ? L"Папка установки не выбрана."
                 : L"Не удалось определить имя папки сборки из manifest.json.");
  }

  if (!unpackFolder.empty() && !installFolder.empty()) {
    const bool sameVolume = validator.IsSameDrive(unpackFolder, installFolder);
    const auto plan = modlist::PlanInstallSpace(requirements.unpackedBytes, sameVolume);
    if (!HasEnoughSpace(unpackFolder, plan.unpackRequiredBytes, L"Папка распаковки")) {
      errors.push_back(L"Недостаточно свободного места для распаковки.");
      ok = false;
    }
    if (plan.installRequiredBytes > 0) {
      if (!HasEnoughSpace(installFolder, plan.installRequiredBytes, L"Папка установки")) {
        errors.push_back(L"Недостаточно свободного места для установки.");
        ok = false;
      }
    } else if (requirements.unpackedBytes > 0) {
      AppendLog(IsSameFolder(unpackFolder, installFolder)
          ? L"Распаковка прямо в папку установки; вторая полная копия не требуется."
          : L"Папки находятся на одном томе: установка будет перемещением и не требует второй полной копии.");
    }
  }

  if (!pendingCleanup.empty()) {
    if (errors.empty()) {
      if (runLog && *runLog) {
        (*runLog)->Phase(L"await_cleanup_confirmation");
        pendingCleanup.runLog = std::move(*runLog);
      }
      g_pendingFolderCleanup = std::move(pendingCleanup);
      SendUiCleanupConfirm(*g_pendingFolderCleanup);
    } else {
      errors.insert(errors.end(), cleanupErrors.begin(), cleanupErrors.end());
    }
  }

  if (!ok && !errors.empty()) {
    failRun();
    std::wostringstream message;
    for (size_t i = 0; i < errors.size(); ++i) {
      if (i > 0) {
        message << L"\n\n";
      }
      message << errors[i];
    }
    SendUiError(UiText("path_error_title", L"Ошибка пути"), message.str());
  }

  return ok;
}

void ValidatePackage() {
  SendMessageW(g_progress, PBM_SETPOS, 0, 0);
  SendUiProgress(0, g_statusText);
  AppendLog(L"Проверка архива");
  auto package = ReadPackageFromUi();
  if (!package.ok()) {
    AppendLog(L"Ошибка сборки: " + Widen(package.error()));
    return;
  }

  if (package.value().firstArchivePart.has_value()) {
    AppendLog(L"Первая часть архива: " + PathToDisplay(*package.value().firstArchivePart));
  } else {
    AppendLog(L"Архив не найден/не скачан. Ошибка распаковки.");
  }

  std::wstring manifestMessage;
  auto manifest = LoadPackageManifest(manifestMessage);
  AppendLog(manifestMessage);
  if (manifest.has_value()) {
    AppendLog(L"Manifest files: " + std::to_wstring(manifest->files.size()));
    AppendLog(L"Manifest archive entry: " + PathToDisplay(manifest->extract.firstArchivePart));
    if (manifest->unpackedSize > 0) {
      AppendLog(L"Размер распакованной сборки: " + FormatBytes(manifest->unpackedSize));
    }
    if (!VerifyPackageManifest(GetParent(g_progress), *manifest)) {
      SendMessageW(g_progress, PBM_SETPOS, 0, 0);
      SendUiProgress(0, L"Ошибка проверки");
      return;
    }
  }

  const auto requirements = EstimateSpaceRequirements(package.value());
  ValidateFolders(requirements);

  modlist::SevenZipExtractor extractor;
  auto sevenZip = extractor.LocateExecutable(ExeFolder());
  if (sevenZip.ok()) {
    AppendLog(L"7-Zip: " + PathToDisplay(sevenZip.value()));
  } else {
    AppendLog(L"7-Zip warning: " + Widen(sevenZip.error()));
  }
  SendMessageW(g_progress, PBM_SETPOS, 100, 0);
  SendUiProgress(100, g_statusText);
}

void SetControlsRunning(HWND hwnd, bool running) {
  (void)running;
  SetWindowTextW(GetDlgItem(hwnd, kPauseButton), L"Пауза");
  ShowWizardPage(hwnd, g_page);
}

void TogglePause(HWND hwnd) {
  (void)hwnd;
  AppendLog(L"Пауза недоступна во время проверки.");
}

void StopInstall() {
  if (!g_workerRunning) {
    AppendLog(L"Нет активных операций для остановки.");
    return;
  }
  g_stopRequested = true;
  AppendLog(L"Остановка. Существующие файлы сборки останутся без изменений.");
}

void StartInstall(HWND hwnd, std::unique_ptr<InstallRunLog> runLog = {}) {
  if (g_installCompleted) {
    SendMessageW(hwnd, WM_CLOSE, 0, 0);
    return;
  }
  if (g_workerRunning) {
    AppendLog(L"Установщик уже запущен.");
    return;
  }
  if (!runLog) runLog = std::make_unique<InstallRunLog>();
  runLog->Phase(L"preflight");
  if (const auto documentsError = EnsureGameDocumentsFolders();
      documentsError.has_value()) {
    AppendLog(*documentsError);
    runLog->Finish(L"failed");
    SendUiError(UiText("documents_error_title", L"Ошибка папки документов"), *documentsError);
    return;
  }
  AppendLog(L"Начало установки...");
  auto package = ReadPackageFromUi();
  if (!package.ok()) {
    AppendLog(L"Ошибка сборки: " + Widen(package.error()));
    runLog->Finish(L"failed");
    return;
  }
  std::wstring manifestMessage;
  auto manifest = LoadPackageManifest(manifestMessage);
  if (!manifest.has_value()) {
    AppendLog(manifestMessage);
    AppendLog(L"Необходим файл manifest.json рядом с установщиком.");
    runLog->Finish(L"failed");
    return;
  }
  g_archiveFolderName = Widen(manifest->archiveName);
  SendUiState();
  const auto installFolder =
      FinalInstallFolder(std::filesystem::path(GetText(g_installEdit)));
  const auto unpackFolder = modlist::AutomaticUnpackFolder(installFolder);
  if (installFolder.empty() || unpackFolder.empty()) {
    runLog->Finish(L"failed");
    SendUiError(UiText("path_error_title", L"Ошибка пути"),
                L"Выберите полную папку установки на диске.");
    return;
  }
  if (const auto error = RuntimeOverlapError(installFolder); error.has_value()) {
    runLog->Finish(L"failed");
    SendUiError(UiText("path_error_title", L"Ошибка пути"), *error);
    return;
  }
  if (modlist::InstallationOverlapsPackage(installFolder, ExeFolder())) {
    runLog->Finish(L"failed");
    SendUiError(UiText("path_error_title", L"Ошибка пути"),
                PackageOverlapMessage(installFolder));
    return;
  }
  g_stopRequested = false;
  g_workerRunning = true;
  SetControlsRunning(hwnd, true);
  g_closeAfterWorker = false;
  PostStatus(hwnd, L"Проверка путей в архиве...");
  AppendLog(L"Проверка путей всех файлов и папок в архиве перед распаковкой...");
  runLog->Phase(L"archive_path_check");
  std::thread([hwnd, package = std::move(package.value()), manifest = std::move(*manifest),
               installFolder, unpackFolder, runLog = std::move(runLog)]() mutable {
    auto prepared = std::make_unique<PreparedExtraction>();
    prepared->package = std::move(package);
    prepared->installFolder = installFolder;
    prepared->plan.folder = unpackFolder;
    prepared->runLog = std::move(runLog);
    modlist::PipelinedSevenZipExtractor inspector;
    const auto library = inspector.LocateLibrary(ExeFolder());
    if (library.ok()) {
      modlist::PipelinedExtractionConfig config;
      config.sevenZipLibrary = library.value();
      config.archiveFolder = ArchiveFolder();
      config.manifest = &manifest;
      config.cancelRequested = &g_stopRequested;
      const auto plan = inspector.PlanExtraction(config, installFolder, unpackFolder);
      if (plan.ok()) {
        prepared->plan = plan.value();
      } else {
        prepared->inspectionError = plan.error();
      }
    } else {
      prepared->inspectionError = library.error();
    }
    prepared->runLog->EndPhase();
    if (PostMessageW(hwnd, kExtractionPlanMessage, 0,
                     reinterpret_cast<LPARAM>(prepared.get()))) {
      prepared.release();
    }
  }).detach();
}

void ConfirmPendingFolderCleanup(HWND hwnd) {
  if (g_workerRunning) {
    SendUiError(UiText("installer_busy_title", L"Установщик занят"),
                UiText("installer_busy_message", L"Установщик уже запущен."));
    return;
  }

  if (!g_pendingFolderCleanup.has_value()) {
    SendUiError(UiText("cleanup_cancelled_title", L"Очистка отменена"),
                L"Папки для очистки больше не выбраны.");
    return;
  }

  auto pending = std::move(*g_pendingFolderCleanup);
  g_pendingFolderCleanup.reset();
  if (pending.runLog) pending.runLog->Phase(L"cleanup_existing");
  const auto currentUnpackFolder = SelectedUnpackFolder();
  const auto selectedRoot = std::filesystem::path(GetText(g_installEdit));
  const auto currentInstallFolder = FinalInstallFolder(selectedRoot);

  const bool safeUnpack =
      pending.unpackFolder.empty() ||
      (!currentUnpackFolder.empty() &&
       IsSameFolder(pending.unpackFolder, currentUnpackFolder) &&
       IsSameFolder(currentUnpackFolder.parent_path(), currentUnpackFolder.root_path()) &&
       !modlist::InstallationOverlapsPackage(currentUnpackFolder, ExeFolder()) &&
       !modlist::InstallationOverlapsRuntime(currentUnpackFolder) &&
       !IsSameFolder(currentUnpackFolder, currentUnpackFolder.root_path()) &&
       currentUnpackFolder.filename() == kUnpackFolderName);
  const bool safeInstall =
      pending.installFolder.empty() ||
      (!selectedRoot.empty() && !currentInstallFolder.empty() &&
       IsSameFolder(pending.installFolder, currentInstallFolder) &&
       IsSameFolder(currentInstallFolder.parent_path(), selectedRoot) &&
       !modlist::InstallationOverlapsPackage(currentInstallFolder, ExeFolder()) &&
       !modlist::InstallationOverlapsRuntime(currentInstallFolder) &&
       !IsSameFolder(currentInstallFolder, currentInstallFolder.root_path()));
  if (!safeUnpack || !safeInstall) {
    AppendLog(L"Очистка отменена: выбранные папки изменились.");
    if (pending.runLog) pending.runLog->Finish(L"failed");
    SendUiError(UiText("cleanup_cancelled_title", L"Очистка отменена"),
                L"Выбранные папки изменились. Нажмите «Установить» и проверьте пути ещё раз.");
    return;
  }

  if (!pending.unpackFolder.empty()) {
    AppendLog(L"Пользователь подтвердил очистку: " + PathToDisplay(currentUnpackFolder));
    const auto cleared = pending.unpackTicket.has_value()
        ? modlist::ClearFolderContents(*pending.unpackTicket)
        : modlist::Result<void>::Error("Missing staging cleanup identity");
    if (!cleared.ok()) {
      const auto error = L"Рабочая папка распаковки не очищена:\n" +
          PathToDisplay(currentUnpackFolder) + L"\n\n" + Widen(cleared.error());
      AppendLog(error);
      if (pending.runLog) pending.runLog->Finish(L"failed");
      SendUiError(UiText("cleanup_error_title", L"Ошибка очистки"), error);
      return;
    }
    AppendLog(L"Папка распаковки очищена.");
  }

  if (!pending.installFolder.empty()) {
    AppendLog(L"Пользователь подтвердил очистку: " + PathToDisplay(currentInstallFolder));
    const auto cleared = pending.installTicket.has_value()
        ? modlist::ClearFolderContents(*pending.installTicket)
        : modlist::Result<void>::Error("Missing final-folder cleanup identity");
    if (!cleared.ok()) {
      const auto error = L"Перезапись итоговой папки отменена:\n" +
          PathToDisplay(currentInstallFolder) + L"\n\n" + Widen(cleared.error());
      AppendLog(error);
      if (pending.runLog) pending.runLog->Finish(L"failed");
      SendUiError(UiText("cleanup_error_title", L"Ошибка очистки"), error);
      return;
    }
    AppendLog(L"Папка установки очищена.");
  }

  StartInstall(hwnd, std::move(pending.runLog));
}

void CancelPendingFolderCleanup() {
  if (g_pendingFolderCleanup.has_value()) {
    if (g_pendingFolderCleanup->runLog) g_pendingFolderCleanup->runLog->Finish(L"declined");
    AppendLog(L"Очистка отменена пользователем. Файлы не изменены.");
    g_pendingFolderCleanup.reset();
    SendUiState();
  }
}

void RunUnpackWorker(HWND hwnd, std::filesystem::path archiveFirstPart, std::filesystem::path unpackFolder) {
  g_workerRunning = true;
  PostProgress(hwnd, 0);
  PostLog(hwnd, L"Распаковка архива: " + PathToDisplay(archiveFirstPart));
  if (const auto error = RuntimeOverlapError(unpackFolder); error.has_value()) {
    PostLog(hwnd, *error);
    FinishWorker(hwnd);
    return;
  }

  if (const auto emptyError = FolderMustBeEmptyError(unpackFolder, L"Папка распаковки");
      emptyError.has_value()) {
    PostLog(hwnd, *emptyError);
    g_workerRunning = false;
    PostMessageW(hwnd, kWorkerFinishedMessage, 0, 0);
    return;
  }

  const uintmax_t archiveBytes = EstimateNearbyArchiveBytes(archiveFirstPart.parent_path());
  if (archiveBytes > 0) {
    const uintmax_t requiredBytes = modlist::ExtractionSpaceRequirement(archiveBytes);
    const uintmax_t unpackFree = FreeBytes(unpackFolder);
    PostLog(hwnd, L"Свободное место для распаковки: " + FormatBytes(unpackFree) +
                      L"; требуется с запасом: " + FormatBytes(requiredBytes));
    if (unpackFree < requiredBytes) {
      PostLog(hwnd, L"Не хватает места для распаковки архива");
      g_workerRunning = false;
      PostMessageW(hwnd, kWorkerFinishedMessage, 0, 0);
      return;
    }
  }

  modlist::SevenZipExtractor extractor;
  auto sevenZip = extractor.LocateExecutable(ExeFolder());
  if (!sevenZip.ok()) {
    PostLog(hwnd, L"Ошибка 7-Zip: " + Widen(sevenZip.error()));
    g_workerRunning = false;
    PostMessageW(hwnd, kWorkerFinishedMessage, 0, 0);
    return;
  }

  const auto packageId = modlist::Sha256::FileHexDigest(ManifestPath());
  if (!packageId.ok()) {
    PostLog(hwnd, L"Не удалось определить владельца рабочей папки: " + Widen(packageId.error()));
    FinishWorker(hwnd);
    return;
  }
  std::error_code createError;
  std::filesystem::create_directories(unpackFolder, createError);
  auto stagingSession = modlist::BeginOwnedStaging(unpackFolder, ExeFolder(), packageId.value());
  if (createError || !stagingSession.ok()) {
    PostLog(hwnd, L"Невозможно безопасно занять рабочую папку распаковки: " +
        Widen(createError ? createError.message() : stagingSession.error()));
    FinishWorker(hwnd);
    return;
  }

  const bool extracted = ExtractArchiveChain(hwnd, extractor, sevenZip.value(), std::move(archiveFirstPart), std::move(unpackFolder));
  PostProgress(hwnd, extracted ? 100 : 0);
  g_workerRunning = false;
  PostMessageW(hwnd, kWorkerFinishedMessage, 0, 0);
}

void UnpackOnly(HWND hwnd) {
  if (g_workerRunning) {
    AppendLog(L"Установщик уже запущен.");
    return;
  }

  const auto unpackFolder = SelectedUnpackFolder();
  const auto installFolder = std::filesystem::path(GetText(g_installEdit));
  if (unpackFolder.empty() || installFolder.empty()) {
    AppendLog(L"Выберите папку для установки перед распаковкой.");
    return;
  }
  if (const auto error = RuntimeOverlapError(unpackFolder); error.has_value()) {
    SendUiError(UiText("path_error_title", L"Ошибка пути"), *error);
    return;
  }

  modlist::PathValidator validator;
  const auto unpack = validator.ValidateInstallFolder(unpackFolder);
  AppendLog(L"Unpack folder: " + PathToDisplay(unpackFolder) + L" - " + Widen(unpack.message));
  if (!unpack.ok) {
    return;
  }
  const auto install = validator.ValidateInstallFolder(installFolder);
  AppendLog(L"Install folder: " + Widen(install.message));
  if (!install.ok) {
    return;
  }

  auto archive = FindFirstArchivePart(ArchiveFolder());
  if (!archive.has_value()) {
    std::wstring manifestMessage;
    auto manifest = LoadPackageManifest(manifestMessage);
    AppendLog(manifestMessage);
    if (manifest.has_value()) {
      archive = ArchivePartFromManifest(*manifest);
    } else if (PackageManifestFileExists()) {
      return;
    }
  }
  if (!archive.has_value()) {
    AppendLog(L"Архив не найден/не скачан. Ошибка распаковки.");
    return;
  }

  g_workerRunning = true;
  g_stopRequested = false;
  SetControlsRunning(hwnd, true);
  g_closeAfterWorker = false;
  std::thread(RunUnpackWorker, hwnd, *archive, unpackFolder).detach();
}

void OpenLogFile(HWND owner = g_mainWindow) {
#ifdef MODLIST_PATCH_INSTALLER
  if (g_patchLogPath.empty()) return;
  const auto opened = ShellExecuteW(owner, L"open", g_patchLogPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  if (reinterpret_cast<INT_PTR>(opened) <= 32) {
    ShowThemedMessage(owner, kPatchTitle,
        L"Не удалось открыть журнал:\n" + PathToDisplay(g_patchLogPath));
  }
#else
  const auto path = AppLogPath();
  ShellExecuteW(owner, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

#ifdef MODLIST_PATCH_INSTALLER
using PatchTicket = std::unique_ptr<modlist::patch::PatchFolder>;
using modlist::patch::PatchStage;
using modlist::patch::PatchProgress;
using modlist::patch::PatchOutcome;

bool g_patchSelecting = false;
PatchTicket g_patchFolder;
std::thread g_patchWorker;
std::mutex g_patchUpdateMutex;
int g_patchPercent = 0;
PatchProgress g_patchProgress{PatchStage::Checking};
std::chrono::steady_clock::time_point g_patchStarted;
std::vector<std::wstring> g_patchLogLines;
std::optional<modlist::patch::PatchOutcome> g_patchOutcome;

std::wstring PatchStatusText(const PatchProgress& state) {
  const auto count = [&]() -> std::wstring {
    if (!state.total) return L"…";
    return L": " + std::to_wstring(state.done) + L" из " + std::to_wstring(state.total);
  };
  switch (state.stage) {
    case PatchStage::Checking: return L"Проверка файлов обновления…";
    case PatchStage::Saving: return L"Сохранение исходных файлов…";
    case PatchStage::Planning: return L"Проверка папки сборки…";
    case PatchStage::Replacing: return L"Замена файлов" + count();
    case PatchStage::Finishing: return L"Завершение обновления…";
    case PatchStage::Restoring: return L"Восстановление исходных файлов" + count();
    case PatchStage::ManualCheck: return L"Проверка списка удаления…";
    case PatchStage::Removing: return L"Удаление по списку" + count();
    case PatchStage::RecoveryCheck: return L"Проверка возможности восстановления…";
    case PatchStage::Complete: return L"Готово";
    case PatchStage::Extracting: {
      auto text = L"Проверка " + std::to_wstring(state.verified) + L"% | Распаковка " +
          std::to_wstring(state.extracted) + L"%";
      if (state.bytesPerSecond) text += L" | " + FormatBytes(state.bytesPerSecond) + L"/с";
      return text;
    }
  }
  return {};
}

DialogAction FolderAction(int id, const wchar_t* label, const std::filesystem::path& folder) {
  return {id, label, 198, [folder](HWND popup) {
    const auto attributes = GetFileAttributesW(folder.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        reinterpret_cast<INT_PTR>(ShellExecuteW(popup, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
      ShowThemedMessage(popup, kPatchTitle, L"Не удалось открыть папку:\n" + PathToDisplay(folder));
    }
  }};
}

std::wstring PatchErrorText(const PatchOutcome& result, bool manual) {
  const auto& reason = result.detail;
  const auto has = [&](std::string_view text) { return reason.find(text) != std::string::npos; };
  if (result.cancelled) return manual ? L"Удаление остановлено." : L"Обновление остановлено.";
  if (has("Windows error 5)") || has("Windows error 32)") || has("Windows error 33)") ||
      has("read-only item")) {
    std::wstring error = manual ? L"Не удалось удалить" : L"Не удалось обновить";
    if (!result.problemPath.empty()) error += L" «" + PathToDisplay(result.problemPath) + L"».";
    else error += L" файлы сборки.";
    return error + L"\n\nЗакройте игру, Mod Organizer 2 и другие программы, которые используют файлы сборки. "
                   L"Проверьте права на запись и повторите попытку.";
  }
  if (has("SHA256 mismatch") || has("archive volume") || has("Archive volume") ||
      has("Cannot read the patch archive")) {
    return L"Не удалось проверить архив обновления. Убедитесь, что все части архива скачаны и лежат рядом "
           L"с патчером. Перехешируйте торрент и повторите попытку.";
  }
  if (has("Ambiguous archive")) return L"В manifest.json указаны и целый архив, и его части. "
      L"Запросите исправленный пакет обновления у автора сборки.";
  if (has("manifest") || has("Manifest") || has("for delete.txt") || has("delete-list")) {
    return L"Не удалось прочитать данные обновления. Проверьте, что файл manifest.json находится "
           L"рядом с патчером и относится к этому обновлению.";
  }
  if (has("free space")) return L"Недостаточно места для распаковки обновления. Освободите место на диске сборки.";
  if (has("Manual cleanup cannot delete")) return L"Нельзя удалить «" + PathToDisplay(result.problemPath) +
      L"»: без этого элемента патчер не распознает сборку. Файлы не удалены. Обратитесь к автору обновления.";
  if (has("modlist root")) return L"Выберите папку сборки с ModOrganizer.exe, Stock Game и mods.";
  if (has("path limit")) return L"Слишком длинный путь. Переместите сборку ближе к корню диска.";
  return manual ? L"Не удалось завершить удаление. Откройте журнал, чтобы узнать причину."
                : L"Не удалось применить обновление. Откройте журнал, чтобы узнать причину.";
}

PatchTicket FindRegisteredPatchFolder(const std::filesystem::path& package) {
  constexpr wchar_t key[] = L"SOFTWARE\\Bethesda Softworks\\Skyrim Special Edition";
  constexpr DWORD views[] = {RRF_SUBKEY_WOW6432KEY, RRF_SUBKEY_WOW6464KEY};
  for (const DWORD view : views) {
    std::wstring value(kPatchPathCapacity, L'\0');
    DWORD bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"Installed Path", view | RRF_RT_REG_SZ,
                     nullptr, value.data(), &bytes) != ERROR_SUCCESS ||
        bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) != 0) {
      continue;
    }
    value.resize(bytes / sizeof(wchar_t) - 1);
    if (value.find(L'\0') != std::wstring::npos) continue;
    auto leaf = std::filesystem::path(value);
    if (!leaf.is_absolute()) continue;
    if (!leaf.has_filename() && leaf.has_relative_path()) leaf = leaf.parent_path();
    if (CompareStringOrdinal(leaf.filename().c_str(), -1, L"Stock Game", -1, TRUE) != CSTR_EQUAL) {
      continue;
    }
    auto opened = modlist::patch::OpenPatchFolder(
        leaf, package, modlist::patch::PatchSelection::RegisteredStock);
    if (opened.ok()) return std::move(opened.value());
  }
  return {};
}

int ConfirmPatchFolder(HWND hwnd, const modlist::patch::PatchFolder& folder) {
  return ShowThemedMessage(hwnd, kPatchTitle,
      L"Найдена копия сборки по пути «" + PathToDisplay(folder.Root()) + L"». Это верный путь?",
      true);
}

PatchTicket ChoosePatchFolder(HWND hwnd, bool tryRegistry) {
  const auto package = ExeFolder();
  if (package.empty()) {
    ShowThemedMessage(hwnd, kPatchTitle, L"Не удалось определить папку пакета обновления.");
    return {};
  }
  if (tryRegistry) {
    if (auto ticket = FindRegisteredPatchFolder(package)) {
      const int choice = ConfirmPatchFolder(hwnd, *ticket);
      if (choice == IDYES) return ticket;
      if (choice != IDNO) return {};
    }
  }
  if (!IsWindow(hwnd)) return {};
  const auto selected = PickFolder(hwnd);
  if (!selected || !IsWindow(hwnd)) return {};

  auto opened = modlist::patch::OpenPatchFolder(*selected, package);
  if (!opened.ok()) {
    const auto& reason = opened.error();
    const auto hint = reason.find("overlap") != std::string::npos
        ? L"Переместите папку обновления с архивом и патчером за пределы сборки."
        : L"Выберите папку сборки с ModOrganizer.exe, Stock Game и mods на локальном диске.";
    ShowThemedMessage(hwnd, kPatchTitle, L"Не удалось открыть папку сборки:\n«" +
        PathToDisplay(*selected) + L"»\n\n" + hint);
    return {};
  }
  if (ConfirmPatchFolder(hwnd, *opened.value()) == IDYES) return std::move(opened.value());
  return {};
}

void UpdatePatchControls(HWND hwnd) {
  const bool running = g_workerRunning.load();
  const bool editable = !running && !g_installCompleted;
  for (const int id : {kAutomaticMode, kManualMode, kInstallBrowse}) {
    EnableWindow(GetDlgItem(hwnd, id), editable);
    InvalidateRect(GetDlgItem(hwnd, id), nullptr, FALSE);
  }
  const auto start = GetDlgItem(hwnd, kStartButton);
  SetWindowTextW(start, g_installCompleted ? UiText("button_close", L"Закрыть").c_str()
      : g_patchMode == PatchMode::Manual ? L"Удалить по списку" : L"Обновить");
  EnableWindow(start, !running && (g_installCompleted || g_patchFolder != nullptr));
  InvalidateRect(start, nullptr, FALSE);
  EnableWindow(GetDlgItem(hwnd, kStopButton), running && !g_stopRequested);
  EnableWindow(GetDlgItem(hwnd, kOpenLogButton), !g_patchLogPath.empty());
}

void ShowPatchReady(HWND hwnd) {
  UpdatePatchControls(hwnd);
  SendUiProgress(0, !g_patchFolder ? kPatchIdle : g_patchMode == PatchMode::Manual
      ? L"Удаление по списку без резервной копии. Архив не проверяется и не распаковывается."
      : L"Готово к автоматическому обновлению");
}

void StartPatchLog(const modlist::patch::PatchFolder& folder) {
  // Do not write beside the executable before the user confirms a separate modlist.
  g_patchLogFile.reset();
  g_patchLogPath.clear();
  g_patchLogWriteFailed = false;
  try {
    auto opened = modlist::patch::PatchLogFile::Open(folder);
    if (opened.ok()) {
      g_patchLogPath = opened.value()->Path();
      g_patchLogFile = std::move(opened.value());
      AppendLogToView(L"Файл журнала: " + PathToDisplay(g_patchLogPath));
    } else {
      AppendLogToView(L"Не удалось сохранить журнал: " + Widen(opened.error()));
    }
  } catch (...) {
    AppendLogToView(L"Не удалось открыть файл журнала.");
  }
}

void StartPatch(HWND hwnd, std::string recoveryDigest = {});

void SelectPatchFolder(HWND hwnd, bool tryRegistry) {
  if (g_workerRunning || g_patchSelecting || g_installCompleted) return;
  g_patchSelecting = true;
  auto ticket = ChoosePatchFolder(hwnd, tryRegistry);
  g_patchSelecting = false;
  if (!ticket || !IsWindow(hwnd)) return;

  g_patchFolder = std::move(ticket);
  const auto path = PathToDisplay(g_patchFolder->Root());
  SetText(g_installEdit, path);
  SendUiPath(L"installFolder", path);
  ShowPatchReady(hwnd);
  if (g_patchFolder->RecoveryOnly()) StartPatch(hwnd);
}

void StartPatch(HWND hwnd, std::string recoveryDigest) {
  if (!g_patchFolder || g_workerRunning || g_patchSelecting || g_installCompleted) return;
  const bool recovering = g_patchFolder->RecoveryOnly();
  if (!recovering && !recoveryDigest.empty()) return;
  StartPatchLog(*g_patchFolder);
  AppendLog(L"Папка сборки: «" + PathToDisplay(g_patchFolder->Root()) + L"»");
  AppendLog(recovering ? (recoveryDigest.empty() ? L"Проверка прерванного обновления." : L"Восстановление подтверждено.")
            : g_patchMode == PatchMode::Manual ? L"Ручной режим: только удаление по списку."
                                            : L"Автоматическое обновление.");
  g_stopRequested = false;
  g_patchPercent = 0;
  g_patchStarted = std::chrono::steady_clock::now();
  g_patchProgress = {recovering ? PatchStage::RecoveryCheck :
                     g_patchMode == PatchMode::Manual ? PatchStage::ManualCheck : PatchStage::Checking};
  g_patchLogLines.clear();
  SendUiProgress(0, PatchStatusText(g_patchProgress));

  if (SetTimer(hwnd, kPatchPollTimer, 100, nullptr) != 0) {
    try {
      // The confirmed folder remains pinned across retries; selection is locked until join.
      g_patchWorker = std::thread([folder = g_patchFolder.get(), mode = g_patchMode,
                                   digest = std::move(recoveryDigest)]() {
        modlist::patch::PatchOutcome outcome;
        try {
          modlist::patch::PatchOptions options;
          options.mode = mode;
          options.cancelRequested = &g_stopRequested;
          options.progress = [](int percent, const PatchProgress& status) {
            std::lock_guard lock(g_patchUpdateMutex);
            g_patchPercent = percent;
            g_patchProgress = status;
          };
          options.log = [](std::string_view line) {
            SavePatchLog(line);
            auto text = Widen(std::string(line));
            std::lock_guard lock(g_patchUpdateMutex);
            g_patchLogLines.push_back(std::move(text));
          };
          if (g_patchLogFile) options.diagnostics = SavePatchLog;
          outcome = folder->RecoveryOnly() ? modlist::patch::RecoverPatch(*folder, digest, options)
                                           : modlist::patch::ApplyPatch(*folder, options);
        } catch (const std::exception& error) {
          outcome.detail = error.what();
        } catch (...) {
          outcome.detail = "Unexpected patch worker error.";
        }
        std::lock_guard lock(g_patchUpdateMutex);
        g_patchOutcome.emplace(std::move(outcome));
      });
      g_workerRunning = true;
      UpdatePatchControls(hwnd);
      return;
    } catch (const std::exception&) {
      KillTimer(hwnd, kPatchPollTimer);
    }
  }
  SendUiStatus(L"Не удалось запустить обновление");
  AppendLog(g_statusText);
  g_patchLogFile.reset();
  UpdatePatchControls(hwnd);
  ShowThemedMessage(hwnd, kPatchTitle, g_statusText);
}

void RequestPatchStop(HWND hwnd) {
  if (!g_workerRunning || g_stopRequested.exchange(true)) return;
  UpdatePatchControls(hwnd);
  SendUiStatus(L"Остановка… Ожидайте завершения операции.");
  AppendLog(g_statusText);
}

void ReleasePatchSelection(HWND hwnd) {
  g_patchFolder.reset();
  SetText(g_installEdit, L"");
  SendUiPath(L"installFolder", L"");
  UpdatePatchControls(hwnd);
}

void FinishPatch(HWND hwnd, const PatchOutcome& result, int percent, int elapsed) {
  const auto root = g_patchFolder->Root();
  const auto package = g_patchFolder->Package();
  const bool recovering = g_patchFolder->RecoveryOnly();
  const bool preview = !result.recoveryDigest.empty();
  const bool pending = !result.recoveryFolder.empty();
  const bool manual = !recovering && g_patchMode == PatchMode::Manual;
  g_installCompleted = result.succeeded && !recovering;
  if ((pending || recovering) && !preview) ReleasePatchSelection(hwnd);
  else UpdatePatchControls(hwnd);

  std::vector<DialogAction> actions;
  const auto logButton = [&] {
    if (!g_patchLogPath.empty()) actions.push_back({kOpenLogButton, L"Открыть лог", 124, OpenLogFile});
  };
  const auto modlistButton = [&] {
    actions.push_back(FolderAction(kShowModlist, L"Открыть папку сборки", root));
  };
  std::wstring summary, detail;
  if (recovering || (pending && !result.succeeded)) {
    if (result.succeeded) {
      summary = L"Исходные файлы восстановлены.";
      detail = summary + L"\nЗаново выберите папку сборки, чтобы запустить обновление.\n\n"
          L"Рабочие данные сохранены:\n" + PathToDisplay(result.retainedFolder);
      modlistButton();
    } else if (preview) {
      summary = L"Обнаружено прерванное обновление.";
      detail = summary + L"\n\nВосстановить исходные файлы в папке\n«" + PathToDisplay(root) +
          L"»?\n\nСуществующие файлы не будут заменены. Рабочие данные сохранятся отдельно.";
      actions.push_back({kRestoreOriginals, L"Восстановить", 146});
    } else {
      summary = result.cancelled ? L"Операция остановлена." : L"Требуется проверка рабочих данных.";
      if (result.detail == "COMMITTED") {
        summary = L"Обновление уже применено.";
        detail = L"Не восстанавливайте старые файлы поверх обновления. Рабочие данные сохранены.";
      } else if (result.detail == "RESTORED") {
        detail = L"Исходные файлы уже восстановлены. Рабочие данные сохранены.";
      } else if (!recovering) {
        detail = L"Не удалось подтвердить завершение обновления. Не удаляйте резервные копии. "
                 L"Заново выберите папку сборки для проверки возможности восстановления.";
      } else if (!result.problemPath.empty()) {
        detail = L"Не удалось безопасно восстановить «" + PathToDisplay(result.problemPath) +
            L"». Не удаляйте и не заменяйте файлы вручную. Отправьте журнал автору сборки.";
      } else {
        detail = L"Автоматическое восстановление не завершено. Не удаляйте рабочую папку. "
                 L"Закройте игру и Mod Organizer 2, затем заново выберите папку сборки. "
                 L"Если ошибка повторится, отправьте журнал автору сборки.";
      }
      detail = summary + L"\n\n" + detail + L"\n\n" + PathToDisplay(result.recoveryFolder);
      actions.push_back(FolderAction(kShowRecovery, L"Рабочая папка", result.recoveryFolder));
    }
    if (!result.succeeded) logButton();
    actions.push_back({IDOK, preview ? L"Отмена" : L"OK", 96});
  } else if (result.succeeded && manual) {
    summary = L"Удаление завершено. Распакуйте архив вручную.";
    detail = kManualInstructions;
    actions.push_back(FolderAction(kShowPackage, L"Открыть папку с архивом", package));
    modlistButton();
    actions.push_back({IDOK, L"OK", 80});
  } else if (result.succeeded) {
    summary = L"Обновление успешно установлено!";
    detail = summary + L"\n\nПапка сборки:\n" + PathToDisplay(root) +
        L"\n\nВремя установки: " + (elapsed ? FormatEta(elapsed) : L"менее секунды");
    if (pending) {
      detail += L"\n\nНе удалось удалить рабочую папку:\n" + PathToDisplay(result.recoveryFolder) +
                L"\nВосстанавливать старые файлы не нужно.";
    }
    modlistButton();
    actions.push_back({kClosePatchApp, L"Закрыть", 106});
  } else {
    summary = result.cancelled ? L"Операция остановлена." :
        manual ? L"Не удалось завершить удаление." : L"Не удалось применить обновление.";
    detail = PatchErrorText(result, manual);
    if (result.originalsRestored) detail += L"\n\nИсходные файлы восстановлены.";
    if (manual) detail += L"\n\nУже удалённые файлы не восстанавливаются.";
    actions.push_back({IDRETRY, L"Повторить", 120});
    if (!manual && !result.cancelled && !result.problemPath.empty()) {
      actions.push_back({kChooseManual, L"Вручную", 112});
    }
    logButton();
  }
  SendUiProgress(result.succeeded ? 100 : percent, summary);
  if (recovering || !result.succeeded) SavePatchLog(result.detail);
  AppendLog(detail);
  if (g_patchLogWriteFailed) AppendLogToView(L"Часть журнала не удалось сохранить на диск.");
  g_patchLogFile.reset();
  int choice = IDCANCEL;
  if (!g_closeAfterWorker || manual || pending || recovering || (!result.succeeded && !result.cancelled)) {
    g_patchSelecting = true;
    choice = ShowThemedMessage(hwnd, kPatchTitle, detail, false, std::move(actions));
    g_patchSelecting = false;
  }
  if (!IsWindow(hwnd)) return;
  if (g_closeAfterWorker || choice == kClosePatchApp) {
    DestroyWindow(hwnd);
  } else if (preview) {
    if (choice == kRestoreOriginals) StartPatch(hwnd, result.recoveryDigest);
    else ReleasePatchSelection(hwnd);
  } else if (choice == IDRETRY) {
    StartPatch(hwnd);
  } else if (choice == kChooseManual) {
    g_patchMode = PatchMode::Manual;
    ShowPatchReady(hwnd);
  }
}

void PollPatchWorker(HWND hwnd) {
  int percent;
  PatchProgress status{PatchStage::Checking};
  std::vector<std::wstring> lines;
  std::optional<modlist::patch::PatchOutcome> outcome;
  {
    std::lock_guard lock(g_patchUpdateMutex);
    percent = g_patchPercent;
    status = g_patchProgress;
    lines.swap(g_patchLogLines);
    outcome.swap(g_patchOutcome);
  }
  for (const auto& line : lines) AppendLogToView(line);
  const auto elapsed = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::steady_clock::now() - g_patchStarted).count());
  if (!outcome) {
    if (g_stopRequested && status.stage != PatchStage::Restoring) return;
    SendUiProgress(percent, PatchStatusText(status) + L" | Прошло " + FormatEta(elapsed));
    return;
  }

  KillTimer(hwnd, kPatchPollTimer);
  g_patchWorker.join();
  g_workerRunning = false;
  FinishPatch(hwnd, *outcome, percent, elapsed);
}
#endif

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
  switch (message) {
    case WM_CREATE: {
      g_mainWindow = hwnd;
#ifndef MODLIST_PATCH_INSTALLER
      INITCOMMONCONTROLSEX controls{};
      controls.dwSize = sizeof(controls);
      controls.dwICC = ICC_PROGRESS_CLASS;
      InitCommonControlsEx(&controls);
      AppLogPath();
#endif
      ApplyWindowFrameTheme(hwnd);
      std::wstring themeWarning;
      if (!g_nativeView.Initialize(hwnd, &themeWarning)) {
        return -1;
      }
      std::wstring stringsWarning;
      g_strings.LoadEmbedded(&stringsWarning);
#ifdef MODLIST_PATCH_INSTALLER
      g_statusText = kPatchIdle;
#else
      g_statusText = UiText("status_idle", L"Ожидание | Ожидание проверки");
      SetWindowTextW(hwnd, UiText("window_title", L"Modlist Installer Beta").c_str());
#endif
      g_contentBrush = CreateSolidBrush(kContentColor);
      g_headerBrush = CreateSolidBrush(kHeaderColor);
      g_panelBrush = CreateSolidBrush(kPanelColor);
      g_footerBrush = CreateSolidBrush(kFooterColor);
      g_editBrush = CreateSolidBrush(g_nativeView.InputColor());
#ifdef MODLIST_PATCH_INSTALLER
      const HWND automatic = CreateButton(hwnd, kAutomaticMode, L"Автоматически", 0, 0, 1, 1);
      const HWND manual = CreateButton(hwnd, kManualMode, L"Вручную", 0, 0, 1, 1);
      g_installEdit = CreateEdit(hwnd, kInstallEdit, 0, 0, 1, 1);
      const HWND browse = CreateButton(hwnd, kInstallBrowse, UiText("button_browse", L"Обзор").c_str(), 0, 0, 1, 1);
      const HWND start = CreateButton(hwnd, kStartButton, L"Обновить", 0, 0, 1, 1);
      const HWND stop = CreateButton(hwnd, kStopButton, UiText("button_stop", L"Остановить").c_str(), 0, 0, 1, 1);
      const HWND openLog = CreateButton(hwnd, kOpenLogButton, UiText("button_open_log", L"Открыть лог").c_str(), 0, 0, 1, 1);
#else
      g_stepLabel = CreateLabel(hwnd, L"", 16, 18, 720, 24);
      g_welcomeTitle = CreateLabel(hwnd, UiText("app_title", L"Modlist Installer Beta").c_str(), 16, 92, 720, 38);
      g_welcomeBody = CreateLabel(hwnd, L"", 16, 146, 720, 90);
      g_downloadLabel = CreateLabel(hwnd, L"Package", 16, 112, 100, 20);
      g_unpackDriveLabel = CreateLabel(hwnd, L"Unpack drive", 16, 136, 100, 20);
      g_unpackTargetLabel = CreateLabel(hwnd, UiText("unpack_target_empty", L"Выберите диск").c_str(), 160, 136, 420, 20);
      g_installLabel = CreateLabel(hwnd, L"Установка", 16, 178, 100, 20);
      g_downloadEdit = CreateEdit(hwnd, kDownloadEdit, 120, 22, 420, 25);
      g_unpackDriveCombo = CreateCombo(hwnd, kUnpackDriveCombo, 120, 132, 120, 180);
      CreateButton(hwnd, kDrivePickerButton, UiText("button_choose", L"Выберите").c_str(), 120, 132, 126, 32);
      g_installEdit = CreateEdit(hwnd, kInstallEdit, 120, 57, 420, 25);
      CreateButton(hwnd, kDownloadBrowse, UiText("button_browse", L"Обзор").c_str(), 550, 22, 88, 25);
      CreateButton(hwnd, kInstallBrowse, UiText("button_browse", L"Обзор").c_str(), 550, 57, 88, 25);
      CreateButton(hwnd, kValidateButton, UiText("button_validate", L"Проверка").c_str(), 120, 96, 120, 30);
      CreateButton(hwnd, kStartButton, UiText("button_install", L"Установить").c_str(), 252, 96, 120, 30);
      CreateButton(hwnd, kUnpackButton, UiText("button_unpack", L"Распаковка").c_str(), 384, 96, 120, 30);
      CreateButton(hwnd, kPauseButton, UiText("button_pause", L"Пауза").c_str(), 516, 96, 120, 30);
      CreateButton(hwnd, kStopButton, UiText("button_stop", L"Остановить").c_str(), 648, 96, 104, 30);
      CreateButton(hwnd, kOpenLogButton, UiText("button_open_log", L"Открыть лог").c_str(), 16, 450, 112, 30);
      g_previousButton = CreateButton(hwnd, kPreviousButton, UiText("button_previous", L"Предыдущий").c_str(), 632, 450, 100, 30);
      g_nextButton = CreateButton(hwnd, kNextButton, UiText("button_next", L"Дальше").c_str(), 744, 450, 100, 30);
      g_progress = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE,
                                   16, 142, 622, 20, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kProgress)), g_instance, nullptr);
      g_statusLabel = CreateWindowExW(0, L"STATIC", g_statusText.c_str(),
                                      WS_CHILD | WS_VISIBLE,
                                      16, 170, 622, 22, hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kStatusLabel)), g_instance, nullptr);
#endif
      g_logEdit = CreateWindowExW(0, L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                  16, 177, 622, 258, hwnd,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kLogEdit)), g_instance, nullptr);
#ifdef MODLIST_PATCH_INSTALLER
      if (!automatic || !manual || !g_installEdit || !g_logEdit || !browse || !start || !stop || !openLog) return -1;
      SendMessageW(g_installEdit, EM_SETREADONLY, TRUE, 0);
#endif
      RecreateUiFonts(hwnd);
      SendMessageW(g_logEdit, EM_SETLIMITTEXT, 4 * 1024 * 1024, 0);
#ifndef MODLIST_PATCH_INSTALLER
      SetWindowTheme(g_unpackDriveCombo, L"DarkMode_CFD", nullptr);
#endif
      SetWindowTheme(g_installEdit, L"DarkMode_Explorer", nullptr);
      SetWindowTheme(g_logEdit, L"DarkMode_Explorer", nullptr);
#ifdef MODLIST_PATCH_INSTALLER
      UpdatePatchControls(hwnd);
#else
      const int comboItemHeight = MulDiv(
          static_cast<int>(g_nativeView.Theme().controlHeight) - 2,
          static_cast<int>(GetDpiForWindow(hwnd)), 96);
      SendMessageW(g_unpackDriveCombo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), comboItemHeight);
      SendMessageW(g_unpackDriveCombo, CB_SETITEMHEIGHT, 0, comboItemHeight);
      SendMessageW(g_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
      SendMessageW(g_progress, PBM_SETBARCOLOR, 0, static_cast<LPARAM>(RGB(159, 196, 216)));
      SendMessageW(g_progress, PBM_SETBKCOLOR, 0, static_cast<LPARAM>(kContentColor));
      SetText(g_downloadEdit, PackageFolder().wstring());
      PopulateDriveCombo();
      SetText(g_installEdit, L"");
      AppendLog(L"App log: " + PathToDisplay(AppLogPath()));
      AppendLog(L"Тема и текст интерфейса встроены в установщик.");
      if (!themeWarning.empty()) {
        AppendLog(themeWarning);
      }
      if (!stringsWarning.empty()) {
        AppendLog(stringsWarning);
      }
      AppendLog(L"Manifest auto-detected at: " + PathToDisplay(ManifestPath()));
      AppendLog(L"Archive parts are detected in: " + PathToDisplay(ArchiveFolder()));
      std::wstring manifestMessage;
      auto manifest = LoadPackageManifest(manifestMessage);
      AppendLog(manifestMessage);
      if (manifest.has_value()) {
        g_archiveFolderName = Widen(manifest->archiveName);
        AppendLog(L"Manifest archive size: " + FormatBytes(ManifestRequiredBytes(*manifest)));
        AppendLog(L"Manifest archive entry: " + PathToDisplay(manifest->extract.firstArchivePart));
        AppendLog(L"Папка сборки: " + g_archiveFolderName);
        if (manifest->unpackedSize > 0) {
          AppendLog(L"Unpacked payload size: " + FormatBytes(manifest->unpackedSize));
        }
      } else {
        auto package = ReadPackageFromUi();
        if (!package.ok()) {
          AppendLog(L"Package auto-detect: " + Widen(package.error()));
        }
      }
      AppendLog(L"Пути в архиве будут проверены перед распаковкой. Короткие пути: прямо в папку установки; длинные: через <drive>:\\Unpacking.");
#endif
      Layout(hwnd);
#ifndef MODLIST_PATCH_INSTALLER
      ShowWizardPage(hwnd, WizardPage::Activity);
#endif
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT paint{};
      BeginPaint(hwnd, &paint);
#ifndef MODLIST_PATCH_INSTALLER
      const auto finalFolder = FinalInstallFolder(std::filesystem::path(GetText(g_installEdit)));
#endif
      modlist::NativeInstallerViewState state;
#ifdef MODLIST_PATCH_INSTALLER
      state.title = kPatchTitle;
      state.version = kInstallerBuildLabel;
      state.patchWarning = kManualWarning;
      state.installFolderLabel = L"Папка сборки";
      state.finalPathLabel = L"Подтверждённый путь";
      state.finalInstallFolder = g_patchFolder ? PathToDisplay(g_patchFolder->Root()) : kPatchIdle;
#else
      state.title = UiText("app_title", L"Modlist Installer Beta");
      state.version = UiText("app_version", kInstallerBuildLabel);
      state.unpackNote = UiText(
          "unpack_note",
          L"Установщик проверит пути в архиве и распакует файлы прямо в папку установки, если пути достаточно короткие. Иначе он использует временную папку, затем перенесет файлы.");
      state.installFolderLabel = UiText("install_folder_label", L"Папка установки");
      state.finalPathLabel = UiText("final_path_label", L"Итоговый путь");
      state.finalInstallFolder = finalFolder.empty()
                                     ? UiText("final_path_empty", L"Выберите папку установки")
                                     : finalFolder.wstring();
#endif
      state.status = g_statusText;
      state.progress = g_progressPercent;
      g_nativeView.Paint(hwnd, state, &paint.rcPaint);
      EndPaint(hwnd, &paint);
      return 0;
    }
    case WM_CTLCOLORSTATIC: {
      HDC dc = reinterpret_cast<HDC>(wParam);
      HWND control = reinterpret_cast<HWND>(lParam);
      SetBkMode(dc, TRANSPARENT);
#ifdef MODLIST_PATCH_INSTALLER
      if (control == g_installEdit) {
        SetBkMode(dc, OPAQUE);
        SetTextColor(dc, g_nativeView.TextColor());
        SetBkColor(dc, g_nativeView.InputColor());
        return reinterpret_cast<LRESULT>(g_editBrush);
      }
#endif
      if (control == g_logEdit) {
        SetBkMode(dc, OPAQUE);
        SetTextColor(dc, g_nativeView.MutedColor());
        SetBkColor(dc, g_nativeView.InputColor());
        return reinterpret_cast<LRESULT>(g_editBrush);
      }
      if (control == g_stepLabel) {
        SetTextColor(dc, kAccentTextColor);
        return reinterpret_cast<LRESULT>(g_headerBrush);
      } else if (control == g_welcomeTitle) {
        SetTextColor(dc, kPrimaryTextColor);
      } else if (control == g_welcomeBody || control == g_statusLabel || control == g_unpackTargetLabel) {
        SetTextColor(dc, kMutedTextColor);
      } else {
        SetTextColor(dc, kPrimaryTextColor);
      }
      return reinterpret_cast<LRESULT>(g_panelBrush);
    }
    case WM_CTLCOLOREDIT: {
      HDC dc = reinterpret_cast<HDC>(wParam);
      SetTextColor(dc, g_nativeView.TextColor());
      SetBkColor(dc, g_nativeView.InputColor());
      return reinterpret_cast<LRESULT>(g_editBrush);
    }
    case WM_CTLCOLORLISTBOX: {
      HDC dc = reinterpret_cast<HDC>(wParam);
      SetTextColor(dc, g_nativeView.TextColor());
      SetBkColor(dc, g_nativeView.InputColor());
      return reinterpret_cast<LRESULT>(g_editBrush);
    }
    case WM_MEASUREITEM: {
      auto* item = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
      if (item != nullptr && item->CtlType == ODT_COMBOBOX) {
        item->itemHeight = MulDiv(
            static_cast<int>(g_nativeView.Theme().controlHeight) - 2,
            static_cast<int>(GetDpiForWindow(hwnd)), 96);
        return TRUE;
      }
      return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_DRAWITEM: {
      const auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
      if (item != nullptr && item->CtlType == ODT_BUTTON) {
        DrawNsisButton(*item);
        return TRUE;
      }
      if (item != nullptr && item->CtlType == ODT_COMBOBOX) {
        return g_nativeView.DrawComboItem(*item) ? TRUE : FALSE;
      }
      return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_SIZE:
      g_nativeView.Resize(LOWORD(lParam), HIWORD(lParam));
      Layout(hwnd);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    case WM_DPICHANGED: {
      g_nativeView.DiscardDeviceResources();
      const auto* suggested = reinterpret_cast<const RECT*>(lParam);
      if (suggested != nullptr) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
      }
      RecreateUiFonts(hwnd);
#ifndef MODLIST_PATCH_INSTALLER
      const int comboItemHeight = MulDiv(
          static_cast<int>(g_nativeView.Theme().controlHeight) - 2,
          static_cast<int>(GetDpiForWindow(hwnd)), 96);
      SendMessageW(g_unpackDriveCombo, CB_SETITEMHEIGHT,
                   static_cast<WPARAM>(-1), comboItemHeight);
      SendMessageW(g_unpackDriveCombo, CB_SETITEMHEIGHT, 0, comboItemHeight);
#endif
      Layout(hwnd);
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_GETMINMAXINFO: {
      auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
      const UINT dpi = GetDpiForWindow(hwnd);
      info->ptMinTrackSize.x = MulDiv(760, static_cast<int>(dpi), 96);
      info->ptMinTrackSize.y = MulDiv(600, static_cast<int>(dpi), 96);
      return 0;
    }
    case WM_COMMAND: {
      const int id = LOWORD(wParam);
#ifdef MODLIST_PATCH_INSTALLER
      if (HIWORD(wParam) != BN_CLICKED) return 0;
      if ((id == kAutomaticMode || id == kManualMode) && !g_workerRunning && !g_patchSelecting && !g_installCompleted) {
        g_patchMode = id == kManualMode ? PatchMode::Manual : PatchMode::Automatic;
        ShowPatchReady(hwnd);
      } else if (id == kInstallBrowse) {
        SelectPatchFolder(hwnd, false);
      } else if (id == kStartButton && !g_workerRunning && !g_patchSelecting) {
        if (g_installCompleted) SendMessageW(hwnd, WM_CLOSE, 0, 0);
        else StartPatch(hwnd);
      } else if (id == kStopButton) {
        RequestPatchStop(hwnd);
      } else if (id == kOpenLogButton && !g_patchSelecting) {
        OpenLogFile();
      }
#else
      if (id == kDownloadBrowse) {
        AppendLog(L"Package folder selection is disabled; manifest is loaded beside the executable.");
      } else if (id == kInstallBrowse) {
        if (auto path = PickFolder(hwnd)) {
          SetText(g_installEdit, path->wstring());
          SendUiPath(L"installFolder", path->wstring());
        }
      } else if (id == kUnpackDriveCombo && HIWORD(wParam) == CBN_SELCHANGE) {
        UpdateUnpackTargetLabel();
      } else if (id == kDrivePickerButton) {
        ShowDriveMenu(hwnd);
      } else if (id == kInstallEdit && HIWORD(wParam) == EN_CHANGE) {
        UpdateUnpackTargetLabel();
        InvalidateRect(hwnd, nullptr, FALSE);
      } else if (id == kOpenLogButton) {
        OpenLogFile();
      } else if (id == kValidateButton) {
        ValidatePackage();
      } else if (id == kStartButton) {
        StartInstall(hwnd);
      } else if (id == kUnpackButton) {
        UnpackOnly(hwnd);
      } else if (id == kPauseButton) {
        TogglePause(hwnd);
      } else if (id == kStopButton) {
        StopInstall();
      } else if (id == kPreviousButton) {
        GoToPreviousPage(hwnd);
      } else if (id == kNextButton) {
        GoToNextPage(hwnd);
      }
      SendUiState();
#endif
      return 0;
    }
#ifdef MODLIST_PATCH_INSTALLER
    case WM_TIMER:
      if (wParam == kPatchPollTimer && g_workerRunning) PollPatchWorker(hwnd);
      return 0;
#else
    case kLogMessage: {
      std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
      AppendLog(*text);
      return 0;
    }
    case kProgressMessage:
      if (!g_installCompleted) {
        SendMessageW(g_progress, PBM_SETPOS, static_cast<int>(wParam), 0);
        SendUiProgress(static_cast<int>(wParam), g_statusText);
      }
      return 0;
    case kStatusMessage: {
      std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
      if (!g_installCompleted) {
        SetWindowTextW(g_statusLabel, text->c_str());
        SendUiStatus(*text);
      }
      return 0;
    }
    case kValidationFailedMessage:
      SendUiError(UiText("validation_error_title", L"Ошибка проверки"),
                  UiText("validation_error_message",
                         L"Проверка завершилась ошибкой. Перехешируйте торрент файлы."));
      return 0;
    case kInstallFilesFailedMessage: {
      std::unique_ptr<ManualInstallRequiredData> data(
          reinterpret_cast<ManualInstallRequiredData*>(lParam));
      SendUiError(
          UiText("install_files_failed_title", L"Ошибка копирования"),
          g_strings.Format(
              "install_files_failed_message",
              L"Программе не удалось скопировать файлы. Пожалуйста, скопируйте их из:\n\n{source}\n\nв:\n\n{target}",
              {{L"source", PathToDisplay(data->source)},
               {L"target", PathToDisplay(data->target)}}));
      return 0;
    }
    case kExtractionPlanMessage: {
      std::unique_ptr<PreparedExtraction> prepared(reinterpret_cast<PreparedExtraction*>(lParam));
      g_workerRunning = false;
      SetControlsRunning(hwnd, false);
      if (g_closeAfterWorker) {
        prepared->runLog->Finish(L"cancelled", true);
        DestroyWindow(hwnd);
        return 0;
      }
      if (g_stopRequested) {
        prepared->runLog->Finish(L"cancelled", true);
        SendUiStatus(L"Установка остановлена пользователем");
        return 0;
      }
      const auto currentInstallFolder = FinalInstallFolder(std::filesystem::path(GetText(g_installEdit)));
      if (!IsSameFolder(currentInstallFolder, prepared->installFolder)) {
        prepared->runLog->Finish(L"failed");
        SendUiError(UiText("path_error_title", L"Ошибка пути"),
                    L"Папка установки изменилась. Нажмите «Установить» ещё раз.");
        return 0;
      }
      if (!prepared->inspectionError.empty()) {
        AppendLog(L"Проверка путей: " + Widen(prepared->inspectionError));
        if (prepared->inspectionError.find("unsafe output path") != std::string::npos) {
          prepared->runLog->Finish(L"failed");
          SendUiError(UiText("path_error_title", L"Ошибка пути"), L"Архив содержит небезопасный путь.");
          return 0;
        }
        AppendLog(L"Не удалось проверить все пути; используется короткая папка распаковки.");
      } else {
        AppendLog(L"Проверено путей: " + std::to_wstring(prepared->plan.entryCount) +
                  L"; самый длинный итоговый путь: " +
                  std::to_wstring(prepared->plan.longestFinalPath) + L"; лимит: 240.");
      }
      AppendLog(prepared->plan.direct
          ? L"Распаковка прямо в папку установки: " + PathToDisplay(prepared->plan.folder)
          : L"Распаковка через короткую папку: " + PathToDisplay(prepared->plan.folder));
      prepared->runLog->Phase(L"folder_check");
      SendUiStatus(L"Проверка папок установки...");
      const auto requirements = EstimateSpaceRequirements(prepared->package);
      if (!ValidateFolders(requirements, true, prepared->plan.folder, &prepared->runLog)) {
        if (prepared->runLog) prepared->runLog->Finish(L"failed");
        if (!g_workerRunning && !g_pendingFolderCleanup.has_value()) {
          SendUiStatus(UiText("status_idle", L"Ожидание | Ожидание проверки"));
        }
        return 0;
      }
      g_workerRunning = true;
      SetControlsRunning(hwnd, true);
      std::thread(RunInstallWorker, hwnd, std::move(prepared->package),
                  prepared->plan.folder, prepared->installFolder, std::move(prepared->runLog)).detach();
      return 0;
    }
    case kWorkerFinishedMessage: {
      AppendAppLog(L"UI: worker completion received; success=" + std::to_wstring(wParam != 0));
      g_workerRunning = false;
      SetControlsRunning(hwnd, false);
      if (wParam != 0 && !g_closeAfterWorker) {
        g_installCompleted = true;
        SendMessageW(g_progress, PBM_SETPOS, 100, 0);
        SetWindowTextW(g_statusLabel, L"Установка 100%");
        SendUiProgress(100, L"Установка 100%");
        SetWindowTextW(GetDlgItem(hwnd, kStartButton), UiText("button_close", L"Закрыть").c_str());
        SendUiState();
        ShowThemedMessage(hwnd, UiText("window_title", L"Modlist Installer Beta"),
                          UiText("install_complete_message", L"Установка завершена!"));
      } else {
        SendUiState();
      }
      if (g_closeAfterWorker) {
        DestroyWindow(hwnd);
      }
      return 0;
    }
#endif
    case WM_CLOSE:
      if (g_workerRunning) {
        g_closeAfterWorker = true;
#ifdef MODLIST_PATCH_INSTALLER
        RequestPatchStop(hwnd);
        SetWindowTextW(hwnd, L"Modlist Patch Installer - остановка…");
#else
        StopInstall();
        SetWindowTextW(hwnd, UiText("window_title_stopping", L"Modlist Installer Beta - остановка...").c_str());
        AppendLog(L"Ожидание остановки проверки перед закрытием.");
#endif
        return 0;
      }
      DestroyWindow(hwnd);
      return 0;
    case WM_DESTROY:
      DeleteObject(g_contentBrush);
      DeleteObject(g_headerBrush);
      DeleteObject(g_panelBrush);
      DeleteObject(g_footerBrush);
      DeleteObject(g_editBrush);
      DeleteObject(g_stepFont);
      DeleteObject(g_titleFont);
      DeleteObject(g_bodyFont);
      DeleteObject(g_labelFont);
      g_nativeView.DiscardDeviceResources();
      g_mainWindow = nullptr;
      PostQuitMessage(0);
      return 0;
    default:
      return DefWindowProcW(hwnd, message, wParam, lParam);
  }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  g_instance = instance;
  OleInitialize(nullptr);

  const wchar_t className[] = L"ModlistInstallerWindow";
  WNDCLASSW windowClass{};
  windowClass.lpfnWndProc = WindowProc;
  windowClass.hInstance = instance;
  windowClass.lpszClassName = className;
  windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
  windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_MODLIST_INSTALLER));
  windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
  RegisterClassW(&windowClass);

  constexpr DWORD windowStyle = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
  const UINT dpi = GetDpiForSystem();
  RECT windowRect{0, 0, MulDiv(920, static_cast<int>(dpi), 96),
                  MulDiv(660, static_cast<int>(dpi), 96)};
  AdjustWindowRectExForDpi(&windowRect, windowStyle, FALSE, 0, dpi);
#ifdef MODLIST_PATCH_INSTALLER
  HWND hwnd = CreateWindowExW(0, className, kPatchTitle,
#else
  HWND hwnd = CreateWindowExW(0, className, L"Modlist Installer Beta",
#endif
                              windowStyle,
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              windowRect.right - windowRect.left,
                              windowRect.bottom - windowRect.top,
                              nullptr, nullptr, instance, nullptr);
  if (hwnd == nullptr) {
    OleUninitialize();
    return 1;
  }

  RECT currentRect{};
  GetWindowRect(hwnd, &currentRect);
  const UINT windowDpi = GetDpiForWindow(hwnd);
  RECT initialRect{0, 0, MulDiv(920, static_cast<int>(windowDpi), 96),
                   MulDiv(660, static_cast<int>(windowDpi), 96)};
  AdjustWindowRectExForDpi(&initialRect, windowStyle, FALSE, 0, windowDpi);
  SetWindowPos(hwnd, nullptr, currentRect.left, currentRect.top,
               initialRect.right - initialRect.left,
               initialRect.bottom - initialRect.top,
               SWP_NOACTIVATE | SWP_NOZORDER);

  ShowWindow(hwnd, showCommand);
  UpdateWindow(hwnd);
#ifdef MODLIST_PATCH_INSTALLER
  SelectPatchFolder(hwnd, true);
#endif

  MSG message{};
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }

#ifdef MODLIST_PATCH_INSTALLER
  if (g_patchWorker.joinable()) {
    g_stopRequested = true;
    g_patchWorker.join();
  }
  g_patchFolder.reset();
#endif
  OleUninitialize();
  return static_cast<int>(message.wParam);
}
