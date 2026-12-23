#include "notice_actions.h"
#include "shell/tray_match.h"
#include "shell/tray_model.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <objbase.h>
#include <wincodec.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <ranges>
#include <string>
#include <unordered_set>
#include <vector>

using namespace atrium::tray;

namespace {

Record R(const std::wstring& name, size_t order, bool promoted = false)
{
    Record r;
    r.id = std::to_wstring(order);
    r.exe = name + L".exe";
    r.tip = name;
    r.identity = L"guid:" + name;
    r.live = true;
    r.promoted = promoted;
    r.order = order;
    r.names = {name};
    r.bounds = {900, 1000, 920, 1020};
    return r;
}

TEST(TrayMatchTest, KnownShellTrayLookup)
{
    EXPECT_TRUE(IsShellExplorerExe(L"C:\\Windows\\explorer.exe")) << "explorer exe detection";
    EXPECT_TRUE(IsShellExplorerExe(L"EXPLORER.EXE")) << "explorer exe detection";
    EXPECT_FALSE(IsShellExplorerExe(L"C:\\Tools\\myexplorer.exe")) << "non-explorer exe rejected";
    EXPECT_FALSE(IsShellExplorerExe(L"")) << "non-explorer exe rejected";

    const auto bt = KnownShellTray(L"{6DA68F06-00F1-4E6E-8158-7F1FFD4F9DB9}");
    if (!bt) {
        ADD_FAILURE() << "known bluetooth shell tray";
        return;
    }
    EXPECT_EQ(std::wstring(bt->iconDll), L"bthprops.cpl") << "known bluetooth shell tray";
    EXPECT_EQ(bt->aliases.size(), 3u) << "known bluetooth shell tray";

    const auto usb = KnownShellTray(L"guid:{7820ae78-23e3-4229-82c1-e41cb67d5b9c}");
    if (!usb) {
        ADD_FAILURE() << "known safely remove shell tray";
        return;
    }
    EXPECT_EQ(std::wstring(usb->iconDll), L"hotplug.dll") << "known safely remove shell tray";
    EXPECT_EQ(usb->aliases.size(), 2u) << "known safely remove shell tray";

    const auto sec = KnownShellTray(L"{BA82E2DC-F405-47AD-B032-CF0FAA0E3933}");
    if (!sec) {
        ADD_FAILURE() << "known windows security shell tray";
        return;
    }
    EXPECT_EQ(sec->iconDll, nullptr) << "known windows security shell tray";
    ASSERT_EQ(sec->aliases.size(), 2u) << "known windows security shell tray";
    EXPECT_EQ(sec->aliases[0], L"Windows 安全中心") << "known windows security shell tray";
    EXPECT_EQ(sec->aliases[1], L"Windows Security") << "known windows security shell tray";

    const auto secLower = KnownShellTray(L"guid:{ba82e2dc-f405-47ad-b032-cf0faa0e3933}");
    if (!secLower) {
        ADD_FAILURE() << "known windows security lowercase guid";
        return;
    }
    EXPECT_EQ(secLower->iconDll, nullptr) << "known windows security lowercase guid";
    EXPECT_EQ(secLower->aliases, sec->aliases) << "known windows security lowercase guid";
    EXPECT_FALSE(KnownShellTray(L"{00000000-0000-0000-0000-000000000000}").has_value()) << "unknown guid returns nullopt";
}

TEST(TrayMatchTest, MojibakeRepair)
{
    for (const std::wstring& clean : {std::wstring(L"蓝牙设备"), std::wstring(L"安全删除硬件并弹出媒体"), std::wstring(L"模式"),
                                      std::wstring(L"Steam - syncing"), std::wstring(L"100% ↑↓ •"), std::wstring()}) {
        EXPECT_EQ(RepairMojibakeTip(clean), clean) << "clean UTF-16 and ASCII tooltips stay untouched";
    }

    const UINT acp = GetACP();
    if (acp == CP_UTF8)
        return;
    const std::wstring expected = L"VPN - 中文测试";
    const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, expected.data(), int(expected.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(size_t(utf8Len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, expected.data(), int(expected.size()), utf8.data(), utf8Len, nullptr, nullptr);
    const int wLen = MultiByteToWideChar(acp, MB_ERR_INVALID_CHARS, utf8.data(), utf8Len, nullptr, 0);
    if (wLen <= 0)
        return;
    std::wstring mojibake(size_t(wLen), L'\0');
    if (MultiByteToWideChar(acp, MB_ERR_INVALID_CHARS, utf8.data(), utf8Len, mojibake.data(), wLen) != wLen)
        return;
    const int rtLen = WideCharToMultiByte(acp, WC_NO_BEST_FIT_CHARS, mojibake.data(), wLen, nullptr, 0, nullptr, nullptr);
    std::string rt(size_t(rtLen), '\0');
    BOOL usedDef = FALSE;
    if (rtLen == utf8Len && WideCharToMultiByte(acp, WC_NO_BEST_FIT_CHARS, mojibake.data(), wLen, rt.data(), rtLen, nullptr, &usedDef) == rtLen && !usedDef &&
        rt == utf8) {
        EXPECT_EQ(RepairMojibakeTip(mojibake), expected) << "UTF-8-as-ACP mojibake Chinese+English round-trip repaired";
    }
}

TEST(TrayMatchTest, OrderAndDedup)
{
    auto rWork = R(L"WorkBuddy", 0);
    auto result = Match({{L"Tencent WorkBuddy (Online)", false}}, {rWork});
    ASSERT_EQ(result.items.size(), 1u) << "delimited contains score 60 match";
    EXPECT_EQ(result.items[0].record, 0u) << "delimited contains score 60 match";
    EXPECT_EQ(result.items[0].method, Method::Name) << "delimited contains score 60 match";

    auto a = R(L"Alpha", 0), b = R(L"Beta", 1), c = R(L"Charlie", 2);
    result = Match({{L"Alpha", false}, {L"Custom Tip", false}, {L"Charlie", false}}, {a, b, c});
    ASSERT_EQ(result.items.size(), 3u) << "remainder Order after partial Name anchors";
    EXPECT_EQ(result.items[1].record, 1u) << "remainder Order after partial Name anchors";
    EXPECT_EQ(result.items[1].method, Method::Order) << "remainder Order after partial Name anchors";

    auto top = R(L"TopApp", 0, true);
    result = Match({{L"TopApp", false}, {L"X1", false}, {L"X2", false}}, {top, a, b});
    ASSERT_EQ(result.items.size(), 3u) << "remainder Order ignores cross-partition anchor";
    EXPECT_EQ(result.items[1].record, 1u) << "remainder Order ignores cross-partition anchor";
    EXPECT_EQ(result.items[2].record, 2u) << "remainder Order ignores cross-partition anchor";
    EXPECT_EQ(result.items[1].method, Method::Order) << "remainder Order ignores cross-partition anchor";

    auto wb = R(L"WorkBuddy", 0);
    wb.order = kNone;
    result = Match({{L"", false}}, {wb});
    ASSERT_EQ(result.items.size(), 1u) << "single empty button attaches single unmatched record instead of gray disc";
    EXPECT_EQ(result.items[0].button, 0u) << "single empty button attaches single unmatched record instead of gray disc";
    EXPECT_EQ(result.items[0].record, 0u) << "single empty button attaches single unmatched record instead of gray disc";

    std::vector<HostedEntry> hosted{
        {L"hwnd:1:1", L"c:\\vpn\\vpn.exe", L"VPN - Connected", L"VPN Client", L"VPN App", 1, true, 10},
        {L"hwnd:2:2", L"", L"NVIDIA Settings", L"", L"", 2, true},
        {L"hwnd:3:3", L"c:\\app\\workbuddy.exe", L"", L"WorkBuddy", L"Tencent WorkBuddy", 3, true},
    };
    std::vector<ExplorerEntry> explorer{
        {L"uid:10:1:1", L"c:\\vpn\\vpn.exe", L"VPN - Connected", true},
        {L"uid:10:9:9", L"c:\\vpn\\vpn.exe", L"VPN - Idle", true},
        {L"guid:{11111111-1111-1111-1111-111111111111}", L"c:\\vpn\\vpn.exe", L"VPN Helper", true},
        {L"uid:20:2:2", L"c:\\nvidia\\nv.exe", L"NVIDIA Settings - GPU", true},
        {L"", L"", L"WorkBuddy - Online", false},
        {L"", L"", L"Tencent WorkBuddy - Status", false},
        {L"", L"", L"", false},
        {L"guid:{22222222-2222-2222-2222-222222222222}", L"c:\\other\\other.exe", L"Other", true},
    };
    const auto merged = MergeHostedIcons(hosted, explorer);
    EXPECT_EQ(merged.hostedFallback[0], 0u) << "hosted VPN paired by uid";
    EXPECT_EQ(merged.hostedFallback[1], 3u) << "elevated empty-exe hosted paired by delimited-prefix tip";
    EXPECT_EQ(merged.hostedFallback[2], 4u) << "empty-exe explorer paired against hosted fallbackTip";
    ASSERT_EQ(merged.extraExplorer.size(), 2u)
        << "suppresses duplicate VPN uid, ghost empty tip, productName gray disc, and keeps distinct unpaired GUID and unrelated app";
    EXPECT_EQ(merged.extraExplorer[0], 2u)
        << "suppresses duplicate VPN uid, ghost empty tip, productName gray disc, and keeps distinct unpaired GUID and unrelated app";
    EXPECT_EQ(merged.extraExplorer[1], 7u)
        << "suppresses duplicate VPN uid, ghost empty tip, productName gray disc, and keeps distinct unpaired GUID and unrelated app";
}

TEST(TrayMatchTest, AttachRemainingAndMultiInstance)
{
    auto r1 = R(L"DupApp", kNone);
    r1.id = L"r1";
    r1.identity = L"uid:10:1:0";
    r1.bounds = {10, 10, 30, 30};
    auto r2 = R(L"DupApp", kNone);
    r2.id = L"r2";
    r2.identity = L"uid:20:2:0";
    r2.bounds = {40, 40, 60, 60};

    auto res = Match({{L"DupApp", false}}, {r1, r2});
    ASSERT_EQ(res.items.size(), 3u) << "AttachRemaining refuses to match when two unused live records tie on one button";
    EXPECT_EQ(res.items[0].button, 0u) << "AttachRemaining refuses to match when two unused live records tie on one button";
    EXPECT_EQ(res.items[0].record, kNone) << "AttachRemaining refuses to match when two unused live records tie on one button";
    EXPECT_EQ(res.items[1].method, Method::Record) << "AttachRemaining refuses to match when two unused live records tie on one button";
    EXPECT_EQ(res.items[2].method, Method::Record) << "AttachRemaining refuses to match when two unused live records tie on one button";

    res = Match({{L"Geom", false, r1.bounds}, {L"DupApp", false}, {L"DupApp", true}}, {r1, r2});
    ASSERT_EQ(res.items.size(), 3u) << "AttachRemaining matches remaining record once tying peer is already used";
    EXPECT_EQ(res.items[0].record, 0u) << "AttachRemaining matches remaining record once tying peer is already used";
    EXPECT_EQ(res.items[0].method, Method::Geometry) << "AttachRemaining matches remaining record once tying peer is already used";
    EXPECT_EQ(res.items[1].record, 1u) << "AttachRemaining matches remaining record once tying peer is already used";
    EXPECT_EQ(res.items[1].method, Method::Name) << "AttachRemaining matches remaining record once tying peer is already used";
    EXPECT_EQ(res.items[2].record, kNone) << "AttachRemaining matches remaining record once tying peer is already used";

    auto rTop = r1;
    rTop.promoted = true;
    res = Match({{L"DupApp", true}, {L"Other", false}}, {rTop, r2});
    ASSERT_FALSE(res.items.empty()) << "AttachRemaining matches unique record in same promoted partition";
    EXPECT_EQ(res.items[0].record, 0u) << "AttachRemaining matches unique record in same promoted partition";
    EXPECT_EQ(res.items[0].method, Method::Name) << "AttachRemaining matches unique record in same promoted partition";

    const std::wstring multiExe = L"c:\\app\\multi.exe";
    std::vector<HostedEntry> hostedHwnd{
        {L"hwnd:0000000000001000:0", multiExe, L"", L"", L"", 0, true, 100},
        {L"hwnd:0000000000002000:0", multiExe, L"", L"", L"", 0, true, 200},
    };
    std::vector<ExplorerEntry> explorerHwnd{
        {L"uid:200:8192:0", multiExe, L"Instance B", true},
        {L"uid:100:4096:0", multiExe, L"Instance A", true},
    };
    const auto mergedHwnd = MergeHostedIcons(hostedHwnd, explorerHwnd);
    EXPECT_EQ(mergedHwnd.hostedFallback[0], 1u) << "MergeHostedIcons pairs same-exe uID=0 instances by exact (hwnd, uid) in Tier 0";
    EXPECT_EQ(mergedHwnd.hostedFallback[1], 0u) << "MergeHostedIcons pairs same-exe uID=0 instances by exact (hwnd, uid) in Tier 0";
    EXPECT_TRUE(mergedHwnd.extraExplorer.empty()) << "MergeHostedIcons pairs same-exe uID=0 instances by exact (hwnd, uid) in Tier 0";

    std::vector<HostedEntry> hostedTip{
        {L"hwnd:100:0", multiExe, L"Alpha Profile", L"", L"", 0, true, 100},
        {L"hwnd:200:0", multiExe, L"Beta Profile", L"", L"", 0, true, 200},
    };
    std::vector<ExplorerEntry> explorerTip{
        {L"uid:200:999:0", multiExe, L"Beta Profile", true},
        {L"uid:100:888:0", multiExe, L"Alpha Profile", true},
    };
    const auto mergedTip = MergeHostedIcons(hostedTip, explorerTip);
    EXPECT_EQ(mergedTip.hostedFallback[0], 1u) << "MergeHostedIcons defers colliding bare uid to Tier 2 tooltip match";
    EXPECT_EQ(mergedTip.hostedFallback[1], 0u) << "MergeHostedIcons defers colliding bare uid to Tier 2 tooltip match";
    EXPECT_TRUE(mergedTip.extraExplorer.empty()) << "MergeHostedIcons defers colliding bare uid to Tier 2 tooltip match";

    std::vector<HostedEntry> hostedPartial{
        {L"hwnd:1000:0", multiExe, L"Other Tip", L"", L"", 0, true, 100},
        {L"hwnd:200:0", multiExe, L"Remaining", L"", L"", 0, true, 200},
    };
    std::vector<ExplorerEntry> explorerPartial{
        {L"uid:200:999:0", multiExe, L"Different Tip", true},
        {L"uid:100:4096:0", multiExe, L"Alpha", true},
    };
    const auto mergedPartial = MergeHostedIcons(hostedPartial, explorerPartial);
    EXPECT_EQ(mergedPartial.hostedFallback[0], 1u) << "MergeHostedIcons allows Tier 1 bare uid once prior tiers leave a unique unpaired uid";
    EXPECT_EQ(mergedPartial.hostedFallback[1], 0u) << "MergeHostedIcons allows Tier 1 bare uid once prior tiers leave a unique unpaired uid";

    const std::wstring clientExe = L"c:\\app\\client.exe";
    std::vector<HostedEntry> hostedPid{
        {L"hwnd:1000:1", clientExe, L"Client A", L"", L"", 1, true, 100},
    };
    std::vector<ExplorerEntry> explorerPid{
        {L"uid:100:4096:1", clientExe, L"Client A", true},
        {L"uid:100:4096:2", clientExe, L"Client A Extra", true},
        {L"uid:200:8192:1", clientExe, L"Client B", true},
        {L"", clientExe, L"Legacy Ghost", true},
    };
    const auto mergedPid = MergeHostedIcons(hostedPid, explorerPid);
    EXPECT_EQ(mergedPid.hostedFallback[0], 0u)
        << "MergeHostedIcons preserves distinct-PID uid icon of same exe while suppressing same-PID and pid=0 duplicates";
    ASSERT_EQ(mergedPid.extraExplorer.size(), 1u)
        << "MergeHostedIcons preserves distinct-PID uid icon of same exe while suppressing same-PID and pid=0 duplicates";
    EXPECT_EQ(mergedPid.extraExplorer[0], 2u) << "MergeHostedIcons preserves distinct-PID uid icon of same exe while suppressing same-PID and pid=0 duplicates";
}

TEST(TrayMatchTest, ElevatedGuidAndConcatenatedTips)
{
    std::vector<HostedEntry> hostedGuid{
        {L"guid:{AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE}", L"", L"Elevated Service", L"", L"", 0, false, 0},
        {L"uid:1:2:3", L"", L"Should Not Match Non-Guid", L"", L"", 3, true, 1},
    };
    std::vector<ExplorerEntry> explorerGuid{
        {L"guid:{AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE}", L"c:\\svc\\svc.exe", L"Different Tip", true},
        {L"uid:1:2:3", L"c:\\other\\other.exe", L"Other", true},
        {L"guid:{99999999-9999-9999-9999-999999999999}", L"", L"Unmatched Guid", true},
    };
    const auto mergedGuid = MergeHostedIcons(hostedGuid, explorerGuid);
    EXPECT_EQ(mergedGuid.hostedFallback[0], 0u) << "T1: empty-exe guid: hosted matches Explorer guid: record in Tier 0";
    EXPECT_EQ(mergedGuid.hostedFallback[1], kNone) << "T1: non-guid recordId still requires sameExe in Tier 0";
    ASSERT_EQ(mergedGuid.extraExplorer.size(), 2u) << "T1: guid: dedup suppresses matched guid: without false-suppressing unrelated icons";
    EXPECT_EQ(mergedGuid.extraExplorer[0], 1u) << "T1: guid: dedup suppresses matched guid: without false-suppressing unrelated icons";
    EXPECT_EQ(mergedGuid.extraExplorer[1], 2u) << "T1: guid: dedup suppresses matched guid: without false-suppressing unrelated icons";

    std::vector<HostedEntry> hostedSeg{
        {L"hwnd:10:1", L"c:\\windows\\system32\\securityhealthsystray.exe", L"Windows 安全中心", L"", L"", 1, true, 10},
        {L"hwnd:20:1", L"", L"OpenVPN", L"", L"", 1, true, 20},
    };
    std::vector<ExplorerEntry> explorerSeg{
        {L"", L"", L"系统托盘；Windows 安全中心。无需操作", false},
        {L"", L"", L"Tray - OpenVPN; Connected", false},
    };
    const auto mergedSeg = MergeHostedIcons(hostedSeg, explorerSeg);
    EXPECT_EQ(mergedSeg.hostedFallback[0], 0u) << "T2: Win11 concatenated multi-segment tooltips pair and claim unknown in Tier 5";
    EXPECT_EQ(mergedSeg.hostedFallback[1], 1u) << "T2: Win11 concatenated multi-segment tooltips pair and claim unknown in Tier 5";
    EXPECT_TRUE(mergedSeg.extraExplorer.empty()) << "T2: Win11 concatenated multi-segment tooltips pair and claim unknown in Tier 5";

    const auto mergedShort =
        MergeHostedIcons({{L"hwnd:1:1", L"", L"Open", L"", L"", 1, true, 1}}, {{L"", L"c:\\other\\other.exe", L"Tray - Open; Ready", false}});
    EXPECT_EQ(mergedShort.hostedFallback[0], kNone) << "T2: empty-exe short 4-char ASCII tip does not mispair in Tier 5";

    std::vector<HostedEntry> hostedCode{
        {L"hwnd:100:1", L"c:\\apps\\code.exe", L"VS Code", L"", L"Code", 1, true, 100},
    };
    std::vector<ExplorerEntry> explorerCode{
        {L"uid:100:100:1", L"c:\\apps\\code.exe", L"VS Code", true},
        {L"", L"", L"QR Code Generator", false},
    };
    const auto mergedCode = MergeHostedIcons(hostedCode, explorerCode);
    EXPECT_EQ(mergedCode.hostedFallback[0], 0u) << "T2 negative: code.exe does not falsely claim unrelated 'QR Code Generator' button";
    ASSERT_EQ(mergedCode.extraExplorer.size(), 1u) << "T2 negative: code.exe does not falsely claim unrelated 'QR Code Generator' button";
    EXPECT_EQ(mergedCode.extraExplorer[0], 1u) << "T2 negative: code.exe does not falsely claim unrelated 'QR Code Generator' button";

    Record secRec;
    secRec.id = L"sec";
    secRec.exe = L"c:\\windows\\system32\\securityhealthsystray.exe";
    secRec.identity = L"guid:{BA82E2DC-F405-47AD-B032-CF0FAA0E3933}";
    secRec.live = true;
    secRec.order = 0;
    secRec.names = {L"", L"Windows Security notification icon", L"Windows Security", L"SecurityHealthSystray", L"Windows 安全中心", L"Windows Security"};
    secRec.firstTitle = secRec.names.size();
    const auto secMatch = Match({{L"系统状态；Windows 安全中心。无需操作", false}}, {secRec});
    ASSERT_EQ(secMatch.items.size(), 1u) << "T5: KnownShellTray Windows Security alias matches concatenated UIA tooltip";
    EXPECT_EQ(secMatch.items[0].record, 0u) << "T5: KnownShellTray Windows Security alias matches concatenated UIA tooltip";
    EXPECT_EQ(secMatch.items[0].method, Method::Name) << "T5: KnownShellTray Windows Security alias matches concatenated UIA tooltip";
}

TEST(TrayMatchTest, NvidiaContainerIcons)
{
    const auto dm = KnownShellTray(L"{7120A42D-CB02-4A51-B3B5-58E36E8B14E1}");
    const auto dmLegacy = KnownShellTray(L"guid:{d68540cc-e0d8-4298-b55c-e6e324121f77}");
    const auto gpu = KnownShellTray(L"guid:{d36b22a6-995e-4340-8339-3de08c6840df}");
    if (!dm || !dmLegacy) {
        ADD_FAILURE() << "KnownShellTray maps NVIDIA Manage Display Mode GUIDs";
        return;
    }
    EXPECT_EQ(dm->iconDll, nullptr) << "KnownShellTray maps NVIDIA Manage Display Mode GUIDs";
    EXPECT_EQ(dm->aliases, dmLegacy->aliases) << "KnownShellTray maps NVIDIA Manage Display Mode GUIDs";
    EXPECT_EQ(dm->aliases.front(), L"管理显示模式") << "KnownShellTray maps NVIDIA Manage Display Mode GUIDs";
    if (!gpu) {
        ADD_FAILURE() << "KnownShellTray maps NVIDIA GPU Activity GUID";
        return;
    }
    EXPECT_EQ(gpu->iconDll, nullptr) << "KnownShellTray maps NVIDIA GPU Activity GUID";
    EXPECT_EQ(gpu->aliases.front(), L"NVIDIA GPU 活动") << "KnownShellTray maps NVIDIA GPU Activity GUID";

    auto makeNvRecord = [](const std::wstring& id, const std::wstring& exe, const std::wstring& tip, const std::wstring& identity, size_t order) {
        Record r;
        r.id = id;
        r.exe = exe;
        r.tip = tip;
        r.identity = identity;
        r.live = true;
        r.order = order;
        r.names = {tip, L"NVIDIA Container", L"NVIDIA Container", L"nvcontainer"};
        if (const auto known = KnownShellTray(identity))
            r.names.insert(r.names.end(), known->aliases.begin(), known->aliases.end());
        r.firstTitle = r.names.size();
        return r;
    };
    const Record settings =
        makeNvRecord(L"16133554932753985167", L"c:\\windows\\system32\\driverstore\\nvdisplay.container.exe", L"NVIDIA 设置", L"uid:4560:1234:1051", 94);
    const Record displayMode = makeNvRecord(L"4834343228493306829", L"c:\\program files\\nvidia corporation\\nvcontainer\\nvcontainer.exe", L"",
                                            L"guid:{7120A42D-CB02-4A51-B3B5-58E36E8B14E1}", 100);
    const Record gpuActivity = makeNvRecord(L"13289861806036237432", L"c:\\program files\\nvidia corporation\\nvcontainer\\nvcontainer.exe", L"",
                                            L"guid:{D36B22A6-995E-4340-8339-3DE08C6840DF}", 114);
    EXPECT_EQ(FallbackRecordTip(displayMode), L"管理显示模式") << "FallbackRecordTip uses Manage Display Mode alias instead of NVIDIA Container";
    EXPECT_EQ(FallbackRecordTip(gpuActivity), L"NVIDIA GPU 活动") << "FallbackRecordTip uses GPU Activity alias instead of NVIDIA Container";

    const auto zh = Match(
        {
            {L"NVIDIA 设置", false},
            {L"管理显示模式", false},
            {L"NVIDIA GeForce RTX 4060 Laptop GPU（0 个显示器，3 个程序）  NVIDIA GeForce RTX 4060 Laptop GPU（0 个显示器，17 个程序）", false},
        },
        {settings, displayMode, gpuActivity});
    ASSERT_EQ(zh.items.size(), 3u) << "all 3 Chinese NVIDIA tray buttons pair with their live records with zero duplicate ghosts";
    EXPECT_EQ(zh.items[0].record, 0u) << "all 3 Chinese NVIDIA tray buttons pair with their live records with zero duplicate ghosts";
    EXPECT_EQ(zh.items[1].record, 1u) << "all 3 Chinese NVIDIA tray buttons pair with their live records with zero duplicate ghosts";
    EXPECT_EQ(zh.items[2].record, 2u) << "all 3 Chinese NVIDIA tray buttons pair with their live records with zero duplicate ghosts";
    EXPECT_EQ(zh.items[0].method, Method::Name) << "all 3 Chinese NVIDIA tray buttons pair with their live records with zero duplicate ghosts";
    EXPECT_EQ(zh.items[1].method, Method::Name) << "all 3 Chinese NVIDIA tray buttons pair with their live records with zero duplicate ghosts";
    EXPECT_EQ(zh.items[2].method, Method::Name) << "all 3 Chinese NVIDIA tray buttons pair with their live records with zero duplicate ghosts";

    Record enSettings = settings;
    enSettings.tip = L"NVIDIA Settings";
    enSettings.names[0] = L"NVIDIA Settings";
    const auto en = Match(
        {
            {L"NVIDIA Settings", false},
            {L"Manage Display Mode", false},
            {L"NVIDIA RTX A2000 (1 display, 2 programs)", false},
        },
        {enSettings, displayMode, gpuActivity});
    ASSERT_EQ(en.items.size(), 3u) << "English NVIDIA tray buttons match cleanly without colliding with NVIDIA Settings";
    EXPECT_EQ(en.items[0].record, 0u) << "English NVIDIA tray buttons match cleanly without colliding with NVIDIA Settings";
    EXPECT_EQ(en.items[1].record, 1u) << "English NVIDIA tray buttons match cleanly without colliding with NVIDIA Settings";
    EXPECT_EQ(en.items[2].record, 2u) << "English NVIDIA tray buttons match cleanly without colliding with NVIDIA Settings";
    EXPECT_EQ(en.items[0].method, Method::Name) << "English NVIDIA tray buttons match cleanly without colliding with NVIDIA Settings";
    EXPECT_EQ(en.items[1].method, Method::Name) << "English NVIDIA tray buttons match cleanly without colliding with NVIDIA Settings";
    EXPECT_EQ(en.items[2].method, Method::Name) << "English NVIDIA tray buttons match cleanly without colliding with NVIDIA Settings";
}

TEST(TrayMatchTest, HostedTargetVsFallbackSeparation)
{
    // Strict Tier 0/1/2 matches grant hostedTarget when identity fields (GUID or non-zero PID/HWND/UID) agree;
    // conflicting HWND, Tier 3..6, and FallbackHostedMatch only populate hostedFallback.
    const std::vector<HostedEntry> hosted{
        {L"guid:{AAAAAAAA-1111-2222-3333-444444444444}", L"c:\\app\\strict_guid.exe", L"Strict GUID", L"", L"", 0, false, 10},
        {L"hwnd:100:1", L"c:\\app\\strict_uid.exe", L"Alpha", L"", L"", 1, true, 20},
        {L"hwnd:6f:11", L"c:\\app\\matched_uid.exe", L"Matched Hwnd", L"", L"", 11, true, 21},
        {L"hwnd:200:2", L"c:\\app\\mismatch.exe", L"Mismatch", L"", L"", 2, true, 30},
        {L"hwnd:300:3", L"", L"Elevated Tip", L"", L"", 3, true, 40},
        {L"hwnd:400:4", L"c:\\app\\shared.exe", L"Primary Icon", L"", L"", 4, true, 50},
        {L"hwnd:500:5", L"c:\\app\\shared.exe", L"Secondary Icon", L"", L"", 5, true, 50},
    };
    const std::vector<ExplorerEntry> explorer{
        {L"guid:{AAAAAAAA-1111-2222-3333-444444444444}", L"c:\\app\\strict_guid.exe", L"Different Tip", true},
        {L"uid:20:999:1", L"c:\\app\\strict_uid.exe", L"Different Alpha", true},
        {L"uid:21:111:11", L"c:\\app\\matched_uid.exe", L"Different Hwnd Tip", true},
        {L"uid:30:888:99", L"c:\\app\\mismatch.exe", L"Mismatch", true},
        {L"uid:40:777:3", L"c:\\app\\elevated.exe", L"Elevated Tip", true},
        {L"uid:50:666:9", L"c:\\app\\shared.exe", L"Shared Explorer Tip", true},
    };
    const auto merged = MergeHostedIcons(hosted, explorer);
    EXPECT_EQ(merged.hostedFallback[0], 0u) << "Tier 0 GUID match sets both hostedFallback and hostedTarget";
    EXPECT_EQ(merged.hostedTarget[0], 0u) << "Tier 0 GUID match sets both hostedFallback and hostedTarget";
    EXPECT_EQ(merged.hostedFallback[1], 1u) << "Tier 1 unique uid with conflicting HWND keeps hostedFallback but rejects hostedTarget";
    EXPECT_EQ(merged.hostedTarget[1], kNone) << "Tier 1 unique uid with conflicting HWND keeps hostedFallback but rejects hostedTarget";
    EXPECT_EQ(merged.hostedFallback[2], 2u) << "Tier 1 unique same-exe uid match with agreeing HWND sets both hostedFallback and hostedTarget";
    EXPECT_EQ(merged.hostedTarget[2], 2u) << "Tier 1 unique same-exe uid match with agreeing HWND sets both hostedFallback and hostedTarget";
    EXPECT_EQ(merged.hostedFallback[3], 3u) << "Tier 2 tip match with conflicting uid keeps hostedFallback but rejects hostedTarget";
    EXPECT_EQ(merged.hostedTarget[3], kNone) << "Tier 2 tip match with conflicting uid keeps hostedFallback but rejects hostedTarget";
    EXPECT_EQ(merged.hostedFallback[4], 4u) << "Tier 3 empty-exe tip match borrows hostedFallback without granting hostedTarget";
    EXPECT_EQ(merged.hostedTarget[4], kNone) << "Tier 3 empty-exe tip match borrows hostedFallback without granting hostedTarget";
    EXPECT_EQ(merged.hostedFallback[5], 5u) << "Tier 6 same-exe fallback borrows hostedFallback without granting hostedTarget";
    EXPECT_EQ(merged.hostedTarget[5], kNone) << "Tier 6 same-exe fallback borrows hostedFallback without granting hostedTarget";
    EXPECT_EQ(merged.hostedFallback[6], 5u) << "shared FallbackHostedMatch borrows hostedFallback without granting hostedTarget";
    EXPECT_EQ(merged.hostedTarget[6], kNone) << "shared FallbackHostedMatch borrows hostedFallback without granting hostedTarget";
    EXPECT_TRUE(merged.extraExplorer.empty()) << "matched/suppressed explorer entries leave no extras";

    // Two tray windows in one process using the same uID=1 on incomplete sides never grant cross-window hostedTarget.
    const auto crossHwnd = MergeHostedIcons({{L"hwnd:100:1", L"c:\\app\\dual.exe", L"Account A", L"", L"", 1, true, 70}},
                                            {{L"uid:70:200:1", L"c:\\app\\dual.exe", L"Account B", true}});
    EXPECT_EQ(crossHwnd.hostedFallback[0], 0u) << "two tray windows in same exe with same uID never grant cross-window hostedTarget";
    EXPECT_EQ(crossHwnd.hostedTarget[0], kNone) << "two tray windows in same exe with same uID never grant cross-window hostedTarget";

    // A hwnd: hosted icon paired with a guid: Explorer record in Tier 2 must not claim hostedTarget.
    const auto guidOnly = MergeHostedIcons({{L"hwnd:10:1", L"c:\\app\\x.exe", L"X Tip", L"", L"", 1, true, 10}},
                                           {{L"guid:{BBBBBBBB-1111-2222-3333-444444444444}", L"c:\\app\\x.exe", L"X Tip", true}});
    EXPECT_EQ(guidOnly.hostedFallback[0], 0u) << "hwnd hosted icon paired to guid Explorer entry in Tier 2 never grants hostedTarget";
    EXPECT_EQ(guidOnly.hostedTarget[0], kNone) << "hwnd hosted icon paired to guid Explorer entry in Tier 2 never grants hostedTarget";
}

TEST(TrayMatchTest, NoticeMatchingTrustAndPackageFamily)
{
    atrium::Notice n;
    n.source = L"windows";
    n.app = L"Mail";
    n.appId = L"Contoso.Mail_vnfbjjvc1q4p6!App";
    n.action = L"app:Contoso.Mail_vnfbjjvc1q4p6!App";

    atrium::TrayIcon byFamily;
    byFamily.exe = L"c:\\program files\\contoso\\helper.exe";
    byFamily.packageFamily = L"contoso.mail_vnfbjjvc1q4p6";
    byFamily.trustedIdentity = true;
    EXPECT_TRUE(atrium::TrayIconMatchesNotice(byFamily, n)) << "TrayIconMatchesNotice matches explicit icon.packageFamily";

    atrium::TrayIcon wrongFamily = byFamily;
    wrongFamily.packageFamily = L"other.mail_aaaaaaaaaaaaa";
    EXPECT_FALSE(atrium::TrayIconMatchesNotice(wrongFamily, n)) << "TrayIconMatchesNotice rejects mismatched icon.packageFamily";

    atrium::TrayIcon borrowedDisplayFb;
    borrowedDisplayFb.exe = L"c:\\program files\\windowsapps\\contoso.mail_1.0_x64__vnfbjjvc1q4p6\\mail.exe";
    borrowedDisplayFb.trustedIdentity = false;
    EXPECT_FALSE(atrium::TrayIconMatchesNotice(borrowedDisplayFb, n))
        << "TrayIconMatchesNotice does not match borrowed display-fallback exe or WindowsApps family when trustedIdentity == false";

    atrium::TrayIcon trustedSameExe = borrowedDisplayFb;
    trustedSameExe.trustedIdentity = true;
    EXPECT_TRUE(atrium::TrayIconMatchesNotice(trustedSameExe, n)) << "TrayIconMatchesNotice matches WindowsApps exe when trustedIdentity == true";

    atrium::Notice hostNotice = n;
    hostNotice.trayHostKey = L"hwnd:42:1";
    borrowedDisplayFb.hostKey = L"hwnd:42:1";
    EXPECT_TRUE(atrium::TrayIconMatchesNotice(borrowedDisplayFb, hostNotice))
        << "TrayIconMatchesNotice still allows explicit trayHostKey match when trustedIdentity == false";
}

TEST(TrayMatchTest, Stage3PrivilegeRecoveryArtworkAndIdentity)
{
    using atrium::PrivilegeMode;
    using atrium::tray_detail::AllowCoreRecordAppIconResolve;
    using atrium::tray_detail::DequeueOrRecoveryRefresh;
    using atrium::tray_detail::ResolveRecordArtworkForPrivilege;

    // P1-2: Block core registry ResolveRecordAppIcon bypass in ElevatedSplit.
    EXPECT_FALSE(AllowCoreRecordAppIconResolve(false, PrivilegeMode::ElevatedSplit)) << "ElevatedSplit blocks core app-icon resolve";
    EXPECT_FALSE(AllowCoreRecordAppIconResolve(true, PrivilegeMode::Standard)) << "Active desktop agent blocks core app-icon resolve";
    EXPECT_TRUE(AllowCoreRecordAppIconResolve(false, PrivilegeMode::Standard)) << "Standard without agent allows core app-icon resolve";
    int resolveCalls = 0;
    auto countResolve = [&] {
        resolveCalls += 1;
        return true;
    };
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  false, [] { return false; }, countResolve),
              Artwork::Missing)
        << "PNG-less record in ElevatedSplit performs zero ResolveRecordAppIcon calls";
    EXPECT_EQ(resolveCalls, 0) << "PNG-less record in ElevatedSplit performs zero ResolveRecordAppIcon calls";
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  true, [] { return false; }, countResolve),
              Artwork::Application)
        << "PNG-less record when allowed resolves application artwork";
    EXPECT_EQ(resolveCalls, 1) << "PNG-less record when allowed resolves application artwork";
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  false, [] { return true; }, countResolve),
              Artwork::Snapshot)
        << "Valid PNG snapshot still resolves even when app-icon fallback is blocked";
    EXPECT_EQ(resolveCalls, 1) << "Valid PNG snapshot still resolves even when app-icon fallback is blocked";

    // P2-2: Reset Job on recovery timer wakeup after resolveMeta.
    struct MockJob {
        bool refresh = false;
        bool resolveMeta = false;
        std::vector<std::wstring> metaExes;
    };
    std::deque<MockJob> jobs;
    jobs.push_back({false, true, {L"c:\\app\\a.exe"}});
    auto retryAt = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    MockJob job;
    DequeueOrRecoveryRefresh(jobs, job, retryAt);
    EXPECT_TRUE(job.resolveMeta) << "DequeueOrRecoveryRefresh returns queued resolveMeta job";
    EXPECT_FALSE(job.refresh) << "DequeueOrRecoveryRefresh returns queued resolveMeta job";
    EXPECT_EQ(job.metaExes.size(), 1u) << "DequeueOrRecoveryRefresh returns queued resolveMeta job";
    DequeueOrRecoveryRefresh(jobs, job, retryAt);
    EXPECT_TRUE(job.refresh) << "DequeueOrRecoveryRefresh resets Job to clean refresh on recovery timer wakeup";
    EXPECT_FALSE(job.resolveMeta) << "DequeueOrRecoveryRefresh resets Job to clean refresh on recovery timer wakeup";
    EXPECT_TRUE(job.metaExes.empty()) << "DequeueOrRecoveryRefresh resets Job to clean refresh on recovery timer wakeup";
    EXPECT_EQ(retryAt, std::chrono::steady_clock::time_point::max()) << "DequeueOrRecoveryRefresh resets Job to clean refresh on recovery timer wakeup";
}

TEST(TrayMatchTest, HostedArtworkPriorityAndOwnerIdentity)
{
    using atrium::tray_detail::ChooseHostedArtwork;
    using atrium::tray_detail::HostedArtworkSource;

    // P2-3: Merge priority HostReal -> Explorer -> HostFallback -> None.
    EXPECT_EQ(ChooseHostedArtwork(true, false, true), HostedArtworkSource::HostReal) << "HostReal takes priority over Explorer";
    EXPECT_EQ(ChooseHostedArtwork(true, true, true), HostedArtworkSource::Explorer) << "Explorer real icon takes priority over HostFallback";
    EXPECT_EQ(ChooseHostedArtwork(true, true, false), HostedArtworkSource::HostFallback) << "HostFallback used when Explorer has no image";
    EXPECT_EQ(ChooseHostedArtwork(false, false, true), HostedArtworkSource::Explorer) << "Explorer used when host has no image";
    EXPECT_EQ(ChooseHostedArtwork(false, false, false), HostedArtworkSource::None) << "None when neither host nor Explorer has image";

    // P2-4: Owner identity backfill and invalidation.
    const HWND h1 = reinterpret_cast<HWND>(100), h2 = reinterpret_cast<HWND>(200);
    EXPECT_TRUE(atrium::tray::ShouldQueryHostOwnerIdentity(false, nullptr, 0, L"", h1, 10)) << "queries when icon is new";
    EXPECT_TRUE(atrium::tray::ShouldQueryHostOwnerIdentity(true, h1, 10, L"", h1, 10)) << "queries when existing icon has empty exe";
    EXPECT_TRUE(atrium::tray::ShouldQueryHostOwnerIdentity(true, h1, 10, L"a.exe", h2, 10)) << "queries when hwnd changed";
    EXPECT_TRUE(atrium::tray::ShouldQueryHostOwnerIdentity(true, h1, 10, L"a.exe", h1, 20)) << "queries when pid changed";
    EXPECT_FALSE(atrium::tray::ShouldQueryHostOwnerIdentity(true, h1, 10, L"a.exe", h1, 10)) << "skips query when hwnd, pid, and exe already match";

    HWND curHwnd = h1;
    DWORD curPid = 10;
    std::wstring curExe, curFam;
    atrium::tray::ApplyHostOwnerIdentity(curHwnd, curPid, curExe, curFam, h1, 10, true, 10, L"c:\\app\\a.exe", L"fam.a");
    EXPECT_EQ(curExe, L"c:\\app\\a.exe") << "backfills empty exe and packageFamily on matching hwnd/pid";
    EXPECT_EQ(curFam, L"fam.a") << "backfills empty exe and packageFamily on matching hwnd/pid";
    atrium::tray::ApplyHostOwnerIdentity(curHwnd, curPid, curExe, curFam, h2, 20, false, 0, L"", L"");
    EXPECT_EQ(curHwnd, h2) << "invalidates stale exe and packageFamily when hwnd/pid change";
    EXPECT_EQ(curPid, 20u) << "invalidates stale exe and packageFamily when hwnd/pid change";
    EXPECT_TRUE(curExe.empty()) << "invalidates stale exe and packageFamily when hwnd/pid change";
    EXPECT_TRUE(curFam.empty()) << "invalidates stale exe and packageFamily when hwnd/pid change";
    atrium::tray::ApplyHostOwnerIdentity(curHwnd, curPid, curExe, curFam, h2, 0, false, 0, L"", L"");
    EXPECT_EQ(curPid, 0u) << "clears pid and identity when effectivePid becomes 0";
    EXPECT_TRUE(curExe.empty()) << "clears pid and identity when effectivePid becomes 0";
    EXPECT_TRUE(curFam.empty()) << "clears pid and identity when effectivePid becomes 0";

    // Re-review P2-3: Same-GUID owner change without NIF_ICON clears previous owner's fallback image and version.
    atrium::HostIcon hostRec;
    hostRec.key = L"guid:{11111111-1111-1111-1111-111111111111}";
    hostRec.hwnd = h1;
    hostRec.pid = 10;
    hostRec.exe = L"c:\\old\\a.exe";
    hostRec.packageFamily = L"fam.old";
    hostRec.image = std::make_shared<const atrium::IconImage>(atrium::IconImage::FromBgra(2, 2, std::vector<uint8_t>(16, 0x55)));
    hostRec.imageVersion = 42;
    hostRec.imageIsFallback = true;
    hostRec.fallbackAttemptedKey = L"c:\\old\\a.exe\nfam.old";
    hostRec.version = NOTIFYICON_VERSION_4;
    hostRec.versionExplicit = true;
    hostRec.showTip = true;
    atrium::tray::ApplyHostOwnerAndResetStaleArtwork(hostRec, h2, 20, true, 20, L"c:\\new\\b.exe", L"fam.new");
    EXPECT_EQ(hostRec.hwnd, h2) << "same-GUID owner change clears stale fallback image, version, and attempted marker";
    EXPECT_EQ(hostRec.pid, 20u) << "same-GUID owner change clears stale fallback image, version, and attempted marker";
    EXPECT_EQ(hostRec.exe, L"c:\\new\\b.exe") << "same-GUID owner change clears stale fallback image, version, and attempted marker";
    EXPECT_FALSE(hostRec.image) << "same-GUID owner change clears stale fallback image, version, and attempted marker";
    EXPECT_EQ(hostRec.imageVersion, 0u) << "same-GUID owner change clears stale fallback image, version, and attempted marker";
    EXPECT_FALSE(hostRec.imageIsFallback) << "same-GUID owner change clears stale fallback image, version, and attempted marker";
    EXPECT_TRUE(hostRec.fallbackAttemptedKey.empty()) << "same-GUID owner change clears stale fallback image, version, and attempted marker";
    EXPECT_EQ(hostRec.version, 0u) << "same-GUID owner change clears stale protocol version";
    EXPECT_FALSE(hostRec.versionExplicit) << "same-GUID owner change clears explicit protocol version flag";
    EXPECT_FALSE(hostRec.showTip) << "same-GUID owner change clears stale showTip flag";
}

TEST(TrayMatchTest, FallbackArtworkQueueCapAndEvictionConvergence)
{
    // Re-review P2-4: 64-slot cap refills remaining static icons when slots free without extra NIM_MODIFY.
    std::map<std::wstring, atrium::HostIcon> pool;
    std::map<std::wstring, std::shared_ptr<const atrium::IconImage>> fbCache;
    std::unordered_set<std::wstring> fbInFlight;
    for (int i = 0; i < 65; ++i) {
        atrium::HostIcon ic;
        ic.key = L"hwnd:" + std::to_wstring(1000 + i) + L":1";
        ic.exe = L"c:\\apps\\app" + std::to_wstring(i) + L".exe";
        ic.pid = 5000 + DWORD(i);
        pool.emplace(ic.key, std::move(ic));
    }
    std::vector<atrium::tray::FallbackArtworkJob> queued;
    while (auto next = atrium::tray::PickNextFallbackArtworkJob(pool, fbCache, fbInFlight, 64))
        queued.push_back(std::move(*next));
    ASSERT_EQ(queued.size(), 64u) << "fallback queue caps active jobs at 64";
    EXPECT_EQ(fbInFlight.size(), 64u) << "fallback queue caps active jobs at 64";
    EXPECT_FALSE(atrium::tray::PickNextFallbackArtworkJob(pool, fbCache, fbInFlight, 64).has_value()) << "65th key waits while 64 slots are busy";
    fbInFlight.erase(queued.front().cacheKey);
    fbCache.emplace(queued.front().cacheKey, nullptr);
    const auto refill = atrium::tray::PickNextFallbackArtworkJob(pool, fbCache, fbInFlight, 64);
    if (!refill) {
        ADD_FAILURE() << "refill picks 65th static icon once a slot completes";
        return;
    }
    EXPECT_EQ(refill->exe, L"c:\\apps\\app64.exe") << "refill picks 65th static icon once a slot completes";

    // Re-review P2 (turn 01a227c4): 129 live failing keys converge with each attempted once despite 128-entry negative cache eviction.
    std::map<std::wstring, atrium::HostIcon> failPool;
    std::map<std::wstring, std::shared_ptr<const atrium::IconImage>> failCache;
    std::deque<std::wstring> failOrder;
    std::unordered_set<std::wstring> failInFlight;
    std::deque<atrium::tray::FallbackArtworkJob> activeJobs;
    for (int i = 0; i < 129; ++i) {
        atrium::HostIcon ic;
        ic.key = L"hwnd:" + std::to_wstring(2000 + i) + L":1";
        ic.exe = L"c:\\fail\\app" + std::to_wstring(i) + L".exe";
        ic.pid = 7000 + DWORD(i);
        failPool.emplace(ic.key, std::move(ic));
    }
    while (auto next = atrium::tray::PickNextFallbackArtworkJob(failPool, failCache, failInFlight, 64))
        activeJobs.push_back(std::move(*next));
    std::map<std::wstring, int> attempts;
    uint64_t nextImg = 0;
    size_t totalCompletions = 0;
    while (!activeJobs.empty() && totalCompletions < 200) {
        auto done = std::move(activeJobs.front());
        activeJobs.pop_front();
        ++totalCompletions;
        ++attempts[done.cacheKey];
        const std::shared_ptr<const atrium::IconImage> noImg;
        atrium::tray::CompleteFallbackArtworkJob(failPool, failCache, failOrder, failInFlight, 128, done, noImg, nextImg, 1ull << 62);
        while (auto next = atrium::tray::PickNextFallbackArtworkJob(failPool, failCache, failInFlight, 64))
            activeJobs.push_back(std::move(*next));
    }
    const bool allTriedOnce = totalCompletions == 129 && attempts.size() == 129 && std::ranges::all_of(attempts, [](const auto& kv) { return kv.second == 1; });
    EXPECT_TRUE(allTriedOnce) << "129 all-failing live keys each try once, drain inFlight, and settle cleanly even past 128 cache eviction";
    EXPECT_EQ(failCache.size(), 128u) << "129 all-failing live keys each try once, drain inFlight, and settle cleanly even past 128 cache eviction";
    EXPECT_TRUE(failInFlight.empty()) << "129 all-failing live keys each try once, drain inFlight, and settle cleanly even past 128 cache eviction";
    EXPECT_FALSE(atrium::tray::PickNextFallbackArtworkJob(failPool, failCache, failInFlight, 64).has_value())
        << "129 all-failing live keys each try once, drain inFlight, and settle cleanly even past 128 cache eviction";
}

TEST(TrayMatchTest, OverflowSupplementAndTitleRules)
{
    auto steam = R(L"Steam", 0, true), qq = R(L"QQ", 1), tailscale = R(L"Tailscale", 2);
    steam.bounds = {20, 20, 40, 40};
    std::vector<Record> rs{steam, qq, tailscale};
    auto result = Match({{L"Steam", true, steam.bounds}}, rs);
    ASSERT_EQ(result.items.size(), 3u) << "unopened overflow supplements live records";
    EXPECT_EQ(result.items[1].button, kNone) << "unopened overflow supplements live records";
    ASSERT_GE(result.sharedPlace.size(), 3u) << "different exe sharedPlace regression";
    EXPECT_TRUE(result.sharedPlace[1]) << "different exe sharedPlace regression";
    EXPECT_TRUE(result.sharedPlace[2]) << "different exe sharedPlace regression";
    result = Match({{L"Steam", true, steam.bounds}, {L"QQ", false}, {L"Tailscale", false}}, rs);
    ASSERT_EQ(result.items.size(), 3u) << "opened overflow has no duplicates";
    EXPECT_EQ(result.items[2].record, 2u) << "opened overflow has no duplicates";
    result = Match({{L"QQ", false}}, rs);
    EXPECT_EQ(result.items.size(), 3u) << "partial overflow still supplements missing identities";
    auto nvidia = R(L"NVIDIA", 0), second = nvidia;
    second.id = L"1";
    second.identity = L"uid:42:100:2";
    second.order = 1;
    result = Match({}, {nvidia, second});
    EXPECT_EQ(result.items.size(), 2u) << "same exe GUID and UID survive shared rectangle and identical names";
    ASSERT_FALSE(result.sharedPlace.empty()) << "same exe GUID and UID survive shared rectangle and identical names";
    EXPECT_TRUE(result.sharedPlace[0]) << "same exe GUID and UID survive shared rectangle and identical names";
    result = Match({{L"NVIDIA", false}, {L"NVIDIA", false}}, {nvidia, second});
    ASSERT_EQ(result.items.size(), 2u) << "same exe distinct icons use consistent full order";
    EXPECT_EQ(result.items[0].method, Method::Order) << "same exe distinct icons use consistent full order";
    auto old = qq;
    old.id = L"old";
    old.order = 100;
    result = Match({}, {old, qq});
    ASSERT_EQ(result.items.size(), 1u) << "re-registration aliases deduplicate by live identity";
    EXPECT_EQ(result.items[0].record, 1u) << "re-registration aliases deduplicate by live identity";
    ASSERT_FALSE(result.aliases.empty()) << "re-registration aliases deduplicate by live identity";
    EXPECT_EQ(result.aliases[0], 1u) << "re-registration aliases deduplicate by live identity";
    old.identity = L"guid:obsolete";
    old.live = false;
    result = Match({}, {old, qq});
    EXPECT_EQ(result.items.size(), 1u) << "dead registration never resurrects";
    qq.live = false;
    result = Match({{L"QQ", false}}, {qq});
    ASSERT_EQ(result.items.size(), 1u) << "stale tooltip cannot claim live UIA button";
    EXPECT_EQ(result.items[0].record, kNone) << "stale tooltip cannot claim live UIA button";
    result = Match({{L"Steam - 正在同步", false}}, {}, {{L"steam.exe", {L"Steam"}}});
    ASSERT_EQ(result.items.size(), 1u) << "Windows 10 running program fallback and changing tooltip";
    EXPECT_EQ(result.items[0].method, Method::Running) << "Windows 10 running program fallback and changing tooltip";
    result = Match({{L"", false}, {L"", false}}, {nvidia, second});
    ASSERT_EQ(result.items.size(), 2u) << "empty tooltip complete ordering";
    EXPECT_EQ(result.items[1].record, 1u) << "empty tooltip complete ordering";
    result = Match({{L"QQ", false}}, {}, {{L"a.exe", {L"QQ"}}, {L"b.exe", {L"QQ"}}});
    ASSERT_FALSE(result.items.empty()) << "ambiguous program name is not ownership";
    EXPECT_EQ(result.items[0].program, kNone) << "ambiguous program name is not ownership";
    result = Match({{L"Steam", false}}, {}, {{L"browser.exe", {L"Steam - website"}, 0}});
    ASSERT_FALSE(result.items.empty()) << "window title prefix cannot claim another app";
    EXPECT_EQ(result.items[0].program, kNone) << "window title prefix cannot claim another app";
    for (const auto& tip : {L"SteamVR", L"SteamHelper", L"QQMusic"}) {
        result = Match({{tip, false}}, {}, {{L"steam.exe", {L"Steam"}}, {L"qq.exe", {L"QQ"}}});
        ASSERT_FALSE(result.items.empty()) << "program prefix needs a real status delimiter";
        EXPECT_EQ(result.items[0].program, kNone) << "program prefix needs a real status delimiter";
    }
    result = Match({{L"STEAM：正在同步", false}}, {}, {{L"steam.exe", {L"Steam"}}});
    ASSERT_FALSE(result.items.empty()) << "localized status delimiter and case remain supported";
    EXPECT_EQ(result.items[0].program, 0u) << "localized status delimiter and case remain supported";
    auto unnamedOrder = R(L"Steam", kNone);
    result = Match({{L"SteamVR", false}}, {unnamedOrder});
    ASSERT_FALSE(result.items.empty()) << "registration name prefix also needs delimiter";
    EXPECT_EQ(result.items[0].record, kNone) << "registration name prefix also needs delimiter";
    auto a = R(L"Alpha", 0), b = R(L"Beta", 1);
    result = Match({{L"Beta", false}, {L"Alpha", false}}, {a, b});
    ASSERT_EQ(result.items.size(), 2u) << "names override obsolete order";
    EXPECT_EQ(result.items[0].record, 1u) << "names override obsolete order";
    result = Match({{L"Alpha", false}, {L"当前线路：香港", false}}, {a, b});
    ASSERT_EQ(result.items.size(), 2u) << "fully changed tooltip uses consistent complete order";
    EXPECT_EQ(result.items[1].method, Method::Order) << "fully changed tooltip uses consistent complete order";
    result = Match({{L"", false, a.bounds}}, {a, b});
    ASSERT_FALSE(result.items.empty()) << "shared rectangle never becomes unique after consumption";
    EXPECT_EQ(result.items[0].record, kNone) << "shared rectangle never becomes unique after consumption";
    EXPECT_EQ(Title(L" \r\n Steam \r\n status"), L"Steam") << "tooltip first line";
}

TEST(TrayMatchTest, DockSkipsDeadOwnersAndButtonlessPackageRecords)
{
    const std::wstring exe = L"c:\\apps\\client.exe";
    std::vector<atrium::TrayIcon> icons(1);
    auto& icon = icons.front();
    icon.exe = exe;
    const auto selected = [&] { return atrium::tray_detail::SelectOpenExistingIcon(icons, exe, 0); };
    HWND owner = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    ASSERT_NE(owner, nullptr);
    icon.recordId = L"uid:" + std::to_wstring(GetCurrentProcessId()) + L":" + std::to_wstring(reinterpret_cast<uintptr_t>(owner)) + L":3";
    EXPECT_EQ(selected(), &icon);
    icon.hostKey = L"hosted";
    icon.hostWindow = owner;
    icon.pid = GetCurrentProcessId();
    EXPECT_EQ(selected(), &icon);
    EXPECT_TRUE(DestroyWindow(owner));
    EXPECT_EQ(selected(), nullptr);
    icon.hostKey.clear();
    icon.hostWindow = nullptr;
    EXPECT_EQ(selected(), nullptr);

    icon.recordId = L"guid:{7120A42D-CB02-4A51-B3B5-58E36E8B14E1}";
    icon.fromRecord = true;
    EXPECT_EQ(selected(), &icon);
    icon.packageFamily = L"client_123";
    EXPECT_EQ(selected(), nullptr);
    icon.fromRecord = false;
    EXPECT_EQ(selected(), &icon);
    icon.fromRecord = true;
    icon.hostKey = icon.recordId;
    EXPECT_EQ(selected(), &icon);
}

TEST(TrayMatchTest, SelectOpenExistingIconStrictPid)
{
    atrium::TrayIcon b;
    b.exe = L"C:\\WeChat\\WeChat.exe";
    b.pid = 200;
    b.trustedIdentity = true;
    b.flashing = true;

    std::vector<atrium::TrayIcon> icons{b};
    EXPECT_EQ(atrium::tray_detail::SelectOpenExistingIcon(icons, L"c:\\wechat\\wechat.exe", 100, false), nullptr);
    EXPECT_EQ(atrium::tray_detail::SelectOpenExistingIcon(icons, L"c:\\wechat\\wechat.exe", 100, true), icons.data());

    atrium::TrayIcon a;
    a.exe = L"C:\\WeChat\\WeChat.exe";
    a.pid = 100;
    a.trustedIdentity = true;
    a.flashing = false;
    icons.push_back(a);

    const atrium::TrayIcon* strictPicked = atrium::tray_detail::SelectOpenExistingIcon(icons, L"c:\\wechat\\wechat.exe", 100, false);
    ASSERT_NE(strictPicked, nullptr);
    EXPECT_EQ(strictPicked->pid, 100u);

    icons.back().fromRecord = true;
    a.hostKey = L"uid:100:120:1";
    icons.push_back(a);
    EXPECT_EQ(atrium::tray_detail::SelectOpenExistingIcon(icons, L"c:\\wechat\\wechat.exe", 100, false), &icons.back());
    EXPECT_EQ(atrium::tray_detail::SelectOpenExistingIcon(icons, L"c:\\wechat\\wechat.exe", 0), &icons.front());
}

TEST(TrayMatchTest, CallbackZeroHostedIconDoesNotShadowExplorer)
{
    atrium::HostIcon hostIcon;
    hostIcon.key = L"hwnd:0000000000001234:1";
    hostIcon.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234));
    hostIcon.uid = 1;
    hostIcon.callback = 0; // learned from NIM_MODIFY without NIF_MESSAGE
    hostIcon.exe = L"c:\\apps\\chat.exe";
    hostIcon.pid = 4242;
    hostIcon.flashUntil = 999999;

    atrium::TrayIcon expIcon;
    expIcon.exe = L"c:\\apps\\chat.exe";
    expIcon.tip = L"Chat";
    expIcon.recordId = L"uid:4242:4660:1";
    expIcon.shell = {900, 123456, 777};
    expIcon.runtimeId = {42, 1, 2};
    expIcon.promoted = true;
    expIcon.matchMethod = L"geometry";

    atrium::tray::HostedEntry entry{hostIcon.key, hostIcon.exe, L"Chat (Unread)", L"", L"", 1, true, 4242};
    std::map<std::wstring, size_t> order;
    std::map<uint64_t, std::pair<std::shared_ptr<const atrium::IconImage>, bool>> ink, newInk;
    const atrium::TrayIcon built = atrium::tray_detail::BuildHostedIcon(hostIcon, entry, &expIcon, &expIcon, order, ink, newInk, 1000);
    EXPECT_TRUE(built.hostKey.empty()) << "#317: callback==0 hosted icon must not route to SendHosted";
    EXPECT_EQ(built.shell, expIcon.shell) << "#317: callback==0 icon keeps Explorer ShellSession instead of kHostShell{1,1,1}";
    EXPECT_EQ(built.recordId, expIcon.recordId) << "#317: callback==0 icon keeps Explorer recordId";
    EXPECT_EQ(built.runtimeId, expIcon.runtimeId) << "#317: callback==0 icon keeps Explorer runtimeId";
    EXPECT_TRUE(built.flashing) << "#317: callback==0 icon still carries live flash state";
    EXPECT_EQ(built.tip, L"Chat (Unread)");
}

TEST(TrayMatchTest, ResolveRecordArtworkSafeFallbackInElevatedSplit)
{
    using atrium::tray_detail::ResolveRecordArtworkForPrivilege;

    // ElevatedSplit / DesktopAgent mode (allowAppIconResolve == false):
    // never calls COM/shell app-icon resolution, falls back to privilege-safe PE extractor.
    int appCalls = 0;
    int safeCalls = 0;
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  false, [] { return false; },
                  [&] {
                      ++appCalls;
                      return true;
                  },
                  [&] {
                      ++safeCalls;
                      return true;
                  }),
              Artwork::Application);
    EXPECT_EQ(appCalls, 0);
    EXPECT_EQ(safeCalls, 1);

    appCalls = 0;
    safeCalls = 0;
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  false, [] { return false; },
                  [&] {
                      ++appCalls;
                      return true;
                  },
                  [&] {
                      ++safeCalls;
                      return false;
                  }),
              Artwork::Missing);
    EXPECT_EQ(appCalls, 0);
    EXPECT_EQ(safeCalls, 1);

    // Snapshot present skips both COM and PE fallback.
    appCalls = 0;
    safeCalls = 0;
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  false, [] { return true; },
                  [&] {
                      ++appCalls;
                      return true;
                  },
                  [&] {
                      ++safeCalls;
                      return true;
                  }),
              Artwork::Snapshot);
    EXPECT_EQ(appCalls, 0);
    EXPECT_EQ(safeCalls, 0);

    // Allowed mode tries COM/shell app-icon first, only falling back to safe PE if it fails.
    appCalls = 0;
    safeCalls = 0;
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  true, [] { return false; },
                  [&] {
                      ++appCalls;
                      return true;
                  },
                  [&] {
                      ++safeCalls;
                      return true;
                  }),
              Artwork::Application);
    EXPECT_EQ(appCalls, 1);
    EXPECT_EQ(safeCalls, 0);

    appCalls = 0;
    safeCalls = 0;
    EXPECT_EQ(ResolveRecordArtworkForPrivilege(
                  true, [] { return false; },
                  [&] {
                      ++appCalls;
                      return false;
                  },
                  [&] {
                      ++safeCalls;
                      return true;
                  }),
              Artwork::Application);
    EXPECT_EQ(appCalls, 1);
    EXPECT_EQ(safeCalls, 1);
}

std::vector<BYTE> EncodeTestPng(UINT w, UINT h, uint8_t alpha)
{
    winrt::com_ptr<IWICImagingFactory> wic;
    winrt::com_ptr<IStream> stream;
    winrt::com_ptr<IWICBitmapEncoder> encoder;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wic.put()))) ||
        FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.put())) || FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) ||
        FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(frame.put(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)) || FAILED(frame->SetSize(w, h)))
        return {};
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt)))
        return {};
    std::vector<BYTE> row(size_t(w) * 4, 0);
    for (UINT x = 0; x < w; ++x) {
        row[size_t(x) * 4 + 0] = 240;
        row[size_t(x) * 4 + 1] = 128;
        row[size_t(x) * 4 + 2] = 64;
        row[size_t(x) * 4 + 3] = alpha;
    }
    for (UINT y = 0; y < h; ++y) {
        if (FAILED(frame->WritePixels(1, UINT(row.size()), UINT(row.size()), row.data())))
            return {};
    }
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit()))
        return {};
    STATSTG stat{};
    HGLOBAL mem = nullptr;
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(stream.get(), &mem)) || !mem)
        return {};
    const size_t size = size_t(stat.cbSize.QuadPart);
    const auto* ptr = static_cast<const BYTE*>(GlobalLock(mem));
    if (!ptr)
        return {};
    std::vector<BYTE> out(ptr, ptr + size);
    GlobalUnlock(mem);
    return out;
}

} // namespace

TEST(TrayMatchTest, DecodeIconSnapshotPngScalesOversizedAndRejectsInvalid)
{
    atrium::IconImage out;

    const auto smallPng = EncodeTestPng(32, 32, 255);
    ASSERT_FALSE(smallPng.empty());
    EXPECT_TRUE(atrium::tray_detail::DecodeIconSnapshotPng(smallPng, out));
    EXPECT_EQ(out.width, 32);
    EXPECT_EQ(out.height, 32);
    EXPECT_FALSE(out.Empty());

    const auto squareOversized = EncodeTestPng(600, 600, 255);
    ASSERT_FALSE(squareOversized.empty());
    EXPECT_TRUE(atrium::tray_detail::DecodeIconSnapshotPng(squareOversized, out));
    EXPECT_EQ(out.width, 256);
    EXPECT_EQ(out.height, 256);
    EXPECT_FALSE(out.Empty());

    const auto rectOversized = EncodeTestPng(1000, 500, 255);
    ASSERT_FALSE(rectOversized.empty());
    EXPECT_TRUE(atrium::tray_detail::DecodeIconSnapshotPng(rectOversized, out));
    EXPECT_EQ(out.width, 256);
    EXPECT_EQ(out.height, 128);
    EXPECT_FALSE(out.Empty());

    const auto transparent = EncodeTestPng(32, 32, 0);
    ASSERT_FALSE(transparent.empty());
    EXPECT_FALSE(atrium::tray_detail::DecodeIconSnapshotPng(transparent, out));

    const auto huge = EncodeTestPng(5000, 16, 255);
    ASSERT_FALSE(huge.empty());
    EXPECT_FALSE(atrium::tray_detail::DecodeIconSnapshotPng(huge, out));

    EXPECT_FALSE(atrium::tray_detail::DecodeIconSnapshotPng({}, out));
    const std::vector<BYTE> garbage = {0x89, 0x50, 0x4E, 0x47, 0x00, 0x01};
    EXPECT_FALSE(atrium::tray_detail::DecodeIconSnapshotPng(garbage, out));
}

TEST(TrayMatchTest, FiltersBuiltInWin11StatusPlaceholders)
{
    const std::wstring explorer = L"C:\\Windows\\explorer.exe";
    const std::wstring otherApp = L"C:\\Program Files\\Vendor\\app.exe";

    EXPECT_TRUE(IsBuiltInShellStatusGuid(explorer, L"guid:{7820ae73-23e3-4229-82c1-e41cb67d5b9c}"));
    EXPECT_TRUE(IsBuiltInShellStatusGuid(L"EXPLORER.EXE", L"{7820AE74-23E3-4229-82C1-E41CB67D5B9C}"));
    EXPECT_TRUE(IsBuiltInShellStatusGuid(explorer, L" 7820ae77-23e3-4229-82c1-e41cb67d5b9c "));

    EXPECT_FALSE(IsBuiltInShellStatusGuid(explorer, L"guid:{7820AE78-23E3-4229-82C1-E41CB67D5B9C}"))
        << "#389: Safely Remove Hardware (7820AE78) must never be filtered";
    EXPECT_FALSE(IsBuiltInShellStatusGuid(explorer, L"guid:{6DA68F06-00F1-4E6E-8158-7F1FFD4F9DB9}")) << "#389: Bluetooth (6DA68F06) must never be filtered";
    EXPECT_FALSE(IsBuiltInShellStatusGuid(otherApp, L"guid:{7820AE73-23E3-4229-82C1-E41CB67D5B9C}")) << "#389: non-explorer executables must never be filtered";

    auto makeExp = [&](size_t order, const std::wstring& guid, const std::wstring& tip) {
        Record r;
        r.id = std::to_wstring(order);
        r.exe = explorer;
        r.tip = tip;
        r.identity = L"guid:" + guid;
        r.live = true;
        r.promoted = false;
        r.order = order;
        r.names = {tip};
        return r;
    };
    Record nonExp = makeExp(4, L"{7820AE73-23E3-4229-82C1-E41CB67D5B9C}", L"ThirdParty");
    nonExp.exe = otherApp;

    const std::vector<Record> records{
        makeExp(0, L"{7820AE73-23E3-4229-82C1-E41CB67D5B9C}", L"Network"),
        makeExp(1, L"{7820AE74-23E3-4229-82C1-E41CB67D5B9C}", L"Volume"),
        makeExp(2, L"{7820AE77-23E3-4229-82C1-E41CB67D5B9C}", L"Power"),
        makeExp(3, L"{7820AE78-23E3-4229-82C1-E41CB67D5B9C}", L"Safely Remove Hardware"),
        nonExp,
    };

    const Result res = Match({}, records);
    ASSERT_EQ(res.items.size(), 2u) << "#389: live Network/Volume/Power explorer records filtered out";
    EXPECT_EQ(res.items[0].record, 3u) << "Safely Remove Hardware remains visible";
    EXPECT_EQ(res.items[1].record, 4u) << "non-explorer record remains visible";
}

TEST(TrayMatchTest, GlyphToneSkipsColoredAppTilesAndKeepsMonochromeGlyphs)
{
    constexpr int kSize = 16;
    auto makeIcon = [](auto paint) {
        std::vector<uint8_t> px(size_t(kSize) * kSize * 4, 0);
        for (int y = 0; y < kSize; ++y)
            for (int x = 0; x < kSize; ++x)
                paint(x, y, px.data() + (size_t(y) * kSize + x) * 4);
        return atrium::IconImage::FromBgra(kSize, kSize, std::move(px));
    };
    auto setBgra = [](uint8_t* p, uint8_t b, uint8_t g, uint8_t r, uint8_t a) { p[0] = b, p[1] = g, p[2] = r, p[3] = a; };

    // Pure white monochrome glyph (outline): adapts on light glass.
    const auto whiteGlyph = makeIcon([&](int x, int y, uint8_t* p) {
        if ((x == 4 || x == 11 || y == 2 || y == 13) && x >= 4 && x <= 11 && y >= 2 && y <= 13)
            setBgra(p, 250, 250, 250, 255);
    });
    EXPECT_EQ(atrium::tray_detail::GlyphTone(whiteGlyph), 1);

    // White monochrome glyph with a tiny colored status dot (~8% colorful): still adapts.
    const auto badgedGlyph = makeIcon([&](int x, int y, uint8_t* p) {
        if (x >= 11 && x <= 12 && y >= 11 && y <= 12)
            setBgra(p, 40, 200, 40, 255);
        else if ((x == 4 || x == 11 || y == 2 || y == 13) && x >= 4 && x <= 11 && y >= 2 && y <= 13)
            setBgra(p, 250, 250, 250, 255);
    });
    EXPECT_EQ(atrium::tray_detail::GlyphTone(badgedGlyph), 1);

    // Pure dark monochrome glyph: adapts on dark glass.
    const auto darkGlyph = makeIcon([&](int x, int y, uint8_t* p) {
        if ((x == 4 || x == 11 || y == 2 || y == 13) && x >= 4 && x <= 11 && y >= 2 && y <= 13)
            setBgra(p, 20, 20, 20, 255);
    });
    EXPECT_EQ(atrium::tray_detail::GlyphTone(darkGlyph), -1);

    // Padded white squircle tile + saturated blue mark (~66% opaque, ~22% colorful, like atrium.ico):
    // must stay full-colour so its white tile is never inverted to black on light glass.
    const auto whiteColorTile = makeIcon([&](int x, int y, uint8_t* p) {
        if (x < 2 || x >= 14 || y < 2 || y >= 14)
            return;
        if (x >= 5 && x <= 10 && y >= 5 && y <= 10)
            setBgra(p, 245, 160, 45, 255);
        else
            setBgra(p, 248, 248, 248, 255);
    });
    EXPECT_EQ(atrium::tray_detail::GlyphTone(whiteColorTile), 0);
    EXPECT_EQ(atrium::tray_detail::MakeInked(whiteColorTile).first, nullptr);

    // Padded dark tile + colored mark: also stays full-colour.
    const auto darkColorTile = makeIcon([&](int x, int y, uint8_t* p) {
        if (x < 2 || x >= 14 || y < 2 || y >= 14)
            return;
        if (x >= 5 && x <= 10 && y >= 5 && y <= 10)
            setBgra(p, 50, 210, 80, 255);
        else
            setBgra(p, 24, 24, 24, 255);
    });
    EXPECT_EQ(atrium::tray_detail::GlyphTone(darkColorTile), 0);
}
