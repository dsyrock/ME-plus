#include <reaper_plugin.h>

#include <commctrl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifndef _M_X64
#error This prototype targets Windows x64 REAPER.
#endif

namespace {

constexpr char kSection[] = "MEPlusSearchResult";
constexpr char kVersion[] = "0.1.1-planA";
constexpr int kExplorerSection = 32063;
constexpr UINT_PTR kSubclassId = 0x4D455352; // "MESR"
constexpr std::size_t kMaxHistory = 20;
constexpr std::size_t kMaxPinned = 50;
constexpr int kMaxScanRows = 50000;
constexpr int kCmdShowFullPath = 42026;
constexpr int kCmdShowLeadingPath = 42134;
constexpr int kCmdSearchOnlyOnEnter = 42051;
constexpr int kCmdAutoplay = 40036;
constexpr int kCmdToggleMediaExplorer = 50124;

// Media Explorer dialog control IDs (verified on REAPER 7.86 reaper_explorer.dll).
constexpr int kCtrlTree = 1000;
constexpr int kCtrlList = 1001;
constexpr int kCtrlPathCombo = 1002;
constexpr int kCtrlUpButton = 1004;
constexpr int kCtrlFileTypeCombo = 1006;
constexpr int kCtrlStatusLeft = 1014;
constexpr int kCtrlSearchCombo = 1015;
constexpr int kCtrlStatusRight = 1017;
constexpr int kCtrlBackButton = 1450;
constexpr int kCtrlForwardButton = 1451;

struct SearchSnapshot {
    std::wstring location;
    std::wstring query;
    std::wstring fileType;
    int topIndex = 0;
    std::wstring topAnchorPath;
    int itemCount = 0;
    std::vector<std::wstring> selectedPaths;
    std::vector<int> selectedIndices;
    std::wstring focusedPath;
    int focusedIndex = -1;
    std::wstring label;
    bool pinned = false;
    uint64_t updatedAt = 0;
};

enum class RestorePhase {
    Idle,
    EnsureOpen,
    NavigateLocation,
    ApplyQuery,
    WaitSettle,
    ApplyViewState
};

struct RestoreJob {
    RestorePhase phase = RestorePhase::Idle;
    SearchSnapshot target;
    uint64_t startedAt = 0;
    uint64_t phaseAt = 0;
    uint64_t lastMutationAt = 0;
    int lastObservedCount = -1;
    std::wstring lastStatusText;
    bool locationNavSent = false;
    bool querySent = false;
    bool sawMutation = false;
};

struct ActionPair {
    const char* mainName;
    const char* explorerName;
    const char* desc;
    gaccel_register_t mainReg{};
    custom_action_register_t explorerReg{};
    int explorerCmd = 0;
    bool mainRegistered = false;
};

reaper_plugin_info_t gHost{};
HWND (*gOpenMediaExplorer)(const char*, bool) = nullptr;
const char* (*gGetExtState)(const char*, const char*) = nullptr;
void (*gSetExtState)(const char*, const char*, const char*, bool) = nullptr;
int (*gGetToggleState)(int, int) = nullptr;
void (*gMainOnCommand)(int, int) = nullptr;
void (*gRefreshToolbar)(int, int) = nullptr;

HWND gExplorer = nullptr;
HWND gList = nullptr;
bool gAutoSave = true;
bool gBusy = false;
bool gStatusDirty = true;
uint64_t gLastAttachScan = 0;
uint64_t gLastStatusPublish = 0;
uint64_t gLastPoll = 0;

SearchSnapshot gActive;
bool gHasActive = false;
uint64_t gActiveQuerySince = 0;
int gActiveObservedTop = -1;
int gActiveObservedCount = -1;
std::vector<int> gActiveObservedSel;
int gActiveObservedFocus = -1;

std::vector<SearchSnapshot> gHistory;
std::vector<SearchSnapshot> gPinned;
RestoreJob gRestore;

uint64_t gRestoresStarted = 0;
uint64_t gRestoresSucceeded = 0;
uint64_t gRestoresFailed = 0;
double gLastRestoreMs = 0.0;
int gLastRestoredTop = -1;
int gLastRestoredSelected = 0;
std::string gLastRestoreResult = "none";
std::string gLastError;

ActionPair gActReturn{
    "ME_SEARCH_RESULT_RETURN_PREV",
    "ME_SEARCH_RESULT_EXPLORER_RETURN_PREV",
    "ME+: Return to previous search result"
};
ActionPair gActSave{
    "ME_SEARCH_RESULT_SAVE_SNAPSHOT",
    "ME_SEARCH_RESULT_EXPLORER_SAVE_SNAPSHOT",
    "ME+: Save current search result snapshot"
};
ActionPair gActMenu{
    "ME_SEARCH_RESULT_SHOW_MENU",
    "ME_SEARCH_RESULT_EXPLORER_SHOW_MENU",
    "ME+: Show saved search results and history..."
};
ActionPair gActToggle{
    "ME_SEARCH_RESULT_TOGGLE_AUTO",
    "ME_SEARCH_RESULT_EXPLORER_TOGGLE_AUTO",
    "ME+: Toggle auto-save search history"
};

uint64_t nowMs() {
    return GetTickCount64();
}

std::string utf8(const std::wstring& s) {
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(std::size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

std::wstring trim(std::wstring s) {
    auto isSpace = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (!s.empty() && isSpace(s.front())) s.erase(s.begin());
    while (!s.empty() && isSpace(s.back())) s.pop_back();
    return s;
}

bool iequals(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

std::wstring windowText(HWND w) {
    if (!IsWindow(w)) return {};
    const int n = GetWindowTextLengthW(w);
    if (n <= 0) return {};
    std::wstring s(std::size_t(n) + 1, L'\0');
    const int copied = GetWindowTextW(w, s.data(), n + 1);
    s.resize(std::size_t(std::max(0, copied)));
    return s;
}

HWND comboEdit(HWND combo) {
    if (!IsWindow(combo)) return nullptr;
    COMBOBOXINFO info{};
    info.cbSize = sizeof(info);
    if (GetComboBoxInfo(combo, &info) && IsWindow(info.hwndItem)) {
        return info.hwndItem;
    }
    return FindWindowExW(combo, nullptr, L"Edit", nullptr);
}

std::wstring comboText(HWND combo) {
    HWND edit = comboEdit(combo);
    if (edit) return windowText(edit);
    return windowText(combo);
}

std::string jsonEscape(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += char(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c >= 32) {
            out += char(c);
        }
    }
    out += '"';
    return out;
}

// Query OWNERDATA cell text directly from Media Explorer's WM_NOTIFY handler.
std::wstring cellText(int row, int subitem) {
    if (!IsWindow(gExplorer) || !IsWindow(gList) || row < 0) return {};
    std::array<wchar_t, 4096> buffer{};
    NMLVDISPINFOW n{};
    n.hdr = {gList, UINT_PTR(GetDlgCtrlID(gList)), LVN_GETDISPINFOW};
    n.item.mask = LVIF_TEXT;
    n.item.iItem = row;
    n.item.iSubItem = subitem;
    n.item.pszText = buffer.data();
    n.item.cchTextMax = int(buffer.size());
    SendMessageW(gExplorer, WM_NOTIFY, n.hdr.idFrom, LPARAM(&n));
    buffer.back() = 0;
    if (n.item.pszText && n.item.pszText != LPSTR_TEXTCALLBACKW) {
        return n.item.pszText;
    }
    return {};
}

std::wstring normalizePath(const std::wstring& raw) {
    if (raw.empty()) return {};
    try {
        return std::filesystem::path(raw).lexically_normal().wstring();
    } catch (...) {
        return raw;
    }
}

std::wstring resolveRowDirect(int row, const std::wstring& location) {
    std::wstring name = cellText(row, 0);
    if (name.empty() || name == L"..") return {};
    std::wstring ext = cellText(row, 3);
    if (!ext.empty() && ext.front() == L'.') ext.erase(0, 1);

    auto withExt = [&](const std::wstring& base) -> std::wstring {
        if (ext.empty() || ext.find_first_of(L"\\/: *?<>|") != std::wstring::npos) return base;
        std::filesystem::path p(base);
        std::wstring currentExt = p.extension().wstring();
        if (!currentExt.empty() && currentExt.front() == L'.') currentExt.erase(0, 1);
        if (iequals(currentExt, ext)) return base;
        return base + L"." + ext;
    };

    std::filesystem::path candidate(name);
    if (candidate.is_absolute()) {
        std::wstring full = withExt(name);
        if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES) return normalizePath(full);
        return normalizePath(name);
    }

    // If current location is a filesystem directory, combine with it.
    std::filesystem::path dir(location);
    if (dir.is_absolute()) {
        std::wstring full = withExt((dir / candidate).wstring());
        if (GetFileAttributesW(full.c_str()) != INVALID_FILE_ATTRIBUTES) return normalizePath(full);
        return normalizePath((dir / candidate).wstring());
    }

    return {};
}

struct FullPathGuard {
    bool toggled = false;
    bool leadingWasOn = false;

    void enable() {
        if (toggled || !IsWindow(gExplorer) || !gGetToggleState) return;
        if (gGetToggleState(kExplorerSection, kCmdShowFullPath) == 0) {
            leadingWasOn = gGetToggleState(kExplorerSection, kCmdShowLeadingPath) == 1;
            SendMessageW(gExplorer, WM_COMMAND, kCmdShowFullPath, 0);
            toggled = true;
        }
    }

    ~FullPathGuard() {
        if (toggled && IsWindow(gExplorer)) {
            SendMessageW(gExplorer, WM_COMMAND, kCmdShowFullPath, 0);
            if (leadingWasOn && gGetToggleState && gGetToggleState(kExplorerSection, kCmdShowLeadingPath) != 1) {
                SendMessageW(gExplorer, WM_COMMAND, kCmdShowLeadingPath, 0);
            }
        }
    }
};

std::wstring resolveRowPath(int row, const std::wstring& location, FullPathGuard& guard) {
    std::wstring path = resolveRowDirect(row, location);
    if (!path.empty()) return path;
    guard.enable();
    path = resolveRowDirect(row, location);
    if (!path.empty()) return path;
    // Fallback to raw column 0 + ext key if file is virtual/missing on disk.
    std::wstring name = cellText(row, 0);
    std::wstring ext = cellText(row, 3);
    if (name.empty()) return {};
    return ext.empty() ? name : (name + L"|" + ext);
}

std::vector<int> readSelectedIndices() {
    std::vector<int> out;
    if (!IsWindow(gList)) return out;
    int idx = -1;
    while ((idx = ListView_GetNextItem(gList, idx, LVNI_SELECTED)) != -1) {
        out.push_back(idx);
        if (out.size() >= 1000) break;
    }
    return out;
}

int readFocusedIndex() {
    if (!IsWindow(gList)) return -1;
    return ListView_GetNextItem(gList, -1, LVNI_FOCUSED);
}

void savePinnedToExtState() {
    if (!gSetExtState) return;
    // Simple line-based serialization with hex-escaped fields to avoid delimiter issues.
    auto hexEncode = [](const std::wstring& w) {
        const std::string u = utf8(w);
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(u.size() * 2);
        for (unsigned char c : u) {
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
        return out;
    };
    std::ostringstream ss;
    for (const auto& item : gPinned) {
        ss << hexEncode(item.label) << '|'
           << hexEncode(item.location) << '|'
           << hexEncode(item.query) << '|'
           << hexEncode(item.fileType) << '|'
           << item.topIndex << '|'
           << hexEncode(item.topAnchorPath) << '|'
           << item.itemCount << '|'
           << item.focusedIndex << '|'
           << hexEncode(item.focusedPath) << '|';
        for (std::size_t i = 0; i < item.selectedPaths.size(); ++i) {
            if (i) ss << ',';
            ss << hexEncode(item.selectedPaths[i]);
        }
        ss << '|';
        for (std::size_t i = 0; i < item.selectedIndices.size(); ++i) {
            if (i) ss << ',';
            ss << item.selectedIndices[i];
        }
        ss << '\n';
    }
    gSetExtState(kSection, "pinned_v1", ss.str().c_str(), true);
}

void loadPinnedFromExtState() {
    gPinned.clear();
    if (!gGetExtState) return;
    const char* raw = gGetExtState(kSection, "pinned_v1");
    if (!raw || !*raw) return;

    auto hexDecode = [](const std::string& h) -> std::wstring {
        if (h.size() % 2 != 0) return {};
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        std::string bytes;
        bytes.reserve(h.size() / 2);
        for (std::size_t i = 0; i < h.size(); i += 2) {
            int hi = nibble(h[i]), lo = nibble(h[i + 1]);
            if (hi < 0 || lo < 0) return {};
            bytes.push_back(char((hi << 4) | lo));
        }
        return wide(bytes);
    };

    std::istringstream in(raw);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::vector<std::string> fields;
        std::size_t start = 0;
        while (true) {
            std::size_t pos = line.find('|', start);
            if (pos == std::string::npos) {
                fields.push_back(line.substr(start));
                break;
            }
            fields.push_back(line.substr(start, pos - start));
            start = pos + 1;
        }
        if (fields.size() < 11) continue;
        SearchSnapshot snap{};
        snap.pinned = true;
        snap.label = hexDecode(fields[0]);
        snap.location = hexDecode(fields[1]);
        snap.query = hexDecode(fields[2]);
        snap.fileType = hexDecode(fields[3]);
        snap.topIndex = std::atoi(fields[4].c_str());
        snap.topAnchorPath = hexDecode(fields[5]);
        snap.itemCount = std::atoi(fields[6].c_str());
        snap.focusedIndex = std::atoi(fields[7].c_str());
        snap.focusedPath = hexDecode(fields[8]);
        if (!fields[9].empty()) {
            std::istringstream ps(fields[9]);
            std::string tok;
            while (std::getline(ps, tok, ',')) {
                auto p = hexDecode(tok);
                if (!p.empty()) snap.selectedPaths.push_back(std::move(p));
            }
        }
        if (!fields[10].empty()) {
            std::istringstream is(fields[10]);
            std::string tok;
            while (std::getline(is, tok, ',')) {
                if (!tok.empty()) snap.selectedIndices.push_back(std::atoi(tok.c_str()));
            }
        }
        if (!snap.location.empty() && !snap.query.empty()) {
            gPinned.push_back(std::move(snap));
            if (gPinned.size() >= kMaxPinned) break;
        }
    }
}

void pushHistory(SearchSnapshot snap) {
    if (snap.location.empty() || trim(snap.query).empty()) return;
    snap.pinned = false;
    snap.updatedAt = nowMs();
    auto it = std::find_if(gHistory.begin(), gHistory.end(), [&](const SearchSnapshot& s) {
        return iequals(s.location, snap.location) && iequals(s.query, snap.query);
    });
    if (it != gHistory.end()) {
        gHistory.erase(it);
    }
    gHistory.push_back(std::move(snap));
    if (gHistory.size() > kMaxHistory) {
        gHistory.erase(gHistory.begin(), gHistory.begin() + (gHistory.size() - kMaxHistory));
    }
    gStatusDirty = true;
}

bool captureCurrentSnapshot(SearchSnapshot& out) {
    if (!IsWindow(gExplorer) || !IsWindow(gList)) return false;
    std::wstring loc = trim(comboText(GetDlgItem(gExplorer, kCtrlPathCombo)));
    std::wstring query = trim(comboText(GetDlgItem(gExplorer, kCtrlSearchCombo)));
    if (loc.empty() || query.empty()) return false;

    out = {};
    out.location = std::move(loc);
    out.query = std::move(query);
    out.fileType = trim(windowText(GetDlgItem(gExplorer, kCtrlFileTypeCombo)));
    out.itemCount = ListView_GetItemCount(gList);
    out.topIndex = std::max(0, ListView_GetTopIndex(gList));
    out.selectedIndices = readSelectedIndices();
    out.focusedIndex = readFocusedIndex();
    out.updatedAt = nowMs();

    FullPathGuard guard;
    if (out.itemCount > 0 && out.topIndex < out.itemCount) {
        out.topAnchorPath = resolveRowPath(out.topIndex, out.location, guard);
    }
    for (int row : out.selectedIndices) {
        if (row >= 0 && row < out.itemCount) {
            std::wstring p = resolveRowPath(row, out.location, guard);
            if (!p.empty()) out.selectedPaths.push_back(std::move(p));
        }
    }
    if (out.focusedIndex >= 0 && out.focusedIndex < out.itemCount) {
        out.focusedPath = resolveRowPath(out.focusedIndex, out.location, guard);
    }
    return true;
}

void updateActiveSession(bool forceRefreshPaths = false) {
    if (!IsWindow(gExplorer) || !IsWindow(gList) || gRestore.phase != RestorePhase::Idle) return;

    const std::wstring loc = trim(comboText(GetDlgItem(gExplorer, kCtrlPathCombo)));
    const std::wstring query = trim(comboText(GetDlgItem(gExplorer, kCtrlSearchCombo)));
    const int count = ListView_GetItemCount(gList);
    const int top = std::max(0, ListView_GetTopIndex(gList));
    const auto sel = readSelectedIndices();
    const int focus = readFocusedIndex();

    if (gHasActive) {
        const bool locChanged = !iequals(loc, gActive.location);
        const bool queryChanged = !iequals(query, gActive.query);
        if (locChanged || queryChanged) {
            bool shouldCommit = false;
            if (gAutoSave) {
                if (locChanged) {
                    shouldCommit = true;
                } else if (query.empty()) {
                    shouldCommit = true;
                } else {
                    // Avoid committing intermediate keystrokes while typing a single query.
                    const uint64_t age = nowMs() - gActiveQuerySince;
                    const bool isPrefixEdit = (query.size() > gActive.query.size()
                                               && iequals(query.substr(0, gActive.query.size()), gActive.query))
                                           || (gActive.query.size() > query.size()
                                               && iequals(gActive.query.substr(0, query.size()), query));
                    if (!isPrefixEdit || age >= 1200) {
                        shouldCommit = true;
                    }
                }
            }
            if (shouldCommit) {
                pushHistory(gActive);
            }
            gHasActive = false;
            gActive = {};
            gActiveObservedTop = -1;
            gActiveObservedCount = -1;
            gActiveObservedSel.clear();
            gActiveObservedFocus = -1;
            gStatusDirty = true;
        }
    }

    if (loc.empty() || query.empty()) return;

    if (!gHasActive) {
        gHasActive = true;
        gActive = {};
        gActive.location = loc;
        gActive.query = query;
        gActive.fileType = trim(windowText(GetDlgItem(gExplorer, kCtrlFileTypeCombo)));
        gActiveQuerySince = nowMs();
        forceRefreshPaths = true;
        gStatusDirty = true;
    }

    const bool viewChanged = forceRefreshPaths || top != gActiveObservedTop || count != gActiveObservedCount
                          || sel != gActiveObservedSel || focus != gActiveObservedFocus;
    if (!viewChanged) return;

    gActive.itemCount = count;
    gActive.topIndex = top;
    gActive.selectedIndices = sel;
    gActive.focusedIndex = focus;
    gActive.updatedAt = nowMs();

    FullPathGuard guard;
    gActive.topAnchorPath = (count > 0 && top < count) ? resolveRowPath(top, gActive.location, guard) : std::wstring{};
    gActive.selectedPaths.clear();
    for (int row : sel) {
        if (row >= 0 && row < count) {
            auto p = resolveRowPath(row, gActive.location, guard);
            if (!p.empty()) gActive.selectedPaths.push_back(std::move(p));
        }
    }
    gActive.focusedPath = (focus >= 0 && focus < count) ? resolveRowPath(focus, gActive.location, guard) : std::wstring{};

    gActiveObservedTop = top;
    gActiveObservedCount = count;
    gActiveObservedSel = sel;
    gActiveObservedFocus = focus;
    gStatusDirty = true;
}

bool selectTreeItemByText(HWND tree, HTREEITEM item, const std::wstring& targetName) {
    while (item) {
        wchar_t buf[512]{};
        TVITEMW tv{};
        tv.mask = TVIF_TEXT;
        tv.hItem = item;
        tv.pszText = buf;
        tv.cchTextMax = int(std::size(buf));
        if (TreeView_GetItem(tree, &tv)) {
            if (iequals(buf, targetName)) {
                TreeView_SelectItem(tree, item);
                return true;
            }
        }
        if (HTREEITEM child = TreeView_GetChild(tree, item)) {
            if (selectTreeItemByText(tree, child, targetName)) return true;
        }
        item = TreeView_GetNextSibling(tree, item);
    }
    return false;
}

bool navigateToLocation(const std::wstring& location) {
    if (!IsWindow(gExplorer) || location.empty()) return false;
    HWND pathCombo = GetDlgItem(gExplorer, kCtrlPathCombo);
    if (iequals(trim(comboText(pathCombo)), location)) return true;

    // 1. Filesystem directory: OpenMediaExplorer is the cleanest official API.
    // Note: REAPER requires a trailing backslash to enter a folder rather than
    // selecting it in its parent folder.
    bool isDb = location.size() >= 3 && iequals(location.substr(0, 3), L"DB:");
    if (!isDb && gOpenMediaExplorer) {
        std::filesystem::path p(location);
        DWORD attrs = GetFileAttributesW(location.c_str());
        if (p.is_absolute() && attrs != INVALID_FILE_ATTRIBUTES) {
            std::wstring navPath = location;
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) && !navPath.empty()
                && navPath.back() != L'\\' && navPath.back() != L'/') {
                navPath.push_back(L'\\');
            }
            gOpenMediaExplorer(utf8(navPath).c_str(), false);
            return true;
        }
    }

    // 2. Try selecting exact entry from 1002 ComboBox dropdown.
    if (IsWindow(pathCombo)) {
        LRESULT idx = SendMessageW(pathCombo, CB_FINDSTRINGEXACT, WPARAM(-1), LPARAM(location.c_str()));
        if (idx != CB_ERR) {
            SendMessageW(pathCombo, CB_SETCURSEL, WPARAM(idx), 0);
            SendMessageW(gExplorer, WM_COMMAND, MAKEWPARAM(kCtrlPathCombo, CBN_SELCHANGE), LPARAM(pathCombo));
            return true;
        }

        // 3. Type into 1002 Edit child and press Return.
        if (HWND edit = comboEdit(pathCombo)) {
            SetWindowTextW(edit, location.c_str());
            SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
            SendMessageW(edit, WM_KEYUP, VK_RETURN, 0);
            if (iequals(trim(comboText(pathCombo)), location)) return true;
        }
    }

    // 4. For "DB: Name", try selecting matching database node in Tree1 (1000).
    if (isDb) {
        HWND tree = GetDlgItem(gExplorer, kCtrlTree);
        if (IsWindow(tree)) {
            std::wstring dbName = trim(location.substr(3));
            HTREEITEM root = TreeView_GetRoot(tree);
            if (selectTreeItemByText(tree, root, dbName) || selectTreeItemByText(tree, root, location)) {
                return true;
            }
        }
    }
    return iequals(trim(comboText(pathCombo)), location);
}

void applyFileType(const std::wstring& fileType) {
    if (!IsWindow(gExplorer) || fileType.empty()) return;
    HWND ftCombo = GetDlgItem(gExplorer, kCtrlFileTypeCombo);
    if (!IsWindow(ftCombo)) return;
    if (iequals(trim(windowText(ftCombo)), fileType)) return;
    LRESULT idx = SendMessageW(ftCombo, CB_FINDSTRINGEXACT, WPARAM(-1), LPARAM(fileType.c_str()));
    if (idx != CB_ERR) {
        SendMessageW(ftCombo, CB_SETCURSEL, WPARAM(idx), 0);
        SendMessageW(gExplorer, WM_COMMAND, MAKEWPARAM(kCtrlFileTypeCombo, CBN_SELCHANGE), LPARAM(ftCombo));
    }
}

void applySearchQuery(const std::wstring& query) {
    if (!IsWindow(gExplorer)) return;
    HWND searchCombo = GetDlgItem(gExplorer, kCtrlSearchCombo);
    if (!IsWindow(searchCombo)) return;
    HWND edit = comboEdit(searchCombo);
    if (edit) {
        SetWindowTextW(edit, L"");
        if (query.empty()) {
            PostMessageW(edit, WM_CHAR, WPARAM(L' '), 0);
            PostMessageW(edit, WM_CHAR, WPARAM(VK_BACK), 0);
        } else {
            for (wchar_t ch : query) {
                PostMessageW(edit, WM_CHAR, WPARAM(ch), 0);
            }
        }
        PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        PostMessageW(edit, WM_KEYUP, VK_RETURN, 0);
    } else {
        SetWindowTextW(searchCombo, query.c_str());
    }
}

void finishRestore(bool ok, const std::string& reason) {
    const double elapsed = double(nowMs() - gRestore.startedAt);
    gLastRestoreMs = elapsed;
    gLastRestoreResult = reason;
    if (ok) ++gRestoresSucceeded;
    else ++gRestoresFailed;

    gRestore = {};
    gHasActive = false;
    updateActiveSession(true);
    gStatusDirty = true;
}

void applyRestoredSelectionAndScroll(const SearchSnapshot& target) {
    if (!IsWindow(gList) || !IsWindow(gExplorer)) {
        finishRestore(false, "window-lost");
        return;
    }

    const int count = ListView_GetItemCount(gList);
    if (count <= 0) {
        gLastRestoredTop = 0;
        gLastRestoredSelected = 0;
        finishRestore(true, "ok-empty");
        return;
    }

    // Temporarily suppress Autoplay while restoring selection so we don't blast audio.
    bool autoplaySuppressed = false;
    if (gGetToggleState && gGetToggleState(kExplorerSection, kCmdAutoplay) == 1) {
        SendMessageW(gExplorer, WM_COMMAND, kCmdAutoplay, 0);
        autoplaySuppressed = true;
    }

    FullPathGuard guard;
    std::vector<int> rowsToSelect;
    int targetFocusRow = -1;
    int targetTop = std::clamp(target.topIndex, 0, count - 1);

    // Fast path: check if saved anchor and selected indices still match paths directly.
    bool needScan = false;
    if (!target.topAnchorPath.empty()) {
        if (targetTop >= count || !iequals(resolveRowPath(targetTop, target.location, guard), target.topAnchorPath)) {
            needScan = true;
        }
    }

    if (!target.selectedPaths.empty()) {
        if (target.selectedPaths.size() == target.selectedIndices.size()) {
            bool allMatch = true;
            for (std::size_t i = 0; i < target.selectedIndices.size(); ++i) {
                int r = target.selectedIndices[i];
                if (r < 0 || r >= count || !iequals(resolveRowPath(r, target.location, guard), target.selectedPaths[i])) {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) {
                rowsToSelect = target.selectedIndices;
                if (target.focusedIndex >= 0 && target.focusedIndex < count) {
                    targetFocusRow = target.focusedIndex;
                }
            } else {
                needScan = true;
            }
        } else {
            needScan = true;
        }
    } else {
        for (int r : target.selectedIndices) {
            if (r >= 0 && r < count) rowsToSelect.push_back(r);
        }
        if (target.focusedIndex >= 0 && target.focusedIndex < count) {
            targetFocusRow = target.focusedIndex;
        }
    }

    if (needScan) {
        std::unordered_set<std::wstring> wantedLower;
        auto toLower = [](std::wstring s) {
            for (auto& c : s) c = towlower(c);
            return s;
        };
        for (const auto& p : target.selectedPaths) wantedLower.insert(toLower(p));
        const std::wstring anchorLower = toLower(target.topAnchorPath);
        const std::wstring focusLower = toLower(target.focusedPath);
        bool anchorFound = false;

        rowsToSelect.clear();
        const int scanLimit = std::min(count, kMaxScanRows);
        for (int r = 0; r < scanLimit; ++r) {
            std::wstring p = toLower(resolveRowPath(r, target.location, guard));
            if (p.empty()) continue;
            if (!anchorFound && !anchorLower.empty() && p == anchorLower) {
                targetTop = r;
                anchorFound = true;
            }
            if (!wantedLower.empty() && wantedLower.count(p)) {
                rowsToSelect.push_back(r);
            }
            if (targetFocusRow < 0 && !focusLower.empty() && p == focusLower) {
                targetFocusRow = r;
            }
            if ((anchorFound || anchorLower.empty())
                && rowsToSelect.size() >= wantedLower.size()
                && (targetFocusRow >= 0 || focusLower.empty())) {
                break;
            }
        }
    }

    // Clear existing selection/focus.
    ListView_SetItemState(gList, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);

    // Apply restored selection.
    for (int r : rowsToSelect) {
        if (r >= 0 && r < count) {
            ListView_SetItemState(gList, r, LVIS_SELECTED, LVIS_SELECTED);
        }
    }
    if (targetFocusRow < 0 && !rowsToSelect.empty()) {
        targetFocusRow = rowsToSelect.front();
    }
    if (targetFocusRow >= 0 && targetFocusRow < count) {
        ListView_SetItemState(gList, targetFocusRow, LVIS_FOCUSED, LVIS_FOCUSED);
    }

    // Exact pixel-based vertical scroll to targetTop.
    RECT rc{};
    if (ListView_GetItemRect(gList, 0, &rc, LVIR_BOUNDS)) {
        const int rowHeight = rc.bottom - rc.top;
        if (rowHeight > 0) {
            for (int attempt = 0; attempt < 3; ++attempt) {
                const int currentTop = ListView_GetTopIndex(gList);
                const int diff = targetTop - currentTop;
                if (diff == 0) break;
                ListView_Scroll(gList, 0, diff * rowHeight);
            }
        }
    }

    if (autoplaySuppressed && IsWindow(gExplorer)) {
        SendMessageW(gExplorer, WM_COMMAND, kCmdAutoplay, 0);
    }

    gLastRestoredTop = ListView_GetTopIndex(gList);
    gLastRestoredSelected = int(rowsToSelect.size());
    finishRestore(true, "ok");
}

void startRestore(const SearchSnapshot& snap) {
    if (snap.location.empty() || snap.query.empty()) return;
    // Save current active search before jumping away so user can bounce back!
    updateActiveSession(true);
    if (gHasActive && (!iequals(gActive.location, snap.location) || !iequals(gActive.query, snap.query))) {
        if (gAutoSave) pushHistory(gActive);
    }

    ++gRestoresStarted;
    gRestore = {};
    gRestore.target = snap;
    gRestore.startedAt = nowMs();
    gRestore.phaseAt = gRestore.startedAt;
    gRestore.lastMutationAt = gRestore.startedAt;
    gRestore.phase = IsWindow(gExplorer) && IsWindow(gList)
        ? RestorePhase::NavigateLocation
        : RestorePhase::EnsureOpen;
    gStatusDirty = true;
}

void stepRestore() {
    if (gRestore.phase == RestorePhase::Idle) return;
    const uint64_t now = nowMs();
    if (now - gRestore.startedAt > 10000) {
        finishRestore(false, "timeout");
        return;
    }

    switch (gRestore.phase) {
    case RestorePhase::EnsureOpen: {
        if (IsWindow(gExplorer) && IsWindow(gList)) {
            gRestore.phase = RestorePhase::NavigateLocation;
            gRestore.phaseAt = now;
            break;
        }
        if (now - gRestore.phaseAt == 0 || now - gRestore.phaseAt >= 300) {
            if (gOpenMediaExplorer) gOpenMediaExplorer("", false);
            else if (gMainOnCommand) gMainOnCommand(kCmdToggleMediaExplorer, 0);
            gRestore.phaseAt = now;
        }
        break;
    }
    case RestorePhase::NavigateLocation: {
        if (!IsWindow(gExplorer) || !IsWindow(gList)) {
            finishRestore(false, "window-closed");
            return;
        }
        if (!gRestore.locationNavSent) {
            gRestore.lastObservedCount = ListView_GetItemCount(gList);
            navigateToLocation(gRestore.target.location);
            applyFileType(gRestore.target.fileType);
            gRestore.locationNavSent = true;
            gRestore.phaseAt = now;
            gRestore.lastMutationAt = now;
        }
        const std::wstring curLoc = trim(comboText(GetDlgItem(gExplorer, kCtrlPathCombo)));
        const int curCount = ListView_GetItemCount(gList);
        if (curCount != gRestore.lastObservedCount) {
            gRestore.lastObservedCount = curCount;
            gRestore.lastMutationAt = now;
        }
        const bool locReady = iequals(curLoc, gRestore.target.location);
        const bool dirSettled = (now - gRestore.lastMutationAt >= 200);
        if ((locReady && dirSettled && now - gRestore.phaseAt >= 300) || now - gRestore.phaseAt >= 1000) {
            gRestore.phase = RestorePhase::ApplyQuery;
            gRestore.phaseAt = now;
        }
        break;
    }
    case RestorePhase::ApplyQuery: {
        if (!gRestore.querySent) {
            gRestore.lastObservedCount = ListView_GetItemCount(gList);
            gRestore.lastStatusText = windowText(GetDlgItem(gExplorer, kCtrlStatusLeft))
                                    + L"|" + windowText(GetDlgItem(gExplorer, kCtrlStatusRight));
            applySearchQuery(gRestore.target.query);
            gRestore.querySent = true;
            gRestore.phaseAt = now;
            gRestore.lastMutationAt = now;
            gRestore.phase = RestorePhase::WaitSettle;
        }
        break;
    }
    case RestorePhase::WaitSettle: {
        if (!IsWindow(gExplorer) || !IsWindow(gList)) {
            finishRestore(false, "window-closed");
            return;
        }
        const int curCount = ListView_GetItemCount(gList);
        const std::wstring curStatus = windowText(GetDlgItem(gExplorer, kCtrlStatusLeft))
                                     + L"|" + windowText(GetDlgItem(gExplorer, kCtrlStatusRight));
        if (curCount != gRestore.lastObservedCount || curStatus != gRestore.lastStatusText) {
            gRestore.lastObservedCount = curCount;
            gRestore.lastStatusText = curStatus;
            gRestore.lastMutationAt = now;
            gRestore.sawMutation = true;
        }
        // Check if REAPER status text indicates active searching.
        const bool searching = curStatus.find(L"Searching") != std::wstring::npos
                            || curStatus.find(L"searching") != std::wstring::npos;
        const uint64_t quietMs = now - gRestore.lastMutationAt;
        const uint64_t sinceQueryMs = now - gRestore.phaseAt;
        if (!searching && quietMs >= 220 && sinceQueryMs >= 250) {
            gRestore.phase = RestorePhase::ApplyViewState;
        }
        break;
    }
    case RestorePhase::ApplyViewState: {
        applyRestoredSelectionAndScroll(gRestore.target);
        break;
    }
    case RestorePhase::Idle:
        break;
    }
}

void publishStatus() {
    if (!gSetExtState) return;
    std::ostringstream s;
    s << "{\"version\":" << jsonEscape(kVersion)
      << ",\"attached\":" << (IsWindow(gExplorer) && IsWindow(gList) ? "true" : "false")
      << ",\"auto_save\":" << (gAutoSave ? "true" : "false")
      << ",\"history_count\":" << gHistory.size()
      << ",\"pinned_count\":" << gPinned.size()
      << ",\"has_active\":" << (gHasActive ? "true" : "false")
      << ",\"active_location\":" << jsonEscape(utf8(gActive.location))
      << ",\"active_query\":" << jsonEscape(utf8(gActive.query))
      << ",\"active_top\":" << gActive.topIndex
      << ",\"active_count\":" << gActive.itemCount
      << ",\"active_selected\":" << gActive.selectedPaths.size()
      << ",\"restore_phase\":" << int(gRestore.phase)
      << ",\"restores_started\":" << gRestoresStarted
      << ",\"restores_succeeded\":" << gRestoresSucceeded
      << ",\"restores_failed\":" << gRestoresFailed
      << ",\"last_restore_result\":" << jsonEscape(gLastRestoreResult)
      << ",\"last_restore_ms\":" << gLastRestoreMs
      << ",\"last_restored_top\":" << gLastRestoredTop
      << ",\"last_restored_selected\":" << gLastRestoredSelected
      << ",\"error\":" << jsonEscape(gLastError)
      << ",\"history\":[";
    for (std::size_t i = 0; i < gHistory.size(); ++i) {
        if (i) s << ',';
        const auto& h = gHistory[i];
        s << "{\"location\":" << jsonEscape(utf8(h.location))
          << ",\"query\":" << jsonEscape(utf8(h.query))
          << ",\"top\":" << h.topIndex
          << ",\"count\":" << h.itemCount
          << ",\"selected\":" << h.selectedPaths.size()
          << ",\"anchor\":" << jsonEscape(utf8(h.topAnchorPath)) << '}';
    }
    s << "]}";
    gSetExtState(kSection, "status", s.str().c_str(), false);
    gStatusDirty = false;
}

LRESULT CALLBACK listProc(HWND w, UINT m, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (m == LVM_SETITEMCOUNT && gRestore.phase == RestorePhase::WaitSettle) {
        gRestore.lastMutationAt = nowMs();
        gRestore.sawMutation = true;
    }
    if ((m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_KEYDOWN) && gRestore.phase != RestorePhase::Idle) {
        // User interacted manually; cancel pending auto-restore so we don't fight the user.
        finishRestore(false, "user-cancelled");
    }
    return DefSubclassProc(w, m, wp, lp);
}

LRESULT CALLBACK explorerProc(HWND w, UINT m, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (m == WM_DESTROY) {
        updateActiveSession(false);
        if (gHasActive && gAutoSave) {
            pushHistory(gActive);
            gHasActive = false;
        }
    }
    return DefSubclassProc(w, m, wp, lp);
}

void detach() {
    if (IsWindow(gList)) RemoveWindowSubclass(gList, listProc, kSubclassId);
    if (IsWindow(gExplorer)) RemoveWindowSubclass(gExplorer, explorerProc, kSubclassId);
    gExplorer = nullptr;
    gList = nullptr;
    gStatusDirty = true;
}

BOOL CALLBACK findExplorerProc(HWND w, LPARAM) {
    HWND list = GetDlgItem(w, kCtrlList);
    if (list && GetDlgItem(w, kCtrlPathCombo) && GetDlgItem(w, kCtrlSearchCombo)) {
        wchar_t cls[64]{};
        GetClassNameW(list, cls, 64);
        if (std::wstring(cls) == L"SysListView32") {
            gExplorer = w;
            gList = list;
            return FALSE;
        }
    }
    return TRUE;
}

BOOL CALLBACK findRootProc(HWND w, LPARAM) {
    findExplorerProc(w, 0);
    if (!gExplorer) EnumChildWindows(w, findExplorerProc, 0);
    return gExplorer ? FALSE : TRUE;
}

bool attach() {
    EnumThreadWindows(GetCurrentThreadId(), findRootProc, 0);
    if (!gExplorer || !gList) return false;
    if (!SetWindowSubclass(gExplorer, explorerProc, kSubclassId, 0)) {
        gExplorer = gList = nullptr;
        return false;
    }
    if (!SetWindowSubclass(gList, listProc, kSubclassId, 0)) {
        detach();
        return false;
    }
    gStatusDirty = true;
    return true;
}

void cmdReturnPrevious() {
    updateActiveSession(true);
    if (gHistory.empty()) return;

    // Pick the most recent history entry that differs from the current active (location, query),
    // or the latest entry if we are currently not in a search view.
    for (int i = int(gHistory.size()) - 1; i >= 0; --i) {
        const auto& cand = gHistory[std::size_t(i)];
        if (!gHasActive || !iequals(cand.location, gActive.location) || !iequals(cand.query, gActive.query)) {
            SearchSnapshot target = cand;
            startRestore(target);
            return;
        }
    }
    startRestore(gHistory.back());
}

void cmdSaveSnapshot() {
    SearchSnapshot snap;
    if (!captureCurrentSnapshot(snap)) return;
    snap.pinned = true;
    std::wstring shortLoc = snap.location;
    try {
        std::filesystem::path p(snap.location);
        if (!p.filename().empty()) shortLoc = p.filename().wstring();
    } catch (...) {}
    snap.label = L"[" + shortLoc + L"] " + snap.query;

    auto it = std::find_if(gPinned.begin(), gPinned.end(), [&](const SearchSnapshot& s) {
        return iequals(s.location, snap.location) && iequals(s.query, snap.query);
    });
    if (it != gPinned.end()) {
        *it = std::move(snap);
    } else {
        gPinned.push_back(std::move(snap));
        if (gPinned.size() > kMaxPinned) gPinned.erase(gPinned.begin());
    }
    savePinnedToExtState();
    gStatusDirty = true;
    publishStatus();
}

void cmdShowMenu() {
    updateActiveSession(true);
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    constexpr UINT kBasePinned = 1000;
    constexpr UINT kBaseHistory = 2000;
    constexpr UINT kIdSaveNow = 3001;
    constexpr UINT kIdClearHistory = 3002;
    constexpr UINT kIdToggleAuto = 3003;

    auto formatItem = [](const SearchSnapshot& s) -> std::wstring {
        std::wstring loc = s.location;
        if (loc.size() > 36) loc = L"..." + loc.substr(loc.size() - 33);
        std::wostringstream ws;
        ws << s.query << L"  [" << loc << L"]  (row " << s.topIndex
           << L", sel " << s.selectedPaths.size() << L", total " << s.itemCount << L")";
        return ws.str();
    };

    AppendMenuW(menu, MF_STRING, kIdSaveNow, L"Save Current Search Snapshot");
    AppendMenuW(menu, MF_STRING | (gAutoSave ? MF_CHECKED : 0), kIdToggleAuto, L"Auto-save Search History");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (!gPinned.empty()) {
        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"-- Saved Snapshots --");
        for (int i = int(gPinned.size()) - 1; i >= 0; --i) {
            AppendMenuW(menu, MF_STRING, kBasePinned + UINT(i), formatItem(gPinned[std::size_t(i)]).c_str());
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }

    if (!gHistory.empty()) {
        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"-- Recent Search History --");
        for (int i = int(gHistory.size()) - 1; i >= 0; --i) {
            AppendMenuW(menu, MF_STRING, kBaseHistory + UINT(i), formatItem(gHistory[std::size_t(i)]).c_str());
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kIdClearHistory, L"Clear Recent History");
    } else if (gPinned.empty()) {
        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"(No saved search results yet)");
    }

    POINT pt{};
    GetCursorPos(&pt);
    HWND owner = IsWindow(gExplorer) ? gExplorer : gHost.hwnd_main;
    SetForegroundWindow(owner);
    UINT chosen = UINT(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, owner, nullptr));
    DestroyMenu(menu);

    if (chosen == kIdSaveNow) {
        cmdSaveSnapshot();
    } else if (chosen == kIdClearHistory) {
        gHistory.clear();
        gStatusDirty = true;
        publishStatus();
    } else if (chosen == kIdToggleAuto) {
        gAutoSave = !gAutoSave;
        if (gSetExtState) gSetExtState(kSection, "auto_save", gAutoSave ? "1" : "0", true);
        if (gRefreshToolbar) {
            gRefreshToolbar(0, gActToggle.mainReg.accel.cmd);
            gRefreshToolbar(kExplorerSection, gActToggle.explorerCmd);
        }
        gStatusDirty = true;
        publishStatus();
    } else if (chosen >= kBasePinned && chosen < kBasePinned + gPinned.size()) {
        startRestore(gPinned[chosen - kBasePinned]);
    } else if (chosen >= kBaseHistory && chosen < kBaseHistory + gHistory.size()) {
        startRestore(gHistory[chosen - kBaseHistory]);
    }
}

void cmdToggleAuto() {
    gAutoSave = !gAutoSave;
    if (gSetExtState) gSetExtState(kSection, "auto_save", gAutoSave ? "1" : "0", true);
    if (gRefreshToolbar) {
        gRefreshToolbar(0, gActToggle.mainReg.accel.cmd);
        gRefreshToolbar(kExplorerSection, gActToggle.explorerCmd);
    }
    gStatusDirty = true;
    publishStatus();
}

void timerProc() {
    if (gBusy) return;
    gBusy = true;
    try {
        const uint64_t now = nowMs();
        if (gExplorer && (!IsWindow(gExplorer) || !IsWindow(gList))) {
            detach();
        }
        if (!gExplorer && now - gLastAttachScan >= 400) {
            gLastAttachScan = now;
            attach();
        }

        if (gRestore.phase != RestorePhase::Idle) {
            stepRestore();
        } else if (gExplorer && now - gLastPoll >= 120) {
            gLastPoll = now;
            updateActiveSession(false);
        }

        if (gStatusDirty && now - gLastStatusPublish >= 150) {
            gLastStatusPublish = now;
            publishStatus();
        }
    } catch (const std::exception& e) {
        gLastError = e.what();
        gStatusDirty = true;
    }
    gBusy = false;
}

bool handleAction(int cmd, bool isExplorer) {
    auto match = [&](const ActionPair& a) {
        return isExplorer ? (a.explorerCmd > 0 && cmd == a.explorerCmd)
                          : (a.mainRegistered && cmd == a.mainReg.accel.cmd);
    };
    if (match(gActReturn)) { cmdReturnPrevious(); return true; }
    if (match(gActSave)) { cmdSaveSnapshot(); return true; }
    if (match(gActMenu)) { cmdShowMenu(); return true; }
    if (match(gActToggle)) { cmdToggleAuto(); return true; }
    return false;
}

bool mainCommandHook(int cmd, int) {
    return handleAction(cmd, false);
}

bool explorerCommandHook(KbdSectionInfo* ctx, int cmd, int, int, int, HWND) {
    if (!ctx || ctx->uniqueID != kExplorerSection) return false;
    return handleAction(cmd, true);
}

int toggleStateHook(int cmd) {
    if (cmd > 0 && (cmd == gActToggle.explorerCmd || (gActToggle.mainRegistered && cmd == gActToggle.mainReg.accel.cmd))) {
        return gAutoSave ? 1 : 0;
    }
    return -1;
}

bool registerPair(ActionPair& a) {
    const int cmd = gHost.Register("command_id", const_cast<char*>(a.mainName));
    if (cmd <= 0 || cmd > std::numeric_limits<WORD>::max()) return false;
    a.mainReg.accel.cmd = WORD(cmd);
    a.mainReg.desc = a.desc;
    a.mainRegistered = gHost.Register("gaccel", &a.mainReg) != 0;
    if (!a.mainRegistered) return false;

    a.explorerReg = {kExplorerSection, a.explorerName, a.desc, nullptr};
    a.explorerCmd = gHost.Register("custom_action", &a.explorerReg);
    return a.explorerCmd > 0;
}

void unregisterPair(ActionPair& a) {
    if (a.explorerCmd > 0) gHost.Register("-custom_action", &a.explorerReg);
    if (a.mainRegistered) gHost.Register("-gaccel", &a.mainReg);
    a.explorerCmd = 0;
    a.mainRegistered = false;
}

template <typename Fn>
bool loadApi(Fn& out, const char* name) {
    out = reinterpret_cast<Fn>(gHost.GetFunc(name));
    return out != nullptr;
}

} // namespace

static int searchResultEntry(
    REAPER_PLUGIN_HINSTANCE, reaper_plugin_info_t* rec) {
    if (!rec) {
        if (gHost.Register) {
            gHost.Register("-timer", reinterpret_cast<void*>(timerProc));
            gHost.Register("-toggleaction", reinterpret_cast<void*>(toggleStateHook));
            gHost.Register("-hookcommand2", reinterpret_cast<void*>(explorerCommandHook));
            gHost.Register("-hookcommand", reinterpret_cast<void*>(mainCommandHook));
            unregisterPair(gActToggle);
            unregisterPair(gActMenu);
            unregisterPair(gActSave);
            unregisterPair(gActReturn);
        }
        detach();
        gHost = {};
        return 0;
    }

    if (rec->caller_version != REAPER_PLUGIN_VERSION || !rec->Register || !rec->GetFunc) return 0;
    gHost = *rec;

    if (!loadApi(gGetExtState, "GetExtState") || !loadApi(gSetExtState, "SetExtState")
        || !loadApi(gGetToggleState, "GetToggleCommandStateEx")) {
        return 0;
    }
    loadApi(gOpenMediaExplorer, "OpenMediaExplorer");
    loadApi(gMainOnCommand, "Main_OnCommand");
    loadApi(gRefreshToolbar, "RefreshToolbar2");

    gAutoSave = std::string(gGetExtState(kSection, "auto_save")) != "0";
    loadPinnedFromExtState();

    if (!registerPair(gActReturn) || !registerPair(gActSave)
        || !registerPair(gActMenu) || !registerPair(gActToggle)) {
        return 0;
    }

    gHost.Register("hookcommand", reinterpret_cast<void*>(mainCommandHook));
    gHost.Register("hookcommand2", reinterpret_cast<void*>(explorerCommandHook));
    gHost.Register("toggleaction", reinterpret_cast<void*>(toggleStateHook));
    gHost.Register("timer", reinterpret_cast<void*>(timerProc));

    publishStatus();
    return 1;
}

namespace meplus::search_result {
bool load(REAPER_PLUGIN_HINSTANCE instance, reaper_plugin_info_t& info) {
    if (searchResultEntry(instance, &info)) return true;
    searchResultEntry(nullptr, nullptr);
    return false;
}
void unload() {
    searchResultEntry(nullptr, nullptr);
}
}