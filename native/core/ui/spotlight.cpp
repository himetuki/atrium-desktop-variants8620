#include "ui/spotlight.h"
#include "design_tokens.h"
#include "ui/kit.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "shell/keyboard_hook.h"
#include "shell/shell_icon.h"
#include "shell/shell_launch.h"
#include "shell/shell_taskbar.h"
#include "shell/system_search.h"

#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace atrium {

namespace {

bool StartsWith(const std::wstring& name, const std::wstring& query)
{
    return !query.empty() && CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE, name.c_str(), int(std::min(name.size(), query.size())), query.c_str(),
                                             int(query.size()), nullptr, nullptr, 0) == CSTR_EQUAL;
}

// File Explorer's search for the same words: search-ms:query=<words>, its reserved characters escaped.
std::wstring ExplorerSearch(const std::wstring& query)
{
    std::wstring out = L"search-ms:query=";
    for (const wchar_t ch : query) {
        if (ch < 0x80 && !iswalnum(ch) && ch != L'-' && ch != L'_' && ch != L'.' && ch != L'~') {
            wchar_t esc[4];
            swprintf_s(esc, L"%%%02X", unsigned(ch));
            out += esc;
        } else {
            out += ch;
        }
    }
    return out;
}

// A folder as a person reads it: the shell's own name for the folders it knows (文档, 下载) and the
// profile left out, the middle of a deep path folded away: "文档 › Codex › … › refs".
std::wstring FriendlyFolder(const std::wstring& folder)
{
    static constexpr size_t kMaxFriendlyFolders = 256;
    static std::map<std::wstring, std::wstring> shown; // the shell's name for each folder asked (UI thread)
    auto name = [](const std::wstring& path) {
        if (const auto it = shown.find(path); it != shown.end())
            return it->second;
        if (shown.size() >= kMaxFriendlyFolders)
            shown.clear();
        SHFILEINFOW info{};
        std::wstring label = SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_DISPLAYNAME) && *info.szDisplayName ?
                                 info.szDisplayName :
                                 path.substr(path.find_last_of(L'\\') + 1);
        return shown.emplace(path, std::move(label)).first->second;
    };
    wchar_t profile[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    std::wstring base;
    if (GetEnvironmentVariableW(L"USERPROFILE", profile, n) && folder.size() > wcslen(profile) && _wcsnicmp(folder.c_str(), profile, wcslen(profile)) == 0 &&
        folder[wcslen(profile)] == L'\\')
        base = profile;
    std::vector<std::wstring> parts;
    size_t at = base.empty() ? 0 : base.size() + 1;
    std::wstring sofar = base;
    while (at < folder.size()) {
        const size_t next = std::min(folder.find(L'\\', at), folder.size());
        sofar = sofar.empty() ? folder.substr(0, next) : sofar + L"\\" + folder.substr(at, next - at);
        parts.push_back(parts.empty() && !base.empty() ? name(sofar) : folder.substr(at, next - at));
        at = next + 1;
    }
    if (parts.size() > 4)
        parts.erase(parts.begin() + 2, parts.end() - 1), parts.insert(parts.end() - 1, L"…");
    std::wstring out;
    for (const std::wstring& p : parts)
        out += (out.empty() ? L"" : L" › ") + p;
    return out;
}

// A path's name and the folder it is in.
std::pair<std::wstring, std::wstring> SplitPath(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L'\\');
    if (slash == std::wstring::npos)
        return {path, {}};
    return {path.substr(slash + 1), path.substr(0, slash == 2 ? 3 : slash)}; // "C:\\" keeps its slash
}

void Reveal(const std::wstring& path)
{
    PIDLIST_ABSOLUTE item = nullptr;
    if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr)) && item) {
        SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        CoTaskMemFree(item);
    }
}

} // namespace

std::wstring Spotlight::FormatCount(uint64_t n)
{
    std::wstring s = std::to_wstring(n);
    for (int i = int(s.size()) - 3; i > 0; i -= 3)
        s.insert(size_t(i), 1, L',');
    return s;
}

Spotlight::Spotlight(HINSTANCE instance, AppCatalog& catalog) : surface_(instance, L"Atrium Spotlight", true), catalog_(catalog)
{
    surface_.SetMaterial(MaterialSurface::Spotlight);
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };
    surface_.onDismiss = [this] { Close(); };
    iconThread_ = std::thread([this, ui = surface_.Hwnd()] { IconWorker(ui); });
}

void Spotlight::SetSearchOptions(const SearchOptions& options)
{
    searchOptions_ = options;
    if (Visible())
        Close();
    fileSearch_.reset();
    everythingSearch_.reset();
    fileQuery_ = 0;
}

Spotlight::~Spotlight()
{
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    {
        std::lock_guard g(iconMu_);
        iconStop_ = true;
        iconJobs_.clear();
        iconResults_.clear();
        revealJobs_.clear();
    }
    iconCv_.notify_all();
    if (iconThread_.joinable())
        iconThread_.join();
}

void Spotlight::Toggle(RECT work, HWND previous)
{
    if (Visible() && !closing_)
        Close();
    else
        Open(work, previous);
}

void Spotlight::Open(RECT work, HWND previous)
{
    KillTimer(surface_.Hwnd(), kCloseTimer);
    closing_ = false;
    previous_ = previous;
    query_.clear();
    selection_ = {};
    textScroll_ = 0;
    pendingHigh_ = 0;
    composition_.clear();
    scope_ = Scope::All;
    answers_.clear();
    apps_.clear();
    files_.clear();
    fileTotalMatches_ = 0;
    expandedSections_ = 0;
    results_.clear();
    rows_.clear();
    sel_ = hover_ = headerActionHover_ = -1;
    clearRect_.reset();
    clearHover_ = false;
    scroll_ = scrollTarget_ = 0;
    scrollActiveUntil_ = 0;
    scrollHover_ = scrollDragging_ = false;
    scrollBarVis_ = {};
    states_.Clear();
    fileQuery_ = 0;
    const float s = PopupScale(work);
    const float workWDip = float(work.right - work.left) / s;
    const float workHDip = float(work.bottom - work.top) / s;
    w_ = std::min(kW, std::max(480.f, workWDip - 80.f));
    maxListH_ = std::min(kMaxList, std::max(280.f, workHDip * 0.72f - kFieldH - 2 * kListPad - kFooterH));
    maxH_ = kFieldH + 2 * kListPad + maxListH_ + kFooterH;
    shownH_ = kFieldH;
    iconPx_ = int(std::lround(kIcon * s));
    const LONG cx = (work.left + work.right) / 2, halfW = std::lround(w_ * s / 2);
    const LONG top = work.top + LONG(float(work.bottom - work.top) * kFromTop);
    const RECT rect{cx - halfW, top, cx + halfW, top + std::lround(maxH_ * s)};
    surface_.SetRadius(std::max(radius_, design::kRadiusXl));
    Publish();
    surface_.Show(rect, true, POINT{cx, top + std::lround(kFieldH * s / 2)});
    // From the shortcut the keys belong to the app in front: borrow its input to take them.
    if (const HWND fg = GetForegroundWindow(); fg != surface_.Hwnd()) {
        ForegroundAttach attach(fg);
        SetForegroundWindow(surface_.Hwnd());
        SetFocus(surface_.Hwnd());
    }
    opened_ = true;
    if (mouseWatcherToken_ <= 0)
        mouseWatcherToken_ = KeyboardHook::Instance().AddMouseDownWatcher(surface_.Hwnd(), kOutsideClickMsg);
    if (const UINT blink = GetCaretBlinkTime(); blink != INFINITE)
        SetTimer(surface_.Hwnd(), kCaretTimer, std::max(1u, blink), nullptr);
    lastPaint_ = ClockMs();
    PlaceIme();
    catalog_.Refresh();
    if (!fileSearch_ && (!searchOptions_.everything || searchOptions_.fallbackUserFolders)) {
        filesearch::Options options;
        options.disableService = !searchOptions_.indexer || searchOptions_.everything;
        fileSearch_ = std::make_unique<filesearch::FileSearch>(surface_.Hwnd(), kFilesMsg, options);
        fileSearch_->Start();
    }
    if (searchOptions_.everything && !everythingSearch_) {
        everything::Options options;
        options.executablePath = searchOptions_.everythingPath;
        options.timeoutMs = searchOptions_.everythingTimeoutMs;
        everythingSearch_ = std::make_unique<everything::Search>(surface_.Hwnd(), kFilesMsg, options);
    }
}

void Spotlight::Close()
{
    if (!surface_.Visible() || closing_)
        return;
    closing_ = true;
    lastClosed_ = GetTickCount64();
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    if (scrollDragging_) {
        scrollDragging_ = false;
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
    }
    KillTimer(surface_.Hwnd(), kCaretTimer);
    KillTimer(surface_.Hwnd(), kQueryTimer);
    KillTimer(surface_.Hwnd(), kScrollFadeTimer);
    composition_.clear();
    fileQuery_ = 0; // a late answer is dropped
    // Drop work for the closed list. Explicit "show in folder" requests still run.
    {
        std::lock_guard lock(iconMu_);
        iconJobs_.clear();
        iconResults_.clear();
    }
    fileIcons_.clear();
    surface_.Hide(true);
    SetTimer(surface_.Hwnd(), kCloseTimer, 260, nullptr);
}

void Spotlight::Finish()
{
    KillTimer(surface_.Hwnd(), kCloseTimer);
    closing_ = false;
    catalog_.SetVisibleIcons(VisibleIconsOwner::Spotlight, {});
    apps_.clear();
    files_.clear();
    results_.clear();
    rows_.clear();
    if (previous_ && IsWindow(previous_)) {
        const HWND fg = GetForegroundWindow();
        if (!fg || fg == surface_.Hwnd())
            SetForegroundWindow(previous_);
    }
    previous_ = nullptr;
}

void Spotlight::Refresh()
{
    if (!Visible() || closing_)
        return;
    if (!query_.empty())
        Search(); // the catalog's matches again (a list that came late)
    surface_.Invalidate();
}

// ---- Searching ----

void Spotlight::ReplaceSelection(std::wstring_view value)
{
    selection_.Replace(query_, value, kMaxQuery);
    QueryChanged();
}

void Spotlight::ClearQuery()
{
    selection_ = {};
    query_.clear();
    QueryChanged();
}

void Spotlight::QueryChanged()
{
    scroll_ = scrollTarget_ = 0;
    sel_ = hover_ = headerActionHover_ = -1;
    files_.clear();
    fileTotalMatches_ = 0;
    expandedSections_ = 0;
    fileQuery_ = 0;
    Search();
    KillTimer(surface_.Hwnd(), kQueryTimer);
    if ((fileSearch_ || everythingSearch_) && !query_.empty())
        SetTimer(surface_.Hwnd(), kQueryTimer, kQueryDelayMs, nullptr);
    surface_.Invalidate();
    PlaceIme();
}

void Spotlight::Search()
{
    apps_.clear();
    answers_ = scope_ == Scope::All ? quick::Answers(query_) : std::vector<quick::Answer>{};
    // With nothing typed, the apps or the settings asked for are all listed, by name.
    const bool listAll = query_.empty() && (scope_ == Scope::Apps || scope_ == Scope::Settings);
    if (!query_.empty() || listAll) {
        const AppCatalog::PreparedQuery q = AppCatalog::PrepareQuery(query_);
        std::vector<CatalogApp> found;
        for (const auto index = catalog_.StartIndex(); const CatalogApp& a : *index)
            if (listAll ? a.searchOnly == (scope_ == Scope::Settings) : AppCatalog::MatchesPrepared(a, q))
                found.push_back(a);
        if (listAll)
            std::ranges::sort(found, [](const CatalogApp& a, const CatalogApp& b) {
                return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, a.name.c_str(), -1, b.name.c_str(), -1, nullptr, nullptr, 0) ==
                       CSTR_LESS_THAN;
            });
        std::ranges::stable_partition(found, [&](const CatalogApp& a) { return StartsWith(a.name, query_); });
        DeduplicateSystemSearchResults(found);
        for (CatalogApp& a : found)
            apps_.push_back({a.searchOnly ? Kind::Setting : Kind::App, a.name, {}, std::move(a), {}});
    }
    BuildRows();
}

void Spotlight::AskFiles()
{
    if (!query_.empty() && Visible() && ((scope_ == Scope::All && answers_.empty()) || scope_ == Scope::Files)) {
        if (everythingSearch_ && everythingSearch_->Available())
            fileQuery_ = everythingSearch_->Query(query_, kFilesMax);
        else if (fileSearch_)
            fileQuery_ = fileSearch_->Query(query_, kFilesMax);
    }
}

void Spotlight::OnFiles(uint32_t id)
{
    std::vector<filesearch::Result> found;
    uint64_t totalMatches = 0;
    if (id != fileQuery_)
        return;
    const bool took = (everythingSearch_ && everythingSearch_->Available()) ? everythingSearch_->Take(id, found, &totalMatches) :
                                                                              fileSearch_ && fileSearch_->Take(id, found, &totalMatches);
    if (!took)
        return;
    // In the index's order: the names as typed first, the places people keep things before the rest.
    files_.clear();
    fileTotalMatches_ = totalMatches;
    for (filesearch::Result& f : found) {
        auto [name, folder] = SplitPath(f.path);
        files_.push_back({f.folder ? Kind::Folder : Kind::File, std::move(name), FriendlyFolder(folder), {}, std::move(f.path)});
    }
    BuildRows();
    if (MaxScroll() > 1.f)
        NoteScrollActivity(1100.0);
    surface_.Invalidate();
}

std::wstring Spotlight::RowKey(int row) const
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header)
        return {};
    const Result& r = results_[size_t(rows_[size_t(row)].result)];
    return r.path.empty() ? r.app.id : r.path;
}

void Spotlight::AddSection(const wchar_t* title, uint8_t section, const std::vector<const Result*>& list, size_t max, const Result* top, bool moreBeyondLoaded)
{
    size_t avail = 0;
    for (const Result* r : list)
        if (r != top)
            ++avail;
    if (avail == 0)
        return;
    const bool expandable = scope_ == Scope::All && section != 0 && avail > max;
    const bool expanded = expandable && ((expandedSections_ & (1u << section)) != 0);
    const size_t limit = expanded ? avail : max;
    Row header{true, Tr(title), {}, -1, expandable ? section : uint8_t(0), {}};
    if (expandable) {
        const std::wstring countStr = FormatCount(avail);
        header.actionText = expanded         ? Tr(L"Show less") :
                            moreBeyondLoaded ? TrFormat(L"Show more (%s)", countStr.c_str()) :
                                               TrFormat(L"Show all (%s)", countStr.c_str());
    }
    rows_.push_back(std::move(header));
    size_t n = 0;
    for (const Result* r : list) {
        if (r == top)
            continue;
        if (n++ >= limit)
            break;
        results_.push_back(*r);
        rows_.push_back({false, {}, {}, int(results_.size()) - 1, 0, {}});
    }
}

void Spotlight::ToggleSection(uint8_t section)
{
    if (section == 0)
        return;
    expandedSections_ ^= uint8_t(1u << section);
    BuildRows();
    if (MaxScroll() > 1.f)
        NoteScrollActivity(1100.0);
    surface_.Invalidate();
}

void Spotlight::BuildRows()
{
    const std::wstring wasKey = RowKey(sel_);
    results_.clear();
    rows_.clear();
    sel_ = -1;
    headerActionHover_ = -1;
    if (query_.empty() && apps_.empty()) {
        scroll_ = scrollTarget_ = 0;
        return;
    }
    std::vector<const Result*> apps, settings, folders, files;
    for (const Result& r : apps_)
        if ((r.kind == Kind::Setting ? Scope::Settings : Scope::Apps) == scope_ || scope_ == Scope::All)
            (r.kind == Kind::Setting ? settings : apps).push_back(&r);
    if ((scope_ == Scope::All && answers_.empty()) || scope_ == Scope::Files) // a sum or a conversion is not a name
        for (const Result& r : files_)
            (r.kind == Kind::Folder ? folders : files).push_back(&r);
    AddAnswers();
    const bool all = scope_ == Scope::All;
    const bool moreFilesBeyondLoaded = fileTotalMatches_ > files_.size();
    const Result* top = all ? TopHit(apps, settings) : nullptr;
    if (top) {
        rows_.push_back({true, Tr(L"Top Hit"), {}, -1, 0, {}});
        results_.push_back(*top);
        rows_.push_back({false, {}, {}, int(results_.size()) - 1, 0, {}});
    }
    AddSection(L"Applications", kSecApps, apps, all ? kMaxApps : kScopedApps, top, false);
    AddSection(L"System Settings", kSecSettings, settings, all ? kMaxSettings : kScopedSettings, top, false);
    AddSection(L"Folders", kSecFolders, folders, all ? kMaxFolders : kScopedFolders, top, moreFilesBeyondLoaded);
    AddSection(L"Documents", kSecFiles, files, all ? kMaxFiles : kScopedFiles, top, moreFilesBeyondLoaded);
    // The rows that carry the file search on: only under files asked for by name.
    const bool filesAsked = (all && answers_.empty()) || scope_ == Scope::Files;
    if (!query_.empty() && filesAsked) {
        std::wstring showAllLabel = Tr(L"Search in File Explorer");
        if (moreFilesBeyondLoaded) {
            const std::wstring countStr = FormatCount(fileTotalMatches_);
            showAllLabel = TrFormat(L"Search in File Explorer (%s total)", countStr.c_str());
        }
        results_.push_back({Kind::ShowAll, std::move(showAllLabel), {}, {}, {}});
        rows_.push_back({false, {}, {}, int(results_.size()) - 1, 0, {}});
        // Only the user's folders were searched: where every drive's files are turned on.
        if (!searchOptions_.everything && fileSearch_ && fileSearch_->GetStatus().source == filesearch::Source::UserFolders) {
            results_.push_back({Kind::Enhance, Tr(L"Turn on enhanced search in Settings to search every drive"), {}, {}, {}});
            rows_.push_back({false, {}, {}, int(results_.size()) - 1, 0, {}});
        }
    }
    const float maxS = MaxScroll();
    scrollTarget_ = std::clamp(scrollTarget_, 0.f, maxS);
    scroll_ = std::clamp(scroll_, 0.f, maxS);
    SelectFirst(wasKey);
}

// The answer first, as the calculator's on macOS: what was typed worked out.
void Spotlight::AddAnswers()
{
    for (const quick::Answer& a : answers_) {
        if (rows_.empty())
            rows_.push_back({true, Tr(quick::Calculate(query_) ? L"Calculator" : L"Conversion"), {}, -1, 0, {}});
        results_.push_back({Kind::Answer, a.value, a.formula, {}, {}});
        rows_.push_back({false, {}, {}, int(results_.size()) - 1, 0, {}});
    }
}

// The top hit: the best app, else a setting or a file or folder named as typed (the index's best).
const Spotlight::Result* Spotlight::TopHit(const std::vector<const Result*>& apps, const std::vector<const Result*>& settings) const
{
    if (!apps.empty())
        return apps.front();
    if (!settings.empty() && StartsWith(settings.front()->title, query_))
        return settings.front();
    if (!answers_.empty())
        return nullptr; // no file was asked for
    const auto named = std::ranges::find_if(files_, [&](const Result& r) { return StartsWith(r.title, query_); });
    return named == files_.end() ? nullptr : &*named;
}

void Spotlight::SelectFirst(const std::wstring& wasKey)
{
    // The row that was picked stays picked; else the first result.
    for (int i = 0; i < int(rows_.size()) && !wasKey.empty() && sel_ < 0; ++i)
        if (RowKey(i) == wasKey)
            sel_ = i;
    for (int i = 0; i < int(rows_.size()) && sel_ < 0; ++i)
        if (!rows_[size_t(i)].header)
            sel_ = i;
}

// ---- Opening ----

void Spotlight::OpenRow(int row, bool reveal)
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header)
        return;
    const Result r = results_[size_t(rows_[size_t(row)].result)];
    previous_ = nullptr; // what opens takes the focus
    AllowSetForegroundWindow(ASFW_ANY);
    switch (r.kind) {
    case Kind::App:
    case Kind::Setting:
        if (const std::wstring where = LocationOf(r); reveal && !where.empty())
            QueueReveal(where);
        else if (!AppCatalog::Launch(r.app))
            Log(L"spotlight: could not open %s", r.app.name.c_str());
        break;
    case Kind::Folder:
    case Kind::File:
        if (fileSearch_)
            fileSearch_->NoteOpened(r.path); // what is opened often comes first next time
        if (reveal) {
            QueueReveal(r.path);
        } else {
            LaunchRequest req;
            req.target = r.path;
            req.verb = L"open";
            req.kind = r.kind == Kind::Folder ? LaunchTargetKind::Folder : LaunchTargetKind::Document;
            ShellLaunchAsync(std::move(req));
        }
        break;
    case Kind::Enhance:
        if (onEnhance)
            onEnhance();
        break;
    case Kind::Answer: CopyText(r.title); break;
    case Kind::ShowAll: {
        // File Explorer's search, for the same words.
        LaunchRequest req;
        req.target = ExplorerSearch(query_);
        req.verb = L"open";
        req.kind = LaunchTargetKind::Uri;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
        break;
    }
    }
    Close();
}

bool Spotlight::CopyText(const std::wstring& value)
{
    if (!OpenClipboard(surface_.Hwnd()))
        return false;
    bool copied = false;
    EmptyClipboard();
    const size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* p = GlobalLock(mem)) {
            memcpy(p, value.c_str(), bytes);
            GlobalUnlock(mem);
            copied = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
            if (!copied)
                GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
    return copied;
}

// ---- Scopes ----

void Spotlight::SetScope(Scope scope)
{
    scope_ = scope_ == scope ? Scope::All : scope;
    scroll_ = scrollTarget_ = 0;
    sel_ = hover_ = headerActionHover_ = -1;
    files_.clear();
    fileTotalMatches_ = 0;
    expandedSections_ = 0;
    fileQuery_ = 0;
    Search();
    KillTimer(surface_.Hwnd(), kQueryTimer);
    if ((fileSearch_ || everythingSearch_) && !query_.empty())
        SetTimer(surface_.Hwnd(), kQueryTimer, kQueryDelayMs, nullptr);
    surface_.Invalidate();
}

D2D1_RECT_F Spotlight::ScopeButton(int i) const
{
    const float cx = w_ - 20 - kScopeR - float(2 - i) * kScopeStep, cy = kFieldH / 2;
    return D2D1::RectF(cx - kScopeR, cy - kScopeR, cx + kScopeR, cy + kScopeR);
}

int Spotlight::ScopeAt(POINT pt) const
{
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F b = ScopeButton(i);
        if (x >= b.left - 3 && x < b.right + 3 && y >= b.top - 3 && y < b.bottom + 3)
            return i;
    }
    return -1;
}

bool Spotlight::OnClear(POINT pt) const
{
    if (!clearRect_)
        return false;
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    return x >= clearRect_->left - 4 && x < clearRect_->right + 4 && y >= clearRect_->top - 4 && y < clearRect_->bottom + 4;
}

// The three round buttons, macOS's: a plate under the pointer, the one chosen filled with the accent.
// ---- Layout ----

float Spotlight::ListTop() const { return kFieldH + kListPad; }

float Spotlight::FooterHeight() const { return rows_.empty() ? 0.f : kFooterH; }

float Spotlight::ListBottom() const { return std::max(ListTop(), shownH_ - FooterHeight() - kListPad); }

float Spotlight::PlateRight() const { return MaxScroll() > 1.f ? (w_ - 16.f) : (w_ - kRowInset); }

float Spotlight::ContentHeight() const
{
    float h = 0;
    for (const Row& r : rows_)
        h += r.header ? kHeaderH : kRowH;
    return h;
}

float Spotlight::ViewHeight() const
{
    if (rows_.empty())
        return 0.f;
    return std::min(maxListH_, std::max(0.f, TargetHeight() - kFieldH - 2 * kListPad - FooterHeight()));
}

float Spotlight::MaxScroll() const { return std::max(0.f, ContentHeight() - ViewHeight()); }

float Spotlight::TargetHeight() const
{
    if (rows_.empty())
        return kFieldH;
    return kFieldH + 2 * kListPad + std::min(ContentHeight(), maxListH_) + kFooterH;
}

bool Spotlight::ScrollbarThumbRect(float& trackTop, float& trackBottom, float& thumbTop, float& thumbH) const
{
    const float maxS = MaxScroll();
    if (maxS <= 1.f)
        return false;
    trackTop = ListTop() + kScrollTrackPad;
    trackBottom = ListBottom() - kScrollTrackPad;
    const float trackH = trackBottom - trackTop;
    if (trackH < kScrollMinThumb)
        return false;
    const float contentH = ContentHeight();
    const float viewH = std::max(1.f, ListBottom() - ListTop());
    thumbH = std::clamp(trackH * (viewH / std::max(contentH, viewH)), kScrollMinThumb, trackH);
    const float frac = std::clamp(scroll_ / maxS, 0.f, 1.f);
    thumbTop = trackTop + (trackH - thumbH) * frac;
    return true;
}

bool Spotlight::OnScrollbar(POINT pt) const
{
    if (MaxScroll() <= 1.f)
        return false;
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    return x >= w_ - kScrollHitW && x <= w_ && y >= ListTop() && y <= ListBottom();
}

void Spotlight::NoteScrollActivity(double durationMs)
{
    const double now = ClockMs();
    scrollActiveUntil_ = std::max(scrollActiveUntil_, now + durationMs);
    const UINT delay = UINT(std::max(100.0, scrollActiveUntil_ - now)) + 20u;
    SetTimer(surface_.Hwnd(), kScrollFadeTimer, delay, nullptr);
}

void Spotlight::DragScrollTo(float dipY)
{
    float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
    if (!ScrollbarThumbRect(trackTop, trackBottom, thumbTop, thumbH))
        return;
    const float travel = (trackBottom - trackTop) - thumbH;
    if (travel <= 0.5f)
        return;
    const float nextTop = std::clamp(dipY - scrollDragOffset_, trackTop, trackBottom - thumbH);
    scroll_ = scrollTarget_ = (nextTop - trackTop) / travel * MaxScroll();
    surface_.Invalidate();
}

int Spotlight::HeaderActionAt(POINT pt) const
{
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    if (y < ListTop() || y > ListBottom())
        return -1;
    for (size_t i = 0; i < rows_.size(); ++i) {
        const Row& row = rows_[i];
        if (!row.header || row.section == 0 || row.actionRect.right <= row.actionRect.left)
            continue;
        if (x >= row.actionRect.left && x < row.actionRect.right && y >= row.actionRect.top && y < row.actionRect.bottom)
            return int(i);
    }
    return -1;
}

void Spotlight::Publish()
{
    const D2D1_RECT_F glass = D2D1::RectF(0, 0, w_, shownH_);
    ShapeDip shape{glass, std::max(radius_, design::kRadiusXl)};
    surface_.SetShapes({shape}, std::abs(shownH_ - TargetHeight()) > 0.5f);
    surface_.SetRegion(glass);
}

std::wstring Spotlight::LocationOf(const Result& r)
{
    if (r.kind == Kind::File || r.kind == Kind::Folder)
        return r.path;
    if (r.kind != Kind::App)
        return {};
    // An app: its program, else its shortcut (a packaged app's id is no path). Asked while painting: no disk.
    for (const std::wstring& p : {r.app.target, r.app.id})
        if (p.size() > 2 && p[1] == L':' && p[2] == L'\\')
            return p;
    return {};
}

D2D1_RECT_F Spotlight::RevealButton(float rowTop) const
{
    const float mid = rowTop + kRowH / 2, right = PlateRight() - 6.f;
    return D2D1::RectF(right - 28, mid - 14, right, mid + 14);
}

bool Spotlight::OnReveal(POINT pt, int row) const
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header || LocationOf(results_[size_t(rows_[size_t(row)].result)]).empty())
        return false;
    float top = ListTop() - scroll_;
    for (int i = 0; i < row; ++i)
        top += rows_[size_t(i)].header ? kHeaderH : kRowH;
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    const D2D1_RECT_F b = RevealButton(top);
    return x >= b.left && x < b.right && y >= b.top && y < b.bottom;
}

int Spotlight::RowAt(POINT pt) const
{
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    if (x < 0 || x > PlateRight() || y < ListTop() || y > ListBottom())
        return -1;
    float top = ListTop() - scroll_;
    for (size_t i = 0; i < rows_.size(); ++i) {
        const float h = rows_[i].header ? kHeaderH : kRowH;
        if (y >= top && y < top + h)
            return rows_[i].header ? -1 : int(i);
        top += h;
    }
    return -1;
}

void Spotlight::Select(int row)
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header)
        return;
    sel_ = row;
    // Into view: the row (and its section's header above it, when that is the row before).
    float top = 0;
    for (int i = 0; i < row; ++i)
        top += rows_[size_t(i)].header ? kHeaderH : kRowH;
    const float view = ViewHeight();
    const float headerAbove = row > 0 && rows_[size_t(row - 1)].header ? kHeaderH : 0;
    const float prev = scrollTarget_;
    if (top - headerAbove < scrollTarget_)
        scrollTarget_ = top - headerAbove;
    else if (top + kRowH > scrollTarget_ + view)
        scrollTarget_ = top + kRowH - view;
    scrollTarget_ = std::clamp(scrollTarget_, 0.f, MaxScroll());
    if (std::abs(scrollTarget_ - prev) > 0.5f && MaxScroll() > 1.f)
        NoteScrollActivity();
    surface_.Invalidate();
}

void Spotlight::Move(int delta)
{
    if (delta == 0 || rows_.empty())
        return;
    const int step = delta > 0 ? 1 : -1;
    int remaining = std::abs(delta);
    int target = -1;
    for (int i = sel_ + step; i >= 0 && i < int(rows_.size()); i += step) {
        if (!rows_[size_t(i)].header) {
            target = i;
            if (--remaining == 0)
                break;
        }
    }
    if (target >= 0)
        Select(target);
}

// ---- File icons ----

void Spotlight::WantIcon(const std::wstring& path)
{
    const int px = std::max(16, iconPx_);
    if (const auto it = fileIcons_.find(path); it != fileIcons_.end() && it->second.px == px)
        return;
    if (fileIcons_.size() >= 400) { // a long session's: start again (evict before sentinel insert)
        for (const auto& [oldPath, entry] : fileIcons_)
            surface_.ForgetImage(L"spf|" + oldPath + L"|" + std::to_wstring(entry.px));
        fileIcons_.clear();
    }
    fileIcons_[path] = {{}, px}; // asked once
    {
        std::lock_guard g(iconMu_);
        iconJobs_.push_back({path, px});
    }
    iconCv_.notify_one();
}

void Spotlight::QueueReveal(std::wstring path)
{
    if (path.empty())
        return;
    {
        std::lock_guard g(iconMu_);
        if (iconStop_)
            return;
        revealJobs_.push_back(std::move(path));
    }
    iconCv_.notify_one();
}

void Spotlight::OnIconsReady()
{
    std::deque<IconRead> ready;
    {
        std::lock_guard g(iconMu_);
        ready.swap(iconResults_);
    }
    bool updated = false;
    for (IconRead& read : ready) {
        if (read.image.Empty())
            continue;
        if (const auto it = fileIcons_.find(read.path); it != fileIcons_.end() && it->second.px == read.px) {
            it->second.image = std::move(read.image);
            updated = true;
        }
    }
    if (updated)
        surface_.Invalidate();
}

void Spotlight::IconWorker(HWND ui)
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        std::wstring revealPath;
        IconJob job;
        bool hasReveal = false;
        {
            std::unique_lock lock(iconMu_);
            iconCv_.wait(lock, [this] { return iconStop_ || !revealJobs_.empty() || !iconJobs_.empty(); });
            if (iconStop_)
                break;
            if (!revealJobs_.empty()) {
                revealPath = std::move(revealJobs_.front());
                revealJobs_.pop_front();
                hasReveal = true;
            } else {
                job = std::move(iconJobs_.front());
                iconJobs_.pop_front();
            }
        }
        if (hasReveal) {
            Reveal(revealPath);
            continue;
        }
        IconRead read{std::move(job.path), job.px, {}};
        LoadShellImage(read.path, std::max(16, read.px), read.image);
        bool postWake = false;
        {
            std::lock_guard lock(iconMu_);
            if (iconStop_)
                break;
            postWake = iconResults_.empty();
            iconResults_.push_back(std::move(read));
        }
        if (postWake)
            PostMessageW(ui, kIconMsg, 0, 0);
    }
    if (SUCCEEDED(com))
        CoUninitialize();
}

} // namespace atrium
