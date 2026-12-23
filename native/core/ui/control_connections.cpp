// The control centre's Wi-Fi, Bluetooth and VPN pages at work: a network's row opens (as on Windows'
// quick settings) to join it, with its password when it has one, to disconnect or to forget it; an
// audio device's row connects or disconnects it (shell/bluetooth_audio), a VPN connection's row dials
// or hangs it up (shell/vpn.h), the rest open Settings.
#include "ui/control_center.h"

#include "localization.h"
#include "log.h"
#include "shell/bluetooth_audio.h"
#include "ui/control_layout.h"

#include <imm.h>

#include <algorithm>

namespace atrium {

namespace {

using control::kRowH;
constexpr size_t kKeyMax = 64; // a WPA key's longest (64 hex digits)
constexpr ULONGLONG kBluetoothPatience = 15000;

const wchar_t* BluetoothFailureText(BluetoothOp op)
{
    switch (op) {
    case BluetoothOp::Connect: return Tr(L"Couldn't connect");
    case BluetoothOp::Disconnect: return Tr(L"Couldn't disconnect");
    case BluetoothOp::Forget: return Tr(L"Couldn't forget device");
    }
    return Tr(L"Couldn't connect");
}

} // namespace

bool BluetoothOpSettled(BluetoothOp op, const BluetoothDevice* current)
{
    switch (op) {
    case BluetoothOp::Connect: return current != nullptr && current->connected;
    case BluetoothOp::Disconnect: return current == nullptr || !current->connected;
    case BluetoothOp::Forget: return current == nullptr;
    }
    return false;
}

void ControlCenter::SetBluetoothRadio(bool present, bool on)
{
    btRadioKnown_ = true;
    if (radioWriteBusy_ || bluetoothIntent_)
        return;
    if (radios_.btPresent == present && radios_.btOn == on)
        return;
    radios_.btPresent = present;
    radios_.btOn = on;
    if (surface_.Visible() && (page_ == Page::Main || page_ == Page::Bluetooth))
        surface_.Invalidate();
}

const WifiNetwork* ControlCenter::OpenNetwork() const
{
    if (wifiOpen_.empty())
        return nullptr;
    const auto it = std::ranges::find_if(networks_, [&](const WifiNetwork& n) { return n.ssid == wifiOpen_; });
    return it == networks_.end() ? nullptr : &*it;
}

// A new network with a password, or a saved one whose password Windows refused.
bool ControlCenter::WifiNeedsKey(const WifiNetwork& n) const
{
    return !n.connected && (WifiJoinKind(n) == WifiJoin::Password || (wifiAskKey_ && WifiJoinKind(n) == WifiJoin::Saved && n.secured));
}

float ControlCenter::WifiOpenH() const
{
    const WifiNetwork* n = OpenNetwork();
    if (!n)
        return 0;
    return kRowH + (WifiNeedsKey(*n) ? kRowH : 0) + (wifiError_.empty() ? 0 : 20);
}

bool ControlCenter::WantsKeys() const
{
    const WifiNetwork* n = OpenNetwork();
    return surface_.Visible() && page_ == Page::Wifi && n && WifiNeedsKey(*n) && wifiJoining_.empty();
}

void ControlCenter::Typing(bool on)
{
    if (on == typing_)
        return;
    typing_ = on;
    caretOn_ = true;
    const HWND h = surface_.Hwnd();
    if (!h)
        return;
    // A password goes in as typed: no input method composes it.
    ImmAssociateContextEx(h, nullptr, on ? 0 : IACE_DEFAULT);
    const UINT blink = GetCaretBlinkTime();
    if (on && blink != INFINITE)
        SetTimer(h, kCaretTimer, std::max(100u, blink), nullptr);
    else
        KillTimer(h, kCaretTimer);
}

// A row opens (and another closes); pressed again, it closes.
void ControlCenter::OpenWifiRow(const std::wstring& ssid)
{
    if (ssid == wifiOpen_) {
        wifiOpen_.clear();
    } else {
        wifiOpen_ = ssid;
        wifiAskKey_ = wifiKeyShown_ = false;
        wifiAuto_ = true;
        listReveal_[size_t(List::Wifi)] = true; // the open row in view
    }
    wifiKey_.clear();
    wifiError_.clear();
    Typing(WantsKeys());
    surface_.Invalidate();
}

void ControlCenter::Join()
{
    const WifiNetwork* n = OpenNetwork();
    if (!n || !wifiJoining_.empty() || n->connected)
        return;
    const bool key = WifiNeedsKey(*n);
    if (key && !WifiKeyValid(*n, wifiKey_)) {
        wifiError_ = Tr(L"This password does not fit this network");
        surface_.Invalidate();
        return;
    }
    wifiJoining_ = n->ssid;
    wifiError_.clear();
    Typing(false);
    wifiWorker_.Post({}, [this, net = *n, k = key ? wifiKey_ : std::wstring(), a = wifiAuto_] {
        const WifiJoinResult r = JoinWifi(net, k, a, stopEvent_);
        PostResult(WM_CC_JOINED, [&] { joinSlot_.emplace(net.ssid, r); });
    });
    surface_.Invalidate();
}

void ControlCenter::OnJoined()
{
    auto r = TakeResult(joinSlot_);
    if (!r)
        return;
    const auto& [ssid, result] = *r;
    if (ssid == wifiJoining_)
        wifiJoining_.clear();
    if (ssid == wifiOpen_) {
        if (result == WifiJoinResult::Connected) {
            wifiOpen_.clear(), wifiKey_.clear();
        } else if (result == WifiJoinResult::BadKey) {
            wifiAskKey_ = true;
            wifiError_ = Tr(L"The password is incorrect");
        } else if (result == WifiJoinResult::Failed) {
            wifiError_ = Tr(L"Couldn't connect to this network");
        }
    }
    Log(L"control: joined: %d", int(result));
    Typing(WantsKeys());
    if (!surface_.Visible())
        return;
    Scan(false);
    if (onChanged)
        onChanged();
    surface_.Invalidate();
}

bool ControlCenter::ActivateWifi(const std::wstring& id)
{
    if (id.starts_with(L"net:")) {
        const size_t i = size_t(std::stoul(id.substr(4)));
        if (i < networks_.size())
            OpenWifiRow(networks_[i].ssid);
        return true;
    }
    if (!id.starts_with(L"w:"))
        return false;
    const WifiNetwork* n = OpenNetwork();
    if (!n)
        return true;
    if (id == L"w:join") {
        Join();
    } else if (id == L"w:cancel") {
        OpenWifiRow(wifiOpen_);
    } else if (id == L"w:auto") {
        wifiAuto_ = !wifiAuto_;
    } else if (id == L"w:show") {
        wifiKeyShown_ = !wifiKeyShown_;
    } else if (id == L"w:disconnect") {
        WifiOp(*n, false, 1500);
        OpenWifiRow(wifiOpen_);
    } else if (id == L"w:forget") {
        wifiWorker_.Post({}, [this, net = *n] {
            ForgetWifi(net);
            PostResult(WM_CC_JOINED, [&] { joinSlot_.emplace(net.ssid, WifiJoinResult::Canceled); }); // read the list again
        });
        OpenWifiRow(wifiOpen_);
    } else if (id == L"w:system") { // an account to sign in with: Windows' own list
        Close();
        OpenUri(L"ms-availablenetworks:");
        return true;
    }
    surface_.Invalidate();
    return true;
}

void ControlCenter::PasteKey()
{
    if (!OpenClipboard(surface_.Hwnd()))
        return;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* text = static_cast<const wchar_t*>(GlobalLock(h))) {
            std::wstring line = text;
            GlobalUnlock(h);
            line = line.substr(0, line.find_first_of(L"\r\n"));
            wifiKey_ = (wifiKey_ + line).substr(0, kKeyMax);
        }
    }
    CloseClipboard();
}

// Esc closes the open row, then the page; while a password is typed the keys are the field's.
bool ControlCenter::HandleKey(UINT m, WPARAM w)
{
    if (m == WM_KEYDOWN) {
        if (w == VK_ESCAPE && page_ == Page::Wifi && !wifiOpen_.empty()) {
            OpenWifiRow(wifiOpen_);
            return true;
        }
        if (w == VK_ESCAPE && page_ == Page::Bluetooth && !btOpen_.empty()) {
            OpenBluetoothRow(btOpen_);
            return true;
        }
        if (typing_ && w == VK_BACK)
            return true; // WM_CHAR follows
        if (w == VK_ESCAPE || (w == VK_BACK && page_ != Page::Main))
            return (page_ != Page::Main && !alone_ ? ShowPage(Page::Main) : Close()), true;
        return false;
    }
    if (!typing_)
        return false;
    const auto ch = wchar_t(w);
    if (ch == L'\r')
        Join();
    else if (ch == L'\b' && !wifiKey_.empty())
        wifiKey_.pop_back();
    else if (ch == 0x7F) // Ctrl+Backspace
        wifiKey_.clear();
    else if (ch == 0x16) // Ctrl+V
        PasteKey();
    else if (ch >= 0x20 && wifiKey_.size() < kKeyMax)
        wifiKey_ += ch;
    caretOn_ = true;
    surface_.Invalidate();
    return true;
}

const BluetoothDevice* ControlCenter::OpenBluetoothDevice() const
{
    if (btOpen_.empty())
        return nullptr;
    const auto it = std::ranges::find_if(devices_, [&](const BluetoothDevice& d) { return d.name == btOpen_; });
    return it == devices_.end() ? nullptr : &*it;
}

float ControlCenter::BtOpenH() const
{
    const BluetoothDevice* d = OpenBluetoothDevice();
    if (!d)
        return 0;
    const bool hasError = !btError_.empty() && btFailed_ == d->name;
    return kRowH + (hasError ? 20.f : 0.f);
}

void ControlCenter::OpenBluetoothRow(const std::wstring& name)
{
    if (name == btOpen_) {
        btOpen_.clear();
    } else {
        btOpen_ = name;
        listReveal_[size_t(List::Bluetooth)] = true;
    }
    btError_.clear();
    btFailed_.clear();
    surface_.Invalidate();
}

bool ControlCenter::ActivateBluetooth(const std::wstring& id)
{
    if (id.starts_with(L"bt:")) {
        const size_t i = size_t(std::stoul(id.substr(3)));
        if (i < devices_.size())
            OpenBluetoothRow(devices_[i].name);
        return true;
    }
    if (!id.starts_with(L"b:"))
        return false;
    const BluetoothDevice* d = OpenBluetoothDevice();
    if (!d)
        return true;
    if (id == L"b:connect") {
        RunBluetoothOp(*d, BluetoothOp::Connect);
    } else if (id == L"b:disconnect") {
        RunBluetoothOp(*d, BluetoothOp::Disconnect);
    } else if (id == L"b:forget") {
        RunBluetoothOp(*d, BluetoothOp::Forget);
    } else if (id == L"b:settings") {
        Close();
        OpenUri(L"ms-settings:bluetooth");
        return true;
    }
    surface_.Invalidate();
    return true;
}

void ControlCenter::RunBluetoothOp(const BluetoothDevice& d, BluetoothOp op)
{
    if (btBusy_.contains(d.name))
        return;
    btBusy_[d.name] = {op, GetTickCount64()};
    if (btFailed_ == d.name) {
        btFailed_.clear();
        btError_.clear();
    }
    slowWorker_.Post({}, [this, d, op] {
        bool ok = false;
        if (op == BluetoothOp::Connect)
            ok = ConnectBluetoothAudio(d.container, d.name, true);
        else if (op == BluetoothOp::Disconnect)
            ok = DisconnectBluetooth(d);
        else
            ok = ForgetBluetooth(d);
        PostResult(WM_CC_BT_DONE, [&] { btDone_.push_back({d.name, op, ok}); });
    });
    surface_.Invalidate();
}

void ControlCenter::OnBluetoothDone()
{
    for (const BtDoneItem& item : TakeResult(btDone_)) {
        if (!item.ok) {
            btBusy_.erase(item.name);
            btFailed_ = item.name;
            btError_ = BluetoothFailureText(item.op);
        }
    }
    if (!surface_.Visible())
        return;
    ReadRadios(true);
    SetTimer(surface_.Hwnd(), kRadioRefreshTimer, 1500, nullptr);
    surface_.Invalidate();
}

void ControlCenter::SettleBluetooth()
{
    const ULONGLONG now = GetTickCount64();
    for (auto it = btBusy_.begin(); it != btBusy_.end();) {
        const auto d = std::ranges::find_if(devices_, [&](const BluetoothDevice& x) { return x.name == it->first; });
        const BluetoothDevice* current = d == devices_.end() ? nullptr : &*d;
        const bool there = BluetoothOpSettled(it->second.op, current);
        if (!there && now - it->second.since <= kBluetoothPatience) {
            ++it;
            continue;
        }
        if (there) {
            if (btOpen_ == it->first)
                btOpen_.clear();
            if (btFailed_ == it->first) {
                btFailed_.clear();
                btError_.clear();
            }
        } else {
            btFailed_ = it->first;
            btError_ = BluetoothFailureText(it->second.op);
        }
        it = btBusy_.erase(it);
    }
}

// The VPN page (shell/vpn.h): the phonebook's connections, dialed and hung up on the VPN worker.
// The worker also subscribes with RasConnectionNotification so external connect/disconnect events
// (Windows quick settings, rasdial, rasphone) refresh the list off the UI thread without polling.

void ControlCenter::VpnWorker::Post(std::wstring key, std::function<void()> task, std::function<void()> onChange)
{
    std::lock_guard lk(lock);
    if (stop)
        return;
    if (!wake) {
        wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!wake)
            return;
    }
    if (!thread.joinable()) {
        onRasChange = std::move(onChange);
        thread = std::thread([this] { Run(); });
    }
    if (!key.empty())
        std::erase_if(tasks, [&key](const auto& e) { return e.first == key; });
    tasks.emplace_back(std::move(key), std::move(task));
    SetEvent(wake);
}

void ControlCenter::VpnWorker::Stop()
{
    HANDLE wakeHandle = nullptr;
    {
        std::lock_guard lk(lock);
        stop = true;
        wakeHandle = wake;
    }
    if (wakeHandle)
        SetEvent(wakeHandle);
    if (thread.joinable())
        thread.join();
    if (wake) {
        CloseHandle(wake);
        wake = nullptr;
    }
}

void ControlCenter::VpnWorker::Run()
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    HANDLE rasEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool watching = rasEvent && WatchVpnChanges(rasEvent);
    for (;;) {
        std::function<void()> fn;
        bool stopping = false;
        {
            std::lock_guard lk(lock);
            stopping = stop;
            if (!stopping && !tasks.empty()) {
                fn = std::move(tasks.front().second);
                tasks.pop_front();
            }
        }
        if (stopping)
            break;
        if (fn) {
            fn();
            continue;
        }
        const VpnWake wakeKind = WaitForVpnWake(wake, watching ? rasEvent : nullptr);
        if (wakeKind == VpnWake::Changed) {
            bool stillRunning = false;
            {
                std::lock_guard lk(lock);
                stillRunning = !stop;
            }
            if (stillRunning && onRasChange)
                onRasChange();
        } else if (wakeKind != VpnWake::Task) {
            break;
        }
    }
    if (rasEvent)
        CloseHandle(rasEvent);
    winrt::uninit_apartment();
}

bool ControlCenter::Placed(const wchar_t* id) const
{
    return std::ranges::any_of(places_, [&](const ControlPlace& p) { return p.id == id; });
}

bool ControlCenter::VpnPlaced() const { return Placed(L"vpn"); }

void ControlCenter::ReadVpns()
{
    auto refresh = [this] {
        std::vector<VpnEntry> list = ListVpns();
        PostResult(WM_CC_VPN, [&] { vpnSlot_ = std::move(list); });
    };
    auto onRasChange = [this] {
        if (!vpnPlaced_.load(std::memory_order_relaxed))
            return;
        std::vector<VpnEntry> list = ListVpns();
        PostResult(WM_CC_VPN, [&] { vpnSlot_ = std::move(list); });
    };
    vpnWorker_.Post(L"vpnlist", std::move(refresh), std::move(onRasChange));
}

void ControlCenter::OnVpns()
{
    auto list = TakeResult(vpnSlot_);
    if (!list)
        return;
    vpns_ = std::move(*list);
    vpnRead_ = true;
    if (!vpnFailed_.empty()) {
        const auto it = std::ranges::find_if(vpns_, [&](const VpnEntry& v) { return v.name == vpnFailed_; });
        if (it == vpns_.end() || it->connected) {
            vpnFailed_.clear();
            vpnFailure_ = VpnFailure::None;
        }
    }
    moduleOn_[L"vpn"] = std::ranges::any_of(vpns_, [](const VpnEntry& v) { return v.connected; });
    if (surface_.Visible())
        surface_.Invalidate();
}

void ControlCenter::VpnOp(size_t index)
{
    if (index >= vpns_.size() || !vpnBusy_.empty())
        return; // one at a time, as the page draws it
    const VpnEntry v = vpns_[index];
    vpnBusy_ = v.name;
    vpnBusyConnect_ = !v.connected;
    vpnFailed_.clear();
    vpnFailure_ = VpnFailure::None;
    surface_.Invalidate();
    auto onRasChange = [this] {
        if (!vpnPlaced_.load(std::memory_order_relaxed))
            return;
        std::vector<VpnEntry> list = ListVpns();
        PostResult(WM_CC_VPN, [&] { vpnSlot_ = std::move(list); });
    };
    vpnWorker_.Post(
        {},
        [this, name = v.name, connect = vpnBusyConnect_] {
            VpnOpResult res{name, connect, VpnDial::Failed, VpnFailure::None};
            if (connect) {
                const VpnDialResult dial = DialVpn(name, stopEvent_);
                res.status = dial.status;
                res.failure = dial.failure;
            } else {
                const bool ok = HangupVpn(name);
                res.status = ok ? VpnDial::Connected : VpnDial::Failed;
                res.failure = ok ? VpnFailure::None : VpnFailure::Other;
            }
            PostResult(WM_CC_VPN_OP, [&] { vpnOpSlot_ = std::move(res); });
        },
        std::move(onRasChange));
}

void ControlCenter::OnVpnOp()
{
    auto op = TakeResult(vpnOpSlot_);
    if (!op)
        return;
    if (vpnBusy_ == op->name)
        vpnBusy_.clear();
    if (op->connect) {
        if (op->status == VpnDial::Connected) {
            vpnFailed_.clear();
            vpnFailure_ = VpnFailure::None;
        } else if (op->status == VpnDial::Failed) {
            vpnFailed_ = op->name;
            vpnFailure_ = op->failure;
            if (VpnFailureNeedsDialer(op->failure))
                OpenVpnDialer(op->name);
        }
    } else {
        vpnFailed_.clear();
        vpnFailure_ = VpnFailure::None;
    }
    Log(L"vpn: %s of %s %s", op->connect ? L"dial" : L"hang-up", op->name.c_str(),
        op->status == VpnDial::Connected ? L"went through" :
        op->status == VpnDial::Canceled  ? L"canceled" :
                                           L"did not");
    if (surface_.Visible()) {
        ReadVpns(); // the list says what the connection became
        surface_.Invalidate();
    }
}

} // namespace atrium
