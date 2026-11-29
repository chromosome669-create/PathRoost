#include "workspace.h"

#include <shlobj.h>
#include <algorithm>
#include <string_view>
#include <utility>

namespace workspace {
namespace {

using View = std::wstring_view;
using Object = std::vector<std::pair<std::wstring, View>>;
constexpr DWORD MaxRegistryBytes = 16 * 1024 * 1024;

int hexDigit(wchar_t ch) {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
    if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
    return -1;
}

// Views point into the registry buffer. Only known field names and workspace strings are decoded.
class JsonReader {
public:
    explicit JsonReader(View source) : source_(source) {}

    bool take(wchar_t ch) {
        space();
        if (position_ == source_.size() || source_[position_] != ch) return false;
        ++position_;
        return true;
    }

    bool done() {
        space();
        return position_ == source_.size();
    }

    bool string(std::wstring* target = nullptr) {
        if (!take(L'"')) return false;
        while (position_ < source_.size()) {
            wchar_t ch = source_[position_++];
            if (ch == L'"') return true;
            if (ch < 0x20) return false;
            if (ch == L'\\') {
                if (position_ == source_.size()) return false;
                ch = source_[position_++];
                switch (ch) {
                case L'"': case L'\\': case L'/': break;
                case L'b': ch = L'\b'; break;
                case L'f': ch = L'\f'; break;
                case L'n': ch = L'\n'; break;
                case L'r': ch = L'\r'; break;
                case L't': ch = L'\t'; break;
                case L'u': {
                    if (source_.size() - position_ < 4) return false;
                    int value = 0;
                    for (int i = 0; i < 4; ++i) {
                        const int digit = hexDigit(source_[position_++]);
                        if (digit < 0) return false;
                        value = value * 16 + digit;
                    }
                    ch = static_cast<wchar_t>(value);
                    break;
                }
                default: return false;
                }
            }
            if (target) target->push_back(ch);
        }
        return false;
    }

    bool value(View& result, unsigned depth = 0) {
        space();
        const auto start = position_;
        if (depth >= 64 || start == source_.size()) return false;
        const auto first = source_[start];
        if (first == L'"') {
            if (!string()) return false;
        } else if (first == L'{' || first == L'[') {
            ++position_;
            const bool isObject = first == L'{';
            const wchar_t end = isObject ? L'}' : L']';
            if (!take(end)) {
                do {
                    View child;
                    if (isObject && (!string() || !take(L':'))) return false;
                    if (!value(child, depth + 1)) return false;
                } while (take(L','));
                if (!take(end)) return false;
            }
        } else if (first == L'n' || first == L't' || first == L'f') {
            const View token = first == L'n' ? L"null" : (first == L't' ? L"true" : L"false");
            if (source_.substr(position_, token.size()) != token) return false;
            position_ += token.size();
        } else {
            if (first == L'-') ++position_;
            if (position_ < source_.size() && source_[position_] == L'0') ++position_;
            else if (!digits()) return false;
            if (position_ < source_.size() && source_[position_] == L'.') {
                ++position_;
                if (!digits()) return false;
            }
            if (position_ < source_.size() && (source_[position_] == L'e' || source_[position_] == L'E')) {
                ++position_;
                if (position_ < source_.size() && (source_[position_] == L'+' || source_[position_] == L'-')) ++position_;
                if (!digits()) return false;
            }
        }
        result = source_.substr(start, position_ - start);
        return true;
    }

private:
    bool digits() {
        const auto start = position_;
        while (position_ < source_.size() && source_[position_] >= L'0' && source_[position_] <= L'9')
            ++position_;
        return position_ != start;
    }

    void space() {
        while (position_ < source_.size() && (source_[position_] == L' ' || source_[position_] == L'\t' ||
            source_[position_] == L'\r' || source_[position_] == L'\n')) ++position_;
    }

    View source_;
    size_t position_ = 0;
};

bool object(View input, Object& fields) {
    JsonReader reader(input);
    if (!reader.take(L'{')) return false;
    if (reader.take(L'}')) return reader.done();
    do {
        std::wstring name;
        View value;
        if (!reader.string(&name) || !reader.take(L':') || !reader.value(value)) return false;
        fields.emplace_back(std::move(name), value);
    } while (reader.take(L','));
    return reader.take(L'}') && reader.done();
}

View field(const Object& fields, View name) {
    const auto found = std::find_if(fields.begin(), fields.end(), [name](const auto& member) {
        return member.first == name;
    });
    return found == fields.end() ? View{} : found->second;
}

std::wstring stringValue(View input) {
    JsonReader reader(input);
    std::wstring value;
    if (!reader.string(&value) || !reader.done()) return {};
    return value;
}

std::vector<std::wstring> strings(View input) {
    JsonReader reader(input);
    std::vector<std::wstring> result;
    if (!reader.take(L'[') || reader.take(L']')) return result;
    do {
        View item;
        if (!reader.value(item)) return {};
        auto text = stringValue(item);
        if (!text.empty()) result.push_back(std::move(text));
    } while (reader.take(L','));
    if (!reader.take(L']') || !reader.done()) return {};
    return result;
}

std::wstring readRegistry(const std::wstring& path) {
    const auto file = CreateFileW(extended(path).c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    std::string bytes;
    DWORD read = 0;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= MaxRegistryBytes) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        if (!ReadFile(file, &bytes[0], static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size())
            bytes.clear();
    }
    CloseHandle(file);
    if (bytes.empty()) return {};
    const size_t offset = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
    const auto byteCount = static_cast<int>(bytes.size() - offset);
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data() + offset, byteCount, nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data() + offset, byteCount, &result[0], count) != count)
        return {};
    return result;
}

std::wstring environment(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (!size) return {};
    std::wstring result(size, L'\0');
    const DWORD count = GetEnvironmentVariableW(name, &result[0], size);
    if (!count || count >= size) return {};
    result.resize(count);
    return result;
}

std::wstring profileDirectory() {
    auto profile = normalize(environment(L"USERPROFILE"));
    if (!profile.empty()) return profile;
    PWSTR path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &path))) {
        profile = normalize(path);
        CoTaskMemFree(path);
    }
    return profile;
}

std::wstring registryHome(const std::wstring& profile, const wchar_t* variable, const wchar_t* fallback) {
    const auto configured = environment(variable);
    if (!configured.empty()) return normalize(configured);
    return profile.empty() ? std::wstring{} : join(profile, fallback);
}

void addFolder(WorkspaceGroup& group, std::wstring path, std::wstring title = {}) {
    if (std::any_of(path.begin(), path.end(), [](wchar_t ch) { return ch < 0x20; })) return;
    path = normalize(path);
    if (path.empty() || (path[1] == L':' && (path[0] < L'A' || path[0] > L'Z'))) return;
    for (auto& ch : title) if (ch < 0x20) ch = L' ';
    const auto found = std::find_if(group.folders.begin(), group.folders.end(), [&path](const Favorite& item) {
        return samePath(item.path, path);
    });
    if (found == group.folders.end())
        group.folders.push_back({std::move(path), std::move(title), false});
    else if (found->alias.empty())
        found->alias = std::move(title);
}

void readCodex(WorkspaceGroup& group, const std::wstring& home) {
    if (home.empty()) return;
    const auto document = readRegistry(join(home, L".codex-global-state.json"));
    Object root;
    if (!object(document, root)) return;
    const auto projects = field(root, L"local-projects");
    const auto legacy = field(root, L"electron-saved-workspace-roots");
    const auto order = strings(field(root, L"project-order"));
    if (!projects.empty()) {
        Object rows;
        if (!object(projects, rows)) return;
        group.readable = true;
        const auto collect = [&group](View input) {
            Object row;
            if (!object(input, row)) return;
            const auto title = stringValue(field(row, L"name"));
            for (auto& path : strings(field(row, L"rootPaths"))) addFolder(group, std::move(path), title);
        };
        for (const auto& id : order) collect(field(rows, id));
        for (const auto& row : rows) {
            if (std::find(order.begin(), order.end(), row.first) == order.end()) collect(row.second);
        }
    } else if (!legacy.empty() && legacy.front() == L'[') {
        group.readable = true;
        for (auto& path : strings(legacy)) addFolder(group, std::move(path));
    }
}

void readDeepSeek(WorkspaceGroup& group, const std::wstring& home) {
    if (home.empty()) return;
    const auto document = readRegistry(join(home, L"storages\\workspace.json"));
    Object root;
    Object tables;
    Object rows;
    if (!object(document, root) || !object(field(root, L"tables"), tables) ||
        !object(field(tables, L"workspaces"), rows)) return;
    group.readable = true;
    const auto collect = [&group](View input) {
        Object row;
        if (object(input, row))
            addFolder(group, stringValue(field(row, L"path")), stringValue(field(row, L"title")));
    };
    Object global;
    const auto order = object(field(root, L"global"), global) ? field(global, L"workspaceIds") : View{};
    if (order.empty()) {
        for (const auto& row : rows) collect(row.second);
    } else {
        for (const auto& id : strings(order)) collect(field(rows, id));
    }
}

} // namespace

WorkspaceScan discoverWorkspaces() {
    WorkspaceScan scan;
    const auto profile = profileDirectory();
    readCodex(scan.codex, registryHome(profile, L"CODEX_HOME", L".codex"));
    readDeepSeek(scan.deepSeek, registryHome(profile, L"DSH_HOME", L".dsh"));
    return scan;
}

} // namespace workspace
