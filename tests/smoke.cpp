#include "../src/workspace.h"

#include <cstdio>
#include <cstdlib>

using namespace workspace;

static void require(bool condition, const char* assertion) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", assertion);
        std::exit(1);
    }
}

static Target target(const std::wstring& root, const wchar_t* name, bool directory = true) {
    return {join(root, name), directory};
}

static std::vector<Outcome> run(Action action, std::vector<Target> targets,
    const std::wstring& destination = {}, const std::wstring& name = {}) {
    return perform(nullptr, {action, std::move(targets), destination, name});
}

static void expectSuccess(const Outcome& item, const char* label) {
    if (!item.success) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, item.error.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string error(bytes > 0 ? bytes : 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, item.error.c_str(), -1, &error[0], bytes, nullptr, nullptr);
        std::fprintf(stderr, "%s: %s\n", label, error.c_str());
    }
    require(item.success, label);
}

static ULONGLONG writeAllocationFixture(const std::wstring& path, DWORD size) {
    const auto file = CreateFileW(path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr,
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(file != INVALID_HANDLE_VALUE, "create allocation fixture");
    const std::vector<char> data(size, 'x');
    DWORD written = 0;
    require(WriteFile(file, data.data(), size, &written, nullptr) && written == size, "write allocation fixture");
    FILE_STANDARD_INFO info{};
    require(GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info)) != 0,
        "read fixture allocated size");
    CloseHandle(file);
    return static_cast<ULONGLONG>(info.AllocationSize.QuadPart);
}

static void writeRegistry(const std::wstring& path, const std::string& json) {
    const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(file != INVALID_HANDLE_VALUE, "create workspace registry fixture");
    DWORD written = 0;
    require(WriteFile(file, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) &&
        written == json.size(), "write workspace registry fixture");
    CloseHandle(file);
}

static void testWorkspaceDiscovery(const std::wstring& root) {
    const auto codex = join(root, L"codex-fixture");
    const auto dsh = join(root, L"dsh-fixture");
    const auto storages = join(dsh, L"storages");
    require(CreateDirectoryW(codex.c_str(), nullptr) && CreateDirectoryW(dsh.c_str(), nullptr) &&
        CreateDirectoryW(storages.c_str(), nullptr), "create isolated workspace registries");
    require(SetEnvironmentVariableW(L"CODEX_HOME", codex.c_str()) &&
        SetEnvironmentVariableW(L"DSH_HOME", dsh.c_str()), "point discovery to test registries");
    const auto codexState = join(codex, L".codex-global-state.json");
    const auto dshState = join(storages, L"workspace.json");
    writeRegistry(codexState, u8R"({
      "local-projects": {
        "first": {"name":"项目一","rootPaths":["C:\\Work\\Shared","C:\\WORK\\shared","relative"]},
        "second": {"name":"项目二","rootPaths":["D:\\Work\\\u9879\u76ee"]}
      },
      "project-order":["second","first"],
      "thread-workspace-root-hints":{"ignored":"C:\\Work\\ThreadOnly"}
    })");
    writeRegistry(dshState, "\xef\xbb\xbf" + std::string(u8R"({
      "global":{"workspaceIds":["shared","dsh"]},
      "tables":{"workspaces":{
        "unlisted":{"path":"C:\\Work\\Removed"},
        "shared":{"path":"c:\\work\\shared\\","title":"Shared"},
        "dsh":{"path":"C:\\Work\\Harness","title":"深度求索","sessionIds":["ignore-this"]}
      }}
    })"));
    const auto detected = discoverWorkspaces();
    require(detected.codex.readable && detected.deepSeek.readable && detected.codex.folders.size() == 2 &&
        detected.deepSeek.folders.size() == 2, "keep workspaces separate and deduplicate within each platform");
    require(detected.codex.folders[0].path == L"D:\\Work\\项目", "read Unicode paths and Codex order");
    require(samePath(detected.codex.folders[1].path, detected.deepSeek.folders[0].path) &&
        detected.codex.folders[1].alias == L"项目一" && detected.deepSeek.folders[0].alias == L"Shared" &&
        detected.deepSeek.folders[1].alias == L"深度求索", "preserve each platform's title for shared paths");
    writeRegistry(codexState, R"({"electron-saved-workspace-roots":["C:\\Legacy"]})");
    writeRegistry(dshState, "{ incomplete");
    const auto legacy = discoverWorkspaces();
    require(legacy.codex.readable && !legacy.deepSeek.readable && legacy.codex.folders.size() == 1 &&
        legacy.codex.folders[0].path == L"C:\\Legacy", "support older Codex and recover from an invalid second registry");
}

int wmain(int argc, wchar_t** argv) {
    require(argc >= 2 && argc <= 4, "pass an empty fixture directory, optionally --recycle and a cross-volume destination");
    require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM initialization");
    const auto root = normalize(argv[1]);
    require(!root.empty(), "absolute fixture directory");
    require(SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str()) != FALSE, "isolate profile");
    testWorkspaceDiscovery(root);
    const auto working = target(root, L"管理 测试");
    require(CreateDirectoryW(working.path.c_str(), nullptr) != 0, "create fixture");
    require(listFolder(working.path, nullptr).entries.empty(), "empty directory");
    const auto source = target(working.path, L"源");
    const auto destination = target(working.path, L"目标");
    require(CreateDirectoryW(source.path.c_str(), nullptr) != 0, "create source");
    require(CreateDirectoryW(destination.path.c_str(), nullptr) != 0, "create destination");
    require(listFolder(source.path, nullptr, working.path).error.empty(), "browse child of favorite");
    require(!listFolder(working.path, nullptr, source.path).error.empty(), "block parent of favorite");
    require(!listFolder(destination.path, nullptr, source.path).error.empty(), "block sibling of favorite");
    const auto emptyUsage = folderUsage(destination.path, nullptr);
    require(emptyUsage.available && !emptyUsage.partial && emptyUsage.sizeBytes == 0 &&
        emptyUsage.allocatedBytes == 0, "empty folder totals");
    const auto usagePath = join(working.path, L"磁盘占用");
    const auto usageChild = join(usagePath, L"子目录");
    require(CreateDirectoryW(usagePath.c_str(), nullptr) && CreateDirectoryW(usageChild.c_str(), nullptr),
        "create nested usage fixture");
    constexpr DWORD directSize = 4500;
    constexpr DWORD nestedSize = 9000;
    const auto allocated = writeAllocationFixture(join(usagePath, L"直接文件"), directSize) +
        writeAllocationFixture(join(usageChild, L"子目录文件"), nestedSize);
    const auto usage = folderUsage(usagePath, nullptr);
    require(usage.available && !usage.partial && usage.sizeBytes == directSize + nestedSize &&
        usage.allocatedBytes == allocated, "sum nested file sizes and allocated sizes");
    const auto cancel = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    require(cancel && !folderUsage(usagePath, cancel).available, "cancel disk usage scan");
    CloseHandle(cancel);
    const auto usageFolder = CreateFileW(usagePath.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    require(usageFolder != INVALID_HANDLE_VALUE, "open folder to set modification date");
    const SYSTEMTIME chosenDate{2024, 6, 0, 21, 13, 45, 0, 0};
    FILETIME changed{};
    require(SystemTimeToFileTime(&chosenDate, &changed) && SetFileTime(usageFolder, nullptr, nullptr, &changed),
        "set folder modification date");
    CloseHandle(usageFolder);
    const auto datedListing = listFolder(usagePath, nullptr, working.path);
    require(CompareFileTime(&datedListing.modified, &changed) == 0, "list folder's own modification date");
    const auto first = target(source.path, L"文档 2.txt", false);
    const auto second = target(source.path, L"文档 10.txt", false);
    for (const auto& file : {first, second}) {
        const auto handle = CreateFileW(file.path.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(handle != INVALID_HANDLE_VALUE, "create fixture file");
        DWORD written = 0;
        require(WriteFile(handle, "data", 4, &written, nullptr) && written == 4, "write fixture");
        CloseHandle(handle);
    }
    auto created = run(Action::NewFolder, {source}, source.path, L"子目录");
    expectSuccess(created[0], "create directory through Shell");
    auto listing = listFolder(source.path, nullptr);
    require(listing.error.empty() && listing.entries.size() == 3, "enumerate immediate children");
    require(listing.entries[0].directory() && listing.entries[1].name == L"文档 2.txt" &&
        listing.entries[2].name == L"文档 10.txt" && listing.entries[1].size == 4, "order and file metadata");
    require(!listFolder(join(source.path, L"missing"), nullptr).error.empty(), "missing path");
    require(!validateName(L"CON.txt").empty() && validateName(L"中文.txt").empty(), "name validation");

    auto copied = run(Action::Copy, {first}, destination.path);
    expectSuccess(copied[0], "copy file");
    copied = run(Action::Copy, {first, second}, destination.path);
    require(!copied[0].success, "skip conflict");
    expectSuccess(copied[1], "continue after conflict");
    auto moved = run(Action::Move, {{created[0].newPath, true}}, destination.path);
    expectSuccess(moved[0], "move folder");
    require(GetFileAttributesW(created[0].newPath.c_str()) == INVALID_FILE_ATTRIBUTES, "source moved");
    auto renamed = run(Action::Rename, {{moved[0].newPath, true}}, {}, L"新名称");
    expectSuccess(renamed[0], "rename folder");
    require(atOrBelow(join(renamed[0].newPath, L"子"), renamed[0].newPath) &&
        !atOrBelow(renamed[0].newPath + L"后缀", renamed[0].newPath), "path component boundaries");
    require(relocate(join(moved[0].newPath, L"子"), moved[0].newPath, renamed[0].newPath) ==
        join(renamed[0].newPath, L"子"), "update descendant path");

    std::vector<Favorite> favorites;
    std::wstring error;
    {
        FavoriteStore store;
        require(store.load(favorites) && favorites.empty(), "initial empty favorites");
        require(store.save({{renamed[0].newPath, L"别名", true}, {source.path, L"", false}}, error),
            "persist UTF-8 paths, alias, and pending state");
        const auto handle = CreateFileW(join(root, L"FolderSpace\\favorites.dat").c_str(),
            GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(handle != INVALID_HANDLE_VALUE, "lock destination to simulate failure");
        require(!store.save({}, error), "atomic replace reports sharing failure");
        CloseHandle(handle);
    }
    {
        FavoriteStore store;
        require(store.load(favorites) && favorites.size() == 2 && favorites[0].needsLocation &&
            favorites[0].path == renamed[0].newPath && favorites[0].alias == L"别名", "load last complete state");
    }
    bool recycle = false;
    std::wstring crossDestination;
    for (int i = 2; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--recycle") recycle = true;
        else crossDestination = normalize(argv[i]);
    }
    if (!crossDestination.empty()) {
        auto across = run(Action::Move, {source}, crossDestination);
        expectSuccess(across[0], "move a populated folder across volumes");
        require(GetFileAttributesW(source.path.c_str()) == INVALID_FILE_ATTRIBUTES &&
            listFolder(across[0].newPath, nullptr).entries.size() == 2, "verify cross-volume move");
    }
    if (recycle) {
        const auto recycled = run(Action::Recycle, {{renamed[0].newPath, true}});
        expectSuccess(recycled[0], "recycle fixture folder");
        require(GetFileAttributesW(renamed[0].newPath.c_str()) == INVALID_FILE_ATTRIBUTES, "fixture moved to recycle bin");
    }
    CoUninitialize();
    std::puts("PathRoost smoke tests passed.");
    return 0;
}
