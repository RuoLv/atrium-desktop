#include "shell/battery_info.h"

#include <windows.h>
#include <initguid.h>
#include <batclass.h>
#include <devguid.h>
#include <setupapi.h>
#include <winioctl.h>

#include <algorithm>
#include <vector>

namespace atrium {

BatteryInfo ReadBatteryInfo()
{
    BatteryInfo out;
    long long rate = 0, left = 0, full = 0, design = 0;
    const HDEVINFO devices = SetupDiGetClassDevsW(&GUID_DEVCLASS_BATTERY, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE)
        return out;
    SP_DEVICE_INTERFACE_DATA face{sizeof(face)};
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devices, nullptr, &GUID_DEVCLASS_BATTERY, i, &face); ++i) {
        DWORD bytes = 0;
        SetupDiGetDeviceInterfaceDetailW(devices, &face, nullptr, 0, &bytes, nullptr);
        std::vector<BYTE> buffer(std::max<size_t>(bytes, sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)));
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buffer.data());
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(devices, &face, detail, bytes, nullptr, nullptr))
            continue;
        const HANDLE battery =
            CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (battery == INVALID_HANDLE_VALUE)
            continue;
        DWORD wait = 0, got = 0;
        BATTERY_QUERY_INFORMATION query{.InformationLevel = BatteryInformation};
        BATTERY_INFORMATION info{};
        BATTERY_STATUS status{};
        if (DeviceIoControl(battery, IOCTL_BATTERY_QUERY_TAG, &wait, sizeof(wait), &query.BatteryTag, sizeof(query.BatteryTag), &got, nullptr) &&
            query.BatteryTag && DeviceIoControl(battery, IOCTL_BATTERY_QUERY_INFORMATION, &query, sizeof(query), &info, sizeof(info), &got, nullptr) &&
            (info.Capabilities & BATTERY_SYSTEM_BATTERY) && !(info.Capabilities & BATTERY_CAPACITY_RELATIVE)) {
            full += info.FullChargedCapacity;
            design += info.DesignedCapacity;
            out.cycles = std::max(out.cycles, int(info.CycleCount));
            BATTERY_WAIT_STATUS now{.BatteryTag = query.BatteryTag};
            if (DeviceIoControl(battery, IOCTL_BATTERY_QUERY_STATUS, &now, sizeof(now), &status, sizeof(status), &got, nullptr)) {
                if (DWORD(status.Rate) != BATTERY_UNKNOWN_RATE)
                    rate += status.Rate;
                if (status.Capacity != BATTERY_UNKNOWN_CAPACITY)
                    left += status.Capacity;
            }
        }
        CloseHandle(battery);
    }
    SetupDiDestroyDeviceInfoList(devices);
    out.watts10 = int(rate / 100);
    if (rate > 0 && full > left)
        out.minutesToFull = int((full - left) * 60 / rate);
    if (design > 0 && full > 0)
        out.health = int(std::min(100LL, (full * 100 + design / 2) / design));
    return out;
}

} // namespace atrium
