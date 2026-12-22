// Do Not Disturb ownership and restoration across Windows profile generations.

#include "shell/system_chrome.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace {

TEST(QuietProfileTest, ModernDndPreservesExistingProfiles)
{
    using namespace atrium;
    const auto* target = QuietTarget(26300);
    EXPECT_STREQ(QuietTarget(19045), kQuietProfile);
    EXPECT_EQ(PlanQuiet(kQuietProfileOff, true, false, {}, target).profile, kPriorityProfile);
    EXPECT_EQ(PlanQuiet(kPriorityProfile, true, false, {}, target).action, QuietAction::None);
    EXPECT_EQ(PlanQuiet(kQuietProfile, true, false, {}, target).action, QuietAction::None);
}

TEST(QuietProfileTest, PlanQuietTransitions)
{
    using namespace atrium;

    auto plan = PlanQuiet(kQuietProfileOff, true, false, {});
    EXPECT_EQ(plan.action, QuietAction::Hide) << "unrestricted is switched to alarms only";
    EXPECT_EQ(plan.profile, kQuietProfile) << "unrestricted is switched to alarms only";
    EXPECT_TRUE(plan.owns) << "unrestricted is switched to alarms only";

    plan = PlanQuiet(L"Microsoft.QuietHoursProfile.PriorityOnly", true, false, {});
    EXPECT_EQ(plan.action, QuietAction::Hide) << "priority only is switched to alarms only";
    EXPECT_EQ(plan.profile, kQuietProfile) << "priority only is switched to alarms only";
    EXPECT_TRUE(plan.owns) << "priority only is switched to alarms only";

    plan = PlanQuiet(L"Microsoft.QuietHoursProfile.SomeNewMode", true, false, {});
    EXPECT_EQ(plan.action, QuietAction::Hide) << "an unknown profile is switched to alarms only";
    EXPECT_EQ(plan.profile, kQuietProfile) << "an unknown profile is switched to alarms only";
    EXPECT_TRUE(plan.owns) << "an unknown profile is switched to alarms only";

    plan = PlanQuiet(kQuietProfile, true, false, {});
    EXPECT_EQ(plan.action, QuietAction::None) << "alarms only is already what the setting asks for";

    plan = PlanQuiet(L"", true, false, {});
    EXPECT_EQ(plan.action, QuietAction::None) << "an unavailable service is left alone";

    plan = PlanQuiet(kQuietProfile, false, true, kQuietProfileOff);
    EXPECT_EQ(plan.action, QuietAction::Restore) << "turning the setting off restores unrestricted";
    EXPECT_EQ(plan.profile, kQuietProfileOff) << "turning the setting off restores unrestricted";

    plan = PlanQuiet(kQuietProfile, false, true, L"Microsoft.QuietHoursProfile.PriorityOnly");
    EXPECT_EQ(plan.action, QuietAction::Restore) << "turning the setting off restores the profile the user had";
    EXPECT_EQ(plan.profile, L"Microsoft.QuietHoursProfile.PriorityOnly") << "turning the setting off restores the profile the user had";

    plan = PlanQuiet(kQuietProfile, false, true, L"");
    EXPECT_EQ(plan.action, QuietAction::Restore) << "an empty previous profile falls back to unrestricted";
    EXPECT_EQ(plan.profile, kQuietProfileOff) << "an empty previous profile falls back to unrestricted";

    plan = PlanQuiet(kQuietProfile, false, false, {});
    EXPECT_EQ(plan.action, QuietAction::None) << "a profile Atrium did not set is left alone";
}

TEST(QuietProfileTest, QuietProfileChangedByUser)
{
    using namespace atrium;
    EXPECT_FALSE(QuietProfileChangedByUser(L"", kPriorityProfile, true)) << "unavailable service does not drop ownership";
    EXPECT_FALSE(QuietProfileChangedByUser(kPriorityProfile, kPriorityProfile, true)) << "matching target stays active";
    EXPECT_FALSE(QuietProfileChangedByUser(kQuietProfile, kPriorityProfile, false)) << "pre-existing AlarmsOnly on Win11 stays active when not ours";
    EXPECT_TRUE(QuietProfileChangedByUser(kQuietProfile, kPriorityProfile, true)) << "user switching our PriorityOnly to AlarmsOnly hands over control";
    EXPECT_TRUE(QuietProfileChangedByUser(kQuietProfileOff, kPriorityProfile, true)) << "user turning DND off hands over control";
    EXPECT_TRUE(QuietProfileChangedByUser(kQuietProfileOff, kPriorityProfile, false)) << "user turning pre-existing DND off clears quietReady";
}

TEST(QuietProfileTest, PollerRunsOffCallingThreadAndCoalesces)
{
    using namespace atrium;
    const auto callerId = std::this_thread::get_id();
    std::mutex mu;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    std::thread::id workerId;
    std::atomic<int> calls{0};

    QuietProfilePoller poller(
        [&] {
            ++calls;
            std::unique_lock lock(mu);
            workerId = std::this_thread::get_id();
            entered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return release; });
            return std::wstring(kQuietProfileOff);
        },
        false);

    poller.Request();
    {
        std::unique_lock lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered; })) << "worker started query";
    }
    EXPECT_NE(workerId, callerId) << "query runs off the calling thread";
    EXPECT_FALSE(poller.TakeLatest().has_value()) << "TakeLatest does not block while query is in flight";
    poller.Request();
    poller.Request();
    EXPECT_EQ(calls.load(), 1) << "requests coalesce while a query is in flight";

    {
        std::lock_guard lock(mu);
        release = true;
    }
    cv.notify_all();

    std::optional<std::wstring> sample;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!sample && std::chrono::steady_clock::now() < deadline) {
        sample = poller.TakeLatest();
        if (!sample)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(sample.has_value()) << "completed query publishes latest sample";
    EXPECT_EQ(*sample, kQuietProfileOff);
    EXPECT_FALSE(poller.TakeLatest().has_value()) << "TakeLatest consumes sample once";
    EXPECT_EQ(calls.load(), 1) << "no extra query ran after coalesced requests";
}

TEST(QuietProfileTest, PollerInvalidateDiscardsInFlightSample)
{
    using namespace atrium;
    std::mutex mu;
    std::condition_variable cv;
    int callCount = 0;
    bool firstEntered = false;
    bool releaseFirst = false;

    QuietProfilePoller poller(
        [&] {
            std::unique_lock lock(mu);
            const int n = ++callCount;
            if (n == 1) {
                firstEntered = true;
                cv.notify_all();
                cv.wait(lock, [&] { return releaseFirst; });
                return std::wstring(kQuietProfileOff);
            }
            return std::wstring(kPriorityProfile);
        },
        false);

    poller.Request();
    {
        std::unique_lock lock(mu);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(2), [&] { return firstEntered; })) << "first query entered";
    }
    poller.Invalidate();
    {
        std::lock_guard lock(mu);
        releaseFirst = true;
    }
    cv.notify_all();

    // Poll until the worker finishes the invalidated first query and accepts a fresh request.
    std::optional<std::wstring> second;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!second && std::chrono::steady_clock::now() < deadline) {
        if (auto got = poller.TakeLatest()) {
            second = std::move(got);
            break;
        }
        poller.Request();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(second.has_value()) << "second query succeeds after invalidation";
    EXPECT_EQ(*second, kPriorityProfile) << "stale pre-invalidation sample was discarded";
}

} // namespace
