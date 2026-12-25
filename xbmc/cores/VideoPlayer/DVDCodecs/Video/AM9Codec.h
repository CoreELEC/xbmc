// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DVDVideoCodec.h"
#include "DVDStreamInfo.h"
#include "AM9Motion.h"
#include "ServiceBroker.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"

namespace AM9
{
inline bool IsMVC(const CDVDStreamInfo& h)
{
  return h.stereo_mode=="block_lr" || h.stereo_mode=="block_rl" ||
         h.codec_tag==MKTAG('A','M','V','C') || h.codec_tag==MKTAG('M','V','C','1');
}
inline bool IsTAB(const CDVDStreamInfo& h)
{
  return h.stereo_mode=="top_bottom" || h.stereo_mode=="bottom_top";
}
inline bool StereoSource(const CDVDStreamInfo& h)
{
  return IsMVC(h) || IsTAB(h) || h.stereo_mode=="left_right" || h.stereo_mode=="right_left";
}
inline bool AnnexMVC(const CDVDStreamInfo& h)
{
  if (h.codec_tag==MKTAG('A','M','V','C')) return true;
  const auto* p=h.extradata.GetData();
  const auto n=h.extradata.GetSize();
  return p && n>=4 && !p[0] && !p[1] && (p[2]==1 || (!p[2] && p[3]==1));
}
inline int Level(const CDVDStreamInfo& h)
{
  if (h.cryptoSession || h.externalInterfaces || h.interlaced || h.fpsscale<=0 ||
      h.fpsrate<=0 || h.bitdepth>8 || h.hdrType!=StreamHdrType::HDR_TYPE_NONE ||
      h.width<32 || h.height<32 || h.height>(IsTAB(h)?2160:1088) || h.orientation!=0 ||
      (h.codec!=AV_CODEC_ID_H264 && h.codec!=AV_CODEC_ID_HEVC &&
       h.codec!=AV_CODEC_ID_MPEG2VIDEO))
    return 0;
  const double fps=double(h.fpsrate)/h.fpsscale;
  if (fps<23 || fps>30.1) return 0;
  bool packed=h.stereo_mode=="left_right" || h.stereo_mode=="right_left";
  const bool mvc=IsMVC(h), tab=IsTAB(h);
  if (tab && (mvc || h.width%2 || h.height%4 || h.height<64)) return 0;
  if (h.width>(packed?3840:1920) ||
      (!mvc && !tab && !packed && !h.stereo_mode.empty() && h.stereo_mode!="mono"))
    return 0;
  if (mvc && (h.codec!=AV_CODEC_ID_H264 ||
              (!AnnexMVC(h) && (h.extradata.GetSize()<7 || h.extradata.GetData()[0]!=1))))
    return 0;
  const auto settings=CServiceBroker::GetSettingsComponent()->GetSettings();
  const int level=settings->GetInt(mvc || tab || packed ? "videoplayer.am9memc3d" : "videoplayer.am9memc2d");
  return level>=1 && level<=4 ? level : 0;
}
std::unique_ptr<CDVDVideoCodec> Create(CProcessInfo&, CDVDStreamInfo&, CDVDCodecOptions&);
}
