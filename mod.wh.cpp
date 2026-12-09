// ==WindhawkMod==
// @id              recycle-bin-tray-mini
// @name            Recycle Bin Tray - Mini
// @description     Recycle Bin tray icon with drag & drop. Settings are hard-coded: vector style 2 when full, Segoe Fluent Icons U+E107 when empty.
// @version         1.0.0
// @author          Feuer (trimmed fork)
// @license         GPL-3.0
// @include         windhawk.exe
// @compilerOptions -lshell32 -ladvapi32 -luser32 -lole32 -loleaut32 -lgdi32 -lgdiplus -lshlwapi
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Recycle Bin Tray - Mini

Trimmed version of Recycle Bin Tray created by Wildstyle23 with all settings hard-coded:

* Hide when empty: off
* Drag & drop: on
* Full bin: vector icon, style 2
* Empty bin: Segoe Fluent Icons glyph U+E107 (falls back to the system icon if unavailable)
* Left click: nothing, double click: open, middle click: empty, right click: context menu
* Confirm before emptying: on
* Fallback refresh timer: 300 s
*/
// ==/WindhawkModReadme==

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#define INITGUID
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <string_view>
#include <type_traits>
#include <vector>
#include <initguid.h>
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <uiautomation.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sherrors.h>
#include <shlwapi.h>
#include <knownfolders.h>
#include <gdiplus.h>
#include <windhawk_api.h>
#include <windhawk_utils.h>
#include <strsafe.h>

// Hard-coded configuration
enum class TrayAction { None, Open, ContextMenu, Empty };

constexpr TrayAction kLeftClickAction = TrayAction::None;
constexpr TrayAction kDoubleClickAction = TrayAction::Open;
constexpr TrayAction kMiddleClickAction = TrayAction::Empty;
constexpr TrayAction kRightClickAction = TrayAction::ContextMenu;
constexpr bool kConfirmEmpty = true;
constexpr UINT kFallbackTimerSeconds = 300;

// Empty-bin icon: Segoe Fluent Icons U+E107, regular weight.
constexpr wchar_t kEmptyFontName[] = L"Segoe Fluent Icons";
constexpr wchar_t kEmptyGlyph[] = L"\uE107";
constexpr int kEmptyFontWeight = FW_NORMAL;

// Constants
constexpr UINT WM_USER_START_DRAG_POLL = WM_USER + 101;
constexpr UINT WM_USER_STOP_DRAG_POLL = WM_USER + 102;
constexpr UINT WM_USER_END_OLE_DRAG = WM_USER + 103;
constexpr UINT WM_USER_TRAY_DPI_CHANGED = WM_USER + 104;
constexpr UINT WM_USER_SHUTDOWN = WM_USER + 105;
constexpr UINT WM_USER_REFRESH_AFTER_TRAY_ADD = WM_USER + 106;
constexpr UINT WM_USER_RECYCLE_WORK_COMPLETE = WM_USER + 107;
constexpr int VECTOR_SUPERSAMPLE = 4;
constexpr wchar_t TRAY_WINDOW_CLASS[] = L"WindhawkRecycleTrayClass";
constexpr wchar_t DROP_OVERLAY_CLASS[] = L"WindhawkBinDropOverlay";

HANDLE g_hMouseHookThread = NULL;
DWORD g_mouseHookThreadId = 0;
std::atomic_bool g_mouseHookInstalled{false};
std::atomic_bool g_mouseHookStopRequested{false};
POINT g_dragStartPt = { 0, 0 };
HMODULE g_hThisModule = NULL;

static bool InitializeThisModuleHandle() {
    if (g_hThisModule) return true;

    return GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&g_hThisModule),
        &g_hThisModule) != FALSE;
}

// RAII wrappers
struct GdiObjectDeleter {
    void operator()(HGDIOBJ h) const {
        if (h) DeleteObject(h);
    }
};
using UniqueBitmap = std::unique_ptr<std::remove_pointer_t<HBITMAP>, GdiObjectDeleter>;
using UniqueFont = std::unique_ptr<std::remove_pointer_t<HFONT>, GdiObjectDeleter>;

struct IconDeleter {
    void operator()(HICON h) const {
        if (h) DestroyIcon(h);
    }
};
using UniqueIcon = std::unique_ptr<std::remove_pointer_t<HICON>, IconDeleter>;

struct MemDCDeleter {
    void operator()(HDC h) const {
        if (h) DeleteDC(h);
    }
};
using UniqueMemDC = std::unique_ptr<std::remove_pointer_t<HDC>, MemDCDeleter>;

struct OleInitGuard {
    HRESULT hr;

    OleInitGuard() : hr(OleInitialize(nullptr)) {}
    ~OleInitGuard() {
        if (SUCCEEDED(hr)) {
            OleUninitialize();
        }
    }

    OleInitGuard(const OleInitGuard&) = delete;
    OleInitGuard& operator=(const OleInitGuard&) = delete;

    explicit operator bool() const { return SUCCEEDED(hr); }
    HRESULT GetResult() const { return hr; }
};

class ThreadDpiAwarenessGuard {
public:
    ThreadDpiAwarenessGuard() {
        if (IsValidDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            m_previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }

    ~ThreadDpiAwarenessGuard() {
        if (m_previous) {
            SetThreadDpiAwarenessContext(m_previous);
        }
    }

    ThreadDpiAwarenessGuard(const ThreadDpiAwarenessGuard&) = delete;
    ThreadDpiAwarenessGuard& operator=(const ThreadDpiAwarenessGuard&) = delete;

    explicit operator bool() const { return m_previous != NULL; }

private:
    DPI_AWARENESS_CONTEXT m_previous = NULL;
};

class ScreenDC {
   public:
    ScreenDC() : m_hdc(GetDC(NULL)) {}
    ~ScreenDC() {
        if (m_hdc) ReleaseDC(NULL, m_hdc);
    }
    ScreenDC(const ScreenDC&) = delete;
    ScreenDC& operator=(const ScreenDC&) = delete;

    explicit operator bool() const { return m_hdc != NULL; }
    HDC get() const { return m_hdc; }

   private:
    HDC m_hdc;
};

class SelectObjectScope {
   public:
    SelectObjectScope(HDC hdc, HGDIOBJ hObj)
        : m_hdc(hdc), m_hOld(SelectObject(hdc, hObj)) {}
    ~SelectObjectScope() {
        if (m_hdc && m_hOld) SelectObject(m_hdc, m_hOld);
    }
    SelectObjectScope(const SelectObjectScope&) = delete;
    SelectObjectScope& operator=(const SelectObjectScope&) = delete;

   private:
    HDC m_hdc;
    HGDIOBJ m_hOld;
};

constexpr UINT TRAY_ICON_ID = 1001;
static const GUID TRAY_ICON_GUID =
    {0x4173737d, 0xce0b, 0x4c73, {0x96, 0x57, 0xa8, 0x69, 0x63, 0x05, 0x5a, 0x98}};
// NIF_GUID is preferred, but Windows also binds that GUID to the registering
// executable path. Fall back to hWnd+uID only if the GUID add is rejected.
bool g_trayUseGuid = true;
bool g_trayGuidValidated = false;
constexpr UINT WM_TRAYICON = WM_USER + 1;
constexpr UINT WM_SHELLNOTIFY = WM_USER + 2;

static constexpr LONG kRecycleBinShellChangeMask =
    SHCNE_RENAMEITEM |
    SHCNE_CREATE |
    SHCNE_DELETE |
    SHCNE_MKDIR |
    SHCNE_RMDIR |
    SHCNE_UPDATEDIR |
    SHCNE_UPDATEITEM |
    SHCNE_UPDATEIMAGE |
    SHCNE_RENAMEFOLDER |
    SHCNE_EXTENDED_EVENT;

constexpr UINT TIMER_CLICK_ID = 101;
constexpr UINT TIMER_REFRESH_ID = 102;
constexpr UINT TIMER_STARTUP_ID = 103;
constexpr UINT TIMER_DRAG_POLL_ID = 104;
constexpr UINT TIMER_DISPLAY_SETTLE_ID = 106;
constexpr UINT TIMER_SHELL_COALESCE_ID = 107;
constexpr UINT TIMER_DPI_REINSTALL_ID = 108;
constexpr UINT TIMER_DPI_WATCH_ID = 109;
constexpr UINT TIMER_SHELL_REGISTRATION_ID = 110;
constexpr UINT SHELL_REGISTRATION_DELAY_MS = 15000;
constexpr UINT DPI_WATCH_INTERVAL_MS = 30000;

constexpr UINT DRAG_POLL_INTERVAL_ACTIVE_MS = 40;
constexpr ULONGLONG OLE_STALE_GRACE_MS = 2000;

constexpr UINT DISPLAY_SETTLE_INTERVAL_MS = 200;
constexpr UINT DISPLAY_SETTLE_MAX_ATTEMPTS = 10;

constexpr UINT SHELL_COALESCE_INTERVAL_MS = 300;

constexpr UINT STARTUP_RETRY_MAX_ATTEMPTS = 8;
constexpr UINT STARTUP_RETRY_MAX_INTERVAL_MS = 4000;

constexpr UINT DPI_REINSTALL_DELAY_MS = 250;

constexpr DWORD TOOL_THREAD_SHUTDOWN_TIMEOUT_MS = 5000;
constexpr DWORD RECYCLE_WORKER_SHUTDOWN_TIMEOUT_MS = 2000;

constexpr UINT IDM_OPEN = 201;
constexpr UINT IDM_EMPTY = 202;
constexpr UINT IDM_PROPERTIES = 203;

// Cache key for rendered icon content
struct IconCacheKey {
    bool empty = false;
    bool dark = false;
    int iconSize = 0;

    bool operator==(const IconCacheKey& other) const = default;
};

// Runtime tray state
struct TrayState {
    RECT cachedIconRect = { 0 };
    bool isIconRectValid = false;
    bool dragPollTimerActive = false;
    bool dragRectRefreshed = false;
    bool dragChevronTracking = false;
    bool dragChevronBlocked = false;
    bool dragChevronProbeUnknown = false;
    bool dragChevronProbed = false;
    RECT dragChevronRect = { 0 };
    ULONGLONG dragChevronNextProbeTick = 0;
    ULONGLONG oleReleaseDeadline = 0;
    bool displaySettleTimerActive = false;
    bool shellCoalesceTimerActive = false;
    RECT displaySettleLastRect = { 0 };
    bool displaySettleHasRect = false;
    bool displaySettleProbedStableRect = false;
    UINT displaySettleAttempts = 0;
    UINT startupRetryAttempts = 0;
    UINT startupRetryIntervalMs = 0;
    IconCacheKey lastKey;
};

inline TrayState g_trayState;

inline std::atomic_bool g_oleDragActive{false};
inline std::atomic<ULONGLONG> g_oleDragGeneration{0};
inline bool g_dragGestureSawOle = false;
inline std::atomic_bool g_dropOverlayArmed{false};

inline IUIAutomation* g_trayUiAutomation = nullptr;
inline IUIAutomationTreeWalker* g_trayUiAutomationRawWalker = nullptr;
inline IUIAutomationCacheRequest* g_trayUiAutomationCacheRequest = nullptr;
inline bool g_trayUiAutomationCreateFailureLogged = false;

struct TrayGeometryCache {
    int renderSize = 0;
    int slotWidth = 0;
    int slotHeight = 0;
    bool renderSizeValid = false;
    bool hasShellGeometry = false;
};

static TrayGeometryCache g_trayGeometryCache;

struct SystemThemeCache {
    bool dark = false;
    bool valid = false;
};

static SystemThemeCache g_systemThemeCache;

void InvalidateIconRectCache() {
    g_trayState.isIconRectValid = false;
}

void InvalidateTrayRenderSize() {
    g_trayGeometryCache.renderSizeValid = false;
}

void InvalidateTrayPositionAndRenderSize() {
    InvalidateIconRectCache();
    InvalidateTrayRenderSize();
}

static bool ReadSystemDarkTheme() {
    HKEY hKey;
    DWORD data = 1;
    DWORD dataType = 0;
    DWORD dataSize = sizeof(data);
    LONG result = RegOpenKeyExW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        0,
        KEY_READ,
        &hKey
    );

    if (result == ERROR_SUCCESS) {
        result = RegQueryValueExW(
            hKey,
            L"SystemUsesLightTheme",
            NULL,
            &dataType,
            reinterpret_cast<LPBYTE>(&data),
            &dataSize);
        RegCloseKey(hKey);

        if (result != ERROR_SUCCESS ||
            dataType != REG_DWORD ||
            dataSize != sizeof(data)) {
            data = 1;
        }
    }

    return data == 0;
}

static bool GetSystemDarkTheme() {
    if (!g_systemThemeCache.valid) {
        g_systemThemeCache.dark = ReadSystemDarkTheme();
        g_systemThemeCache.valid = true;
    }
    return g_systemThemeCache.dark;
}

static bool RefreshSystemThemeCache() {
    const bool dark = ReadSystemDarkTheme();
    const bool changed =
        !g_systemThemeCache.valid || g_systemThemeCache.dark != dark;
    g_systemThemeCache.dark = dark;
    g_systemThemeCache.valid = true;
    return changed;
}

// Shared tray resources
class RecycleBinDropTarget;

struct RecycleDroppedItem {
    std::wstring path;
    std::wstring parentPath;
    bool isDirectory = false;
};

struct RecycleWorkerJob {
    HWND owner = NULL;
    std::vector<std::wstring> paths;
};

HANDLE g_hThread = NULL;
HWND g_hWnd = NULL;
HWND g_hOverlayWnd = NULL;
RecycleBinDropTarget* g_pDropTarget = NULL;
NOTIFYICONDATAW g_nid = {0};
ULONG g_shellNotifyLock = 0;
bool g_iconVisible = false;
ULONGLONG g_suppressLeftActivationUntil = 0;
ULONGLONG g_trayModifyFailureCount = 0;
bool g_trayVersion4 = false;
std::atomic_bool g_shutdownRequested{false};
UINT g_shellModalDepth = 0;

bool g_firstShellRegistrationGateOpen = false;
bool g_shellRegistrationRefreshPending = false;

bool g_hostDpiProbeActive = false;
bool g_pendingDpiShellReinstall = false;
bool QueryTrayIconRect(HWND hWnd, RECT& rect, bool forceRefresh);
static void ResetChevronDragTracking();
static void ShutdownTrayUiAutomation();
bool RefreshTrayGeometry(HWND hWnd, bool forceRegeneration);
static HWND GetSafeHwnd();
const WCHAR* TimerName(UINT timerId);
bool SetLoggedTimer(HWND hWnd, UINT timerId, UINT intervalMs);
bool StopTimer(HWND hWnd, UINT timerId);
LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam);
UniqueIcon g_hCurrentIcon;
bool g_forceIconRegen = true;
ULONG_PTR g_gdiplusToken = 0;
bool g_gdiplusInitialized = false;
UINT g_wmTaskbarCreated = 0;

HANDLE g_hRecycleWorkerThread = NULL;
HANDLE g_hRecycleWorkerEvent = NULL;
RecycleWorkerJob* g_pendingRecycleWorkerJob = nullptr;
std::atomic_bool g_recycleWorkerStop{false};
std::atomic_bool g_recycleWorkerBusy{false};

static RecycleWorkerJob* TakePendingRecycleWorkerJob() {
    return static_cast<RecycleWorkerJob*>(InterlockedExchangePointer(
        reinterpret_cast<PVOID volatile*>(&g_pendingRecycleWorkerJob), nullptr));
}

static bool CanCloseTrayHost() {
    return g_shellModalDepth == 0 && !g_recycleWorkerBusy.load();
}

class ShellModalScope {
public:
    explicit ShellModalScope(HWND owner) : m_owner(owner) {
        ++g_shellModalDepth;
    }

    ~ShellModalScope() {
        if (g_shellModalDepth > 0) {
            --g_shellModalDepth;
        }

        if (CanCloseTrayHost() && g_shutdownRequested.load() &&
            m_owner && IsWindow(m_owner)) {
            (void)PostMessageW(m_owner, WM_CLOSE, 0, 0);
        }
    }

    ShellModalScope(const ShellModalScope&) = delete;
    ShellModalScope& operator=(const ShellModalScope&) = delete;

private:
    HWND m_owner;
};

static std::wstring GetParentPath(const std::wstring& path) {
    if (path.empty()) return {};

    std::wstring parent = path;
    if (!PathRemoveFileSpecW(parent.data())) {
        return {};
    }

    parent.resize(wcslen(parent.c_str()));
    return parent;
}

static void NotifyShellSourceChanged(const std::vector<RecycleDroppedItem>& items) {
    std::vector<std::wstring> notifiedParents;
    notifiedParents.reserve(items.size());

    for (const auto& item : items) {
        if (!item.parentPath.empty() &&
            std::find(notifiedParents.begin(), notifiedParents.end(),
                      item.parentPath) == notifiedParents.end()) {
            SHChangeNotify(
                SHCNE_UPDATEDIR,
                SHCNF_PATHW | SHCNF_FLUSHNOWAIT,
                item.parentPath.c_str(),
                NULL);
            notifiedParents.push_back(item.parentPath);
        }
    }
}

static bool IsUserCancellation(HRESULT hr) {
    return hr == COPYENGINE_E_USER_CANCELLED ||
           hr == HRESULT_FROM_WIN32(ERROR_CANCELLED);
}

// Passive IFileOperation result tracking; only logs.
class RecycleOperationProgressSink final : public IFileOperationProgressSink {
public:
    explicit RecycleOperationProgressSink(UINT expectedItems)
        : m_expectedItems(expectedItems) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(
        REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }

        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown)) ||
            IsEqualIID(riid, __uuidof(IFileOperationProgressSink))) {
            *ppvObject = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }

        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const LONG refCount = InterlockedDecrement(&m_refCount);
        if (refCount == 0) {
            delete this;
            return 0;
        }

        return static_cast<ULONG>(refCount);
    }

    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }

    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT hrResult) override {
        Wh_Log(
            L"D&D sink: finish hr=0x%08X expected=%u processed=%u "
            L"recycled=%u permanent=%u cancelled=%u failed=%u",
            hrResult, m_expectedItems, m_processedItems, m_recycledItems,
            m_permanentlyDeletedItems, m_cancelledItems, m_failedItems);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE PostDeleteItem(
        DWORD,
        IShellItem* psiItem,
        HRESULT hrDelete,
        IShellItem* psiNewlyCreated) override {
        ++m_processedItems;

        if (IsUserCancellation(hrDelete)) {
            ++m_cancelledItems;
            LogDeleteResult(L"D&D sink: delete cancelled by user", psiItem, hrDelete);
        } else if (FAILED(hrDelete)) {
            ++m_failedItems;
            LogDeleteResult(L"D&D sink: delete failed", psiItem, hrDelete);
        } else if (psiNewlyCreated) {
            ++m_recycledItems;
        } else {
            ++m_permanentlyDeletedItems;
            LogDeleteResult(L"D&D sink: permanent delete completed", psiItem, hrDelete);
        }

        // Observational only: an error here would cancel the remaining operations.
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }

private:
    ~RecycleOperationProgressSink() = default;

    static void LogDeleteResult(
        PCWSTR prefix, IShellItem* psiItem, HRESULT hrDelete) {
        PWSTR path = nullptr;
        HRESULT hrName = psiItem
            ? psiItem->GetDisplayName(SIGDN_FILESYSPATH, &path)
            : E_INVALIDARG;

        if (FAILED(hrName) && psiItem) {
            hrName = psiItem->GetDisplayName(
                SIGDN_DESKTOPABSOLUTEPARSING, &path);
        }

        if (SUCCEEDED(hrName) && path) {
            Wh_Log(L"%s for '%s': 0x%08X", prefix, path, hrDelete);
        } else {
            Wh_Log(L"%s: 0x%08X (item name unavailable)", prefix, hrDelete);
        }

        CoTaskMemFree(path);
    }

    LONG m_refCount = 1;
    const UINT m_expectedItems;
    UINT m_processedItems = 0;
    UINT m_recycledItems = 0;
    UINT m_permanentlyDeletedItems = 0;
    UINT m_cancelledItems = 0;
    UINT m_failedItems = 0;
};

static bool PerformRecycleWorkerJob(RecycleWorkerJob& job) {
    if (job.paths.empty()) {
        return false;
    }

    std::vector<RecycleDroppedItem> items;
    items.reserve(job.paths.size());

    for (auto& path : job.paths) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            Wh_Log(L"D&D worker: GetFileAttributes failed for '%s': %lu",
                   path.c_str(), GetLastError());
            return false;
        }

        RecycleDroppedItem item;
        item.parentPath = GetParentPath(path);
        item.isDirectory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        item.path = std::move(path);
        items.push_back(std::move(item));
    }

    std::vector<std::wstring>().swap(job.paths);

    IFileOperation* pfo = NULL;
    HRESULT hr = CoCreateInstance(
        CLSID_FileOperation, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfo));
    if (FAILED(hr)) {
        Wh_Log(L"D&D worker: CoCreateInstance(CLSID_FileOperation) failed: 0x%08X", hr);
        return false;
    }

    if (job.owner && IsWindow(job.owner)) {
        hr = pfo->SetOwnerWindow(job.owner);
        if (FAILED(hr)) {
            Wh_Log(L"D&D worker: SetOwnerWindow failed: 0x%08X", hr);
        }
    }

    hr = pfo->SetOperationFlags(
        FOFX_RECYCLEONDELETE |
        FOFX_ADDUNDORECORD |
        FOF_WANTNUKEWARNING);
    if (FAILED(hr)) {
        Wh_Log(L"D&D worker: SetOperationFlags failed: 0x%08X", hr);
        pfo->Release();
        return false;
    }

    RecycleOperationProgressSink* progressSink =
        new (std::nothrow) RecycleOperationProgressSink(
            static_cast<UINT>(items.size()));
    DWORD progressCookie = 0;
    bool progressAdvised = false;

    if (progressSink) {
        const HRESULT hrAdvise = pfo->Advise(progressSink, &progressCookie);
        if (FAILED(hrAdvise)) {
            Wh_Log(L"D&D sink: Advise failed: 0x%08X", hrAdvise);
        } else {
            progressAdvised = true;
        }
    }

    bool allQueued = true;
    for (const auto& item : items) {
        IShellItem* psi = NULL;
        hr = SHCreateItemFromParsingName(
            item.path.c_str(), NULL, IID_PPV_ARGS(&psi));
        if (FAILED(hr)) {
            Wh_Log(L"D&D worker: SHCreateItemFromParsingName failed for '%s': 0x%08X",
                   item.path.c_str(), hr);
            allQueued = false;
            break;
        }

        hr = pfo->DeleteItem(psi, NULL);
        psi->Release();
        if (FAILED(hr)) {
            Wh_Log(L"D&D worker: DeleteItem failed for '%s': 0x%08X",
                   item.path.c_str(), hr);
            allQueued = false;
            break;
        }
    }

    bool completed = false;
    if (allQueued) {
        hr = pfo->PerformOperations();

        BOOL aborted = FALSE;
        const HRESULT hrAborted = pfo->GetAnyOperationsAborted(&aborted);

        if (IsUserCancellation(hr)) {
            Wh_Log(L"D&D worker: operation cancelled by user: 0x%08X", hr);
        } else if (FAILED(hr)) {
            Wh_Log(L"D&D worker: PerformOperations failed: 0x%08X", hr);
        } else if (FAILED(hrAborted)) {
            // Keep success conservative when Shell cannot report abort state.
        } else if (aborted) {
            Wh_Log(L"D&D worker: one or more file operations were aborted");
        } else {
            completed = true;
            NotifyShellSourceChanged(items);
        }
    }

    if (progressAdvised) {
        (void)pfo->Unadvise(progressCookie);
    }

    if (progressSink) {
        progressSink->Release();
    }

    pfo->Release();
    return completed;
}

static DWORD WINAPI RecycleWorkerProc(LPVOID) {
    if (g_shutdownRequested.load() || g_recycleWorkerStop.load()) {
        return 0;
    }

    ThreadDpiAwarenessGuard dpiAwareness;

    OleInitGuard oleInit;
    if (!oleInit) {
        Wh_Log(L"D&D worker: OleInitialize failed: 0x%08X", oleInit.GetResult());
        return 0;
    }

    for (;;) {
        // STA worker: keep dispatching messages while waiting for work.
        const DWORD waitResult = MsgWaitForMultipleObjectsEx(
            1, &g_hRecycleWorkerEvent, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        if (waitResult == WAIT_OBJECT_0 + 1) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            continue;
        }

        if (waitResult != WAIT_OBJECT_0) {
            Wh_Log(L"D&D worker: wait failed or unexpected result: %lu", waitResult);
            break;
        }

        std::unique_ptr<RecycleWorkerJob> job(TakePendingRecycleWorkerJob());
        if (job) {
            (void)PerformRecycleWorkerJob(*job);
            g_recycleWorkerBusy.store(false);

            HWND hWnd = GetSafeHwnd();
            if (hWnd && IsWindow(hWnd)) {
                (void)PostMessageW(hWnd, WM_USER_RECYCLE_WORK_COMPLETE, 0, 0);
            }
        }

        if (g_recycleWorkerStop.load()) {
            break;
        }
    }

    delete TakePendingRecycleWorkerJob();
    g_recycleWorkerBusy.store(false);
    return 0;
}

static bool InitializeRecycleWorker() {
    if (g_shutdownRequested.load()) {
        return false;
    }

    if (g_hRecycleWorkerThread && g_hRecycleWorkerEvent) {
        if (WaitForSingleObject(g_hRecycleWorkerThread, 0) == WAIT_TIMEOUT) {
            return true;
        }
        CloseHandle(g_hRecycleWorkerThread);
        g_hRecycleWorkerThread = NULL;
        CloseHandle(g_hRecycleWorkerEvent);
        g_hRecycleWorkerEvent = NULL;
    } else {
        if (g_hRecycleWorkerThread) {
            CloseHandle(g_hRecycleWorkerThread);
            g_hRecycleWorkerThread = NULL;
        }
        if (g_hRecycleWorkerEvent) {
            CloseHandle(g_hRecycleWorkerEvent);
            g_hRecycleWorkerEvent = NULL;
        }
    }

    g_recycleWorkerStop.store(false);
    g_recycleWorkerBusy.store(false);
    delete TakePendingRecycleWorkerJob();

    g_hRecycleWorkerEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_hRecycleWorkerEvent) {
        Wh_Log(L"D&D worker: CreateEvent failed: %lu", GetLastError());
        return false;
    }

    g_hRecycleWorkerThread = CreateThread(
        NULL, 0, RecycleWorkerProc, NULL, 0, NULL);
    if (!g_hRecycleWorkerThread) {
        Wh_Log(L"D&D worker: CreateThread failed: %lu", GetLastError());
        CloseHandle(g_hRecycleWorkerEvent);
        g_hRecycleWorkerEvent = NULL;
        return false;
    }

    if (g_shutdownRequested.load()) {
        g_recycleWorkerStop.store(true);
        (void)SetEvent(g_hRecycleWorkerEvent);
        return false;
    }

    return true;
}

static void RequestRecycleWorkerStop() {
    g_recycleWorkerStop.store(true);
    if (g_hRecycleWorkerEvent) {
        (void)SetEvent(g_hRecycleWorkerEvent);
    }
}

static void ShutdownRecycleWorkerOnTrayThread() {
    RequestRecycleWorkerStop();

    if (g_hRecycleWorkerThread) {
        const DWORD waitResult = WaitForSingleObject(
            g_hRecycleWorkerThread, RECYCLE_WORKER_SHUTDOWN_TIMEOUT_MS);
        if (waitResult != WAIT_OBJECT_0) {
            Wh_Log(L"Shutdown: recycle worker did not exit cleanly (%lu); process exit will complete teardown",
                   waitResult);
            return;
        }

        CloseHandle(g_hRecycleWorkerThread);
        g_hRecycleWorkerThread = NULL;
    }

    if (g_hRecycleWorkerEvent) {
        CloseHandle(g_hRecycleWorkerEvent);
        g_hRecycleWorkerEvent = NULL;
    }

    delete TakePendingRecycleWorkerJob();
    g_recycleWorkerBusy.store(false);
}

static bool QueueRecycleWorkerJob(HWND owner, std::vector<std::wstring> paths) {
    if (paths.empty() || g_shutdownRequested.load()) {
        return false;
    }

    if (!InitializeRecycleWorker()) {
        return false;
    }

    if (g_shutdownRequested.load()) {
        RequestRecycleWorkerStop();
        return false;
    }

    if (WaitForSingleObject(g_hRecycleWorkerThread, 0) != WAIT_TIMEOUT) {
        Wh_Log(L"D&D worker: thread is not running");
        return false;
    }

    if (g_recycleWorkerBusy.exchange(true)) {
        Wh_Log(L"D&D: recycle worker is busy; rejecting concurrent drop");
        return false;
    }

    auto job = std::make_unique<RecycleWorkerJob>();
    job->owner = owner;
    job->paths = std::move(paths);

    RecycleWorkerJob* raw = job.release();
    PVOID previous = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(&g_pendingRecycleWorkerJob),
        raw,
        nullptr);
    if (previous != nullptr) {
        std::unique_ptr<RecycleWorkerJob> rejectedJob(raw);
        g_recycleWorkerBusy.store(false);
        return false;
    }

    if (g_shutdownRequested.load()) {
        std::unique_ptr<RecycleWorkerJob> cancelledJob(TakePendingRecycleWorkerJob());
        g_recycleWorkerBusy.store(false);
        RequestRecycleWorkerStop();
        return false;
    }

    if (!SetEvent(g_hRecycleWorkerEvent)) {
        std::unique_ptr<RecycleWorkerJob> failedJob(TakePendingRecycleWorkerJob());
        g_recycleWorkerBusy.store(false);
        Wh_Log(L"D&D worker: SetEvent failed: %lu", GetLastError());
        return false;
    }

    return true;
}

// Never queue physical $Recycle.Bin paths for another delete operation.
static bool IsPathInsideRecycleBinRoot(const std::wstring& path) {
    const PCWSTR subPath = PathSkipRootW(path.c_str());
    if (!subPath || !*subPath) {
        return false;
    }

    const std::wstring_view subPathView(subPath);
    const size_t separator = subPathView.find_first_of(L"\\/");
    const std::wstring_view firstComponent =
        subPathView.substr(0, separator);

    constexpr wchar_t kRecycleBinComponent[] = L"$Recycle.Bin";
    constexpr size_t kRecycleBinComponentLength =
        ARRAYSIZE(kRecycleBinComponent) - 1;

    return firstComponent.size() == kRecycleBinComponentLength &&
           CompareStringOrdinal(
               firstComponent.data(),
               static_cast<int>(firstComponent.size()),
               kRecycleBinComponent,
               static_cast<int>(kRecycleBinComponentLength),
               TRUE) == CSTR_EQUAL;
}

static bool ExtractDroppedPaths(HDROP hDrop, std::vector<std::wstring>& paths) {
    paths.clear();

    const UINT fileCount = DragQueryFileW(hDrop, 0xFFFFFFFF, NULL, 0);
    if (fileCount == 0) {
        return false;
    }

    paths.reserve(fileCount);
    for (UINT i = 0; i < fileCount; ++i) {
        const UINT cchNeeded = DragQueryFileW(hDrop, i, NULL, 0);
        if (cchNeeded == 0) {
            return false;
        }

        std::wstring path(cchNeeded + 1, L'\0');
        const UINT cchCopied = DragQueryFileW(
            hDrop, i, path.data(), static_cast<UINT>(path.size()));
        if (cchCopied == 0) {
            return false;
        }

        path.resize(cchCopied);
        if (IsPathInsideRecycleBinRoot(path)) {
            Wh_Log(L"D&D: rejected item already inside Recycle Bin: '%s'",
                   path.c_str());
            return false;
        }

        paths.push_back(std::move(path));
    }

    return true;
}

// OLE drop target
class RecycleBinDropTarget : public IDropTarget {
private:
    LONG m_cRef;
    HWND m_hMainWnd;
    bool m_hasValidFormat = false;

    static bool ReportPerformedDropEffect(IDataObject* dataObject, DWORD effect) {
        if (!dataObject) return false;

        const CLIPFORMAT format = static_cast<CLIPFORMAT>(
            RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT));
        if (!format) return false;

        HGLOBAL hGlobal = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
        if (!hGlobal) return false;

        DWORD* value = static_cast<DWORD*>(GlobalLock(hGlobal));
        if (!value) {
            GlobalFree(hGlobal);
            return false;
        }
        *value = effect;
        GlobalUnlock(hGlobal);

        FORMATETC formatEtc = {
            format, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL
        };
        STGMEDIUM medium = {};
        medium.tymed = TYMED_HGLOBAL;
        medium.hGlobal = hGlobal;

        const HRESULT hr = dataObject->SetData(&formatEtc, &medium, TRUE);
        if (FAILED(hr)) {
            ReleaseStgMedium(&medium);
            return false;
        }

        return true;
    }

public:
    RecycleBinDropTarget(HWND hMainWnd) : m_cRef(1), m_hMainWnd(hMainWnd) {}

    virtual ~RecycleBinDropTarget() = default;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;

        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDropTarget)) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return InterlockedIncrement(&m_cRef);
    }

    STDMETHODIMP_(ULONG) Release() override {
        LONG cRef = InterlockedDecrement(&m_cRef);
        if (cRef == 0) delete this;
        return cRef;
    }

    STDMETHODIMP DragEnter(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_POINTER;
        if (!pDataObj) {
            *pdwEffect = DROPEFFECT_NONE;
            g_oleDragActive.store(false);
            return E_POINTER;
        }

        FORMATETC fmt = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        const bool hasDropData = (pDataObj->QueryGetData(&fmt) == S_OK);
        m_hasValidFormat = hasDropData && !g_recycleWorkerBusy.load();

        (void)g_oleDragGeneration.fetch_add(1);
        g_dragGestureSawOle = true;
        g_trayState.oleReleaseDeadline = 0;
        g_oleDragActive.store(m_hasValidFormat);
        if (m_hasValidFormat) {
            g_dropOverlayArmed.store(true);
        }

        if (m_hasValidFormat && (*pdwEffect & DROPEFFECT_MOVE)) {
            *pdwEffect = DROPEFFECT_MOVE;
        } else {
            *pdwEffect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

    STDMETHODIMP DragOver(DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_POINTER;

        if (m_hasValidFormat && (*pdwEffect & DROPEFFECT_MOVE)) {
            *pdwEffect = DROPEFFECT_MOVE;
        } else {
            *pdwEffect = DROPEFFECT_NONE;
        }
        return S_OK;
    }

    STDMETHODIMP DragLeave() override {
        m_hasValidFormat = false;
        g_oleDragActive.store(false);

        // Keep the target armed so OLE can DragEnter again on re-entry.
        (void)SetCursor(LoadCursor(NULL, IDC_ARROW));
        return S_OK;
    }

    STDMETHODIMP Drop(IDataObject* pDataObj, DWORD grfKeyState, POINTL pt, DWORD* pdwEffect) override {
        if (!pdwEffect) return E_POINTER;
        if (!pDataObj) {
            *pdwEffect = DROPEFFECT_NONE;
            m_hasValidFormat = false;
            const ULONGLONG generation = g_oleDragGeneration.load();
            g_oleDragActive.store(false);
            if (HWND hWnd = GetSafeHwnd()) {
                (void)PostMessageW(hWnd, WM_USER_END_OLE_DRAG, static_cast<WPARAM>(generation), 0);
            }
            return E_POINTER;
        }

        // Revalidate the live tray slot at the exact Drop point.
        RECT currentIconRect = {};
        const POINT dropPoint = { pt.x, pt.y };
        const bool currentTargetValid =
            QueryTrayIconRect(m_hMainWnd, currentIconRect, true) &&
            PtInRect(&currentIconRect, dropPoint) != FALSE;

        if (!currentTargetValid) {
            *pdwEffect = DROPEFFECT_NONE;
            Wh_Log(L"D&D: Drop rejected because tray icon moved or is unavailable");
        } else {
            FORMATETC fmt = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
            STGMEDIUM medium = { 0 };

            HRESULT hr = pDataObj->GetData(&fmt, &medium);
            if (SUCCEEDED(hr)) {
                HDROP hDrop = static_cast<HDROP>(GlobalLock(medium.hGlobal));
                if (hDrop) {
                    std::vector<std::wstring> paths;
                    const bool extracted = ExtractDroppedPaths(hDrop, paths);
                    (void)GlobalUnlock(medium.hGlobal);

                    const bool queued = extracted &&
                        QueueRecycleWorkerJob(m_hMainWnd, std::move(paths));
                    if (queued) {
                        // We own the operation now. Report NONE so the source
                        // doesn't delete the items itself.
                        (void)ReportPerformedDropEffect(pDataObj, DROPEFFECT_NONE);
                        *pdwEffect = DROPEFFECT_NONE;
                    } else {
                        *pdwEffect = DROPEFFECT_NONE;
                        Wh_Log(L"D&D: Drop rejected (CF_HDROP)");
                    }
                } else {
                    *pdwEffect = DROPEFFECT_NONE;
                }
                ReleaseStgMedium(&medium);
            } else {
                *pdwEffect = DROPEFFECT_NONE;
                Wh_Log(L"D&D: IDataObject::GetData(CF_HDROP) failed: 0x%08X", hr);
            }
        }

        m_hasValidFormat = false;
        const ULONGLONG generation = g_oleDragGeneration.load();
        g_oleDragActive.store(false);

        if (HWND hWnd = GetSafeHwnd()) {
            (void)PostMessageW(hWnd, WM_USER_END_OLE_DRAG, static_cast<WPARAM>(generation), 0);
        }

        (void)SetCursor(LoadCursor(NULL, IDC_ARROW));
        return S_OK;
    }
};

// GDI+
static bool EnsureGdiplusInitialized() {
    if (g_gdiplusInitialized) return true;

    Gdiplus::GdiplusStartupInput startupInput;
    const Gdiplus::Status status = GdiplusStartup(&g_gdiplusToken, &startupInput, NULL);
    g_gdiplusInitialized = (status == Gdiplus::Ok);
    if (!g_gdiplusInitialized) {
        Wh_Log(L"GDI+: startup failed with status %d", status);
    }
    return g_gdiplusInitialized;
}

static void ShutdownGdiplusIfInitialized() {
    if (!g_gdiplusInitialized) return;

    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    g_gdiplusToken = 0;
    g_gdiplusInitialized = false;
}

// Transparent DPI and drag-and-drop overlay
LRESULT CALLBACK OverlayWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_NCHITTEST:
        return HTCLIENT;

    case WM_DPICHANGED: {
        const RECT* suggestedRect = reinterpret_cast<const RECT*>(lParam);
        if (suggestedRect) {
            (void)SetWindowPos(
                hWnd, NULL,
                suggestedRect->left, suggestedRect->top,
                suggestedRect->right - suggestedRect->left,
                suggestedRect->bottom - suggestedRect->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }

        HWND hMainWnd = GetSafeHwnd();
        if (hMainWnd) {
            (void)PostMessageW(hMainWnd, WM_USER_TRAY_DPI_CHANGED, 0, 0);
        }
        return 0;
    }
    }
    return DefWindowProcW(hWnd, message, wParam, lParam);
}

static void HideDropOverlay() {
    if (g_hOverlayWnd && IsWindowVisible(g_hOverlayWnd)) {
        (void)ShowWindow(g_hOverlayWnd, SW_HIDE);
    }
}

static bool PositionDropOverlay(const RECT& rect, bool show) {
    if (!g_hOverlayWnd) return false;

    UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    HWND insertAfter = HWND_TOPMOST;
    if (show) {
        flags |= SWP_SHOWWINDOW;
    } else {
        flags |= SWP_NOZORDER;
        insertAfter = NULL;
    }

    return SetWindowPos(
        g_hOverlayWnd, insertAfter, rect.left, rect.top,
        rect.right - rect.left, rect.bottom - rect.top, flags) != FALSE;
}

// Keep the notification-icon owner on the same physical DPI as the tray.
static bool ProbeTrayHostDpiAtRect(HWND hWnd, const RECT& rect) {
    if (!hWnd) return false;

    const bool wasVisible = IsWindowVisible(hWnd) != FALSE;

    g_hostDpiProbeActive = true;
    const BOOL positioned = SetWindowPos(
        hWnd, NULL, rect.left, rect.top, 1, 1,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
    g_hostDpiProbeActive = false;

    if (!wasVisible) {
        (void)ShowWindow(hWnd, SW_HIDE);
    }

    return positioned != FALSE;
}

void UpdateOverlayState() {
    if (!g_iconVisible || !g_hOverlayWnd) {
        g_dropOverlayArmed.store(false);
        HideDropOverlay();
        return;
    }

    // Only real drag polling may show the overlay.
    if (!IsWindowVisible(g_hOverlayWnd)) {
        return;
    }

    RECT iconRect = {};
    if (!QueryTrayIconRect(g_hWnd, iconRect, false)) {
        HideDropOverlay();
        return;
    }

    (void)PositionDropOverlay(iconRect, true);
}

static HWND GetSafeHwnd() {
    return (HWND)InterlockedCompareExchangePointer((PVOID volatile*)&g_hWnd, NULL, NULL);
}

static bool GetShellStringIndirect(PCWSTR dllName, UINT resourceId, WCHAR* buffer, size_t maxCount) {
    WCHAR source[128];
    StringCchPrintfW(source, ARRAYSIZE(source), L"@%s,-%u", dllName, resourceId);
    return SUCCEEDED(SHLoadIndirectString(source, buffer, static_cast<UINT>(maxCount), NULL)) &&
           buffer[0] != L'\0';
}

static void GetShell32String(UINT resourceId, WCHAR* buffer,
                             size_t maxCount, PCWSTR fallback) {
    if (!GetShellStringIndirect(L"shell32.dll", resourceId, buffer, maxCount)) {
        StringCchCopyW(buffer, maxCount, fallback);
    }
}

struct RecycleBinTooltipLabels {
    WCHAR name[64] = L"";
    WCHAR empty[64] = L"";
};

static const RecycleBinTooltipLabels& GetRecycleBinTooltipLabels() {
    static RecycleBinTooltipLabels labels;
    static bool initialized = false;
    if (initialized) return labels;
    initialized = true;

    GetShell32String(8964, labels.name, ARRAYSIZE(labels.name), L"Recycle Bin");
    GetShell32String(30389, labels.empty, ARRAYSIZE(labels.empty), L"Recycle Bin (empty)");
    return labels;
}

static UINT GetSystemFallbackDpi() {
    UINT dpi = GetDpiForSystem();

    if (dpi == 0) {
        ScreenDC screenDC;
        if (screenDC) {
            dpi = GetDeviceCaps(screenDC.get(), LOGPIXELSX);
        }
    }

    return dpi ? dpi : 96;
}

static UINT GetDpiForReferenceWindow(HWND hWnd) {
    if (hWnd) {
        const UINT dpi = GetDpiForWindow(hWnd);
        if (dpi) {
            return dpi;
        }
    }

    return GetSystemFallbackDpi();
}

// Read the effective DPI from the real window currently under the tray rectangle.
static UINT GetDpiForTrayRect(const RECT& rect) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return GetDpiForReferenceWindow(g_hOverlayWnd);
    }

    const POINT center = {
        rect.left + (rect.right - rect.left) / 2,
        rect.top + (rect.bottom - rect.top) / 2,
    };

    HWND pointWnd = WindowFromPoint(center);
    if (pointWnd) {
        UINT dpi = GetDpiForWindow(pointWnd);
        if (dpi) {
            return dpi;
        }

        HWND rootWnd = GetAncestor(pointWnd, GA_ROOT);
        if (rootWnd && rootWnd != pointWnd) {
            dpi = GetDpiForWindow(rootWnd);
            if (dpi) {
                return dpi;
            }
        }
    }

    return GetDpiForReferenceWindow(g_hOverlayWnd);
}

static int GetSmallIconMetricForDpi(UINT dpi) {
    const int size = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    return size > 0 ? size : MulDiv(16, static_cast<int>(dpi), 96);
}

int GetTrayRenderSize(HWND hWnd) {
    if (g_trayGeometryCache.renderSizeValid) {
        return g_trayGeometryCache.renderSize;
    }

    HWND dpiReferenceWnd = g_hOverlayWnd ? g_hOverlayWnd : hWnd;
    const UINT dpi = GetDpiForReferenceWindow(dpiReferenceWnd);

    g_trayGeometryCache.renderSize = GetSmallIconMetricForDpi(dpi);
    g_trayGeometryCache.renderSizeValid = true;
    return g_trayGeometryCache.renderSize;
}

// Font glyph check (empty-bin icon)
static bool FontHasGlyph(PCWSTR fontName, PCWSTR glyph, int weight) {
    ScreenDC screenDC;
    if (!screenDC) return false;

    LOGFONTW lf = {};
    lf.lfHeight = -16;
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    StringCchCopyW(lf.lfFaceName, ARRAYSIZE(lf.lfFaceName), fontName);

    UniqueFont hFont(CreateFontIndirectW(&lf));
    if (!hFont) return false;

    SelectObjectScope fontSelect(screenDC.get(), hFont.get());

    WCHAR resolvedFace[LF_FACESIZE] = {};
    if (GetTextFaceW(screenDC.get(), ARRAYSIZE(resolvedFace), resolvedFace) <= 0 ||
        _wcsicmp(resolvedFace, fontName) != 0) {
        return false;
    }

    const int length = static_cast<int>(wcslen(glyph));
    std::vector<WORD> indices(length);
    const DWORD result = GetGlyphIndicesW(
        screenDC.get(), glyph, length,
        indices.data(), GGI_MARK_NONEXISTING_GLYPHS);

    if (result == GDI_ERROR) return false;

    return std::all_of(indices.begin(), indices.end(), [](WORD index) {
        return index != 0xFFFF;
    });
}

static BYTE GetThemeIconIntensity(bool isDarkTheme) {
    return isDarkTheme ? 240 : 30;
}

static HICON CreateIconFromAlphaMask(
    int iconSize, const std::vector<BYTE>& alphaMask, BYTE target) {
    if (iconSize <= 0 ||
        alphaMask.size() != static_cast<size_t>(iconSize) * iconSize) {
        return NULL;
    }

    ScreenDC screenDC;
    if (!screenDC) return NULL;

    UniqueMemDC hdcMem(CreateCompatibleDC(screenDC.get()));
    if (!hdcMem) return NULL;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = iconSize;
    bmi.bmiHeader.biHeight = -iconSize;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    DWORD* bits = NULL;
    UniqueBitmap colorBitmap(CreateDIBSection(
        hdcMem.get(), &bmi, DIB_RGB_COLORS,
        reinterpret_cast<void**>(&bits), NULL, 0));
    if (!colorBitmap || !bits) return NULL;

    for (size_t i = 0; i < alphaMask.size(); ++i) {
        const BYTE alpha = alphaMask[i];
        if (alpha == 0) {
            bits[i] = 0;
            continue;
        }

        const BYTE value =
            static_cast<BYTE>((static_cast<UINT>(target) * alpha) / 255);
        bits[i] =
            (static_cast<DWORD>(alpha) << 24) |
            (static_cast<DWORD>(value) << 16) |
            (static_cast<DWORD>(value) << 8) |
            value;
    }

    const size_t maskStrideBytes =
        ((static_cast<size_t>(iconSize) + 15) / 16) * 2;
    std::vector<BYTE> maskBits(maskStrideBytes * iconSize, 0);

    UniqueBitmap maskBitmap(
        CreateBitmap(iconSize, iconSize, 1, 1, maskBits.data()));
    if (!maskBitmap) return NULL;

    ICONINFO iconInfo = {
        TRUE, 0, 0, maskBitmap.get(), colorBitmap.get()
    };
    return CreateIconIndirect(&iconInfo);
}

// Largest GDI font height whose rasterized ink still fits the icon.
static int GetFontHeightToFit(HDC screenDC, int iconSize) {
    if (!screenDC || iconSize <= 1) {
        return iconSize;
    }

    const int padding = iconSize * 2;
    const int probeSize = iconSize + padding * 2;

    UniqueMemDC probeDC(CreateCompatibleDC(screenDC));
    if (!probeDC) {
        return iconSize;
    }

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = probeSize;
    bmi.bmiHeader.biHeight = -probeSize;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    DWORD* probeBits = NULL;
    UniqueBitmap probeBitmap(CreateDIBSection(
        probeDC.get(), &bmi, DIB_RGB_COLORS,
        reinterpret_cast<void**>(&probeBits), NULL, 0));
    if (!probeBitmap || !probeBits) {
        return iconSize;
    }

    SelectObjectScope bitmapSelect(probeDC.get(), probeBitmap.get());
    SetBkMode(probeDC.get(), TRANSPARENT);
    SetTextColor(probeDC.get(), RGB(255, 255, 255));

    const RECT targetRect = {
        padding, padding, padding + iconSize, padding + iconSize
    };

    for (int fontHeight = iconSize; fontHeight >= 1; --fontHeight) {
        ZeroMemory(
            probeBits,
            static_cast<size_t>(probeSize) * probeSize * sizeof(DWORD));

        LOGFONTW lf = {};
        lf.lfHeight = -fontHeight;
        lf.lfWeight = kEmptyFontWeight;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfQuality = ANTIALIASED_QUALITY;
        StringCchCopyW(lf.lfFaceName, ARRAYSIZE(lf.lfFaceName), kEmptyFontName);

        UniqueFont font(CreateFontIndirectW(&lf));
        if (!font) {
            return iconSize;
        }

        {
            SelectObjectScope fontSelect(probeDC.get(), font.get());
            RECT drawRect = targetRect;
            DrawTextW(
                probeDC.get(), kEmptyGlyph, -1, &drawRect,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
            GdiFlush();
        }

        bool inkOutsideTarget = false;
        for (int y = 0; y < probeSize && !inkOutsideTarget; ++y) {
            const bool outsideY = y < targetRect.top || y >= targetRect.bottom;
            for (int x = 0; x < probeSize; ++x) {
                if ((probeBits[static_cast<size_t>(y) * probeSize + x] &
                     0x00FFFFFF) == 0) {
                    continue;
                }

                if (outsideY || x < targetRect.left || x >= targetRect.right) {
                    inkOutsideTarget = true;
                    break;
                }
            }
        }

        if (!inkOutsideTarget) {
            return fontHeight;
        }
    }

    return 1;
}

// Empty-bin icon: Segoe Fluent Icons U+E107. Returns NULL if the font/glyph
// is unavailable so the caller falls back to the system icon.
HICON CreateEmptyFontIcon(int iconSize, bool isDarkTheme) {
    static const bool glyphAvailable =
        FontHasGlyph(kEmptyFontName, kEmptyGlyph, kEmptyFontWeight);
    if (!glyphAvailable) return NULL;

    const int cx = iconSize;
    const int cy = cx;

    ScreenDC screenDC;
    if (!screenDC) return NULL;

    UniqueMemDC hdcMem(CreateCompatibleDC(screenDC.get()));
    if (!hdcMem) return NULL;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = cx;
    bmi.bmiHeader.biHeight = -cy;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    DWORD* pBits = NULL;
    UniqueBitmap hbmColor(CreateDIBSection(hdcMem.get(), &bmi, DIB_RGB_COLORS, (void**)&pBits, NULL, 0));
    if (!hbmColor) return NULL;

    SelectObjectScope bmpSelect(hdcMem.get(), hbmColor.get());
    ZeroMemory(pBits, cx * cy * sizeof(DWORD));

    const int fontHeight = GetFontHeightToFit(screenDC.get(), cy);

    LOGFONTW lf = {};
    lf.lfHeight = -fontHeight;
    lf.lfWeight = kEmptyFontWeight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = ANTIALIASED_QUALITY;
    StringCchCopyW(lf.lfFaceName, LF_FACESIZE, kEmptyFontName);

    UniqueFont hFont(CreateFontIndirectW(&lf));
    if (!hFont) return NULL;

    SelectObjectScope fontSelect(hdcMem.get(), hFont.get());

    SetBkMode(hdcMem.get(), TRANSPARENT);
    SetTextColor(hdcMem.get(), RGB(255, 255, 255));

    RECT rc = {0, 0, cx, cy};
    DrawTextW(hdcMem.get(), kEmptyGlyph, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    GdiFlush();

    std::vector<BYTE> alphaMask(static_cast<size_t>(cx) * cy);
    for (int i = 0; i < cx * cy; ++i) {
        const DWORD pixel = pBits[i];
        alphaMask[i] = static_cast<BYTE>(
            (((pixel >> 16) & 0xFF) +
             ((pixel >> 8) & 0xFF) +
             (pixel & 0xFF)) / 3);
    }

    return CreateIconFromAlphaMask(
        cx, alphaMask, GetThemeIconIntensity(isDarkTheme));
}

// Full-bin icon: vector style 2 (Fluent-like trapezoid, filled body)
static void AddRoundedRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180, 90);
    path.AddArc(x + w - d, y, d, d, 270, 90);
    path.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    path.AddArc(x, y + h - d, d, d, 90, 90);
    path.CloseFigure();
}

static void BuildHandlePath_Style2(Gdiplus::GraphicsPath& path, float s) {
    path.Reset();
    path.AddArc(5.62f * s, 1.10f * s, 4.76f * s, 4.06f * s, 180.0f, 180.0f);
}

static void BuildLidPath_Style2(Gdiplus::GraphicsPath& path, float s) {
    path.Reset();
    AddRoundedRect(path, 1.85f * s, 3.05f * s, 12.30f * s, 1.55f * s, 0.68f * s);
}

static void BuildBodyFill_Style2(Gdiplus::GraphicsPath& path, float s) {
    const float xTopL = 3.50f * s;
    const float xTopR = 12.50f * s;
    const float xBotL = 4.20f * s;
    const float xBotR = 11.80f * s;
    const float yTop = 4.45f * s;
    const float yBot = 14.45f * s;
    const float r = 0.85f * s;

    path.Reset();
    path.AddLine(xTopL, yTop, xTopR, yTop);
    path.AddLine(xTopR, yTop, xBotR, yBot - r);
    path.AddBezier(
        xBotR, yBot - r,
        xBotR, yBot - 0.28f * s,
        xBotR - 0.28f * s, yBot,
        xBotR - r, yBot);
    path.AddLine(xBotR - r, yBot, xBotL + r, yBot);
    path.AddBezier(
        xBotL + r, yBot,
        xBotL + 0.28f * s, yBot,
        xBotL, yBot - 0.28f * s,
        xBotL, yBot - r);
    path.AddLine(xBotL, yBot - r, xTopL, yTop);
    path.CloseFigure();
}

HICON CreateFullVectorIcon(int iconSize, bool isDarkTheme) {
    if (!EnsureGdiplusInitialized()) return NULL;

    const int cx = iconSize;
    const int cy = cx;

    const int bigW = cx * VECTOR_SUPERSAMPLE;
    const int bigH = cy * VECTOR_SUPERSAMPLE;
    const float s = static_cast<float>(bigW) / 16.0f;

    Gdiplus::Bitmap bigBmp(bigW, bigH, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&bigBmp);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);

        const Gdiplus::Color color = isDarkTheme
            ? Gdiplus::Color(255, 255, 255, 255)
            : Gdiplus::Color(255, 30, 30, 30);
        const Gdiplus::SolidBrush brush(color);

        Gdiplus::Pen pen(color, 1.35f * s);
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);

        // Filled body, stroked so its footprint matches the outline silhouette.
        Gdiplus::GraphicsPath bodyFill;
        BuildBodyFill_Style2(bodyFill, s);
        g.FillPath(&brush, &bodyFill);
        g.DrawPath(&pen, &bodyFill);

        Gdiplus::GraphicsPath handlePath;
        BuildHandlePath_Style2(handlePath, s);
        g.DrawPath(&pen, &handlePath);

        Gdiplus::GraphicsPath lidPath;
        BuildLidPath_Style2(lidPath, s);
        g.FillPath(&brush, &lidPath);
    }

    Gdiplus::Bitmap finalBmp(cx, cy, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&finalBmp);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);

        g.DrawImage(&bigBmp, 0, 0, cx, cy);
    }

    HICON hIcon = NULL;
    finalBmp.GetHICON(&hIcon);
    return hIcon;
}

// System icon (fallback)
static HICON LoadShellStockIcon(SHSTOCKICONID iconId, int iconSize) {
    if (iconSize > 0) {
        SHSTOCKICONINFO location = { sizeof(location) };
        if (SUCCEEDED(SHGetStockIconInfo(iconId, SHGSI_ICONLOCATION, &location))) {
            HICON hIcon = NULL;
            if (SUCCEEDED(SHDefExtractIconW(
                    location.szPath,
                    location.iIcon,
                    0,
                    &hIcon,
                    NULL,
                    MAKELONG(iconSize, iconSize))) &&
                hIcon) {
                return hIcon;
            }
        }
    }

    SHSTOCKICONINFO info = { sizeof(info) };
    return SUCCEEDED(
               SHGetStockIconInfo(iconId, SHGSI_ICON | SHGSI_SMALLICON, &info))
        ? info.hIcon
        : NULL;
}

HICON GetSystemRecycleBinIcon(bool isEmpty, int iconSize) {
    return LoadShellStockIcon(
        isEmpty ? SIID_RECYCLER : SIID_RECYCLERFULL, iconSize);
}

IconCacheKey BuildIconCacheKey(bool isEmpty, bool isDark, int iconSize) {
    IconCacheKey key;
    key.empty = isEmpty;
    key.dark = isDark;
    key.iconSize = iconSize;
    return key;
}

HICON LoadDesiredIcon(const IconCacheKey& key) {
    return key.empty
        ? CreateEmptyFontIcon(key.iconSize, key.dark)
        : CreateFullVectorIcon(key.iconSize, key.dark);
}

// Shell actions and Recycle Bin commands
bool SafeShellExecute(HWND hWnd, PCWSTR verb, PCWSTR file, PCWSTR params = NULL, INT nShowCmd = SW_SHOWNORMAL) {
    ShellModalScope modalScope(hWnd);
    HINSTANCE hInst = ShellExecuteW(hWnd, verb, file, params, NULL, nShowCmd);
    const INT_PTR result = reinterpret_cast<INT_PTR>(hInst);

    if (result <= 32) {
        Wh_Log(L"ShellExecuteW failed (%d) for target: %s", static_cast<int>(result), file ? file : L"");
        return false;
    }
    return true;
}

static bool QueryRecycleBinInfo(SHQUERYRBINFO& info) {
    info = {};
    info.cbSize = sizeof(info);

    const HRESULT hr = SHQueryRecycleBinW(NULL, &info);
    if (FAILED(hr)) {
        Wh_Log(L"SHQueryRecycleBinW failed: 0x%08X", hr);
        return false;
    }
    return true;
}

void EmptyRecycleBinAction(HWND hWnd) {
    SHQUERYRBINFO info;
    if (!QueryRecycleBinInfo(info) || info.i64NumItems == 0) {
        return;
    }

    const DWORD flags = kConfirmEmpty ? 0 : SHERB_NOCONFIRMATION;
    ShellModalScope modalScope(hWnd);
    const HRESULT hr = SHEmptyRecycleBinW(hWnd, NULL, flags);
    if (FAILED(hr) && hr != E_ABORT && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        Wh_Log(L"SHEmptyRecycleBinW failed: 0x%08X", hr);
    }
}

void OpenPropertiesAction(HWND hWnd) {
    SafeShellExecute(hWnd, L"properties", L"shell:RecycleBinFolder");
}

// Low-level mouse hook (drag gesture detection)
LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        const MSLLHOOKSTRUCT* pMouse =
            reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        if (!pMouse || (pMouse->flags & LLMHF_LOWER_IL_INJECTED)) {
            return CallNextHookEx(NULL, nCode, wParam, lParam);
        }

        HWND hWnd = GetSafeHwnd();
        if (hWnd) {
            if (wParam == WM_LBUTTONDOWN) {
                (void)PostMessageW(
                    hWnd,
                    WM_USER_START_DRAG_POLL,
                    static_cast<WPARAM>(
                        static_cast<LONG_PTR>(pMouse->pt.x)),
                    static_cast<LPARAM>(pMouse->pt.y));
            } else if (wParam == WM_LBUTTONUP) {
                (void)PostMessageW(hWnd, WM_USER_STOP_DRAG_POLL, 0, 0);
            }
        }
    }

    return CallNextHookEx(NULL, nCode, wParam, lParam);
}

// The hook thread only services its message pump, so blocking Shell/render
// work on the tray thread can't trigger LowLevelHooksTimeout.
static DWORD WINAPI MouseHookThreadProc(LPVOID parameter) {
    HANDLE readyEvent = parameter;

    ThreadDpiAwarenessGuard dpiAwareness;

    HHOOK hook = SetWindowsHookExW(
        WH_MOUSE_LL,
        LowLevelMouseProc,
        g_hThisModule,
        0);
    g_mouseHookInstalled.store(hook != NULL);
    if (!hook) {
        Wh_Log(L"D&D hook: SetWindowsHookEx failed: %lu", GetLastError());
    }

    MSG msg;
    (void)PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);
    if (readyEvent) {
        (void)SetEvent(readyEvent);
        CloseHandle(readyEvent);
        readyEvent = NULL;
    }

    if (g_mouseHookStopRequested.load()) {
        if (hook) {
            (void)UnhookWindowsHookEx(hook);
        }
        g_mouseHookInstalled.store(false);
        return 0;
    }

    if (hook) {
        for (;;) {
            const BOOL result = GetMessageW(&msg, NULL, 0, 0);
            if (result <= 0) {
                break;
            }

            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        (void)UnhookWindowsHookEx(hook);
    }

    g_mouseHookInstalled.store(false);
    return 0;
}

static void StopMouseHookThread() {
    g_mouseHookStopRequested.store(true);

    if (!g_hMouseHookThread) {
        g_mouseHookInstalled.store(false);
        g_mouseHookThreadId = 0;
        return;
    }

    if (g_mouseHookThreadId) {
        (void)PostThreadMessageW(g_mouseHookThreadId, WM_QUIT, 0, 0);
    }

    const DWORD waitResult =
        WaitForSingleObject(g_hMouseHookThread, TOOL_THREAD_SHUTDOWN_TIMEOUT_MS);
    if (waitResult != WAIT_OBJECT_0) {
        g_mouseHookInstalled.store(false);
        Wh_Log(L"D&D hook: thread did not exit cleanly (%lu); process exit will complete teardown",
               waitResult);
        return;
    }

    CloseHandle(g_hMouseHookThread);
    g_hMouseHookThread = NULL;
    g_mouseHookThreadId = 0;
    g_mouseHookInstalled.store(false);
}

static bool StartMouseHookThread() {
    if (g_hMouseHookThread) {
        if (WaitForSingleObject(g_hMouseHookThread, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_hMouseHookThread);
            g_hMouseHookThread = NULL;
            g_mouseHookThreadId = 0;
            g_mouseHookInstalled.store(false);
        } else {
            return g_mouseHookInstalled.load();
        }
    }

    g_mouseHookStopRequested.store(false);
    g_mouseHookInstalled.store(false);

    HANDLE readyEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!readyEvent) {
        return false;
    }

    HANDLE threadReadyEvent = NULL;
    if (!DuplicateHandle(
            GetCurrentProcess(), readyEvent,
            GetCurrentProcess(), &threadReadyEvent,
            0, FALSE, DUPLICATE_SAME_ACCESS)) {
        CloseHandle(readyEvent);
        return false;
    }

    g_hMouseHookThread = CreateThread(
        NULL, 0, MouseHookThreadProc, threadReadyEvent, 0, &g_mouseHookThreadId);
    if (!g_hMouseHookThread) {
        CloseHandle(threadReadyEvent);
        CloseHandle(readyEvent);
        g_mouseHookThreadId = 0;
        return false;
    }

    const DWORD waitResult = WaitForSingleObject(
        readyEvent, TOOL_THREAD_SHUTDOWN_TIMEOUT_MS);
    CloseHandle(readyEvent);

    if (waitResult != WAIT_OBJECT_0 || !g_mouseHookInstalled.load()) {
        StopMouseHookThread();
        return false;
    }

    return true;
}

// Enables/disables the OLE drop target and the mouse-hook thread.
static bool SetDragDropEnabled(HWND hWnd, bool enable) {
    if (!enable) {
        StopMouseHookThread();

        if (g_trayState.dragPollTimerActive) {
            (void)StopTimer(hWnd, TIMER_DRAG_POLL_ID);
            g_trayState.dragPollTimerActive = false;
        }

        g_dropOverlayArmed.store(false);
        g_trayState.dragRectRefreshed = false;
        ResetChevronDragTracking();
        g_trayState.oleReleaseDeadline = 0;
        HideDropOverlay();

        if (g_pDropTarget) {
            if (g_hOverlayWnd) {
                const HRESULT hr = RevokeDragDrop(g_hOverlayWnd);
                if (FAILED(hr) && hr != DRAGDROP_E_NOTREGISTERED) {
                    Wh_Log(L"D&D: RevokeDragDrop failed: 0x%08X", hr);
                }
            }
            g_pDropTarget->Release();
            g_pDropTarget = nullptr;
        }

        ShutdownTrayUiAutomation();
        g_oleDragActive.store(false);
        return true;
    }

    if (!g_hOverlayWnd) {
        Wh_Log(L"D&D: cannot enable without overlay window");
        StopMouseHookThread();
        return false;
    }

    if (!g_pDropTarget) {
        RecycleBinDropTarget* target = new (std::nothrow) RecycleBinDropTarget(hWnd);
        if (!target) {
            StopMouseHookThread();
            return false;
        }

        const HRESULT hr = RegisterDragDrop(g_hOverlayWnd, target);
        if (FAILED(hr)) {
            Wh_Log(L"D&D: RegisterDragDrop failed: 0x%08X", hr);
            target->Release();
            StopMouseHookThread();
            return false;
        }

        g_pDropTarget = target;
    }

    if (!StartMouseHookThread()) {
        const HRESULT hr = RevokeDragDrop(g_hOverlayWnd);
        if (FAILED(hr) && hr != DRAGDROP_E_NOTREGISTERED) {
            Wh_Log(L"D&D: rollback RevokeDragDrop failed: 0x%08X", hr);
        }
        g_pDropTarget->Release();
        g_pDropTarget = nullptr;
        return false;
    }

    return true;
}

// Tray icon management
static void SetTrayIdentity(bool useGuid) {
    g_trayUseGuid = useGuid;
    if (useGuid) {
        g_nid.uFlags |= NIF_GUID;
        g_nid.guidItem = TRAY_ICON_GUID;
    } else {
        g_nid.uFlags &= ~NIF_GUID;
        g_nid.guidItem = GUID{};
    }
}

static bool ProbeTrayIconPresence(
    HWND hWnd, RECT* rectOut = nullptr, HRESULT* hrOut = nullptr) {
    NOTIFYICONIDENTIFIER nid = { sizeof(nid) };
    nid.hWnd = hWnd;
    if (g_trayUseGuid) {
        nid.guidItem = TRAY_ICON_GUID;
    } else {
        nid.uID = TRAY_ICON_ID;
    }

    RECT fresh = {};
    const HRESULT hr = Shell_NotifyIconGetRect(&nid, &fresh);
    if (hrOut) {
        *hrOut = hr;
    }

    const bool present =
        SUCCEEDED(hr) &&
        fresh.right > fresh.left &&
        fresh.bottom > fresh.top;
    if (!present) {
        return false;
    }

    if (rectOut) {
        *rectOut = fresh;
    }
    return true;
}

static void CacheTrayIconRect(const RECT& rect) {
    g_trayState.cachedIconRect = rect;
    g_trayState.isIconRectValid = true;
}

static bool AddTrayIconAndNegotiateVersion(HWND hWnd) {
    if (!Shell_NotifyIconW(NIM_ADD, &g_nid)) {
        if (!g_trayUseGuid || g_trayGuidValidated) {
            return false;
        }

        // Before the GUID has ever succeeded, retry once with hWnd+uID.
        NOTIFYICONDATAW plainNid = g_nid;
        plainNid.uFlags &= ~NIF_GUID;
        plainNid.guidItem = GUID{};
        if (!Shell_NotifyIconW(NIM_ADD, &plainNid)) {
            return false;
        }

        SetTrayIdentity(false);
        Wh_Log(L"Tray: GUID identity refused; using hWnd+uID fallback for this session");
    } else if (g_trayUseGuid) {
        g_trayGuidValidated = true;
    }

    g_nid.uVersion = NOTIFYICON_VERSION_4;

    if (Shell_NotifyIconW(NIM_SETVERSION, &g_nid)) {
        g_trayVersion4 = true;
    } else {
        g_trayVersion4 = false;
        Wh_Log(L"Tray: NIM_SETVERSION(4) failed: %lu (fallback to legacy)",
               GetLastError());
    }

    g_iconVisible = true;
    InvalidateIconRectCache();

    if (RefreshTrayGeometry(hWnd, true)) {
        (void)PostMessageW(hWnd, WM_USER_REFRESH_AFTER_TRAY_ADD, 0, 0);
    }

    return true;
}

bool UpdateTrayState() {
    const HWND hWnd = GetSafeHwnd();
    if (!hWnd) return false;

    SHQUERYRBINFO rbInfo;
    if (!QueryRecycleBinInfo(rbInfo)) {
        return false;
    }

    const bool isEmpty = (rbInfo.i64NumItems == 0);
    const bool isDark = GetSystemDarkTheme();
    const int iconSize = GetTrayRenderSize(hWnd);

    const IconCacheKey currentKey = BuildIconCacheKey(isEmpty, isDark, iconSize);

    const bool iconUnchanged = !g_forceIconRegen &&
                               g_hCurrentIcon &&
                               (currentKey == g_trayState.lastKey);

    if (!iconUnchanged) {
        HICON rawIcon = LoadDesiredIcon(currentKey);

        if (!rawIcon) {
            rawIcon = GetSystemRecycleBinIcon(isEmpty, iconSize);
            if (!rawIcon) {
                Wh_Log(L"CRITICAL: Failed to load any icon");
                return false;
            }
        }

        g_hCurrentIcon.reset(rawIcon);
        g_trayState.lastKey = currentKey;
    }

    // Tooltip
    const RecycleBinTooltipLabels& tooltipLabels = GetRecycleBinTooltipLabels();

    WCHAR newTip[128];
    if (isEmpty) {
        StringCchCopyW(newTip, ARRAYSIZE(newTip), tooltipLabels.empty);
    } else {
        WCHAR szFormattedSize[64] = {};
        if (StrFormatByteSizeW(rbInfo.i64Size, szFormattedSize,
                               ARRAYSIZE(szFormattedSize))) {
            StringCchPrintfW(newTip, ARRAYSIZE(newTip), L"%s : %lld (%s)",
                             tooltipLabels.name, rbInfo.i64NumItems, szFormattedSize);
        } else {
            StringCchPrintfW(newTip, ARRAYSIZE(newTip), L"%s : %lld",
                             tooltipLabels.name, rbInfo.i64NumItems);
        }
    }

    g_nid.hIcon = g_hCurrentIcon.get();
    StringCchCopyW(g_nid.szTip, ARRAYSIZE(g_nid.szTip), newTip);

    g_forceIconRegen = false;

    // Keep our visibility flag reconciled with the Shell: one transient
    // NIM_MODIFY failure must not strand g_iconVisible=false.
    bool success = false;

    const bool trayIdentityWasEstablished =
        !g_trayUseGuid || g_trayGuidValidated;
    if (!g_iconVisible && trayIdentityWasEstablished) {
        RECT existingRect = {};
        if (ProbeTrayIconPresence(hWnd, &existingRect)) {
            g_iconVisible = true;
            CacheTrayIconRect(existingRect);
        }
    }

    if (!g_iconVisible) {
        success = AddTrayIconAndNegotiateVersion(hWnd);
    } else {
        SetLastError(ERROR_SUCCESS);
        if (Shell_NotifyIconW(NIM_MODIFY, &g_nid)) {
            success = true;
        } else {
            const DWORD modifyLastError = GetLastError();
            ++g_trayModifyFailureCount;

            RECT existingRect = {};
            const bool shellPresent = ProbeTrayIconPresence(hWnd, &existingRect);
            if (shellPresent) {
                CacheTrayIconRect(existingRect);
            }

            Wh_Log(L"Tray: NIM_MODIFY failure #%llu: lastError=%lu shellPresent=%d",
                   static_cast<unsigned long long>(g_trayModifyFailureCount),
                   static_cast<unsigned long>(modifyLastError),
                   shellPresent ? 1 : 0);
            if (shellPresent) {
                // The Shell still owns our icon: keep g_iconVisible and retry once.
                SetLastError(ERROR_SUCCESS);
                success = Shell_NotifyIconW(NIM_MODIFY, &g_nid) != FALSE;
            } else {
                g_iconVisible = false;
                success = AddTrayIconAndNegotiateVersion(hWnd);
            }
        }
    }

    if (!success) {
        Wh_Log(L"Shell_NotifyIcon update failed; internalVisible=%d",
               g_iconVisible ? 1 : 0);
    }

    UpdateOverlayState();

    return success;
}

// Context menu
static RECT GetTaskbarExclusionRect(const RECT& iconRect) {
    RECT result = iconRect;
    const HMONITOR monitor = MonitorFromRect(&iconRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = { sizeof(info) };
    if (!monitor || !GetMonitorInfoW(monitor, &info)) {
        return result;
    }

    if (info.rcWork.bottom < info.rcMonitor.bottom && iconRect.top >= info.rcWork.bottom) {
        result = { info.rcMonitor.left, info.rcWork.bottom, info.rcMonitor.right, info.rcMonitor.bottom };
    } else if (info.rcWork.top > info.rcMonitor.top && iconRect.bottom <= info.rcWork.top) {
        result = { info.rcMonitor.left, info.rcMonitor.top, info.rcMonitor.right, info.rcWork.top };
    } else if (info.rcWork.left > info.rcMonitor.left && iconRect.right <= info.rcWork.left) {
        result = { info.rcMonitor.left, info.rcMonitor.top, info.rcWork.left, info.rcMonitor.bottom };
    } else if (info.rcWork.right < info.rcMonitor.right && iconRect.left >= info.rcWork.right) {
        result = { info.rcWork.right, info.rcMonitor.top, info.rcMonitor.right, info.rcMonitor.bottom };
    }
    return result;
}

struct RecycleBinMenuLabels {
    WCHAR open[128] = L"";
    WCHAR empty[128] = L"";
    WCHAR properties[128] = L"";
};

static const RecycleBinMenuLabels& GetRecycleBinMenuLabels() {
    static RecycleBinMenuLabels labels;
    static bool initialized = false;
    if (initialized) return labels;
    initialized = true;

    GetShell32String(12850, labels.open, ARRAYSIZE(labels.open), L"Open");
    GetShell32String(10564, labels.empty, ARRAYSIZE(labels.empty), L"Empty Recycle Bin");
    GetShell32String(16534, labels.properties, ARRAYSIZE(labels.properties), L"Properties");
    return labels;
}

void ShowContextMenu(HWND hWnd) {
    SHQUERYRBINFO info;
    const bool stateKnown = QueryRecycleBinInfo(info);
    const bool isEmpty = !stateKnown || info.i64NumItems == 0;
    const RecycleBinMenuLabels& labels = GetRecycleBinMenuLabels();

    HMENU menu = CreatePopupMenu();
    if (!menu) {
        Wh_Log(L"CreatePopupMenu failed: %lu", GetLastError());
        return;
    }

    const UINT emptyFlags = MF_STRING | (isEmpty ? MF_GRAYED : MF_ENABLED);
    if (!AppendMenuW(menu, MF_STRING, IDM_OPEN, labels.open) ||
        !AppendMenuW(menu, emptyFlags, IDM_EMPTY, labels.empty) ||
        !AppendMenuW(menu, MF_SEPARATOR, 0, NULL) ||
        !AppendMenuW(menu, MF_STRING, IDM_PROPERTIES, labels.properties)) {
        Wh_Log(L"AppendMenuW failed: %lu", GetLastError());
        DestroyMenu(menu);
        return;
    }

    RECT iconRect = {};
    POINT anchor = {};
    TPMPARAMS popupParams = { sizeof(popupParams) };
    TPMPARAMS* popupParamsPtr = nullptr;
    if (QueryTrayIconRect(hWnd, iconRect, true)) {
        anchor.x = (iconRect.left + iconRect.right) / 2;
        anchor.y = (iconRect.top + iconRect.bottom) / 2;
        popupParams.rcExclude = GetTaskbarExclusionRect(iconRect);
        popupParamsPtr = &popupParams;
    } else if (!GetCursorPos(&anchor)) {
        DestroyMenu(menu);
        return;
    }

    (void)SetForegroundWindow(hWnd);
    UINT cmd = 0;
    {
        ShellModalScope menuScope(hWnd);
        cmd = TrackPopupMenuEx(
            menu,
            TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_VERTICAL,
            anchor.x, anchor.y, hWnd, popupParamsPtr);
    }

    (void)PostMessageW(hWnd, WM_NULL, 0, 0);
    (void)Shell_NotifyIconW(NIM_SETFOCUS, &g_nid);

    if (cmd == IDM_OPEN) {
        SafeShellExecute(hWnd, L"open", L"shell:RecycleBinFolder");
    } else if (cmd == IDM_EMPTY) {
        EmptyRecycleBinAction(hWnd);
    } else if (cmd == IDM_PROPERTIES) {
        OpenPropertiesAction(hWnd);
    }

    DestroyMenu(menu);
}

void ExecuteAction(TrayAction action, HWND hWnd) {
    switch (action) {
        case TrayAction::Open:
            SafeShellExecute(hWnd, L"open", L"shell:RecycleBinFolder");
            break;
        case TrayAction::ContextMenu:
            ShowContextMenu(hWnd);
            break;
        case TrayAction::Empty:
            EmptyRecycleBinAction(hWnd);
            break;
        case TrayAction::None:
        default:
            break;
    }
}

// Hidden-icons chevron detection (UI Automation)
enum class TrayChevronProbeResult {
    Chevron,
    NotChevron,
    Unavailable,
};

constexpr ULONGLONG CHEVRON_PROBE_RETRY_MS = 150;

static void ResetChevronDragTracking() {
    g_trayState.dragChevronTracking = false;
    g_trayState.dragChevronBlocked = false;
    g_trayState.dragChevronProbeUnknown = false;
    g_trayState.dragChevronProbed = false;
    g_trayState.dragChevronRect = {};
    g_trayState.dragChevronNextProbeTick = 0;
}

static bool EnsureTrayUiAutomation() {
    if (g_trayUiAutomation) {
        return true;
    }

    IUIAutomation* automation = nullptr;
    const HRESULT hr = CoCreateInstance(
        CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&automation));
    if (FAILED(hr) || !automation) {
        if (!g_trayUiAutomationCreateFailureLogged) {
            Wh_Log(L"D&D: UI Automation unavailable for tray chevron safety: 0x%08X",
                   static_cast<unsigned>(hr));
            g_trayUiAutomationCreateFailureLogged = true;
        }
        return false;
    }

    g_trayUiAutomation = automation;
    (void)g_trayUiAutomation->get_RawViewWalker(
        &g_trayUiAutomationRawWalker);

    IUIAutomationCacheRequest* cacheRequest = nullptr;
    if (SUCCEEDED(g_trayUiAutomation->CreateCacheRequest(&cacheRequest)) &&
        cacheRequest) {
        bool cacheReady =
            SUCCEEDED(cacheRequest->AddProperty(UIA_ClassNamePropertyId)) &&
            SUCCEEDED(cacheRequest->AddProperty(UIA_AutomationIdPropertyId)) &&
            SUCCEEDED(cacheRequest->AddProperty(UIA_BoundingRectanglePropertyId)) &&
            SUCCEEDED(cacheRequest->put_TreeScope(TreeScope_Element));

        // Match the cache request to the raw view used by the parent walk.
        if (cacheReady) {
            IUIAutomationCondition* trueCondition = nullptr;
            if (SUCCEEDED(g_trayUiAutomation->CreateTrueCondition(
                    &trueCondition)) &&
                trueCondition) {
                cacheReady =
                    SUCCEEDED(cacheRequest->put_TreeFilter(trueCondition));
                trueCondition->Release();
            } else {
                cacheReady = false;
            }
        }

        if (cacheReady) {
            g_trayUiAutomationCacheRequest = cacheRequest;
        } else {
            cacheRequest->Release();
        }
    }

    return true;
}

static void ShutdownTrayUiAutomation() {
    if (g_trayUiAutomationCacheRequest) {
        g_trayUiAutomationCacheRequest->Release();
        g_trayUiAutomationCacheRequest = nullptr;
    }
    if (g_trayUiAutomationRawWalker) {
        g_trayUiAutomationRawWalker->Release();
        g_trayUiAutomationRawWalker = nullptr;
    }
    if (g_trayUiAutomation) {
        g_trayUiAutomation->Release();
        g_trayUiAutomation = nullptr;
    }
}

// The hidden-icons chevron has a language-independent UIA identity.
// Unavailable lets a destructive drop fail closed.
static TrayChevronProbeResult ProbeTrayChevronAtRect(
    const RECT& rect, RECT& matchedChevronRect) {
    matchedChevronRect = {};
    if (rect.right <= rect.left || rect.bottom <= rect.top ||
        !EnsureTrayUiAutomation()) {
        return TrayChevronProbeResult::Unavailable;
    }

    const POINT center = {
        rect.left + (rect.right - rect.left) / 2,
        rect.top + (rect.bottom - rect.top) / 2,
    };

    const bool useCache = g_trayUiAutomationCacheRequest != nullptr;
    IUIAutomationElement* current = nullptr;
    const HRESULT elementHr = useCache
        ? g_trayUiAutomation->ElementFromPointBuildCache(
              center, g_trayUiAutomationCacheRequest, &current)
        : g_trayUiAutomation->ElementFromPoint(center, &current);
    if (FAILED(elementHr) || !current) {
        return TrayChevronProbeResult::Unavailable;
    }

    bool readAnyIdentity = false;
    for (int level = 0; current && level < 8; ++level) {
        BSTR className = nullptr;
        BSTR automationId = nullptr;
        const HRESULT classHr = useCache
            ? current->get_CachedClassName(&className)
            : current->get_CurrentClassName(&className);
        const HRESULT idHr = useCache
            ? current->get_CachedAutomationId(&automationId)
            : current->get_CurrentAutomationId(&automationId);

        if (SUCCEEDED(classHr) && SUCCEEDED(idHr)) {
            readAnyIdentity = true;
            const wchar_t* cls = className ? className : L"";
            const wchar_t* id = automationId ? automationId : L"";
            if (wcscmp(cls, L"SystemTray.NormalButton") == 0 &&
                wcscmp(id, L"SystemTrayIcon") == 0) {
                RECT candidate = {};
                const HRESULT boundsHr = useCache
                    ? current->get_CachedBoundingRectangle(&candidate)
                    : current->get_CurrentBoundingRectangle(&candidate);
                if (FAILED(boundsHr) ||
                    candidate.right <= candidate.left ||
                    candidate.bottom <= candidate.top) {
                    candidate = rect;
                }
                matchedChevronRect = candidate;
                if (automationId) SysFreeString(automationId);
                if (className) SysFreeString(className);
                current->Release();
                return TrayChevronProbeResult::Chevron;
            }
        }

        if (automationId) SysFreeString(automationId);
        if (className) SysFreeString(className);

        if (!g_trayUiAutomationRawWalker) {
            break;
        }

        IUIAutomationElement* parent = nullptr;
        const HRESULT parentHr = useCache
            ? g_trayUiAutomationRawWalker->GetParentElementBuildCache(
                  current, g_trayUiAutomationCacheRequest, &parent)
            : g_trayUiAutomationRawWalker->GetParentElement(current, &parent);
        current->Release();
        current = nullptr;
        if (FAILED(parentHr) || !parent) {
            break;
        }
        current = parent;
    }

    if (current) {
        current->Release();
    }
    return readAnyIdentity ? TrayChevronProbeResult::NotChevron
                           : TrayChevronProbeResult::Unavailable;
}

bool QueryTrayIconRect(HWND hWnd, RECT& rect, bool forceRefresh) {
    if (!forceRefresh && g_trayState.isIconRectValid) {
        rect = g_trayState.cachedIconRect;
        return true;
    }

    RECT fresh = {};
    if (!ProbeTrayIconPresence(hWnd, &fresh, nullptr)) {
        return false;
    }

    CacheTrayIconRect(fresh);
    rect = fresh;
    return true;
}

static void StopDragPollingAndHideOverlay(HWND hWnd) {
    g_dropOverlayArmed.store(false);
    g_trayState.oleReleaseDeadline = 0;
    g_trayState.dragRectRefreshed = false;
    ResetChevronDragTracking();
    HideDropOverlay();
    if (g_trayState.dragPollTimerActive) {
        (void)StopTimer(hWnd, TIMER_DRAG_POLL_ID);
        g_trayState.dragPollTimerActive = false;
    }
}

void CheckDragStatus(HWND hWnd) {
    if (!g_iconVisible || !g_hOverlayWnd || g_recycleWorkerBusy.load()) {
        StopDragPollingAndHideOverlay(hWnd);
        return;
    }

    const bool isDragging = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;

    // WM_LBUTTONUP can precede Drop(); keep the target alive briefly while OLE
    // still owns it, but recover if the source disappears without DragLeave/Drop.
    if (!isDragging) {
        if (!g_oleDragActive.load()) {
            StopDragPollingAndHideOverlay(hWnd);
            return;
        }

        const ULONGLONG now = GetTickCount64();
        if (g_trayState.oleReleaseDeadline == 0) {
            g_trayState.oleReleaseDeadline = now + OLE_STALE_GRACE_MS;
        } else if (now >= g_trayState.oleReleaseDeadline) {
            Wh_Log(L"D&D: OLE session never completed; forcing cleanup");
            g_oleDragActive.store(false);
            StopDragPollingAndHideOverlay(hWnd);
        }
        return;
    }

    g_trayState.oleReleaseDeadline = 0;

    POINT pt = {};
    if (!GetCursorPos(&pt)) {
        return;
    }

    // A simple click must never activate the overlay: arm only after the
    // pointer moved beyond the system drag threshold.
    const UINT dragDpi = g_trayState.isIconRectValid
        ? GetDpiForTrayRect(g_trayState.cachedIconRect)
        : GetSystemFallbackDpi();
    const int dragThresholdX = GetSystemMetricsForDpi(SM_CXDRAG, dragDpi);
    const int dragThresholdY = GetSystemMetricsForDpi(SM_CYDRAG, dragDpi);
    const bool movedEnoughToBeDrag =
        (std::abs(pt.x - g_dragStartPt.x) > dragThresholdX) ||
        (std::abs(pt.y - g_dragStartPt.y) > dragThresholdY);
    if (!movedEnoughToBeDrag) {
        return;
    }

    const bool firstRectForDrag = !g_trayState.dragRectRefreshed;
    const bool forceRectRefresh =
        firstRectForDrag || g_trayState.dragChevronTracking ||
        g_trayState.dragChevronProbeUnknown;

    RECT iconRect = {};
    if (!QueryTrayIconRect(hWnd, iconRect, forceRectRefresh)) {
        return;
    }
    g_trayState.dragRectRefreshed = true;

    const bool isOverIcon = PtInRect(&iconRect, pt) != FALSE;
    const POINT iconCenter = {
        iconRect.left + (iconRect.right - iconRect.left) / 2,
        iconRect.top + (iconRect.bottom - iconRect.top) / 2,
    };
    const bool centerInKnownChevron =
        g_trayState.dragChevronTracking &&
        PtInRect(&g_trayState.dragChevronRect, iconCenter) != FALSE;

    const ULONGLONG now = GetTickCount64();
    bool shouldProbeChevron =
        isOverIcon && !g_trayState.dragChevronProbed;
    if (!shouldProbeChevron && g_trayState.dragChevronProbeUnknown) {
        shouldProbeChevron = now >= g_trayState.dragChevronNextProbeTick;
    } else if (!shouldProbeChevron && g_trayState.dragChevronTracking) {
        shouldProbeChevron =
            (g_trayState.dragChevronBlocked && !centerInKnownChevron) ||
            (!g_trayState.dragChevronBlocked && centerInKnownChevron &&
             now >= g_trayState.dragChevronNextProbeTick);
    }

    if (shouldProbeChevron) {
        g_trayState.dragChevronProbed = true;
        RECT matchedChevronRect = {};
        const TrayChevronProbeResult probe =
            ProbeTrayChevronAtRect(iconRect, matchedChevronRect);

        if (probe == TrayChevronProbeResult::Chevron) {
            const bool wasBlocked = g_trayState.dragChevronBlocked;
            g_trayState.dragChevronTracking = true;
            g_trayState.dragChevronBlocked = true;
            g_trayState.dragChevronProbeUnknown = false;
            g_trayState.dragChevronRect = matchedChevronRect;
            g_trayState.dragChevronNextProbeTick = 0;
            if (!wasBlocked) {
                Wh_Log(L"D&D: hidden-icons chevron detected; drop target suppressed");
            }
        } else if (probe == TrayChevronProbeResult::NotChevron) {
            g_trayState.dragChevronBlocked = false;
            g_trayState.dragChevronProbeUnknown = false;
            if (g_trayState.dragChevronTracking && centerInKnownChevron) {
                g_trayState.dragChevronNextProbeTick =
                    now + CHEVRON_PROBE_RETRY_MS;
            } else {
                g_trayState.dragChevronNextProbeTick = 0;
            }
        } else {
            // Destructive action: fail closed and retry at a bounded rate.
            g_trayState.dragChevronBlocked = true;
            g_trayState.dragChevronProbeUnknown = true;
            g_trayState.dragChevronNextProbeTick =
                now + CHEVRON_PROBE_RETRY_MS;
        }
    }

    if (g_trayState.dragChevronBlocked) {
        if (!g_dropOverlayArmed.load() && !g_oleDragActive.load()) {
            HideDropOverlay();
        }
        return;
    }

    if (isOverIcon) {
        RECT currentRect = { 0 };
        GetWindowRect(g_hOverlayWnd, &currentRect);

        if (!EqualRect(&currentRect, &iconRect) || !IsWindowVisible(g_hOverlayWnd)) {
            (void)PositionDropOverlay(iconRect, true);
        }

        g_dropOverlayArmed.store(true);
        return;
    }

    if (!g_dropOverlayArmed.load() && !g_oleDragActive.load()) {
        HideDropOverlay();
    }
}

// Tray geometry / DPI
static bool RefreshTrayGeometryFromRect(
    HWND hWnd, const RECT& iconRect, bool forceRegeneration) {
    if (!hWnd || !g_iconVisible ||
        iconRect.right <= iconRect.left || iconRect.bottom <= iconRect.top) {
        return false;
    }

    const UINT dpi = GetDpiForTrayRect(iconRect);

    const UINT oldHostDpi = GetDpiForReferenceWindow(hWnd);
    if (oldHostDpi != dpi && ProbeTrayHostDpiAtRect(hWnd, iconRect)) {
        const UINT newHostDpi = GetDpiForReferenceWindow(hWnd);
        Wh_Log(L"DPI: tray host synchronized %u -> %u (tray=%u)",
               oldHostDpi, newHostDpi, dpi);

        if (newHostDpi == dpi) {
            g_pendingDpiShellReinstall = true;
            (void)SetLoggedTimer(
                hWnd, TIMER_DPI_REINSTALL_ID, DPI_REINSTALL_DELAY_MS);
        }
    }

    const int expectedSize = GetSmallIconMetricForDpi(dpi);
    const int slotWidth = iconRect.right - iconRect.left;
    const int slotHeight = iconRect.bottom - iconRect.top;

    const bool renderSizeChanged =
        !g_trayGeometryCache.renderSizeValid ||
        g_trayGeometryCache.renderSize != expectedSize;
    const bool shellGeometryChanged =
        g_trayGeometryCache.hasShellGeometry &&
        (g_trayGeometryCache.slotWidth != slotWidth ||
         g_trayGeometryCache.slotHeight != slotHeight);
    const bool changed = renderSizeChanged || shellGeometryChanged;

    g_trayGeometryCache.renderSize = expectedSize;
    g_trayGeometryCache.slotWidth = slotWidth;
    g_trayGeometryCache.slotHeight = slotHeight;
    g_trayGeometryCache.renderSizeValid = true;
    g_trayGeometryCache.hasShellGeometry = true;

    if (changed) {
        Wh_Log(L"DPI: tray dpi=%u size=%d slot=%dx%d",
               dpi, expectedSize, slotWidth, slotHeight);
    }

    if (changed && forceRegeneration) {
        g_forceIconRegen = true;
    }

    return changed;
}

bool RefreshTrayGeometry(HWND hWnd, bool forceRegeneration) {
    if (!hWnd || !g_iconVisible) {
        return false;
    }

    RECT iconRect = {};
    if (!QueryTrayIconRect(hWnd, iconRect, true)) {
        return false;
    }

    return RefreshTrayGeometryFromRect(hWnd, iconRect, forceRegeneration);
}

// Timers
const WCHAR* TimerName(UINT timerId) {
    switch (timerId) {
        case TIMER_CLICK_ID: return L"CLICK";
        case TIMER_REFRESH_ID: return L"REFRESH";
        case TIMER_STARTUP_ID: return L"STARTUP";
        case TIMER_DRAG_POLL_ID: return L"DRAG_POLL";
        case TIMER_DISPLAY_SETTLE_ID: return L"DISPLAY_SETTLE";
        case TIMER_SHELL_COALESCE_ID: return L"SHELL_COALESCE";
        case TIMER_DPI_REINSTALL_ID: return L"DPI_REINSTALL";
        case TIMER_DPI_WATCH_ID: return L"DPI_WATCH";
        case TIMER_SHELL_REGISTRATION_ID: return L"SHELL_REGISTRATION";
        default: return L"UNKNOWN";
    }
}

bool SetLoggedTimer(HWND hWnd, UINT timerId, UINT intervalMs) {
    if (SetTimer(hWnd, timerId, intervalMs, NULL) != 0) {
        return true;
    }

    Wh_Log(L"Timer START %s FAILED: interval=%u ms error=%lu",
           TimerName(timerId), intervalMs, GetLastError());
    return false;
}

bool StopTimer(HWND hWnd, UINT timerId) {
    return KillTimer(hWnd, timerId) != FALSE;
}

static void StartStartupRetryTimer(HWND hWnd, UINT initialIntervalMs) {
    g_trayState.startupRetryAttempts = 0;
    g_trayState.startupRetryIntervalMs = initialIntervalMs;
    (void)SetLoggedTimer(hWnd, TIMER_STARTUP_ID, initialIntervalMs);
}

static void StopStartupRetryTimer(HWND hWnd) {
    (void)StopTimer(hWnd, TIMER_STARTUP_ID);
    g_trayState.startupRetryAttempts = 0;
    g_trayState.startupRetryIntervalMs = 0;
}

static void StopShellCoalesceTimer(HWND hWnd) {
    if (!g_trayState.shellCoalesceTimerActive) {
        return;
    }

    (void)StopTimer(hWnd, TIMER_SHELL_COALESCE_ID);
    g_trayState.shellCoalesceTimerActive = false;
}

static void ArmShellCoalesceTimer(HWND hWnd) {
    if (!g_trayState.shellCoalesceTimerActive) {
        g_trayState.shellCoalesceTimerActive =
            SetLoggedTimer(
                hWnd,
                TIMER_SHELL_COALESCE_ID,
                SHELL_COALESCE_INTERVAL_MS);
        return;
    }

    // Re-setting the timer resets the countdown.
    if (!SetTimer(
            hWnd,
            TIMER_SHELL_COALESCE_ID,
            SHELL_COALESCE_INTERVAL_MS,
            NULL)) {
        g_trayState.shellCoalesceTimerActive = false;
    }
}

static void StopDisplaySettleTimer(HWND hWnd) {
    if (g_trayState.displaySettleTimerActive) {
        (void)StopTimer(hWnd, TIMER_DISPLAY_SETTLE_ID);
        g_trayState.displaySettleTimerActive = false;
    }
    g_trayState.displaySettleHasRect = false;
    g_trayState.displaySettleProbedStableRect = false;
    g_trayState.displaySettleAttempts = 0;
}

static void StartDisplaySettleTimer(HWND hWnd) {
    if (g_trayState.displaySettleTimerActive) {
        (void)StopTimer(hWnd, TIMER_DISPLAY_SETTLE_ID);
    }

    g_trayState.displaySettleHasRect = false;
    g_trayState.displaySettleProbedStableRect = false;
    g_trayState.displaySettleAttempts = 0;
    InvalidateIconRectCache();

    g_trayState.displaySettleTimerActive =
        SetLoggedTimer(hWnd, TIMER_DISPLAY_SETTLE_ID, DISPLAY_SETTLE_INTERVAL_MS);
}

// Shell change notifications
static bool UnregisterShellNotifications(
    const wchar_t* reason = L"unspecified",
    bool preserveIdOnFailure = true) {
    if (!g_shellNotifyLock) {
        return true;
    }

    const ULONG oldId = g_shellNotifyLock;
    SetLastError(ERROR_SUCCESS);
    const BOOL ok = SHChangeNotifyDeregister(oldId);
    const DWORD lastError = GetLastError();
    if (!ok) {
        if (preserveIdOnFailure) {
            Wh_Log(
                L"Shell notify: deregistration failed for id=%lu reason=%s error=%lu; preserving id for retry",
                oldId, reason, lastError);
        } else {
            // TaskbarCreated marks a new Shell generation; drop the stale id.
            g_shellNotifyLock = 0;
            Wh_Log(
                L"Shell notify: deregistration failed for old Shell generation id=%lu reason=%s error=%lu; discarding stale id",
                oldId, reason, lastError);
        }
        return false;
    }

    g_shellNotifyLock = 0;
    return true;
}

static bool RegisterShellNotifications(HWND hWnd, const wchar_t* reason = L"unspecified") {
    if (!g_firstShellRegistrationGateOpen) {
        return false;
    }

    if (g_shellNotifyLock &&
        !UnregisterShellNotifications(L"pre-register replacement")) {
        return false;
    }

    PIDLIST_ABSOLUTE pidlBin = NULL;
    const HRESULT hr =
        SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, NULL, &pidlBin);
    if (FAILED(hr) || !pidlBin) {
        Wh_Log(L"Shell notify: failed to resolve Recycle Bin PIDL: 0x%08lX",
               static_cast<unsigned long>(hr));
        return false;
    }

    SHChangeNotifyEntry entry = { pidlBin, TRUE };
    const ULONG registration = SHChangeNotifyRegister(
        hWnd,
        SHCNRF_InterruptLevel | SHCNRF_ShellLevel | SHCNRF_NewDelivery,
        kRecycleBinShellChangeMask,
        WM_SHELLNOTIFY,
        1,
        &entry);
    CoTaskMemFree(pidlBin);

    if (!registration) {
        Wh_Log(L"Shell notify: registration failed; reason=%s", reason);
        return false;
    }

    g_shellNotifyLock = registration;
    g_shellRegistrationRefreshPending = false;
    Wh_Log(L"Shell notify: registered id=%lu reason=%s",
           g_shellNotifyLock, reason);
    return true;
}

// Narrow fail-open filter for the periodic Firefox Jump List extended event.
// If its private payload changes, the event just falls through to the normal
// coalesced refresh.
struct ExtendedEventInfo {
    bool valid = false;
    unsigned short item1Cb = 0;
    unsigned short item2Cb = 0;
    unsigned long ordinal = 0;
    unsigned long param = 0;
    const unsigned char* item2Bytes = nullptr;
};

static ExtendedEventInfo DecodeExtendedEventPidls(
    const ITEMIDLIST* const* pidls) {
    ExtendedEventInfo info{};
    if (!pidls) {
        return info;
    }

    const ITEMIDLIST* pidl1 = pidls[0];
    const ITEMIDLIST* pidl2 = pidls[1];

    if (pidl1) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(pidl1);
        memcpy(&info.item1Cb, bytes, sizeof(info.item1Cb));

        // SHChangeDWORDAsIDList: USHORT cb @0, DWORD dwItem1 @2, DWORD dwItem2 @6.
        if (info.item1Cb >= 10) {
            memcpy(&info.ordinal, bytes + 2, sizeof(info.ordinal));
            memcpy(&info.param, bytes + 6, sizeof(info.param));
            info.valid = true;
        }
    }

    if (pidl2) {
        info.item2Bytes =
            reinterpret_cast<const unsigned char*>(pidl2);
        memcpy(&info.item2Cb, info.item2Bytes, sizeof(info.item2Cb));
    }

    return info;
}

static bool IsAsciiHexWchar(wchar_t ch) {
    return (ch >= L'0' && ch <= L'9') ||
           (ch >= L'A' && ch <= L'F') ||
           (ch >= L'a' && ch <= L'f');
}

static bool LooksLikeObservedFirefoxInstallHashPidl(
    const ExtendedEventInfo& info) {
    constexpr size_t kHashChars = 16;
    constexpr size_t kRequiredBytes =
        sizeof(unsigned short) + kHashChars * sizeof(wchar_t);

    if (!info.item2Bytes ||
        info.item2Cb != 522 ||
        info.item2Cb < kRequiredBytes) {
        return false;
    }

    wchar_t hash[kHashChars];
    memcpy(hash,
           info.item2Bytes + sizeof(unsigned short),
           sizeof(hash));

    for (wchar_t ch : hash) {
        if (!IsAsciiHexWchar(ch)) {
            return false;
        }
    }

    return true;
}

static bool IsKnownIrrelevantExtendedEvent(
    const ITEMIDLIST* const* pidls) {
    const ExtendedEventInfo info = DecodeExtendedEventPidls(pidls);
    if (!info.valid) {
        return false;
    }

    return info.ordinal == 25 &&
           info.param == 0 &&
           info.item1Cb == 10 &&
           info.item2Cb == 522 &&
           LooksLikeObservedFirefoxInstallHashPidl(info);
}

// Tray window procedure
LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_DPICHANGED && g_hostDpiProbeActive) {
        return 0;
    }

    if (g_wmTaskbarCreated && msg == g_wmTaskbarCreated) {
        g_iconVisible = false;
        g_pendingDpiShellReinstall = false;
        (void)StopTimer(hWnd, TIMER_DPI_REINSTALL_ID);
        InvalidateTrayPositionAndRenderSize();

        // Explorer recreated the notification area: retire the old
        // subscription and let bounded recovery establish a fresh one.
        StopShellCoalesceTimer(hWnd);
        g_shellRegistrationRefreshPending = g_shellNotifyLock != 0;
        (void)UnregisterShellNotifications(L"TaskbarCreated", false);
        (void)StopTimer(hWnd, TIMER_SHELL_REGISTRATION_ID);

        HideDropOverlay();
        g_trayState.dragRectRefreshed = false;
        ResetChevronDragTracking();

        UpdateTrayState();

        StartStartupRetryTimer(hWnd, 250);
        if (!g_firstShellRegistrationGateOpen) {
            (void)SetLoggedTimer(
                hWnd, TIMER_SHELL_REGISTRATION_ID,
                SHELL_REGISTRATION_DELAY_MS);
        }
        return 0;
    }

    switch (msg) {
        case WM_USER_START_DRAG_POLL:
            g_dragStartPt.x = static_cast<LONG>(static_cast<LONG_PTR>(wParam));
            g_dragStartPt.y = static_cast<LONG>(lParam);
            g_dragGestureSawOle = false;
            g_trayState.dragRectRefreshed = false;
            ResetChevronDragTracking();
            g_trayState.oleReleaseDeadline = 0;
            if (g_iconVisible && !g_trayState.dragPollTimerActive) {
                (void)SetLoggedTimer(hWnd, TIMER_DRAG_POLL_ID, DRAG_POLL_INTERVAL_ACTIVE_MS);
                g_trayState.dragPollTimerActive = true;
            }
            return 0;

        case WM_USER_STOP_DRAG_POLL:
            if (g_dropOverlayArmed.load() && !g_dragGestureSawOle) {
                Wh_Log(L"D&D: physical drag ended without OLE DragEnter; source did not start/reach an OLE drag");
            }
            g_trayState.dragRectRefreshed = false;
            ResetChevronDragTracking();

            // Keep polling briefly if OLE still owns the session so a missing
            // DragLeave/Drop can't strand the topmost overlay.
            if (g_oleDragActive.load()) {
                g_trayState.oleReleaseDeadline =
                    GetTickCount64() + OLE_STALE_GRACE_MS;
                if (!g_trayState.dragPollTimerActive) {
                    g_trayState.dragPollTimerActive =
                        SetLoggedTimer(
                            hWnd, TIMER_DRAG_POLL_ID,
                            DRAG_POLL_INTERVAL_ACTIVE_MS);
                }
            } else {
                g_trayState.oleReleaseDeadline = 0;
                g_dropOverlayArmed.store(false);
                HideDropOverlay();
                if (g_trayState.dragPollTimerActive) {
                    (void)StopTimer(hWnd, TIMER_DRAG_POLL_ID);
                    g_trayState.dragPollTimerActive = false;
                }
            }
            return 0;

        case WM_USER_END_OLE_DRAG: {
            // The generation check rejects stale completions.
            const ULONGLONG generation = static_cast<ULONGLONG>(wParam);
            if (generation != g_oleDragGeneration.load() || g_oleDragActive.load()) {
                return 0;
            }

            g_oleDragActive.store(false);
            StopDragPollingAndHideOverlay(hWnd);
            return 0;
        }

        case WM_USER_REFRESH_AFTER_TRAY_ADD:
            UpdateTrayState();
            return 0;

        case WM_TRAYICON: {
            const UINT trayMessage =
                g_trayVersion4 ? LOWORD(lParam) : static_cast<UINT>(lParam);

            const bool isLeftActivation =
                trayMessage == NIN_SELECT || trayMessage == NIN_KEYSELECT ||
                (!g_trayVersion4 && trayMessage == WM_LBUTTONUP);
            const bool isContextActivation =
                trayMessage == WM_CONTEXTMENU ||
                (!g_trayVersion4 && trayMessage == WM_RBUTTONUP);

            if (trayMessage == WM_LBUTTONDOWN) {
                g_suppressLeftActivationUntil = 0;
            } else if (isLeftActivation) {
                const ULONGLONG now = GetTickCount64();
                if (trayMessage != NIN_KEYSELECT &&
                    now < g_suppressLeftActivationUntil) {
                    return 0;
                }
                if (now >= g_suppressLeftActivationUntil) {
                    g_suppressLeftActivationUntil = 0;
                }

                // Mouse activation is deferred by the double-click interval so
                // a following WM_LBUTTONDBLCLK can cancel the single-click action.
                if (trayMessage == NIN_KEYSELECT) {
                    ExecuteAction(kLeftClickAction, hWnd);
                } else {
                    (void)SetLoggedTimer(hWnd, TIMER_CLICK_ID, GetDoubleClickTime());
                }
            } else if (trayMessage == WM_LBUTTONDBLCLK) {
                (void)StopTimer(hWnd, TIMER_CLICK_ID);
                g_suppressLeftActivationUntil =
                    GetTickCount64() + GetDoubleClickTime();
                ExecuteAction(kDoubleClickAction, hWnd);
            } else if (trayMessage == WM_MBUTTONUP) {
                ExecuteAction(kMiddleClickAction, hWnd);
            } else if (isContextActivation) {
                ExecuteAction(kRightClickAction, hWnd);
            }
            return 0;
        }

        case WM_DISPLAYCHANGE:
            StartDisplaySettleTimer(hWnd);
            return 0;

        case WM_USER_TRAY_DPI_CHANGED:
        case WM_DPICHANGED:
            StopDisplaySettleTimer(hWnd);
            InvalidateTrayPositionAndRenderSize();
            (void)RefreshTrayGeometry(hWnd, true);
            g_forceIconRegen = true;
            UpdateTrayState();
            return 0;

        case WM_THEMECHANGED:
            if (RefreshSystemThemeCache()) {
                g_forceIconRegen = true;
                UpdateTrayState();
            }
            return 0;

        case WM_SETTINGCHANGE:
            // ImmersiveColorSet is the relevant theme notification.
            if (lParam &&
                wcscmp(reinterpret_cast<LPCWSTR>(lParam), L"ImmersiveColorSet") == 0 &&
                RefreshSystemThemeCache()) {
                g_forceIconRegen = true;
                UpdateTrayState();
            }
            return 0;

        case WM_TIMER:
            if (wParam == TIMER_CLICK_ID) {
                (void)StopTimer(hWnd, TIMER_CLICK_ID);
                ExecuteAction(kLeftClickAction, hWnd);
            } else if (wParam == TIMER_REFRESH_ID) {
                // Safety polling also rechecks the theme in case a broadcast was missed.
                if (RefreshSystemThemeCache()) {
                    g_forceIconRegen = true;
                }
                UpdateTrayState();
            } else if (wParam == TIMER_STARTUP_ID) {
                bool shellReady =
                    g_shellNotifyLock != 0 &&
                    !g_shellRegistrationRefreshPending;

                if (!shellReady && g_firstShellRegistrationGateOpen) {
                    shellReady = RegisterShellNotifications(
                        hWnd, L"startup-retry");
                }

                const bool trayReady = UpdateTrayState();
                if (shellReady && trayReady) {
                    StopStartupRetryTimer(hWnd);
                } else {
                    ++g_trayState.startupRetryAttempts;
                    if (g_trayState.startupRetryAttempts >=
                        STARTUP_RETRY_MAX_ATTEMPTS) {
                        const UINT attempts = g_trayState.startupRetryAttempts;
                        (void)StopTimer(hWnd, TIMER_STARTUP_ID);
                        g_trayState.startupRetryIntervalMs = 0;
                        Wh_Log(
                            L"Tray: giving up startup recovery after %u attempts (shell=%d tray=%d)",
                            attempts, shellReady, trayReady);
                    } else {
                        const UINT nextInterval = std::min(
                            g_trayState.startupRetryIntervalMs * 2,
                            STARTUP_RETRY_MAX_INTERVAL_MS);
                        g_trayState.startupRetryIntervalMs = nextInterval;
                        (void)SetLoggedTimer(
                            hWnd, TIMER_STARTUP_ID, nextInterval);
                    }
                }
            } else if (wParam == TIMER_DRAG_POLL_ID) {
                CheckDragStatus(hWnd);
            } else if (wParam == TIMER_DPI_WATCH_ID) {
                // Skip cross-process tray work inside nested Shell modal loops.
                if (g_shellModalDepth != 0) {
                    return 0;
                }

                // Passive fallback for a missed DPI/primary-display transition.
                if (!g_iconVisible ||
                    (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                    g_oleDragActive.load() || g_dropOverlayArmed.load()) {
                    return 0;
                }

                RECT iconRect = {};
                if (!QueryTrayIconRect(hWnd, iconRect, true)) {
                    return 0;
                }

                if (RefreshTrayGeometryFromRect(hWnd, iconRect, false)) {
                    Wh_Log(L"DPI: fallback watch detected a tray geometry/DPI change; regenerating icon");
                    g_forceIconRegen = true;
                    UpdateTrayState();
                }
            } else if (wParam == TIMER_SHELL_REGISTRATION_ID) {
                (void)StopTimer(hWnd, TIMER_SHELL_REGISTRATION_ID);

                HWND shellWindow = GetShellWindow();
                HWND trayWindow = FindWindowW(L"Shell_TrayWnd", nullptr);
                if (!shellWindow || !IsWindow(shellWindow) ||
                    !trayWindow || !IsWindow(trayWindow)) {
                    Wh_Log(
                        L"Shell notify: Explorer/taskbar not ready after stabilization window; waiting for TaskbarCreated");
                    return 0;
                }

                g_firstShellRegistrationGateOpen = true;

                const bool shellReady = RegisterShellNotifications(
                    hWnd, L"first-delayed-post-Shell");
                const bool trayReady = UpdateTrayState();
                if (shellReady && trayReady) {
                    StopStartupRetryTimer(hWnd);
                } else {
                    StartStartupRetryTimer(hWnd, 1000);
                }
            } else if (wParam == TIMER_SHELL_COALESCE_ID) {
                StopShellCoalesceTimer(hWnd);
                UpdateTrayState();
            } else if (wParam == TIMER_DPI_REINSTALL_ID) {
                (void)StopTimer(hWnd, TIMER_DPI_REINSTALL_ID);

                if (!g_pendingDpiShellReinstall) {
                    return 0;
                }

                // Defer the one-shot reinstall while a Shell modal loop or a
                // drag gesture is active.
                if (g_shellModalDepth != 0 ||
                    (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
                    g_oleDragActive.load() || g_dropOverlayArmed.load()) {
                    (void)SetLoggedTimer(
                        hWnd, TIMER_DPI_REINSTALL_ID, DPI_REINSTALL_DELAY_MS);
                    return 0;
                }

                g_pendingDpiShellReinstall = false;

                if (g_iconVisible) {
                    HideDropOverlay();

                    if (Shell_NotifyIconW(NIM_DELETE, &g_nid)) {
                        g_iconVisible = false;
                        g_trayVersion4 = false;
                        InvalidateIconRectCache();
                        g_forceIconRegen = true;

                        Wh_Log(L"DPI: reinstalling tray icon after host DPI settle");
                        if (!UpdateTrayState()) {
                            Wh_Log(L"DPI: delayed tray icon reinstall failed");
                        }
                    } else {
                        Wh_Log(L"DPI: delayed NIM_DELETE failed: %lu",
                               GetLastError());
                    }
                }
            } else if (wParam == TIMER_DISPLAY_SETTLE_ID) {
                ++g_trayState.displaySettleAttempts;

                RECT iconRect = {};
                const bool haveRect = QueryTrayIconRect(hWnd, iconRect, true);

                if (haveRect) {
                    const bool stable =
                        g_trayState.displaySettleHasRect &&
                        EqualRect(&g_trayState.displaySettleLastRect, &iconRect);

                    if (!stable) {
                        g_trayState.displaySettleLastRect = iconRect;
                        g_trayState.displaySettleHasRect = true;
                        g_trayState.displaySettleProbedStableRect = false;
                    } else if (!g_trayState.displaySettleProbedStableRect) {
                        g_trayState.displaySettleProbedStableRect = true;

                        if (RefreshTrayGeometryFromRect(hWnd, iconRect, false)) {
                            g_forceIconRegen = true;
                            UpdateTrayState();
                            StopDisplaySettleTimer(hWnd);
                        }
                    }
                }

                if (g_trayState.displaySettleTimerActive &&
                    g_trayState.displaySettleAttempts >= DISPLAY_SETTLE_MAX_ATTEMPTS) {
                    // Final check catches a late DPI transition.
                    if (haveRect && RefreshTrayGeometryFromRect(hWnd, iconRect, false)) {
                        g_forceIconRegen = true;
                        UpdateTrayState();
                    }

                    StopDisplaySettleTimer(hWnd);
                }
            }
            return 0;

        case WM_SHELLNOTIFY: {
            PIDLIST_ABSOLUTE* pidls = nullptr;
            LONG eventId = 0;
            SetLastError(ERROR_SUCCESS);
            HANDLE changeLock = SHChangeNotification_Lock(
                reinterpret_cast<HANDLE>(wParam),
                static_cast<DWORD>(lParam),
                &pidls,
                &eventId);
            if (!changeLock) {
                Wh_Log(
                    L"Shell notify: SHChangeNotification_Lock failed: %lu",
                    GetLastError());
                return 0;
            }

            const LONG eventWithoutInterrupt = eventId & ~SHCNE_INTERRUPT;
            const bool ignoreEvent =
                eventWithoutInterrupt == SHCNE_EXTENDED_EVENT &&
                IsKnownIrrelevantExtendedEvent(
                    reinterpret_cast<const ITEMIDLIST* const*>(pidls));

            (void)SHChangeNotification_Unlock(changeLock);

            if (!ignoreEvent) {
                ArmShellCoalesceTimer(hWnd);
            }
            return 0;
        }

        case WM_USER_RECYCLE_WORK_COMPLETE:
            // Refresh after every async recycle operation, even a partial one.
            ArmShellCoalesceTimer(hWnd);

            // Complete a shutdown that was deferred while IFileOperation was active.
            if (g_shutdownRequested.load() && CanCloseTrayHost()) {
                (void)PostMessageW(hWnd, WM_CLOSE, 0, 0);
            }
            return 0;

        case WM_USER_SHUTDOWN:
            // EndMenu affects the calling thread's menu, so it runs here.
            if (EndMenu()) {
                Wh_Log(L"Shutdown: active tray menu cancelled");
            }

            if (!CanCloseTrayHost()) {
                Wh_Log(L"Shutdown: deferred while Shell UI or recycle worker is active");
                return 0;
            }

            (void)PostMessageW(hWnd, WM_CLOSE, 0, 0);
            return 0;

        case WM_CLOSE:
            if (!CanCloseTrayHost()) {
                return 0;
            }
            (void)DestroyWindow(hWnd);
            return 0;

        case WM_DESTROY:
            InterlockedExchangePointer((PVOID volatile*)&g_hWnd, NULL);

            (void)SetDragDropEnabled(hWnd, false);

            (void)StopTimer(hWnd, TIMER_CLICK_ID);
            (void)StopTimer(hWnd, TIMER_REFRESH_ID);
            StopStartupRetryTimer(hWnd);
            (void)StopTimer(hWnd, TIMER_DRAG_POLL_ID);
            StopShellCoalesceTimer(hWnd);
            (void)StopTimer(hWnd, TIMER_DISPLAY_SETTLE_ID);
            (void)StopTimer(hWnd, TIMER_DPI_REINSTALL_ID);
            (void)StopTimer(hWnd, TIMER_DPI_WATCH_ID);
            (void)StopTimer(hWnd, TIMER_SHELL_REGISTRATION_ID);
            g_pendingDpiShellReinstall = false;
            g_trayState.displaySettleTimerActive = false;
            g_suppressLeftActivationUntil = 0;
            g_oleDragActive.store(false);
            g_dropOverlayArmed.store(false);
            g_trayState.dragRectRefreshed = false;
            ResetChevronDragTracking();
            g_trayState.oleReleaseDeadline = 0;

            (void)UnregisterShellNotifications(L"host-WM_DESTROY");
            if (g_iconVisible) {
                (void)Shell_NotifyIconW(NIM_DELETE, &g_nid);
                g_iconVisible = false;
            }
            g_hCurrentIcon.reset();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

DWORD WINAPI TrayThreadProc(LPVOID) {
    const HINSTANCE hInstance = g_hThisModule;

    g_firstShellRegistrationGateOpen = false;
    g_shellRegistrationRefreshPending = false;

    ThreadDpiAwarenessGuard dpiAwareness;

    OleInitGuard oleInit;
    if (!oleInit) {
        Wh_Log(L"D&D: OleInitialize failed: 0x%08X", oleInit.GetResult());
        return 0;
    }
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = TRAY_WINDOW_CLASS;
    if (!RegisterClassW(&wc)) {
        Wh_Log(L"Tray: host window class registration failed: %lu",
               GetLastError());
        return 0;
    }

    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    HWND hWndNew = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        TRAY_WINDOW_CLASS,
        L"WindhawkRecycleTrayWindow",
        WS_POPUP,
        0, 0, 0, 0,
        NULL, NULL, hInstance, NULL);
    if (!hWndNew) {
        Wh_Log(L"Tray: Failed to create host window: %lu", GetLastError());
        (void)UnregisterClassW(TRAY_WINDOW_CLASS, hInstance);
        return 0;
    }

    (void)SetLayeredWindowAttributes(hWndNew, 0, 1, LWA_ALPHA);

    if (!ChangeWindowMessageFilterEx(
            hWndNew, WM_SHELLNOTIFY, MSGFLT_ALLOW, nullptr)) {
        Wh_Log(L"Shell notify: ChangeWindowMessageFilterEx failed: %lu",
               GetLastError());
    }

    if (g_wmTaskbarCreated &&
        !ChangeWindowMessageFilterEx(
            hWndNew, g_wmTaskbarCreated, MSGFLT_ALLOW, nullptr)) {
        Wh_Log(L"Tray: TaskbarCreated message filter failed: %lu",
               GetLastError());
    }

    InterlockedExchangePointer((PVOID volatile*)&g_hWnd, (PVOID)hWndNew);

    if (g_shutdownRequested.load()) {
        (void)DestroyWindow(hWndNew);
        (void)UnregisterClassW(TRAY_WINDOW_CLASS, hInstance);
        return 0;
    }

    WNDCLASSW wcOverlay = {0};
    wcOverlay.style = CS_DBLCLKS;
    wcOverlay.lpfnWndProc = OverlayWndProc;
    wcOverlay.hInstance = hInstance;
    wcOverlay.hCursor = LoadCursor(NULL, IDC_ARROW);
    wcOverlay.lpszClassName = DROP_OVERLAY_CLASS;
    if (!RegisterClassW(&wcOverlay)) {
        Wh_Log(L"DPI: overlay window class registration failed: %lu", GetLastError());
        (void)DestroyWindow(hWndNew);
        (void)UnregisterClassW(TRAY_WINDOW_CLASS, hInstance);
        return 0;
    }

    g_hOverlayWnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        DROP_OVERLAY_CLASS, L"", WS_POPUP,
        0, 0, 0, 0, NULL, NULL, hInstance, NULL);

    if (g_hOverlayWnd) {
        SetLayeredWindowAttributes(g_hOverlayWnd, 0, 1, LWA_ALPHA);
    } else {
        Wh_Log(L"DPI: reference overlay creation failed: %lu", GetLastError());
    }

    g_nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_nid.hWnd = hWndNew;
    g_nid.uID = TRAY_ICON_ID;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    SetTrayIdentity(true);
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.uVersion = NOTIFYICON_VERSION_4;

    // The first SHChangeNotifyRegister call is delayed until Shell/taskbar stabilize.
    (void)SetLoggedTimer(
        hWndNew, TIMER_SHELL_REGISTRATION_ID,
        SHELL_REGISTRATION_DELAY_MS);

    (void)SetLoggedTimer(hWndNew, TIMER_REFRESH_ID, kFallbackTimerSeconds * 1000);
    (void)SetLoggedTimer(hWndNew, TIMER_DPI_WATCH_ID, DPI_WATCH_INTERVAL_MS);
    (void)SetDragDropEnabled(hWndNew, true);
    const bool trayReady = UpdateTrayState();

    if (!trayReady || !g_shellNotifyLock) {
        StartStartupRetryTimer(hWndNew, 1000);
    }

    MSG msg;
    for (;;) {
        const BOOL result = GetMessageW(&msg, NULL, 0, 0);
        if (result <= 0) {
            if (result == -1) {
                Wh_Log(L"GetMessageW failed: %lu", GetLastError());
            }
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_iconVisible) {
        (void)Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_iconVisible = false;
    }

    (void)UnregisterShellNotifications(L"message-loop-exit");
    (void)SetDragDropEnabled(hWndNew, false);
    ShutdownRecycleWorkerOnTrayThread();
    ShutdownTrayUiAutomation();
    g_hCurrentIcon.reset();

    if (g_hOverlayWnd) {
        DestroyWindow(g_hOverlayWnd);
        g_hOverlayWnd = NULL;
    }

    UnregisterClassW(DROP_OVERLAY_CLASS, hInstance);
    UnregisterClassW(TRAY_WINDOW_CLASS, hInstance);

    return 0;
}

// Windhawk tool callbacks
BOOL WhTool_ModInit() {
    g_shutdownRequested.store(false);

    if (!InitializeThisModuleHandle()) {
        Wh_Log(L"Failed to resolve the mod module handle: %lu", GetLastError());
        return FALSE;
    }

    // Dedicated UI/tray thread; the recycle worker is created lazily on first drop.
    g_hThread = CreateThread(NULL, 0, TrayThreadProc, NULL, 0, NULL);
    if (!g_hThread) {
        Wh_Log(L"CreateThread failed");
        return FALSE;
    }

    return TRUE;
}

void WhTool_ModUninit() {
    g_shutdownRequested.store(true);

    HWND hWnd = GetSafeHwnd();
    if (hWnd) {
        (void)PostMessageW(hWnd, WM_USER_SHUTDOWN, 0, 0);
    }

    if (g_hThread) {
        const DWORD waitResult = WaitForSingleObject(
            g_hThread, TOOL_THREAD_SHUTDOWN_TIMEOUT_MS);
        CloseHandle(g_hThread);
        g_hThread = NULL;
        if (waitResult != WAIT_OBJECT_0) {
            Wh_Log(L"Shutdown: tray thread did not exit cleanly (%lu); process exit will complete teardown",
                   waitResult);
            return;
        }
    }

    ShutdownGdiplusIfInitialized();
}

////////////////////////////////////////////////////////////////////////////////
// Windhawk tool mod implementation for mods which don't need to inject to other
// processes or hook other functions. Context:
// https://github.com/ramensoftware/windhawk/wiki/Mods-as-tools:-Running-mods-in-a-dedicated-process
//
// The mod will load and run in a dedicated windhawk.exe process.

bool g_isToolModProcessLauncher;
HANDLE g_toolModProcessMutex;

void WINAPI EntryPoint_Hook() {
    Wh_Log(L">");
    ExitThread(0);
}

BOOL Wh_ModInit() {
    DWORD sessionId;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) &&
        sessionId == 0) {
        return FALSE;
    }

    bool isExcluded = false;
    bool isToolModProcess = false;
    bool isCurrentToolModProcess = false;
    int argc;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLine(), &argc);
    if (!argv) {
        Wh_Log(L"CommandLineToArgvW failed");
        return FALSE;
    }

    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-service") == 0 ||
            wcscmp(argv[i], L"-service-start") == 0 ||
            wcscmp(argv[i], L"-service-stop") == 0) {
            isExcluded = true;
            break;
        }
    }

    for (int i = 1; i < argc - 1; i++) {
        if (wcscmp(argv[i], L"-tool-mod") == 0) {
            isToolModProcess = true;
            if (wcscmp(argv[i + 1], WH_MOD_ID) == 0) {
                isCurrentToolModProcess = true;
            }
            break;
        }
    }

    LocalFree(argv);

    if (isExcluded) {
        return FALSE;
    }

    if (isCurrentToolModProcess) {
        g_toolModProcessMutex =
            CreateMutex(nullptr, TRUE, L"windhawk-tool-mod_" WH_MOD_ID);
        if (!g_toolModProcessMutex) {
            Wh_Log(L"CreateMutex failed");
            ExitProcess(1);
        }

        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            Wh_Log(L"Tool mod already running (%s)", WH_MOD_ID);
            ExitProcess(1);
        }

        if (!WhTool_ModInit()) {
            ExitProcess(1);
        }

        IMAGE_DOS_HEADER* dosHeader =
            (IMAGE_DOS_HEADER*)GetModuleHandle(nullptr);
        IMAGE_NT_HEADERS* ntHeaders =
            (IMAGE_NT_HEADERS*)((BYTE*)dosHeader + dosHeader->e_lfanew);

        DWORD entryPointRVA = ntHeaders->OptionalHeader.AddressOfEntryPoint;
        void* entryPoint = (BYTE*)dosHeader + entryPointRVA;

        Wh_SetFunctionHook(entryPoint, (void*)EntryPoint_Hook, nullptr);
        return TRUE;
    }

    if (isToolModProcess) {
        return FALSE;
    }

    g_isToolModProcessLauncher = true;
    return TRUE;
}

void Wh_ModAfterInit() {
    if (!g_isToolModProcessLauncher) {
        return;
    }

    WCHAR currentProcessPath[MAX_PATH];
    switch (GetModuleFileName(nullptr, currentProcessPath,
                              ARRAYSIZE(currentProcessPath))) {
        case 0:
        case ARRAYSIZE(currentProcessPath):
            Wh_Log(L"GetModuleFileName failed");
            return;
    }

    WCHAR
    commandLine[MAX_PATH + 2 +
                (sizeof(L" -tool-mod \"" WH_MOD_ID "\"") / sizeof(WCHAR)) - 1];
    swprintf_s(commandLine, L"\"%s\" -tool-mod \"%s\"", currentProcessPath,
               WH_MOD_ID);

    HMODULE kernelModule = GetModuleHandle(L"kernelbase.dll");
    if (!kernelModule) {
        kernelModule = GetModuleHandle(L"kernel32.dll");
        if (!kernelModule) {
            Wh_Log(L"No kernelbase.dll/kernel32.dll");
            return;
        }
    }

    using CreateProcessInternalW_t = BOOL(WINAPI*)(
        HANDLE hUserToken, LPCWSTR lpApplicationName, LPWSTR lpCommandLine,
        LPSECURITY_ATTRIBUTES lpProcessAttributes,
        LPSECURITY_ATTRIBUTES lpThreadAttributes, WINBOOL bInheritHandles,
        DWORD dwCreationFlags, LPVOID lpEnvironment, LPCWSTR lpCurrentDirectory,
        LPSTARTUPINFOW lpStartupInfo,
        LPPROCESS_INFORMATION lpProcessInformation,
        PHANDLE hRestrictedUserToken);
    CreateProcessInternalW_t pCreateProcessInternalW =
        (CreateProcessInternalW_t)GetProcAddress(kernelModule,
                                                 "CreateProcessInternalW");
    if (!pCreateProcessInternalW) {
        Wh_Log(L"No CreateProcessInternalW");
        return;
    }

    STARTUPINFO si{
        .cb = sizeof(STARTUPINFO),
        .dwFlags = STARTF_FORCEOFFFEEDBACK,
    };
    PROCESS_INFORMATION pi;
    if (!pCreateProcessInternalW(nullptr, currentProcessPath, commandLine,
                                 nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS,
                                 nullptr, nullptr, &si, &pi, nullptr)) {
        Wh_Log(L"CreateProcess failed");
        return;
    }

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
}

void Wh_ModUninit() {
    if (g_isToolModProcessLauncher) {
        return;
    }

    WhTool_ModUninit();
    ExitProcess(0);
}