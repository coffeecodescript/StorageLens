#include <windows.h>
#include <d3d11.h>
#include <tchar.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <thread>
#include <atomic>
#include <string>
#include <functional>
#include <shobjidl.h>
#include <shellapi.h>
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>
#include "Utils.h"
#include "Scanner.h"
#include "Treemap.h"
#include "Uninstaller.h"
#include "TempScanner.h"

static ID3D11Device*            g_pd3dDevice = nullptr;
static ID3D11DeviceContext*     g_pd3dDeviceContext = nullptr;
static IDXGISwapChain*          g_pSwapChain = nullptr;
static ID3D11RenderTargetView*  g_mainRenderTargetView = nullptr;
static std::function<void()>    g_renderFrame;
static bool                     g_inSizeMove = false;

bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
void CreateRenderTarget();
void CleanupRenderTarget();
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

struct ToastMessage {
    std::string text;
    float timer = 0.0f;
    ImVec4 color{};
} currentToast;

static void ShowToast(const std::string& msg, ImVec4 col) {
    currentToast.text = msg;
    currentToast.timer = 3.5f;
    currentToast.color = col;
}

static void RenderToast() {
    if (currentToast.timer <= 0.0f) return;

    currentToast.timer -= ImGui::GetIO().DeltaTime;
    ImGuiWindowFlags toastFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration |
                                  ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                  ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings;
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImVec2 padding(25.0f, 25.0f);
    ImVec2 windowPos(ImGui::GetIO().DisplaySize.x - padding.x, ImGui::GetIO().DisplaySize.y - padding.y);
    ImGui::SetNextWindowPos(windowPos, ImGuiCond_Always, ImVec2(1.0f, 1.0f));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.12f, 0.12f, 0.14f, 1.0f));
    ImGui::Begin("##Toast", nullptr, toastFlags);
    ImGui::TextColored(currentToast.color, "%s", currentToast.text.c_str());
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

static bool RelaunchAsAdmin() {
    WCHAR exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return false;
    HINSTANCE res = ShellExecuteW(nullptr, L"runas", exePath, nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(res) > 32;
}

static bool QueryServiceIsDisabled(LPCWSTR serviceName) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;

    SC_HANDLE svc = OpenServiceW(scm, serviceName, SERVICE_QUERY_CONFIG);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }

    DWORD bytesNeeded = 0;
    QueryServiceConfigW(svc, nullptr, 0, &bytesNeeded);
    bool isDisabled = false;
    if (bytesNeeded > 0) {
        std::vector<BYTE> buf(bytesNeeded);
        LPQUERY_SERVICE_CONFIGW cfg = reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(buf.data());
        if (QueryServiceConfigW(svc, cfg, bytesNeeded, &bytesNeeded)) {
            isDisabled = (cfg->dwStartType == SERVICE_DISABLED);
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return isDisabled;
}

static bool SetServiceDisabledState(LPCWSTR serviceName, bool disable, DWORD& outError) {
    outError = 0;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        outError = GetLastError();
        return false;
    }

    DWORD access = SERVICE_CHANGE_CONFIG | SERVICE_STOP | SERVICE_START | SERVICE_QUERY_STATUS;
    SC_HANDLE svc = OpenServiceW(scm, serviceName, access);
    if (!svc) {
        outError = GetLastError();
        CloseServiceHandle(scm);
        return false;
    }

    bool ok = true;
    if (disable) {
        SERVICE_STATUS status{};
        ControlService(svc, SERVICE_CONTROL_STOP, &status);
        if (!ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_DISABLED, SERVICE_NO_CHANGE,
                                  nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
            outError = GetLastError();
            ok = false;
        }
    } else {
        if (!ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE,
                                  nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
            outError = GetLastError();
            ok = false;
        } else {
            StartServiceW(svc, 0, nullptr);
        }
    }

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

static bool QueryRegistryDwordEquals(HKEY root, LPCWSTR subKey, LPCWSTR valueName, DWORD expected) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val = 0;
    DWORD size = sizeof(DWORD);
    DWORD type = 0;
    bool matches = (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size) == ERROR_SUCCESS &&
                    type == REG_DWORD && val == expected);
    RegCloseKey(hKey);
    return matches;
}

static bool SetRegistryPolicyDword(HKEY root, LPCWSTR subKey, LPCWSTR valueName, bool enableValue, DWORD valueToWrite, DWORD& outError) {
    outError = 0;
    if (enableValue) {
        HKEY hKey = nullptr;
        LONG res = RegCreateKeyExW(root, subKey, 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
        if (res != ERROR_SUCCESS) {
            outError = static_cast<DWORD>(res);
            return false;
        }
        res = RegSetValueExW(hKey, valueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&valueToWrite), sizeof(DWORD));
        RegCloseKey(hKey);
        if (res != ERROR_SUCCESS) {
            outError = static_cast<DWORD>(res);
            return false;
        }
        return true;
    } else {
        HKEY hKey = nullptr;
        LONG res = RegOpenKeyExW(root, subKey, 0, KEY_SET_VALUE, &hKey);
        if (res == ERROR_FILE_NOT_FOUND) return true;
        if (res != ERROR_SUCCESS) {
            outError = static_cast<DWORD>(res);
            return false;
        }
        res = RegDeleteValueW(hKey, valueName);
        RegCloseKey(hKey);
        if (res == ERROR_FILE_NOT_FOUND || res == ERROR_SUCCESS) {
            return true;
        }
        outError = static_cast<DWORD>(res);
        return false;
    }
}

static std::string FormatWin32ErrorShort(DWORD err) {
    if (err == ERROR_ACCESS_DENIED) {
        return "Access denied (relaunch as Administrator)";
    }
    return "Error code " + std::to_string(err);
}

static bool ContainsCaseInsensitive(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
    return it != haystack.end();
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow)
{
    WNDCLASSEXW wc = { sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, hInstance, nullptr, nullptr, nullptr, nullptr, L"StorageLensClass", nullptr };
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowW(wc.lpszClassName, L"StorageLens - Storage & System Optimizer", WS_OVERLAPPEDWINDOW, 100, 100, 1280, 800, nullptr, nullptr, wc.hInstance, nullptr);

    if (!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    ::ShowWindow(hwnd, nCmdShow);
    ::UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    const char* interFontPath = "C:\\Windows\\Fonts\\Inter-Regular.ttf";
    if (GetFileAttributesA(interFontPath) == INVALID_FILE_ATTRIBUTES)
        interFontPath = "C:\\Windows\\Fonts\\Inter.ttf";
    if (GetFileAttributesA(interFontPath) == INVALID_FILE_ATTRIBUTES)
        interFontPath = "C:\\Windows\\Fonts\\segoeui.ttf";

    ImFont* fontRegular = nullptr;
    ImFont* fontHeader = nullptr;
    if (GetFileAttributesA(interFontPath) != INVALID_FILE_ATTRIBUTES) {
        fontRegular = io.Fonts->AddFontFromFileTTF(interFontPath, 17.0f);
        fontHeader = io.Fonts->AddFontFromFileTTF(interFontPath, 22.0f);
    }
    if (!fontRegular) fontRegular = io.Fonts->AddFontDefault();
    if (!fontHeader) fontHeader = fontRegular;

    io.FontDefault = fontRegular;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    HRESULT comInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool comInitialized = SUCCEEDED(comInit) || comInit == RPC_E_CHANGED_MODE;

    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark();

    style.WindowRounding = 0.0f;
    style.ChildRounding = 0.0f;
    style.FrameRounding = 2.0f;
    style.WindowPadding = ImVec2(10.0f, 10.0f);
    style.FramePadding = ImVec2(4.0f, 3.0f);
    style.ItemSpacing = ImVec2(8.0f, 4.0f);
    style.CellPadding = ImVec2(4.0f, 4.0f);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_WindowBg] = ImVec4(0.12f, 0.12f, 0.13f, 1.0f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.12f, 0.12f, 0.13f, 1.0f);
    colors[ImGuiCol_Border] = ImVec4(0.30f, 0.30f, 0.35f, 0.5f);
    colors[ImGuiCol_TableHeaderBg] = ImVec4(0.12f, 0.12f, 0.13f, 1.0f);
    colors[ImGuiCol_TableBorderStrong] = ImVec4(0.2f, 0.2f, 0.23f, 1.0f);
    colors[ImGuiCol_TableRowBg] = ImVec4(0.12f, 0.12f, 0.13f, 1.0f);
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(0.15f, 0.15f, 0.16f, 1.0f);

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    const bool isAdmin = IsRunningAsAdmin();
    ImVec4 clear_color = ImVec4(0.10f, 0.10f, 0.12f, 1.00f);

    enum class AppState { Home, ScanResult, Debloater, TempCache };
    AppState currentView = AppState::Home;

    auto DrawSidebarButton = [&](const char* label, bool active, int iconType) {
        ImGui::PushStyleColor(ImGuiCol_Button, active ? ImVec4(0.18f, 0.30f, 0.50f, 1.00f) : ImVec4(0.15f, 0.15f, 0.17f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, active ? ImVec4(0.22f, 0.36f, 0.58f, 1.00f) : ImVec4(0.22f, 0.22f, 0.25f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, active ? ImVec4(0.14f, 0.24f, 0.42f, 1.00f) : ImVec4(0.28f, 0.28f, 0.30f, 1.00f));

        bool clicked = ImGui::Button(label, ImVec2(-1, 35));

        if (iconType == 5) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 min = ImGui::GetItemRectMin();
            ImVec2 boxMin(min.x + 8.0f, min.y + 9.0f);
            ImVec2 boxMax(min.x + 20.0f, min.y + 21.0f);
            dl->AddRectFilled(boxMin, boxMax, active ? IM_COL32(255, 180, 80, 255) : IM_COL32(120, 120, 130, 255), 3.0f);
            dl->AddRect(boxMin, boxMax, IM_COL32(255, 255, 255, 120), 2.0f);
        }

        ImGui::PopStyleColor(3);
        return clicked;
    };

    size_t totalFilesFound = 0;
    bool scanFailed = false;
    DWORD scanErrorCode = 0;
    bool quickScanActive = false;
    std::atomic<bool> scanInProgress(false);
    std::atomic<bool> scanResultSuccess(false);
    std::atomic<bool> scanCancelRequested(false);
    std::thread scanThread;

    MFTScanner driveScanner;
    TreemapRenderer treemap;
    AppScanner appScanner;
    TempCacheScanner tempScanner;

    enum class TempOpKind { None, Scan, DeleteAll, DeleteSingle };
    std::atomic<bool> tempOpInProgress(false);
    std::thread tempThread;
    TempOpKind tempOpKind = TempOpKind::None;
    size_t tempOpDeletedCount = 0;
    bool tempOpSingleSuccess = false;

    auto StartTempOp = [&](TempOpKind kind, size_t singleIdx = 0) {
        if (tempOpInProgress.load() || tempThread.joinable()) return;
        if (currentView == AppState::TempCache) {
            treemap.ResetView();
        }
        tempOpKind = kind;
        tempOpInProgress = true;
        tempThread = std::thread([&, kind, singleIdx]() {
            if (kind == TempOpKind::Scan) {
                tempScanner.ScanSystemJunk();
            } else if (kind == TempOpKind::DeleteAll) {
                tempOpDeletedCount = tempScanner.DeleteSelectedJunk();
            } else if (kind == TempOpKind::DeleteSingle) {
                tempOpSingleSuccess = tempScanner.DeleteSingleItem(singleIdx);
            }
            tempOpInProgress = false;
        });
    };

    bool diagDisabled = QueryServiceIsDisabled(L"DiagTrack");
    bool edgeDisabled = QueryRegistryDwordEquals(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Edge", L"MetricsReportingEnabled", 0);
    bool webSearchDisabled = QueryRegistryDwordEquals(HKEY_CURRENT_USER, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Explorer", L"DisableSearchBoxSuggestions", 1);

    char appSearchBuf[128] = "";

    float totalDriveGB = 0.0f;
    float freeDriveGB = 0.0f;
    float usedDriveGB = 0.0f;
    float fill_percentage = 0.0f;
    ULONGLONG lastDiskPollTick = 0;

    auto RefreshDiskSidebarMetrics = [&]() {
        ULARGE_INTEGER freeBytes{}, totalBytes{}, totalFreeBytes{};
        if (GetDiskFreeSpaceExW(L"C:\\", &freeBytes, &totalBytes, &totalFreeBytes) && totalBytes.QuadPart > 0) {
            totalDriveGB = static_cast<float>(totalBytes.QuadPart / (1024.0 * 1024.0 * 1024.0));
            freeDriveGB = static_cast<float>(totalFreeBytes.QuadPart / (1024.0 * 1024.0 * 1024.0));
            usedDriveGB = totalDriveGB - freeDriveGB;
            fill_percentage = std::clamp(usedDriveGB / totalDriveGB, 0.0f, 1.0f);
        }
    };
    RefreshDiskSidebarMetrics();

    bool done = false;
    auto renderFrame = [&]() {
        static bool isRendering = false;
        if (isRendering || !g_pd3dDevice || !g_pd3dDeviceContext || !g_pSwapChain || !g_mainRenderTargetView)
            return;
        if (::IsIconic(hwnd))
            return;

        isRendering = true;

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        // Main Application Window (Borderless, Fullscreen)
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));

        ImGui::Begin("StorageLens Main", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleVar();

        // Left Sidebar (Fixed Width: 240px)
        ImGui::BeginChild("Sidebar", ImVec2(240, 0), true, ImGuiWindowFlags_NoScrollbar);

        ImGui::Dummy(ImVec2(0, 10));

        const bool scanningNow = scanInProgress.load();
        ImGui::BeginDisabled(scanningNow);

        bool fullScanClicked = DrawSidebarButton(
            scanningNow ? "Scanning..." : "Full Scan Windows",
            scanningNow || (currentView == AppState::ScanResult && !quickScanActive),
            1);
        if (fullScanClicked && !scanningNow && !scanThread.joinable()) {
            currentView = AppState::Home;
            quickScanActive = false;
            treemap.ResetView();
            scanCancelRequested = false;
            scanInProgress = true;
            scanThread = std::thread([&]() {
                scanResultSuccess = driveScanner.ScanDriveC(&scanCancelRequested);
                scanInProgress = false;
            });
        }

        ImGui::Dummy(ImVec2(0, 5));
        if (DrawSidebarButton("Quick Scan", currentView == AppState::ScanResult && quickScanActive, 2)) {
            IFileDialog* pfd = nullptr;
            if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd)))) {
                DWORD dwOptions = 0;
                if (SUCCEEDED(pfd->GetOptions(&dwOptions))) {
                    pfd->SetOptions(dwOptions | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
                }
                if (SUCCEEDED(pfd->Show(hwnd))) {
                    IShellItem* psi = nullptr;
                    if (SUCCEEDED(pfd->GetResult(&psi))) {
                        PWSTR pszFilePath = nullptr;
                        if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &pszFilePath))) {
                            std::wstring selectedPath = pszFilePath;
                            CoTaskMemFree(pszFilePath);

                            if (!scanThread.joinable()) {
                                currentView = AppState::Home;
                                quickScanActive = true;
                                treemap.ResetView();
                                scanCancelRequested = false;
                                scanInProgress = true;
                                scanThread = std::thread([&, selectedPath]() {
                                    scanResultSuccess = driveScanner.ScanSpecificFolder(selectedPath, &scanCancelRequested);
                                    scanInProgress = false;
                                });
                            }
                        }
                        psi->Release();
                    }
                }
                pfd->Release();
            }
        }
        ImGui::EndDisabled();

        ImGui::Dummy(ImVec2(0, 5));
        if (DrawSidebarButton("Remove Bloatware", currentView == AppState::Debloater, 3)) {
            currentView = AppState::Debloater;
            treemap.ResetView();
            appScanner.ScanRegistry();
            diagDisabled = QueryServiceIsDisabled(L"DiagTrack");
            edgeDisabled = QueryRegistryDwordEquals(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Edge", L"MetricsReportingEnabled", 0);
            webSearchDisabled = QueryRegistryDwordEquals(HKEY_CURRENT_USER, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Explorer", L"DisableSearchBoxSuggestions", 1);
        }
        ImGui::Dummy(ImVec2(0, 5));
        if (DrawSidebarButton("Junk Cleaner", currentView == AppState::TempCache, 5)) {
            currentView = AppState::TempCache;
            treemap.ResetView();
            StartTempOp(TempOpKind::Scan);
        }

        ImGui::Dummy(ImVec2(0, 5));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 10));

        ImGui::SetWindowFontScale(0.85f);
        ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "CURRENT SELECTION");
        ImGui::SetWindowFontScale(1.0f);
        ImGui::Dummy(ImVec2(0, 5));

        if (treemap.selectedNode) {
            std::string selName = ToUTF8(treemap.selectedNode->name);
            if (selName.length() > 26) selName = selName.substr(0, 23) + "...";

            ImGui::Text("%s", selName.c_str());
            ImGui::TextDisabled("Size: %s", treemap.FormatSize(treemap.selectedNode->size).c_str());
            ImGui::Dummy(ImVec2(0, 8));

            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.5f, 0.9f, 1.0f));
            if (ImGui::Button("Reveal in Folder", ImVec2(-1, 30))) {
                std::wstring fullPath = treemap.selectedNode->GetFullPath();
                if (!fullPath.empty()) {
                    std::wstring args = L"/select,\"" + fullPath + L"\"";
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
                }
            }
            ImGui::PopStyleColor();
        } else {
            ImGui::TextDisabled("No file selected.");
            ImGui::TextDisabled("Left-click a block to select.");
            ImGui::Dummy(ImVec2(0, 31));
        }

        ImGui::Dummy(ImVec2(0, 5));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 10));

        // Disk Storage Overview Section
        ImGui::SetWindowFontScale(0.85f);
        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "DISK STORAGE (C:)");
        ImGui::SetWindowFontScale(1.0f);
        ImGui::Dummy(ImVec2(0, 10));

        ImGui::Text("Total:   %.2f GB", totalDriveGB);
        ImGui::Text("Used:    %.2f GB", usedDriveGB);
        ImGui::TextColored(ImVec4(0.2f, 0.8f, 0.2f, 1.0f), "Free:    %.2f GB", freeDriveGB);

        // Radial Gauge Rendering
        ImGui::Dummy(ImVec2(0, 15));
        ImDrawList* sideDrawList = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        float radius = 35.0f;
        float thickness = 6.0f;
        ImVec2 center = ImVec2(p.x + radius + 20, p.y + radius);

        sideDrawList->AddCircle(center, radius, IM_COL32(40, 40, 45, 255), 32, thickness);

        float angle_start = -1.5708f;
        float angle_end = angle_start + (3.14159f * 2.0f * fill_percentage);
        sideDrawList->PathArcTo(center, radius, angle_start, angle_end, 32);

        ImU32 gaugeColor = (fill_percentage > 0.90f) ? IM_COL32(230, 80, 80, 255) : IM_COL32(41, 121, 255, 255);
        sideDrawList->PathStroke(gaugeColor, false, thickness);

        char perc_text[16];
        std::snprintf(perc_text, sizeof(perc_text), "%.0f%%", fill_percentage * 100.0f);
        ImVec2 text_size = ImGui::CalcTextSize(perc_text);
        sideDrawList->AddText(ImVec2(center.x - (text_size.x / 2), center.y - (text_size.y / 2)), IM_COL32(255, 255, 255, 255), perc_text);

        ImGui::Dummy(ImVec2(0, radius * 2 + 10));

        ImGui::Dummy(ImVec2(0, 15));
        ImGui::Separator();
        ImGui::Dummy(ImVec2(0, 10));
        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "FILE TYPES");
        ImGui::Dummy(ImVec2(0, 5));

        auto DrawLegendItem = [&](const char* label, FileCategory cat) {
            ImU32 col = treemap.GetCategoryColor(cat, false);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 cur = ImGui::GetCursorScreenPos();
            float markerX = std::floor(cur.x + 3.5f);
            float markerY = std::floor(cur.y + 3.5f);
            ImDrawListFlags drawFlags = dl->Flags;
            dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
            dl->AddRectFilled(ImVec2(markerX, markerY), ImVec2(markerX + 10.0f, markerY + 10.0f), col, 0.0f);
            dl->Flags = drawFlags;
            ImGui::SetCursorScreenPos(ImVec2(cur.x + 20, cur.y));

            if (ImGui::Selectable(label, treemap.activeFilter == cat, 0, ImVec2(90, 20))) {
                treemap.activeFilter = (treemap.activeFilter == cat) ? FileCategory::Folder : cat;
            }
        };

        ImGui::BeginGroup();
        DrawLegendItem("Video", FileCategory::Video);
        DrawLegendItem("Doc", FileCategory::Document);
        DrawLegendItem("Archive", FileCategory::Archive);
        DrawLegendItem("Temp", FileCategory::Temporary);
        ImGui::EndGroup();

        ImGui::SameLine();

        ImGui::BeginGroup();
        DrawLegendItem("Image", FileCategory::Image);
        DrawLegendItem("Dev", FileCategory::Developer);
        DrawLegendItem("Other", FileCategory::Other);
        ImGui::EndGroup();

        ImGui::EndChild();

        ImGui::SameLine(0, 0);

        // Main Canvas Viewport
        ImGui::BeginChild("MainCanvas", ImVec2(0, 0), false);
        ImGui::Dummy(ImVec2(20, 20));

        if (currentView == AppState::Home) {
            ImGui::PushFont(fontHeader);
            ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.0f), "Welcome to StorageLens");
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, 8));
            if (scanInProgress.load()) {
                ImGui::TextColored(ImVec4(0.3f, 0.7f, 1.0f, 1.0f), "Scanning drive/folder in background... Please wait.");
            } else {
                ImGui::Text("Click 'Full Scan Windows' to index C:\\ via the NTFS MFT, or 'Quick Scan' to inspect any folder.");
            }
            ImGui::Dummy(ImVec2(0, 12));
            if (isAdmin) {
                ImGui::TextColored(ImVec4(0.2f, 0.85f, 0.4f, 1.0f), "Privilege Status: Running as Administrator (Full MFT & System Controls enabled)");
            } else {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "Privilege Status: Standard User (Administrator required for Full Scan & system policies)");
                ImGui::Dummy(ImVec2(0, 6));
                if (ImGui::Button("Relaunch as Administrator", ImVec2(220, 32))) {
                    if (RelaunchAsAdmin()) {
                        done = true;
                    } else {
                        ShowToast("Elevation cancelled or failed", ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    }
                }
            }
        }
        else if (currentView == AppState::ScanResult) {
            if (scanFailed) {
                ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "SCAN FAILED (%s)", FormatWin32ErrorShort(scanErrorCode).c_str());
                ImGui::Text("Reading the raw C:\\ NTFS MFT requires Administrator privileges.");
                if (!isAdmin) {
                    ImGui::Dummy(ImVec2(0, 10));
                    if (ImGui::Button("Relaunch as Administrator", ImVec2(220, 32))) {
                        if (RelaunchAsAdmin()) {
                            done = true;
                        } else {
                            ShowToast("Elevation cancelled or failed", ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                        }
                    }
                }
            } else {
                ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.2f, 1.0f), "SCAN COMPLETE");
                ImGui::SameLine();
                std::string rootLabel = ToUTF8(driveScanner.scannedRootLabel);
                ImGui::Text("- Indexed %zu files in %s (%s)",
                    totalFilesFound,
                    rootLabel.c_str(),
                    driveScanner.rootNode ? FormatSize(driveScanner.rootNode->size).c_str() : "0 B");

                bool atRoot = (!treemap.currentRoot || treemap.currentRoot == driveScanner.rootNode || !treemap.currentRoot->parent);
                ImGui::BeginDisabled(atRoot);
                if (ImGui::Button("Up Folder", ImVec2(90, 24))) {
                    if (treemap.currentRoot && treemap.currentRoot->parent) {
                        treemap.currentRoot = treemap.currentRoot->parent;
                        treemap.selectedNode = treemap.currentRoot;
                    }
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::BeginDisabled(treemap.currentRoot == driveScanner.rootNode);
                if (ImGui::Button("Root", ImVec2(60, 24))) {
                    treemap.currentRoot = driveScanner.rootNode;
                    treemap.selectedNode = nullptr;
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::Checkbox("Balanced (Log) Scale", &treemap.useLogScale);
                if (treemap.currentRoot) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("| Viewing: %s", ToUTF8(treemap.currentRoot->GetFullPath()).c_str());
                }

                ImGui::Dummy(ImVec2(0, 6));

                ImDrawList* draw_list = ImGui::GetWindowDrawList();
                ImVec2 canvas_p0 = ImGui::GetCursorScreenPos();
                ImVec2 canvas_size = ImGui::GetContentRegionAvail();
                ImVec2 canvas_p1 = ImVec2(canvas_p0.x + canvas_size.x - 10.0f, canvas_p0.y + canvas_size.y - 10.0f);

                if (driveScanner.rootNode && canvas_p1.x > canvas_p0.x && canvas_p1.y > canvas_p0.y) {
                    treemap.Draw(draw_list, driveScanner.rootNode, canvas_p0, canvas_p1);
                }
            }
        }
        else if (currentView == AppState::Debloater) {
            ImGui::TextColored(ImVec4(0.2f, 0.6f, 1.0f, 1.0f), "System Optimization & Uninstaller");
            ImGui::Dummy(ImVec2(0, 10));

            if (ImGui::BeginTabBar("DebloatTabs")) {
                if (ImGui::BeginTabItem("Installed Applications")) {
                    ImGui::Dummy(ImVec2(0, 6));
                    ImGui::SetNextItemWidth(300.0f);
                    ImGui::InputTextWithHint("##AppSearch", "Filter by name or publisher...", appSearchBuf, sizeof(appSearchBuf));
                    ImGui::SameLine();
                    if (ImGui::Button("Refresh List", ImVec2(110, 24))) {
                        appScanner.ScanRegistry();
                        ShowToast("Refreshed installed applications", ImVec4(0.4f, 0.8f, 1.0f, 1.0f));
                    }
                    ImGui::Dummy(ImVec2(0, 6));

                    std::string filterStr(appSearchBuf);
                    float remainingHeight = ImGui::GetContentRegionAvail().y;
                    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(16.0f, 12.0f));
                    if (ImGui::BeginTable("AppsTable", 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY, ImVec2(0, remainingHeight))) {
                        ImGui::TableSetupScrollFreeze(0, 1);
                        ImGui::TableSetupColumn("Application Name", ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableSetupColumn("Publisher", ImGuiTableColumnFlags_WidthFixed, 250.0f);
                        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 120.0f);

                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.55f, 1.0f));
                        ImGui::TableHeadersRow();
                        ImGui::PopStyleColor();

                        for (size_t i = 0; i < appScanner.installedApps.size(); ++i) {
                            const auto& app = appScanner.installedApps[i];
                            if (!filterStr.empty() &&
                                !ContainsCaseInsensitive(app.name, filterStr) &&
                                !ContainsCaseInsensitive(app.publisher, filterStr)) {
                                continue;
                            }

                            ImGui::TableNextRow(ImGuiTableRowFlags_None, 48.0f);

                            ImGui::TableSetColumnIndex(0);
                            ImGui::AlignTextToFramePadding();
                            ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.0f), "%s", app.name.c_str());

                            ImGui::TableSetColumnIndex(1);
                            ImGui::AlignTextToFramePadding();
                            ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f), "%s", app.publisher.empty() ? "-" : app.publisher.c_str());

                            ImGui::TableSetColumnIndex(2);
                            ImGui::AlignTextToFramePadding();
                            if (app.estimatedSizeKB > 0) {
                                ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "%s", FormatSize(static_cast<ULONGLONG>(app.estimatedSizeKB) * 1024ULL).c_str());
                            } else {
                                ImGui::TextDisabled("-");
                            }

                            ImGui::TableSetColumnIndex(3);
                            ImGui::PushID(static_cast<int>(i));
                            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
                            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.12f, 0.14f, 1.0f));
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.85f, 0.25f, 0.25f, 1.0f));
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.8f, 0.8f, 0.8f, 1.0f));

                            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
                            if (ImGui::Button("Uninstall", ImVec2(90, 28))) {
                                DWORD err = 0;
                                if (AppScanner::LaunchUninstall(app.uninstallCommandW, err)) {
                                    ShowToast("Launched uninstaller for " + app.name, ImVec4(0.4f, 0.85f, 1.0f, 1.0f));
                                } else {
                                    ShowToast("Failed to start uninstaller (" + FormatWin32ErrorShort(err) + ")", ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                                }
                            }

                            ImGui::PopStyleColor(3);
                            ImGui::PopStyleVar();
                            ImGui::PopID();
                        }
                        ImGui::EndTable();
                    }
                    ImGui::PopStyleVar();
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Telemetry & Core Bloatware")) {
                    ImGui::Dummy(ImVec2(0, 10));
                    ImGui::TextColored(ImVec4(0.55f, 0.55f, 0.55f, 1.0f), "Controls Windows telemetry services and registry policies directly (HKLM changes require Administrator).");
                    ImGui::Dummy(ImVec2(0, 15));

                    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.35f, 0.55f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.45f, 0.70f, 1.0f));

                    std::string diagLabel = diagDisabled ? "Enable Connected User Experiences (DiagTrack)" : "Disable Connected User Experiences (DiagTrack)";
                    if (ImGui::Button(diagLabel.c_str(), ImVec2(450, 35))) {
                        DWORD err = 0;
                        bool targetDisable = !diagDisabled;
                        if (SetServiceDisabledState(L"DiagTrack", targetDisable, err)) {
                            diagDisabled = QueryServiceIsDisabled(L"DiagTrack");
                            ShowToast(diagDisabled ? "DiagTrack Disabled" : "DiagTrack Restored",
                                      diagDisabled ? ImVec4(0.4f, 1.0f, 0.4f, 1.0f) : ImVec4(0.4f, 0.8f, 1.0f, 1.0f));
                        } else {
                            ShowToast("DiagTrack update failed: " + FormatWin32ErrorShort(err), ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                        }
                    }
                    ImGui::SameLine(470);
                    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "Stops Windows Connected User Experiences & Telemetry service.");

                    ImGui::Dummy(ImVec2(0, 5));

                    std::string edgeLabel = edgeDisabled ? "Restore Edge & WebView2 Telemetry Policy" : "Disable Edge & WebView2 Telemetry Policy";
                    if (ImGui::Button(edgeLabel.c_str(), ImVec2(450, 35))) {
                        DWORD err = 0;
                        bool targetDisable = !edgeDisabled;
                        if (SetRegistryPolicyDword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Edge",
                                                   L"MetricsReportingEnabled", targetDisable, 0, err)) {
                            edgeDisabled = QueryRegistryDwordEquals(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Edge", L"MetricsReportingEnabled", 0);
                            ShowToast(edgeDisabled ? "Edge Telemetry Policy Disabled" : "Edge Telemetry Policy Restored",
                                      ImVec4(0.4f, 1.0f, 0.4f, 1.0f));
                        } else {
                            ShowToast("Edge policy failed: " + FormatWin32ErrorShort(err), ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                        }
                    }
                    ImGui::SameLine(470);
                    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "Sets Edge MetricsReportingEnabled policy to 0.");

                    ImGui::Dummy(ImVec2(0, 5));

                    std::string webLabel = webSearchDisabled ? "Enable Web Search in Start Menu" : "Disable Web Search in Start Menu";
                    if (ImGui::Button(webLabel.c_str(), ImVec2(450, 35))) {
                        DWORD err = 0;
                        bool targetDisable = !webSearchDisabled;
                        if (SetRegistryPolicyDword(HKEY_CURRENT_USER, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Explorer",
                                                   L"DisableSearchBoxSuggestions", targetDisable, 1, err)) {
                            webSearchDisabled = QueryRegistryDwordEquals(HKEY_CURRENT_USER, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Explorer", L"DisableSearchBoxSuggestions", 1);
                            ShowToast(webSearchDisabled ? "Web Search Disabled (sign out/restart Explorer to apply)" : "Web Search Restored",
                                      ImVec4(0.4f, 1.0f, 0.4f, 1.0f));
                        } else {
                            ShowToast("Start Menu policy failed: " + FormatWin32ErrorShort(err), ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                        }
                    }
                    ImGui::SameLine(470);
                    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "Restricts Start Menu search suggestions to local results.");

                    ImGui::PopStyleColor(2);
                    ImGui::PopStyleVar();
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        else if (currentView == AppState::TempCache) {
            const bool tempBusy = tempOpInProgress.load();
            const ULONGLONG selectedJunkBytes = tempScanner.GetSelectedJunkBytes();
            const size_t selectedJunkCount = tempScanner.GetSelectedJunkCount();
            static int junkCategoryFilter = 0;

            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.0f, 1.0f), "System Junk & Cache Cleaner");
            if (tempBusy) {
                ImGui::TextColored(ImVec4(0.3f, 0.7f, 1.0f, 1.0f),
                    tempOpKind == TempOpKind::Scan
                        ? "Scanning Temp, CrashDumps, Shader Caches, Explorer Cache, and Prefetch in background..."
                        : "Cleaning selected junk files in background...");
            } else {
                ImGui::TextDisabled("Scans Temp, CrashDumps, D3DSCache, AMD DxCache, Explorer Cache, and Prefetch (%s found, %s selected).",
                    FormatSize(tempScanner.totalJunkBytes).c_str(),
                    FormatSize(selectedJunkBytes).c_str());
            }
            ImGui::Dummy(ImVec2(0, 8));

            ImGui::BeginDisabled(tempBusy);
            if (ImGui::Button("Scan System Junk", ImVec2(160, 30))) {
                StartTempOp(TempOpKind::Scan);
            }
            ImGui::SameLine();

            ImGui::BeginDisabled(selectedJunkCount == 0);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.2f, 0.2f, 1.0f));
            if (ImGui::Button("Clean Selected Junk", ImVec2(180, 30))) {
                StartTempOp(TempOpKind::DeleteAll);
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();

            ImGui::Dummy(ImVec2(0, 6));
            if (ImGui::BeginTable("JunkCategoryGrid", 4, ImGuiTableFlags_SizingStretchSame)) {
                for (size_t c = 0; c < tempScanner.categories.size(); ++c) {
                    ImGui::TableNextColumn();
                    auto& cat = tempScanner.categories[c];
                    std::string label = std::string(cat.name) + " (" + FormatSize(cat.totalBytes) + ")";
                    ImGui::Checkbox(label.c_str(), &cat.enabled);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s\nFiles: %zu", cat.description, cat.fileCount);
                    }
                }
                ImGui::EndTable();
            }
            ImGui::EndDisabled();

            ImGui::Dummy(ImVec2(0, 8));

            if (tempBusy) {
                ImGui::TextDisabled("Please wait while the background operation finishes.");
            } else if (ImGui::BeginTabBar("JunkViewTabs")) {
                if (ImGui::BeginTabItem("Detailed List View")) {
                    ImGui::Dummy(ImVec2(0, 4));
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("Filter:");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(220.0f);
                    const char* previewName = (junkCategoryFilter == 0)
                        ? "All Categories"
                        : tempScanner.categories[static_cast<size_t>(junkCategoryFilter - 1)].name;
                    if (ImGui::BeginCombo("##JunkCategoryFilter", previewName)) {
                        if (ImGui::Selectable("All Categories", junkCategoryFilter == 0)) {
                            junkCategoryFilter = 0;
                        }
                        for (size_t c = 0; c < tempScanner.categories.size(); ++c) {
                            bool selected = (junkCategoryFilter == static_cast<int>(c + 1));
                            if (ImGui::Selectable(tempScanner.categories[c].name, selected)) {
                                junkCategoryFilter = static_cast<int>(c + 1);
                            }
                        }
                        ImGui::EndCombo();
                    }
                    ImGui::Dummy(ImVec2(0, 4));

                    float remainingHeight = ImGui::GetContentRegionAvail().y;
                    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(10.0f, 10.0f));
                    if (ImGui::BeginTable("JunkTable", 5, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY, ImVec2(0, remainingHeight))) {
                        ImGui::TableSetupScrollFreeze(0, 1);
                        ImGui::TableSetupColumn("File Name", ImGuiTableColumnFlags_WidthFixed, 210.0f);
                        ImGui::TableSetupColumn("Category", ImGuiTableColumnFlags_WidthFixed, 125.0f);
                        ImGui::TableSetupColumn("Location", ImGuiTableColumnFlags_WidthStretch);
                        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 145.0f);

                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
                        ImGui::TableHeadersRow();
                        ImGui::PopStyleColor();

                        size_t pendingDeleteIdx = static_cast<size_t>(-1);
                        for (size_t i = 0; i < tempScanner.foundJunk.size(); ++i) {
                            const auto& junk = tempScanner.foundJunk[i];
                            if (junkCategoryFilter > 0 &&
                                junk.category != tempScanner.categories[static_cast<size_t>(junkCategoryFilter - 1)].id) {
                                continue;
                            }

                            ImGui::TableNextRow();

                            ImGui::TableSetColumnIndex(0);
                            ImGui::AlignTextToFramePadding();
                            std::filesystem::path path(junk.path);
                            std::string filename = ToUTF8(path.filename().wstring());
                            std::string directory = ToUTF8(path.parent_path().wstring());
                            ImGui::TextColored(ImVec4(0.9f, 0.9f, 0.9f, 1.0f), "%s", filename.c_str());

                            ImGui::TableSetColumnIndex(1);
                            ImGui::AlignTextToFramePadding();
                            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.25f, 1.0f), "%s", tempScanner.GetCategoryName(junk.category));

                            ImGui::TableSetColumnIndex(2);
                            ImGui::AlignTextToFramePadding();
                            ImGui::TextColored(ImVec4(0.2f, 0.6f, 1.0f, 1.0f), "%s", directory.c_str());

                            ImGui::TableSetColumnIndex(3);
                            ImGui::AlignTextToFramePadding();
                            ImGui::TextDisabled("%s", FormatSize(junk.sizeBytes).c_str());

                            ImGui::TableSetColumnIndex(4);
                            ImGui::PushID(static_cast<int>(i));
                            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f);

                            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.15f, 0.17f, 1.0f));
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.45f, 0.90f, 1.0f));
                            if (ImGui::Button("Reveal", ImVec2(60, 24))) {
                                std::wstring args = L"/select,\"" + junk.path + L"\"";
                                ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
                            }
                            ImGui::PopStyleColor(2);

                            ImGui::SameLine(0, 8);

                            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.15f, 0.17f, 1.0f));
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.80f, 0.20f, 0.20f, 1.0f));
                            if (ImGui::Button("Delete", ImVec2(60, 24))) {
                                pendingDeleteIdx = i;
                            }
                            ImGui::PopStyleColor(2);

                            ImGui::PopStyleVar();
                            ImGui::PopID();
                        }

                        if (pendingDeleteIdx != static_cast<size_t>(-1)) {
                            StartTempOp(TempOpKind::DeleteSingle, pendingDeleteIdx);
                        }

                        ImGui::EndTable();
                    }
                    ImGui::PopStyleVar();
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Visual Treemap View")) {
                    ImGui::Dummy(ImVec2(0, 5));

                    ImDrawList* draw_list = ImGui::GetWindowDrawList();
                    ImVec2 canvasP0 = ImGui::GetCursorScreenPos();
                    ImVec2 canvasP1 = ImVec2(canvasP0.x + ImGui::GetContentRegionAvail().x - 10.0f, canvasP0.y + ImGui::GetContentRegionAvail().y - 10.0f);

                    if (tempScanner.junkTreeRoot && canvasP1.x > canvasP0.x && canvasP1.y > canvasP0.y) {
                        treemap.Draw(draw_list, tempScanner.junkTreeRoot, canvasP0, canvasP1);
                    }

                    ImGui::EndTabItem();
                }

                ImGui::EndTabBar();
            }
        }

        ImGui::EndChild();

        ImGui::End();

        RenderToast();
        ImGui::Render();
        const float clear_color_with_alpha[4] = { clear_color.x * clear_color.w, clear_color.y * clear_color.w, clear_color.z * clear_color.w, clear_color.w };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear_color_with_alpha);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_pSwapChain->Present(g_inSizeMove ? 0 : 1, 0);
        isRendering = false;
    };
    g_renderFrame = renderFrame;

    while (!done)
    {
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        if (scanThread.joinable() && !scanInProgress.load()) {
            scanThread.join();
            treemap.ResetView(driveScanner.rootNode);
            if (scanResultSuccess.load()) {
                totalFilesFound = driveScanner.scannedFileCount;
                scanFailed = false;
                scanErrorCode = 0;
                currentView = AppState::ScanResult;
            } else if (!scanCancelRequested.load()) {
                scanFailed = true;
                scanErrorCode = driveScanner.lastError;
                currentView = AppState::ScanResult;
            }
        }

        if (tempThread.joinable() && !tempOpInProgress.load()) {
            tempThread.join();
            if (currentView == AppState::TempCache) {
                treemap.ResetView(tempScanner.junkTreeRoot);
            }
            if (tempOpKind == TempOpKind::DeleteAll) {
                if (tempScanner.lastFailedDeleteCount > 0) {
                    ShowToast("Removed " + std::to_string(tempOpDeletedCount) + "; " +
                        std::to_string(tempScanner.lastFailedDeleteCount) + " files in use/protected",
                        tempOpDeletedCount > 0 ? ImVec4(1.0f, 0.75f, 0.2f, 1.0f) : ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                } else if (tempOpDeletedCount > 0) {
                    ShowToast("Removed " + std::to_string(tempOpDeletedCount) + " junk items", ImVec4(0.3f, 1.0f, 0.4f, 1.0f));
                } else {
                    ShowToast("No junk files to remove", ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
                }
            } else if (tempOpKind == TempOpKind::DeleteSingle) {
                if (tempOpSingleSuccess) {
                    ShowToast("Deleted junk file", ImVec4(0.3f, 1.0f, 0.4f, 1.0f));
                } else {
                    ShowToast("Could not delete file (in use or access denied)", ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                }
            }
            tempOpKind = TempOpKind::None;
        }

        ULONGLONG nowTick = GetTickCount64();
        if (nowTick - lastDiskPollTick >= 1000) {
            lastDiskPollTick = nowTick;
            RefreshDiskSidebarMetrics();
        }

        renderFrame();
    }

    g_renderFrame = nullptr;

    scanCancelRequested = true;
    if (scanThread.joinable()) {
        scanThread.join();
    }
    if (tempThread.joinable()) {
        tempThread.join();
    }

    if (comInitialized) {
        CoUninitialize();
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

bool CreateDeviceD3D(HWND hWnd)
{
    DXGI_SWAP_CHAIN_DESC sd;
    ZeroMemory(&sd, sizeof(sd));
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0, };
    HRESULT res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags, featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res != S_OK) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags, featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (res != S_OK)
        return false;

    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

void CreateRenderTarget()
{
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

void CleanupRenderTarget()
{
    if (g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView = nullptr; }
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_ENTERSIZEMOVE:
        g_inSizeMove = true;
        ::SetTimer(hWnd, 1, 16, nullptr);
        return 0;
    case WM_EXITSIZEMOVE:
        g_inSizeMove = false;
        ::KillTimer(hWnd, 1);
        return 0;
    case WM_TIMER:
        if (wParam == 1 && g_renderFrame)
            g_renderFrame();
        return 0;
    case WM_PAINT:
        if (g_renderFrame)
        {
            PAINTSTRUCT ps;
            ::BeginPaint(hWnd, &ps);
            g_renderFrame();
            ::EndPaint(hWnd, &ps);
            return 0;
        }
        break;
    case WM_SIZE:
        if (g_pd3dDevice != nullptr && wParam != SIZE_MINIMIZED)
        {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, static_cast<UINT>(LOWORD(lParam)), static_cast<UINT>(HIWORD(lParam)), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
            if (g_renderFrame)
                g_renderFrame();
        }
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU)
            return 0;
        break;
    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
