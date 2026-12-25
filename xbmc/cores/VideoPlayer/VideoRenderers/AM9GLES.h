// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "AM9Rife.h"
#include "AM9Import.h"
#include <chrono>
#include "../DVDCodecs/Video/AM9Motion.h"

namespace AM9
{
// All methods run in Kodi's current GLES context. No CPU readback.
struct GPU
{
  // Sparse asynchronous samples. Poll only after submission, never wait
  // for a result. CPU times include driver backpressure, GPU times do not.
  struct Timings
  {
    using Clock=std::chrono::steady_clock;
    static constexpr GLenum elapsed=0x88BF,disjoint=0x8FBB;
    struct Sample
    {
      GLuint id{};
      bool pending{};
      double cpu{},gpu{};
      unsigned n{},valid{};
      double CPU()const{return n?cpu/n:0.;}
      double GPUms()const{return valid?gpu/valid:0.;}
      void Reset(){cpu=gpu=0.;n=valid=0;}
    };
    Sample samples[3];
    bool supported{},checked{},enabled{},sample{};
    unsigned tick{};
    void Clear()
    {
      for(auto& s:samples)if(s.id)glDeleteQueries(1,&s.id);
      *this=Timings{};
    }
    void Frame(bool active)
    {
      enabled=active;
      sample=active && (++tick%11)==1;
      if(!sample)return;
      if(!checked){
        checked=true;
        GLint n=0;glGetIntegerv(GL_NUM_EXTENSIONS,&n);
        for(int i=0;i<n;++i){
          const auto* ext=glGetStringi(GL_EXTENSIONS,i);
          if(ext && !std::strcmp(reinterpret_cast<const char*>(ext),"GL_EXT_disjoint_timer_query"))
            supported=true;
        }
      }
      if(!supported)return;
      GLint busy=0;glGetQueryiv(elapsed,GL_CURRENT_QUERY,&busy);
      if(busy){sample=false;return;}
      GLint invalid=0;glGetIntegerv(disjoint,&invalid);
      for(auto& s:samples){
        if(!s.id)glGenQueries(1,&s.id);
        if(!s.pending)continue;
        if(invalid){s.pending=false;continue;}
        GLuint ready=0;glGetQueryObjectuiv(s.id,GL_QUERY_RESULT_AVAILABLE,&ready);
        if(ready){
          GLuint ns=0;glGetQueryObjectuiv(s.id,GL_QUERY_RESULT,&ns);
          s.pending=false;
          if(ns && ns<1000000000u){s.gpu+=ns/1e6;++s.valid;}
        }
      }
    }
    struct Scope
    {
      Sample& s;
      bool cpu,query;
      Clock::time_point begin;
      Scope(Timings& t,int index):s(t.samples[index]),cpu(t.enabled),
        query(t.sample && t.supported && !s.pending && s.id)
      {
        if(cpu)begin=Clock::now();
        if(query)glBeginQuery(elapsed,s.id);
      }
      ~Scope()
      {
        if(query){glEndQuery(elapsed);s.pending=true;}
        if(cpu){s.cpu+=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();++s.n;}
      }
    };
  } times;
  Import dma;
  bool skipImport{};
  struct Frame
  {
    uint64_t serial{};
    uint8_t* plane[3]{};
    int stride[3]{};
    int fd{-1},offset[3]{};
    void* buffer{};
    void (*sync)(void*,bool){};
  };
  // Keep the previous pair resident while the next source is uploaded.
  // Alternate reconstruction targets while Kodi samples the previous image.
  Tex external[2],trajectory[2];
  Pass stabilize,guide;
  Tex coarse[2],vectors[2];
  const FlowHalf* adlaData{};
  // Nonzero when adlaData holds aligned vectors on this grid for each eye.
  int gridW{},gridH{};
  std::array<std::array<float,3>,2> pan{};
  bool fieldAligned{},lean{},projectionOnly{},temporal{},stereoRefine{};
  // Only the synthesized stereo picture is reduced under sustained load.
  // Source frames, flow resolution and HDMI timing stay unchanged.
  int warpScale{};
  int slowWindows{};
  int WarpExtent(int n,int alignment) const
  {
    const int numerator=warpScale==0?4:warpScale==1?3:2;
    return std::max(alignment,(n*numerator/4)/alignment*alignment);
  }
  bool ReduceStereoWarp()
  {
    if(!adaptive || views!=2 || warpScale>=2)return false;
    ++warpScale;
    cachedPhase=-1.f;
    return true;
  }
  uint64_t historyEnd[2]{};
  unsigned historyPairs{};
  int adlaWidth{128};
  bool adlaExact{},externalExact{};
  bool useExternal{},reportedAdla{};
  unsigned used{},missed{},refined{};
  Tex src[3][3],targets[2][3],flow,clean,seeds;
  int writeIndex{};
  int nextSlot{};
  float cachedPhase{-1.0f};
  uint64_t keys[3]{},fieldA{},fieldB{};
  int width{},height{},views{},level{};
  GLuint fbo{};
  Pass search,warp,compose,filter,scan;
  Rife net;
  int neuralMode{1},activeMode{};
  bool precise{},precompute{true},adaptive{true};
  int refinement{-1};
  Tex directions,fine[3];
  Pass refine;
  bool Resident(uint64_t id) const {return keys[0]==id || keys[1]==id || keys[2]==id;}
  int Depth() const {return std::min(refinement<0?3:refinement,level==3?3:level==2?2:0);}
  // Reduce only future work. Never release GL resources from inside a draw.
  bool Reduce()
  {
    if(!adaptive)return false;
    if(level==4 && neuralMode>0){--neuralMode;return true;}
    if(Depth()>0){refinement=Depth()-1;return true;}
    return false;
  }
  std::string error;
  bool failed{},rifeReady{},reportedPrior{};
  GLenum prior{};
  uint64_t lastId{}, leftOutput{}, eyeReuse{};
  GLuint packedIds[3]{};
  uint64_t filmSource{};
  unsigned filmRepeats{};
  GLuint filmIds[3]{};
  uint64_t windowId{},streamId{};
  int ceiling{4};
  static int NextLevel(int quality,double target,double display,double elapsed,
                       uint64_t produced,unsigned submitted)
  {
    // A saturated renderer also throttles the producer. Require actual skips
    // so a slow source without queue loss never trips this shortcut.
    if(quality==4 && elapsed>=2.0 && target>=49.0 && display>=target*.97 &&
       produced>=elapsed*target*.30 && produced<=elapsed*target*1.10 &&
       submitted<elapsed*target*.40 && produced>submitted*1.5)
      return 1;
    if(quality<=1 || elapsed<5.0 || target<49.0 || display<target*.97 ||
       produced<elapsed*target*.90 || produced>elapsed*target*1.10 ||
       submitted>=produced*.95 || submitted>=elapsed*target*.95)
      return quality;
    return quality>2 ? 2 : 1;
  }
  double start{},last{};
  unsigned count{},total{},late{},held{},redrawn{};
  double maxGap{};
  const char* stage{};
  static GLenum Drain()
  {
    GLenum first=glGetError();
    if(first!=GL_NO_ERROR)
      for(int n=0;n<16 && glGetError()!=GL_NO_ERROR;n++) {}
    return first;
  }
  bool Check(const char* label)
  {
    const GLenum code=Drain();
    if(code==GL_NO_ERROR)return true;
    error=std::string(label)+" GL error "+std::to_string(code);
    return false;
  }
  void Clear()
  {
    dma.Clear();
    historyEnd[0]=historyEnd[1]=historyPairs=0;
    times.Clear();
    for(auto& set:src)for(auto& t:set)t.Clear();
    for(auto& set:targets)for(auto& t:set)t.Clear();
    for(auto& t:fine)t.Clear();
    for(auto& t:external)t.Clear();
    for(auto& t:trajectory)t.Clear();
    for(auto& t:coarse)t.Clear();
    for(auto& t:vectors)t.Clear();
    guide.Clear();
    stabilize.Clear();
    externalExact=reportedAdla=useExternal=fieldAligned=false;used=missed=refined=0;
    directions.Clear();refine.Clear();
    seeds.Clear();scan.Clear();
    clean.Clear();filter.Clear();flow.Clear();net.Clear();search.Clear();warp.Clear();compose.Clear();
    if(fbo)glDeleteFramebuffers(1,&fbo);
    fbo=0;keys[0]=keys[1]=keys[2]=fieldA=fieldB=0;
    nextSlot=0;cachedPhase=-1.0f;
    failed=rifeReady=reportedPrior=false;
    leftOutput=eyeReuse=0;
    filmSource=0;
    filmRepeats=0;
    lastId=count=total=late=held=redrawn=0;
    maxGap=0;
    start=last=0;
    error.clear();
  }

  bool Init(int w,int h,int eyes,int quality,const char* model)
  {
    width=w;height=h;views=eyes;level=quality;
    activeMode=neuralMode;
    precise=neuralMode>0;
    net.W=neuralMode==2?256:128;
    net.H=neuralMode==2?160:64;
    glGenFramebuffers(1,&fbo);
    for(int p=0;p<3;p++)
    {
      int s=p?2:1;
      for(auto& set:src)set[p].Init(w/s,h/s,GL_R8);
      for(auto& output:targets)
      {
        output[p].Init(WarpExtent(w,2*eyes)/s,WarpExtent(h,2)/s,GL_R8);
        // Kodi's planar shader samples Y.r, U.g and V.a.
        if(p)glTexParameteri(GL_TEXTURE_2D,p==1?GL_TEXTURE_SWIZZLE_G:GL_TEXTURE_SWIZZLE_A,GL_RED);
      }
    }
    const int block=quality==1?64:32;
    flow.Init(((w/eyes+block-1)/block)*eyes,(h+block-1)/block,GL_RGBA8);
    if(!Check("texture allocation"))return false;
    if(quality!=4)
    {
      // Split the 128 candidate offsets into eight independent 16-step lanes.
      if(quality>1)directions.Init(flow.w,flow.h,GL_RGBA8,GL_NEAREST);
      seeds.Init(flow.w*8,flow.h,GL_RGBA8,GL_NEAREST);
      const std::string common=R"(
uniform sampler2D a,b;
uniform vec2 size,grid;
uniform int eyes;
layout(location=0) out vec4 result;
vec2 lo,hi;
float luma(sampler2D s,vec2 p){return textureLod(s,clamp(p,lo,hi)/size,0.).r;}
const vec2 balancedOffsets[8]=vec2[8](
 vec2(-13,6),vec2(6,-6),vec2(-5,-7),vec2(0,-2),vec2(3,4),vec2(-9,1),
 vec2(12,-1),vec2(9,8));
)";
      if(!scan.Init((common+R"(
void main(){
 ivec2 cell=ivec2(gl_FragCoord.xy);
 int lane=cell.x%8;
 vec2 p=(vec2(cell.x/8,cell.y)+.5)*size/grid;
 float ew=size.x/float(eyes);
 lo=vec2(floor(p.x/ew)*ew,0.)+.5;hi=lo+vec2(ew,size.y)-1.;
 vec2 dir=lane<4?vec2(1,0):vec2(0,1);
 if((lane&1)==0)dir=-dir;
 vec4 ref=vec4(luma(a,p+balancedOffsets[0]),luma(b,p+balancedOffsets[1]),
               luma(a,p+balancedOffsets[2]),luma(b,p+balancedOffsets[3]));
 float best=2.;
 vec2 seed=vec2(0.);
 for(int i=1;i<=16;i++){
   float stepSize=float(i+((lane&2)*8));
   vec2 d=dir*stepSize;
   vec4 other=vec4(luma(b,p+balancedOffsets[0]+d),luma(a,p+balancedOffsets[1]-d),
                   luma(b,p+balancedOffsets[2]+d),luma(a,p+balancedOffsets[3]-d));
   float e=dot(min(abs(other-ref),vec4(.24)),vec4(1.))+.00005*stepSize;
   if(e<best){best=e;seed=d;}
 }
 result=vec4((seed+128.)/255.,0.,1.);
})").c_str(),error))return false;
      if(!search.Init((common+R"(
uniform int level;
uniform sampler2D candidates;
layout(location=1) out vec4 pairFlow;
vec2 ref[8],forward,reverse,bestDir;
float cost(vec2 p,vec2 v){
 vec2 errors=vec2(0.);
 for(int i=0;i<8;i++){
   if(i>=6 && level==1)break;
   vec2 q=p+balancedOffsets[i];
   vec2 diff=abs(ref[i]-vec2(luma(b,q+v),luma(a,q-v)));
   errors+=min(diff,vec2(.24));
 }
 float penalty=.0001*dot(abs(v),vec2(1.));
 if(errors.x+penalty<bestDir.x){bestDir.x=errors.x+penalty;forward=v;}
 if(errors.y+penalty<bestDir.y){bestDir.y=errors.y+penalty;reverse=-v;}
 return errors.x+errors.y+penalty;
}
void main(){
 vec2 p=gl_FragCoord.xy*size/grid;
 float ew=size.x/float(eyes);
 lo=vec2(floor(p.x/ew)*ew,0.)+.5;hi=lo+vec2(ew,size.y)-1.;
 vec2 v=vec2(0.);float best=0.;
 for(int i=0;i<8;i++){
   if(i>=6 && level==1)break;
   vec2 q=p+balancedOffsets[i];
   ref[i]=vec2(luma(a,q),luma(b,q));
   best+=2.*min(abs(ref[i].x-ref[i].y),.24);
 }
 forward=reverse=vec2(0.);
 bestDir=vec2(best*.5);
 if(best>.02){
   ivec2 base=ivec2(gl_FragCoord.xy)*ivec2(8,1);
   for(int lane=0;lane<8;lane++){
     vec2 seed=round(texelFetch(candidates,base+ivec2(lane,0),0).xy*255.-128.);
     float trial=cost(p,seed);
     if(trial<best){best=trial;v=seed;}
   }
   const vec2 dirs[4]=vec2[4](vec2(-1,0),vec2(1,0),vec2(0,-1),vec2(0,1));
   for(int k=level==1?2:4;k>0;k/=2){
     if(best<.005)break;
     vec2 prev=v;
     for(int i=0;i<4;i++){
       vec2 d=prev+dirs[i]*float(k);
       float e=cost(p,d);if(e<best){best=e;v=d;}
     }
   }
 }
 pairFlow=(vec4(forward,reverse)+128.)/255.;
 result=vec4((v+128.)/255.,1.-smoothstep(.2,2.4,best),min(best/3.84,1.));
})").c_str(),error))return false;
      // HMC's coarse/fine flow and confidence weighting adapted to GLES.
      // Fast shares a 64px search across sixteen local visibility decisions.
      const int subdivisions=quality==1?4:quality;
      clean.Init(flow.w*subdivisions,flow.h*subdivisions,GL_RGBA8);
      if(quality>1)
      {
        const int steps[]={6,4,2};
        for(int i=0;i<quality;++i)
          fine[i].Init(((w/eyes+steps[i]-1)/steps[i])*eyes,(h+steps[i]-1)/steps[i],GL_RGBA8);
        if(!refine.Init(R"(
uniform sampler2D previous,dirs,a,b;
uniform vec2 grid;
uniform int eyes;
out vec4 result;
vec2 low,high,px;
vec2 bound(vec2 p){return clamp(p,low,high);}
float residual(vec2 uv,vec2 v){
 vec2 d=.5*v*px;
 vec2 t=px*vec2(1.,.5);
 float x=abs(textureLod(a,bound(uv-d-t),0.).r-textureLod(b,bound(uv+d-t),0.).r);
 float y=abs(textureLod(a,bound(uv-d+t),0.).r-textureLod(b,bound(uv+d+t),0.).r);
 return .5*(x+y);
}
void main(){
 vec2 uv=gl_FragCoord.xy/grid;
 vec2 base=vec2(floor(uv.x*float(eyes))/float(eyes),0.);
 vec2 end=base+vec2(1./float(eyes),1.);
 px=1./vec2(textureSize(a,0));
 low=base+.5*px;high=end-.5*px;
 vec2 guard=.5/vec2(textureSize(previous,0));
 vec4 parent=texture(previous,clamp(uv,base+guard,end-guard));
 result=parent;
 vec2 v=parent.xy*255.-128.;
 // Only uncertain or mismatched patches need additional searches.
 float best=residual(uv,v);
 if(best<.032 && parent.z>.8)return;
 vec2 f=round(textureLod(dirs,bound(uv-.5*v*px),0.).xy*255.-128.);
 vec2 r=round(textureLod(dirs,bound(uv+.5*v*px),0.).zw*255.-128.);
 vec2 back=round(textureLod(dirs,bound(uv+(f-.5*v)*px),0.).zw*255.-128.);
 float cycle=length(f+back);
 float disagreement=smoothstep(1.,6.,max(cycle,length(f+r)));
 vec2 chosen=v;
 for(int k=0;k<3;k++){
   vec2 c=k==0?f:k==1?-r:vec2(0.);
   float e=residual(uv,c)+.015+.003*min(length(c-v),5.);
   if(e<best){best=e;chosen=c;}
 }
 float trust=(1.-smoothstep(.035,.18,best))*(1.-disagreement*smoothstep(.03,.10,best));
 if(best>.08 || length(chosen-v)<.5 || length(chosen)<.5)return;
 result=mix(parent,vec4((chosen+128.)/255.,trust,parent.w*(1.-disagreement)),.95);
})",error))return false;
      }
      if(!filter.Init(R"(
uniform sampler2D field,a,b;
uniform float subdivision;
uniform int eyes;
out vec4 result;
vec2 low,high,scale;
vec2 score(vec2 uv,vec2 v){
 vec2 e=vec2(0.);
 const vec2 taps[4]=vec2[4](vec2(-4,-2),vec2(-1,4),vec2(2,-4),vec2(4,2));
 for(int i=0;i<4;i++){
   vec2 p=uv+taps[i]*scale;
   vec2 from=clamp(p-v*.5*scale,low,high);
   vec2 to=clamp(p+v*.5*scale,low,high);
   float d=abs(textureLod(a,from,0.).r-textureLod(b,to,0.).r);
   e+=vec2(min(d,.24),d)*.25;
 }
 return e;
}
void main(){
 ivec2 dim=textureSize(field,0);
 vec2 center=gl_FragCoord.xy/subdivision,uv=center/vec2(dim);
 int w=dim.x/eyes,x0=int(center.x)/w*w;
 ivec2 lo=ivec2(x0,0),hi=ivec2(x0+w-1,dim.y-1);
 scale=1./vec2(textureSize(a,0));
 low=vec2(lo)/vec2(dim)+.5*scale;
 high=vec2(hi+1)/vec2(dim)-.5*scale;
 ivec2 origin=ivec2(floor(center-.5));
 vec2 v=vec2(0.);
 vec2 err=score(uv,v);
 float nativeDiff=err.y,best=err.x;
 float confidence=1.;
 vec2 anchor=texelFetch(field,ivec2(center),0).xy*255.-128.;
 if(nativeDiff>.006){
   for(int i=0;i<4;i++){
     ivec2 cell=clamp(origin+ivec2(i&1,i>>1),lo,hi);
     vec4 n=texelFetch(field,cell,0);
     vec2 candidate=round(n.xy*255.-128.);
     if(all(equal(candidate,v)) || n.z<.08)continue;
     vec2 delta=vec2(cell)+.5-center;
     float agreement=1.-smoothstep(.8,2.8,length(candidate-anchor));
     float weight=n.z*n.z/((1.+.65*dot(delta,delta))*(1.+4.*n.w));
     vec2 test=score(uv,candidate);
     float cost=test.x+.003*(1.-weight)+.003*(1.-agreement);
     if(cost<best){
       v=candidate;best=cost;err=test;confidence=n.z;
     }
   }
 }
 float trust=confidence*(1.-smoothstep(.035,.16,err.y));
 if(trust<.08 && err.y>.15)v=vec2(0.);
 float fallback=.70*(1.-smoothstep(.07,.21,nativeDiff));
 result=vec4((v+128.)/255.,trust,fallback);
})",error))return false;
    }
    if(!warp.Init(R"(
uniform int enhanced;
uniform sampler2D a,b,flow;
uniform vec2 size,outputSize;
uniform float phase;
uniform int eyes,neural,chroma;
uniform vec2 fit;
uniform sampler2D av,bv;
layout(location=0) out vec4 color;
layout(location=1) out vec4 other;
void main(){
 vec2 dim=vec2(textureSize(a,0));
 vec2 uv=gl_FragCoord.xy/outputSize;
 float count=float(eyes),eye=floor(uv.x*count);
 vec2 base=vec2(eye/count,0.),end=base+vec2(1./count,1.);
 vec2 guard=.5/vec2(textureSize(flow,0)),da,db;
 float blend=phase;
 if(neural==4){
   // A phase-specific field is already located at the requested instant.
   vec4 f=texture(flow,vec2(uv.x*count-eye,uv.y));
   vec2 v=f.xy/size;
   da=-phase*v;db=(1.-phase)*v;
   blend=1.-f.z;
 }else if(neural==3){
   vec2 local=vec2(uv.x*count-eye,uv.y);
   vec4 f=texture(flow,local);
   // Reproject to the midpoint before sampling the trajectory at this phase.
   vec2 atMid=local+(.5-phase)*f.xy*vec2(count,1.)/size;
   f=texture(flow,atMid);
   vec2 v=f.xy/size;
   da=-phase*v;db=(1.-phase)*v;
   float m=1.-f.z;
   float visibility=mix(phase,m,1.-abs(2.*phase-1.));
   // In stereo, a confident midpoint mask should not reverse which
   // surface is visible at phases .2 and .8. Preserve neutral masks.
   if(enhanced==2)
     visibility=mix(visibility,m,smoothstep(.08,.22,abs(m-.5)));
   blend=mix(step(.5,visibility),visibility,f.w);
   // Suppress a source whose projected sample is outside this eye.
   if(enhanced!=0){
     vec2 pa=uv+da,pb=uv+db;
     bool va=all(greaterThanEqual(pa,base)) && all(lessThanEqual(pa,end));
     bool vb=all(greaterThanEqual(pb,base)) && all(lessThanEqual(pb,end));
     if(va!=vb)blend=va?0.:1.;
   }
 }else if(neural!=0){
   vec2 loc=clamp(((vec2(uv.x*count-eye,uv.y)-.5)*fit+.5)*vec2(.5,1.),guard,vec2(.5,1.)-guard);
   vec4 offsets=texture(flow,loc);
   vec2 scaling=fit*vec2(count*.5,1.)*vec2(textureSize(flow,0));
   da=offsets.xy*(neural==2?1.:2.*phase)/scaling;
   db=offsets.zw*(neural==2?1.:2.*(1.-phase))/scaling;
   float mask=texture(flow,loc+vec2(.5,0.)).r;
   blend=neural==2?1.-mask:mix(phase,1.-mask,1.-abs(2.*phase-1.));
 }else{
   vec4 f=texture(flow,clamp(uv,base+guard,end-guard));
   vec2 motion=f.xy*255.-128.;
   vec2 v=motion/size;
   float nearer=step(.5,phase);
   blend=mix(nearer,phase,mix(f.w,1.,f.z));
   da=-phase*v;db=(1.-phase)*v;
 }
 vec2 low=base+.5/dim,high=end-.5/dim;
 vec2 ua=clamp(uv+da,low,high),ub=clamp(uv+db,low,high);
 float x=texture(a,ua).r;
 float y=texture(b,ub).r;
 // Visibility is soft on the coarse flow grid. Where the warped
 // sources disagree, suppress the hidden surface without changing
 // the trajectory. Both chroma channels share the same decision.
 vec2 prev=vec2(x),next=vec2(y);
 if(chroma==1){prev.y=texture(av,ua).r;next.y=texture(bv,ub).r;}
 if(neural>=3){
   vec2 delta=abs(prev-next);
   float conflict=smoothstep(.04,.22,max(delta.x,delta.y));
   float edge=enhanced==2?.29:.25;
   blend=mix(blend,smoothstep(edge,1.-edge,blend),conflict);
 }
 if(chroma==1)other=vec4(mix(prev.y,next.y,blend));

 color=vec4(mix(x,y,blend));
})",error))return false;
    // One eye at a time, from vectors aligned on the source pictures.
    if(!compose.Init(R"(
uniform sampler2D a,b,flow,av,bv;
uniform vec2 size,outputSize;
uniform float phase,eye;
uniform int eyes,chroma;
layout(location=0) out vec4 color;
layout(location=1) out vec4 other;
void main(){
 vec2 uv=gl_FragCoord.xy/outputSize;
 float n=float(eyes);
 // The vectors belong to the midpoint: follow them there from this phase.
 vec2 p=vec2(uv.x*n-eye,uv.y),span=vec2(n,1.)/size;
 vec2 v=textureLod(flow,p+(.5-phase)*textureLod(flow,p,0.).xy*span,0.).xy/size;
 vec2 ua=uv-phase*v,ub=uv+(1.-phase)*v;
 vec2 guard=.5/vec2(textureSize(a,0));
 vec2 lo=vec2(eye/n,0.)+guard,hi=vec2((eye+1.)/n,1.)-guard;
 vec2 ca=clamp(ua,lo,hi),cb=clamp(ub,lo,hi);
 // Weight by time: a vector error then moves nothing on average, while a
 // single source jumps at each new pair. The network mask is not usable at
 // this size, inverting it changes nothing. Off screen, take the other one.
 float blend=phase;
 bool inA=ca==ua,inB=cb==ub;
 if(inA!=inB)blend=inA?0.:1.;
 vec2 x=vec2(textureLod(a,ca,0.).r),y=vec2(textureLod(b,cb,0.).r);
 if(chroma==1){x.y=textureLod(av,ca,0.).r;y.y=textureLod(bv,cb,0.).r;}
 // Never mix two different surfaces: a mix shows a double contour.
 vec2 d=abs(x-y);
 blend=mix(blend,smoothstep(.29,.71,blend),smoothstep(.04,.22,max(d.x,d.y)));
 vec2 mixed=mix(x,y,blend);
 color=vec4(mixed.x);
 if(chroma==1)other=vec4(mixed.y);
})",error))return false;
    if(quality==4)
    {
      rifeReady=net.Init(model,error);
      if(!rifeReady)return false;
    }
    return true;
  }

  // Remove common-mode drift: anchor (1-t)*A+t*B at the output pixel.
  // Validate the remaining displacement against source luma at phase t.
  bool Stabilize(int i,int j,int eye,float phase)
  {
    if(!stabilize.id && !stabilize.Init(R"(
uniform sampler2D a,b,raw,history;
uniform int continuous;
uniform vec2 grid,fit;
uniform vec3 pan;
uniform float time;
uniform int exact;
uniform int eye,eyes;
out vec4 result;
vec2 p,px,lo,hi;
float diff(vec2 offset,vec2 v){
 vec2 x=p+offset*px;
 return min(.2,abs(texture(a,clamp(x-time*v*px,lo,hi)).r-
                   texture(b,clamp(x+(1.-time)*v*px,lo,hi)).r));
}
float cost(vec2 v){
 if(exact==3)return (diff(vec2(0),v)+diff(vec2(-2,1),v)+diff(vec2(2,-1),v))/3.;
 return .2*(diff(vec2(0),v)+diff(vec2(-3,-2),v)+diff(vec2(2,-3),v)
           +diff(vec2(-2,3),v)+diff(vec2(3,2),v));
}
void main(){
 vec2 uv=gl_FragCoord.xy/grid;
 vec2 dim=vec2(textureSize(a,0));
 px=1./dim;
 lo=vec2(float(eye)/float(eyes),0)+.5*px;
 hi=vec2(float(eye+1)/float(eyes),1)-.5*px;
 p=vec2((uv.x+float(eye))/float(eyes),uv.y);
 vec2 guard=.5/vec2(textureSize(raw,0));
 vec2 loc=clamp((uv-.5)*fit+.5,guard,1.-guard);
 vec4 f=texture(raw,loc);
 // At motion boundaries retain local RIFE vectors. Never transfer
 // motion between eyes or smooth across a cut or a change of speed.
 if(pan.z>0.){
   vec2 residual=f.xy-pan.xy;
   float agree=1.-smoothstep(.01,.20,dot(residual,residual));
   f.xy=mix(f.xy,pan.xy,.85*pan.z*agree);
 }
 vec2 seed=f.xy*dim/(fit*vec2(float(eyes),1.)*vec2(textureSize(raw,0)));
 float mask=f.z;
 if(exact==5){
   // Compare only large motions near a discontinuity. Reject a mixed
   // foreground/background vector only if a neighbour matches better.
   vec2 v=seed;
   if(dot(seed,seed)>36. && mask>.12 && mask<.88){
     ivec2 extent=textureSize(raw,0);
     ivec2 q=ivec2(loc*vec2(extent));
     float best=diff(vec2(0),seed);
     if(best>.055){
       for(int k=0;k<4;k++){
         ivec2 d=ivec2(k==0?-1:k==1?1:0,k==2?-1:k==3?1:0);
         vec3 other=texelFetch(raw,clamp(q+d,ivec2(0),extent-1),0).xyz;
         vec2 trial=other.xy*dim/(fit*vec2(float(eyes),1.)*vec2(extent));
         if(distance(trial,seed)<3.)continue;
         float e=diff(vec2(0),trial)+.025;
         if(e<best){best=e;v=trial;mask=other.z;}
       }
     }
   }
   // Advect the previous midpoint by a full source interval, per eye.
   vec2 back=uv-v*px*vec2(float(eyes),1.);
   if(continuous!=0 && all(greaterThan(back,vec2(0))) && all(lessThan(back,vec2(1)))){
     vec3 old=texture(history,back).xyz;
     float weight=.25*(1.-smoothstep(.5,2.,distance(old.xy,v)))
                      *(1.-smoothstep(.03,.15,abs(old.z-mask)));
     if(weight>0. && length(v)>1. && mask>.2 && mask<.8 &&
        diff(vec2(0),v)<.04 && diff(vec2(0),old.xy)<.04)
       v=mix(v,old.xy,weight);
   }
   result=vec4(v,mask,1.);return;
 }
 if(exact==6){
   // Correct small midpoint errors in source pixels once per pair, per eye.
   // Reject corrections that increase the luma residual at a motion edge.
   vec2 v=seed;
   if(mask>.12 && mask<.88){
     vec2 a0=p-.5*seed*px, b0=p+.5*seed*px;
     float residual=texture(a,clamp(a0,lo,hi)).r-texture(b,clamp(b0,lo,hi)).r;
     if(abs(residual)>.008 && abs(residual)<.18){
       vec2 gx=vec2(px.x,0),gy=vec2(0,px.y);
       vec2 grad=.5*vec2(texture(a,clamp(a0+gx,lo,hi)).r-texture(a,clamp(a0-gx,lo,hi)).r,
                         texture(a,clamp(a0+gy,lo,hi)).r-texture(a,clamp(a0-gy,lo,hi)).r);
       vec2 trial=seed+clamp(residual*grad/(dot(grad,grad)+.0016),vec2(-1.5),vec2(1.5));
       float before=abs(residual)+diff(vec2(-2,1),seed)+diff(vec2(2,-1),seed);
       float after=diff(vec2(0),trial)+diff(vec2(-2,1),trial)+diff(vec2(2,-1),trial);
       v=mix(seed,trial,.8*smoothstep(.005,.05,before-after));
     }
   }
   result=vec4(v,mask,1.);return;
 }
 if(exact==4){result=vec4(seed,mask,1.);return;}
 if(exact==3){
   // A bounded source check. Keep large neural motions on occlusions.
   vec2 v=seed;
   if(length(seed)<5. && cost(vec2(0))<.006)v=vec2(0);
   else if(mask>.10 && mask<.90){
     float best=cost(seed);
     if(best>.008){
       vec2 center=round(seed);
       const vec2 axes[13]=vec2[13](vec2(0),vec2(1,0),vec2(-1,0),vec2(0,1),vec2(0,-1),
                                      vec2(2,0),vec2(-2,0),vec2(0,2),vec2(0,-2),
                                      vec2(3,0),vec2(-3,0),vec2(0,3),vec2(0,-3));
       for(int k=0;k<13;k++){
         vec2 trial=center+axes[k];
         float e=cost(trial)+.002*length(trial-seed);
         if(e<best){best=e;v=trial;}
         if(best<.005)break;
       }
     }
   }
   result=vec4(v,mask,1.);return;
 }
 if(exact!=0){
   // A single compact field for Y and UV. Skip local search on stationary
   // detail and reliable matches. Avoid switching sources at occlusions.
   vec2 v=seed;
   if(length(seed)<6. && cost(vec2(0))<.006){
     result=vec4(0.,0.,mask,1.);return;
   }
   float best=cost(seed);
   if(best>.005 && mask>.10 && mask<.90){
     vec2 center=round(seed);
     float rounded=cost(center)+.001*length(center-seed);
     if(rounded<best){best=rounded;v=center;}
     const vec2 axes[4]=vec2[4](vec2(1,0),vec2(-1,0),vec2(0,1),vec2(0,-1));
     for(int radius=4;radius>0 && best>.005;radius/=2){
       int lanes=(exact==2 && radius<=2)?8:4;
       for(int k=0;k<lanes;k++){
         vec2 axis=axes[k%4];
         if(k>=4)axis=vec2(k%2==0?1.:-1.,k<6?1.:-1.);
         vec2 trial=center+axis*float(radius);
         float e=cost(trial)+.001*length(trial-seed);
         if(e<best){best=e;v=trial;}
       }
       center=round(v);
     }
   }
   result=vec4(v,mask,1.);return;
 }
 float nativeError=cost(vec2(0));
 if(nativeError<.006 && length(seed)<5.){result=vec4(0.,0.,.5,1.);return;}
 vec2 v=seed;
 float best=cost(v);
 // Close matches need no local search. Prefer the neural estimate on ties.
 if(best>.005){
   vec2 center=round(seed);
   int radius=dim.y>720.?4:1;
   for(int stepSize=radius;stepSize>0;stepSize/=2){
     for(int k=0;k<9;k++){
       vec2 trial=center+vec2(k%3-1,k/3-1)*float(stepSize);
       float e=cost(trial)+.001*length(trial-seed);
       if(e<best){best=e;v=trial;}
     }
     if(best<.005)break;
     center=round(v);
   }
 }
 if(nativeError+.002<best || (nativeError<.004 && length(v)<1.5)){
   v=vec2(0);best=nativeError;mask=.5;
 }
 result=vec4(v,mask,1.-smoothstep(.025,.12,best));
})",error))return false;
    const bool compact=lean && adlaWidth>=192;
    const bool hd=adlaWidth==256 && !externalExact && !compact;
    const bool enhanced=temporal && compact && projectionOnly && adlaWidth==256 && !externalExact;
    const bool stereo=stereoRefine && compact && views==2 && adlaWidth==192 && !externalExact;
    const bool continuous=enhanced && historyEnd[eye] && historyEnd[eye]==keys[i];
    historyEnd[eye]=0;
    if(continuous)std::swap(coarse[eye],trajectory[eye]);
    auto& t=hd?coarse[eye]:trajectory[eye];
    const int gw=(externalExact || hd || compact)?adlaWidth:(width/views+11)/12;
    const int gh=(externalExact || hd || compact)?adlaWidth/2:(height+11)/12;
    if(t.id && (t.w!=gw || t.h!=gh))t.Clear();
    if(!t.id)t.Init(gw,gh,GL_RGBA16F);
    stabilize.Use();
    stabilize.Bind("a",0,src[i][0]);
    stabilize.Bind("b",1,src[j][0]);
    stabilize.Bind("raw",2,external[eye]);
    stabilize.Bind("history",3,continuous?coarse[eye]:external[eye]);
    glUniform3fv(stabilize.Loc("pan"),1,pan[eye].data());
    glUniform1i(stabilize.Loc("continuous"),continuous);
    glUniform1f(stabilize.Loc("time"),externalExact?phase:.5f);
    glUniform1i(stabilize.Loc("exact"),stereo?6:enhanced?5:compact?(projectionOnly?4:3):hd?2:externalExact?1:0);
    glUniform1i(stabilize.Loc("eye"),eye);
    glUniform1i(stabilize.Loc("eyes"),views);
    glUniform2f(stabilize.Loc("grid"),t.w,t.h);
    glUniform2f(stabilize.Loc("fit"),net.fitX,net.fitY);
    if(!stabilize.Draw(t))return false;
    if(enhanced)historyEnd[eye]=keys[j];
    if(continuous && !eye)++historyPairs;
    if(!hd)return true;
    // Resolve motion boundaries once per source pair. Compare the interpolated
    // vector against nearby surfaces, using original luma in this eye only.
    if(!guide.id && !guide.Init(R"(
uniform sampler2D a,b,field;
uniform int eye,eyes;
uniform vec2 grid;
out vec4 result;
vec2 p,lo,hi,px;
float residual(vec2 v){
 vec2 d=.5*v*px;
 vec2 u=clamp(p-d,lo,hi),w=clamp(p+d,lo,hi);
 vec2 r=px*vec2(1.,2.);
 return .5*abs(texture(a,u).r-texture(b,w).r)
       +.25*abs(texture(a,clamp(u+r,lo,hi)).r-texture(b,clamp(w+r,lo,hi)).r)
       +.25*abs(texture(a,clamp(u-r,lo,hi)).r-texture(b,clamp(w-r,lo,hi)).r);
}
void main(){
 vec2 uv=gl_FragCoord.xy/grid;
 px=1./vec2(textureSize(a,0));
 p=vec2((uv.x+float(eye))/float(eyes),uv.y);
 lo=vec2(float(eye)/float(eyes),0)+.5*px;
 hi=vec2(float(eye+1)/float(eyes),1)-.5*px;
 vec4 seed=texture(field,uv),chosen=seed;
 float best=residual(seed.xy);
 if(best>.025 && seed.z>.08 && seed.z<.92){
   ivec2 extent=textureSize(field,0);
   ivec2 origin=ivec2(floor(uv*vec2(extent)-.5));
   for(int k=0;k<4;k++){
     ivec2 q=clamp(origin+ivec2(k%2,k/2),ivec2(0),extent-1);
     vec4 candidate=texelFetch(field,q,0);
     if(distance(candidate.xy,seed.xy)<.5)continue;
     float e=residual(candidate.xy)+.012;
     if(e<best){best=e;chosen=candidate;}
   }
 }
 result=vec4(chosen.xyz,1.-smoothstep(.045,.18,best));
})",error))return false;
    auto& out=trajectory[eye];
    const int ow=std::min(480,(width/views+3)/4),oh=std::min(270,(height+3)/4);
    if(out.id && (out.w!=ow || out.h!=oh))out.Clear();
    if(!out.id)out.Init(ow,oh,GL_RGBA16F);
    guide.Use();
    guide.Bind("a",0,src[i][0]);
    guide.Bind("b",1,src[j][0]);
    guide.Bind("field",2,t);
    glUniform1i(guide.Loc("eye"),eye);
    glUniform1i(guide.Loc("eyes"),views);
    glUniform2f(guide.Loc("grid"),ow,oh);
    return guide.Draw(out);
  }

  bool Upload(int slot,const Frame& frame)
  {
    if(keys[slot]==frame.serial)return true;
    Timings::Scope upload(times,0);
    glActiveTexture(GL_TEXTURE0);
    const bool replacing=dma.live[slot]>=0;
    dma.Retire(slot);
    if(!skipImport && dma.Bind(slot,frame.fd,frame.offset,frame.stride,src[slot],replacing))
    {
      keys[slot]=frame.serial;
      return true;
    }
    // Count every CPU upload. A frame without a descriptor means that the
    // driver had no free capture destination, not that sharing is disabled.
    if(frame.fd>=0)++dma.copied;
    else ++dma.fallback;
    // Bracket only CPU reads. Never overlap DMA_BUF_SYNC with EGL sampling.
    struct ReadScope
    {
      const Frame& f;
      explicit ReadScope(const Frame& frame):f(frame){if(f.sync)f.sync(f.buffer,true);}
      ~ReadScope(){if(f.sync)f.sync(f.buffer,false);}
    } read(frame);
    if(replacing)for(auto& t:src[slot]){
      glDeleteTextures(1,&t.id);
      t.id=0;
      t.Init(t.w,t.h,GL_R8);
    }
    for(int p=0;p<3;++p)
    {
      auto& tex=src[slot][p];
      if(!frame.plane[p] || frame.stride[p]<tex.w)return false;
      glBindTexture(GL_TEXTURE_2D,tex.id);
      glPixelStorei(GL_UNPACK_ROW_LENGTH,frame.stride[p]);
      glTexSubImage2D(GL_TEXTURE_2D,0,0,0,tex.w,tex.h,GL_RED,GL_UNSIGNED_BYTE,frame.plane[p]);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH,0);
    keys[slot]=frame.serial;
    return true;
  }

  bool Render(const Frame& a,const Frame& b,int w,int h,int eyes,int quality,float phase,
              const char* model,GLuint* ids)
  {
    if(failed)return false;
    // The render context is shared with Kodi. Attribute only our own errors.
    prior=Drain();
    error.clear();
    const bool ok=Run(a,b,w,h,eyes,quality,phase,model,ids);
    if(!Check("GLES state restore"))return false;
    if(!ok && error.empty())error=stage;
    return ok;
  }

  bool Run(const Frame& a,const Frame& b,int w,int h,int eyes,int quality,float phase,
           const char* model,GLuint* ids)
  {
    stage="GLES setup";
    if(!fbo)
    {
      GLint version=0;
      glGetIntegerv(GL_MAJOR_VERSION,&version);
      if(version<3){error="GLES 3 required";return false;}
    }
    State saved;
    glActiveTexture(GL_TEXTURE0);
    if(!Check(stage))return false;
    if(fbo && rifeReady && activeMode!=neuralMode && activeMode<2 && neuralMode<2)
    {
      // Exact to midpoint changes only the inference timestep.
      activeMode=neuralMode;
      precise=neuralMode>0;
      fieldA=fieldB=0;
      cachedPhase=-1.f;
    }
    // Non-neural profiles share shaders and full-resolution textures.
    if(fbo && width==w && height==h && views==eyes && (level==2 || level==3) &&
       quality==1 && activeMode==neuralMode)
    {
      level=1;
      flow.Init(((w/eyes+63)/64)*eyes,(h+63)/64,GL_RGBA8);
      seeds.Init(flow.w*8,flow.h,GL_RGBA8,GL_NEAREST);
      clean.Init(flow.w*4,flow.h*4,GL_RGBA8);
      fieldA=fieldB=0;
      cachedPhase=-1.f;
    }
    if(fbo && (width!=w || height!=h || views!=eyes || level!=quality || activeMode!=neuralMode))Clear();
    if(!fbo && !Init(w,h,eyes,quality,model)){failed=true;return false;}
    if(!Check("GLES init"))return false;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,fbo);
    auto slot=[&](uint64_t id,uint64_t other)
    {
      for(int k=0;k<3;++k)if(keys[k]==id)return k;
      if(keys[nextSlot]==other)nextSlot=(nextSlot+1)%3;
      int k=nextSlot;
      nextSlot=(nextSlot+1)%3;
      return k;
    };
    // Close retired descriptors as soon as their fence signals. Waiting for
    // the next source upload pins a capture destination for a whole pair.
    dma.Collect(false);
    times.Frame(adlaData!=nullptr);
    int i=slot(a.serial,b.serial);
    if(!Upload(i,a)){error="Invalid source planes";return false;}
    if(!Check("source upload"))return false;
    auto original=[&]()
    {
      for(int p=0;p<3;p++)ids[p]=src[i][p].id;
      for(int p=1;p<3;p++)
      {
        glBindTexture(GL_TEXTURE_2D,ids[p]);
        glTexParameteri(GL_TEXTURE_2D,p==1?GL_TEXTURE_SWIZZLE_G:GL_TEXTURE_SWIZZLE_A,GL_RED);
      }
      return Check("source swizzle");
    };
    // Hide the analysis behind the native output slot. Cuts never need flow.
    if(phase<=.025f && (rifeReady || !precompute))return original();
    int j=slot(b.serial,a.serial);
    if(!Upload(j,b)){error="Invalid next planes";return false;}
    if(!Check("next upload"))return false;
    if(fieldA==a.serial && fieldB==b.serial && cachedPhase==phase)
    {
      for(int p=0;p<3;p++)ids[p]=targets[writeIndex][p].id;
      return true;
    }
    if(fieldA!=a.serial || fieldB!=b.serial || (rifeReady && precise) ||
       externalExact || (adlaData && (adlaExact || !useExternal)))
    {
      useExternal=adlaData && !rifeReady && level==1;
      externalExact=useExternal && adlaExact;
      fieldAligned=useExternal && gridW>0 && !adlaExact;
      stage=useExternal?"ADLA flow upload":rifeReady?"RIFE inference":"motion search";
      if(useExternal)
      {
        Timings::Scope motion(times,1);
        const float ratio=AM9::AdlaAspect(w,h,eyes);
        net.fitX=std::min(1.f,ratio);
        net.fitY=std::min(1.f,1.f/ratio);
        for(int eye=0;eye<eyes;eye++)
        {
          glActiveTexture(GL_TEXTURE0);
          if(fieldAligned)
          {
            auto& t=vectors[eye];
            if(t.id && (t.w!=gridW || t.h!=gridH))t.Clear();
            if(!t.id)t.Init(gridW,gridH,GL_RGBA16F);
            glBindTexture(GL_TEXTURE_2D,t.id);
            glTexSubImage2D(GL_TEXTURE_2D,0,0,0,gridW,gridH,GL_RGBA,GL_HALF_FLOAT,
                            adlaData+size_t(eye)*gridW*gridH*4);
            continue;
          }
          if(external[eye].id && external[eye].w!=adlaWidth)external[eye].Clear();
          if(!external[eye].id)external[eye].Init(adlaWidth,adlaWidth/2,GL_RGBA16F);
          glBindTexture(GL_TEXTURE_2D,external[eye].id);
          glTexSubImage2D(GL_TEXTURE_2D,0,0,0,adlaWidth,adlaWidth/2,GL_RGBA,GL_HALF_FLOAT,
                          adlaData+eye*adlaWidth*adlaWidth*2);
          if(!Stabilize(i,j,eye,phase))return false;
        }
      }
      else if(rifeReady)
      {
        for(int eye=0;eye<eyes;eye++)
          if(!net.Infer(src[i],src[j],eye,eyes,precise?phase:.5f,a.serial,b.serial)){error="RIFE FP16 framebuffer failed";return false;}
      }
      else
      {
        scan.Use();
        scan.Bind("a",0,src[i][0]);scan.Bind("b",1,src[j][0]);
        glUniform2f(scan.Loc("size"),w,h);glUniform2f(scan.Loc("grid"),flow.w,flow.h);
        glUniform1i(scan.Loc("eyes"),eyes);
        if(!scan.Draw(seeds))return false;
        search.Use();
        search.Bind("candidates",2,seeds);
        search.Bind("a",0,src[i][0]);search.Bind("b",1,src[j][0]);
        glUniform2f(search.Loc("size"),w,h);glUniform2f(search.Loc("grid"),flow.w,flow.h);
        glUniform1i(search.Loc("eyes"),eyes);glUniform1i(search.Loc("level"),level);
        if(!search.Draw(flow,0,0,level==1?0:directions.id))return false;
        filter.Use();
        filter.Bind("field",0,flow);
        filter.Bind("a",1,src[i][0]);
        filter.Bind("b",2,src[j][0]);
        glUniform1i(filter.Loc("eyes"),eyes);
        glUniform1f(filter.Loc("subdivision"),float(clean.w/flow.w));
        if(!filter.Draw(clean))return false;
        for(int k=0;k<Depth();k++)
        {
          refine.Use();
          refine.Bind("previous",0,k?fine[k-1]:clean);
          refine.Bind("dirs",1,directions);
          refine.Bind("a",2,src[i][0]);refine.Bind("b",3,src[j][0]);
          glUniform1i(refine.Loc("eyes"),eyes);
          glUniform2f(refine.Loc("grid"),fine[k].w,fine[k].h);
          if(!refine.Draw(fine[k]))return false;
        }
      }
      if(!Check(stage))return false;
      fieldA=a.serial;fieldB=b.serial;cachedPhase=-1.f;
    }
    if(phase<=.025f)return original();
    writeIndex^=1;
    auto& output=targets[writeIndex];
    // Allocate on demand, after the last eye has sampled the old target.
    for(int p=0;p<3;++p)
    {
      const int s=p?2:1;
      const int ow=WarpExtent(w,2*eyes)/s,oh=WarpExtent(h,2)/s;
      if(output[p].w!=ow || output[p].h!=oh)
      {
        glActiveTexture(GL_TEXTURE0);
        output[p].Init(ow,oh,GL_R8);
        if(p)glTexParameteri(GL_TEXTURE_2D,p==1?GL_TEXTURE_SWIZZLE_G:GL_TEXTURE_SWIZZLE_A,GL_RED);
      }
    }
    Timings::Scope reconstruction(times,2);
    stage="YUV reconstruction";
    auto& warp=fieldAligned?compose:this->warp;
    warp.Use();
    glUniform1i(warp.Loc("enhanced"),useExternal && eyes==2 && adlaWidth==192 ? 2 :
                int(useExternal && historyEnd[0]!=0));
    glUniform1f(warp.Loc("phase"),phase);
    glUniform2f(warp.Loc("size"),w,h);
    glUniform1i(warp.Loc("eyes"),eyes);
    glUniform1i(warp.Loc("neural"),useExternal?(externalExact?4:3):rifeReady?(precise?2:1):0);
    glUniform2f(warp.Loc("fit"),net.fitX,net.fitY);

    // U and V share coordinates, confidence and visibility. Render together.
    warp.Bind("av",3,src[i][2]);warp.Bind("bv",4,src[j][2]);
    for(int p=0;p<2;p++)
    {
      glUniform1i(warp.Loc("chroma"),p);
      warp.Bind("a",0,src[i][p]);warp.Bind("b",1,src[j][p]);
      glUniform2f(warp.Loc("outputSize"),output[p].w,output[p].h);
      const int passes=(rifeReady || useExternal)?eyes:1;
      const int extent=output[p].w/passes;
      if(!warp.DrawBound(output[p],p?output[2].id:0,[&]{
        for(int eye=0;eye<passes;++eye)
        {
          if(fieldAligned)glUniform1f(warp.Loc("eye"),eye);
          warp.Bind("flow",2,fieldAligned?vectors[eye]:useExternal?trajectory[eye]:rifeReady?net.result[eye]:(Depth()?fine[Depth()-1]:clean));
          glViewport(eye*extent,0,extent,output[p].h);
          glDrawArrays(GL_TRIANGLES,0,3);
        }
      }))return false;
      if(!Check(stage))return false;
      ids[p]=output[p].id;
    }
    ids[2]=output[2].id;
    cachedPhase=phase;
    return true;
  }
};
}
