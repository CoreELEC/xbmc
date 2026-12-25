// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "AM9Compute.h"

namespace AM9
{
// Fixed graph for nihui's rife-v4.6/flownet.bin. Four IFBlocks, each with
// two strided convolutions, eight residual layers and a shuffled upsampler.
// NHWC4 feature groups occupy consecutive texels. One invocation per eye.
struct Rife
{
  int W=128,H=64;
  Compute compute;
  bool allowCompute{true};
  float fitX{1},fitY{1};
  struct Layer
  {
    Tex weights,bias;
    int groups{},channels{};
    bool Load(std::ifstream& file,int inputs,int outputs,int kernel)
    {
      uint32_t tag=0;
      file.read(reinterpret_cast<char*>(&tag),4);
      if(!file || tag!=0x01306b47) return false;
      groups=(inputs+3)/4;
      channels=outputs/4;
      const int area=kernel*kernel;
      std::vector<uint16_t> src(inputs*outputs*area),dst(groups*4*outputs*area);
      std::vector<float> b(outputs);
      file.read(reinterpret_cast<char*>(src.data()),src.size()*2);
      file.read(reinterpret_cast<char*>(b.data()),b.size()*4);
      if(!file) return false;
      for(int o=0;o<outputs;o++)
        for(int i=0;i<inputs;i++)
          for(int k=0;k<area;k++)
            dst[(o*area+k)*groups*4+i]=src[(o*inputs+i)*area+k];
      weights.Init(groups*area,outputs,GL_RGBA16F,GL_NEAREST,dst.data());
      bias.Init(channels,1,GL_RGBA16F,GL_NEAREST,b.data(),GL_FLOAT);
      return true;
    }
  };
  Layer layers[4][11];
  uint64_t converted[2]{};
  Tex rgb[2],features[4],first[4],body[4][2],up[4],delta[4],state[2],result[2];
  Pass convert,prepare,conv,shuffle,accum;
  void Clear()
  {
    converted[0]=converted[1]=0;
    compute.Clear();
    for(auto& stage:layers)for(auto& l:stage){l.weights.Clear();l.bias.Clear();}
    for(auto& pair:body)for(auto& t:pair)t.Clear();
    for(auto* a:{rgb,state,result})for(int i=0;i<2;++i)a[i].Clear();
    for(auto* a:{features,first,up,delta})for(int i=0;i<4;++i)a[i].Clear();
    for(auto* p:{&convert,&prepare,&conv,&shuffle,&accum})p->Clear();
  }
  bool Init(const char* path,std::string& error)
  {
    if(allowCompute)compute.Setup();else compute.reason="disabled";
    std::ifstream file(path,std::ios::binary);
    for(int stage=0;stage<4;stage++)
    {
      const int channels[]={192,128,96,64};
      int c=channels[stage],s=8>>stage,w=W/s,h=H/s;
      for(int j=0;j<11;j++)
        if(!layers[stage][j].Load(file,j==0?(stage?12:7):j==1?c/2:c,
                                  j==0?c/2:j==10?24:c,j==10?4:3))
        {error="Invalid RIFE 4.6 weights";return false;}
      features[stage].Init(w*(stage?3:2),h,GL_RGBA16F,GL_NEAREST);
      first[stage].Init(w/2*(c/8),h/2,GL_RGBA16F,GL_NEAREST);
      for(auto& t:body[stage])t.Init(w/4*(c/4),h/4,GL_RGBA16F,GL_NEAREST);
      up[stage].Init(w/2*6,h/2,GL_RGBA16F,GL_NEAREST);
      delta[stage].Init(w*2,h,GL_RGBA16F);
    }
    for(auto& t:rgb)t.Init(W,H,GL_RGBA16F);
    for(auto* a:{state,result})for(int i=0;i<2;i++)a[i].Init(W*2,H,GL_RGBA16F);
    return convert.Init(R"(
uniform sampler2D yTex,uTex,vTex;
uniform vec2 eye,dim,fit;
out vec4 color;
void main(){
 vec2 uv=(gl_FragCoord.xy/dim-.5)/fit+.5;
 if(any(lessThan(uv,vec2(0.))) || any(greaterThan(uv,vec2(1.)))){color=vec4(0.);return;}
 float guard=eye.y/float(textureSize(yTex,0).x);
 uv.x=clamp(uv.x,guard,1.-guard);
 uv.x=(uv.x+eye.x)/eye.y;
 float y=(texture(yTex,uv).r-16./255.)*1.16438;
 float u=texture(uTex,uv).r-.50196,v=texture(vTex,uv).r-.50196;
 color=vec4(clamp(vec3(y+1.79274*v,y-.21325*u-.53291*v,y+2.1124*u),0.,1.),1.);
})",error) && prepare.Init(R"(
uniform sampler2D a,b,old;
uniform int scale;
uniform float timeStep;
out vec4 value;
vec4 samplePoint(ivec2 p,int group){
 vec2 dim=vec2(textureSize(a,0)),uv=(vec2(p)+.5)/dim;
 vec4 flow=scale==8?vec4(0.):texelFetch(old,p,0);
 if(group==2)return flow/float(scale);
 vec3 x=texture(a,uv+flow.xy/dim).rgb;
 vec3 y=texture(b,uv+flow.zw/dim).rgb;
 float mask=scale==8?0.:texelFetch(old,p+ivec2(int(dim.x),0),0).r;
 return group==0?vec4(x,y.r):vec4(y.gb,timeStep,mask);
}
void main(){
 ivec2 p=ivec2(gl_FragCoord.xy);
 int groups=scale==8?2:3,g=p.x%groups;
 p.x/=groups;
 p=p*scale+ivec2(max(0,scale/2-1));
 value=samplePoint(p,g);
 if(scale>1)value=(value+samplePoint(p+ivec2(1,0),g)+samplePoint(p+ivec2(0,1),g)
                  +samplePoint(p+ivec2(1),g))*.25;
})",error) && conv.Init(R"(
uniform sampler2D x,w,b;
uniform int inputs,outputs,mode;
out vec4 value;
void main(){
 ivec2 q=ivec2(gl_FragCoord.xy);
 int group=q.x%outputs;
 ivec2 p=ivec2(q.x/outputs,q.y);
 ivec2 dim=textureSize(x,0);dim.x/=inputs;
 vec4 sum=texelFetch(b,ivec2(group,0),0);
 if(mode==1)sum+=texelFetch(x,q,0);
 for(int j=0;j<3;j++)for(int i=0;i<3;i++){
   ivec2 tap=ivec2(i,j);
   ivec2 loc=p*mode+tap-1;
   int k=j*3+i;
   if(mode==0){
     if(i==2||j==2)continue;
     ivec2 step2=((p+1)&1)+tap*2;
     loc=(p+1-step2)/2;k=step2.y*4+step2.x;
   }
   if(any(lessThan(loc,ivec2(0)))||any(greaterThanEqual(loc,dim)))continue;
   for(int c=0;c<inputs;c++){
     vec4 v=texelFetch(x,ivec2(loc.x*inputs+c,loc.y),0);
     ivec2 t=ivec2(k*inputs+c,4*group);
     sum+=vec4(dot(v,texelFetch(w,t,0)),dot(v,texelFetch(w,t+ivec2(0,1),0)),
               dot(v,texelFetch(w,t+ivec2(0,2),0)),dot(v,texelFetch(w,t+ivec2(0,3),0)));
   }
 }
 value=mode==0?sum:max(.2*sum,sum);
})",error) && shuffle.Init(R"(
uniform sampler2D x;
out vec4 value;
void main(){
 ivec2 p=ivec2(gl_FragCoord.xy);
 int width=textureSize(x,0).x/3;
 bool mask=p.x>=width;p.x%=width;
 int ch=2*(p.y%2)+p.x%2;
 ivec2 base=ivec2((p.x/2)*6,p.y/2);
 if(mask)value=vec4(texelFetch(x,base+ivec2(4,0),0)[ch]);
 else for(int i=0;i<4;++i)value[i]=texelFetch(x,base+ivec2(i,0),0)[ch];
})",error) && accum.Init(R"(
uniform sampler2D x,old;
uniform int scale;
out vec4 value;
void main(){
 vec2 d=vec2(textureSize(x,0)),p=gl_FragCoord.xy/float(scale);
 bool mask=p.x>=d.x*.5;
 float base=mask?d.x*.5:0.;
 p.x=clamp(p.x,base+.5,base+d.x*.5-.5);
 value=texture(x,p/d)*(mask?1.:float(scale));
 if(scale<8)value+=texelFetch(old,ivec2(gl_FragCoord.xy),0);
 if(scale==1 && mask)value=1./(1.+exp(-value));
})",error);
  }

  bool Infer(Tex* a,Tex* b,int eye,int eyes,float phase,uint64_t serialA,uint64_t serialB)
  {
    Compute::Restore restore(compute);
    const float ratio=float(a[0].w)*H/(float(eyes)*a[0].h*W);
    fitX=std::min(1.f,ratio);
    fitY=std::min(1.f,1.f/ratio);
    convert.Use();
    glUniform2f(convert.Loc("fit"),fitX,fitY);
    glUniform2f(convert.Loc("eye"),eye,eyes);
    glUniform2f(convert.Loc("dim"),W,H);
    for(int i=0;i<2;i++)
    {
      // Stereo shares the conversion scratch space, so only reuse mono pairs.
      const uint64_t serial=i?serialB:serialA;
      if(eyes==1 && converted[i]==serial)continue;
      Tex* yuv=i?b:a;
      convert.Bind("yTex",0,yuv[0]);convert.Bind("uTex",1,yuv[1]);convert.Bind("vTex",2,yuv[2]);
      if(!convert.Draw(rgb[i]))return false;
      converted[i]=serial;
    }
    for(int i=0;i<4;i++)
    {
      Tex& old=state[1-i%2];
      prepare.Use();
      glUniform1f(prepare.Loc("timeStep"),phase);
      prepare.Bind("a",0,rgb[0]);prepare.Bind("b",1,rgb[1]);prepare.Bind("old",2,old);
      glUniform1i(prepare.Loc("scale"),8>>i);
      if(!prepare.Draw(features[i]))return false;
      Tex* input=&features[i];
      for(int j=0;j<11;j++)
      {
        const auto& l=layers[i][j];
        Tex* dst=j==0?&first[i]:j==10?&up[i]:&body[i][j%2];
        if(compute.id && j>=2 && j<10 && l.groups==l.channels && l.groups%8==0)
        {
          compute.Run(*input,l.weights,l.bias,*dst,l.groups);
          input=dst;
          continue;
        }
        conv.Use();
        conv.Bind("x",0,*input);conv.Bind("w",1,l.weights);conv.Bind("b",2,l.bias);
        glUniform1i(conv.Loc("mode"),j<2?2:j==10?0:1);
        glUniform1i(conv.Loc("inputs"),l.groups);
        glUniform1i(conv.Loc("outputs"),l.channels);
        if(!conv.Draw(*dst))return false;
        input=dst;
      }
      shuffle.Use();shuffle.Bind("x",0,up[i]);
      if(!shuffle.Draw(delta[i]))return false;
      accum.Use();accum.Bind("x",0,delta[i]);accum.Bind("old",1,old);
      glUniform1i(accum.Loc("scale"),8>>i);
      if(!accum.Draw(i==3?result[eye]:state[i%2]))return false;
    }
    return true;
  }
};
}
