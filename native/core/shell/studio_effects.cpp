#include "shell/studio_effects.h"

#include "log.h"

#include <windows.h>

#include <mfapi.h>
#include <mfidl.h>

#include <ks.h>
#include <ksmedia.h>
#include <winrt/base.h>

#include <algorithm>
#include <vector>

namespace atrium {

namespace {

using winrt::com_ptr;

struct Control {
    ULONG id;
    ULONG value; // the size of what follows the header
    uint64_t mask;
};
// By StudioEffect.
constexpr Control kControls[kStudioEffects] = {
    {KSPROPERTY_CAMERACONTROL_EXTENDED_DIGITALWINDOW, sizeof(KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_SETTING), KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_AUTOFACEFRAMING},
    {KSPROPERTY_CAMERACONTROL_EXTENDED_EYEGAZECORRECTION, sizeof(KSCAMERA_EXTENDEDPROP_VALUE),
     KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_ON | KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_STARE},
    {KSPROPERTY_CAMERACONTROL_EXTENDED_BACKGROUNDSEGMENTATION, sizeof(KSCAMERA_EXTENDEDPROP_VALUE),
     KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_BLUR | KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_SHALLOWFOCUS},
};

// Windows' store of the cameras' defaults; none before Windows 11 22H2 or without Media Foundation.
com_ptr<IMFCameraConfigurationManager> Manager()
{
    static const bool kStarted = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) &&
                                 LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) && SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    com_ptr<IMFCameraConfigurationManager> manager;
    if (kStarted)
        CoCreateInstance(CLSID_CameraConfigurationManager, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(manager.put()));
    return manager;
}

com_ptr<IMFAttributes> CameraAttributes()
{
    com_ptr<IMFAttributes> attributes;
    MFCreateAttributes(attributes.put(), 2);
    attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    return attributes;
}

com_ptr<IMFCameraControlDefaultsCollection> Load(IMFCameraConfigurationManager& manager, const std::wstring& camera)
{
    const auto attributes = CameraAttributes();
    attributes->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, camera.c_str());
    com_ptr<IMFCameraControlDefaultsCollection> defaults;
    manager.LoadDefaults(attributes.get(), defaults.put());
    return defaults;
}

// Hands an effect's request and its header to `use`; false when the camera does not have it.
template<class F> bool WithControl(IMFCameraControlDefaultsCollection& defaults, const Control& control, F&& use)
{
    com_ptr<IMFCameraControlDefaults> entry;
    if (FAILED(defaults.GetOrAddExtendedControl(MF_CAMERA_CONTROL_CONFIGURATION_TYPE_POSTSTART, control.id, KSCAMERA_EXTENDEDPROP_FILTERSCOPE,
                                                sizeof(KSCAMERA_EXTENDEDPROP_HEADER) + control.value, entry.put())))
        return false;
    KSPROPERTY* request = nullptr;
    KSCAMERA_EXTENDEDPROP_HEADER* header = nullptr;
    ULONG requestSize = 0, dataSize = 0;
    if (FAILED(entry->LockControlData(reinterpret_cast<void**>(&request), &requestSize, reinterpret_cast<void**>(&header), &dataSize)))
        return false;
    use(*request, *header);
    entry->UnlockControlData();
    return true;
}

std::vector<std::wstring> Cameras()
{
    std::vector<std::wstring> links;
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    if (FAILED(MFEnumDeviceSources(CameraAttributes().get(), &devices, &count)))
        return links;
    for (UINT32 i = 0; i < count; ++i) {
        com_ptr<IMFActivate> device;
        device.attach(devices[i]);
        wchar_t* link = nullptr;
        UINT32 length = 0;
        if (SUCCEEDED(device->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &length)))
            links.emplace_back(link, length);
        CoTaskMemFree(link);
    }
    CoTaskMemFree(static_cast<void*>(devices));
    return links;
}

} // namespace

StudioState ReadStudioEffects()
{
    const auto manager = Manager();
    if (!manager)
        return {};
    StudioState found;
    for (const std::wstring& camera : Cameras()) {
        const auto defaults = Load(*manager, camera);
        if (!defaults)
            continue;
        StudioState state{.camera = camera};
        for (size_t i = 0; i < kStudioEffects; ++i)
            WithControl(*defaults, kControls[i], [&](const KSPROPERTY&, const KSCAMERA_EXTENDEDPROP_HEADER& header) {
                state.can[i] = header.Capability & kControls[i].mask;
                state.flags[i] = header.Flags & state.can[i];
            });
        if (std::ranges::any_of(state.can, [](uint64_t can) { return can != 0; })) {
            found = std::move(state);
            break;
        }
    }
    manager->Shutdown();
    return found;
}

bool SetStudioEffect(const std::wstring& camera, StudioEffect effect, uint64_t flags)
{
    const auto manager = Manager();
    if (!manager)
        return false;
    const Control& control = kControls[size_t(effect)];
    const auto defaults = Load(*manager, camera);
    const bool set = defaults && WithControl(*defaults, control, [&](KSPROPERTY& request, KSCAMERA_EXTENDEDPROP_HEADER& header) {
                         request.Flags = KSPROPERTY_TYPE_SET;
                         header.Flags = (header.Flags & ~control.mask) | flags;
                     });
    const HRESULT saved = set ? manager->SaveDefaults(defaults.get()) : E_FAIL;
    manager->Shutdown();
    Log(L"studio effects: effect %d set to %llu: 0x%08X", int(effect), flags, unsigned(saved));
    return SUCCEEDED(saved);
}

} // namespace atrium
