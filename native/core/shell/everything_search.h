// Everything linkage for Spotlight: query the user's existing Everything database through its
// command-line client (es.exe). No indexer service is started; the client is a short-lived process.
#pragma once

#include "shell/file_search.h"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace atrium::everything {

struct Options {
    std::wstring executablePath; // empty: discover es.exe from Everything's install
    DWORD timeoutMs = 5000;      // per query
    size_t maxResults = 200;
};

class Search {
public:
    Search(HWND notify, UINT message, Options options = {});
    ~Search();
    Search(const Search&) = delete;
    Search& operator=(const Search&) = delete;

    bool Available() const;
    uint32_t Query(const std::wstring& text, size_t maxResults);
    bool Take(uint32_t requestId, std::vector<filesearch::Result>& out, uint64_t* totalMatchesOut = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace atrium::everything
