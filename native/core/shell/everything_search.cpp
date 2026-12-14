#include "shell/everything_search.h"

#include "win32_path.h"

#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace atrium::everything {

namespace {

constexpr wchar_t kEverythingExe[] = L"Everything.exe";
constexpr wchar_t kEsExe[] = L"es.exe";

std::wstring Trim(std::wstring text)
{
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos)
        return {};
    const size_t last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
}

std::wstring Quote(const std::wstring& text)
{
    std::wstring out = L"\"";
    for (wchar_t ch : text) {
        if (ch == L'"')
            out += L'\\';
        out += ch;
    }
    out += L'"';
    return out;
}

std::wstring DirectoryOf(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash);
}

std::wstring EnvironmentPath(const wchar_t* name)
{
    const DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
    if (len == 0 || len > 32768)
        return {};
    std::wstring value(len, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), len);
    if (written == 0 || written >= len)
        return {};
    value.resize(written);
    return value;
}

std::wstring FindOnPath()
{
    wchar_t found[MAX_PATH * 4]{};
    const DWORD len = SearchPathW(nullptr, kEsExe, nullptr, DWORD(std::size(found)), found, nullptr);
    return len > 0 && len < std::size(found) ? std::wstring(found, len) : std::wstring{};
}

std::wstring FindFromRunningEverything()
{
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return {};
    PROCESSENTRY32W entry{sizeof(entry)};
    std::wstring installDir;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, kEverythingExe) != 0)
                continue;
            const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
            if (!process)
                continue;
            wchar_t path[MAX_PATH * 4]{};
            DWORD size = DWORD(std::size(path));
            if (QueryFullProcessImageNameW(process, 0, path, &size))
                installDir = DirectoryOf(path);
            CloseHandle(process);
            if (!installDir.empty())
                break;
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    if (installDir.empty())
        return {};
    const std::wstring parent = DirectoryOf(installDir);
    const std::wstring candidates[] = {
        installDir + L"\\" + kEsExe,
        installDir + L"\\ES\\" + kEsExe,
        installDir + L"\\es\\" + kEsExe,
        parent + L"\\" + kEsExe,
        parent + L"\\ES\\" + kEsExe,
        parent + L"\\es\\" + kEsExe,
    };
    for (const std::wstring& candidate : candidates) {
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            return candidate;
    }
    return {};
}

std::wstring FindFromEverythingInstall()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\Everything.exe", 0,
                      KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        wchar_t value[MAX_PATH * 4]{};
        DWORD size = sizeof(value);
        DWORD type = 0;
        const LSTATUS status = RegQueryValueExW(key, nullptr, nullptr, &type, reinterpret_cast<BYTE*>(value), &size);
        RegCloseKey(key);
        if (status == ERROR_SUCCESS && type == REG_SZ) {
            const std::wstring dir = DirectoryOf(value);
            const std::wstring parent = DirectoryOf(dir);
            const std::wstring candidates[] = {dir + L"\\" + kEsExe, dir + L"\\ES\\" + kEsExe, dir + L"\\es\\" + kEsExe,
                                               parent + L"\\" + kEsExe, parent + L"\\ES\\" + kEsExe, parent + L"\\es\\" + kEsExe};
            for (const std::wstring& es : candidates) {
                if (GetFileAttributesW(es.c_str()) != INVALID_FILE_ATTRIBUTES)
                    return es;
            }
        }
    }
    const std::wstring programFiles = EnvironmentPath(L"ProgramFiles");
    const std::wstring programFilesX86 = EnvironmentPath(L"ProgramFiles(x86)");
    const std::wstring localAppData = EnvironmentPath(L"LOCALAPPDATA");
    const std::wstring candidates[] = {
        programFiles + L"\\Everything\\" + kEsExe,
        programFilesX86 + L"\\Everything\\" + kEsExe,
        localAppData + L"\\Everything\\" + kEsExe,
        programFiles + L"\\Everything\\ES\\" + kEsExe,
        programFilesX86 + L"\\Everything\\ES\\" + kEsExe,
    };
    for (const std::wstring& candidate : candidates) {
        if (!candidate.empty() && GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            return candidate;
    }
    return FindFromRunningEverything();
}

std::wstring Discover(const std::wstring& configured)
{
    if (!configured.empty() && GetFileAttributesW(configured.c_str()) != INVALID_FILE_ATTRIBUTES)
        return configured;
    const std::wstring onPath = FindOnPath();
    if (!onPath.empty())
        return onPath;
    return FindFromEverythingInstall();
}

std::wstring Decode(const std::vector<char>& bytes)
{
    if (bytes.empty())
        return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), nullptr, 0);
    if (count > 0) {
        std::wstring out(size_t(count), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), out.data(), count);
        return out;
    }
    const int ansi = MultiByteToWideChar(CP_ACP, 0, bytes.data(), int(bytes.size()), nullptr, 0);
    if (ansi <= 0)
        return {};
    std::wstring out(size_t(ansi), L'\0');
    MultiByteToWideChar(CP_ACP, 0, bytes.data(), int(bytes.size()), out.data(), ansi);
    return out;
}

} // namespace

struct Search::Impl {
    struct Request {
        uint32_t id = 0;
        std::wstring text;
        size_t maxResults = 0;
    };

    HWND notify = nullptr;
    UINT message = 0;
    Options options;
    std::wstring executable;

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Request> pending;
    std::map<uint32_t, std::vector<filesearch::Result>> ready;
    bool stop = false;
    uint32_t nextId = 1;
    std::thread worker;

    explicit Impl(HWND wnd, UINT msg, Options opts)
        : notify(wnd), message(msg), options(std::move(opts)), executable(Discover(options.executablePath))
    {
        worker = std::thread([this] { Run(); });
    }

    ~Impl()
    {
        {
            std::lock_guard lock(mutex);
            stop = true;
        }
        wake.notify_all();
        if (worker.joinable())
            worker.join();
    }

    std::vector<filesearch::Result> QueryEverything(const std::wstring& text, size_t maxResults) const
    {
        std::vector<filesearch::Result> results;
        if (executable.empty() || text.empty())
            return results;

        // es.exe's pipe encoding follows the console code page; its export writer does not. Use an
        // explicit UTF-8 BOM file so names in every language survive the hand-off.
        PWSTR known = nullptr;
        std::wstring directory;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &known)) && known) {
            directory = known;
            CoTaskMemFree(known);
            directory += L"\\Atrium\\cache";
            CreateDirectoryW((directory.substr(0, directory.size() - 6)).c_str(), nullptr);
            CreateDirectoryW(directory.c_str(), nullptr);
        }
        if (directory.empty()) {
            wchar_t fallback[MAX_PATH * 2]{};
            if (GetTempPathW(DWORD(std::size(fallback)), fallback) == 0)
                return results;
            directory = fallback;
            while (!directory.empty() && (directory.back() == L'\\' || directory.back() == L'/'))
                directory.pop_back();
        }
        const std::wstring outputPath = directory + L"\\everything-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                        std::to_wstring(GetTickCount64()) + L".txt";

        std::wstring command = Quote(executable) + L" -n " + std::to_wstring(std::max<size_t>(1, maxResults)) +
                               L" -export-txt " + Quote(outputPath) + L" -utf8-bom " + Quote(text);
        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');
        STARTUPINFOW startup{sizeof(startup)};
        startup.dwFlags = STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION process{};
        const BOOL started = CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &startup, &process);
        if (!started)
            return results;
        const DWORD wait = WaitForSingleObject(process.hProcess, options.timeoutMs);
        if (wait == WAIT_TIMEOUT)
            TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 1000);
        DWORD exitCode = 1;
        GetExitCodeProcess(process.hProcess, &exitCode);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        if (wait == WAIT_TIMEOUT || exitCode != 0) {
            DeleteFileW(outputPath.c_str());
            return results;
        }

        std::vector<char> bytes;
        {
            const HANDLE file = CreateFileW(outputPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER size{};
                if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= 8 * 1024 * 1024) {
                    bytes.resize(size_t(size.QuadPart));
                    DWORD read = 0;
                    if (!ReadFile(file, bytes.data(), DWORD(bytes.size()), &read, nullptr))
                        bytes.clear();
                    else
                        bytes.resize(read);
                }
                CloseHandle(file);
        }
        }
        DeleteFileW(outputPath.c_str());
        if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
            static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF)
            bytes.erase(bytes.begin(), bytes.begin() + 3);

        std::wstring output = Decode(bytes);
        size_t start = 0;
        while (start < output.size() && results.size() < maxResults) {
            const size_t end = output.find(L'\n', start);
            std::wstring line = Trim(output.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start));
            start = end == std::wstring::npos ? output.size() : end + 1;
            if (line.empty())
                continue;
            filesearch::Result result;
            result.path = line;
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (GetFileAttributesExW(line.c_str(), GetFileExInfoStandard, &data)) {
                result.folder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                result.size = (uint64_t(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
                result.modified = data.ftLastWriteTime;
            }
            results.push_back(std::move(result));
        }
        return results;
    }

    void Run()
    {
        for (;;) {
            Request request;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return stop || !pending.empty(); });
                if (stop)
                    return;
                request = std::move(pending.front());
                pending.pop_front();
            }
            std::vector<filesearch::Result> results = QueryEverything(request.text, request.maxResults);
            {
                std::lock_guard lock(mutex);
                ready[request.id] = std::move(results);
            }
            if (notify)
                PostMessageW(notify, message, WPARAM(request.id), 0);
        }
    }
};

Search::Search(HWND notify, UINT message, Options options) : impl_(std::make_unique<Impl>(notify, message, std::move(options))) {}

Search::~Search() = default;

bool Search::Available() const { return !impl_->executable.empty(); }

uint32_t Search::Query(const std::wstring& text, size_t maxResults)
{
    std::lock_guard lock(impl_->mutex);
    const uint32_t id = impl_->nextId++;
    impl_->pending.push_back({id, text, maxResults});
    impl_->wake.notify_one();
    return id;
}

bool Search::Take(uint32_t requestId, std::vector<filesearch::Result>& out, uint64_t* totalMatchesOut)
{
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->ready.find(requestId);
    if (it == impl_->ready.end())
        return false;
    out = std::move(it->second);
    impl_->ready.erase(it);
    if (totalMatchesOut)
        *totalMatchesOut = out.size();
    return true;
}

} // namespace atrium::everything
