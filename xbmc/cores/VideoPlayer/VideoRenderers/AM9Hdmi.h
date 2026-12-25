// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <chrono>
#include <mutex>
#include <string_view>

namespace AM9
{
// RenderManager teardown and the native GUI stereo reset can run in either order.
class PackedSignal
{
  using Clock=std::chrono::steady_clock;
  std::mutex mutex;
  bool packed{};
  Clock::time_point released{};
public:
  bool Leaving()
  {
    std::lock_guard lock(mutex);
    return packed || Clock::now()<released;
  }

  template<class Send>
  bool Write(std::string_view command,bool memc,Send send)
  {
    std::lock_guard lock(mutex);
    const bool off=command=="3doff";
    if (off && Clock::now()<released) return true;
    if (!send()) return false;
    if (off)
    {
      if (packed) released=Clock::now()+std::chrono::seconds(2);
      packed=false;
    }
    else
    {
      released={};
      packed=command!="3dfp" && (memc || packed);
    }
    return true;
  }
};
inline PackedSignal packedSignal;

class Hdmi3D
{
public:
  enum class Mode { Off, SBS, TAB };
  using Clock=std::chrono::steady_clock;

  template<class Send>
  void Update(Mode mode,bool reset,Send send,Clock::time_point now=Clock::now())
  {
    if (mode!=requested || reset)
    {
      requested=mode;
      pending=mode!=active || (reset && mode!=Mode::Off);
      attempts=0;
    }
    if (!pending || (attempts && now<retry)) return;
    const char* command=mode==Mode::SBS ? "3dlr" : mode==Mode::TAB ? "3dtb" : "3doff";
    if (send(command))
    {
      active=mode;
      pending=false;
    }
    else
    {
      retry=now+std::chrono::milliseconds(500);
      pending=++attempts<3;
    }
  }

private:
  Mode active{Mode::Off},requested{Mode::Off};
  bool pending{};
  int attempts{};
  Clock::time_point retry{};
};
}
