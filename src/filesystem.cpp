#include "workspace.h"

#include <shlobj.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <iterator>
#include <limits>
#include <string_view>
#include <utility>

namespace workspace {
namespace {

template<class T>
class ComPtr {
public:
    ~ComPtr() { if (value_) value_->Release(); }
    T** put() { return &value_; }
    void** out() { return reinterpret_cast<void**>(&value_); }
    T* get() const { return value_; }
    T* operator->() const { return value_; }
    explicit operator bool() const { return value_ != nullptr; }
private:
    T* value_ = nullptr;
};

using Bytes = std::vector<unsigned char>;
constexpr DWORD MaxStoreSize = 64 * 1024 * 1024;
constexpr DWORD EarlyFailure = 0x00100000;
constexpr unsigned char StoreMagic[] = {'W', 'S', 'F', 'A', 'V', 1, '\r', '\n'};

bool begins(const std::wstring& text, const wchar_t* prefix) {
    const size_t length = wcslen(prefix);
    return text.size() >= length &&
        CompareStringOrdinal(text.data(), static_cast<int>(length),
                             prefix, static_cast<int>(length), TRUE) == CSTR_EQUAL;
}

size_t rootLength(const std::wstring& path) {
    if (path.size() >= 3 && path[1] == L':' && path[2] == L'\\') return 3;
    if (begins(path, L"\\\\") && !begins(path, L"\\\\?\\") &&
        !begins(path, L"\\\\.\\")) {
        const auto serverEnd = path.find(L'\\', 2);
        if (serverEnd == std::wstring::npos || serverEnd == 2 ||
            serverEnd + 1 == path.size()) return 0;
        const auto shareEnd = path.find(L'\\', serverEnd + 1);
        return shareEnd == std::wstring::npos ? path.size() : shareEnd;
    }
    return 0;
}

void appendNumber(Bytes& data, uint32_t number) {
    for (int i = 0; i < 4; ++i) data.push_back(static_cast<unsigned char>(number >> (i * 8)));
}

bool readNumber(const Bytes& data, size_t& offset, uint32_t& number) {
    if (data.size() - offset < 4) return false;
    number = 0;
    for (int i = 0; i < 4; ++i) number |= uint32_t(data[offset++]) << (i * 8);
    return true;
}

bool appendString(Bytes& data, const std::wstring& value) {
    const auto length = static_cast<int>(value.size());
    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                           value.data(), length, nullptr, 0, nullptr, nullptr);
    if (bytes == 0 && length != 0) return false;
    appendNumber(data, bytes);
    const auto offset = data.size();
    data.resize(offset + bytes);
    return bytes == 0 || WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        value.data(), length, reinterpret_cast<char*>(data.data() + offset),
        bytes, nullptr, nullptr) == bytes;
}

bool readString(const Bytes& data, size_t& offset, std::wstring& value) {
    uint32_t bytes = 0;
    if (!readNumber(data, offset, bytes) || bytes > data.size() - offset) return false;
    if (!bytes) { value.clear(); return true; }
    const auto* text = reinterpret_cast<const char*>(data.data() + offset);
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, bytes, nullptr, 0);
    if (!length) return false;
    value.resize(length);
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, bytes, &value[0], length) != length)
        return false;
    offset += bytes;
    return value.find(L'\0') == std::wstring::npos;
}

std::wstring shellPath(IShellItem* item) {
    PWSTR value = nullptr;
    if (!item || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &value))) return {};
    const std::wstring result = normalize(value);
    CoTaskMemFree(value);
    return result;
}

HRESULT shellItem(const std::wstring& path, ComPtr<IShellItem>& item) {
    return SHCreateItemFromParsingName(path.c_str(), nullptr, __uuidof(IShellItem), item.out());
}

std::wstring shellError(HRESULT result) {
    if (HRESULT_FACILITY(result) == FACILITY_WIN32) return winError(HRESULT_CODE(result));
    return winError(static_cast<DWORD>(result));
}

bool canceled(HANDLE event) {
    return event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
}

std::wstring resolvedDirectory(const std::wstring& path) {
    HANDLE directory = CreateFileW(extended(path).c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE) return {};
    const DWORD size = GetFinalPathNameByHandleW(directory, nullptr, 0, FILE_NAME_NORMALIZED);
    std::wstring result(size, L'\0');
    const DWORD length = size ? GetFinalPathNameByHandleW(directory, &result[0], size, FILE_NAME_NORMALIZED) : 0;
    CloseHandle(directory);
    if (!length || length >= size) return {};
    result.resize(length);
    return normalize(result);
}

bool missing(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool itemIdentity(const std::wstring& path, BY_HANDLE_FILE_INFORMATION& info) {
    HANDLE item = CreateFileW(extended(path).c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (item == INVALID_HANDLE_VALUE) return false;
    const bool ok = GetFileInformationByHandle(item, &info) != FALSE;
    CloseHandle(item);
    return ok;
}

bool sameExistingItem(const std::wstring& left, const std::wstring& right) {
    BY_HANDLE_FILE_INFORMATION a{}, b{};
    return itemIdentity(left, a) && itemIdentity(right, b) &&
        a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
}

std::wstring confirmedDestination(const std::wstring& expected, bool directory) {
    WIN32_FIND_DATAW data{};
    const HANDLE found = FindFirstFileW(extended(expected).c_str(), &data);
    if (found == INVALID_HANDLE_VALUE) return {};
    FindClose(found);
    if (((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory) return {};
    return join(parentOf(expected), data.cFileName);
}

HRESULT recycleIntoBin(const std::wstring& path) {
    ComPtr<IShellItem> item;
    ComPtr<IShellItem> parent;
    ComPtr<IShellItem> bin;
    ComPtr<IShellItem> recycled;
    ComPtr<ITransferSource> transfer;
    HRESULT hr = shellItem(path, item);
    if (SUCCEEDED(hr)) hr = item->GetParent(parent.put());
    if (SUCCEEDED(hr)) hr = parent->BindToHandler(nullptr, BHID_Transfer,
        __uuidof(ITransferSource), transfer.out());
    if (SUCCEEDED(hr)) hr = SHGetKnownFolderItem(FOLDERID_RecycleBinFolder,
        KF_FLAG_DEFAULT, nullptr, __uuidof(IShellItem), bin.out());
    if (SUCCEEDED(hr)) hr = transfer->RecycleItem(item.get(), bin.get(), TSF_NORMAL, recycled.put());
    if (SUCCEEDED(hr) && recycled) {
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, parentOf(path).c_str(), nullptr);
        return S_OK;
    }
    return FAILED(hr) ? hr : E_FAIL;
}

class Progress final : public IFileOperationProgressSink {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsEqualIID(id, IID_IUnknown) || IsEqualIID(id, __uuidof(IFileOperationProgressSink))) {
            *out = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* item) override {
        record(hr, item); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* item) override {
        record(hr, item); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT hr, IShellItem* item) override {
        record(hr, item); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem*, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT hr, IShellItem* item) override {
        record(hr, item); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }

    HRESULT result = E_PENDING;
    std::wstring path;

private:
    void record(HRESULT hr, IShellItem* item) {
        result = hr;
        if (hr == S_OK) path = shellPath(item);
    }
    ULONG references_ = 1;
};

Outcome performOne(HWND owner, const Operation& operation, const Target& target, bool& aborted) {
    Outcome outcome{target, {}, {}, false, false};
    const bool creating = operation.action == Action::NewFolder;
    const bool recycling = operation.action == Action::Recycle;
    const bool renaming = operation.action == Action::Rename;
    std::wstring expected;

    if (!creating) {
        const DWORD attributes = GetFileAttributesW(extended(target.path).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            outcome.error = winError(GetLastError());
            return outcome;
        }
        if (((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != target.directory) {
            outcome.error = L"原项目的类型已改变，请刷新后重试。";
            return outcome;
        }
        if (parentOf(target.path).empty()) {
            outcome.error = L"请选择驱动器或共享目录中的项目。";
            return outcome;
        }
        if (recycling) {
            const HRESULT hr = recycleIntoBin(target.path);
            outcome.success = hr == S_OK;
            if (!outcome.success) {
                outcome.error = L"无法将此项目移入回收站。 " + shellError(hr);
                // Retain the bookmark for manual recovery if the provider changed the source.
                outcome.uncertain = GetFileAttributesW(extended(target.path).c_str()) == INVALID_FILE_ATTRIBUTES;
            }
            return outcome;
        }
    }

    {
        const std::wstring directory = renaming ? parentOf(target.path) : operation.destination;
        expected = join(directory, renaming || creating ? operation.name : nameOf(target.path));
        if (!creating && expected == target.path) {
            if (renaming) { outcome.success = true; outcome.newPath = target.path; }
            else outcome.error = L"源项目已在目标位置。";
            return outcome;
        }
        if (!creating && !renaming && target.directory && atOrBelow(directory, target.path)) {
            outcome.error = L"目标位置在源文件夹内。";
            return outcome;
        }
        const DWORD attributes = GetFileAttributesW(extended(expected).c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            !(renaming && samePath(expected, target.path) &&
              sameExistingItem(expected, target.path))) {
            outcome.error = L"目标位置已有同名项目。";
            return outcome;
        }
        if (attributes == INVALID_FILE_ATTRIBUTES && !missing(GetLastError())) {
            outcome.error = winError(GetLastError());
            return outcome;
        }
    }

    ComPtr<IFileOperation> job;
    HRESULT hr = CoCreateInstance(__uuidof(FileOperation), nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(IFileOperation), job.out());
    if (FAILED(hr)) { outcome.error = shellError(hr); return outcome; }
    hr = job->SetOwnerWindow(owner);
    if (SUCCEEDED(hr)) {
        // With no confirmation suppression, the Shell retains its progress and cancellation UI.
        hr = job->SetOperationFlags(FOF_NOERRORUI | EarlyFailure);
    }

    ComPtr<IShellItem> source;
    ComPtr<IShellItem> destination;
    if (SUCCEEDED(hr) && !creating) hr = shellItem(target.path, source);
    if (SUCCEEDED(hr) && !renaming) hr = shellItem(operation.destination, destination);
    auto* progress = new Progress;
    if (SUCCEEDED(hr)) {
        switch (operation.action) {
        case Action::Rename: hr = job->RenameItem(source.get(), operation.name.c_str(), progress); break;
        case Action::Move: hr = job->MoveItem(source.get(), destination.get(), nullptr, progress); break;
        case Action::Copy: hr = job->CopyItem(source.get(), destination.get(), nullptr, progress); break;
        case Action::Recycle: break;
        case Action::NewFolder:
            hr = job->NewItem(destination.get(), FILE_ATTRIBUTE_DIRECTORY, operation.name.c_str(), nullptr, progress);
            break;
        }
    }
    const bool started = SUCCEEDED(hr);
    BOOL canceledAny = FALSE;
    if (started) {
        hr = job->PerformOperations();
        job->GetAnyOperationsAborted(&canceledAny);
    }
    if (progress->result == S_OK && !progress->path.empty()) {
        outcome.success = true;
        outcome.newPath = std::move(progress->path);
    } else if (started && SUCCEEDED(hr) && !canceledAny &&
               (SUCCEEDED(progress->result) || progress->result == E_PENDING)) {
        // The Shell can omit the result item for a completed folder move.
        auto actual = confirmedDestination(expected, creating || target.directory);
        if (!actual.empty()) {
            if (creating || operation.action == Action::Copy ||
                (GetFileAttributesW(extended(target.path).c_str()) == INVALID_FILE_ATTRIBUTES &&
                    missing(GetLastError())) ||
                (renaming && actual == expected && samePath(expected, target.path) &&
                    sameExistingItem(actual, target.path))) {
                outcome.success = true;
                outcome.newPath = std::move(actual);
            }
        }
    }
    if (!outcome.success) {
        constexpr HRESULT UserCanceled = static_cast<HRESULT>(0x80270000);
        const bool userCanceled = hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) || hr == UserCanceled ||
            progress->result == HRESULT_FROM_WIN32(ERROR_CANCELLED) || progress->result == UserCanceled;
        aborted = userCanceled || (canceledAny && SUCCEEDED(hr) && progress->result == E_PENDING);
        if (aborted) outcome.error = L"操作已取消。";
        else if (FAILED(progress->result) && progress->result != E_PENDING) outcome.error = shellError(progress->result);
        else if (FAILED(hr)) outcome.error = shellError(hr);
        else outcome.error = L"Windows 未确认操作完成。";
        if (started && !creating && GetFileAttributesW(extended(target.path).c_str()) == INVALID_FILE_ATTRIBUTES)
            outcome.uncertain = true;
    }
    progress->Release();
    return outcome;
}

} // namespace

std::wstring normalize(const std::wstring& raw) {
    std::wstring path = raw;
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (begins(path, L"\\\\?\\UNC\\")) path = L"\\\\" + path.substr(8);
    else if (begins(path, L"\\\\?\\") && path.size() >= 7 && path[5] == L':') path.erase(0, 4);
    const size_t root = rootLength(path);
    if (!root) return {};
    if (path[1] == L':') path[0] = static_cast<wchar_t>(towupper(path[0]));
    while (path.size() > root && path.back() == L'\\') path.pop_back();
    return path;
}

std::wstring extended(const std::wstring& path) {
    if (path.size() < MAX_PATH - 12 || begins(path, L"\\\\?\\")) return path;
    if (begins(path, L"\\\\")) return L"\\\\?\\UNC\\" + path.substr(2);
    return L"\\\\?\\" + path;
}

std::wstring parentOf(const std::wstring& path) {
    const auto root = rootLength(path);
    if (!root || path.size() <= root) return {};
    const auto slash = path.find_last_of(L'\\');
    return path.substr(0, (std::max)(root, slash));
}

std::wstring nameOf(const std::wstring& path) {
    if (path.size() <= rootLength(path)) return path;
    const auto slash = path.find_last_of(L'\\');
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring join(const std::wstring& directory, const std::wstring& name) {
    if (directory.empty()) return name;
    return directory + (directory.back() == L'\\' ? L"" : L"\\") + name;
}

bool samePath(const std::wstring& left, const std::wstring& right) {
    if (left.size() != right.size()) return false;
    if (left == right) return true;
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
        right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool atOrBelow(const std::wstring& path, const std::wstring& ancestor) {
    if (ancestor.empty() || path.size() < ancestor.size()) return false;
    if (!samePath(path.substr(0, ancestor.size()), ancestor)) return false;
    return path.size() == ancestor.size() || ancestor.back() == L'\\' || path[ancestor.size()] == L'\\';
}

std::wstring relocate(const std::wstring& path, const std::wstring& from, const std::wstring& to) {
    if (path.size() == from.size()) return to;
    const auto offset = from.size() + (from.back() == L'\\' ? 0 : 1);
    return join(to, path.substr(offset));
}

std::wstring winError(DWORD code) {
    wchar_t* message = nullptr;
    if (FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, reinterpret_cast<LPWSTR>(&message), 0, nullptr)) {
        std::wstring result = message;
        LocalFree(message);
        while (!result.empty() && iswspace(result.back())) result.pop_back();
        return result;
    }
    wchar_t number[32] = {};
    swprintf(number, 32, L"0x%08lX", static_cast<unsigned long>(code));
    return std::wstring(L"Windows 错误 ") + number;
}

std::wstring validateName(const std::wstring& name) {
    if (name.empty() || name == L"." || name == L".." || name.back() == L'.' || name.back() == L' ')
        return L"请输入有效名称，名称不能以空格或句点结尾。";
    if (std::any_of(name.begin(), name.end(), [](wchar_t c) {
            return c < 32 || wcschr(L"<>:\"/\\|?*", c) != nullptr;
        })) return L"名称包含 Windows 不允许的字符。";
    std::wstring first = name.substr(0, name.find(L'.'));
    while (!first.empty() && first.back() == L' ') first.pop_back();
    for (auto& c : first) c = static_cast<wchar_t>(towupper(c));
    if (first == L"CON" || first == L"PRN" || first == L"AUX" || first == L"NUL" ||
        (first.size() == 4 && (first.compare(0, 3, L"COM") == 0 || first.compare(0, 3, L"LPT") == 0) &&
            wcschr(L"123456789¹²³", first[3]))) return L"这是 Windows 保留的名称。";
    return {};
}

FavoriteStore::FavoriteStore() {
    std::wstring profile;
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (length) {
        profile.resize(length);
        const DWORD copied = GetEnvironmentVariableW(L"LOCALAPPDATA", &profile[0], length);
        profile.resize(copied < length ? copied : 0);
        profile = normalize(profile);
    }
    if (profile.empty()) {
        PWSTR directory = nullptr;
        const HRESULT hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &directory);
        if (FAILED(hr)) { error_ = shellError(hr); return; }
        profile = directory;
        CoTaskMemFree(directory);
    }
    const auto base = join(profile, L"FolderSpace");
    if (!CreateDirectoryW(base.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        error_ = winError(GetLastError());
        return;
    }
    file_ = join(base, L"favorites.dat");
    const auto lockPath = join(base, L"favorites.lock");
    lock_ = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lock_ == INVALID_HANDLE_VALUE) error_ = winError(GetLastError());
}

FavoriteStore::~FavoriteStore() {
    if (lock_ != INVALID_HANDLE_VALUE) CloseHandle(lock_);
}

bool FavoriteStore::load(std::vector<Favorite>& favorites) {
    if (lock_ == INVALID_HANDLE_VALUE) return false;
    HANDLE file = CreateFileW(file_.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) { readable_ = true; return true; }
        error_ = winError(GetLastError());
        return false;
    }
    LARGE_INTEGER size{};
    Bytes data;
    if (GetFileSizeEx(file, &size) && size.QuadPart >= 12 && size.QuadPart <= MaxStoreSize) {
        data.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) ||
            read != data.size()) data.clear();
    }
    CloseHandle(file);
    error_ = L"收藏清单无法读取或格式已损坏，原清单已保留。";
    if (data.size() < 12 || !std::equal(std::begin(StoreMagic), std::end(StoreMagic), data.begin())) return false;
    size_t offset = sizeof(StoreMagic);
    uint32_t count = 0;
    if (!readNumber(data, offset, count) || count > (data.size() - offset) / 9) return false;
    std::vector<Favorite> loaded;
    for (uint32_t i = 0; i < count; ++i) {
        Favorite item;
        if (offset >= data.size()) return false;
        item.needsLocation = data[offset++] != 0;
        if (!readString(data, offset, item.path) || !readString(data, offset, item.alias)) return false;
        item.path = normalize(item.path);
        if (item.path.empty()) return false;
        loaded.push_back(std::move(item));
    }
    if (offset != data.size()) return false;
    favorites = std::move(loaded);
    error_.clear();
    readable_ = true;
    return true;
}

bool FavoriteStore::save(const std::vector<Favorite>& favorites, std::wstring& error) const {
    if (!readable_) { error = error_; return false; }
    Bytes data(std::begin(StoreMagic), std::end(StoreMagic));
    appendNumber(data, static_cast<uint32_t>(favorites.size()));
    for (const auto& item : favorites) {
        data.push_back(item.needsLocation ? 1 : 0);
        if (!appendString(data, item.path) || !appendString(data, item.alias) || data.size() > MaxStoreSize) {
            error = L"收藏清单过大或包含无法保存的文字。";
            return false;
        }
    }
    const auto temp = file_ + L".tmp";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { error = winError(GetLastError()); return false; }
    DWORD written = 0;
    const auto length = static_cast<DWORD>(data.size());
    BOOL ok = WriteFile(file, data.data(), length, &written, nullptr);
    DWORD code = ok ? ERROR_SUCCESS : GetLastError();
    if (ok && written != length) code = ERROR_WRITE_FAULT;
    if (code == ERROR_SUCCESS && !FlushFileBuffers(file)) code = GetLastError();
    CloseHandle(file);
    if (code == ERROR_SUCCESS && !MoveFileExW(temp.c_str(), file_.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) code = GetLastError();
    if (code != ERROR_SUCCESS) {
        DeleteFileW(temp.c_str());
        error = winError(code);
        return false;
    }
    return true;
}

Listing listFolder(const std::wstring& path, HANDLE cancellation, const std::wstring& browseRoot) {
    Listing result;
    std::wstring directory = path;
    if (!browseRoot.empty()) {
        const wchar_t* outside = L"无法打开收藏范围之外的目录。";
        if (!atOrBelow(path, browseRoot)) return {{}, outside};
        for (auto part = path; !samePath(part, browseRoot); part = parentOf(part)) {
            if (canceled(cancellation)) return {};
            const DWORD attrs = GetFileAttributesW(extended(part).c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) return {{}, winError(GetLastError())};
            if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) continue;

            const auto root = resolvedDirectory(browseRoot);
            directory = resolvedDirectory(path);
            if (!atOrBelow(directory, root) || directory.compare(0, root.size(), root) != 0)
                return {{}, outside};
            break;
        }
    }
    if (canceled(cancellation)) return {};
    result.directory = directory;
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(extended(directory).c_str(), GetFileExInfoStandard, &attributes) &&
        !(attributes.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        result.modified = attributes.ftLastWriteTime;
    } else {
        HANDLE folder = CreateFileW(extended(directory).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (folder != INVALID_HANDLE_VALUE) {
            GetFileTime(folder, nullptr, nullptr, &result.modified);
            CloseHandle(folder);
        }
    }
    if (canceled(cancellation)) return {};
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = extended(join(directory, L"*"));
    HANDLE handle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
                                     FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER)
        handle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data,
                                  FindExSearchNameMatch, nullptr, 0);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) result.error = winError(error);
        return result;
    }
    do {
        if (canceled(cancellation)) break;
        if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
        result.entries.push_back({data.cFileName, data.dwFileAttributes,
            (ULONGLONG(data.nFileSizeHigh) << 32) | data.nFileSizeLow, data.ftLastWriteTime});
    } while (FindNextFileW(handle, &data));
    const DWORD error = GetLastError();
    FindClose(handle);
    if (canceled(cancellation)) return {};
    if (error != ERROR_NO_MORE_FILES) result.error = winError(error);
    std::sort(result.entries.begin(), result.entries.end(), [](const Entry& left, const Entry& right) {
        if (left.directory() != right.directory()) return left.directory();
        const int comparison = StrCmpLogicalW(left.name.c_str(), right.name.c_str());
        return comparison == 0 ? left.name < right.name : comparison < 0;
    });
    return result;
}

FolderUsage folderUsage(const std::wstring& directory, HANDLE cancellation) {
    FolderUsage usage;
    const auto addBytes = [&usage](ULONGLONG& total, LONGLONG value) {
        if (value < 0) {
            usage.partial = true;
            return;
        }
        const auto bytes = static_cast<ULONGLONG>(value);
        const auto maximum = (std::numeric_limits<ULONGLONG>::max)();
        if (bytes <= maximum - total) {
            total += bytes;
        } else {
            total = maximum;
            usage.partial = true;
        }
    };
    std::vector<std::wstring> pending{directory};
    alignas(FILE_FULL_DIR_INFO) unsigned char buffer[32 * 1024];
    while (!pending.empty()) {
        if (canceled(cancellation)) return {};
        auto path = std::move(pending.back());
        pending.pop_back();
        HANDLE folder = CreateFileW(extended(path).c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | (path == directory ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
        if (folder == INVALID_HANDLE_VALUE) {
            usage.partial = true;
            continue;
        }
        while (!canceled(cancellation)) {
            if (!GetFileInformationByHandleEx(folder, FileFullDirectoryInfo, buffer, sizeof(buffer))) {
                if (GetLastError() == ERROR_NO_MORE_FILES) usage.available = true;
                else usage.partial = true;
                break;
            }
            usage.available = true;
            for (auto* data = buffer;;) {
                const auto& entry = *reinterpret_cast<const FILE_FULL_DIR_INFO*>(data);
                const std::wstring_view name(entry.FileName, entry.FileNameLength / sizeof(wchar_t));
                // The directory information reports a reparse tag in EaSize for reparse entries.
                const bool link = (entry.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                    (!entry.EaSize || IsReparseTagNameSurrogate(entry.EaSize));
                if (!link && name != L"." && name != L"..") {
                    if (entry.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        pending.push_back(join(path, std::wstring(name)));
                    } else {
                        addBytes(usage.sizeBytes, entry.EndOfFile.QuadPart);
                        addBytes(usage.allocatedBytes, entry.AllocationSize.QuadPart);
                    }
                }
                if (!entry.NextEntryOffset) break;
                data += entry.NextEntryOffset;
            }
        }
        CloseHandle(folder);
    }
    return canceled(cancellation) ? FolderUsage{} : usage;
}

std::vector<std::wstring> pickFolders(HWND owner, bool multiple, bool destination) {
    ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER,
                                   __uuidof(IFileOpenDialog), dialog.out());
    if (FAILED(hr)) {
        MessageBoxW(owner, shellError(hr).c_str(), L"无法打开文件夹选择器", MB_ICONERROR);
        return {};
    }
    FILEOPENDIALOGOPTIONS flags{};
    dialog->GetOptions(&flags);
    flags |= FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
    if (multiple) flags |= FOS_ALLOWMULTISELECT;
    dialog->SetOptions(flags);
    dialog->SetTitle(destination ? L"选择目标文件夹" : L"选择要收藏的文件夹");
    hr = dialog->Show(owner);
    if (FAILED(hr)) {
        if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED))
            MessageBoxW(owner, shellError(hr).c_str(), L"文件夹选择失败", MB_ICONERROR);
        return {};
    }
    ComPtr<IShellItemArray> result;
    std::vector<std::wstring> paths;
    if (FAILED(dialog->GetResults(result.put()))) return paths;
    DWORD count = 0;
    result->GetCount(&count);
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(result->GetItemAt(i, item.put()))) {
            auto path = shellPath(item.get());
            if (!path.empty()) paths.push_back(std::move(path));
        }
    }
    return paths;
}

std::wstring openInShell(const std::wstring& path, bool folder, bool reveal) {
    const auto attributes = GetFileAttributesW(extended(path).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES && !(folder && parentOf(path).empty()))
        return winError(GetLastError());
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != folder) return L"原项目的类型已改变，请刷新后重试。";
    if (reveal && !folder) {
        PIDLIST_ABSOLUTE item = nullptr;
        HRESULT result = SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr);
        if (SUCCEEDED(result)) {
            result = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
            CoTaskMemFree(item);
        }
        return SUCCEEDED(result) ? std::wstring() : shellError(result);
    }
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = folder ? L"explore" : nullptr;
    info.lpFile = path.c_str();
    const auto directory = parentOf(path);
    info.lpDirectory = directory.empty() ? nullptr : directory.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&info)) return {};
    return winError(GetLastError());
}

std::vector<Outcome> perform(HWND owner, const Operation& operation) {
    std::vector<Outcome> results;
    bool aborted = false;
    for (const auto& item : operation.targets) {
        if (aborted) {
            results.push_back({item, {}, L"操作已取消。", false, false});
        } else {
            std::vector<std::wstring> alternatePaths;
            if (item.directory) {
                for (const auto& path : operation.watchedPaths) {
                    if (!atOrBelow(path, item.path) || path.compare(0, item.path.size(), item.path) == 0) continue;
                    if (sameExistingItem(path.substr(0, item.path.size()), item.path)) alternatePaths.push_back(path);
                }
            }
            auto outcome = performOne(owner, operation, item, aborted);
            outcome.alternatePaths = std::move(alternatePaths);
            results.push_back(std::move(outcome));
        }
    }
    return results;
}

} // namespace workspace
