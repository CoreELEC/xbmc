// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "AM9Motion.h"
#include <memory>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace AM9
{
// Quarter, eighth and sixteenth size luma of one eye, with repeated edges.
// Samples hold 64 times the source average, so differences fit 16 bits.
struct EyeLuma
{
  static constexpr int PAD=12;
  static constexpr float WHITE=16320.f;
  struct Plane
  {
    int w{},h{},stride{};
    std::vector<int16_t> data;
    void Init(int width,int height)
    {
      w=width;
      h=height;
      stride=w+2*PAD;
      data.resize(size_t(stride)*(h+2*PAD));
    }
    int16_t* Row(int y){return data.data()+size_t(y+PAD)*stride+PAD;}
    const int16_t* Row(int y) const {return data.data()+size_t(y+PAD)*stride+PAD;}
    void Extend()
    {
      for(int y=0;y<h;++y)
      {
        int16_t* row=Row(y);
        std::fill_n(row-PAD,PAD,row[0]);
        std::fill_n(row+w,PAD,row[w-1]);
      }
      for(int y=1;y<=PAD;++y)
      {
        std::copy_n(Row(0)-PAD,stride,Row(-y)-PAD);
        std::copy_n(Row(h-1)-PAD,stride,Row(h-1+y)-PAD);
      }
    }
  } level[3];
  void Build(const uint8_t* src,int stride,int width,int height)
  {
    level[0].Init(width/4,height/4);
    for(int y=0;y<level[0].h;++y)
    {
      const uint8_t* s=src+size_t(y)*4*stride;
      int16_t* out=level[0].Row(y);
      int x=0;
#if defined(__ARM_NEON)
      for(;x+8<=level[0].w;x+=8,s+=32)
      {
        uint16x8_t left=vpaddlq_u8(vld1q_u8(s)),right=vpaddlq_u8(vld1q_u8(s+16));
        for(int k=1;k<4;++k)
        {
          left=vpadalq_u8(left,vld1q_u8(s+k*stride));
          right=vpadalq_u8(right,vld1q_u8(s+k*stride+16));
        }
        vst1q_s16(out+x,vreinterpretq_s16_u16(vshlq_n_u16(vpaddq_u16(left,right),2)));
      }
#endif
      for(;x<level[0].w;++x,s+=4)
      {
        int sum=0;
        for(int k=0;k<4;++k)
          sum+=s[k*stride]+s[k*stride+1]+s[k*stride+2]+s[k*stride+3];
        out[x]=static_cast<int16_t>(sum*4);
      }
    }
    level[0].Extend();
    for(int n=1;n<3;++n)
    {
      const Plane& from=level[n-1];
      Plane& to=level[n];
      to.Init(std::max(1,from.w/2),std::max(1,from.h/2));
      for(int y=0;y<to.h;++y)
      {
        const int16_t *p=from.Row(2*y),*q=from.Row(2*y+1);
        int16_t* out=to.Row(y);
        for(int x=0;x<to.w;++x)
          out[x]=static_cast<int16_t>((p[2*x]+p[2*x+1]+q[2*x]+q[2*x+1]+2)>>2);
      }
      to.Extend();
    }
  }
};
using StereoLuma=std::array<EyeLuma,2>;

// RIFE barely reports a motion below one pixel of its own input, eleven
// source pixels in stereo. Start from its vectors and align them on the
// source pictures, from wide areas to small ones. This runs on the CPU while
// the pair waits for its turn: on the GPU it competes with the refresh.
class Aligner
{
  typedef int16_t Lanes __attribute__((vector_size(16)));
  typedef float Quad __attribute__((vector_size(16)));
  struct Vector {float x,y;};
  struct Field
  {
    int w{},h{};
    std::vector<Vector> v;
    // Same positions as a linear GL texture with clamped edges.
    Vector At(float x,float y) const
    {
      x=std::clamp(x-.5f,0.f,float(w-1));
      y=std::clamp(y-.5f,0.f,float(h-1));
      const int i=int(x),j=int(y),r=std::min(i+1,w-1)-i,d=(std::min(j+1,h-1)-j)*w;
      const Vector* p=&v[size_t(j)*w+i];
      x-=i;
      y-=j;
      const float a=(1-x)*(1-y),b=x*(1-y),c=(1-x)*y,e=x*y;
      return {a*p[0].x+b*p[r].x+c*p[d].x+e*p[d+r].x,
              a*p[0].y+b*p[r].y+c*p[d].y+e*p[d+r].y};
    }
  } net,field[3];

  static Lanes Load(const int16_t* p)
  {
    Lanes v;
    std::memcpy(&v,p,sizeof(v));
    return v;
  }
  // Rounded product by a fraction of 32768.
  static Lanes Scale(Lanes a,Lanes b)
  {
#if defined(__ARM_NEON)
    return (Lanes)vqrdmulhq_s16((int16x8_t)a,(int16x8_t)b);
#else
    Lanes r;
    for(int k=0;k<8;++k)r[k]=static_cast<int16_t>((a[k]*b[k]+16384)>>15);
    return r;
#endif
  }
  // Corners of the two sample patches, half of the motion on each picture.
  struct Corners
  {
    const int16_t *a,*b;
    int strideA,strideB;
    Lanes ax,ay,bx,by;
  };
  template<int ROWS> static inline Corners Place(const EyeLuma::Plane& a,const EyeLuma::Plane& b,
                                                 float x,float y,Vector v)
  {
    // Positive coordinates in the padded plane: truncation rounds down.
    constexpr float pad=EyeLuma::PAD,rise=pad-ROWS/2;
    const Quad low={1.f,1.f,1.f,1.f};
    const Quad high={a.w+2*pad-10.f,a.h+2*pad-ROWS-2.f,b.w+2*pad-10.f,b.h+2*pad-ROWS-2.f};
    const Quad half={-.5f*v.x,-.5f*v.y,.5f*v.x,.5f*v.y};
    Quad p=Quad{x+pad-2.f,y+rise,x+pad-2.f,y+rise}+half;
    p=p<low?low:p;
    p=p>high?high:p;
    typedef int Ints __attribute__((vector_size(16)));
    const Ints whole=__builtin_convertvector(p,Ints);
    const Ints part=__builtin_convertvector((p-__builtin_convertvector(whole,Quad))*32767.f,Ints);
    return {a.data.data()+ptrdiff_t(whole[1])*a.stride+whole[0],
            b.data.data()+ptrdiff_t(whole[3])*b.stride+whole[2],a.stride,b.stride,
            Lanes{}+int16_t(part[0]),Lanes{}+int16_t(part[1]),
            Lanes{}+int16_t(part[2]),Lanes{}+int16_t(part[3])};
  }
  // Rows of eight linear samples, one pixel apart, from a fractional corner.
  template<int ROWS> static inline void Patch(const int16_t* s,int stride,Lanes fx,Lanes fy,Lanes* out)
  {
    Lanes above=Load(s);
    above+=Scale(Load(s+1)-above,fx);
#pragma GCC unroll 8
    for(int k=0;k<ROWS;++k)
    {
      s+=stride;
      Lanes row=Load(s);
      row+=Scale(Load(s+1)-row,fx);
      out[k]=above+Scale(row-above,fy);
      above=row;
    }
  }
  static inline Lanes Gap(Lanes a,Lanes b)
  {
    const Lanes most=Lanes{}+int16_t(EyeLuma::WHITE*.15f);
#if defined(__ARM_NEON)
    return (Lanes)vminq_s16(vabdq_s16((int16x8_t)a,(int16x8_t)b),(int16x8_t)most);
#else
    Lanes d=a-b;
    d=d<0?-d:d;
    return d<most?d:most;
#endif
  }
  static inline int Total(Lanes v)
  {
#if defined(__ARM_NEON)
    return vaddlvq_s16((int16x8_t)v);
#else
    return v[0]+v[1]+v[2]+v[3]+v[4]+v[5]+v[6]+v[7];
#endif
  }
  template<int FIRST> static inline Quad Three(Lanes v)
  {
#if defined(__ARM_NEON)
    const int16x8_t t=vextq_s16((int16x8_t)v,(int16x8_t)v,FIRST);
    return (Quad)vcvtq_f32_s32(vmovl_s16(vget_low_s16(t)));
#else
    return Quad{float(v[FIRST]),float(v[FIRST+1]),float(v[FIRST+2]),0.f};
#endif
  }
  // Mean absolute difference on 5 by 3 samples.
  static float Cost(const EyeLuma::Plane& a,const EyeLuma::Plane& b,float x,float y,Vector v)
  {
    const Corners c=Place<3>(a,b,x,y,v);
    Lanes p[3],q[3];
    Patch<3>(c.a,c.strideA,c.ax,c.ay,p);
    Patch<3>(c.b,c.strideB,c.bx,c.by,q);
    const Lanes used={-1,-1,-1,-1,-1,0,0,0};
    const Lanes sum=(Gap(p[0],q[0])+Gap(p[1],q[1])+Gap(p[2],q[2]))&used;
    return Total(sum)*(1.f/(15.f*EyeLuma::WHITE));
  }
  // One least squares step on 3 by 3 samples. Also the difference before it.
  static Vector Step(const EyeLuma::Plane& a,const EyeLuma::Plane& b,float x,float y,Vector v,
                     float& difference)
  {
    const Corners c=Place<5>(a,b,x,y,v);
    Lanes p[5],q[5],s[5];
    Patch<5>(c.a,c.strideA,c.ax,c.ay,p);
    Patch<5>(c.b,c.strideB,c.bx,c.by,q);
#pragma GCC unroll 5
    for(int k=0;k<5;++k)s[k]=p[k]+q[k];
    const Lanes used={-1,-1,-1,-1,-1,0,0,0};
    const Lanes sum=(Gap(p[1],q[1])+Gap(p[2],q[2])+Gap(p[3],q[3]))&used;
    difference=Total(sum)*(1.f/(15.f*EyeLuma::WHITE));
    constexpr float unit=1.f/EyeLuma::WHITE;
    Quad xx{},xy{},yy{},rx{},ry{};
#pragma GCC unroll 3
    for(int k=1;k<4;++k)
    {
      const Quad d=Three<1>(p[k]-q[k])*unit;
      const Quad gx=(Three<2>(s[k])-Three<0>(s[k]))*(unit*.25f);
      const Quad gy=(Three<1>(s[k+1])-Three<1>(s[k-1]))*(unit*.25f);
      const Quad w=1.f/(1.f+200.f*d*d);
      const Quad wx=w*gx,wy=w*gy;
      xx+=wx*gx;
      xy+=wx*gy;
      yy+=wy*gy;
      rx+=wx*d;
      ry+=wy*d;
    }
    auto total=[](Quad t){return t[0]+t[1]+t[2];};
    const float hx=total(xx)+.0001f,hy=total(yy)+.0001f,h=total(xy);
    const float gx=total(rx),gy=total(ry),scale=1.f/(hx*hy-h*h);
    return {std::clamp((hy*gx-h*gy)*scale,-1.f,1.f),std::clamp((hx*gy-h*gx)*scale,-1.f,1.f)};
  }

public:
  static constexpr int CELL=12;
  // Match good enough to keep the wider vector, distance in pixels of a level
  // below which two vectors count as one, and a step too small to continue.
  static constexpr float GOOD=.012f,NEAR=.25f,STILL=.05f;
  static int Cells(int extent,int cell=CELL){return (extent+cell-1)/cell;}
  // Network vectors in, source pixel vectors at the same instant out.
  void Run(const EyeLuma& a,const EyeLuma& b,const FlowHalf* flow,int netWidth,
           float fitX,float fitY,int width,int height,FlowHalf* out)
  {
    net.w=netWidth;
    net.h=netWidth/2;
    net.v.resize(size_t(net.w)*net.h);
    const float sx=width/(fitX*net.w),sy=height/(fitY*net.h);
    for(size_t k=0;k<net.v.size();++k)
      net.v[k]={float(flow[4*k])*sx,float(flow[4*k+1])*sy};
    struct Level {int cell,plane,rounds;float reach;};
    static constexpr Level levels[]={{64,2,5,1.f},{24,1,3,.75f},{CELL,0,1,.75f}};
    for(int n=0;n<3;++n)
    {
      const Level& l=levels[n];
      const EyeLuma::Plane &pa=a.level[l.plane],&pb=b.level[l.plane];
      const float unit=float(4<<l.plane),down=1.f/unit;
      Field& f=field[n];
      f.w=Cells(width,l.cell);
      f.h=Cells(height,l.cell);
      f.v.resize(size_t(f.w)*f.h);
      const float stepX=1.f/f.w,stepY=1.f/f.h;
      for(int j=0;j<f.h;++j)for(int i=0;i<f.w;++i)
      {
        const float u=(i+.5f)*stepX,t=(j+.5f)*stepY;
        const float x=u*width*down-.5f,y=t*height*down-.5f;
        auto network=[&]{
          const Vector p=net.At(((u-.5f)*fitX+.5f)*net.w,((t-.5f)*fitY+.5f)*net.h);
          return Vector{p.x*down,p.y*down};
        };
        Vector v;
        if(!n)v=network();
        else
        {
          const Field& wider=field[n-1];
          const float wx=u*wider.w,wy=t*wider.h;
          v=wider.At(wx,wy);
          v={v.x*down,v.y*down};
          float best=Cost(pa,pb,x,y,v);
          if(best>GOOD)
          {
            // On a contour, a neighbour holds the motion of the right surface.
            Vector tried[6]={v};
            int count=1;
            best-=.002f;
            for(int k=0;k<5;++k)
            {
              Vector c;
              if(!k)c=network();
              else
              {
                c=wider.At(wx+(k==1?-1:k==2?1:0),wy+(k==3?-1:k==4?1:0));
                c={c.x*down,c.y*down};
              }
              bool known=false;
              for(int m=0;m<count;++m)
                known|=std::abs(c.x-tried[m].x)+std::abs(c.y-tried[m].y)<NEAR;
              if(known)continue;
              tried[count++]=c;
              const float cost=Cost(pa,pb,x,y,c)+(k?.002f:0.f);
              if(cost<best){best=cost;v=c;}
            }
          }
        }
        const Vector from=v;
        // Every step also checks the previous one. Check a large last step too.
        float after=1.f;
        Vector last=v;
        for(int k=0;k<l.rounds;++k)
        {
          float now;
          const Vector move=Step(pa,pb,x,y,v,now);
          if(now>after+.003f){v=last;break;}
          after=now;
          last=v;
          v={v.x+move.x,v.y+move.y};
          const float size=std::abs(move.x)+std::abs(move.y);
          if(size<STILL)break;
          if(k+1==l.rounds && size>.5f)
          {
            now=Cost(pa,pb,x,y,v);
            if(now>after+.003f)v=last;
            else after=now;
          }
        }
        // The network is wrong by about one of its pixels, not by more.
        // Without a match (hidden surface, extreme motion) its smooth vectors
        // tear less than cells that each settle on their own.
        const float dx=v.x-from.x,dy=v.y-from.y,drift=dx*dx+dy*dy;
        if(drift>l.reach*l.reach)
        {
          const float part=l.reach/std::sqrt(drift);
          v={from.x+dx*part,from.y+dy*part};
        }
        if(after>.03f)
        {
          float doubt=std::min((after-.03f)*20.f,1.f);
          doubt*=doubt*(3.f-2.f*doubt);
          const Vector neural=network();
          v={v.x+(neural.x-v.x)*doubt,v.y+(neural.y-v.y)*doubt};
        }
        f.v[size_t(j)*f.w+i]={v.x*unit,v.y*unit};
      }
    }
    for(const Vector& v:field[2].v)
    {
      out[0]=FlowHalf(v.x);
      out[1]=FlowHalf(v.y);
      out[2]=FlowHalf(.5f);
      out[3]=FlowHalf(1.f);
      out+=4;
    }
  }
};
}
