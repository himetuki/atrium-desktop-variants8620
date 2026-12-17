// Release check for the matching work performed on each Spotlight keystroke.
#include "shell/app_catalog.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace {

std::vector<atrium::CatalogApp> MakeCatalog()
{
    std::vector<atrium::CatalogApp> apps(1000);
    for (size_t i = 0; i < apps.size(); ++i) {
        auto& app = apps[i];
        app.name = (i % 5 == 0 ? L"Photo Editor " : L"Desktop Utility ") + std::to_wstring(i);
        app.id = L"C:\\Start Menu\\Programs\\" + app.name + L".lnk";
        app.target = L"C:\\Program Files\\" + app.name + L"\\app.exe";
    }
    return apps;
}

} // namespace

int main()
{
    const auto apps = MakeCatalog();
    const std::array<std::wstring, 4> queries{L"photo", L"util", L"toolkit", L"editor"};
    constexpr int kRounds = 5;
    std::array<double, 9> samples{};
    for (auto& elapsed : samples) {
        int hits = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kRounds; ++i)
            for (const auto& text : queries) {
                const auto query = atrium::AppCatalog::PrepareQuery(text);
                for (const auto& app : apps)
                    if (atrium::AppCatalog::MatchesPrepared(app, query))
                        ++hits;
            }
        elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / (kRounds * queries.size());
        if (hits != 1200 * kRounds) {
            std::printf("Unexpected search results: %d\n", hits);
            return 1;
        }
    }
    std::ranges::sort(samples);
    const double median = samples[samples.size() / 2];
    std::printf("Catalog search, 1000 apps, median ms/query: %.3f\n", median);
    // At most 1/8 of a 60 Hz frame for the catalog pass. The remaining
    // work includes ranking, building rows, and drawing the results.
    return median <= 2.0 ? 0 : 1;
}
