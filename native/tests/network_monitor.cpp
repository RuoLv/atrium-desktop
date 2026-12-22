#include "render/wifi_glyph.h"
#include "shell/network_monitor.h"
#include "shell/radios.h"
#include "shell/system_status.h"
#include "shell/wifi.h"
#include "ui/control_center.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace atrium;

namespace {

TEST(NetworkMonitorTest, SharingCountersPreservesIndependentHistoryAndBaselines)
{
    MIB_IF_TABLE2 table{};
    table.NumEntries = 1;
    auto& link = table.Table[0];
    link.InterfaceLuid.Value = 1;
    link.MediaConnectState = MediaConnectStateConnected;
    link.InterfaceAndOperStatusFlags.HardwareInterface = true;
    NetworkMonitor bar, widget;
    bar.SetActive(true);
    auto observe = [&](uint64_t ms, uint64_t bytes) {
        link.InOctets = bytes;
        bar.Observe(table, ms);
        widget.Observe(table, ms);
    };
    observe(1000, 100);
    EXPECT_FALSE(widget.Linked());
    widget.SetActive(true);
    observe(2000, 400);
    EXPECT_DOUBLE_EQ(bar.DownBps(), 300);
    EXPECT_DOUBLE_EQ(widget.DownBps(), 0);
    observe(3000, 900);
    EXPECT_DOUBLE_EQ(widget.DownBytes(), 500);
    EXPECT_EQ(widget.History().size(), 1u);
    EXPECT_EQ(bar.History().size(), 2u);
    bar.SetActive(false);
    observe(4000, 1000);
    bar.SetActive(true);
    observe(5000, 1200);
    EXPECT_TRUE(bar.History().empty());
    EXPECT_DOUBLE_EQ(bar.DownBytes(), 800);
    EXPECT_EQ(widget.History().size(), 3u);
    EXPECT_DOUBLE_EQ(widget.DownBps(), 200);
}

TEST(NetworkMonitorTest, LinkSpeedMbps)
{
    EXPECT_EQ(LinkSpeedMbps(0), 0.0) << "zero link speed stays zero";
    EXPECT_EQ(LinkSpeedMbps(1000000000ULL), 1000.0) << "1 Gbps reports 1000 Mbps";
    EXPECT_EQ(LinkSpeedMbps(2500000000ULL), 2500.0) << "2.5 Gbps reports 2500 Mbps";
    EXPECT_EQ(LinkSpeedMbps(~uint64_t{0}), 0.0) << "NDIS_LINK_SPEED_UNKNOWN reports zero instead of ~1.8e13 Mbps";
}

TEST(NetworkMonitorTest, MergeAndClassifyWifiNetworks)
{
    constexpr GUID kGuid1{0x11111111, 0, 0, {1}}, kGuid2{0x22222222, 0, 0, {2}};
    const auto m1 = MergeWifiNetworks({{L"HiddenNet", L"HiddenNet", 72, true, true, kGuid1}});
    ASSERT_EQ(m1.size(), 1u) << "hidden SSID via profile";
    EXPECT_EQ(m1[0].ssid, L"HiddenNet") << "hidden SSID via profile";
    EXPECT_TRUE(m1[0].connected) << "hidden SSID via profile";
    EXPECT_TRUE(IsEqualGUID(m1[0].interfaceGuid, kGuid1)) << "hidden SSID via profile";

    const auto m2 = MergeWifiNetworks({{L"Neighbor", L"", 95, true, false, kGuid1},
                                       {L"Office", L"Office", 55, true, true, kGuid1},
                                       {L"Cafe", L"Cafe", 40, false, false, kGuid2},
                                       {L"Home5G", L"Home5G", 80, true, true, kGuid2}});
    ASSERT_EQ(m2.size(), 4u) << "two connected interfaces and ordering";
    EXPECT_EQ(m2[0].ssid, L"Home5G") << "two connected interfaces and ordering";
    EXPECT_EQ(m2[1].ssid, L"Office") << "two connected interfaces and ordering";
    EXPECT_EQ(m2[2].ssid, L"Neighbor") << "two connected interfaces and ordering";
    EXPECT_EQ(m2[3].ssid, L"Cafe") << "two connected interfaces and ordering";
    EXPECT_TRUE(IsEqualGUID(m2[0].interfaceGuid, kGuid2)) << "two connected interfaces and ordering";
    EXPECT_TRUE(IsEqualGUID(m2[1].interfaceGuid, kGuid1)) << "two connected interfaces and ordering";

    const auto m3 = MergeWifiNetworks({{L"Corp", L"Corp-Old", 90, true, false, kGuid2}, {L"Corp", L"Corp-New", 65, true, true, kGuid1}});
    ASSERT_EQ(m3.size(), 1u) << "connected profile/interface wins and keeps max signal";
    EXPECT_TRUE(m3[0].connected) << "connected profile/interface wins and keeps max signal";
    EXPECT_EQ(m3[0].profile, L"Corp-New") << "connected profile/interface wins and keeps max signal";
    EXPECT_TRUE(IsEqualGUID(m3[0].interfaceGuid, kGuid1)) << "connected profile/interface wins and keeps max signal";
    EXPECT_EQ(m3[0].signal, 90) << "connected profile/interface wins and keeps max signal";

    EXPECT_EQ(ClassifyWifiListStatus(0, false, false), WifiListStatus::NoAdapter) << "status classification";
    EXPECT_EQ(ClassifyWifiListStatus(2, false, true), WifiListStatus::AccessDenied) << "status classification";
    EXPECT_EQ(ClassifyWifiListStatus(2, true, true), WifiListStatus::Ok) << "status classification";
    EXPECT_EQ(ClassifyWifiListStatus(1, false, false), WifiListStatus::Error) << "status classification";
    EXPECT_EQ(ClassifyWifiListStatus(0, false, false, ERROR_ACCESS_DENIED), WifiListStatus::AccessDenied) << "status classification";

    EXPECT_EQ(ResolveWifiSsid(L"Campus", true, L"Other"), L"Campus") << "hidden profile SSID fallback";
    EXPECT_EQ(ResolveWifiSsid(L"", true, L"HiddenCorp"), L"HiddenCorp") << "hidden profile SSID fallback";
    EXPECT_TRUE(ResolveWifiSsid(L"", false, L"HiddenCorp").empty()) << "hidden profile SSID fallback";
    EXPECT_TRUE(ResolveWifiSsid(L"", true, L"").empty()) << "hidden profile SSID fallback";
    EXPECT_TRUE(ResolveWifiSsid(L"", true, nullptr).empty()) << "hidden profile SSID fallback";

    const auto mergedHidden = MergeWifiNetworks({{L"", L"", 80, true, false, kGuid1},
                                                 {ResolveWifiSsid(L"", true, L"HiddenCorp"), L"HiddenCorp", 70, true, false, kGuid1},
                                                 {L"HiddenCorp", L"HiddenCorp", 85, true, true, kGuid2}});
    ASSERT_EQ(mergedHidden.size(), 1u) << "MergeWifiNetworks drops empty SSID and merges resolved hidden profile";
    EXPECT_EQ(mergedHidden[0].ssid, L"HiddenCorp") << "MergeWifiNetworks drops empty SSID and merges resolved hidden profile";
    EXPECT_TRUE(mergedHidden[0].connected) << "MergeWifiNetworks drops empty SSID and merges resolved hidden profile";
    EXPECT_EQ(mergedHidden[0].signal, 85) << "MergeWifiNetworks drops empty SSID and merges resolved hidden profile";

    const WifiListSummary connDenied = ClassifyWifiListRead(1, true, false, false, true);
    const WifiListSummary connListOk = ClassifyWifiListRead(2, true, true, false, true);
    const WifiListSummary disconnDenied = ClassifyWifiListRead(1, false, false, false, true);
    const WifiListSummary noAdapter = ClassifyWifiListRead(0, false, false, false, false);
    EXPECT_EQ(connDenied.status, WifiListStatus::Ok) << "ClassifyWifiListRead preserves listAccessDenied when connected";
    EXPECT_TRUE(connDenied.listAccessDenied) << "ClassifyWifiListRead preserves listAccessDenied when connected";
    EXPECT_EQ(connListOk.status, WifiListStatus::Ok) << "ClassifyWifiListRead preserves listAccessDenied when connected";
    EXPECT_FALSE(connListOk.listAccessDenied) << "ClassifyWifiListRead preserves listAccessDenied when connected";
    EXPECT_EQ(disconnDenied.status, WifiListStatus::AccessDenied) << "ClassifyWifiListRead preserves listAccessDenied when connected";
    EXPECT_TRUE(disconnDenied.listAccessDenied) << "ClassifyWifiListRead preserves listAccessDenied when connected";
    EXPECT_EQ(noAdapter.status, WifiListStatus::NoAdapter) << "ClassifyWifiListRead preserves listAccessDenied when connected";
    EXPECT_FALSE(noAdapter.listAccessDenied) << "ClassifyWifiListRead preserves listAccessDenied when connected";
}

TEST(NetworkMonitorTest, PrimaryLinkAndTooltips)
{
    using K = NetworkLink::Kind;
    EXPECT_EQ(PickPrimaryLink({}), -1) << "primary link selection and WifiSteps";
    EXPECT_EQ(PickPrimaryLink({{1, K::Ethernet, false, 10}, {2, K::Wifi, true, 50}}), 1) << "primary link selection and WifiSteps";
    EXPECT_EQ(PickPrimaryLink({{1, K::Wifi, true, 25}, {2, K::Ethernet, true, 35}}), 0) << "primary link selection and WifiSteps";
    EXPECT_EQ(PickPrimaryLink({{2, K::Wifi, true, 25}, {1, K::Ethernet, true, 25}}), 1) << "primary link selection and WifiSteps";
    EXPECT_EQ(WifiSteps(-1), 3) << "primary link selection and WifiSteps";
    EXPECT_EQ(WifiSteps(20), 1) << "primary link selection and WifiSteps";
    EXPECT_EQ(WifiSteps(40), 2) << "primary link selection and WifiSteps";
    EXPECT_EQ(WifiSteps(80), 3) << "primary link selection and WifiSteps";

    SystemStatus legacy, staleGlobal,
        both{.connected = true, .links = {{K::Ethernet, 1, L"Ethernet", L"CorpNet", true, true, -1}, {K::Wifi, 2, L"Wi-Fi", L"Home5G", true, false, 88}}},
        noPri{.links = {{K::Wifi, 2, L"Wi-Fi", L"Home5G", false, false, -1}, {K::Ethernet, 1, L"Ethernet", L"LAN", false, false, -1}}},
        single{.connected = true, .network = L"Home", .wifi = true, .signal = -1},
        wifiOnly{.connected = true, .wifi = true, .links = {{K::Wifi, 2, L"Wi-Fi", L"Home5G", true, true, 80}}},
        wiredOnly{.connected = true, .links = {{K::Ethernet, 1, L"Ethernet", L"Office", true, true, -1}}};
    DeriveNetworkStatus(legacy, true, true, L"Dialup", {true, true, L"Home", 75});
    DeriveNetworkStatus(staleGlobal, false, false, L"", {true, true, L"HiddenCorp", 64});
    DeriveNetworkStatus(both, false, true, L"", {});
    DeriveNetworkStatus(noPri, true, true, L"", {});

    EXPECT_TRUE(legacy.online) << "DeriveNetworkStatus";
    EXPECT_TRUE(legacy.connected) << "DeriveNetworkStatus";
    EXPECT_TRUE(legacy.wifi) << "DeriveNetworkStatus";
    EXPECT_EQ(legacy.signal, 75) << "DeriveNetworkStatus";
    EXPECT_EQ(legacy.network, L"Dialup") << "DeriveNetworkStatus";
    EXPECT_FALSE(staleGlobal.online) << "DeriveNetworkStatus";
    EXPECT_TRUE(staleGlobal.connected) << "DeriveNetworkStatus";
    EXPECT_TRUE(staleGlobal.wifi) << "DeriveNetworkStatus";
    EXPECT_EQ(staleGlobal.signal, 64) << "DeriveNetworkStatus";
    EXPECT_EQ(staleGlobal.network, L"HiddenCorp") << "DeriveNetworkStatus";
    EXPECT_TRUE(both.online) << "DeriveNetworkStatus";
    EXPECT_TRUE(both.connected) << "DeriveNetworkStatus";
    EXPECT_FALSE(both.wifi) << "DeriveNetworkStatus";
    EXPECT_EQ(both.network, L"CorpNet") << "DeriveNetworkStatus";
    EXPECT_EQ(both.signal, 0) << "DeriveNetworkStatus";
    EXPECT_TRUE(noPri.online) << "DeriveNetworkStatus";
    EXPECT_TRUE(noPri.connected) << "DeriveNetworkStatus";
    EXPECT_FALSE(noPri.wifi) << "DeriveNetworkStatus";
    EXPECT_EQ(noPri.network, L"LAN") << "DeriveNetworkStatus";

    EXPECT_EQ(FormatNetworkTooltip(single), L"Wi-Fi Home") << "single wifi unknown signal omits signal";
    SystemStatus airplaneOnly{.connected = false, .airplane = true};
    EXPECT_EQ(FormatNetworkTooltip(airplaneOnly), L"Airplane mode") << "disconnected airplane mode tooltip";
    single.links = {{K::Wifi, 2, L"Wi-Fi", L"", true, false, -1},
                    {K::Ethernet, 1, L"Ethernet", L"Office", true, true, -1},
                    {K::Other, 3, L"WWAN", L"5G", false, false, -1},
                    {K::Wifi, 4, L"Wi-Fi 2", L"Guest", false, false, 60}};
    EXPECT_EQ(FormatNetworkTooltip(single), L"Office\nWi-Fi Wi-Fi\n5G\n+1 more") << "tooltip and control centre subtitles";
    EXPECT_EQ(WifiTileSubtitle(both, true, true, true, false), L"Ethernet · Home5G") << "tooltip and control centre subtitles";
    EXPECT_EQ(WifiTileSubtitle(both, true, true, true, true), L"Ethernet · Connected") << "tooltip and control centre subtitles";
    EXPECT_EQ(WifiTileSubtitle(both, true, true, false, false), L"Off · Ethernet") << "tooltip and control centre subtitles";
    EXPECT_EQ(WifiTileSubtitle(wifiOnly, true, true, true, false), L"Home5G") << "tooltip and control centre subtitles";
    EXPECT_EQ(WifiTileSubtitle(wifiOnly, false, false, false, false), L"Home5G") << "tooltip and control centre subtitles";
    EXPECT_EQ(WifiTileSubtitle(wiredOnly, true, false, false, false), L"Ethernet") << "tooltip and control centre subtitles";
    EXPECT_EQ(WifiTileSubtitle(wiredOnly, true, true, true, false), L"Ethernet") << "tooltip and control centre subtitles";
}

// A network in range as ReadInterface makes it: DOT11 auth 7 RSNA-PSK, 1 open, 6 RSNA (802.1X); cipher 4 CCMP, 2 TKIP, 0x101 WEP.
WifiNetwork InRange(const wchar_t* ssid, int auth, int cipher, const wchar_t* profile = L"")
{
    WifiNetwork n;
    n.ssid = ssid;
    n.profile = profile;
    n.secured = auth != 1 || cipher != 0;
    n.auth = auth;
    n.cipher = cipher;
    for (const wchar_t* c = ssid; *c; ++c)
        n.ssidBytes += char(*c);
    return n;
}

TEST(NetworkMonitorTest, JoinsNetworksWithTheirOwnProfiles)
{
    EXPECT_EQ(WifiJoinKind(InRange(L"Home", 7, 4)), WifiJoin::Password);
    EXPECT_EQ(WifiJoinKind(InRange(L"Cafe", 1, 0)), WifiJoin::Open);
    EXPECT_EQ(WifiJoinKind(InRange(L"Corp", 6, 4)), WifiJoin::System) << "802.1X is Windows' to sign in";
    EXPECT_EQ(WifiJoinKind(InRange(L"Home", 7, 4, L"Home")), WifiJoin::Saved);

    const WifiNetwork home = InRange(L"Home & <Co>", 7, 4);
    EXPECT_FALSE(WifiKeyValid(home, L"short"));
    EXPECT_TRUE(WifiKeyValid(home, L"long enough"));
    EXPECT_TRUE(WifiKeyValid(home, std::wstring(64, L'a'))) << "64 hex digits are the key itself";
    EXPECT_FALSE(WifiKeyValid(home, std::wstring(64, L'z')));
    EXPECT_TRUE(WifiKeyValid(InRange(L"Old", 1, 0x101), L"12345")) << "WEP: 5 characters";
    EXPECT_TRUE(WifiKeyValid(InRange(L"Cafe", 1, 0), L"")) << "an open network takes no key";

    const std::wstring xml = WifiProfileXml(home, home.ssid, L"p<a&ss>word", true);
    EXPECT_NE(xml.find(L"<name>Home &amp; &lt;Co&gt;</name>"), std::wstring::npos) << xml;
    EXPECT_NE(xml.find(L"<hex>486F6D652026203C436F3E</hex>"), std::wstring::npos) << xml;
    EXPECT_NE(xml.find(L"<authentication>WPA2PSK</authentication><encryption>AES</encryption>"), std::wstring::npos) << xml;
    EXPECT_NE(xml.find(L"<keyType>passPhrase</keyType>"), std::wstring::npos) << xml;
    EXPECT_NE(xml.find(L"<keyMaterial>p&lt;a&amp;ss&gt;word</keyMaterial>"), std::wstring::npos) << xml;
    EXPECT_NE(xml.find(L"<connectionMode>auto</connectionMode>"), std::wstring::npos) << xml;
    const std::wstring open = WifiProfileXml(InRange(L"Cafe", 1, 0), L"Cafe", L"", false);
    EXPECT_NE(open.find(L"<authentication>open</authentication><encryption>none</encryption>"), std::wstring::npos) << open;
    EXPECT_EQ(open.find(L"sharedKey"), std::wstring::npos) << open;
    EXPECT_NE(open.find(L"<connectionMode>manual</connectionMode>"), std::wstring::npos) << open;
    EXPECT_TRUE(WifiProfileXml(home, home.ssid, L"short", true).empty()) << "no profile with a key the network cannot take";
    EXPECT_TRUE(WifiProfileXml(InRange(L"Corp", 6, 4), L"Corp", L"", true).empty());
    EXPECT_NE(WifiProfileXml(InRange(L"Shop", 7, 2), L"Shop", L"long enough", true).find(L"<encryption>TKIP</encryption>"), std::wstring::npos);
}

TEST(NetworkMonitorTest, BluetoothKindsFromClassAndAppearance)
{
    EXPECT_EQ(BluetoothKindOfClass(0x240404), BluetoothKind::Headset) << "audio/video: wearable headset";
    EXPECT_EQ(BluetoothKindOfClass(0x002540), BluetoothKind::Keyboard) << "peripheral, keyboard";
    EXPECT_EQ(BluetoothKindOfClass(0x002580), BluetoothKind::Mouse) << "peripheral, pointing device";
    EXPECT_EQ(BluetoothKindOfClass(0x002508), BluetoothKind::Gamepad) << "peripheral, gamepad";
    EXPECT_EQ(BluetoothKindOfClass(0x5A020C), BluetoothKind::Phone) << "phone, smartphone";
    EXPECT_EQ(BluetoothKindOfClass(0x000104), BluetoothKind::Other) << "computer";
    EXPECT_EQ(BluetoothKindOfAppearance(0x03C1), BluetoothKind::Keyboard);
    EXPECT_EQ(BluetoothKindOfAppearance(0x03C2), BluetoothKind::Mouse);
    EXPECT_EQ(BluetoothKindOfAppearance(0x03C4), BluetoothKind::Gamepad);
    EXPECT_EQ(BluetoothKindOfAppearance(0x0941), BluetoothKind::Headset) << "wearable audio device, earbud";
    EXPECT_EQ(BluetoothKindOfAppearance(0x0040), BluetoothKind::Phone);
}

} // namespace
