#include "shell/toast_activation.h"

#include "shell/process_integrity.h"

#include <windows.h>
#include <notificationactivationcallback.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shlobj.h>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Notifications.Management.h>
#include <winrt/Windows.UI.Notifications.h>

#include <cwctype>

namespace atrium {
namespace {

constexpr std::wstring_view kSnippingTool = L"Microsoft.ScreenSketch_8wekyb3d8bbwe!App";

const wchar_t* BrowserShortcut(std::wstring_view appId)
{
    if (appId == L"MSEdge")
        return L"Microsoft Edge.lnk";
    if (appId == L"Chrome")
        return L"Google Chrome.lnk";
    return nullptr;
}

// Only read the installed browser's own notification activator. No executable, class
// ID or command line is taken from the notification.
bool ShortcutActivator(REFKNOWNFOLDERID folder, const wchar_t* shortcut, const std::wstring& appId, GUID& clsid)
{
    PWSTR dir = nullptr;
    if (FAILED(SHGetKnownFolderPath(folder, KF_FLAG_DEFAULT, nullptr, &dir)))
        return false;
    const std::wstring path = std::wstring(dir) + L"\\" + shortcut;
    CoTaskMemFree(dir);
    winrt::com_ptr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreFromParsingName(path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(store.put()))))
        return false;
    PROPVARIANT id{}, activator{};
    const bool ok = SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &id)) && id.vt == VT_LPWSTR && id.pwszVal && appId == id.pwszVal &&
                    SUCCEEDED(store->GetValue(PKEY_AppUserModel_ToastActivatorCLSID, &activator)) && SUCCEEDED(PropVariantToGUID(activator, &clsid));
    PropVariantClear(&activator);
    PropVariantClear(&id);
    return ok;
}

bool ActivateBrowser(const std::wstring& appId, const std::wstring& launch)
{
    const wchar_t* shortcut = BrowserShortcut(appId);
    GUID clsid{};
    if (!shortcut || IsElevatedProcess() ||
        (!ShortcutActivator(FOLDERID_CommonPrograms, shortcut, appId, clsid) && !ShortcutActivator(FOLDERID_Programs, shortcut, appId, clsid)))
        return false;
    winrt::com_ptr<INotificationActivationCallback> callback;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(callback.put()))))
        return false;
    return callback->Activate(appId.c_str(), launch.c_str(), nullptr, 0) == S_OK;
}

bool IsSnipEdit(std::wstring_view launch)
{
    if (!launch.starts_with(L"ms-screensketch:edit?"))
        return false;
    // Older versions use a shared access token. Current versions can supply a
    // saved image instead. Never forward remote paths to the protocol handler.
    const winrt::Windows::Foundation::Uri uri(launch);
    bool hasImage = false;
    for (const auto& pair : uri.QueryParsed()) {
        const auto name = pair.Name();
        const auto value = pair.Value();
        if (name == L"sharedAccessToken" && !value.empty())
            hasImage = true;
        if (name == L"filePath") {
            const std::wstring_view path(value);
            if (path.size() < 4 || path.substr(1, 2) != L":\\" || !iswalpha(path.front()) ||
                GetDriveTypeW(std::wstring(path.substr(0, 3)).c_str()) != DRIVE_FIXED)
                return false;
            hasImage = true;
        }
    }
    return hasImage;
}

} // namespace

bool SupportsToastActivation(std::wstring_view appId) { return appId == kSnippingTool || BrowserShortcut(appId); }

std::wstring ToastLaunchArgument(std::wstring_view appId, std::wstring_view xml)
{
    if (xml.empty() || !SupportsToastActivation(appId))
        return {};
    try {
        winrt::Windows::Data::Xml::Dom::XmlDocument doc;
        doc.LoadXml(xml);
        const auto toast = doc.DocumentElement();
        if (!toast || toast.TagName() != L"toast")
            return {};
        std::wstring launch(toast.GetAttribute(L"launch"));
        const auto type = toast.GetAttribute(L"activationType");
        if (appId == kSnippingTool)
            return type == L"protocol" && IsSnipEdit(launch) ? launch : std::wstring{};
        // Chromium uses 0 for a click on the toast body. Leave button and protocol
        // actions to Windows. Pass the opaque profile/notification ID back unchanged.
        if ((type.empty() || type == L"foreground") && launch.starts_with(L"0|") && launch.find_first_of(L"\"\r\n") == std::wstring::npos)
            return launch;
    } catch (const winrt::hresult_error&) {
        // Malformed or unsupported XML/URI. The card still has its normal action.
    }
    return {};
}

bool ActivateToast(const std::wstring& dbPath, const ToastClick& click)
{
    try {
        const auto listener = winrt::Windows::UI::Notifications::Management::UserNotificationListener::Current();
        const auto live = listener.GetNotification(click.externalId);
        if (!live || live.CreationTime().time_since_epoch().count() != click.created)
            return false;
        const auto app = live.AppInfo();
        if (!app || app.AppUserModelId() != click.appId)
            return false;
        const auto launch = ToastLaunchArgument(click.appId, ReadWpnToastXml(dbPath, click));
        if (launch.empty())
            return false;
        if (click.appId != kSnippingTool)
            return ActivateBrowser(click.appId, launch);
        winrt::Windows::System::LauncherOptions options;
        options.TargetApplicationPackageFamilyName(L"Microsoft.ScreenSketch_8wekyb3d8bbwe");
        return winrt::Windows::System::Launcher::LaunchUriAsync(winrt::Windows::Foundation::Uri(launch), options).get();
    } catch (const winrt::hresult_error&) {
        return false;
    }
}

} // namespace atrium
