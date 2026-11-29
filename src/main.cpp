#include "workspace.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <algorithm>
#include <iterator>
#include <map>
#include <memory>
#include <utility>

using namespace workspace;

namespace {

constexpr wchar_t ClassName[] = L"FolderSpace.Window";
constexpr wchar_t AppTitle[] = L"路径坞 · PathRoost";
constexpr UINT ListingMessage = WM_APP + 1;
constexpr UINT JobMessage = WM_APP + 2;
constexpr UINT ActivateMessage = WM_APP + 3;
constexpr UINT FolderUsageMessage = WM_APP + 4;
constexpr COLORREF Background = RGB(249, 248, 245);
constexpr COLORREF Surface = RGB(255, 255, 255);
constexpr COLORREF Ink = RGB(31, 37, 46);
constexpr COLORREF Subtle = RGB(90, 99, 112);
constexpr COLORREF Line = RGB(228, 229, 233);
constexpr COLORREF Accent = RGB(35, 96, 192);
constexpr COLORREF Selection = RGB(229, 239, 255);

enum Id {
    Home = 100, Up, Breadcrumb, Add, Actions, Favorites, Contents, FolderInfo, Filter, FilterText, Workspaces,
    CodexTab, DeepSeekTab,
    Browse = 200, Reveal, CopyPath, Alias, MoveUp, MoveDown, Remove, Relink,
    Rename, CopyTo, MoveTo, Recycle, NewFolder, Refresh, RetrySave, BookmarkWorkspace,
    FirstAncestor = 1000
};

struct LocationJob {
    HWND window;
    unsigned generation;
    HANDLE cancellation;
    std::wstring path;
    std::wstring root;
};

struct ListingResult {
    unsigned generation;
    Listing listing;
};

struct FolderUsageResult {
    unsigned generation;
    FolderUsage usage;
};

enum class JobType { AddFolders, Open, Operation, Workspaces };
struct Job {
    HWND window = nullptr;
    JobType type;
    std::vector<std::wstring> paths;
    Target target;
    bool reveal = false;
    Operation operation;
    std::vector<Outcome> outcomes;
    WorkspaceScan discovered;
    std::wstring error;
    size_t skipped = 0;
};

DWORD WINAPI loadLocation(void* data) {
    std::unique_ptr<LocationJob> job(static_cast<LocationJob*>(data));
    auto listing = std::make_unique<ListingResult>();
    listing->generation = job->generation;
    if (WaitForSingleObject(job->cancellation, 0) != WAIT_OBJECT_0)
        listing->listing = listFolder(job->path, job->cancellation, job->root);
    const auto directory = listing->listing.error.empty() ? listing->listing.directory : std::wstring{};
    auto usage = std::make_unique<FolderUsageResult>();
    usage->generation = job->generation;
    if (PostMessageW(job->window, ListingMessage, 0, reinterpret_cast<LPARAM>(listing.get()))) {
        listing.release();
        if (!directory.empty() && WaitForSingleObject(job->cancellation, 0) != WAIT_OBJECT_0) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            usage->usage = folderUsage(directory, job->cancellation);
        }
    }
    CloseHandle(job->cancellation);
    if (PostMessageW(job->window, FolderUsageMessage, 0, reinterpret_cast<LPARAM>(usage.get()))) usage.release();
    return 0;
}

DWORD WINAPI runJob(void* data) {
    std::unique_ptr<Job> job(static_cast<Job*>(data));
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (job->type == JobType::AddFolders) {
        auto& paths = job->paths;
        paths.erase(std::remove_if(paths.begin(), paths.end(), [&job](std::wstring& path) {
            path = normalize(path);
            const DWORD attr = GetFileAttributesW(extended(path).c_str());
            if (!path.empty() && attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
            ++job->skipped;
            return true;
        }), paths.end());
    } else if (job->type == JobType::Workspaces) {
        job->discovered = discoverWorkspaces();
    } else if (FAILED(initialized)) {
        job->error = L"无法启动 Windows 文件操作。";
    } else if (job->type == JobType::Open) {
        job->error = openInShell(job->target.path, job->target.directory, job->reveal);
    } else {
        job->outcomes = perform(job->window, job->operation);
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    if (PostMessageW(job->window, JobMessage, 0, reinterpret_cast<LPARAM>(job.get()))) job.release();
    return 0;
}

struct ActiveRead {
    unsigned generation;
    HANDLE thread;
    HANDLE cancel;
};

struct FilterState {
    bool open = false;
    std::wstring query;
};

struct ListPosition {
    std::wstring top;
    std::wstring selected;
};

struct DirectoryView {
    FilterState filter;
    ListPosition position;
};

bool matches(const std::wstring& name, const std::wstring& query) {
    return !name.empty() && FindStringOrdinal(FIND_FROMSTART, name.c_str(), static_cast<int>(name.size()),
        query.c_str(), static_cast<int>(query.size()), TRUE) >= 0;
}

RECT bounds(HWND window) {
    RECT r{};
    GetClientRect(window, &r);
    return r;
}

int hitFavorite(HWND list, POINT point) {
    const auto hit = SendMessageW(list, LB_ITEMFROMPOINT, 0, MAKELPARAM(point.x, point.y));
    RECT item{};
    if (HIWORD(hit) || SendMessageW(list, LB_GETITEMRECT, LOWORD(hit),
                                   reinterpret_cast<LPARAM>(&item)) == LB_ERR || !PtInRect(&item, point))
        return -1;
    return LOWORD(hit);
}

void fill(HDC dc, const RECT& r, COLORREF color) {
    SetDCBrushColor(dc, color);
    FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void rounded(HDC dc, RECT r, int radius, COLORREF color) {
    auto oldBrush = SelectObject(dc, GetStockObject(DC_BRUSH));
    auto oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
    SetDCBrushColor(dc, color);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
}

void drawText(HDC dc, HFONT font, const std::wstring& text, RECT r, COLORREF color,
              UINT format = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX) {
    auto old = SelectObject(dc, font);
    SetTextColor(dc, color);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &r, format);
    SelectObject(dc, old);
}

void drawGlyph(HDC dc, int x, int y, int size, bool folder) {
    if (folder) {
        rounded(dc, {x + size / 12, y + size / 5, x + size * 11 / 12, y + size * 4 / 5},
                size / 5, RGB(64, 125, 219));
        rounded(dc, {x + size / 12, y + size / 9, x + size * 5 / 11, y + size / 2},
                size / 5, RGB(64, 125, 219));
        rounded(dc, {x + size / 12, y + size / 3, x + size * 11 / 12, y + size * 8 / 9},
                size / 5, RGB(101, 165, 247));
        fill(dc, {x + size / 5, y + size * 4 / 10, x + size * 4 / 5, y + size * 4 / 10 + 1},
             RGB(150, 193, 251));
    } else {
        rounded(dc, {x + size / 5, y + size / 10, x + size * 4 / 5, y + size * 9 / 10},
                size / 5, RGB(211, 224, 241));
        for (int line = 4; line <= 6; ++line)
            fill(dc, {x + size / 3, y + size * line / 10,
                x + size * 2 / 3, y + size * line / 10 + 1}, RGB(128, 149, 177));
    }
}

void alert(HWND owner, const wchar_t* title, const std::wstring& message) {
    MessageBoxW(owner, message.c_str(), title, MB_OK | MB_ICONINFORMATION);
}

struct TextPrompt {
    const wchar_t* title;
    const wchar_t* label;
    std::wstring value;
    bool diskName;
};

INT_PTR CALLBACK textDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* prompt = reinterpret_cast<TextPrompt*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        prompt = reinterpret_cast<TextPrompt*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(prompt));
        SetWindowTextW(dialog, prompt->title);
        HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        const auto control = [dialog, font](DWORD ex, const wchar_t* kind, const wchar_t* text,
            DWORD style, RECT rect, int id) {
            MapDialogRect(dialog, &rect);
            HWND child = CreateWindowExW(ex, kind, text, WS_CHILD | WS_VISIBLE | style,
                rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                dialog, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
            return child;
        };
        control(0, L"STATIC", prompt->label, SS_LEFT, {12, 11, 236, 26}, 0);
        HWND edit = control(WS_EX_CLIENTEDGE, L"EDIT", prompt->value.c_str(),
            WS_TABSTOP | ES_AUTOHSCROLL, {12, 29, 236, 44}, 101);
        control(0, L"BUTTON", L"确定", WS_TABSTOP | BS_DEFPUSHBUTTON, {122, 56, 175, 74}, IDOK);
        control(0, L"BUTTON", L"取消", WS_TABSTOP, {183, 56, 236, 74}, IDCANCEL);
        SendMessageW(dialog, DM_SETDEFID, IDOK, 0);
        SendMessageW(edit, EM_LIMITTEXT, 255, 0);
        SetFocus(edit);
        const size_t dot = prompt->diskName ? prompt->value.find_last_of(L'.') : std::wstring::npos;
        SendMessageW(edit, EM_SETSEL, 0, dot != 0 && dot != std::wstring::npos ? dot : -1);
        return FALSE;
    }
    if (message == WM_COMMAND && LOWORD(wParam) == IDOK && prompt) {
        wchar_t value[256] = {};
        GetDlgItemTextW(dialog, 101, value, static_cast<int>(std::size(value)));
        if (prompt->diskName) {
            const auto error = validateName(value);
            if (!error.empty()) { alert(dialog, L"请检查名称", error); return TRUE; }
        }
        prompt->value = value;
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL)) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

bool askText(HWND owner, TextPrompt& prompt) {
    struct alignas(DWORD) DialogTemplate {
        DLGTEMPLATE header;
        WORD menu, windowClass, title;
    } layout{};
    layout.header.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER;
    layout.header.cx = 248;
    layout.header.cy = 86;
    return DialogBoxIndirectParamW(GetModuleHandleW(nullptr), &layout.header, owner, textDialog,
                                   reinterpret_cast<LPARAM>(&prompt)) == IDOK;
}

std::wstring displayName(const Favorite& favorite) {
    return favorite.alias.empty() ? nameOf(favorite.path) : favorite.alias;
}

std::wstring sizeText(ULONGLONG bytes) {
    if (bytes < 1024) return std::to_wstring(bytes) + L" B";
    constexpr const wchar_t* units[] = {L"KB", L"MB", L"GB", L"TB", L"PB", L"EB"};
    double number = static_cast<double>(bytes) / 1024.0;
    size_t unit = 0;
    while (number >= 1024.0 && unit + 1 < std::size(units)) { number /= 1024.0; ++unit; }
    wchar_t buffer[40] = {};
    swprintf(buffer, std::size(buffer), L"%.1f %ls", number, units[unit]);
    return buffer;
}

std::wstring dateText(const FILETIME& time) {
    SYSTEMTIME utc{};
    SYSTEMTIME stamp{};
    if (!FileTimeToSystemTime(&time, &utc) || !SystemTimeToTzSpecificLocalTimeEx(nullptr, &utc, &stamp)) return {};
    wchar_t buffer[40] = {};
    swprintf(buffer, std::size(buffer), L"%04u-%02u-%02u  %02u:%02u",
        stamp.wYear, stamp.wMonth, stamp.wDay, stamp.wHour, stamp.wMinute);
    return buffer;
}

class App {
public:
    HWND window = nullptr;
    bool shortcut(const MSG& message);
    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK favoritesProc(HWND window, UINT message, WPARAM wParam,
                                          LPARAM lParam, UINT_PTR id, DWORD_PTR data);

private:
    FavoriteStore store;
    std::vector<Favorite> favorites;
    WorkspaceScan discovered;
    std::vector<Entry> entries;
    std::vector<int> favoriteRows;
    std::vector<int> entryRows;
    FilterState favoriteFilter;
    FilterState codexFilter;
    FilterState deepSeekFilter;
    DirectoryView directoryView;
    std::map<std::wstring, DirectoryView> directoryViews;
    std::vector<ActiveRead> reads;
    std::vector<Favorite> stagedFavorites;
    std::wstring browseRoot;
    std::wstring location;
    std::wstring status;
    std::wstring listingError;
    FILETIME folderModified{};
    unsigned generation = 0;
    UINT dpi = 96;
    bool reading = false;
    bool busy = false;
    bool writingDisk = false;
    bool unsaved = false;
    bool changingFilter = false;
    bool showingWorkspaces = false;
    bool readingWorkspaces = false;
    Id workspaceTab = CodexTab;
    HFONT font = nullptr;
    HFONT small = nullptr;
    HFONT medium = nullptr;
    HFONT title = nullptr;
    HIMAGELIST images = nullptr;
    HWND favoriteList = nullptr;
    HWND directoryList = nullptr;
    HWND folderInfo = nullptr;
    HWND filterButton = nullptr;
    HWND filterEdit = nullptr;
    HWND add = nullptr;
    HWND home = nullptr;
    HWND up = nullptr;
    HWND breadcrumb = nullptr;
    HWND actions = nullptr;
    HWND refresh = nullptr;
    HWND workspaces = nullptr;
    HWND codexTab = nullptr;
    HWND deepSeekTab = nullptr;

    int px(int dip) const { return MulDiv(dip, static_cast<int>(dpi), 96); }
    bool browsing() const { return !location.empty(); }
    bool workspacePage() const { return showingWorkspaces && !browsing(); }
    FilterState& homeFilter() {
        if (!showingWorkspaces) return favoriteFilter;
        return workspaceTab == CodexTab ? codexFilter : deepSeekFilter;
    }
    const FilterState& homeFilter() const {
        if (!showingWorkspaces) return favoriteFilter;
        return workspaceTab == CodexTab ? codexFilter : deepSeekFilter;
    }
    FilterState& activeFilter() { return browsing() ? directoryView.filter : homeFilter(); }
    const WorkspaceGroup& workspaceGroup() const {
        return workspaceTab == CodexTab ? discovered.codex : discovered.deepSeek;
    }
    size_t homeSize() const { return showingWorkspaces ? workspaceGroup().folders.size() : favorites.size(); }
    const Favorite& homeFolder(int index) const {
        return showingWorkspaces ? workspaceGroup().folders[index] : favorites[index];
    }
    HWND homeFocus() const;
    int favoriteCount() const;
    int favoriteSource(int row) const;
    int entryCount() const;
    int entrySource(int row) const;
    std::wstring browseParent(const std::wstring& path) const;
    int favoriteIndex() const;
    LRESULT message(UINT message, WPARAM wParam, LPARAM lParam);
    bool create();
    void scale();
    void layout();
    void paint();
    void drawControl(const DRAWITEMSTRUCT& record);
    LRESULT notify(NMHDR* header);
    void setStatus(std::wstring text);
    void go(std::wstring path);
    void requestListing();
    void finishListing(ListingResult& result);
    void finishFolderUsage(const FolderUsageResult& result);
    void setFolderInfo(const std::wstring& size, const std::wstring& usage);
    void cancelListings();
    void updateFavorites(int selected = -1, bool selectNearby = true);
    ListPosition directoryPosition() const;
    void updateDirectory(const ListPosition& position);
    void syncFilter();
    void setFilterOpen(bool open);
    void changeFilter();
    bool saveFavorites(std::vector<Favorite> next, int selected = -1);
    bool retrySave();
    bool launch(std::unique_ptr<Job> job);
    void finishJob(Job& job);
    void toggleWorkspaces();
    void selectWorkspaceTab(Id tab);
    void scanWorkspaces();
    std::wstring workspaceStatus() const;
    void startOperation(Operation operation);
    void finishOperation(Job& job);
    std::vector<Target> selected() const;
    void addPaths(std::vector<std::wstring> paths, bool verify);
    void activateSelection();
    void contextMenu(POINT where, bool mouse);
    void ancestorsMenu();
    void command(int id);
    void copyPath(const std::wstring& path);
};

HWND button(HWND parent, const wchar_t* label, int id) {
    return CreateWindowExW(0, L"BUTTON", label, WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
        0, 0, 0, 0, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
}

bool App::create() {
    const auto instance = GetModuleHandleW(nullptr);
    dpi = GetDpiForWindow(window);
    if (!dpi) dpi = 96;
    add = button(window, L"＋  添加文件夹", Add);
    home = button(window, L"‹  返回收藏", Home);
    up = button(window, L"↑  上一级", Up);
    breadcrumb = button(window, L"", Breadcrumb);
    actions = button(window, L"操作  ⋯", Actions);
    refresh = button(window, L"刷新", Refresh);
    workspaces = button(window, L"工作空间", Workspaces);
    codexTab = button(window, L"Codex", CodexTab);
    deepSeekTab = button(window, L"DeepSeek Harness", DeepSeekTab);
    filterButton = button(window, L"筛选", Filter);
    filterEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL,
        0, 0, 0, 0, window, reinterpret_cast<HMENU>(FilterText), instance, nullptr);
    favoriteList = CreateWindowExW(0, L"LISTBOX", L"",
        WS_CHILD | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT |
        LBS_OWNERDRAWFIXED | LBS_HASSTRINGS, 0, 0, 0, 0, window,
        reinterpret_cast<HMENU>(Favorites), instance, nullptr);
    directoryList = CreateWindowExW(0, WC_LISTVIEWW, L"",
        WS_CHILD | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
        0, 0, 0, 0, window, reinterpret_cast<HMENU>(Contents), instance, nullptr);
    folderInfo = CreateWindowExW(0, L"STATIC", L"",
        WS_CHILD | SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX,
        0, 0, 0, 0, window, reinterpret_cast<HMENU>(FolderInfo), instance, nullptr);
    if (!add || !home || !up || !breadcrumb || !actions || !refresh || !favoriteList || !directoryList ||
        !folderInfo || !filterButton || !filterEdit || !workspaces || !codexTab || !deepSeekTab)
        return false;
    SendMessageW(filterEdit, EM_LIMITTEXT, 1024, 0);
    SetWindowSubclass(favoriteList, favoritesProc, 1, reinterpret_cast<DWORD_PTR>(this));
    SetWindowTheme(directoryList, L"Explorer", nullptr);
    ListView_SetExtendedListViewStyle(directoryList, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    ListView_SetBkColor(directoryList, Surface);
    ListView_SetTextBkColor(directoryList, Surface);
    ListView_SetTextColor(directoryList, Ink);
    const wchar_t* headers[] = {L"名称", L"类型", L"大小", L"修改时间"};
    for (int i = 0; i < 4; ++i) {
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        col.pszText = const_cast<wchar_t*>(headers[i]);
        col.cx = px(100);
        col.fmt = i == 2 ? LVCFMT_RIGHT : LVCFMT_LEFT;
        ListView_InsertColumn(directoryList, i, &col);
    }
    const DWORD corner = 2;
    DwmSetWindowAttribute(window, 33, &corner, sizeof(corner));
    DragAcceptFiles(window, TRUE);
    DragAcceptFiles(favoriteList, TRUE);
    DragAcceptFiles(directoryList, TRUE);
    SetWindowSubclass(directoryList, favoritesProc, 2, reinterpret_cast<DWORD_PTR>(this));
    scale();
    if (!store.load(favorites)) status = store.error();
    else if (std::any_of(favorites.begin(), favorites.end(), [](const Favorite& f) { return f.needsLocation; }))
        status = L"有收藏需要确认位置。请从条目菜单选择「重新定位」。";
    syncFilter();
    updateFavorites();
    return true;
}

void App::scale() {
    for (auto object : {font, small, medium, title}) if (object) DeleteObject(object);
    const auto make = [this](int size, int weight) {
        return CreateFontW(-px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    };
    font = make(14, FW_NORMAL);
    small = make(12, FW_NORMAL);
    medium = make(14, FW_SEMIBOLD);
    title = make(30, FW_SEMIBOLD);
    for (auto control : {favoriteList, directoryList, ListView_GetHeader(directoryList),
                         home, up, add, actions, breadcrumb, refresh, filterButton, filterEdit,
                         workspaces, codexTab, deepSeekTab})
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    SendMessageW(folderInfo, WM_SETFONT, reinterpret_cast<WPARAM>(small), FALSE);
    SendMessageW(favoriteList, LB_SETITEMHEIGHT, 0, px(60));

    if (images) {
        ListView_SetImageList(directoryList, nullptr, LVSIL_SMALL);
        ImageList_Destroy(images);
    }
    const int edge = px(22);
    images = ImageList_Create(edge, edge, ILC_COLOR32, 2, 0);
    ImageList_SetBkColor(images, CLR_NONE);
    HDC screen = GetDC(window);
    HDC dc = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = edge;
    info.bmiHeader.biHeight = -edge;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!images || !dc || !bitmap || !pixels) {
        if (images) ImageList_Destroy(images);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
        ReleaseDC(window, screen);
        images = nullptr;
        return;
    }
    auto old = SelectObject(dc, bitmap);
    constexpr auto transparent = RGB(255, 0, 255);
    for (int i = 0; i < 2; ++i) {
        fill(dc, {0, 0, edge, edge}, transparent);
        drawGlyph(dc, 0, 0, edge, i == 0);
        GdiFlush();
        auto* rgba = static_cast<DWORD*>(pixels);
        for (int j = 0; j < edge * edge; ++j) {
            const auto rgb = rgba[j] & 0x00ffffff;
            rgba[j] = rgb == 0x00ff00ff ? 0 : rgb | 0xff000000;
        }
        SelectObject(dc, old);
        ImageList_Add(images, bitmap, nullptr);
        SelectObject(dc, bitmap);
    }
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    ReleaseDC(window, screen);
    ListView_SetImageList(directoryList, images, LVSIL_SMALL);
}

void App::layout() {
    const auto r = bounds(window);
    const int width = r.right;
    const int height = r.bottom;
    const int gutter = px(24);
    const int right = width - gutter;
    const int buttonHeight = px(34);
    const bool directory = browsing();
    const int baseTop = directory ? px(66) : px(workspacePage() ? 144 : 100);
    const bool filtering = activeFilter().open;
    const int contentTop = baseTop + (filtering ? px(43) : 0);
    const int contentHeight = (std::max)(0, height - contentTop - px(directory ? 76 : 50));
    const auto move = [](HWND item, int x, int y, int w, int h) {
        MoveWindow(item, x, y, (std::max)(0, w), (std::max)(0, h), TRUE);
    };
    for (auto item : {home, up, breadcrumb, directoryList, folderInfo})
        ShowWindow(item, directory ? SW_SHOW : SW_HIDE);
    ShowWindow(refresh, directory || workspacePage() ? SW_SHOW : SW_HIDE);
    ShowWindow(workspaces, directory ? SW_HIDE : SW_SHOW);
    ShowWindow(codexTab, workspacePage() ? SW_SHOW : SW_HIDE);
    ShowWindow(deepSeekTab, workspacePage() ? SW_SHOW : SW_HIDE);
    ShowWindow(filterButton, SW_SHOW);
    ShowWindow(filterEdit, filtering ? SW_SHOW : SW_HIDE);
    if (filtering) move(filterEdit, gutter, baseTop, right - gutter, px(32));
    ShowWindow(add, directory || workspacePage() ? SW_HIDE : SW_SHOW);
    ShowWindow(actions, directory || homeSize() > 0 || unsaved ? SW_SHOW : SW_HIDE);
    ShowWindow(favoriteList, !directory && favoriteCount() > 0 ? SW_SHOW : SW_HIDE);
    if (directory) {
        move(home, gutter, px(17), px(94), buttonHeight);
        SetWindowTextW(home, showingWorkspaces ? L"‹  工作空间" : L"‹  返回收藏");
        move(up, gutter + px(102), px(17), px(92), buttonHeight);
        const int pathX = gutter + px(202);
        move(breadcrumb, pathX, px(17), right - px(214) - pathX, buttonHeight);
        move(filterButton, right - px(206), px(17), px(62), buttonHeight);
        move(refresh, right - px(136), px(17), px(62), buttonHeight);
        move(actions, right - px(66), px(17), px(66), buttonHeight);
        move(directoryList, gutter + px(7), contentTop + px(5), right - gutter - px(14), contentHeight - px(10));
        move(folderInfo, gutter, height - px(72), right - gutter, px(29));
        const int columns = right - gutter - px(34);
        ListView_SetColumnWidth(directoryList, 0, (std::max)(px(150), columns - px(330)));
        ListView_SetColumnWidth(directoryList, 1, px(100));
        ListView_SetColumnWidth(directoryList, 2, px(84));
        ListView_SetColumnWidth(directoryList, 3, px(146));
        SetWindowTextW(breadcrumb, location.c_str());
        const bool canGoUp = !browseParent(location).empty();
        EnableWindow(up, canGoUp);
        EnableWindow(breadcrumb, canGoUp);
    } else {
        SetWindowTextW(workspaces, workspacePage() ? L"‹  返回收藏" : L"工作空间");
        move(workspaces, right - px(workspacePage() ? 136 : 384), px(34),
            px(workspacePage() ? 136 : 96), buttonHeight);
        if (workspacePage()) {
            move(refresh, right - px(384), px(34), px(96), buttonHeight);
            move(codexTab, gutter, px(94), px(82), buttonHeight);
            move(deepSeekTab, gutter + px(90), px(94), px(156), buttonHeight);
        }
        move(add, right - px(136), px(34), px(136), buttonHeight);
        move(actions, right - px(210), px(34), px(66), buttonHeight);
        move(filterButton, right - px(280), px(34), px(62), buttonHeight);
        move(favoriteList, gutter + px(7), contentTop + px(5), right - gutter - px(14), contentHeight - px(10));
    }
    EnableWindow(add, !busy);
    InvalidateRect(window, nullptr, TRUE);
}

void App::paint() {
    PAINTSTRUCT paintRecord{};
    HDC dc = BeginPaint(window, &paintRecord);
    const auto r = bounds(window);
    const int gutter = px(24);
    fill(dc, r, Background);
    const int top = (browsing() ? px(66) : px(workspacePage() ? 144 : 100)) + (activeFilter().open ? px(43) : 0);
    const RECT panel{gutter, top, r.right - gutter, r.bottom - px(browsing() ? 76 : 50)};
    rounded(dc, panel, px(14), Line);
    RECT inner = panel;
    InflateRect(&inner, -1, -1);
    rounded(dc, inner, px(13), Surface);
    if (!browsing()) {
        drawGlyph(dc, gutter, px(32), px(34), true);
        drawText(dc, title, workspacePage() ? L"工作空间" : L"收藏夹",
            {gutter + px(46), px(19), px(310), px(78)}, Ink);
        if (favoriteCount() == 0) {
            const int center = (panel.right + panel.left) / 2;
            const int topIcon = (panel.bottom + panel.top) / 2 - px(67);
            drawGlyph(dc, center - px(26), topIcon, px(52), true);
            constexpr auto centered = DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
            const bool noMatches = !homeFilter().query.empty();
            const wchar_t* heading = L"添加常用文件夹";
            const wchar_t* hint = L"将文件夹拖到这里，或点按「添加文件夹」";
            if (workspacePage()) {
                heading = readingWorkspaces ? L"正在读取工作空间…" : L"此平台暂无工作空间";
                hint = readingWorkspaces ? L"" : L"在当前平台登记本地项目后刷新";
            }
            drawText(dc, medium, noMatches ? L"没有匹配的文件夹" : heading,
                {panel.left, topIcon + px(56), panel.right, topIcon + px(81)}, Ink, centered);
            drawText(dc, small, noMatches ? L"试试其他名称，或按 Esc 清除筛选" : hint,
                {panel.left, topIcon + px(84), panel.right, topIcon + px(106)}, Subtle, centered);
        }
    }
    fill(dc, {gutter, r.bottom - px(39), r.right - gutter, r.bottom - px(39) + 1}, Line);
    const auto shown = browsing() ? entryCount() : favoriteCount();
    const auto total = browsing() ? entries.size() : homeSize();
    std::wstring count = std::to_wstring(shown);
    if (!activeFilter().query.empty()) count += L" / " + std::to_wstring(total);
    count +=
        (browsing() ? L" 个项目" : (workspacePage() ? L" 个工作空间" : L" 个收藏"));
    drawText(dc, small, count, {r.right - gutter - px(126), r.bottom - px(35),
        r.right - gutter, r.bottom - px(8)}, Subtle,
        DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    drawText(dc, small, status, {gutter, r.bottom - px(35),
        r.right - gutter - px(137), r.bottom - px(8)}, Subtle);
    EndPaint(window, &paintRecord);
}

void App::drawControl(const DRAWITEMSTRUCT& record) {
    const auto r = record.rcItem;
    const auto dc = record.hDC;
    if (record.CtlType == ODT_BUTTON) {
        const bool primary = record.CtlID == Add;
        const bool activeTab = (record.CtlID == CodexTab || record.CtlID == DeepSeekTab) &&
            record.CtlID == static_cast<UINT>(workspaceTab);
        const bool path = record.CtlID == Breadcrumb;
        const bool down = (record.itemState & ODS_SELECTED) != 0;
        const bool disabled = (record.itemState & ODS_DISABLED) != 0;
        fill(dc, r, Background);
        if (primary) rounded(dc, r, px(12), disabled ? RGB(218, 224, 235) : (down ? RGB(24, 76, 164) : Accent));
        else rounded(dc, r, px(12), down || activeTab ? Selection : RGB(239, 239, 239));
        std::wstring label;
        if (path) label = location;
        else {
            wchar_t text[64] = {};
            GetWindowTextW(record.hwndItem, text, static_cast<int>(std::size(text)));
            label = text;
        }
        RECT textRect = r;
        InflateRect(&textRect, -px(10), 0);
        if (path) textRect.right -= px(15);
        const auto color = disabled ? Subtle : (primary ? Surface : (activeTab ? Accent : Ink));
        drawText(dc, primary || activeTab ? medium : font, label, textRect, color,
            DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX |
            (path ? DT_LEFT | DT_PATH_ELLIPSIS : DT_CENTER | DT_END_ELLIPSIS));
        if (path && !disabled)
            drawText(dc, small, L"⌄", {r.right - px(20), r.top, r.right - px(7), r.bottom}, Subtle);
        if (record.itemState & ODS_FOCUS) {
            RECT focus = r;
            InflateRect(&focus, -px(4), -px(4));
            DrawFocusRect(dc, &focus);
        }
        return;
    }
    if (record.CtlID != Favorites) return;
    fill(dc, r, Surface);
    const int index = favoriteSource(static_cast<int>(record.itemID));
    if (index < 0) return;
    const auto& item = homeFolder(index);
    if (record.itemState & (ODS_SELECTED | ODS_FOCUS)) {
        RECT highlight = r;
        InflateRect(&highlight, -px(5), -px(3));
        rounded(dc, highlight, px(12), Selection);
    }
    const int x = r.left + px(56);
    const int right = r.right - px(54);
    drawGlyph(dc, r.left + px(14), r.top + px(15), px(30), true);
    drawText(dc, medium, displayName(item), {x, r.top + px(8), right, r.top + px(33)}, Ink);
    const auto detail = item.needsLocation ? L"需要重新定位  ·  " + item.path : item.path;
    drawText(dc, small, detail, {x, r.top + px(32), right, r.bottom - px(7)}, Subtle);
    drawText(dc, medium, L"⋯", {r.right - px(40), r.top, r.right - px(10), r.bottom}, Accent,
             DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (static_cast<int>(record.itemID) + 1 < favoriteCount())
        fill(dc, {x, r.bottom - 1, r.right - px(14), r.bottom}, Line);
}

void App::setStatus(std::wstring text) {
    status = std::move(text);
    InvalidateRect(window, nullptr, FALSE);
}

int App::favoriteIndex() const {
    return favoriteSource(static_cast<int>(SendMessageW(favoriteList, LB_GETCURSEL, 0, 0)));
}

int App::favoriteCount() const {
    return static_cast<int>(homeFilter().query.empty() ? homeSize() : favoriteRows.size());
}

int App::favoriteSource(int row) const {
    if (row < 0 || row >= favoriteCount()) return -1;
    const int index = homeFilter().query.empty() ? row : favoriteRows[row];
    return static_cast<size_t>(index) < homeSize() ? index : -1;
}

HWND App::homeFocus() const {
    if (favoriteCount() > 0) return favoriteList;
    if (homeFilter().open) return filterEdit;
    if (showingWorkspaces) return workspaceTab == CodexTab ? codexTab : deepSeekTab;
    return add;
}

int App::entryCount() const {
    return static_cast<int>(directoryView.filter.query.empty() ? entries.size() : entryRows.size());
}

int App::entrySource(int row) const {
    if (row < 0 || row >= entryCount()) return -1;
    return directoryView.filter.query.empty() ? row : entryRows[row];
}

void App::updateFavorites(int selectedIndex, bool selectNearby) {
    const int top = static_cast<int>(SendMessageW(favoriteList, LB_GETTOPINDEX, 0, 0));
    if (selectedIndex < 0) selectedIndex = favoriteIndex();
    SendMessageW(favoriteList, WM_SETREDRAW, FALSE, 0);
    SendMessageW(favoriteList, LB_RESETCONTENT, 0, 0);
    favoriteRows.clear();
    const auto& query = homeFilter().query;
    int selectedRow = -1;
    int row = 0;
    for (size_t index = 0; index < homeSize(); ++index) {
        const auto& favorite = homeFolder(static_cast<int>(index));
        if (!query.empty()) {
            if (!matches(favorite.alias, query) && !matches(nameOf(favorite.path), query)) continue;
            favoriteRows.push_back(static_cast<int>(index));
        }
        const std::wstring label = displayName(favorite) + L"  " + favorite.path;
        SendMessageW(favoriteList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (selectedRow < 0 && selectedIndex >= 0 &&
            (index == static_cast<size_t>(selectedIndex) ||
             (selectNearby && index > static_cast<size_t>(selectedIndex)))) selectedRow = row;
        ++row;
    }
    if (row > 0) {
        if (top >= 0 && top < row) SendMessageW(favoriteList, LB_SETTOPINDEX, top, 0);
        if (selectedRow >= 0 || (selectNearby && selectedIndex >= 0)) SendMessageW(favoriteList, LB_SETCURSEL,
            selectedRow < 0 ? row - 1 : selectedRow, 0);
    }
    SendMessageW(favoriteList, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(favoriteList, nullptr, TRUE);
    layout();
}

ListPosition App::directoryPosition() const {
    if (reading) return directoryView.position;
    const auto nameAtRow = [this](int row) -> std::wstring {
        const int index = entrySource(row);
        return index < 0 ? std::wstring{} : entries[index].name;
    };
    const int focus = ListView_GetNextItem(directoryList, -1, LVNI_FOCUSED | LVNI_SELECTED);
    const int selected = focus >= 0 ? focus : ListView_GetNextItem(directoryList, -1, LVNI_SELECTED);
    return {nameAtRow(ListView_GetTopIndex(directoryList)), nameAtRow(selected)};
}

void App::updateDirectory(const ListPosition& position) {
    SendMessageW(directoryList, WM_SETREDRAW, FALSE, 0);
    ListView_SetItemCountEx(directoryList, 0, 0);
    entryRows.clear();
    const auto& query = directoryView.filter.query;
    if (!query.empty()) {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (matches(entries[i].name, query)) entryRows.push_back(static_cast<int>(i));
        }
    }
    const int count = entryCount();
    ListView_SetItemCountEx(directoryList, count, 0);
    int top = -1;
    int selected = -1;
    if (!position.top.empty() || !position.selected.empty()) {
        for (int row = 0; row < count; ++row) {
            const auto& name = entries[entrySource(row)].name;
            if (name == position.top) top = row;
            if (name == position.selected) selected = row;
        }
    }
    if (top >= 0) {
        ListView_EnsureVisible(directoryList, top, FALSE);
        RECT row{};
        if (ListView_GetItemRect(directoryList, top, &row, LVIR_BOUNDS)) {
            const int delta = top - ListView_GetTopIndex(directoryList);
            ListView_Scroll(directoryList, 0, delta * (row.bottom - row.top));
        }
    }
    if (selected >= 0) {
        ListView_SetItemState(directoryList, selected, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(directoryList, selected, FALSE);
    } else if (count > 0) {
        const auto first = ListView_GetTopIndex(directoryList);
        ListView_SetItemState(directoryList, first, LVIS_FOCUSED, LVIS_FOCUSED);
    }
    SendMessageW(directoryList, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(directoryList, nullptr, TRUE);
    InvalidateRect(window, nullptr, FALSE);
}

void App::syncFilter() {
    const auto& filter = activeFilter();
    changingFilter = true;
    SetWindowTextW(filterEdit, filter.query.c_str());
    SendMessageW(filterEdit, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(
        browsing() ? L"筛选当前目录的文件名和文件夹名" :
        (workspacePage() ? L"筛选工作空间名称" : L"筛选收藏名称或别名")));
    SetWindowTextW(filterButton, filter.open ? L"收起" : L"筛选");
    changingFilter = false;
}

void App::setFilterOpen(bool open) {
    activeFilter().open = open;
    if (!open) {
        SetWindowTextW(filterEdit, L"");
        changeFilter();
    }
    syncFilter();
    layout();
    if (open) {
        SetFocus(filterEdit);
        SendMessageW(filterEdit, EM_SETSEL, 0, -1);
    } else {
        SetFocus(browsing() ? directoryList : homeFocus());
    }
}

void App::changeFilter() {
    if (changingFilter) return;
    wchar_t query[1025]{};
    GetWindowTextW(filterEdit, query, static_cast<int>(std::size(query)));
    auto& filter = activeFilter();
    if (filter.query == query) return;
    if (browsing()) {
        const auto position = directoryPosition();
        filter.query = query;
        updateDirectory(position);
    } else {
        const int selectedIndex = favoriteIndex();
        filter.query = query;
        updateFavorites(selectedIndex, false);
    }
}

bool App::saveFavorites(std::vector<Favorite> next, int selectedIndex) {
    std::wstring error;
    if (!store.save(next, error)) {
        alert(window, L"无法保存收藏", error);
        return false;
    }
    favorites = std::move(next);
    updateFavorites(showingWorkspaces ? -1 : selectedIndex);
    return true;
}

bool App::retrySave() {
    if (!unsaved) return true;
    std::wstring error;
    if (!store.save(favorites, error)) {
        alert(window, L"无法保存收藏", error);
        return false;
    }
    unsaved = false;
    setStatus(L"收藏已保存。");
    layout();
    return true;
}

void App::cancelListings() {
    for (const auto& read : reads) {
        SetEvent(read.cancel);
        CancelSynchronousIo(read.thread);
    }
}

std::wstring App::browseParent(const std::wstring& path) const {
    auto parent = parentOf(path);
    return atOrBelow(parent, browseRoot) ? parent : std::wstring{};
}

void App::go(std::wstring path) {
    if (path.empty()) browseRoot.clear();
    else if (!atOrBelow(path, browseRoot)) return;
    const bool focusFilter = samePath(path, location) && GetFocus() == filterEdit;
    if (path.empty()) {
        directoryViews.clear();
    } else if (browsing()) {
        directoryView.position = directoryPosition();
        directoryViews.insert_or_assign(location, directoryView);
    }
    const auto saved = directoryViews.find(path);
    directoryView = saved == directoryViews.end() ? DirectoryView{} : saved->second;
    if (atOrBelow(location, path) && !samePath(location, path)) {
        const size_t start = path.size() + (path.back() == L'\\' ? 0 : 1);
        directoryView.position.selected = location.substr(start, location.find(L'\\', start) - start);
    }
    cancelListings();
    ++generation;
    location = std::move(path);
    std::vector<Entry>().swap(entries);
    std::vector<int>().swap(entryRows);
    listingError.clear();
    folderModified = {};
    ListView_SetItemCountEx(directoryList, 0, 0);
    reading = browsing();
    if (reading) setFolderInfo(L"统计中…", L"统计中…");
    if (reading) setStatus(L"正在读取目录…");
    else if (unsaved) setStatus(L"收藏尚未保存。请在操作菜单重试保存。");
    else setStatus(workspacePage() ? workspaceStatus() : store.error());
    syncFilter();
    layout();
    if (browsing()) {
        SetFocus(focusFilter && directoryView.filter.open ? filterEdit : directoryList);
        requestListing();
    } else {
        SetFocus(homeFocus());
    }
}

void App::requestListing() {
    if (!reading || reads.size() >= 2) return;
    for (const auto& job : reads) if (job.generation == generation) return;
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE workerEvent = nullptr;
    if (event) DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &workerEvent,
        0, FALSE, DUPLICATE_SAME_ACCESS);
    if (workerEvent) {
        auto work = std::make_unique<LocationJob>(LocationJob{window, generation, workerEvent, location, browseRoot});
        HANDLE thread = CreateThread(nullptr, 0, loadLocation, work.get(), 0, nullptr);
        if (thread) {
            work.release();
            reads.push_back({generation, thread, event});
            return;
        }
        CloseHandle(workerEvent);
    }
    if (event) CloseHandle(event);
    reading = false;
    listingError = L"无法启动目录读取。";
    setFolderInfo(L"不可用", L"不可用");
    setStatus(listingError);
    InvalidateRect(directoryList, nullptr, TRUE);
}

void App::finishListing(ListingResult& result) {
    if (result.generation != generation || !browsing()) return;
    reading = false;
    entries = std::move(result.listing.entries);
    listingError = std::move(result.listing.error);
    folderModified = result.listing.modified;
    const auto* pending = listingError.empty() ? L"统计中…" : L"不可用";
    setFolderInfo(pending, pending);
    updateDirectory(directoryView.position);
    if (!listingError.empty()) setStatus(listingError + L"  按 F5 重试。");
    else if (!busy && status == L"正在读取目录…") setStatus(unsaved ? L"收藏尚未保存。" : L"");
    InvalidateRect(directoryList, nullptr, TRUE);
}

void App::finishFolderUsage(const FolderUsageResult& result) {
    const auto job = std::find_if(reads.begin(), reads.end(), [&result](const ActiveRead& item) {
        return item.generation == result.generation;
    });
    if (job != reads.end()) {
        CloseHandle(job->thread);
        CloseHandle(job->cancel);
        reads.erase(job);
    }
    if (result.generation == generation && browsing() && !reading) {
        const auto& usage = result.usage;
        if (usage.available) {
            const auto* suffix = usage.partial ? L"（部分）" : L"";
            setFolderInfo(sizeText(usage.sizeBytes) + suffix, sizeText(usage.allocatedBytes) + suffix);
        } else {
            setFolderInfo(L"不可用", L"不可用");
        }
    }
    requestListing();
}

void App::setFolderInfo(const std::wstring& size, const std::wstring& usage) {
    const auto modified = (folderModified.dwHighDateTime || folderModified.dwLowDateTime) ?
        dateText(folderModified) : std::wstring{};
    const auto text = L"文件夹大小  " + size + L"     ·     磁盘占用  " + usage +
        L"     ·     修改时间  " + (modified.empty() ? L"—" : modified);
    SetWindowTextW(folderInfo, text.c_str());
}

bool App::launch(std::unique_ptr<Job> job) {
    if (busy) { setStatus(L"请等待当前操作完成。"); return false; }
    job->window = window;
    const HANDLE thread = CreateThread(nullptr, 0, runJob, job.get(), 0, nullptr);
    if (!thread) { alert(window, L"无法开始操作", winError(GetLastError())); return false; }
    job.release();
    CloseHandle(thread);
    busy = true;
    layout();
    return true;
}

void App::addPaths(std::vector<std::wstring> paths, bool verify) {
    if (paths.empty()) return;
    if (verify) {
        auto job = std::make_unique<Job>();
        job->type = JobType::AddFolders;
        job->paths = std::move(paths);
        if (launch(std::move(job))) setStatus(L"正在检查拖入的项目…");
        return;
    }
    auto next = favorites;
    for (auto& path : paths) {
        if (std::none_of(next.begin(), next.end(), [&path](const Favorite& f) { return f.path == path; }))
            next.push_back({std::move(path), {}, false});
    }
    const auto count = next.size() - favorites.size();
    if (!count) { setStatus(L"这些文件夹已在收藏中。"); return; }
    if (saveFavorites(std::move(next), static_cast<int>(favorites.size())))
        setStatus(L"已添加 " + std::to_wstring(count) + L" 个收藏。");
}

void App::finishJob(Job& job) {
    busy = false;
    layout();
    if (job.type == JobType::AddFolders) {
        const auto before = favorites.size();
        if (!job.paths.empty()) addPaths(std::move(job.paths), false);
        if (job.skipped) {
            const auto count = favorites.size() - before;
            setStatus(L"已添加 " + std::to_wstring(count) + L" 个收藏，跳过 " +
                std::to_wstring(job.skipped) + L" 个普通文件或不可用项目。");
        }
    } else if (job.type == JobType::Workspaces) {
        readingWorkspaces = false;
        const int row = showingWorkspaces ? favoriteIndex() : -1;
        const auto selectedPath = row >= 0 ? homeFolder(row).path : std::wstring{};
        discovered = std::move(job.discovered);
        if (showingWorkspaces) {
            const auto& folders = workspaceGroup().folders;
            int selectedIndex = -1;
            for (size_t i = 0; i < folders.size(); ++i) {
                if (samePath(folders[i].path, selectedPath)) {
                    selectedIndex = static_cast<int>(i);
                    break;
                }
            }
            SendMessageW(favoriteList, LB_SETCURSEL, -1, 0);
            updateFavorites(selectedIndex, false);
            if (workspacePage()) setStatus(workspaceStatus());
        }
    } else if (job.type == JobType::Open) {
        if (!job.error.empty()) alert(window, L"无法打开项目", job.error);
        setStatus(job.error);
    } else {
        finishOperation(job);
    }
}

std::wstring App::workspaceStatus() const {
    if (readingWorkspaces) return L"正在读取本机工作空间…";
    if (workspaceGroup().readable) return {};
    return workspaceTab == CodexTab ? L"未读到 Codex 的工作空间登记" :
        L"未读到 DeepSeek Harness 的工作空间登记";
}

void App::scanWorkspaces() {
    auto job = std::make_unique<Job>();
    job->type = JobType::Workspaces;
    if (launch(std::move(job))) {
        readingWorkspaces = true;
        setStatus(workspaceStatus());
    }
}

void App::toggleWorkspaces() {
    if (browsing()) return;
    SendMessageW(favoriteList, LB_SETCURSEL, -1, 0);
    showingWorkspaces = !showingWorkspaces;
    syncFilter();
    updateFavorites();
    SetFocus(homeFocus());
    if (workspacePage()) scanWorkspaces();
    else setStatus(unsaved ? L"收藏尚未保存。请在操作菜单重试保存。" : store.error());
}

void App::selectWorkspaceTab(Id tab) {
    if (!workspacePage() || workspaceTab == tab) return;
    SendMessageW(favoriteList, LB_SETCURSEL, -1, 0);
    workspaceTab = tab;
    syncFilter();
    updateFavorites();
    InvalidateRect(codexTab, nullptr, TRUE);
    InvalidateRect(deepSeekTab, nullptr, TRUE);
    setStatus(workspaceStatus());
}

std::vector<Target> App::selected() const {
    std::vector<Target> targets;
    if (!browsing()) {
        const int row = favoriteIndex();
        if (row >= 0) targets.push_back({homeFolder(row).path, true});
        return targets;
    }
    for (auto row = ListView_GetNextItem(directoryList, -1, LVNI_SELECTED); row >= 0;
         row = ListView_GetNextItem(directoryList, row, LVNI_SELECTED)) {
        const int index = entrySource(row);
        if (index >= 0)
            targets.push_back({join(location, entries[index].name), entries[index].directory()});
    }
    return targets;
}

void App::startOperation(Operation operation) {
    if (busy || !retrySave()) return;
    const bool affectsPaths = operation.action == Action::Move || operation.action == Action::Rename ||
        operation.action == Action::Recycle;
    stagedFavorites.clear();
    if (affectsPaths) {
        auto pending = favorites;
        for (const auto& favorite : favorites) operation.watchedPaths.push_back(favorite.path);
        if (browsing()) {
            operation.watchedPaths.push_back(location);
            if (browseRoot != location) operation.watchedPaths.push_back(browseRoot);
        }
        bool changed = false;
        for (const auto& target : operation.targets) {
            if (!target.directory) continue;
            for (auto& favorite : pending) {
                if (atOrBelow(favorite.path, target.path) && !favorite.needsLocation) {
                    favorite.needsLocation = true;
                    changed = true;
                }
            }
        }
        if (changed) {
            std::wstring error;
            if (!store.save(pending, error)) { alert(window, L"无法记录文件操作", error); return; }
            stagedFavorites = std::move(pending);
        }
    }
    auto job = std::make_unique<Job>();
    job->type = JobType::Operation;
    job->operation = std::move(operation);
    if (launch(std::move(job))) {
        writingDisk = true;
        setStatus(L"正在处理项目…");
    } else if (!stagedFavorites.empty()) {
        std::wstring error;
        unsaved = !store.save(favorites, error);
        if (unsaved) setStatus(L"收藏尚未保存。");
        stagedFavorites.clear();
    }
}

void App::finishOperation(Job& job) {
    writingDisk = false;
    const auto action = job.operation.action;
    auto next = favorites;
    auto nextRoot = browseRoot;
    auto nextLocation = location;
    bool changed = false;
    size_t passed = 0;
    size_t failed = 0;
    std::wstring report;
    for (const auto& result : job.outcomes) {
        if (result.success) ++passed;
        else {
            ++failed;
            if (failed <= 8) report += L"\n" + nameOf(result.source.path) + L"： " + result.error;
        }
        if (!result.source.directory) continue;
        const auto affected = [&result](const std::wstring& path) {
            return atOrBelow(path, result.source.path) &&
                (path.compare(0, result.source.path.size(), result.source.path) == 0 ||
                 std::find(result.alternatePaths.begin(), result.alternatePaths.end(), path) !=
                    result.alternatePaths.end());
        };
        if (action == Action::Recycle && result.success) {
            auto removed = std::remove_if(next.begin(), next.end(), [&affected](const Favorite& f) {
                return affected(f.path);
            });
            changed = changed || removed != next.end();
            next.erase(removed, next.end());
            if (affected(nextRoot)) {
                nextRoot.clear();
                nextLocation.clear();
            } else if (affected(nextLocation)) {
                nextLocation = parentOf(result.source.path);
            }
        } else if ((action == Action::Move || action == Action::Rename) && result.success) {
            for (auto& favorite : next) {
                if (!affected(favorite.path)) continue;
                favorite.path = relocate(favorite.path, result.source.path, result.newPath);
                favorite.needsLocation = false;
                changed = true;
            }
            if (affected(nextRoot))
                nextRoot = relocate(nextRoot, result.source.path, result.newPath);
            if (affected(nextLocation))
                nextLocation = relocate(nextLocation, result.source.path, result.newPath);
        } else if (result.uncertain && (action == Action::Move || action == Action::Rename || action == Action::Recycle)) {
            for (auto& favorite : next) {
                if (!affected(favorite.path)) continue;
                favorite.needsLocation = true;
                changed = true;
            }
        }
    }
    if (changed || !stagedFavorites.empty()) {
        favorites = std::move(next);
        std::wstring error;
        unsaved = !store.save(favorites, error);
        if (unsaved) alert(window, L"文件操作已结束，收藏尚未保存",
            error + L"\n请在操作菜单中选择「重试保存收藏」。");
        stagedFavorites.clear();
        updateFavorites();
    }
    if (browsing()) {
        browseRoot = std::move(nextRoot);
        if (!atOrBelow(nextLocation, browseRoot)) nextLocation = browseRoot;
        go(std::move(nextLocation));
    }
    const auto summary = L"已完成 " + std::to_wstring(passed) + L" 项" +
        (failed ? L"，未完成 " + std::to_wstring(failed) + L" 项。" : L"。");
    setStatus(unsaved ? L"文件操作已结束，收藏尚未保存。" : summary);
    if (failed > 8) report += L"\n其余 " + std::to_wstring(failed - 8) + L" 个项目未完成。";
    if (!job.error.empty()) alert(window, L"文件操作失败", job.error);
    else if (failed) alert(window, L"文件操作结果", summary + L"\n" + report);
}

void App::activateSelection() {
    const auto items = selected();
    if (items.empty()) return;
    const Target& target = items.front();
    if (target.directory) {
        if (!browsing()) browseRoot = target.path;
        go(target.path);
        return;
    }
    auto job = std::make_unique<Job>();
    job->type = JobType::Open;
    job->target = target;
    launch(std::move(job));
}

void App::copyPath(const std::wstring& path) {
    const SIZE_T bytes = (path.size() + 1) * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!data) { setStatus(L"无法复制路径。"); return; }
    auto* memory = GlobalLock(data);
    if (!memory) { GlobalFree(data); setStatus(L"无法复制路径。"); return; }
    CopyMemory(memory, path.c_str(), bytes);
    GlobalUnlock(data);
    if (!OpenClipboard(window)) { GlobalFree(data); setStatus(L"剪贴板正忙，请重试。"); return; }
    const bool copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data);
    CloseClipboard();
    if (!copied) GlobalFree(data);
    setStatus(copied ? L"路径已复制。" : L"无法复制路径。");
}

void App::ancestorsMenu() {
    if (browseParent(location).empty()) return;
    std::vector<std::wstring> ancestors;
    for (auto path = location; !path.empty(); path = browseParent(path)) ancestors.push_back(path);
    std::reverse(ancestors.begin(), ancestors.end());
    HMENU menu = CreatePopupMenu();
    for (size_t index = 0; index < ancestors.size(); ++index) {
        auto label = nameOf(ancestors[index]);
        for (size_t pos = 0; (pos = label.find(L'&', pos)) != std::wstring::npos; pos += 2) label.insert(pos, 1, L'&');
        AppendMenuW(menu, MF_STRING, FirstAncestor + index, label.c_str());
    }
    RECT r{};
    GetWindowRect(breadcrumb, &r);
    const int id = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, r.left, r.bottom, 0, window, nullptr);
    DestroyMenu(menu);
    if (id >= FirstAncestor) go(ancestors[id - FirstAncestor]);
}

void App::contextMenu(POINT at, bool mouse) {
    if (browsing() && mouse) {
        POINT client = at;
        ScreenToClient(directoryList, &client);
        LVHITTESTINFO hit{};
        hit.pt = client;
        const int hitRow = ListView_SubItemHitTest(directoryList, &hit);
        if (hitRow < 0) {
            ListView_SetItemState(directoryList, -1, 0, LVIS_SELECTED);
        } else if (!(ListView_GetItemState(directoryList, hitRow, LVIS_SELECTED) & LVIS_SELECTED)) {
            ListView_SetItemState(directoryList, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(directoryList, hitRow, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
    }
    const auto items = selected();
    const bool any = !items.empty();
    const bool single = items.size() == 1;
    HMENU menu = CreatePopupMenu();
    const auto append = [menu](int id, const wchar_t* text, bool enabled = true) {
        AppendMenuW(menu, MF_STRING | (enabled ? MF_ENABLED : MF_GRAYED), id, text);
    };
    if (any) {
        append(Browse, L"打开\tEnter", single);
        append(Reveal, L"在资源管理器中打开", single && !busy);
        append(CopyPath, L"复制路径", single);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    if (browsing()) append(NewFolder, L"新建文件夹", !busy && listingError.empty() && !reading);
    if (any && !workspacePage()) {
        append(Rename, L"重命名原项目\tF2", single && !busy);
        if (browsing()) append(CopyTo, L"复制到…", !busy);
        append(MoveTo, L"移动到…", !busy);
        append(Recycle, L"移入回收站", !busy);
    }
    if (single && workspacePage()) append(BookmarkWorkspace, L"加入收藏", !busy);
    if (any && !browsing() && !workspacePage()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        append(Alias, L"修改显示名称", !busy);
        append(MoveUp, L"上移", !busy && favoriteIndex() > 0);
        append(MoveDown, L"下移", !busy && static_cast<size_t>(favoriteIndex() + 1) < favorites.size());
        append(Relink, L"重新定位", !busy);
        append(Remove, L"移除收藏", !busy);
    }
    if (browsing() || workspacePage()) append(Refresh, L"刷新\tF5");
    if (unsaved) append(RetrySave, L"重试保存收藏", !busy);
    if (GetMenuItemCount(menu) > 0) {
        const int id = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, window, nullptr);
        if (id) command(id);
    }
    DestroyMenu(menu);
}

void App::command(int id) {
    if (id == Home) { go({}); return; }
    if (id == Up) {
        const auto parent = browseParent(location);
        if (!parent.empty()) go(parent);
        return;
    }
    if (id == Breadcrumb) { ancestorsMenu(); return; }
    if (id == Refresh) {
        if (browsing()) go(location);
        else if (workspacePage()) scanWorkspaces();
        return;
    }
    if (id == Workspaces) { toggleWorkspaces(); return; }
    if (id == CodexTab || id == DeepSeekTab) { selectWorkspaceTab(static_cast<Id>(id)); return; }
    if (id == Filter) { setFilterOpen(!activeFilter().open); return; }
    if (id == RetrySave) { retrySave(); return; }
    if (id == Browse) { activateSelection(); return; }
    if (id == Actions) {
        RECT r{};
        GetWindowRect(actions, &r);
        contextMenu({r.left, r.bottom}, false);
        return;
    }
    if (id == Add) {
        if (!busy && retrySave()) addPaths(pickFolders(window, true, false), false);
        return;
    }
    const auto items = selected();
    if (id == CopyPath && items.size() == 1) { copyPath(items.front().path); return; }
    if (busy || !retrySave()) return;
    if (id == NewFolder && browsing() && !reading && listingError.empty()) {
        TextPrompt prompt{L"新建文件夹", L"输入名称", L"新建文件夹", true};
        if (askText(window, prompt))
            startOperation({Action::NewFolder, {{location, true}}, location, prompt.value});
        return;
    }
    if (items.empty()) return;
    if (id == Reveal && items.size() == 1) {
        auto job = std::make_unique<Job>();
        job->type = JobType::Open;
        job->target = items.front();
        job->reveal = true;
        launch(std::move(job));
        return;
    }
    if (workspacePage()) {
        if (id != BookmarkWorkspace) return;
        const auto& folder = homeFolder(favoriteIndex());
        if (std::any_of(favorites.begin(), favorites.end(), [&folder](const Favorite& saved) {
                return samePath(saved.path, folder.path);
            })) {
            setStatus(L"该文件夹已在收藏中。");
            return;
        }
        auto next = favorites;
        next.push_back(folder);
        if (saveFavorites(std::move(next))) setStatus(L"已加入收藏。");
        return;
    }
    if (id == Rename && items.size() == 1) {
        TextPrompt prompt{L"重命名原项目", L"输入磁盘上的新名称", nameOf(items.front().path), true};
        if (askText(window, prompt)) startOperation({Action::Rename, items, {}, prompt.value});
        return;
    }
    if (id == CopyTo || id == MoveTo) {
        const auto paths = pickFolders(window, false, true);
        if (!paths.empty()) startOperation({id == CopyTo ? Action::Copy : Action::Move, items, paths.front(), {}});
        return;
    }
    if (id == Recycle) {
        const std::wstring request = items.size() == 1 ? L"将此项目移入回收站？\n\n" + items.front().path :
            L"将选中的 " + std::to_wstring(items.size()) + L" 个项目移入回收站？";
        if (MessageBoxW(window, (request + L"\n\n文件夹内的内容也会移入回收站。").c_str(),
            L"移入回收站", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) == IDOK)
            startOperation({Action::Recycle, items, {}, {}});
        return;
    }
    if (browsing()) return;
    const int row = favoriteIndex();
    auto next = favorites;
    int nextRow = row;
    switch (id) {
    case Alias: {
        TextPrompt prompt{L"修改显示名称", L"留空时显示文件夹原名称", next[row].alias, false};
        if (!askText(window, prompt)) return;
        next[row].alias = std::move(prompt.value);
        break;
    }
    case MoveUp: if (row > 0) std::swap(next[row], next[--nextRow]); else return; break;
    case MoveDown:
        if (static_cast<size_t>(row + 1) < next.size()) std::swap(next[row], next[++nextRow]); else return;
        break;
    case Relink: {
        const auto paths = pickFolders(window, false, false);
        if (paths.empty()) return;
        if (std::any_of(next.begin(), next.end(), [&](const Favorite& item) {
                return &item != &next[row] && item.path == paths.front();
            })) {
            alert(window, L"无法重新定位", L"该文件夹已在收藏中。");
            return;
        }
        const auto oldPath = next[row].path;
        for (auto& favorite : next) {
            if (atOrBelow(favorite.path, oldPath) && favorite.path.compare(0, oldPath.size(), oldPath) == 0) {
                favorite.path = relocate(favorite.path, oldPath, paths.front());
                favorite.needsLocation = false;
            }
        }
        break;
    }
    case Remove: next.erase(next.begin() + row); break;
    default: return;
    }
    if (saveFavorites(std::move(next), nextRow)) setStatus(L"收藏已更新。");
}

LRESULT App::notify(NMHDR* header) {
    if (header->hwndFrom != directoryList) return 0;
    if (header->code == LVN_GETDISPINFOW) {
        auto& request = reinterpret_cast<NMLVDISPINFOW*>(header)->item;
        const int index = entrySource(request.iItem);
        if (index < 0) return 0;
        const auto& entry = entries[index];
        if (request.mask & LVIF_IMAGE) request.iImage = entry.directory() ? 0 : 1;
        if ((request.mask & LVIF_TEXT) && request.pszText && request.cchTextMax > 0) {
            std::wstring value;
            switch (request.iSubItem) {
            case 0: value = entry.name; break;
            case 1: {
                const auto pos = entry.name.find_last_of(L'.');
                value = entry.directory() ? L"文件夹" :
                    (pos != std::wstring::npos && pos > 0 && pos + 1 < entry.name.size() ?
                        entry.name.substr(pos + 1) + L" 文件" : L"文件");
                break;
            }
            case 2: if (!entry.directory()) value = sizeText(entry.size); break;
            case 3: value = dateText(entry.modified); break;
            }
            lstrcpynW(request.pszText, value.c_str(), request.cchTextMax);
        }
    } else if (header->code == LVN_ODFINDITEMW) {
        const auto& search = *reinterpret_cast<NMLVFINDITEMW*>(header);
        const int count = entryCount();
        if ((search.lvfi.flags & (LVFI_STRING | LVFI_PARTIAL)) == 0 || !search.lvfi.psz ||
            count == 0) return -1;
        const auto length = static_cast<int>(wcslen(search.lvfi.psz));
        const int start = (std::max)(0, search.iStart) % count;
        for (int offset = 0; offset < count; ++offset) {
            const int row = (start + offset) % count;
            const auto& name = entries[entrySource(row)].name;
            if (name.size() >= static_cast<size_t>(length) &&
                CompareStringOrdinal(name.data(), length, search.lvfi.psz, length, TRUE) == CSTR_EQUAL)
                return row;
        }
        return -1;
    } else if (header->code == NM_DBLCLK) {
        const int row = reinterpret_cast<NMITEMACTIVATE*>(header)->iItem;
        if (entrySource(row) >= 0) {
            ListView_SetItemState(directoryList, -1, 0, LVIS_SELECTED);
            ListView_SetItemState(directoryList, row, LVIS_SELECTED, LVIS_SELECTED);
            activateSelection();
        }
    } else if (header->code == LVN_GETEMPTYMARKUP) {
        auto& markup = *reinterpret_cast<NMLVEMPTYMARKUP*>(header);
        markup.dwFlags = EMF_CENTERED;
        const wchar_t* text = L"这个文件夹是空的";
        if (reading) text = L"正在读取目录…";
        else if (!listingError.empty()) text = L"无法读取目录。按 F5 重试。";
        else if (!directoryView.filter.query.empty()) text = L"没有匹配的项目";
        lstrcpynW(markup.szMarkup, text, static_cast<int>(std::size(markup.szMarkup)));
        return TRUE;
    } else if (header->code == NM_CUSTOMDRAW) {
        auto& draw = *reinterpret_cast<NMLVCUSTOMDRAW*>(header);
        if (draw.nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (draw.nmcd.dwDrawStage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYSUBITEMDRAW;
        if (draw.nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
            if (!(draw.nmcd.uItemState & CDIS_SELECTED)) {
                draw.clrText = draw.iSubItem == 0 ? Ink : Subtle;
                draw.clrTextBk = (draw.nmcd.dwItemSpec & 1) ? RGB(250, 251, 253) : Surface;
            }
            return CDRF_NEWFONT;
        }
    }
    return 0;
}

bool App::shortcut(const MSG& msg) {
    if (msg.message != WM_KEYDOWN || (msg.hwnd != window && !IsChild(window, msg.hwnd))) return false;
    const bool list = msg.hwnd == favoriteList || msg.hwnd == directoryList;
    if (msg.wParam == L'F' && (GetKeyState(VK_CONTROL) & 0x8000)) { setFilterOpen(true); return true; }
    if (msg.wParam == VK_ESCAPE && activeFilter().open) { setFilterOpen(false); return true; }
    if (msg.hwnd == filterEdit && (msg.wParam == VK_RETURN || msg.wParam == VK_DOWN)) {
        if (browsing() && entryCount() > 0) {
            if (ListView_GetNextItem(directoryList, -1, LVNI_SELECTED) < 0) {
                ListView_SetItemState(directoryList, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_EnsureVisible(directoryList, 0, FALSE);
            }
            SetFocus(directoryList);
        } else if (!browsing() && favoriteCount() > 0) {
            if (favoriteIndex() < 0) SendMessageW(favoriteList, LB_SETCURSEL, 0, 0);
            SetFocus(favoriteList);
        }
        return true;
    }
    if (msg.wParam == VK_F5 && (browsing() || workspacePage())) { command(Refresh); return true; }
    if (msg.wParam == VK_F2 && list) { command(Rename); return true; }
    if (msg.wParam == VK_BACK && browsing() && list) { command(Up); return true; }
    if (msg.wParam == VK_RETURN && list) { activateSelection(); return true; }
    if (msg.wParam == VK_DELETE && list && !(GetKeyState(VK_SHIFT) & 0x8000)) { command(Recycle); return true; }
    if (msg.wParam == VK_APPS || (msg.wParam == VK_F10 && (GetKeyState(VK_SHIFT) & 0x8000))) {
        SendMessageW(window, WM_CONTEXTMENU, reinterpret_cast<WPARAM>(msg.hwnd), -1);
        return true;
    }
    return false;
}

LRESULT CALLBACK App::favoritesProc(HWND control, UINT msg, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR id, DWORD_PTR data) {
    auto& app = *reinterpret_cast<App*>(data);
    if (msg == WM_DROPFILES) {
        return SendMessageW(app.window, msg, wParam, lParam);
    }
    if (id == 1 && (msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK)) {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const int row = hitFavorite(control, point);
        const LRESULT handled = DefSubclassProc(control, msg, wParam, lParam);
        if (app.favoriteSource(row) >= 0) {
            SendMessageW(control, LB_SETCURSEL, row, 0);
            const bool menu = point.x >= bounds(control).right - app.px(49);
            if (menu && msg == WM_LBUTTONUP) {
                ClientToScreen(control, &point);
                app.contextMenu(point, false);
            } else if (!menu && msg == WM_LBUTTONDBLCLK) {
                app.activateSelection();
            }
        }
        return handled;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(control, favoritesProc, id);
    return DefSubclassProc(control, msg, wParam, lParam);
}

LRESULT App::message(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: return create() ? 0 : -1;
    case WM_GETMINMAXINFO: {
        auto& info = *reinterpret_cast<MINMAXINFO*>(lParam);
        info.ptMinTrackSize.x = px(690);
        info.ptMinTrackSize.y = px(440);
        return 0;
    }
    case WM_DPICHANGED: {
        dpi = LOWORD(wParam);
        scale();
        const auto& target = *reinterpret_cast<RECT*>(lParam);
        SetWindowPos(window, nullptr, target.left, target.top, target.right - target.left,
            target.bottom - target.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SIZE: if (favoriteList && wParam != SIZE_MINIMIZED) layout(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint(); return 0;
    case WM_DRAWITEM: drawControl(*reinterpret_cast<const DRAWITEMSTRUCT*>(lParam)); return TRUE;
    case WM_CTLCOLORLISTBOX:
        SetBkColor(reinterpret_cast<HDC>(wParam), Surface);
        SetDCBrushColor(reinterpret_cast<HDC>(wParam), Surface);
        return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
    case WM_CTLCOLORSTATIC:
        if (reinterpret_cast<HWND>(lParam) == folderInfo) {
            const auto dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, Subtle);
            SetBkColor(dc, Background);
            SetDCBrushColor(dc, Background);
            return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
        }
        return DefWindowProcW(window, msg, wParam, lParam);
    case WM_NOTIFY: return notify(reinterpret_cast<NMHDR*>(lParam));
    case WM_COMMAND:
        if (LOWORD(wParam) == FilterText && HIWORD(wParam) == EN_CHANGE) changeFilter();
        else if (HIWORD(wParam) == BN_CLICKED) command(LOWORD(wParam));
        return 0;
    case WM_CONTEXTMENU: {
        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const auto control = reinterpret_cast<HWND>(wParam);
        const bool mouse = point.x != -1 || point.y != -1;
        RECT row{};
        if (!mouse) {
            const auto favoriteRow = SendMessageW(favoriteList, LB_GETCURSEL, 0, 0);
            if (control == favoriteList && favoriteSource(static_cast<int>(favoriteRow)) >= 0 &&
                SendMessageW(favoriteList, LB_GETITEMRECT, favoriteRow, reinterpret_cast<LPARAM>(&row)) != LB_ERR) {
                point = {row.left + px(16), row.bottom};
                ClientToScreen(control, &point);
            } else {
                const int focused = browsing() ? ListView_GetNextItem(directoryList, -1, LVNI_FOCUSED) : -1;
                if (focused >= 0 && ListView_GetItemRect(directoryList, focused, &row, LVIR_BOUNDS)) {
                    point = {row.left + px(16), row.bottom};
                    ClientToScreen(directoryList, &point);
                } else {
                    GetWindowRect(actions, &row);
                    point = {row.left, row.bottom};
                }
            }
        }
        if (mouse && !browsing() && control == favoriteList) {
            auto client = point;
            ScreenToClient(favoriteList, &client);
            const auto hit = hitFavorite(favoriteList, client);
            if (favoriteSource(hit) < 0) return 0;
            SendMessageW(favoriteList, LB_SETCURSEL, hit, 0);
            SetFocus(favoriteList);
        }
        contextMenu(point, mouse && control == directoryList);
        return 0;
    }
    case WM_DROPFILES: {
        const auto drop = reinterpret_cast<HDROP>(wParam);
        std::vector<std::wstring> paths;
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT index = 0; index < count; ++index) {
            const auto length = DragQueryFileW(drop, index, nullptr, 0);
            if (!length) continue;
            std::wstring path(length + 1, L'\0');
            if (DragQueryFileW(drop, index, &path[0], length + 1)) {
                path.resize(length);
                paths.push_back(std::move(path));
            }
        }
        DragFinish(drop);
        if (!busy && retrySave()) addPaths(std::move(paths), true);
        return 0;
    }
    case ListingMessage: {
        std::unique_ptr<ListingResult> result(reinterpret_cast<ListingResult*>(lParam));
        finishListing(*result);
        return 0;
    }
    case FolderUsageMessage: {
        std::unique_ptr<FolderUsageResult> result(reinterpret_cast<FolderUsageResult*>(lParam));
        finishFolderUsage(*result);
        return 0;
    }
    case JobMessage: {
        std::unique_ptr<Job> result(reinterpret_cast<Job*>(lParam));
        finishJob(*result);
        return 0;
    }
    case ActivateMessage:
        if (IsIconic(window)) ShowWindow(window, SW_RESTORE);
        if (!SetForegroundWindow(window)) FlashWindow(window, TRUE);
        return 0;
    case WM_CLOSE:
        if (writingDisk) { setStatus(L"请先完成或取消当前文件操作。"); return 0; }
        if (unsaved && !retrySave() && MessageBoxW(window,
            L"收藏仍未保存。退出后，下次启动时可能需要重新定位。仍要退出吗？",
            AppTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return 0;
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        cancelListings();
        for (const auto& read : reads) { CloseHandle(read.cancel); CloseHandle(read.thread); }
        if (images) ImageList_Destroy(images);
        for (auto object : {font, small, medium, title}) if (object) DeleteObject(object);
        PostQuitMessage(0);
        return 0;
    default: return DefWindowProcW(window, msg, wParam, lParam);
    }
}

LRESULT CALLBACK App::windowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        app->window = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    return app ? app->message(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    const HANDLE singleton = CreateMutexW(nullptr, FALSE, L"Local\\FolderSpace.9b53a139");
    if (!singleton) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        for (int attempt = 0; attempt < 30; ++attempt) {
            const HWND previous = FindWindowW(ClassName, nullptr);
            if (previous) {
                DWORD process = 0;
                GetWindowThreadProcessId(previous, &process);
                AllowSetForegroundWindow(process);
                PostMessageW(previous, ActivateMessage, 0, 0);
                break;
            }
            Sleep(30);
        }
        CloseHandle(singleton);
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {
        CloseHandle(singleton);
        return 1;
    }
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.hInstance = instance;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    cls.hIconSm = cls.hIcon;
    cls.lpszClassName = ClassName;
    cls.lpfnWndProc = App::windowProc;
    RegisterClassExW(&cls);
    int exitCode = 1;
    {
        App app;
        const UINT initialDpi = GetDpiForSystem();
        const HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, ClassName, AppTitle,
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
            MulDiv(820, initialDpi, 96), MulDiv(560, initialDpi, 96), nullptr, nullptr, instance, &app);
        if (window) {
            ShowWindow(window, show);
            SetFocus(GetDlgItem(window, IsWindowVisible(GetDlgItem(window, Favorites)) ? Favorites : Add));
            MSG message{};
            while (GetMessageW(&message, nullptr, 0, 0) > 0) {
                if (!app.shortcut(message) && !IsDialogMessageW(window, &message)) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
            exitCode = static_cast<int>(message.wParam);
        }
    }
    CoUninitialize();
    CloseHandle(singleton);
    return exitCode;
}
