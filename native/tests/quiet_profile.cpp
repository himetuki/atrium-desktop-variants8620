// Do Not Disturb ownership and restoration across Windows profile generations.

#include "shell/system_chrome.h"

#include <gtest/gtest.h>

#include <string>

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

} // namespace
