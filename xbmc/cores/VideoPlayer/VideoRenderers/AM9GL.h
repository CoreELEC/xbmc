// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace AM9
{
struct State
{
  GLint program{}, fbo{}, active{}, unpack{}, row{}, viewport[4]{}, bindings[5]{}, samplers[5]{};
  GLint skipX{},skipY{},pbo{};
  GLboolean mask[4]{};
  static constexpr GLenum caps[]={GL_BLEND,GL_SCISSOR_TEST,GL_DEPTH_TEST,GL_CULL_FACE,GL_STENCIL_TEST,GL_DITHER};
  bool enabled[6]{};
  State()
  {
    glGetIntegerv(GL_CURRENT_PROGRAM,&program);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&fbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
    glGetIntegerv(GL_UNPACK_ALIGNMENT,&unpack);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH,&row);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS,&skipX);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS,&skipY);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING,&pbo);
    if(pbo) glBindBuffer(GL_PIXEL_UNPACK_BUFFER,0);
    if(skipX) glPixelStorei(GL_UNPACK_SKIP_PIXELS,0);
    if(skipY) glPixelStorei(GL_UNPACK_SKIP_ROWS,0);
    glGetIntegerv(GL_VIEWPORT,viewport);
    glGetBooleanv(GL_COLOR_WRITEMASK,mask);
    for(int i=0;i<5;i++)
    {
      glActiveTexture(GL_TEXTURE0+i);
      glGetIntegerv(GL_TEXTURE_BINDING_2D,&bindings[i]);
      glGetIntegerv(GL_SAMPLER_BINDING,&samplers[i]);
      glBindSampler(i,0);
    }
    for(int i=0;i<6;i++) { enabled[i]=glIsEnabled(caps[i]); glDisable(caps[i]); }
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH,0);
  }
  ~State()
  {
    for(int i=0;i<5;i++)
    {
      glActiveTexture(GL_TEXTURE0+i);
      glBindTexture(GL_TEXTURE_2D,bindings[i]);
      glBindSampler(i,samplers[i]);
    }
    for(int i=0;i<6;i++) if(enabled[i]) glEnable(caps[i]);
    glColorMask(mask[0],mask[1],mask[2],mask[3]);
    glActiveTexture(active);
    // Switching programs can free a program previously marked for deletion.
    glUseProgram(program && glIsProgram(program) ? program : 0);
    if(pbo) glBindBuffer(GL_PIXEL_UNPACK_BUFFER,pbo);
    if(skipX) glPixelStorei(GL_UNPACK_SKIP_PIXELS,skipX);
    if(skipY) glPixelStorei(GL_UNPACK_SKIP_ROWS,skipY);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,fbo);
    glViewport(viewport[0],viewport[1],viewport[2],viewport[3]);
    glPixelStorei(GL_UNPACK_ALIGNMENT,unpack);
    glPixelStorei(GL_UNPACK_ROW_LENGTH,row);
  }
};

struct Tex
{
  GLuint id{};
  int w{},h{};
  void Init(int width,int height,GLenum format,GLenum filter=GL_LINEAR,const void* data=nullptr,GLenum type=GL_HALF_FLOAT)
  {
    w=width; h=height;
    if(!id) glGenTextures(1,&id);
    glBindTexture(GL_TEXTURE_2D,id);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,filter);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,filter);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
    const bool half=format==GL_RGBA16F;
    if(half && !data)glTexStorage2D(GL_TEXTURE_2D,1,format,w,h);
    else glTexImage2D(GL_TEXTURE_2D,0,format,w,h,0,format==GL_R8?GL_RED:GL_RGBA,
                 half?type:GL_UNSIGNED_BYTE,data);
  }
  void Clear(){if(id) glDeleteTextures(1,&id);id=0;}
};

struct Pass
{
  GLuint id{};
  bool Init(const char* body,std::string& error)
  {
    const char* vs=R"(#version 300 es
void main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.-1.,0.,1.);})";
    const std::string fs=std::string("#version 300 es\nprecision highp float;precision highp int;precision highp sampler2D;\n")+body;
    id=glCreateProgram();
    for(GLenum kind:{GL_VERTEX_SHADER,GL_FRAGMENT_SHADER})
    {
      GLuint sh=glCreateShader(kind);
      const char* src=kind==GL_VERTEX_SHADER?vs:fs.c_str();
      glShaderSource(sh,1,&src,nullptr);
      glCompileShader(sh);
      glAttachShader(id,sh);
      glDeleteShader(sh);
      GLint ok=0;
      glGetShaderiv(sh,GL_COMPILE_STATUS,&ok);
      if(!ok){char msg[1024]{};glGetShaderInfoLog(sh,sizeof(msg),nullptr,msg);error=msg;return false;}
    }
    glLinkProgram(id);
    GLint ok=0;
    glGetProgramiv(id,GL_LINK_STATUS,&ok);
    if(!ok){char msg[1024]{};glGetProgramInfoLog(id,sizeof(msg),nullptr,msg);error=msg;}
    return ok;
  }
  void Clear(){if(id) glDeleteProgram(id);id=0;}
  void Use() const {glUseProgram(id);}
  GLint Loc(const char* name)const{return glGetUniformLocation(id,name);}
  void Bind(const char* name,int i,const Tex& t) const
  {
    glActiveTexture(GL_TEXTURE0+i);
    glBindTexture(GL_TEXTURE_2D,t.id);
    glUniform1i(Loc(name),i);
  }
  // Keep the attachments bound across both eyes. On tile-based Mali
  // changing an attachment between eye draws can force a framebuffer resolve.
  template<class Render>
  bool DrawBound(const Tex& dst,GLuint second,Render render) const
  {
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,dst.id,0);
    const GLenum targets[]={GL_COLOR_ATTACHMENT0,GL_COLOR_ATTACHMENT1};
    if(second)
    {
      glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT1,GL_TEXTURE_2D,second,0);
      glDrawBuffers(2,targets);
    }
    const bool ready=glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE;
    if(ready) render();
    if(second)
    {
      glDrawBuffers(1,targets);
      glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT1,GL_TEXTURE_2D,0,0);
    }
    return ready;
  }
  bool Draw(const Tex& dst,int x=0,int width=0,GLuint second=0) const
  {
    return DrawBound(dst,second,[&]{
      glViewport(x,0,width?width:dst.w,dst.h);
      glDrawArrays(GL_TRIANGLES,0,3);
    });
  }
};
}
