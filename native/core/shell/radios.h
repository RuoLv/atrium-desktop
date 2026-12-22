// Wi-Fi and Bluetooth radios, paired Bluetooth devices and the screen's
// brightness for the control centre, through public APIs
// (Windows.Devices.Radios, Windows.Devices.Enumeration / Bluetooth, WMI).
// Every call blocks: run them on a worker thread (MTA), never on the UI thread.
#pragma once

#include "shell/bluetooth_batteries.h"

#include <cstdint>
#include <string>
#include <vector>

namespace atrium {

struct RadioState {
    bool wifiPresent = false, wifiOn = false;
    bool btPresent = false, btOn = false;
    bool operator==(const RadioState&) const = default;
};

struct BluetoothDevice {
    std::wstring name;
    bool connected = false;
    bool lowEnergy = false;
    BluetoothKind kind = BluetoothKind::Other; // from its class of device (or LE appearance)
    std::wstring container;                    // its container id: its audio endpoints share it
    bool audio = false;                        // it has audio endpoints: Atrium connects and disconnects it
    int battery = -1;                          // 0..100 while connected, when it reports one
    uint64_t address = 0;                      // Bluetooth radio address (BTH_ADDR), 0 if unavailable
    std::vector<std::wstring> deviceIds;       // WinRT DeviceInformation IDs (Classic and/or LE) for unpairing
};

RadioState QueryRadios();
// Turns the Wi-Fi or Bluetooth radio on or off; false if Windows refused.
bool SetRadio(bool bluetooth, bool on);
// Paired devices, connected ones first, with their kind, whether they are audio devices (which
// shell/bluetooth_audio connects and disconnects) and the battery of the connected ones.
std::vector<BluetoothDevice> ListBluetooth();
// Disconnects a paired Bluetooth device (audio filters first, then radio-level IOCTL fallback).
bool DisconnectBluetooth(const BluetoothDevice& device);
// Unpairs (forgets) a paired Bluetooth device via WinRT DeviceInformationPairing, with Win32 fallback.
bool ForgetBluetooth(const BluetoothDevice& device);
// A device's kind from its Bluetooth class of device, or from a Bluetooth LE appearance.
BluetoothKind BluetoothKindOfClass(uint32_t classOfDevice);
BluetoothKind BluetoothKindOfAppearance(uint16_t appearance);

// The built-in screen's brightness 0..100, or -1 where it cannot be set (WMI).
int GetBrightness();
bool SetBrightness(int percent);

} // namespace atrium
