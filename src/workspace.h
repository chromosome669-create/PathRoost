#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace workspace {

struct Favorite {
    std::wstring path;
    std::wstring alias;
    bool needsLocation = false;
};

struct WorkspaceGroup {
    std::vector<Favorite> folders;
    bool readable = false;
};

struct WorkspaceScan {
    WorkspaceGroup codex;
    WorkspaceGroup deepSeek;
};

WorkspaceScan discoverWorkspaces();

class FavoriteStore {
public:
    FavoriteStore();
    ~FavoriteStore();
    FavoriteStore(const FavoriteStore&) = delete;
    FavoriteStore& operator=(const FavoriteStore&) = delete;

    const std::wstring& error() const { return error_; }
    bool load(std::vector<Favorite>& favorites);
    bool save(const std::vector<Favorite>& favorites, std::wstring& error) const;

private:
    std::wstring file_;
    std::wstring error_;
    HANDLE lock_ = INVALID_HANDLE_VALUE;
    bool readable_ = false;
};

struct Entry {
    std::wstring name;
    DWORD attributes;
    ULONGLONG size;
    FILETIME modified;

    bool directory() const { return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0; }
};

struct Listing {
    std::vector<Entry> entries;
    std::wstring error;
    std::wstring directory = {};
    FILETIME modified = {};
};

struct FolderUsage {
    ULONGLONG sizeBytes = 0;
    ULONGLONG allocatedBytes = 0;
    bool available = false;
    bool partial = false;
};

enum class Action { Rename, Move, Copy, Recycle, NewFolder };

struct Target {
    std::wstring path;
    bool directory;
};

struct Operation {
    Action action;
    std::vector<Target> targets;
    std::wstring destination;
    std::wstring name;
    std::vector<std::wstring> watchedPaths = {};
};

struct Outcome {
    Target source;
    std::wstring newPath;
    std::wstring error;
    bool success = false;
    bool uncertain = false;
    std::vector<std::wstring> alternatePaths = {};
};

std::wstring normalize(const std::wstring& path);
std::wstring extended(const std::wstring& path);
std::wstring parentOf(const std::wstring& path);
std::wstring nameOf(const std::wstring& path);
std::wstring join(const std::wstring& directory, const std::wstring& name);
bool samePath(const std::wstring& left, const std::wstring& right);
bool atOrBelow(const std::wstring& path, const std::wstring& ancestor);
std::wstring relocate(const std::wstring& path, const std::wstring& from,
                      const std::wstring& to);
std::wstring winError(DWORD code);
std::wstring validateName(const std::wstring& name);
Listing listFolder(const std::wstring& path, HANDLE cancellation, const std::wstring& browseRoot = {});
FolderUsage folderUsage(const std::wstring& directory, HANDLE cancellation);
std::vector<std::wstring> pickFolders(HWND owner, bool multiple, bool destination);
std::wstring openInShell(const std::wstring& path, bool folder, bool reveal);
std::vector<Outcome> perform(HWND owner, const Operation& operation);

} // namespace workspace
