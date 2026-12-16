// Atrium's Start menu -> the Windows 11 Start menu: start2.bin codec, the
// trailing "Atrium part" of pinnedList, its reconciliation and rollback.
#include "shell/start_windows_sync.h"

#include "log.h"
#include "settings.h"

#include <bcrypt.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <propkey.h>
#include <propsys.h>
#include <winrt/base.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <set>
#include <string_view>

namespace atrium {

namespace {

// ---------------------------------------------------------------------------
// Small text helpers

std::wstring Widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

std::string Narrow(const std::wstring& s)
{
    if (s.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool IsWindows11()
{
    static const bool kEleven = [] {
        OSVERSIONINFOW v{sizeof(v)};
        auto get = reinterpret_cast<LONG(WINAPI*)(OSVERSIONINFOW*)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
        return get && get(&v) == 0 && v.dwBuildNumber >= 22000;
    }();
    return kEleven;
}

bool EndsWithNoCase(const std::wstring& s, std::wstring_view tail)
{
    if (s.size() < tail.size())
        return false;
    for (size_t i = 0; i < tail.size(); ++i)
        if (towlower(s[s.size() - tail.size() + i]) != towlower(tail[i]))
            return false;
    return true;
}

bool IsPathLike(const std::wstring& id) { return id.size() > 2 && id[1] == L':' && (id[2] == L'\\' || id[2] == L'/'); }

// Waits briefly between retries on a local event (never signaled; the wait times out).
void WaitBriefly(DWORD ms)
{
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event) {
        WaitForSingleObject(event, ms);
        CloseHandle(event);
    }
}

std::wstring QuoteJson(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size() + 2);
    out += L'"';
    for (const wchar_t ch : s) {
        switch (ch) {
        case L'"': out += L"\\\""; break;
        case L'\\': out += L"\\\\"; break;
        case L'\b': out += L"\\b"; break;
        case L'\f': out += L"\\f"; break;
        case L'\n': out += L"\\n"; break;
        case L'\r': out += L"\\r"; break;
        case L'\t': out += L"\\t"; break;
        default:
            if (ch < 0x20) {
                wchar_t buf[8];
                swprintf_s(buf, L"\\u%04x", unsigned(ch));
                out += buf;
            } else {
                out += ch;
            }
            break;
        }
    }
    out += L'"';
    return out;
}

// ---------------------------------------------------------------------------
// MT19937 (the start2.bin key schedule and padding)

struct Mt19937 {
    uint32_t mt[624]{};
    int index = 624;

    explicit Mt19937(uint32_t seed)
    {
        mt[0] = seed;
        for (int i = 1; i < 624; ++i)
            mt[i] = 1812433253u * (mt[i - 1] ^ (mt[i - 1] >> 30)) + uint32_t(i);
    }

    void Twist()
    {
        for (int i = 0; i < 624; ++i) {
            const uint32_t y = (mt[i] & 0x80000000u) | (mt[(i + 1) % 624] & 0x7FFFFFFFu);
            mt[i] = mt[(i + 397) % 624] ^ (y >> 1) ^ ((y & 1u) ? 0x9908B0DFu : 0u);
        }
        index = 0;
    }

    uint32_t Next()
    {
        if (index >= 624)
            Twist();
        uint32_t y = mt[index++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9D2C5680u;
        y ^= (y << 15) & 0xEFC60000u;
        y ^= y >> 18;
        return y;
    }

    void Discard(uint32_t n)
    {
        for (uint32_t i = 0; i < n; ++i)
            Next();
    }
};

uint32_t UniformUint(Mt19937& mt, uint32_t rangeSize)
{
    if (rangeSize == 0)
        return 0;
    if (rangeSize == 0xFFFFFFFFu)
        return mt.Next();
    const uint32_t bound = rangeSize + 1;
    for (;;) {
        const uint32_t v = mt.Next();
        if ((0xFFFFFFFFu / bound) > (v / bound) || (0xFFFFFFFFu % bound) == rangeSize)
            return v % bound;
    }
}

std::vector<uint8_t> AlnumKey(uint32_t seed, size_t length)
{
    Mt19937 mt(seed);
    uint32_t v = 0;
    for (;;) {
        v = mt.Next();
        if ((v / 0x3E9u) <= 0x417873u)
            break;
    }
    mt.Discard(v % 0x3E9u);
    std::vector<uint8_t> out;
    out.reserve(length);
    for (size_t i = 0; i < length; ++i) {
        for (;;) {
            v = mt.Next();
            if ((v / 0x60u) <= 0x2AAAAA9u)
                break;
        }
        out.push_back(uint8_t((v % 0x60u) + 0x20u));
    }
    return out;
}

void Start2Keys(uint32_t seed, std::vector<uint8_t>& key, std::vector<uint8_t>& iv)
{
    Mt19937 mt(seed);
    const uint32_t keySeed = mt.Next();
    const uint32_t keyLen = 0x40u + UniformUint(mt, 0x80u - 0x40u);
    const uint32_t ivSeed = mt.Next();
    const std::vector<uint8_t> material = AlnumKey(keySeed, keyLen);
    key.assign(material.begin(), material.begin() + 32);
    iv = AlnumKey(ivSeed, 16);
}

bool AesCbc(bool encrypt, const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv, const std::vector<uint8_t>& input, std::vector<uint8_t>& output)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0)
        return false;
    struct AlgGuard {
        BCRYPT_ALG_HANDLE h;
        explicit AlgGuard(BCRYPT_ALG_HANDLE handle) : h(handle) {}
        AlgGuard(const AlgGuard&) = delete;
        AlgGuard& operator=(const AlgGuard&) = delete;
        ~AlgGuard()
        {
            if (h)
                BCryptCloseAlgorithmProvider(h, 0);
        }
    } algGuard{alg};
    if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)), sizeof(BCRYPT_CHAIN_MODE_CBC), 0) <
        0)
        return false;
    BCRYPT_KEY_HANDLE keyHandle = nullptr;
    if (BCryptGenerateSymmetricKey(alg, &keyHandle, nullptr, 0, const_cast<PUCHAR>(key.data()), DWORD(key.size()), 0) < 0)
        return false;
    struct KeyGuard {
        BCRYPT_KEY_HANDLE h;
        explicit KeyGuard(BCRYPT_KEY_HANDLE handle) : h(handle) {}
        KeyGuard(const KeyGuard&) = delete;
        KeyGuard& operator=(const KeyGuard&) = delete;
        ~KeyGuard()
        {
            if (h)
                BCryptDestroyKey(h);
        }
    } keyGuard{keyHandle};
    std::vector<uint8_t> ivCopy = iv;
    ULONG written = 0;
    if (encrypt) {
        output.assign(input.size() + 16, 0);
        const NTSTATUS st = BCryptEncrypt(keyHandle, const_cast<PUCHAR>(input.data()), ULONG(input.size()), nullptr, ivCopy.data(), ULONG(ivCopy.size()),
                                          output.data(), ULONG(output.size()), &written, BCRYPT_BLOCK_PADDING);
        if (st < 0)
            return false;
        output.resize(written);
        return true;
    }
    output.assign(input.size() + 16, 0);
    const NTSTATUS st = BCryptDecrypt(keyHandle, const_cast<PUCHAR>(input.data()), ULONG(input.size()), nullptr, ivCopy.data(), ULONG(ivCopy.size()),
                                      output.data(), ULONG(output.size()), &written, BCRYPT_BLOCK_PADDING);
    if (st < 0)
        return false;
    output.resize(written);
    return true;
}

constexpr uint8_t kStart2Magic[16] = {0xe2, 0x7a, 0xe1, 0x4b, 0x01, 0xfc, 0x4d, 0x1b, 0x9c, 0x00, 0x81, 0x0b, 0xde, 0x6e, 0x51, 0x85};
constexpr uint8_t kStart2Header[16] = {0x4e, 0x5a, 0x5f, 0x47, 0x00, 0x5b, 0xb1, 0x49, 0x8a, 0x5c, 0x92, 0xaf, 0x90, 0x84, 0xf9, 0x5e};
constexpr uint32_t kProvKeyDw0 = 0x3B21D91Eu;
constexpr uint32_t kProvKeyDw1 = 0x4D9700AFu;
constexpr uint32_t kPadSeedConst = ((kProvKeyDw1 & 0xFFFFu) << 16) | (kProvKeyDw1 >> 16);

uint32_t ReadU32(const std::vector<unsigned char>& d, size_t off)
{
    return uint32_t(d[off]) | (uint32_t(d[off + 1]) << 8) | (uint32_t(d[off + 2]) << 16) | (uint32_t(d[off + 3]) << 24);
}

void AppendU32(std::vector<unsigned char>& d, uint32_t v)
{
    d.push_back(uint8_t(v & 0xFF));
    d.push_back(uint8_t((v >> 8) & 0xFF));
    d.push_back(uint8_t((v >> 16) & 0xFF));
    d.push_back(uint8_t((v >> 24) & 0xFF));
}

// ---------------------------------------------------------------------------
// Minimal JSON reader (for entries, the sync state and backup metadata)

struct JValue {
    enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
    bool boolean = false;
    std::wstring text; // a string's value or a number's raw text
    std::vector<JValue> array;
    std::vector<std::pair<std::wstring, JValue>> object;

    const JValue* Get(std::wstring_view key) const
    {
        for (const auto& [k, v] : object)
            if (k == key)
                return &v;
        return nullptr;
    }
};

void SkipWs(const std::wstring& s, size_t& i)
{
    while (i < s.size() && (s[i] == L' ' || s[i] == L'\t' || s[i] == L'\r' || s[i] == L'\n'))
        ++i;
}

bool ReadJsonString(const std::wstring& s, size_t& i, std::wstring& out)
{
    out.clear();
    if (i >= s.size() || s[i] != L'"')
        return false;
    ++i;
    while (i < s.size()) {
        const wchar_t ch = s[i++];
        if (ch == L'"')
            return true;
        if (ch != L'\\') {
            out += ch;
            continue;
        }
        if (i >= s.size())
            return false;
        const wchar_t e = s[i++];
        switch (e) {
        case L'"': out += L'"'; break;
        case L'\\': out += L'\\'; break;
        case L'/': out += L'/'; break;
        case L'b': out += L'\b'; break;
        case L'f': out += L'\f'; break;
        case L'n': out += L'\n'; break;
        case L'r': out += L'\r'; break;
        case L't': out += L'\t'; break;
        case L'u': {
            if (i + 4 > s.size())
                return false;
            uint32_t cp = 0;
            for (int k = 0; k < 4; ++k) {
                const wchar_t h = s[i + k];
                uint32_t d = 0;
                if (h >= L'0' && h <= L'9')
                    d = uint32_t(h - L'0');
                else if (h >= L'a' && h <= L'f')
                    d = uint32_t(h - L'a' + 10);
                else if (h >= L'A' && h <= L'F')
                    d = uint32_t(h - L'A' + 10);
                else
                    return false;
                cp = cp * 16 + d;
            }
            i += 4;
            out += wchar_t(cp);
            break;
        }
        default: return false;
        }
    }
    return false;
}

bool ParseJValue(const std::wstring& s, size_t& i, JValue& out, int depth);

bool ParseJArray(const std::wstring& s, size_t& i, std::vector<JValue>& out, int depth)
{
    if (depth > 64 || i >= s.size() || s[i] != L'[')
        return false;
    ++i;
    SkipWs(s, i);
    if (i < s.size() && s[i] == L']') {
        ++i;
        return true;
    }
    for (;;) {
        JValue v;
        if (!ParseJValue(s, i, v, depth + 1))
            return false;
        out.push_back(std::move(v));
        SkipWs(s, i);
        if (i >= s.size())
            return false;
        if (s[i] == L',') {
            ++i;
            continue;
        }
        if (s[i] == L']') {
            ++i;
            return true;
        }
        return false;
    }
}

bool ParseJObject(const std::wstring& s, size_t& i, std::vector<std::pair<std::wstring, JValue>>& out, int depth)
{
    if (depth > 64 || i >= s.size() || s[i] != L'{')
        return false;
    ++i;
    SkipWs(s, i);
    if (i < s.size() && s[i] == L'}') {
        ++i;
        return true;
    }
    for (;;) {
        SkipWs(s, i);
        std::wstring key;
        if (!ReadJsonString(s, i, key))
            return false;
        SkipWs(s, i);
        if (i >= s.size() || s[i] != L':')
            return false;
        ++i;
        JValue v;
        if (!ParseJValue(s, i, v, depth + 1))
            return false;
        out.emplace_back(std::move(key), std::move(v));
        SkipWs(s, i);
        if (i >= s.size())
            return false;
        if (s[i] == L',') {
            ++i;
            continue;
        }
        if (s[i] == L'}') {
            ++i;
            return true;
        }
        return false;
    }
}

bool ParseJValue(const std::wstring& s, size_t& i, JValue& out, int depth)
{
    SkipWs(s, i);
    if (i >= s.size())
        return false;
    const wchar_t ch = s[i];
    if (ch == L'"') {
        out.type = JValue::Type::String;
        return ReadJsonString(s, i, out.text);
    }
    if (ch == L'{') {
        out.type = JValue::Type::Object;
        return ParseJObject(s, i, out.object, depth + 1);
    }
    if (ch == L'[') {
        out.type = JValue::Type::Array;
        return ParseJArray(s, i, out.array, depth + 1);
    }
    if (s.compare(i, 4, L"true") == 0) {
        out.type = JValue::Type::Bool;
        out.boolean = true;
        i += 4;
        return true;
    }
    if (s.compare(i, 5, L"false") == 0) {
        out.type = JValue::Type::Bool;
        out.boolean = false;
        i += 5;
        return true;
    }
    if (s.compare(i, 4, L"null") == 0) {
        out.type = JValue::Type::Null;
        i += 4;
        return true;
    }
    const size_t start = i;
    while (i < s.size() && s[i] != L',' && s[i] != L']' && s[i] != L'}' && s[i] != L' ' && s[i] != L'\t' && s[i] != L'\r' && s[i] != L'\n')
        ++i;
    if (i == start)
        return false;
    out.type = JValue::Type::Number;
    out.text = s.substr(start, i - start);
    return true;
}

bool ParseJ(const std::wstring& s, JValue& out)
{
    size_t i = 0;
    if (!ParseJValue(s, i, out, 0))
        return false;
    SkipWs(s, i);
    return i == s.size();
}

// Skips one JSON value starting at i (which must be at a non-whitespace character).
bool SkipJsonValue(const std::wstring& s, size_t& i)
{
    SkipWs(s, i);
    if (i >= s.size())
        return false;
    const wchar_t ch = s[i];
    if (ch == L'"') {
        std::wstring tmp;
        return ReadJsonString(s, i, tmp);
    }
    if (ch == L'{' || ch == L'[') {
        int depth = 0;
        while (i < s.size()) {
            const wchar_t c = s[i];
            if (c == L'"') {
                std::wstring tmp;
                if (!ReadJsonString(s, i, tmp))
                    return false;
                continue;
            }
            if (c == L'{' || c == L'[') {
                ++depth;
            } else if (c == L'}' || c == L']') {
                --depth;
                ++i;
                if (depth == 0)
                    return true;
                continue;
            }
            ++i;
        }
        return false;
    }
    const size_t start = i;
    while (i < s.size() && s[i] != L',' && s[i] != L']' && s[i] != L'}' && s[i] != L' ' && s[i] != L'\t' && s[i] != L'\r' && s[i] != L'\n')
        ++i;
    return i > start;
}

struct Span {
    size_t begin = 0, end = 0;
};

// Top-level members of a JSON object at s[0..n): key -> value span.
bool TopLevelMembers(const std::wstring& s, std::vector<std::pair<std::wstring, Span>>& out)
{
    out.clear();
    size_t i = 0;
    SkipWs(s, i);
    if (i >= s.size() || s[i] != L'{')
        return false;
    ++i;
    for (;;) {
        SkipWs(s, i);
        if (i >= s.size())
            return false;
        if (s[i] == L'}') {
            ++i;
            SkipWs(s, i);
            return i == s.size();
        }
        std::wstring key;
        if (!ReadJsonString(s, i, key))
            return false;
        SkipWs(s, i);
        if (i >= s.size() || s[i] != L':')
            return false;
        ++i;
        SkipWs(s, i);
        const size_t begin = i;
        if (!SkipJsonValue(s, i))
            return false;
        out.emplace_back(std::move(key), Span{begin, i});
        SkipWs(s, i);
        if (i >= s.size())
            return false;
        if (s[i] == L',') {
            ++i;
            continue;
        }
        if (s[i] == L'}')
            continue; // the top of the loop consumes the closing brace
        return false;
    }
}

bool ArrayElements(const std::wstring& s, const Span& span, std::vector<std::wstring>& out)
{
    out.clear();
    if (span.end <= span.begin + 1 || s[span.begin] != L'[' || s[span.end - 1] != L']')
        return false;
    size_t i = span.begin + 1;
    for (;;) {
        SkipWs(s, i);
        if (i >= span.end - (s[span.end - 1] == L']' ? 1 : 0))
            break;
        if (s[i] == L']')
            break;
        const size_t begin = i;
        if (!SkipJsonValue(s, i))
            return false;
        if (i > span.end)
            return false;
        out.push_back(s.substr(begin, i - begin));
        SkipWs(s, i);
        if (i < s.size() && s[i] == L',') {
            ++i;
            continue;
        }
        break;
    }
    return true;
}

std::wstring Join(const std::vector<std::wstring>& parts, const wchar_t* sep)
{
    std::wstring out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i)
            out += sep;
        out += parts[i];
    }
    return out;
}

// ---------------------------------------------------------------------------
// Files and the Start host process

bool FileExists(const std::wstring& path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool ReadFileBytes(const std::wstring& path, std::vector<unsigned char>& out)
{
    out.clear();
    HANDLE f =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(f, &size) || size.QuadPart < 0 || size.QuadPart > (64LL << 20)) {
        CloseHandle(f);
        return false;
    }
    out.resize(size_t(size.QuadPart));
    size_t done = 0;
    while (done < out.size()) {
        DWORD got = 0;
        if (!ReadFile(f, out.data() + done, DWORD(std::min<size_t>(out.size() - done, 1u << 20)), &got, nullptr) || got == 0) {
            CloseHandle(f);
            out.clear();
            return false;
        }
        done += got;
    }
    CloseHandle(f);
    return true;
}

bool WriteFileBytes(const std::wstring& path, const std::vector<unsigned char>& data)
{
    const std::wstring tmp = path + L".atrium-tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    size_t done = 0;
    bool ok = true;
    while (done < data.size()) {
        DWORD wrote = 0;
        if (!WriteFile(f, data.data() + done, DWORD(std::min<size_t>(data.size() - done, 1u << 20)), &wrote, nullptr) || wrote == 0) {
            ok = false;
            break;
        }
        done += wrote;
    }
    if (ok)
        FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool StartHostRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"StartMenuExperienceHost.exe") == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// The Start host rewrites start2.bin from memory when it exits, so it is ended
// before the layout file is read or written. Windows starts it again on demand.
bool StopStartMenuHost()
{
    for (int round = 0; round < 4; ++round) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return false;
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        bool any = false;
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, L"StartMenuExperienceHost.exe") != 0)
                    continue;
                HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                if (h) {
                    any = true;
                    TerminateProcess(h, 1);
                    WaitForSingleObject(h, 3000);
                    CloseHandle(h);
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
        if (!any && !StartHostRunning())
            return true;
        WaitBriefly(120);
    }
    return !StartHostRunning();
}

// ---------------------------------------------------------------------------
// Paths

std::wstring DataFile(const wchar_t* name) { return DataDirectory() + L"\\" + name; }

// ---------------------------------------------------------------------------
// Atrium layout -> Windows pin ids / block entries

std::wstring ShellString(IShellItem2* item, const PROPERTYKEY& key)
{
    PWSTR value = nullptr;
    std::wstring out;
    if (SUCCEEDED(item->GetString(key, &value)) && value)
        out = value;
    CoTaskMemFree(value);
    return out;
}

// The Windows pin id for an Atrium tile id: "P~<AUMID>" for a packaged app,
// "W~<AUMID, exe path, AppsFolder id or directory>" otherwise. Empty: the tile
// cannot be represented in the Windows start menu (skip it).
std::wstring PinIdForTile(const StartTile& tile, const std::map<std::wstring, const CatalogApp*>& catalog)
{
    const std::wstring& id = tile.id;
    if (id.empty())
        return {};
    if (id.starts_with(L"shell:"))
        return {};
    std::wstring value = id;
    if (IsPathLike(id) && EndsWithNoCase(id, L".lnk")) {
        value.clear();
        winrt::com_ptr<IShellItem2> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(id.c_str(), nullptr, IID_PPV_ARGS(item.put())))) {
            value = ShellString(item.get(), PKEY_AppUserModel_ID);
            if (value.empty())
                value = ShellString(item.get(), PKEY_Link_TargetParsingPath);
        }
        if (value.empty()) {
            if (auto it = catalog.find(id); it != catalog.end()) {
                value = !it->second->aumid.empty() ? it->second->aumid : it->second->target;
            }
        }
        if (value.empty() || GetFileAttributesW(id.c_str()) == INVALID_FILE_ATTRIBUTES)
            return {};
    } else if (IsPathLike(id)) {
        if (GetFileAttributesW(id.c_str()) == INVALID_FILE_ATTRIBUTES)
            return {};
    } else if (id.find(L"::") != std::wstring::npos) {
        // Known-folder paths ("::{GUID}\...") are valid pin ids; other shell
        // namespaces (shell:...) were handled above.
    }
    return (!IsPathLike(value) && value.find(L'!') != std::wstring::npos ? L"P~" : L"W~") + value;
}

std::wstring NewFolderGuid()
{
    GUID g{};
    if (CoCreateGuid(&g) != S_OK)
        return L"{" + std::to_wstring(GetTickCount64()) + L"}";
    wchar_t buf[40]{};
    StringFromGUID2(g, buf, int(std::size(buf)));
    std::wstring s = buf;
    for (wchar_t& ch : s)
        ch = wchar_t(towlower(ch));
    return s;
}

} // namespace

// ---------------------------------------------------------------------------
// start2.bin codec

bool DecodeStart2Bin(const std::vector<unsigned char>& data, std::string& jsonUtf8)
{
    if (data.size() < 0x2C + 0x200)
        return false;
    if (memcmp(data.data(), kStart2Magic, 16) != 0 || memcmp(data.data() + 0x10, kStart2Header, 16) != 0)
        return false;
    const uint32_t ftLow = ReadU32(data, 0x20);
    const uint32_t ftHigh = ReadU32(data, 0x24);
    const uint32_t total = ReadU32(data, 0x28);
    if (total < 0x200)
        return false;
    const uint32_t cipherLen = total - 0x200;
    if (cipherLen % 16 != 0 || size_t(0x2C) + total != data.size())
        return false;
    Mt19937 padMt(kPadSeedConst ^ ftLow);
    const uint32_t prePad = padMt.Next() & 0x1FFu;
    const size_t off = 0x2C + prePad;
    if (off + cipherLen > data.size())
        return false;
    std::vector<uint8_t> key, iv;
    Start2Keys(ftHigh ^ ftLow ^ kProvKeyDw0, key, iv);
    std::vector<uint8_t> cipher(data.begin() + ptrdiff_t(off), data.begin() + ptrdiff_t(off + cipherLen));
    std::vector<uint8_t> plain;
    if (!AesCbc(false, key, iv, cipher, plain))
        return false;
    jsonUtf8.assign(plain.begin(), plain.end());
    return true;
}

bool EncodeStart2Bin(const std::string& jsonUtf8, std::vector<unsigned char>& data)
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint32_t ftLow = ft.dwLowDateTime;
    const uint32_t ftHigh = ft.dwHighDateTime;
    Mt19937 padMt(kPadSeedConst ^ ftLow);
    const uint32_t prePad = padMt.Next() & 0x1FFu;
    const uint32_t postPad = 0x200u - prePad;
    std::vector<uint8_t> pad(prePad + postPad);
    for (uint8_t& b : pad)
        b = uint8_t(padMt.Next() & 0xFFu);
    std::vector<uint8_t> key, iv;
    Start2Keys(ftHigh ^ ftLow ^ kProvKeyDw0, key, iv);
    std::vector<uint8_t> plain(jsonUtf8.begin(), jsonUtf8.end());
    std::vector<uint8_t> cipher;
    if (!AesCbc(true, key, iv, plain, cipher))
        return false;
    data.clear();
    data.reserve(size_t(0x2C) + 0x200 + cipher.size());
    data.insert(data.end(), kStart2Magic, kStart2Magic + 16);
    data.insert(data.end(), kStart2Header, kStart2Header + 16);
    AppendU32(data, ftLow);
    AppendU32(data, ftHigh);
    AppendU32(data, uint32_t(0x200 + cipher.size()));
    data.insert(data.end(), pad.begin(), pad.begin() + prePad);
    data.insert(data.end(), cipher.begin(), cipher.end());
    data.insert(data.end(), pad.begin() + prePad, pad.end());
    return true;
}

std::wstring WindowsStart2BinPath()
{
    PWSTR local = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)) && local)
        path = std::wstring(local) + L"\\Packages\\Microsoft.Windows.StartMenuExperienceHost_cw5n1h2txyewy\\LocalState\\start2.bin";
    CoTaskMemFree(local);
    return path;
}

std::wstring WindowsStartBackupPath() { return DataFile(L"windows-start-backup.bin"); }
std::wstring WindowsStartBackupInfoPath() { return DataFile(L"windows-start-backup.json"); }
std::wstring WindowsStartBackupStatePath() { return DataFile(L"windows-start-backup.state"); }
std::wstring WindowsStartSyncStatePath() { return DataFile(L"windows-start-sync.json"); }

std::vector<WindowsStartBlockEntry> BuildWindowsStartBlock(const StartLayout& layout, const std::vector<CatalogApp>& apps,
                                                           std::map<std::wstring, std::wstring>& folderGuids, bool& empty)
{
    std::map<std::wstring, const CatalogApp*> catalog;
    for (const CatalogApp& app : apps)
        catalog.emplace(app.id, &app);
    std::vector<WindowsStartBlockEntry> out;
    std::set<std::wstring> seen;
    auto addLeaf = [&](const StartTile& tile, std::vector<std::wstring>& items) {
        const std::wstring pin = PinIdForTile(tile, catalog);
        if (pin.empty() || seen.contains(pin))
            return;
        seen.insert(pin);
        items.push_back(pin);
    };
    for (const StartTile& tile : layout.tiles) {
        if (tile.Folder()) {
            WindowsStartBlockEntry entry;
            entry.kind = WindowsStartBlockEntry::Kind::Folder;
            auto it = folderGuids.find(tile.id);
            if (it == folderGuids.end())
                it = folderGuids.emplace(tile.id, NewFolderGuid()).first;
            entry.id = it->second;
            entry.name = tile.name.empty() ? tile.id : tile.name;
            for (const StartTile& app : tile.apps)
                addLeaf(app, entry.items);
            if (entry.items.empty())
                continue;
            out.push_back(std::move(entry));
        } else {
            std::vector<std::wstring> ids;
            addLeaf(tile, ids);
            if (ids.empty())
                continue;
            WindowsStartBlockEntry entry;
            entry.kind = WindowsStartBlockEntry::Kind::App;
            entry.id = ids.front();
            if (IsPathLike(tile.id)) {
                const DWORD attrs = GetFileAttributesW(tile.id.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
                    entry.kind = WindowsStartBlockEntry::Kind::Directory;
            }
            out.push_back(std::move(entry));
        }
    }
    empty = out.empty();
    return out;
}

// ---------------------------------------------------------------------------
// Sync state (the last Atrium block written) and backup metadata

namespace {

std::wstring FolderGuidsJson(const std::map<std::wstring, std::wstring>& folderGuids)
{
    std::wstring out = L"{";
    bool first = true;
    for (const auto& [key, guid] : folderGuids) {
        if (!first)
            out += L",";
        first = false;
        out += QuoteJson(key) + L":" + QuoteJson(guid);
    }
    out += L"}";
    return out;
}

std::wstring StateJson(const std::vector<WindowsStartBlockEntry>& entries, const std::map<std::wstring, std::wstring>& folderGuids, std::int64_t syncedAt)
{
    std::wstring out = L"{\"version\":1,\"folders\":" + FolderGuidsJson(folderGuids) + L",\"entries\":[";
    for (size_t i = 0; i < entries.size(); ++i) {
        const WindowsStartBlockEntry& e = entries[i];
        if (i)
            out += L",";
        if (e.kind == WindowsStartBlockEntry::Kind::Folder) {
            out += L"{\"kind\":\"folder\",\"id\":" + QuoteJson(e.id) + L",\"name\":" + QuoteJson(e.name) + L",\"items\":[";
            for (size_t k = 0; k < e.items.size(); ++k) {
                if (k)
                    out += L",";
                out += QuoteJson(e.items[k]);
            }
            out += L"]}";
        } else {
            out += L"{\"kind\":" + QuoteJson(e.kind == WindowsStartBlockEntry::Kind::Directory ? L"dir" : L"app") + L",\"id\":" + QuoteJson(e.id) + L"}";
        }
    }
    out += L"]";
    if (syncedAt > 0)
        out += L",\"syncedAt\":" + std::to_wstring(syncedAt);
    out += L"}";
    return out;
}

std::int64_t NowUnixMs()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return std::int64_t((u.QuadPart - 116444736000000000ULL) / 10000ULL);
}

void LoadSyncStateFolders(const JValue& folders, std::map<std::wstring, std::wstring>& folderGuids)
{
    if (folders.type != JValue::Type::Object)
        return;
    for (const auto& [key, value] : folders.object)
        if (value.type == JValue::Type::String && !value.text.empty())
            folderGuids.emplace(key, value.text);
}

bool LoadSyncStateEntry(const JValue& v, WindowsStartBlockEntry& e)
{
    if (v.type != JValue::Type::Object)
        return false;
    const JValue* kind = v.Get(L"kind");
    const JValue* id = v.Get(L"id");
    if (!kind || !id || kind->type != JValue::Type::String || id->type != JValue::Type::String || id->text.empty())
        return false;
    e.id = id->text;
    if (kind->text != L"folder") {
        e.kind = kind->text == L"dir" ? WindowsStartBlockEntry::Kind::Directory : WindowsStartBlockEntry::Kind::App;
        return true;
    }
    e.kind = WindowsStartBlockEntry::Kind::Folder;
    if (const JValue* name = v.Get(L"name"); name && name->type == JValue::Type::String)
        e.name = name->text;
    if (const JValue* items = v.Get(L"items"); items && items->type == JValue::Type::Array) {
        for (const JValue& item : items->array)
            if (item.type == JValue::Type::String && !item.text.empty())
                e.items.push_back(item.text);
    }
    return true;
}

void LoadSyncState(std::vector<WindowsStartBlockEntry>& entries, std::map<std::wstring, std::wstring>& folderGuids)
{
    entries.clear();
    folderGuids.clear();
    const std::wstring text = ReadTextFile(WindowsStartSyncStatePath());
    if (text.empty())
        return;
    JValue root;
    if (!ParseJ(text, root) || root.type != JValue::Type::Object)
        return;
    if (const JValue* folders = root.Get(L"folders"))
        LoadSyncStateFolders(*folders, folderGuids);
    const JValue* list = root.Get(L"entries");
    if (!list || list->type != JValue::Type::Array)
        return;
    for (const JValue& v : list->array) {
        WindowsStartBlockEntry e;
        if (LoadSyncStateEntry(v, e))
            entries.push_back(std::move(e));
    }
}

bool SaveSyncState(const std::vector<WindowsStartBlockEntry>& entries, const std::map<std::wstring, std::wstring>& folderGuids)
{
    return WriteTextFile(WindowsStartSyncStatePath(), StateJson(entries, folderGuids, NowUnixMs()));
}

bool BackupInfo(int& pins, std::int64_t& at)
{
    pins = 0;
    at = 0;
    if (!FileExists(WindowsStartBackupPath()) || !FileExists(WindowsStartBackupInfoPath()))
        return false;
    const std::wstring text = ReadTextFile(WindowsStartBackupInfoPath());
    JValue root;
    if (!text.empty() && ParseJ(text, root) && root.type == JValue::Type::Object) {
        if (const JValue* p = root.Get(L"pins"); p && p->type == JValue::Type::Number)
            pins = int(wcstol(p->text.c_str(), nullptr, 10));
        if (const JValue* c = root.Get(L"createdAt"); c && c->type == JValue::Type::Number)
            at = std::int64_t(_wcstoi64(c->text.c_str(), nullptr, 10));
    }
    return true;
}

void FillBackupReply(StartSyncRequest& request) { request.backup = BackupInfo(request.backupPins, request.backupAt); }

void DeleteBackup()
{
    DeleteFileW(WindowsStartBackupPath().c_str());
    DeleteFileW(WindowsStartBackupInfoPath().c_str());
    DeleteFileW(WindowsStartBackupStatePath().c_str());
}

// Writes start2.bin and reads it back; kills the Start host first (and again
// between attempts if Windows started it while we were writing).
bool ApplyStart2Text(const std::wstring& text, std::wstring& error)
{
    std::vector<unsigned char> encoded;
    if (!EncodeStart2Bin(Narrow(text), encoded)) {
        error = L"the Windows start menu layout could not be saved";
        return false;
    }
    const std::wstring path = WindowsStart2BinPath();
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (!StopStartMenuHost()) {
            error = L"the Windows start menu is busy; try again";
            WaitBriefly(160);
            continue;
        }
        if (!WriteFileBytes(path, encoded)) {
            error = L"the Windows start menu layout could not be saved";
            WaitBriefly(120);
            continue;
        }
        std::vector<unsigned char> back;
        std::string backJson;
        if (ReadFileBytes(path, back) && DecodeStart2Bin(back, backJson) && backJson == Narrow(text)) {
            error.clear();
            return true;
        }
        error = L"the Windows start menu is busy; try again";
        WaitBriefly(160);
    }
    return false;
}

bool WriteBackup(const std::vector<unsigned char>& original, int originalPins)
{
    if (!WriteFileBytes(WindowsStartBackupPath(), original))
        return false;
    const std::wstring state = ReadTextFile(WindowsStartSyncStatePath());
    if (!state.empty()) {
        if (!WriteTextFile(WindowsStartBackupStatePath(), state))
            return false;
    } else {
        DeleteFileW(WindowsStartBackupStatePath().c_str());
    }
    const std::wstring info = L"{\"version\":1,\"createdAt\":" + std::to_wstring(NowUnixMs()) + L",\"pins\":" + std::to_wstring(originalPins) + L"}";
    return WriteTextFile(WindowsStartBackupInfoPath(), info);
}

// ---------------------------------------------------------------------------
// System start menu model (pinnedList entries)

struct SystemPin {
    std::wstring id;
    std::wstring name;
    bool folder = false;
    std::vector<std::wstring> items;
    std::wstring raw;
};

SystemPin ParsePinnedEntry(const std::wstring& raw)
{
    SystemPin pin;
    pin.raw = raw;
    JValue v;
    if (!ParseJ(raw, v) || v.type != JValue::Type::Object)
        return pin;
    if (const JValue* id = v.Get(L"id"); id && id->type == JValue::Type::String)
        pin.id = id->text;
    if (const JValue* name = v.Get(L"name"); name && name->type == JValue::Type::String)
        pin.name = name->text;
    if (const JValue* items = v.Get(L"items"); items && items->type == JValue::Type::Array) {
        pin.folder = true;
        for (const JValue& item : items->array) {
            if (item.type != JValue::Type::Object)
                continue;
            if (const JValue* id = item.Get(L"id"); id && id->type == JValue::Type::String)
                pin.items.push_back(id->text);
        }
    } else if (const JValue* type = v.Get(L"pinType"); type && type->type == JValue::Type::Number && type->text == L"2") {
        pin.folder = true;
    }
    return pin;
}

struct SystemStartLayout {
    std::vector<unsigned char> raw;
    std::wstring text;
    std::vector<std::pair<std::wstring, Span>> members;
    Span pinnedSpan;
    Span propsSpan;
    bool hasProps = false;
    std::vector<SystemPin> pins;
};

bool ReadSystemStartLayout(const std::wstring& path, SystemStartLayout& layout, std::wstring& error)
{
    if (!FileExists(path)) {
        error = L"the Windows start menu layout file was not found";
        return false;
    }
    if (!StopStartMenuHost()) {
        error = L"the Windows start menu is busy; try again";
        return false;
    }
    if (!ReadFileBytes(path, layout.raw)) {
        error = L"the Windows start menu layout could not be read";
        return false;
    }
    std::string jsonUtf8;
    if (!DecodeStart2Bin(layout.raw, jsonUtf8)) {
        error = L"the Windows start menu layout could not be decoded";
        return false;
    }
    layout.text = Widen(jsonUtf8);
    if (!TopLevelMembers(layout.text, layout.members)) {
        error = L"the Windows start menu layout could not be decoded";
        return false;
    }
    bool hasPinned = false;
    for (const auto& [key, span] : layout.members) {
        if (key == L"pinnedList") {
            layout.pinnedSpan = span;
            hasPinned = true;
        } else if (key == L"tileProperties") {
            layout.propsSpan = span;
            layout.hasProps = true;
        }
    }
    if (!hasPinned) {
        error = L"the Windows start menu layout could not be decoded";
        return false;
    }
    std::vector<std::wstring> pinRaw;
    if (!ArrayElements(layout.text, layout.pinnedSpan, pinRaw)) {
        error = L"the Windows start menu layout could not be decoded";
        return false;
    }
    layout.pins.reserve(pinRaw.size());
    for (const std::wstring& rawPin : pinRaw)
        layout.pins.push_back(ParsePinnedEntry(rawPin));
    return true;
}

std::wstring EntryRaw(const WindowsStartBlockEntry& e)
{
    if (e.kind != WindowsStartBlockEntry::Kind::Folder)
        return L"{\"id\":" + QuoteJson(e.id) + L",\"pinnedBy\":4}";
    std::wstring out = L"{\"id\":" + QuoteJson(e.id) + L",\"pinnedBy\":4,\"pinType\":2,\"name\":" + QuoteJson(e.name) + L",\"items\":[";
    for (size_t i = 0; i < e.items.size(); ++i) {
        if (i)
            out += L",";
        out += L"{\"id\":" + QuoteJson(e.items[i]) + L",\"pinnedBy\":4}";
    }
    out += L"]}";
    return out;
}

bool EntryMatches(const SystemPin& pin, const WindowsStartBlockEntry& cur)
{
    if (pin.id != cur.id)
        return false;
    if (cur.kind == WindowsStartBlockEntry::Kind::Folder)
        return pin.folder && pin.name == cur.name && pin.items == cur.items;
    return true;
}

struct Region {
    size_t start = 0;
    size_t len = 0;
    bool found = false;
};

Region FindOldRegion(const std::vector<SystemPin>& pins, const std::vector<WindowsStartBlockEntry>& old)
{
    Region region;
    if (old.empty() || old.size() > pins.size())
        return region;
    auto isOldId = [&](const std::wstring& id) { return std::ranges::any_of(old, [&](const WindowsStartBlockEntry& e) { return e.id == id; }); };
    // The whole old block as a contiguous run, preferring the latest one.
    for (size_t start = pins.size() - old.size() + 1; start-- > 0;) {
        bool same = true;
        for (size_t i = 0; i < old.size(); ++i) {
            if (pins[start + i].id != old[i].id) {
                same = false;
                break;
            }
        }
        if (same) {
            region.start = start;
            region.len = old.size();
            region.found = true;
            return region;
        }
    }
    // A partly edited old block at the very end of the pins.
    size_t p = pins.size();
    while (p > 0 && isOldId(pins[p - 1].id))
        --p;
    if (p < pins.size()) {
        const size_t len = pins.size() - p;
        bool hasFolderGuid = false;
        for (size_t i = p; i < pins.size(); ++i) {
            if (pins[i].folder) {
                hasFolderGuid = true;
                break;
            }
        }
        if (len >= 2 || old.size() == 1 || hasFolderGuid) {
            region.start = p;
            region.len = len;
            region.found = true;
        }
    }
    return region;
}

// Builds the new pinnedList array text from the resulting list of entries.
std::vector<std::wstring> NewPinnedList(const std::vector<SystemPin>& pins)
{
    std::vector<std::wstring> out;
    out.reserve(pins.size());
    for (const SystemPin& pin : pins)
        out.push_back(pin.raw);
    return out;
}

std::vector<std::wstring> AddTileProperties(const std::wstring& text, const std::vector<std::pair<std::wstring, Span>>& members,
                                            const std::vector<WindowsStartBlockEntry>& cur, std::wstring& replacement, Span& span, bool& present)
{
    present = false;
    std::vector<std::wstring> result;
    for (const auto& [key, value] : members) {
        if (key == L"tileProperties") {
            span = value;
            present = true;
            break;
        }
    }
    if (!present)
        return result;
    std::vector<std::wstring> existing;
    if (!ArrayElements(text, span, existing))
        return result;
    std::set<std::wstring> known;
    std::int64_t maxFirstSeen = 0;
    for (const std::wstring& raw : existing) {
        JValue v;
        if (!ParseJ(raw, v) || v.type != JValue::Type::Object)
            continue;
        if (const JValue* id = v.Get(L"id"); id && id->type == JValue::Type::String)
            known.insert(id->text);
        if (const JValue* seen = v.Get(L"firstSeenTime"); seen && seen->type == JValue::Type::Number)
            maxFirstSeen = std::max<std::int64_t>(maxFirstSeen, _wcstoi64(seen->text.c_str(), nullptr, 10));
    }
    if (maxFirstSeen <= 0) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        maxFirstSeen = std::int64_t(u.QuadPart);
    }
    std::vector<std::wstring> leaves;
    for (const WindowsStartBlockEntry& e : cur) {
        if (e.kind == WindowsStartBlockEntry::Kind::Folder)
            leaves.insert(leaves.end(), e.items.begin(), e.items.end());
        else
            leaves.push_back(e.id);
    }
    std::vector<std::wstring> extra;
    for (const std::wstring& id : leaves) {
        if (known.insert(id).second) {
            const std::wstring obj =
                L"{\"hasUserInteracted\":false,\"lastMissingTime\":0,\"firstSeenTime\":" + std::to_wstring(maxFirstSeen) + L",\"id\":" + QuoteJson(id) + L"}";
            extra.push_back(obj);
        }
    }
    result = extra;
    if (!extra.empty()) {
        std::vector<std::wstring> all = existing;
        all.insert(all.end(), extra.begin(), extra.end());
        replacement = L"[" + Join(all, L",") + L"]";
    }
    return result;
}

std::wstring ReplaceSpans(const std::wstring& text, std::vector<std::pair<Span, std::wstring>> replacements)
{
    std::ranges::sort(replacements, [](const auto& a, const auto& b) { return a.first.begin > b.first.begin; });
    std::wstring out = text;
    for (const auto& [span, with] : replacements) {
        if (span.end > out.size() || span.begin > span.end)
            continue;
        out.replace(span.begin, span.end - span.begin, with);
    }
    return out;
}

std::wstring PinnedArrayText(const std::vector<std::wstring>& rawEntries) { return L"[" + Join(rawEntries, L",") + L"]"; }

SystemPin BlockPin(const WindowsStartBlockEntry& e)
{
    SystemPin pin;
    pin.id = e.id;
    pin.name = e.name;
    pin.items = e.items;
    pin.folder = e.kind == WindowsStartBlockEntry::Kind::Folder;
    pin.raw = EntryRaw(e);
    return pin;
}

void CountBlockEntries(const std::vector<WindowsStartBlockEntry>& cur, StartSyncRequest& request)
{
    for (const WindowsStartBlockEntry& e : cur) {
        if (e.kind == WindowsStartBlockEntry::Kind::Folder)
            ++request.folders;
        else if (e.kind == WindowsStartBlockEntry::Kind::Directory)
            ++request.dirs;
        else
            ++request.apps;
    }
    request.total = int(cur.size());
}

bool RegionMatchesCurrent(const std::vector<SystemPin>& pins, const Region& region, const std::vector<WindowsStartBlockEntry>& cur)
{
    if (region.len != cur.size())
        return false;
    for (size_t i = 0; i < cur.size(); ++i)
        if (!EntryMatches(pins[region.start + i], cur[i]))
            return false;
    return true;
}

void AppendReconciledPins(std::vector<SystemPin>& result, const std::vector<SystemPin>& pins, const Region& region,
                          const std::vector<WindowsStartBlockEntry>& cur, StartSyncRequest& request)
{
    for (size_t i = 0; i < region.start; ++i)
        result.push_back(pins[i]);
    for (const WindowsStartBlockEntry& e : cur) {
        const SystemPin* match = nullptr;
        for (size_t i = region.start; i < region.start + region.len; ++i)
            if (pins[i].id == e.id) {
                match = &pins[i];
                break;
            }
        if (match && EntryMatches(*match, e)) {
            result.push_back(*match);
            continue;
        }
        result.push_back(BlockPin(e));
        if (match)
            ++request.updated;
        else
            ++request.added;
    }
    for (size_t i = region.start; i < region.start + region.len; ++i)
        if (std::ranges::none_of(cur, [&](const WindowsStartBlockEntry& e) { return e.id == pins[i].id; }))
            ++request.removed;
    for (size_t i = region.start + region.len; i < pins.size(); ++i)
        result.push_back(pins[i]);
}

bool FinishStartSync(const SystemStartLayout& layout, const std::vector<WindowsStartBlockEntry>& cur, const std::map<std::wstring, std::wstring>& folderGuids,
                     const std::vector<SystemPin>& result, const wchar_t* outcome, bool backup, int originalPins, StartSyncRequest& request)
{
    // tileProperties for the current block's leaves that Windows has not seen yet.
    std::wstring propsReplacement;
    bool hasProps = layout.hasProps;
    Span propsSpan = layout.propsSpan;
    const std::vector<std::wstring> extraProps = AddTileProperties(layout.text, layout.members, cur, propsReplacement, propsSpan, hasProps);
    std::vector<std::pair<Span, std::wstring>> replacements;
    replacements.emplace_back(layout.pinnedSpan, PinnedArrayText(NewPinnedList(result)));
    if (hasProps && !extraProps.empty())
        replacements.emplace_back(propsSpan, propsReplacement);
    const std::wstring newText = ReplaceSpans(layout.text, std::move(replacements));
    if (backup && !WriteBackup(layout.raw, originalPins)) {
        request.error = L"the Windows start menu layout could not be saved";
        return false;
    }
    std::wstring error;
    if (!ApplyStart2Text(newText, error)) {
        request.error = error;
        if (backup) {
            // Leave the system as it was when possible; keep the backup for a rollback otherwise.
            if (ApplyStart2Text(layout.text, error))
                DeleteBackup();
        }
        return false;
    }
    if (!SaveSyncState(cur, folderGuids))
        Log(L"start: could not save the Windows start sync state");
    request.result = outcome;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Sync / rollback

void SyncWindowsStartFromAtrium(const StartLayout& layout, const std::vector<CatalogApp>& apps, StartSyncRequest& request)
{
    request.error.clear();
    request.result.clear();
    request.added = request.removed = request.updated = 0;
    request.folders = request.apps = request.dirs = request.total = request.systemPins = 0;
    if (!IsWindows11()) {
        request.error = L"windows 11 is required";
        return;
    }

    const std::wstring path = WindowsStart2BinPath();
    if (path.empty()) {
        request.error = L"the Windows start menu layout file was not found";
        return;
    }

    std::vector<WindowsStartBlockEntry> old;
    std::map<std::wstring, std::wstring> folderGuids;
    LoadSyncState(old, folderGuids);
    bool empty = false;
    const std::vector<WindowsStartBlockEntry> cur = BuildWindowsStartBlock(layout, apps, folderGuids, empty);
    CountBlockEntries(cur, request);
    if (cur.empty()) {
        request.error = L"the Atrium start menu is empty";
        return;
    }
    if (!request.mode.empty() && request.mode != L"overwrite" && request.mode != L"append") {
        request.error = L"the Windows start menu layout could not be saved";
        return;
    }
    SystemStartLayout system;
    if (!ReadSystemStartLayout(path, system, request.error))
        return;
    request.systemPins = int(system.pins.size());

    if (request.mode == L"overwrite") {
        std::vector<SystemPin> result;
        result.reserve(cur.size());
        for (const WindowsStartBlockEntry& e : cur)
            result.push_back(BlockPin(e));
        request.added = int(cur.size());
        request.removed = int(system.pins.size());
        if (FinishStartSync(system, cur, folderGuids, result, L"overwritten", true, int(system.pins.size()), request))
            FillBackupReply(request);
        return;
    }
    if (request.mode == L"append") {
        std::vector<SystemPin> result = system.pins;
        for (const WindowsStartBlockEntry& e : cur)
            result.push_back(BlockPin(e));
        request.added = int(cur.size());
        if (FinishStartSync(system, cur, folderGuids, result, L"appended", false, int(system.pins.size()), request))
            FillBackupReply(request);
        return;
    }

    // Scan/reconcile: the end of the system pins is an earlier Atrium block.
    const Region region = FindOldRegion(system.pins, old);
    if (!region.found) {
        request.result = L"needs-choice";
        FillBackupReply(request);
        return;
    }
    if (RegionMatchesCurrent(system.pins, region, cur)) {
        request.result = L"current";
        FillBackupReply(request);
        return;
    }
    std::vector<SystemPin> result;
    result.reserve(system.pins.size() - region.len + cur.size());
    AppendReconciledPins(result, system.pins, region, cur, request);
    if (FinishStartSync(system, cur, folderGuids, result, L"synced", false, int(system.pins.size()), request))
        FillBackupReply(request);
}

void RollbackWindowsStart(StartRollbackRequest& request)
{
    request.error.clear();
    request.restored = 0;
    if (!FileExists(WindowsStartBackupPath())) {
        request.error = L"no rollback backup";
        return;
    }
    std::vector<unsigned char> backup;
    if (!ReadFileBytes(WindowsStartBackupPath(), backup)) {
        request.error = L"the backup could not be restored";
        return;
    }
    if (!StopStartMenuHost()) {
        request.error = L"the Windows start menu is busy; try again";
        return;
    }
    bool written = false;
    for (int attempt = 0; attempt < 4 && !written; ++attempt) {
        if (attempt && !StopStartMenuHost()) {
            WaitBriefly(160);
            continue;
        }
        if (!WriteFileBytes(WindowsStart2BinPath(), backup)) {
            WaitBriefly(120);
            continue;
        }
        std::vector<unsigned char> back;
        written = ReadFileBytes(WindowsStart2BinPath(), back) && back == backup;
        if (!written)
            WaitBriefly(160);
    }
    if (!written) {
        request.error = L"the backup could not be restored";
        return;
    }
    // Restore the sync state from before the overwrite (or drop it).
    const std::wstring previousState = ReadTextFile(WindowsStartBackupStatePath());
    if (!previousState.empty()) {
        if (!WriteTextFile(WindowsStartSyncStatePath(), previousState))
            Log(L"start: could not restore the sync state from before the overwrite");
    } else {
        DeleteFileW(WindowsStartSyncStatePath().c_str());
    }
    // How many pins the restored start menu has (for the status line).
    std::string restoredJson;
    if (DecodeStart2Bin(backup, restoredJson)) {
        const std::wstring restoredText = Widen(restoredJson);
        std::vector<std::pair<std::wstring, Span>> members;
        if (TopLevelMembers(restoredText, members)) {
            for (const auto& [key, span] : members) {
                if (key == L"pinnedList") {
                    std::vector<std::wstring> entries;
                    if (ArrayElements(restoredText, span, entries))
                        request.restored = int(entries.size());
                    break;
                }
            }
        }
    }
    DeleteBackup();
    request.error.clear();
    Log(L"start: rolled the Windows start menu back to the overwrite backup (%d pins)", request.restored);
}

} // namespace atrium
