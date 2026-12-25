// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "AM9Motion.h"
#include "ServiceBroker.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/Variant.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <limits>

namespace AM9
{
// MEMC outputs packed SBS/TAB over ordinary progressive HDMI timings.
// Prefer a full UHD canvas; use a 1080p mode if it is the only allowed
// matching timing. Never invent timings or choose a frame-packed mode.
inline RESOLUTION FindCadenceResolution(double target,bool filter=true)
{
  auto& gfx=CServiceBroker::GetWinSystem()->GetGfxContext();
  const auto settings=CServiceBroker::GetSettingsComponent()->GetSettings();
  const auto whitelist=settings->GetList(CSettings::SETTING_VIDEOSCREEN_WHITELIST);
  auto& display=CDisplaySettings::GetInstance();
  std::vector<RESOLUTION> candidates;
  gfx.GetAllowedResolutions(candidates);
  RESOLUTION best=RES_INVALID;
  int penalty=std::numeric_limits<int>::max();
  for(const auto candidate:candidates)
  {
    if(candidate<RES_DESKTOP)continue;
    const auto& mode=display.GetResolutionInfo(candidate);
    if(!(mode.dwFlags&D3DPRESENTFLAG_PROGRESSIVE) ||
       (mode.dwFlags&D3DPRESENTFLAG_MODEMASK) ||
       mode.iScreenWidth<1920 || mode.iScreenHeight<1080 ||
       !CadenceMatch(mode.fRefreshRate,target))
      continue;
    if(filter && !whitelist.empty())
    {
      const auto name=display.GetStringFromRes(candidate);
      if(std::none_of(whitelist.begin(),whitelist.end(),
                     [&](const CVariant& entry){return entry.asString()==name;}))
        continue;
    }
    const int score=std::abs(mode.iScreenWidth-3840)+std::abs(mode.iScreenHeight-2160);
    if(score<penalty)
    {
      best=candidate;
      penalty=score;
    }
  }
  return best;
}

struct CadenceChoice
{
  double fps;
  bool doubled;
  bool repeatFilm;
};

// The doubled mode falls back to 60 Hz when it cannot be displayed. Return
// the message which tells the user what to change, 0 when it is available.
inline int CadenceProblem(double target)
{
  const auto settings=CServiceBroker::GetSettingsComponent()->GetSettings();
  if(settings->GetInt("videoplayer.am9memccadence")!=1)return 0;
  if(settings->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE)==ADJUST_REFRESHRATE_OFF)
    return CadenceMatch(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS(),target)?0:39864;
  if(FindCadenceResolution(target)!=RES_INVALID)return 0;
  return FindCadenceResolution(target,false)!=RES_INVALID?39863:39862;
}

inline CadenceChoice PlaybackCadence(double source,bool stereo)
{
  const auto settings=CServiceBroker::GetSettingsComponent()->GetSettings();
  const bool requested=WantsDouble(settings->GetInt("videoplayer.am9memccadence"),stereo);
  if(requested)
  {
    const double target=Target(source,true);
    const auto& gfx=CServiceBroker::GetWinSystem()->GetGfxContext();
    const bool adjust=settings->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE)
                         !=ADJUST_REFRESHRATE_OFF;
    if(adjust?FindCadenceResolution(target)!=RES_INVALID:CadenceMatch(gfx.GetFPS(),target))
      return {target,true,false};
    // Keep the 60 Hz transport and the original PTS. With refresh
    // switching disabled, only repeat on an already matching display.
    const double transport=Target(source);
    if(FilmRate(source) && (adjust?FindCadenceResolution(transport)!=RES_INVALID:
                                   CadenceMatch(gfx.GetFPS(),transport)))
      return {transport,false,true};
  }
  return {Target(source),false,false};
}

inline RESOLUTION SelectCadenceResolution(float target,int width,int height,bool stereo,bool doubled)
{
  if(doubled)
  {
    const auto res=FindCadenceResolution(target);
    if(res!=RES_INVALID)return res;
  }
  return CResolutionUtils::ChooseBestResolution(target,width,height,stereo);
}
} // namespace AM9
