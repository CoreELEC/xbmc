// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "AM9GL.h"
#if __has_include(<GLES3/gl31.h>)
#include <GLES3/gl31.h>
#include <EGL/egl.h>
#endif

namespace AM9
{
// No hard link against ES 3.1 entry points on ES 3.0 systems.
struct Compute : Pass
{
  std::string reason;
#ifdef GL_ES_VERSION_3_1
  PFNGLDISPATCHCOMPUTEPROC dispatch{};
  PFNGLBINDIMAGETEXTUREPROC image{};
  PFNGLMEMORYBARRIERPROC fence{};
  void Setup()
  {
    reason.clear();
    GLint major=0,minor=0;
    glGetIntegerv(GL_MAJOR_VERSION,&major);
    glGetIntegerv(GL_MINOR_VERSION,&minor);
    dispatch=reinterpret_cast<PFNGLDISPATCHCOMPUTEPROC>(eglGetProcAddress("glDispatchCompute"));
    image=reinterpret_cast<PFNGLBINDIMAGETEXTUREPROC>(eglGetProcAddress("glBindImageTexture"));
    fence=reinterpret_cast<PFNGLMEMORYBARRIERPROC>(eglGetProcAddress("glMemoryBarrier"));
    if(major<3 || (major==3 && !minor) || !dispatch || !image || !fence)
    {
      reason="ES 3.1 unavailable";
      return;
    }
    const char* source=R"(#version 310 es
precision highp float;
precision highp int;
precision highp sampler2D;
layout(local_size_x=8,local_size_y=8) in;
layout(rgba16f,binding=0) writeonly uniform highp image2D dst;
uniform sampler2D x,w,b;
uniform int groups;
shared vec4 samples[64];
shared mat4 weights[64];
void main(){
 int i=int(gl_LocalInvocationID.x),j=int(gl_LocalInvocationID.y);
 int index=int(gl_GlobalInvocationID.y),g=int(gl_GlobalInvocationID.x);
 ivec2 extent=textureSize(x,0);
 extent.x/=groups;
 ivec2 p=ivec2(index%extent.x,index/extent.x);
 ivec2 q=ivec2(p.x*groups+g,p.y);
 bool valid=p.y<extent.y;
 vec4 sum=texelFetch(b,ivec2(g,0),0);
 if(valid)sum+=texelFetch(x,q,0);
 // Each tile shares eight input groups across eight pixels and eight
 // output groups. All invocations must reach every barrier, including padding.
 for(int k=0;k<9;k++){
   ivec2 pos=p+ivec2(k%3,k/3)-1;
   bool inside=all(greaterThanEqual(pos,ivec2(0))) && all(lessThan(pos,extent));
   for(int c=0;c<groups;c+=8){
     samples[j*8+i]=inside?texelFetch(x,ivec2(pos.x*groups+c+i,pos.y),0):vec4(0.);
     ivec2 t=ivec2(k*groups+c+j,4*g);
     weights[i*8+j]=mat4(texelFetch(w,t,0),texelFetch(w,t+ivec2(0,1),0),
                          texelFetch(w,t+ivec2(0,2),0),texelFetch(w,t+ivec2(0,3),0));
     barrier();
     for(int z=0;z<8;z++)sum+=samples[j*8+z]*weights[i*8+z];
     barrier();
   }
 }
 if(valid)imageStore(dst,q,max(.2*sum,sum));
})";
    GLuint sh=glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(sh,1,&source,nullptr);
    glCompileShader(sh);
    GLint ok=0;
    glGetShaderiv(sh,GL_COMPILE_STATUS,&ok);
    char msg[512]{};
    if(ok)
    {
      id=glCreateProgram();
      glAttachShader(id,sh);
      glLinkProgram(id);
      glGetProgramiv(id,GL_LINK_STATUS,&ok);
      if(!ok){glGetProgramInfoLog(id,sizeof(msg),nullptr,msg);Clear();}
    }
    else glGetShaderInfoLog(sh,sizeof(msg),nullptr,msg);
    glDeleteShader(sh);
    if(!ok)reason=msg;
  }
  struct Restore
  {
    Compute& owner;
    GLint name{},level{},layered{},layer{},access{},format{};
    explicit Restore(Compute& c):owner(c)
    {
      if(!owner.id)return;
      glGetIntegeri_v(GL_IMAGE_BINDING_NAME,0,&name);
      glGetIntegeri_v(GL_IMAGE_BINDING_LEVEL,0,&level);
      glGetIntegeri_v(GL_IMAGE_BINDING_LAYERED,0,&layered);
      glGetIntegeri_v(GL_IMAGE_BINDING_LAYER,0,&layer);
      glGetIntegeri_v(GL_IMAGE_BINDING_ACCESS,0,&access);
      glGetIntegeri_v(GL_IMAGE_BINDING_FORMAT,0,&format);
    }
    ~Restore(){if(owner.id)owner.image(0,name,level,layered,layer,access,format);}
  };
  void Run(const Tex& input,const Tex& w,const Tex& b,const Tex& dst,int groups)
  {
    Use();Bind("x",0,input);Bind("w",1,w);Bind("b",2,b);
    glUniform1i(Loc("groups"),groups);
    image(0,dst.id,0,GL_FALSE,0,GL_WRITE_ONLY,GL_RGBA16F);
    dispatch(groups/8,(dst.w/groups*dst.h+7)/8,1);
    fence(GL_TEXTURE_FETCH_BARRIER_BIT|GL_SHADER_IMAGE_ACCESS_BARRIER_BIT|GL_FRAMEBUFFER_BARRIER_BIT);
  }
#else
  void Setup(){reason="No ES 3.1 headers";}
  struct Restore { explicit Restore(Compute&){} };
  void Run(const Tex&,const Tex&,const Tex&,const Tex&,int){}
#endif
};
}
