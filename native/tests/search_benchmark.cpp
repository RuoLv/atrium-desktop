// Release CPU workloads. Keep shell enumeration, disk I/O and GPU scheduling out of shared-runner timings.
#include "shell/app_catalog.h"
#include "shell/app_icon_cache.h"
#include "test_png.h"
#include "shell/clipboard_store.h"
#include "ui/sidebar_model.h"
#include "ui/spotlight_layout.h"
#include "ui/stage_rules.h"
#include "ui/window_snapshot.h"

#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace atrium {
namespace {

std::vector<CatalogApp> MakeCatalog()
{
    std::vector<CatalogApp> apps(1000);
    for (size_t i = 0; i < apps.size(); ++i) {
        auto& app = apps[i];
        app.name = (i % 5 == 0 ? L"Photo Editor " : L"Desktop Utility ") + std::to_wstring(i);
        app.id = L"C:\\Start Menu\\Programs\\" + app.name + L".lnk";
        app.target = L"C:\\Program Files\\" + app.name + L"\\app.exe";
    }
    return apps;
}

// One untimed pass initializes COM classes and caches. Invalid work must fail even on a slow host.
template<class Work> double Measure(const char* name, int rounds, Work work)
{
    std::array<double, 9> samples{};
    for (int pass = -1; pass < static_cast<int>(samples.size()); ++pass) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < rounds; ++i) {
            if (!work(i)) {
                std::printf("Invalid benchmark result: %s\n", name);
                return -1;
            }
        }
        if (pass >= 0)
            samples[static_cast<size_t>(pass)] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / rounds;
    }
    std::ranges::sort(samples);
    const double median = samples[samples.size() / 2];
    std::printf("Metric %s_ms=%.5f\n", name, median);
    return median;
}

bool MeasureResults(const std::vector<CatalogApp>& apps)
{
    std::vector<filesearch::Result> local;
    local.reserve(100);
    for (int i = 0; i < 100; ++i)
        local.push_back({L"C:\\Pictures\\photo" + std::to_wstring(i) + L".png"});
    auto merged = local;
    merged.reserve(150);
    for (int i = 0; i < 50; ++i)
        merged.push_back({L"\\\\wsl.localhost\\Ubuntu\\home\\photo" + std::to_wstring(i) + L".png"});
    const auto folderName = [](const std::wstring& path) { return path; };
    return Measure("spotlight_results_layout", 4, [&](int) {
               spotlight::Results results;
               results.SetQuery(L"photo", spotlight::Scope::All, apps, {});
               results.SetFiles(local, local.size(), folderName, {});
               results.ToggleSection(spotlight::kSecFiles, {});
               results.SetFiles(merged, merged.size(), folderName, {});
               const auto content = spotlight::MeasureContent(results.Rows(), !results.Empty(), spotlight::kMaxList);
               const auto frame = spotlight::Frame(content, spotlight::kW, content.targetH);
               return results.ShownCount() >= merged.size() && content.maxScroll > 0 && frame.listBottom > frame.listTop;
           }) >= 0;
}

bool MeasureClipboard()
{
    clipboard::StoredIndex history;
    for (int i = 0; i < 1000; ++i) {
        auto& entry = history.entries.emplace_back();
        entry.id = std::to_wstring(10000 + i);
        entry.timestampFileTime = 133891234560000000LL - i;
        entry.kind = clipboard::ItemKind::Text;
        entry.textPreview = (i % 5 == 0 ? L"Before the meeting " : L"Project notes ") + entry.id;
        entry.dataFile = entry.id + L".txt";
        entry.dataBytes = entry.textPreview.size();
    }
    const auto json = clipboard::SerializeIndexJson(history);
    if (Measure("clipboard_load_1000", 1, [&](int) {
            clipboard::StoredIndex parsed;
            return clipboard::ParseIndexJson(json, parsed) && parsed.entries.size() == history.entries.size();
        }) < 0)
        return false;
    return Measure("clipboard_filter_1000", 20, [&](int) {
               return std::ranges::count_if(history.entries, [](const auto& entry) { return sidebar::MatchesQuery(entry.textPreview, L"MEETING"); }) == 200;
           }) >= 0;
}

bool MeasureThumbnail()
{
    winrt::com_ptr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))))
        return false;
    const auto png = test::MakePng(wic.get(), 1920, 1080, 0);
    return Measure("clipboard_thumbnail_1080p", 1, [&](int) {
               IconImage image;
               return clipboard::DecodeScaledImage(wic.get(), png, 352, 160, image) && image.height == 160 && image.width > 280 && image.width <= 352;
           }) >= 0;
}

bool MeasureStageSnapshot()
{
    constexpr int kW = 3840, kH = 2160;
    std::vector<uint8_t> frame(size_t(kW) * kH * 4, 0x80);
    auto measure = [&](const char* name, int w, int h, bool shadow) {
        return Measure(name, 1, [&](int) {
                   const auto picture = BuildWindowPictureFromBgra(frame.data(), kW, kH, kW * 4, w, h, 8.f, shadow);
                   if (!picture.ok || picture.image.Empty())
                       return false;
                   const auto* center = picture.image.Data() + (size_t(h / 2 + kPicturePad) * picture.image.width + w / 2 + kPicturePad) * 4;
                   return center[0] == 0x80 && center[3] == 255 && picture.shadow.Empty() != shadow;
               }) >= 0;
    };
    return measure("stage_large_4k", kW, kH, false) && measure("stage_card_4k", 440, 248, true);
}

bool MeasureWindowModels(const std::vector<CatalogApp>& apps)
{
    const auto cacheTime = Measure("icon_cache_600", 3, [&](int) {
        AppIconCache cache;
        const IconKey visible{apps.front().id, 32};
        cache.visibleIcons.front().insert(visible);
        for (size_t i = 0; i < 600; ++i)
            cache.InsertIcon({apps[i].id, 32}, IconImage(32, 32, std::vector<uint8_t>(4096)));
        cache.Prune(false, false, [](const std::wstring&) { return false; });
        return cache.icons.contains(visible) && cache.icons.size() == kIconCacheMaxCount && cache.cacheBytes == cache.icons.size() * 4096;
    });
    if (cacheTime < 0)
        return false;
    // Ten layers of snapped windows on a four-quadrant desktop.
    std::array<RECT, 40> windows{};
    for (size_t i = 0; i < windows.size(); ++i) {
        const LONG x = static_cast<LONG>(i % 2) * 960;
        const LONG y = static_cast<LONG>(i / 2 % 2) * 540;
        windows[i] = {x, y, x + 960, y + 540};
    }
    const auto occlusionTime = Measure("stage_occlusion_40", 2000, [&](int round) {
        windows.back().left = round % 100;
        int visible = 0;
        for (size_t i = 0; i < windows.size(); ++i)
            if (!IsStageRectMostlyCovered(windows[i], std::span(windows).first(i)))
                ++visible;
        return visible == 4;
    });
    return occlusionTime >= 0;
}

} // namespace

int RunBenchmarks()
{
    const auto apps = MakeCatalog();
    const std::array<std::wstring, 4> queries{L"photo", L"util", L"toolkit", L"editor"};
    constexpr std::array<int, 4> kHits{200, 800, 0, 200};
    const auto catalog = Measure("catalog_1000", 20, [&](int i) {
        const auto index = static_cast<size_t>(i) % queries.size();
        const auto query = AppCatalog::PrepareQuery(queries[index]);
        return std::ranges::count_if(apps, [&](const auto& app) { return AppCatalog::MatchesPrepared(app, query); }) == kHits[index];
    });
    if (catalog < 0 || !MeasureResults(apps) || !MeasureClipboard() || !MeasureThumbnail() || !MeasureWindowModels(apps) || !MeasureStageSnapshot())
        return 1;
    return catalog <= 2.0 ? 0 : 2;
}

} // namespace atrium

int main()
{
    winrt::init_apartment();
    const int result = atrium::RunBenchmarks();
    winrt::uninit_apartment();
    return result;
}
