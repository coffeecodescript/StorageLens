#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cwctype>
#include "Utils.h"

struct AppInfo {
    std::string name;
    std::string version;
    std::string publisher;
    std::string installLocation;
    std::wstring uninstallCommandW;
    DWORD estimatedSizeKB = 0;
    DWORD estimatedSizeMB = 0;
};

class AppScanner {
public:
    std::vector<AppInfo> installedApps;

    void ScanRegistry() {
        installedApps.clear();
        ScanKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall");
        ScanKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall");
        ScanKey(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall");

        std::sort(installedApps.begin(), installedApps.end(), [](const AppInfo& a, const AppInfo& b) {
            return _stricmp(a.name.c_str(), b.name.c_str()) < 0;
        });
    }

    static bool LaunchUninstall(const std::wstring& rawCommand, DWORD& outError) {
        outError = 0;
        std::wstring cmd = Trim(rawCommand);
        if (cmd.empty()) {
            outError = ERROR_INVALID_PARAMETER;
            return false;
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring mutableCmd = cmd;

        if (CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
        }

        DWORD err = GetLastError();
        std::wstring exe, args;
        SplitCommand(cmd, exe, args);

        LPCWSTR verb = (err == ERROR_ELEVATION_REQUIRED) ? L"runas" : L"open";
        HINSTANCE res = ShellExecuteW(nullptr, verb, exe.c_str(), args.empty() ? nullptr : args.c_str(), nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(res) > 32) {
            return true;
        }

        outError = err != 0 ? err : static_cast<DWORD>(reinterpret_cast<INT_PTR>(res));
        return false;
    }

private:
    static std::wstring Trim(const std::wstring& s) {
        size_t start = 0;
        while (start < s.size() && std::iswspace(s[start])) ++start;
        size_t end = s.size();
        while (end > start && std::iswspace(s[end - 1])) --end;
        return s.substr(start, end - start);
    }

    static void SplitCommand(const std::wstring& cmd, std::wstring& outExe, std::wstring& outArgs) {
        outExe.clear();
        outArgs.clear();
        if (cmd.empty()) return;

        if (cmd.front() == L'"') {
            size_t closeQuote = cmd.find(L'"', 1);
            if (closeQuote != std::wstring::npos) {
                outExe = cmd.substr(1, closeQuote - 1);
                outArgs = Trim(cmd.substr(closeQuote + 1));
                return;
            }
        }

        std::wstring lower = cmd;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
        size_t exePos = lower.find(L".exe");
        if (exePos != std::wstring::npos) {
            size_t endExe = exePos + 4;
            outExe = cmd.substr(0, endExe);
            outArgs = Trim(cmd.substr(endExe));
            return;
        }

        size_t spacePos = cmd.find(L' ');
        if (spacePos != std::wstring::npos) {
            outExe = cmd.substr(0, spacePos);
            outArgs = Trim(cmd.substr(spacePos + 1));
        } else {
            outExe = cmd;
        }
    }

    void ScanKey(HKEY hKeyRoot, LPCWSTR subKey) {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(hKeyRoot, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
            return;
        }

        DWORD index = 0;
        WCHAR keyName[256];
        DWORD keyNameSize = 256;

        while (RegEnumKeyExW(hKey, index, keyName, &keyNameSize, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            HKEY hAppKey = nullptr;
            if (RegOpenKeyExW(hKey, keyName, 0, KEY_READ, &hAppKey) == ERROR_SUCCESS) {
                DWORD sysComp = 0;
                DWORD sysCompSize = sizeof(DWORD);
                bool isSystemComponent =
                    (RegQueryValueExW(hAppKey, L"SystemComponent", nullptr, nullptr, reinterpret_cast<LPBYTE>(&sysComp), &sysCompSize) == ERROR_SUCCESS &&
                     sysComp == 1);

                std::wstring displayNameW;
                std::wstring uninstallW;
                if (!isSystemComponent &&
                    GetWideStringValue(hAppKey, L"DisplayName", displayNameW) &&
                    GetWideStringValue(hAppKey, L"UninstallString", uninstallW)) {

                    AppInfo app;
                    app.name = ToUTF8(displayNameW);
                    app.uninstallCommandW = uninstallW;

                    std::wstring versionW, publisherW, installLocW;
                    if (GetWideStringValue(hAppKey, L"DisplayVersion", versionW))
                        app.version = ToUTF8(versionW);
                    if (GetWideStringValue(hAppKey, L"Publisher", publisherW))
                        app.publisher = ToUTF8(publisherW);
                    if (GetWideStringValue(hAppKey, L"InstallLocation", installLocW))
                        app.installLocation = ToUTF8(installLocW);

                    DWORD sizeKB = 0;
                    DWORD sizeSize = sizeof(DWORD);
                    if (RegQueryValueExW(hAppKey, L"EstimatedSize", nullptr, nullptr, reinterpret_cast<LPBYTE>(&sizeKB), &sizeSize) == ERROR_SUCCESS) {
                        app.estimatedSizeKB = sizeKB;
                        app.estimatedSizeMB = sizeKB / 1024;
                    }

                    installedApps.push_back(std::move(app));
                }
                RegCloseKey(hAppKey);
            }
            ++index;
            keyNameSize = 256;
        }
        RegCloseKey(hKey);
    }

    static bool GetWideStringValue(HKEY hKey, LPCWSTR valueName, std::wstring& outStr) {
        DWORD type = 0;
        DWORD byteSize = 0;
        if (RegQueryValueExW(hKey, valueName, nullptr, &type, nullptr, &byteSize) != ERROR_SUCCESS || byteSize == 0) {
            return false;
        }
        if (type != REG_SZ && type != REG_EXPAND_SZ) {
            return false;
        }

        std::vector<WCHAR> buf(byteSize / sizeof(WCHAR) + 2, L'\0');
        if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &byteSize) != ERROR_SUCCESS) {
            return false;
        }

        std::wstring raw(buf.data());
        if (raw.empty()) return false;

        if (type == REG_EXPAND_SZ) {
            DWORD needed = ExpandEnvironmentStringsW(raw.c_str(), nullptr, 0);
            if (needed > 0) {
                std::wstring expanded(needed, L'\0');
                DWORD written = ExpandEnvironmentStringsW(raw.c_str(), expanded.data(), needed);
                if (written > 0) {
                    if (!expanded.empty() && expanded.back() == L'\0') expanded.pop_back();
                    outStr = expanded;
                    return !outStr.empty();
                }
            }
        }

        outStr = raw;
        return !outStr.empty();
    }
};
