#include "shell/vpn.h"
#include "ui/menu_bar.h"

#include <gtest/gtest.h>
#include <ras.h>
#include <raserror.h>

#include <string>

namespace atrium {
namespace {

TEST(VpnTest, ClassifiesAuthErrorsAndRequestsDialer)
{
    for (DWORD code :
         {DWORD(ERROR_AUTHENTICATION_FAILURE), DWORD(ERROR_PASSWD_EXPIRED), DWORD(ERROR_CHANGING_PASSWORD), DWORD(ERROR_EAPTLS_CACHE_CREDENTIALS_INVALID),
          DWORD(ERROR_EAPTLS_SCARD_CACHE_CREDENTIALS_INVALID), DWORD(ERROR_EAPTLS_PASSWD_INVALID)}) {
        EXPECT_EQ(ClassifyVpnError(code), VpnFailure::Auth) << "RAS error " << code;
        EXPECT_TRUE(VpnFailureNeedsDialer(ClassifyVpnError(code))) << "RAS error " << code;
    }
}

TEST(VpnTest, ClassifiesInteractiveAndMissingCredentialErrors)
{
    for (DWORD code : {DWORD(ERROR_INTERACTIVE_MODE), DWORD(ERROR_ACTION_REQUIRED)}) {
        EXPECT_EQ(ClassifyVpnError(code), VpnFailure::NoCredentials) << "RAS error " << code;
        EXPECT_TRUE(VpnFailureNeedsDialer(ClassifyVpnError(code))) << "RAS error " << code;
    }
    EXPECT_TRUE(VpnFailureNeedsDialer(VpnFailure::NoCredentials));
}

TEST(VpnTest, ClassifiesServerUnreachableAndTimeoutWithoutDialer)
{
    for (DWORD code : {DWORD(ERROR_NO_RESPONSES), DWORD(ERROR_NO_ANSWER), DWORD(ERROR_NO_CARRIER), DWORD(ERROR_PPP_TIMEOUT), DWORD(ERROR_PPP_NO_RESPONSE),
                       DWORD(ERROR_BAD_ADDRESS_SPECIFIED), DWORD(ERROR_OAKLEY_TIMED_OUT), DWORD(ERROR_AUTOMATIC_VPN_FAILED), DWORD(ERROR_VPN_GRE_BLOCKED),
                       DWORD(ERROR_VPN_REFUSED), DWORD(ERROR_VPN_TIMEOUT), DWORD(ERROR_DNSNAME_NOT_RESOLVABLE)}) {
        EXPECT_EQ(ClassifyVpnError(code), VpnFailure::ServerUnreachable) << "RAS error " << code;
        EXPECT_FALSE(VpnFailureNeedsDialer(ClassifyVpnError(code))) << "RAS error " << code;
    }
    EXPECT_EQ(ClassifyVpnError(0, true), VpnFailure::ServerUnreachable);
    EXPECT_FALSE(VpnFailureNeedsDialer(VpnFailure::ServerUnreachable));
}

TEST(VpnTest, ClassifiesOtherErrorsAsGenericFailure)
{
    for (DWORD code : {DWORD(0), DWORD(ERROR_CANNOT_FIND_PHONEBOOK_ENTRY), DWORD(ERROR_PORT_NOT_AVAILABLE), DWORD(9999)}) {
        EXPECT_EQ(ClassifyVpnError(code, false), VpnFailure::Other) << "RAS error " << code;
        EXPECT_FALSE(VpnFailureNeedsDialer(ClassifyVpnError(code, false))) << "RAS error " << code;
    }
    EXPECT_FALSE(VpnFailureNeedsDialer(VpnFailure::None));
}

TEST(VpnTest, FormatsRasphoneDialArgsSafely)
{
    EXPECT_EQ(FormatRasphoneDialArgs(L"WorkVPN"), L"-d \"WorkVPN\"");
    EXPECT_EQ(FormatRasphoneDialArgs(L"Office VPN (EU)"), L"-d \"Office VPN (EU)\"");
    EXPECT_EQ(FormatRasphoneDialArgs(L"a\"b\\c\\"), L"-d \"a\\\"b\\c\\\\\"");
    EXPECT_TRUE(FormatRasphoneDialArgs(L"").empty());
    EXPECT_TRUE(FormatRasphoneDialArgs(L"bad\nname").empty());
    EXPECT_TRUE(FormatRasphoneDialArgs(L"bad\rname").empty());
    EXPECT_TRUE(FormatRasphoneDialArgs(std::wstring(RAS_MaxEntryName + 1, L'x')).empty());
}

TEST(VpnTest, MenuBarVisibilityDefaultsMatchAlwaysVisible)
{
    const MenuBarVisibility defaults{};
    EXPECT_EQ(defaults.autoHide, L"never");
    EXPECT_TRUE(defaults.fullscreenHide);
    EXPECT_FALSE(defaults.dodge);
}

} // namespace
} // namespace atrium
