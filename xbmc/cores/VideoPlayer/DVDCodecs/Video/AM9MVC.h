// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

// The distribution provides the sources of edge264-mvc. Without them, a
// stream that the hardware decoder refuses plays without interpolation.
#if __has_include("edge264/edge264mvc.h")
#include "edge264/edge264mvc.h"
#else
struct Edge264MvcDecoder;
struct Edge264MvcSettings {int32_t n_threads,max_frame_pixels;};
struct Edge264MvcView {const uint8_t* planes[3];int64_t pts;};
struct Edge264MvcFrame
{
  Edge264MvcView views[2];
  int32_t width_Y,height_Y,width_C,height_C,stride_Y,stride_C,bit_depth_Y,bit_depth_C;
};
enum {EDGE264MVC_OK=0,EDGE264MVC_AGAIN=-1,EDGE264MVC_END=-2,EDGE264MVC_NOMEM=-5};
inline void edge264mvc_default_settings(Edge264MvcSettings*) {}
inline int edge264mvc_open(Edge264MvcDecoder**,const Edge264MvcSettings*) {return EDGE264MVC_NOMEM;}
inline void edge264mvc_close(Edge264MvcDecoder**) {}
inline void edge264mvc_flush(Edge264MvcDecoder*) {}
inline int edge264mvc_send_nal(Edge264MvcDecoder*,const uint8_t*,size_t,int64_t,int64_t) {return EDGE264MVC_NOMEM;}
inline int edge264mvc_send_end(Edge264MvcDecoder*) {return EDGE264MVC_NOMEM;}
inline int edge264mvc_receive_frame(Edge264MvcDecoder*,Edge264MvcFrame*) {return EDGE264MVC_END;}
inline void edge264mvc_release_frame(Edge264MvcDecoder*,Edge264MvcFrame*) {}
#endif

namespace AM9
{
inline int ViewIndex(const Edge264MvcFrame& frame,int eye,bool reverse)
{
  const auto complete=[&](int i){
    const auto& p=frame.views[i].planes;
    return p[0] && p[1] && p[2];
  };
  if (!complete(0)) return -1;
  return complete(1) ? eye^int(reverse) : 0;
}

// Kodi's Matroska demuxer appends the mvcC record to avcC. Keep the
// dependent parameter sets, including after a flush at a seek.
class MVC
{
  Edge264MvcDecoder* decoder{};
  std::vector<std::vector<uint8_t>> headers;
  int length{};
  bool first{true};

  static unsigned Read(const uint8_t* p, int n)
  {
    unsigned v=0;
    while (n--) v=(v<<8)|*p++;
    return v;
  }
  template<class Emit>
  static bool Annex(const uint8_t* p,size_t n,Emit emit)
  {
    size_t start=0,zeros=0;
    for (size_t i=0;i<n;++i)
    {
      if (!p[i]) { ++zeros; continue; }
      if (p[i]==1 && zeros>=2)
      {
        if (start && (i-zeros<=start || !emit(p+start,i-zeros-start))) return false;
        start=i+1;
      }
      else if (!start) return false;
      zeros=0;
    }
    return start && n-zeros>start && emit(p+start,n-zeros-start);
  }
  bool Config(const uint8_t* p, size_t n)
  {
    if (n<7 || *p!=1) return false;
    size_t i=5;
    for (int mask : {31,255})
    {
      if (i>=n) return false;
      int count=p[i++]&mask;
      while (count--)
      {
        if (n-i<2) return false;
        unsigned len=Read(p+i,2);
        i+=2;
        if (!len || len>n-i) return false;
        headers.emplace_back(p+i,p+i+len);
        i+=len;
      }
    }
    return true;
  }
  bool Receive()
  {
    Edge264MvcFrame f{};
    while (true)
    {
      int r=edge264mvc_receive_frame(decoder,&f);
      if (r==EDGE264MVC_AGAIN || r==EDGE264MVC_END) return true;
      if (r!=0) return false;
      if (ready.size()>=24)
      {
        edge264mvc_release_frame(decoder,&f);
        return false;
      }
      ready.push_back(f);
    }
  }
  bool Send(const uint8_t* p,size_t n,int64_t pts)
  {
    nalMask|=uint32_t{1}<<(p[0]&31);
    int r;
    do
    {
      r=edge264mvc_send_nal(decoder,p,n,pts,0);
      if (r<=EDGE264MVC_NOMEM || !Receive()) return false;
    } while (r==EDGE264MVC_AGAIN);
    if ((p[0]&31)==15) ++subsets;
    if ((p[0]&31)==20)
    {
      ++extensions;
      if (r!=EDGE264MVC_OK)
      {
        ++rejected;
        lastError=r;
      }
    }
    return true;
  }
public:
  uint32_t nalMask{};
  unsigned subsets{},extensions{},rejected{};
  int lastError{};
  std::deque<Edge264MvcFrame> ready;
  MVC()=default;
  MVC(const MVC&)=delete;
  MVC& operator=(const MVC&)=delete;
  ~MVC()
  {
    if (decoder)
    {
      Reset();
      edge264mvc_close(&decoder);
    }
  }
  bool Open(const uint8_t* p,size_t n,bool annex=false)
  {
    if ((!p && n) || n>1048576) return false;
    if (annex)
    {
      length=0;
      if (n && !Annex(p,n,[&](const uint8_t* unit,size_t size){
        const int type=unit[0]&31;
        if (type==7 || type==8 || type==15) headers.emplace_back(unit,unit+size);
        return headers.size()<=512;
      })) return false;
    }
    else
    {
      if (!p || n<7 || !Config(p,n)) return false;
      length=(p[4]&3)+1;
      const uint8_t tag[]={'m','v','c','C'};
      auto* ext=std::search(p+6,p+n,tag,tag+4);
      if (ext!=p+n && !Config(ext+4,p+n-ext-4)) return false;
      if (std::none_of(headers.begin(),headers.end(),[](auto& h){return (h[0]&31)==15;}))
        return false;
    }
    Edge264MvcSettings cfg{};
    edge264mvc_default_settings(&cfg);
    cfg.n_threads=3;
    cfg.max_frame_pixels=1920*1080;
    return edge264mvc_open(&decoder,&cfg)==0;
  }
  void Pop()
  {
    edge264mvc_release_frame(decoder,&ready.front());
    ready.pop_front();
  }
  void Reset()
  {
    while (!ready.empty()) Pop();
    if (decoder) edge264mvc_flush(decoder);
    first=true;
  }
  bool Feed(const uint8_t* p,size_t n,int64_t pts)
  {
    if (!p || !n) return false;
    if (first)
    {
      for (auto& h:headers)
        if (!Send(h.data(),h.size(),pts)) return false;
      first=false;
    }
    if (!length) return Annex(p,n,[&](const uint8_t* unit,size_t size){return Send(unit,size,pts);});
    while (n)
    {
      if (n<static_cast<size_t>(length)) return false;
      unsigned len=Read(p,length);
      n-=length;
      p+=length;
      if (len>n || !len || !Send(p,len,pts)) return false;
      p+=len;
      n-=len;
    }
    return true;
  }
  bool End() { return edge264mvc_send_end(decoder)==0 && Receive(); }
  // Split an access unit, false if it is damaged. A zero length size means
  // Annex B, as for Open().
  template<class Emit>
  static bool Units(const uint8_t* p,size_t n,int size,Emit emit)
  {
    if (!p || !n) return false;
    if (!size) return Annex(p,n,emit);
    while (n)
    {
      if (n<static_cast<size_t>(size)) return false;
      const unsigned len=Read(p,size);
      n-=size;
      p+=size;
      if (!len || len>n || !emit(p,static_cast<size_t>(len))) return false;
      p+=len;
      n-=len;
    }
    return true;
  }
};

// Find the access units which neither view uses as a reference. Blu-ray
// streams repeat their parameter sets in front of any picture: an identical
// copy does not change the decoder state, a new content always does.
class MVCUnits
{
  std::map<unsigned,std::vector<uint8_t>> sets;
  std::array<unsigned,64> seen{};

  static unsigned Id(const uint8_t* p,size_t n)
  {
    // The identifier is the first Exp-Golomb code, after profile and level
    // for a sequence parameter set.
    size_t bit=(p[0]&31)==8?8:32;
    const auto next=[&]{const bool set=bit<n*8 && (p[bit>>3]>>(7-(bit&7))&1);++bit;return set;};
    unsigned zeros=0,value=1;
    while (zeros<9 && !next()) ++zeros;
    for (unsigned k=0;k<zeros;++k) value=value*2+next();
    return value-1;
  }
public:
  void Reset() { sets.clear(); seen.fill(0); }
  // Call once for every access unit, in decoding order.
  bool Disposable(const uint8_t* p,size_t n,int size)
  {
    bool base=false,dependent=false,keep=false;
    const bool valid=MVC::Units(p,n,size,[&](const uint8_t* nal,size_t len) {
      const unsigned type=nal[0]&31;
      const bool reference=(nal[0]&0x60)!=0;
      ++seen[type+32*reference];
      if (type==1 || type==14 || type==20)
      {
        base|=type==1;
        dependent|=type==20;
        keep|=reference;
      }
      else if (type==7 || type==8 || type==15)
      {
        auto& known=sets[type*1024+Id(nal,len)];
        if (known.size()!=len || !std::equal(known.begin(),known.end(),nal))
        {
          known.assign(nal,nal+len);
          keep=true;
        }
      }
      // SEI, delimiters and filler. Anything else changes the decoder state.
      else if (type!=6 && type!=9 && type!=12 && type!=24) keep=true;
      return true;
    });
    return valid && base && dependent && !keep;
  }
  // Units per type since the last call, r for the references.
  std::string Summary()
  {
    std::string text;
    for (unsigned k=0;k<seen.size();++k)
      if (seen[k])
        text+=(text.empty()?"":" ")+std::to_string(k%32)+(k>=32?"r=":"=")+std::to_string(seen[k]);
    seen.fill(0);
    return text;
  }
};
}
