#pragma once
#include <windows.h>
#include <vector>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <filesystem>
#include <execution>
#include <memory>
#include <atomic>

enum class FileCategory { Folder, Video, Image, Document, Developer, Archive, Temporary, Other };

struct FileNode {
    DWORDLONG referenceNumber = 0;
    std::wstring name;
    DWORDLONG size = 0;
    std::vector<FileNode*> children;
    FileNode* parent = nullptr;
    FileCategory category = FileCategory::Folder;
    bool isFolder = false;
    std::wstring customPath;

    std::wstring GetFullPath() const {
        if (!customPath.empty()) return customPath;

        std::vector<std::wstring> parts;
        const FileNode* current = this;
        int depth = 0;
        while (current != nullptr && depth < 512) {
            if (!current->customPath.empty()) {
                parts.push_back(current->customPath);
                break;
            }
            if (!current->name.empty()) {
                parts.push_back(current->name);
            }
            current = current->parent;
            ++depth;
        }

        if (parts.empty()) return L"";

        std::wstring result;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            const std::wstring& seg = *it;
            if (result.empty()) {
                result = seg;
            } else {
                if (result.back() != L'\\') {
                    result += L'\\';
                }
                result += seg;
            }
        }
        return result;
    }
};

struct FileRecord {
    DWORDLONG FileReferenceNumber = 0;
    DWORDLONG ParentFileReferenceNumber = 0;
    std::wstring FileName;
    bool IsDirectory = false;
};

inline FileCategory CategorizeByExtension(const std::wstring& filename) {
    size_t dotPos = filename.find_last_of(L'.');
    if (dotPos == std::wstring::npos || dotPos + 1 >= filename.size()) {
        return FileCategory::Other;
    }
    std::wstring ext = filename.substr(dotPos + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);

    if (ext == L"tmp" || ext == L"bak" || ext == L"log" || ext == L"dmp" || ext == L"cache" || ext == L"old")
        return FileCategory::Temporary;
    if (ext == L"mp4" || ext == L"mkv" || ext == L"webm" || ext == L"mov" || ext == L"avi" || ext == L"wmv")
        return FileCategory::Video;
    if (ext == L"png" || ext == L"jpg" || ext == L"jpeg" || ext == L"svg" || ext == L"fig" || ext == L"gif" || ext == L"webp" || ext == L"bmp")
        return FileCategory::Image;
    if (ext == L"pdf" || ext == L"docx" || ext == L"doc" || ext == L"txt" || ext == L"xlsx" || ext == L"pptx" || ext == L"md")
        return FileCategory::Document;
    if (ext == L"cpp" || ext == L"c" || ext == L"h" || ext == L"hpp" || ext == L"java" || ext == L"js" || ext == L"ts" ||
        ext == L"py" || ext == L"cs" || ext == L"go" || ext == L"rs" || ext == L"apk" || ext == L"gradle" || ext == L"kt" ||
        ext == L"json" || ext == L"xml")
        return FileCategory::Developer;
    if (ext == L"zip" || ext == L"rar" || ext == L"7z" || ext == L"tar" || ext == L"gz" || ext == L"xz")
        return FileCategory::Archive;

    return FileCategory::Other;
}

class MFTScanner {
public:
    std::vector<FileRecord> files;
    std::unordered_map<DWORDLONG, FileNode*> nodeMap;
    std::vector<std::unique_ptr<FileNode>> nodePool;
    FileNode* rootNode = nullptr;
    size_t scannedFileCount = 0;
    std::wstring scannedRootLabel;
    DWORD lastError = 0;

    void Clear() {
        rootNode = nullptr;
        nodeMap.clear();
        files.clear();
        nodePool.clear();
        scannedFileCount = 0;
        scannedRootLabel.clear();
        lastError = 0;
    }

    bool ScanDriveC(const std::atomic<bool>* cancelFlag = nullptr) {
        return ScanDrive(L'C', cancelFlag);
    }

    bool ScanDrive(wchar_t driveLetter, const std::atomic<bool>* cancelFlag = nullptr) {
        Clear();

        std::wstring volumePath = L"\\\\.\\";
        volumePath.push_back(driveLetter);
        volumePath.push_back(L':');

        std::wstring rootDrive;
        rootDrive.push_back(driveLetter);
        rootDrive += L":\\";
        scannedRootLabel = rootDrive;

        HANDLE hVol = CreateFileW(volumePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hVol == INVALID_HANDLE_VALUE) {
            lastError = GetLastError();
            return false;
        }

        USN_JOURNAL_DATA_V0 usnJournalData{};
        DWORD bytesReturned = 0;
        if (!DeviceIoControl(hVol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &usnJournalData, sizeof(usnJournalData), &bytesReturned, nullptr)) {
            lastError = GetLastError();
            CloseHandle(hVol);
            return false;
        }

        MFT_ENUM_DATA_V0 mftEnumData{};
        mftEnumData.StartFileReferenceNumber = 0;
        mftEnumData.LowUsn = 0;
        mftEnumData.HighUsn = usnJournalData.NextUsn;

        const DWORD bufferSize = 1024 * 1024;
        std::vector<char> buffer(bufferSize);
        bool enumOk = true;

        while (true) {
            if (!DeviceIoControl(hVol, FSCTL_ENUM_USN_DATA, &mftEnumData, sizeof(mftEnumData), buffer.data(), bufferSize, &bytesReturned, nullptr)) {
                DWORD err = GetLastError();
                if (err != ERROR_HANDLE_EOF) {
                    lastError = err;
                    enumOk = false;
                }
                break;
            }
            if (cancelFlag && cancelFlag->load()) {
                CloseHandle(hVol);
                Clear();
                return false;
            }
            if (bytesReturned <= sizeof(USN)) {
                break;
            }

            DWORD dwRetBytes = bytesReturned - sizeof(USN);
            char* ptr = buffer.data() + sizeof(USN);

            while (dwRetBytes >= sizeof(USN_RECORD_V2)) {
                USN_RECORD_V2* usnRecord = reinterpret_cast<USN_RECORD_V2*>(ptr);
                if (usnRecord->RecordLength == 0 || usnRecord->RecordLength > dwRetBytes) {
                    break;
                }

                // Skip reparse points (junctions, symlinks, WindowsApps app execution aliases)
                bool isReparse = (usnRecord->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                if (!isReparse &&
                    static_cast<DWORD>(usnRecord->FileNameOffset) + static_cast<DWORD>(usnRecord->FileNameLength) <= usnRecord->RecordLength &&
                    usnRecord->FileNameLength > 0) {
                    FileRecord record;
                    record.FileReferenceNumber = usnRecord->FileReferenceNumber;
                    record.ParentFileReferenceNumber = usnRecord->ParentFileReferenceNumber;
                    record.FileName = std::wstring(
                        reinterpret_cast<LPCWSTR>(ptr + usnRecord->FileNameOffset),
                        usnRecord->FileNameLength / sizeof(wchar_t));
                    record.IsDirectory = (usnRecord->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    files.push_back(std::move(record));
                }

                dwRetBytes -= usnRecord->RecordLength;
                ptr += usnRecord->RecordLength;
            }

            mftEnumData.StartFileReferenceNumber = *reinterpret_cast<USN*>(buffer.data());
        }

        CloseHandle(hVol);

        if (!enumOk || (cancelFlag && cancelFlag->load())) {
            DWORD savedErr = lastError;
            Clear();
            lastError = savedErr;
            return false;
        }

        BuildTree(rootDrive, cancelFlag);
        return rootNode != nullptr;
    }

    bool ScanSpecificFolder(const std::wstring& rootPath, const std::atomic<bool>* cancelFlag = nullptr) {
        Clear();
        scannedRootLabel = rootPath;

        rootNode = CreateNode();
        rootNode->name = rootPath;
        rootNode->customPath = rootPath;
        rootNode->category = FileCategory::Folder;
        rootNode->isFolder = true;

        try {
            ScanDirectoryRecursive(rootPath, rootNode, cancelFlag);
            if (cancelFlag && cancelFlag->load()) {
                Clear();
                return false;
            }
            CalculateFolderSizes(rootNode);
            return true;
        } catch (...) {
            Clear();
            return false;
        }
    }

private:
    FileNode* CreateNode() {
        auto node = std::make_unique<FileNode>();
        FileNode* raw = node.get();
        nodePool.push_back(std::move(node));
        return raw;
    }

    void ScanDirectoryRecursive(const std::wstring& path, FileNode* parentNode, const std::atomic<bool>* cancelFlag) {
        if (cancelFlag && cancelFlag->load()) return;

        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(path, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (cancelFlag && cancelFlag->load()) return;

            std::wstring entryPath = entry.path().wstring();
            std::wstring queryPath = ToExtendedLengthPath(entryPath);
            DWORD attrs = GetFileAttributesW(queryPath.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                continue;
            }
            // Skip all NTFS reparse points (junctions, symlinks, WindowsApps APPEXECLINK, OneDrive stubs)
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                continue;
            }

            FileNode* node = CreateNode();
            node->name = entry.path().filename().wstring();
            node->parent = parentNode;

            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                node->isFolder = true;
                node->category = FileCategory::Folder;
                node->size = 0;
                ScanDirectoryRecursive(entryPath, node, cancelFlag);
            } else {
                node->isFolder = false;
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(queryPath.c_str(), GetFileExInfoStandard, &fad) &&
                    !(fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                    !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                    ULARGE_INTEGER ul;
                    ul.HighPart = fad.nFileSizeHigh;
                    ul.LowPart = fad.nFileSizeLow;
                    node->size = (ul.QuadPart == MAXULONGLONG) ? 0 : ul.QuadPart;
                } else {
                    node->size = 0;
                }
                node->category = CategorizeByExtension(node->name);
                ++scannedFileCount;
            }

            parentNode->children.push_back(node);
        }
    }

    static std::wstring ToExtendedLengthPath(const std::wstring& path) {
        if (path.empty()) return path;
        if (path.rfind(L"\\\\?\\", 0) == 0) return path;
        if (path.rfind(L"\\\\", 0) == 0) {
            return L"\\\\?\\UNC\\" + path.substr(2);
        }
        return L"\\\\?\\" + path;
    }

    void BuildTree(const std::wstring& rootDrive, const std::atomic<bool>* cancelFlag) {
        rootNode = CreateNode();
        rootNode->name = rootDrive;
        rootNode->customPath = rootDrive;
        rootNode->isFolder = true;
        rootNode->category = FileCategory::Folder;

        nodeMap.reserve(files.size());
        std::vector<FileRecord> uniqueRecords;
        uniqueRecords.reserve(files.size());

        for (const auto& record : files) {
            if (nodeMap.find(record.FileReferenceNumber) != nodeMap.end()) {
                continue;
            }
            FileNode* node = CreateNode();
            node->referenceNumber = record.FileReferenceNumber;
            node->name = record.FileName;
            node->size = 0;
            node->isFolder = record.IsDirectory;
            node->category = record.IsDirectory ? FileCategory::Folder : CategorizeByExtension(node->name);
            if (!record.IsDirectory) {
                ++scannedFileCount;
            }
            nodeMap[record.FileReferenceNumber] = node;
            uniqueRecords.push_back(record);
        }

        for (const auto& record : uniqueRecords) {
            auto cIt = nodeMap.find(record.FileReferenceNumber);
            if (cIt == nodeMap.end()) continue;
            FileNode* cNode = cIt->second;

            auto pIt = nodeMap.find(record.ParentFileReferenceNumber);
            if (pIt != nodeMap.end() && pIt->second != cNode && pIt->second->isFolder) {
                FileNode* pNode = pIt->second;
                pNode->children.push_back(cNode);
                cNode->parent = pNode;
            } else {
                rootNode->children.push_back(cNode);
                cNode->parent = rootNode;
            }
        }

        FetchRealSizes(cancelFlag);

        if (!(cancelFlag && cancelFlag->load())) {
            CalculateFolderSizes(rootNode);
        }
    }

    void FetchRealSizes(const std::atomic<bool>* cancelFlag) {
        std::vector<FileNode*> fileNodes;
        fileNodes.reserve(scannedFileCount);
        for (const auto& pair : nodeMap) {
            if (!pair.second->isFolder) {
                fileNodes.push_back(pair.second);
            }
        }

        std::for_each(std::execution::par, fileNodes.begin(), fileNodes.end(), [cancelFlag](FileNode* node) {
            if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) return;
            std::wstring fullPath = node->GetFullPath();
            if (fullPath.empty()) return;

            std::wstring queryPath = ToExtendedLengthPath(fullPath);
            WIN32_FILE_ATTRIBUTE_DATA fileInfo{};
            if (GetFileAttributesExW(queryPath.c_str(), GetFileExInfoStandard, &fileInfo)) {
                if ((fileInfo.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
                    node->size = 0;
                    return;
                }
                ULARGE_INTEGER ul;
                ul.HighPart = fileInfo.nFileSizeHigh;
                ul.LowPart = fileInfo.nFileSizeLow;
                node->size = (ul.QuadPart == MAXULONGLONG) ? 0 : ul.QuadPart;
            }
        });
    }

    DWORDLONG CalculateFolderSizes(FileNode* node, int depth = 0) {
        if (!node || depth > 512) return 0;
        DWORDLONG totalSize = node->isFolder ? 0 : node->size;
        for (auto* child : node->children) {
            totalSize += CalculateFolderSizes(child, depth + 1);
        }
        node->size = totalSize;

        std::sort(node->children.begin(), node->children.end(), [](const FileNode* a, const FileNode* b) {
            return a->size > b->size;
        });

        return totalSize;
    }
};
