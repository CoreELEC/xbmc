/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "GUIPassword.h"
#include "ServiceBroker.h"
#include "profiles/ProfileManager.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/SettingSection.h"
#include "view/ViewStateSettings.h"

#include <string_view>

namespace KODI::VIDEO::SUBTITLES
{
inline bool IsBrightnessSetting(std::string_view id)
{
  return id.starts_with("subtitles.hdradaptive");
}

inline SettingLevel GetBrightnessSettingLevel()
{
  const auto level = CViewStateSettings::GetInstance().GetSettingLevel();
  const auto profiles = CServiceBroker::GetSettingsComponent()->GetProfileManager();
  const auto lock = profiles->GetCurrentProfile().settingsLockLevel();
  if (level < SettingLevel::Advanced || lock == SettingsLock::NONE ||
      g_passwordManager.IsMasterLockUnlocked(false))
    return level;

  // Playback controls stay available without prompting for the master code.
  if (lock == SettingsLock::EXPERT)
    return SettingLevel::Advanced;
  return SettingLevel::Basic;
}

inline SettingGroupList GetBrightnessSettingsGroups(SettingLevel level)
{
  const auto section = CServiceBroker::GetSettingsComponent()->GetSettings()->GetSection("player");
  if (!section || level < SettingLevel::Advanced)
    return {};

  for (const auto& category : section->GetCategories(level))
  {
    if (category->GetId() != "subtitles" || !category->CanAccess())
      continue;

    SettingGroupList groups;
    for (const auto& group : category->GetGroups(level))
    {
      if (group->GetId().starts_with("hdradaptive"))
        groups.emplace_back(group);
    }
    return groups;
  }
  return {};
}
} // namespace KODI::VIDEO::SUBTITLES
