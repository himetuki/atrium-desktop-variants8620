// Everything SDK IPC for Spotlight. Everything 1.5 answers the SDK 3 named-pipe protocol
// (Everything3_*); Everything 1.4 uses the SDK 2 window-message protocol (Everything_*),
// which Everything 1.5 answers as well. The wire layouts below follow voidtools' official
// Everything SDK 2 and SDK 3 headers and source (MIT, David Carpenter / voidtools).
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace atrium::everything::ipc {

// Endpoints the client talks to. The defaults are the names the Everything SDK uses.
struct Target {
    std::wstring sdk2WindowClass = L"EVERYTHING_TASKBAR_NOTIFICATION";
    std::vector<std::wstring> sdk3Pipes; // empty: SDK 3's default candidates for this session
};

struct Exchange {
    bool ok = false;
    bool namedPipe = false; // true: SDK 3 named pipe (Everything 1.5); false: SDK 2 window messages
    std::vector<std::wstring> paths;
    std::uint64_t totalMatches = 0; // all matches, including those beyond the returned viewport
};

// One search: Everything 1.5's SDK 3 named pipe first, then the SDK 2 window-message IPC that
// both Everything 1.4 and 1.5 answer. Bounded by timeoutMs. Search text is passed through
// verbatim, with the SDK defaults (name ascending, no match-path override). If `cancel` is set
// and becomes true, outstanding pipe waits and response parsing are aborted promptly.
Exchange Query(const std::wstring& text, size_t maxResults, DWORD timeoutMs, const Target& target = {}, const std::atomic<bool>* cancel = nullptr);

// Whether the SDK 2 IPC window exists (Everything 1.4 and 1.5 both create it while running).
bool EndpointPresent(const std::wstring& sdk2WindowClass = L"EVERYTHING_TASKBAR_NOTIFICATION");

// SDK 3's default pipe candidates for this process session: the unnamed instance (session pipe,
// then the legacy unnamed pipe) and the same pair for the 1.5a alpha instance.
std::vector<std::wstring> DefaultNamedPipes();

namespace sdk2 {

inline constexpr DWORD kCopyDataQueryW = 2;                   // EVERYTHING_IPC_COPYDATAQUERYW
inline constexpr DWORD kCopyDataQuery2W = 18;                 // EVERYTHING_IPC_COPYDATA_QUERY2W
inline constexpr DWORD kRequestFullPathAndName = 0x00000004;  // EVERYTHING_IPC_QUERY2_REQUEST_FULL_PATH_AND_NAME
inline constexpr DWORD kSortNameAscending = 1;                // EVERYTHING_SORT_NAME_ASCENDING
inline constexpr DWORD kReplyMessage = 0;                     // EVERYTHING_IPC_COPYDATA_QUERYREPLY

std::vector<std::uint8_t> BuildQuery2W(const std::wstring& text, size_t maxResults, DWORD replyWindow, DWORD replyMessage = kReplyMessage);
std::vector<std::uint8_t> BuildLegacyQueryW(const std::wstring& text, size_t maxResults, DWORD replyWindow, DWORD replyMessage = kReplyMessage);
bool ParseList2W(const std::uint8_t* data, size_t size, size_t maxResults, std::vector<std::wstring>& paths, std::uint64_t* totalMatchesOut = nullptr);
bool ParseLegacyListW(const std::uint8_t* data, size_t size, size_t maxResults, std::vector<std::wstring>& paths, std::uint64_t* totalMatchesOut = nullptr);

} // namespace sdk2

namespace sdk3 {

inline constexpr DWORD kCommandSearch = 7;
inline constexpr DWORD kResponseOkMoreData = 100;
inline constexpr DWORD kResponseOk = 200;
inline constexpr DWORD kSearchFlagTotalSize = 0x00000800;
inline constexpr DWORD kSearchFlag64Bit = 0x00004000;
inline constexpr DWORD kPropertyIdName = 0;
inline constexpr DWORD kPropertyIdPath = 1;
inline constexpr DWORD kPropertyIdFullPath = 240;

// The SDK 3 search request payload (everything after the 8-byte IPC message header):
// flags, VLQ-length UTF-8 search text, size_t viewport offset/count, and one request for
// FULL_PATH with the SDK's default name-ascending sort. Returns empty on encoding failure.
std::vector<std::uint8_t> BuildSearchRequest(const std::wstring& text, size_t maxResults);
bool ParseSearchResponse(const std::uint8_t* data, size_t size, std::vector<std::wstring>& paths, std::uint64_t* totalMatchesOut = nullptr,
                         ULONGLONG deadline = 0, const std::atomic<bool>* cancel = nullptr);

} // namespace sdk3

} // namespace atrium::everything::ipc
