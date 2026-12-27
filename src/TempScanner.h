#pragma once
#include <windows.h>
#include <shlobj.h>
#include <vector>
#include <string>
#include <filesystem>
#include <algorithm>
#include <memory>
#include <set>
#include "Scanner.h"

enum class JunkCategoryId {
    UserTemp = 0,
    WindowsTemp,
    CrashDumps,
    D3DSCache,
    AmdDxCache,
    ExplorerCache,
    Prefetch
};

struct JunkCategoryInfo {
    JunkCategoryId id;
    const char* name;
    const char* description;
    bool enabled = true;
    ULONGLONG totalBytes = 0;
    size_t fileCount = 0;
};

struct TempItem {
    std::wstring path;
    std::wstring filename;
    ULONGLONG sizeBytes = 0;
    bool isFolder = false;
    JunkCategoryId category = JunkCategoryId::UserTemp;
};

class TempCacheScanner {
public:
    std::vector<JunkCategoryInfo> categories;
    std::vector<TempItem> foundJunk;
    ULONGLONG totalJunkBytes = 0;
    FileNode* junkTreeRoot = nullptr;
    std::vector<std::unique_ptr<FileNode>> nodePool;
    size_t lastFailedDeleteCount = 0;

    TempCacheScanner() {
        categories = {
            { JunkCategoryId::UserTemp,      "User Temp",      "%TEMP% user temporary files", true, 0, 0 },
            { JunkCategoryId::WindowsTemp,   "Windows Temp",   "C:\\Windows\\Temp system temporary files", true, 0, 0 },
            { JunkCategoryId::CrashDumps,    "CrashDumps",     "%LocalAppData%\\CrashDumps (.dmp/.mdmp)", true, 0, 0 },
            { JunkCategoryId::D3DSCache,     "D3DSCache",      "%LocalAppData%\\D3DSCache Direct3D shader cache", true, 0, 0 },
            { JunkCategoryId::AmdDxCache,    "AMD DxCache",    "%LocalAppData%\\AMD\\DxCache AMD shader cache", true, 0, 0 },
            { JunkCategoryId::ExplorerCache, "Explorer Cache", "%LocalAppData%\\Microsoft\\Windows\\Explorer (thumbcache/iconcache)", true, 0, 0 },
            { JunkCategoryId::Prefetch,      "Prefetch",       "C:\\Windows\\Prefetch logs and temp files", true, 0, 0 },
        };
    }

    const char* GetCategoryName(JunkCategoryId id) const {
        for (const auto& cat : categories) {
            if (cat.id == id) return cat.name;
        }
        return "Other";
    }

    bool IsCategoryEnabled(JunkCategoryId id) const {
        for (const auto& cat : categories) {
            if (cat.id == id) return cat.enabled;
        }
        return false;
    }

    ULONGLONG GetSelectedJunkBytes() const {
        ULONGLONG total = 0;
        for (const auto& cat : categories) {
            if (cat.enabled) total += cat.totalBytes;
        }
        return total;
    }

    size_t GetSelectedJunkCount() const {
        size_t count = 0;
        for (const auto& cat : categories) {
            if (cat.enabled) count += cat.fileCount;
        }
        return count;
    }

    void ClearTree() {
        junkTreeRoot = nullptr;
        nodePool.clear();
    }

    void ScanSystemJunk() {
        foundJunk.clear();
        totalJunkBytes = 0;
        ClearTree();
        for (auto& cat : categories) {
            cat.totalBytes = 0;
            cat.fileCount = 0;
        }

        struct ScanTarget {
            JunkCategoryId id;
            std::wstring path;
        };

        std::vector<ScanTarget> targets;
        WCHAR tempPath[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tempPath)) {
            targets.push_back({ JunkCategoryId::UserTemp, tempPath });
        }

        WCHAR winDir[MAX_PATH]{};
        std::wstring windowsRoot = L"C:\\Windows";
        if (GetWindowsDirectoryW(winDir, MAX_PATH) > 0) {
            windowsRoot = winDir;
        }
        targets.push_back({ JunkCategoryId::WindowsTemp, windowsRoot + L"\\Temp" });

        std::wstring localAppData = GetLocalAppDataPath();
        if (!localAppData.empty()) {
            targets.push_back({ JunkCategoryId::CrashDumps,    localAppData + L"\\CrashDumps" });
            targets.push_back({ JunkCategoryId::D3DSCache,     localAppData + L"\\D3DSCache" });
            targets.push_back({ JunkCategoryId::AmdDxCache,    localAppData + L"\\AMD\\DxCache" });
            targets.push_back({ JunkCategoryId::ExplorerCache, localAppData + L"\\Microsoft\\Windows\\Explorer" });
        }

        targets.push_back({ JunkCategoryId::Prefetch, windowsRoot + L"\\Prefetch" });

        std::set<std::wstring> visitedRoots;
        for (const auto& target : targets) {
            std::error_code ec;
            auto canon = std::filesystem::weakly_canonical(target.path, ec);
            std::wstring key = ec ? target.path : canon.wstring();
            std::transform(key.begin(), key.end(), key.begin(), ::towlower);
            if (visitedRoots.insert(key).second) {
                ScanDirectory(target.path, target.id);
            }
        }

        std::sort(foundJunk.begin(), foundJunk.end(), [](const TempItem& a, const TempItem& b) {
            return a.sizeBytes > b.sizeBytes;
        });

        auto rootPtr = std::make_unique<FileNode>();
        junkTreeRoot = rootPtr.get();
        junkTreeRoot->name = L"System Junk";
        junkTreeRoot->isFolder = true;
        junkTreeRoot->size = totalJunkBytes;
        junkTreeRoot->category = FileCategory::Temporary;
        nodePool.push_back(std::move(rootPtr));

        std::vector<FileNode*> catNodes(categories.size(), nullptr);
        for (size_t c = 0; c < categories.size(); ++c) {
            if (categories[c].fileCount == 0) continue;
            auto cPtr = std::make_unique<FileNode>();
            FileNode* cNode = cPtr.get();
            std::string cname = categories[c].name;
            cNode->name = std::wstring(cname.begin(), cname.end());
            cNode->isFolder = true;
            cNode->size = categories[c].totalBytes;
            cNode->category = FileCategory::Temporary;
            cNode->parent = junkTreeRoot;
            junkTreeRoot->children.push_back(cNode);
            catNodes[c] = cNode;
            nodePool.push_back(std::move(cPtr));
        }

        for (const auto& junk : foundJunk) {
            FileNode* parentNode = junkTreeRoot;
            for (size_t c = 0; c < categories.size(); ++c) {
                if (categories[c].id == junk.category && catNodes[c] != nullptr) {
                    parentNode = catNodes[c];
                    break;
                }
            }
            auto fPtr = std::make_unique<FileNode>();
            FileNode* fNode = fPtr.get();
            fNode->name = junk.filename;
            fNode->size = junk.sizeBytes;
            fNode->isFolder = false;
            fNode->category = FileCategory::Temporary;
            fNode->customPath = junk.path;
            fNode->parent = parentNode;
            parentNode->children.push_back(fNode);
            nodePool.push_back(std::move(fPtr));
        }
    }

    bool DeleteSingleItem(size_t index) {
        if (index >= foundJunk.size()) return false;
        const TempItem item = foundJunk[index];
        bool ok = RemovePath(item.path, item.isFolder) > 0;
        ScanSystemJunk();
        return ok;
    }

    size_t DeleteSelectedJunk() {
        size_t deletedCount = 0;
        lastFailedDeleteCount = 0;
        for (const auto& item : foundJunk) {
            if (!IsCategoryEnabled(item.category)) {
                continue;
            }
            size_t removed = RemovePath(item.path, item.isFolder);
            if (removed > 0) {
                deletedCount += removed;
            } else {
                ++lastFailedDeleteCount;
            }
        }
        ScanSystemJunk();
        return deletedCount;
    }

private:
    static std::wstring GetLocalAppDataPath() {
        PWSTR path = nullptr;
        std::wstring result;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path)) && path) {
            result = path;
            CoTaskMemFree(path);
        }
        return result;
    }

    static bool MatchesCategoryFile(JunkCategoryId category, const std::filesystem::path& filePath) {
        std::wstring filename = filePath.filename().wstring();
        std::transform(filename.begin(), filename.end(), filename.begin(), ::towlower);

        std::wstring ext = filePath.extension().wstring();
        if (!ext.empty() && ext[0] == L'.') ext = ext.substr(1);
        std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);

        switch (category) {
        case JunkCategoryId::UserTemp:
        case JunkCategoryId::WindowsTemp:
        case JunkCategoryId::AmdDxCache:
            return true;
        case JunkCategoryId::D3DSCache:
            return ext != L"lock";
        case JunkCategoryId::CrashDumps:
            return ext == L"dmp" || ext == L"mdmp";
        case JunkCategoryId::ExplorerCache:
            return ext == L"db" &&
                   (filename.rfind(L"thumbcache_", 0) == 0 || filename.rfind(L"iconcache_", 0) == 0);
        case JunkCategoryId::Prefetch:
            return ext == L"tmp" || ext == L"log" || ext == L"dmp" || ext == L"bak" || ext == L"cache" || ext == L"old";
        default:
            return false;
        }
    }

    static size_t RemovePath(const std::wstring& targetPath, bool isFolder) {
        std::error_code ec;
        if (isFolder) {
            uintmax_t removed = std::filesystem::remove_all(targetPath, ec);
            return ec ? 0 : static_cast<size_t>(removed);
        }

        DWORD attributes = GetFileAttributesW(targetPath.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY)) {
            SetFileAttributesW(targetPath.c_str(), attributes & ~FILE_ATTRIBUTE_READONLY);
        }
        if (std::filesystem::remove(targetPath, ec) && !ec) {
            return 1;
        }
        return 0;
    }

    void ScanDirectory(const std::wstring& dirPath, JunkCategoryId category) {
        std::error_code ec;
        if (!std::filesystem::exists(dirPath, ec)) return;

        try {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(
                     dirPath, std::filesystem::directory_options::skip_permission_denied, ec)) {
                std::wstring entryPath = entry.path().wstring();
                DWORD attrs = GetFileAttributesW(entryPath.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
                    continue;
                }

                if (!MatchesCategoryFile(category, entry.path())) {
                    continue;
                }

                WIN32_FILE_ATTRIBUTE_DATA fad{};
                ULONGLONG fileSize = 0;
                if (GetFileAttributesExW(entryPath.c_str(), GetFileExInfoStandard, &fad) &&
                    !(fad.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
                    ULARGE_INTEGER ul;
                    ul.HighPart = fad.nFileSizeHigh;
                    ul.LowPart = fad.nFileSizeLow;
                    fileSize = (ul.QuadPart == MAXULONGLONG) ? 0 : ul.QuadPart;
                }
                TempItem item;
                item.path = std::move(entryPath);
                item.filename = entry.path().filename().wstring();
                item.isFolder = false;
                item.sizeBytes = fileSize;
                item.category = category;
                totalJunkBytes += item.sizeBytes;

                for (auto& cat : categories) {
                    if (cat.id == category) {
                        cat.totalBytes += item.sizeBytes;
                        ++cat.fileCount;
                        break;
                    }
                }

                foundJunk.push_back(std::move(item));
            }
        } catch (...) {
        }
    }
};
