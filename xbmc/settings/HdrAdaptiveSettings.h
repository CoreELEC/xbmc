/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include <array>
#include <string_view>

namespace HDR_ADAPTIVE
{
inline constexpr char SCRIPT[] = "special://xbmc/system/hdrsubtitles/service.py";
inline constexpr char PREFIX[] = "subtitles.hdradaptive";
inline constexpr char SNAPSHOT[] = "AdaptiveHDRSubtitles.CoreSettings";
inline constexpr std::array<std::string_view, 19> KEYS{
    "adaptiveenabled", "scenestat",       "videopercentile", "sampleintervalms", "iirweight",
    "curvemode",       "prominence",      "peakprominence",  "p80prominence",    "averagelift",
    "curvefloor",      "curveceiling",    "curvemidpoint",   "curvesaturation",  "dvpolicy",
    "hdr10policy",     "hdr10pluspolicy", "debug_info",      "autohistogram"};
} // namespace HDR_ADAPTIVE
