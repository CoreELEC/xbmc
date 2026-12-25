// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace AM9
{
// Keep references, never copy pixels or wait for the NPU on the render thread.
template<class Picture>
class StereoLead
{
  std::array<Picture,6> slots{};
  unsigned head{}, count{};
  bool primed{};
public:
  void Clear()
  {
    for(auto& slot:slots) slot.Reset();
    head=count=0;
    primed=false;
  }
  bool Started() const { return primed; }
  unsigned Size() const { return count; }
  bool Pop(Picture& out)
  {
    if(!count) return false;
    out.CopyRef(slots[head]);
    slots[head].Reset();
    head=(head+1)%slots.size();
    --count;
    return true;
  }
  // Prime once before Kodi starts the media clock. After the initial
  // burst, publish each pair immediately, even while ADLA is working.
  bool Prime(const Picture& in,Picture& out)
  {
    slots[(head+count)%slots.size()].CopyRef(in);
    ++count;
    primed=count==slots.size();
    return primed && Pop(out);
  }
};

// A pair is selected by source PTS. The presentation clock, not the
// decoder, determines which interpolation instant belongs to this refresh.
inline bool MVCPairDue(double pts,double sample)
{
  return pts<=sample+1000.0; // Matroska timecodes have millisecond precision.
}
inline float MVCPhase(double sample,double pts,double duration)
{
  if(duration<=0.0)return 0.f;
  if(sample>=pts+duration-1000.0)return 1.f;
  return static_cast<float>(std::clamp((sample-pts)/duration,0.0,1.0));
}

inline bool WantsDouble(int setting,bool stereo)
{
  return setting==1 || (setting==2 && stereo);
}

inline bool FilmRate(double fps)
{
  return std::abs(fps-24000.0/1001)<.01 || std::abs(fps-24.0)<.01;
}

// Quantize the presentation time, never the audio or HDMI clock.
// Two intervals at 5:2 produce A, AB, B, B, BC. Both B slots use
// the same source texture. Keep quarter steps across a skipped unit.
inline float FilmPhase(float phase,unsigned steps)
{
  if(!steps)return phase;
  const float scale=static_cast<float>(steps);
  return std::round(phase*scale)/scale;
}

struct MVCClock
{
  uint64_t stream{},tick{};
  int64_t step{};
  double origin{},period{},pts{},bias{};
  bool valid{},locked{};
  void Reset(){*this=MVCClock{};}
  // Quantize the media clock to the HDMI refresh lattice. Retain the same
  // tick on repeated draws or pause; a forward stall advances directly
  // to the current media time, not through an obsolete queue of phases.
  double Sample(double clock,double first,double fps,uint64_t id,bool hold,bool force)
  {
    const double p=1000000.0/std::max(1.0,fps);
    if(!valid || stream!=id || force || std::abs(p-period)>1.0 ||
       (!hold && step>0 && clock<pts-500000.0))
    {
      valid=true;
      stream=id;
      origin=first;
      period=p;
      step=0;
      pts=first;
      locked=false;
      ++tick;
      if(force || hold)return pts;
    }
    if(hold)return pts;
    // Playback starts and audio corrections leave an arbitrary offset
    // between the media clock and this lattice. Near half a refresh, plain
    // rounding turns microseconds of jitter into repeated and skipped ticks.
    // Round around the tracked offset instead.
    const double at=(clock-origin)/period;
    if(!locked)
    {
      bias=at-std::round(at);
      locked=true;
    }
    const auto n=std::max<int64_t>(0,std::llround(at-bias));
    if(n>step)
    {
      tick+=static_cast<uint64_t>(n-step);
      step=n;
      pts=origin+step*period;
    }
    // Follow slow drift, move away quickly from a new half-refresh offset,
    // and ignore the lead before the first source timestamp.
    const double error=at-bias-static_cast<double>(n);
    if(std::abs(error)<=.5)
      bias+=error*(std::abs(error)>.4?.5:.02);
    // Bound the A/V offset with a single skipped or repeated tick. Whole
    // periods keep the interpolation phases on the same source lattice.
    if(bias>.75)
    {
      origin+=period;
      bias-=1.0;
    }
    else if(bias<-.75)
    {
      origin-=period;
      bias+=1.0;
      ++step;
    }
    return pts;
  }
};

// Media time of the latest refresh, published by the renderer for the codec
// that feeds it. A reader of another stream never sees a stale lead.
struct MVCPresented
{
  std::atomic<int64_t> pts{};
  std::atomic<uint64_t> stream{};
  void Publish(uint64_t id,double at)
  {
    pts.store(std::llround(at),std::memory_order_relaxed);
    stream.store(id,std::memory_order_release);
  }
  bool Read(uint64_t id,double& at) const
  {
    if(stream.load(std::memory_order_acquire)!=id)return false;
    at=static_cast<double>(pts.load(std::memory_order_relaxed));
    return true;
  }
};
inline MVCPresented mvcPresented;

// The MVC firmware decodes close to real time. When it falls behind, the
// startup lead drains, every pair arrives after its interval and nothing is
// interpolated until the decoder happens to outrun the film again. Decoded
// pictures cannot buy time back; an isolated non-reference access unit that
// never reaches the decoder returns one source period, and the pair around
// it is interpolated across two periods.
class MVCSkip
{
  static constexpr double RESERVE=4.0;   // source periods, of six at startup
  std::vector<double> pending;           // skipped, not yet passed by the output
  double first{-1.0}, recent{-1.0e18};
  double pace{};                         // decoding time of a pair
public:
  // A seek does not change the speed of the decoder.
  void Clear()
  {
    const double kept=pace;
    *this=MVCSkip{};
    pace=kept;
  }
  double Pace() const {return pace;}
  // The interval between two pictures that were both awaited is the decoding
  // time. A picture found ready only tells that the decoder keeps up.
  void Decoded(double interval,bool awaited,double source)
  {
    const double sample=awaited?std::clamp(interval,source*.25,source*3.0):source*.9;
    pace=pace>0.0?pace+(sample-pace)*.03:source*1.05;
  }
  // The compressed buffer holds seconds of film: this packet is displayed
  // long after the decision. Expect the reserve at that moment, from the
  // skips not reached yet and the time the decoder loses until then.
  bool Take(double pts,double newest,double ahead,double source)
  {
    if(first<0.0)first=pts;
    const double gained=static_cast<double>(pending.size());
    const double queued=std::clamp((pts-newest)/source-gained,0.0,240.0);
    const double loss=std::max(0.0,(pace>0.0?pace:source*1.05)-source);
    const double expected=ahead+gained*source-queued*loss;
    // Let the first pictures through. Never skip two neighbours, and space
    // the skips further apart unless pairs are about to expire.
    if(expected>=RESERVE*source || pts<first+source*8.0 ||
       std::abs(pts-recent)<source*(expected<source?1.5:3.5))
      return false;
    recent=pts;
    pending.push_back(pts);
    return true;
  }
  // Retire the skips before this output, true if one of them lies in between.
  bool Crossed(double from,double to)
  {
    bool inside=false;
    pending.erase(std::remove_if(pending.begin(),pending.end(),[&](double pts){
      if(pts>=to)return false;
      inside|=pts>from;
      return true;
    }),pending.end());
    return inside;
  }
};

inline int AdlaMode(int eyes,double fps,bool ultimate,bool hd)
{
  // At film rates one 256-wide inference or two 192-wide inferences fit.
  if (eyes==1 && ultimate) return 4;
  if (hd && (eyes==1 || fps<=25.1)) return 3;
  return 0;
}

inline float AdlaAspect(int width,int height,int eyes)
{
  // Half TAB stores a 16:9 view in 1920x540. Restore its aspect before fitting.
  const float ratio=float(width)/(2.f*eyes*height);
  return eyes==2 && ratio>=1.6f ? ratio*0.5f : ratio;
}

inline double Target(double fps,bool doubled=false)
{
  if(doubled)return fps*2.0;
  return std::abs(fps-23.976)<0.012 || std::abs(fps-29.97)<0.012 ? 60000.0/1001 : 60.0;
}

inline bool CadenceMatch(double mode,double target)
{
  return std::abs(mode-target)<0.01;
}

// Allow millisecond timecode rounding in Matroska without accumulating drift.
inline bool Due(double next,double end) { return next<end-1000.0; }

// Upload a single RGBA16F texel per motion sample. Both anchored
// trajectories only need B-A and the previous-frame visibility.
#if defined(__aarch64__)
using FlowHalf = __fp16;
#else
using FlowHalf = _Float16;
#endif
static_assert(sizeof(FlowHalf)==2);
inline void PackFlow(const float* raw,FlowHalf* out,int w)
{
  for(int y=0;y<w/2;y++,raw+=w*8)
    for(int x=0;x<w;x++,out+=4)
    {
      const auto* p=raw+4*x;
      out[0]=FlowHalf(p[2]-p[0]);
      out[1]=FlowHalf(p[3]-p[1]);
      out[2]=FlowHalf(p[4*w]);
      out[3]=FlowHalf(1.f);
    }
}

// Estimate translation in network pixels from one eye only. A dominant
// RIFE vector is a starting point, not proof of a camera pan. Check it
// against the already prepared green planes without reading decoder DMA.
inline std::array<float,3> Pan192(const float* raw,const float* rgb)
{
  constexpr int w=192,h=96,n=20*10;
  std::array<float,n> xs,ys;
  int k=0;
  for(int y=12;y<92;y+=8)for(int x=18;x<178;x+=8)
  {
    const auto* v=raw+4*(2*w*y+x);
    xs[k]=v[2]-v[0];
    ys[k]=v[3]-v[1];
    if(!std::isfinite(xs[k]) || !std::isfinite(ys[k]))return {};
    ++k;
  }
  auto median=[](auto a){
    auto mid=a.begin()+n/2;
    std::nth_element(a.begin(),mid,a.end());
    return *mid;
  };
  const float mx=median(xs),my=median(ys);
  if(mx*mx+my*my<.36f || std::abs(mx)>16.f || std::abs(my)>12.f)return {};
  int support=0;
  for(int i=0;i<n;++i)
  {
    const float dx=xs[i]-mx,dy=ys[i]-my;
    support+=dx*dx+dy*dy<.16f;
  }
  if(support<130)return {};
  float vx=mx,vy=my;
  // Symmetric subpixel alignment. Reject blank borders, occlusions,
  // flat scenes and fits which would require a large correction.
  for(int pass=0;pass<3;++pass)
  {
    float xx=.001f,xy=0,yy=.001f,rx=0,ry=0,error=0,energy=0;
    for(int y=12;y<88;y+=4)for(int x=20;x<172;x+=4)
    {
      auto sample=[&](int side,float& gx,float& gy){
        const float u=x+side*vx*.5f,v=y+side*vy*.5f;
        const int i=int(u),j=int(v);
        const float a=u-i,b=v-j;
        const auto* p=rgb+3*((side>0?w*h:0)+j*w+i)+1;
        const float l=p[0],r=p[3],s=p[3*w],t=p[3*w+3];
        gx+=.5f*((r-l)*(1-b)+(t-s)*b);
        gy+=.5f*((s-l)*(1-a)+(t-r)*a);
        return (l+(r-l)*a)*(1-b)+(s+(t-s)*a)*b;
      };
      float gx=0,gy=0;
      const float first=sample(-1,gx,gy);
      const float d=first-sample(1,gx,gy);
      const float weight=1.f/(1.f+400.f*d*d);
      xx+=weight*gx*gx;xy+=weight*gx*gy;yy+=weight*gy*gy;
      rx+=weight*d*gx;ry+=weight*d*gy;
      energy+=gx*gx+gy*gy;
      error+=std::min(d*d,.04f);
    }
    if(energy<.25f || !std::isfinite(error+energy))return {};
    if(pass==2)
    {
      if(error>energy*.35f || error>2.f)return {};
      break;
    }
    const float det=xx*yy-xy*xy;
    if(det<1.e-6f)return {};
    vx+=(yy*rx-xy*ry)/det;
    vy+=(xx*ry-xy*rx)/det;
    if(!std::isfinite(vx+vy) || std::abs(vx-mx)>.45f || std::abs(vy-my)>.45f)return {};
  }
  return {vx,vy,std::min(1.f,(support-120)*.025f)};
}

struct AdlaFlow
{
  int width{128};
  float phase{.5f};
  bool exact{};
  std::atomic<bool> ready{false};
  std::array<std::array<float,3>,2> pan{};
  std::vector<FlowHalf> data;
  // Source pixel vectors for each eye on their own grid. Published after
  // data, which stays valid: a pair due earlier keeps the network vectors.
  std::atomic<bool> aligned{false};
  int gridW{},gridH{};
  std::vector<FlowHalf> vectors;
};

struct Image
{
  uint8_t* plane[3]{};
  int stride[3]{};
};

inline bool PackTAB(const Image& src,const Image& dst,int w,int h,bool bottomFirst)
{
  if (w<32 || w>1920 || w%2 || h<64 || h>2160 || h%4) return false;
  for (int k=0;k<3;++k)
  {
    const int width=w>>(k!=0);
    if (!src.plane[k] || !dst.plane[k] || src.stride[k]<width || dst.stride[k]<2*width)
      return false;
  }
  for (int k=0;k<3;++k)
  {
    const int width=w>>(k!=0), rows=(h/2)>>(k!=0);
    for (int y=0;y<rows;++y)
    {
      auto* out=dst.plane[k]+size_t(y)*dst.stride[k];
      const auto* top=src.plane[k]+size_t(y)*src.stride[k];
      std::memcpy(out+bottomFirst*width,top,width);
      std::memcpy(out+(!bottomFirst)*width,top+size_t(rows)*src.stride[k],width);
    }
  }
  return true;
}
}
