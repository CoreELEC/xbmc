// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "AM9Align.h"
#include "utils/log.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <dlfcn.h>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>

namespace AM9
{
// Only borrow mapped planes inside Run. Both eyes finish before SyncEnd.
class StereoPrep
{
  std::mutex lock;
  std::condition_variable wake;
  std::function<void()> right;
  bool exit{}, done{};
  std::thread thread;
  void Work()
  {
    std::unique_lock guard(lock);
    for (;;)
    {
      wake.wait(guard,[this]{return exit || bool(right);});
      if (exit) return;
      auto task=std::move(right);
      right=nullptr;
      guard.unlock();
      task();
      guard.lock();
      done=true;
      wake.notify_one();
    }
  }
public:
  StereoPrep():thread(&StereoPrep::Work,this){}
  ~StereoPrep()
  {
    {std::lock_guard guard(lock);exit=true;}
    wake.notify_one();
    thread.join();
  }
  template<class Prepare> void Run(Prepare prepare)
  {
    {
      std::lock_guard guard(lock);
      done=false;
      right=[&prepare]{prepare(1);};
    }
    wake.notify_one();
    prepare(0);
    std::unique_lock guard(lock);
    wake.wait(guard,[this]{return done;});
  }
};

// No decoder buffers or GL objects cross into the SDK thread.
class Adla
{
  using Clock=std::chrono::steady_clock;
  struct Job
  {
    std::vector<std::shared_ptr<AdlaFlow>> fields;
    std::shared_ptr<std::vector<float>> pixels;
    int eyes{}, inputs{};
    std::shared_ptr<const StereoLuma> luma[2];
    float fitX{1.f},fitY{1.f};
    int width{},height{};
  };
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Job> pending;
  // Only the producer mutates this cache. Shared buffers are immutable
  // once submitted, including while the worker is reading the previous pair.
  std::shared_ptr<const std::vector<float>> previous;
  std::shared_ptr<const StereoLuma> previousLuma;
  uint64_t previousId{};
  bool stop{};
  std::atomic<bool> healthy{true};
  const int W,H;
  const bool exact;
  // Aligned vectors for the midpoint models, in 2D and hardware MVC.
  const bool refine;
  std::deque<Job> unaligned;
  std::condition_variable alignReady;
  std::thread alignment;
  std::unique_ptr<StereoPrep> prep;
  unsigned prepared{};
  double prepMs{};
  std::thread worker;
  // The pair was submitted several source periods ahead: yield to the render
  // and audio threads. Leave the network vectors to a pair when running late.
  void AlignWork()
  {
    setpriority(PRIO_PROCESS,0,5);
    Aligner aligner;
    unsigned completed=0,skipped=0;
    double sum=0,longest=0;
    for(;;)
    {
      Job job;
      bool late=false;
      {
        std::unique_lock lock(mutex);
        alignReady.wait(lock,[this]{return stop || !unaligned.empty();});
        if(stop)break;
        job=std::move(unaligned.front());
        unaligned.pop_front();
        late=unaligned.size()>1;
      }
      auto& field=*job.fields.front();
      if(late)++skipped;
      else if(job.fields.front().use_count()>1)
      {
        const auto begin=Clock::now();
        const int gw=Aligner::Cells(job.width),gh=Aligner::Cells(job.height);
        const size_t cells=size_t(gw)*gh*4;
        auto& out=field.vectors;
        out.resize(cells*job.eyes);
        for(int eye=0;eye<job.inputs;++eye)
          aligner.Run((*job.luma[0])[eye],(*job.luma[1])[eye],field.data.data()+eye*W*H*4,W,
                      job.fitX,job.fitY,job.width,job.height,out.data()+eye*cells);
        if(job.inputs<job.eyes)std::copy_n(out.data(),cells,out.data()+cells);
        field.gridW=gw;
        field.gridH=gh;
        field.aligned.store(true,std::memory_order_release);
        const double ms=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
        sum+=ms;
        longest=std::max(longest,ms);
        ++completed;
      }
      if(completed+skipped>=120)
      {
        CLog::Log(LOGINFO,"AM9 RIFE align avgMs={:.2f} maxMs={:.2f} late={}",
                  completed?sum/completed:0.,longest,skipped);
        completed=skipped=0;
        sum=longest=0;
      }
    }
  }
  void Work()
  {
    void* lib=dlopen("/usr/lib/librife-adla.so",RTLD_NOW|RTLD_LOCAL);
    auto create=lib?reinterpret_cast<void*(*)(const char*,int)>(dlsym(lib,"am9_create_v2")):nullptr;
    auto infer=lib?reinterpret_cast<int(*)(void*,const float*,float*,float)>(dlsym(lib,"am9_infer_at")):nullptr;
    auto destroy=lib?reinterpret_cast<void(*)(void*)>(dlsym(lib,"am9_destroy")):nullptr;
    void* ctx=create && infer && destroy?create("/usr/share/am9/rife",W):nullptr;
    if(!ctx)
    {
      healthy=false;
      CLog::Log(LOGERROR,"AM9 RIFE ADLA initialization failed, using Fast");
      if(lib)dlclose(lib);
      return;
    }
    std::vector<float> raw(W*H*8);
    unsigned completed=0,panEyes=0;
    double sum=0;
    for(;;)
    {
      Job job;
      {
        std::unique_lock lock(mutex);
        cv.wait(lock,[this]{return stop || !pending.empty();});
        if(stop)break;
        job=std::move(pending.front());
        pending.pop_front();
      }
      for(auto& field:job.fields)
      {
        if(field.use_count()==1)continue;
        const auto begin=Clock::now();
        field->data.resize(job.eyes*W*H*4);
        int err=0;
        for(int eye=0;eye<job.inputs && !err;eye++)
        {
          err=infer(ctx,job.pixels->data()+eye*W*H*6,raw.data(),field->phase);
          if(!err && W==192 && job.eyes==2 && !exact)
          {
            field->pan[eye]=Pan192(raw.data(),job.pixels->data()+eye*W*H*6);
            if(field->pan[eye][2]>0.f)++panEyes;
          }
          if(!err)PackFlow(raw.data(),field->data.data()+eye*W*H*4,W);
        }
        if(err)
        {
          healthy=false;
          CLog::Log(LOGERROR,"AM9 RIFE ADLA error={} using Fast",err);
          break;
        }
        if(job.inputs<job.eyes)
          std::copy_n(field->data.data(),W*H*4,field->data.data()+W*H*4);
        if(job.inputs<job.eyes)field->pan[1]=field->pan[0];
        field->ready.store(true,std::memory_order_release);
        if(job.luma[0] && job.luma[1])
        {
          Job next=job;
          next.fields={field};
          next.pixels.reset();
          {
            std::lock_guard lock(mutex);
            unaligned.push_back(std::move(next));
          }
          alignReady.notify_one();
        }
        sum+=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
        if(++completed==1 || completed%120==0)
          CLog::Log(LOGINFO,"AM9 RIFE ADLA completed={} views={} {}x{} exact={} avg={:.2f}ms inputs={} panEyes={}",
                    completed,job.eyes,W,H,exact,sum/completed,job.inputs,panEyes);
      }
      if(!healthy)break;
    }
    destroy(ctx);
    dlclose(lib);
  }
public:
  explicit Adla(int mode):W(mode==4?256:mode>=2?192:128),H(W/2),exact(mode==1 || mode==2),
    refine(!exact && W>=192 && access("/storage/.config/am9-no-align",F_OK)!=0)
  {
    if(refine)alignment=std::thread(&Adla::AlignWork,this);
    worker=std::thread(&Adla::Work,this);
  }
  ~Adla()
  {
    {std::lock_guard lock(mutex);stop=true;}
    cv.notify_one();
    alignReady.notify_one();
    worker.join();
    if(alignment.joinable())alignment.join();
  }
  bool Reuses(uint64_t id,int inputs) const
  {
    return previous && previousId==id && previous->size()==size_t(W)*H*6*inputs;
  }
  std::vector<std::shared_ptr<AdlaFlow>> Submit(const Image& a,const Image& b,int width,int h,
      int eyes,double next,double interval,double start,double end,uint64_t idA,uint64_t idB,
      bool duplicate=false,bool clockedMVC=false)
  {
    if(!healthy)return {};
    Job job;
    job.eyes=eyes;
    // Share flow only when both endpoints were packed from one decoded view.
    job.inputs=duplicate && eyes==2 ? 1 : eyes;
    // Use the same timestamps as the codec, including rounded Matroska PTS.
    for(double t=next;Due(t,end) && job.fields.size()<6;t+=interval)
    {
      float phase=static_cast<float>(std::clamp((t-start)/(end-start),0.,1.));
      if(phase<=.025f)continue;
      auto field=std::make_shared<AdlaFlow>();
      field->width=W;
      field->exact=exact;
      if(exact)field->phase=phase;
      job.fields.push_back(field);
      if(!exact)break;
    }
    if(job.fields.empty())return {};
    auto result=job.fields;
    const auto prepStart=Clock::now();
    const size_t plane=size_t(W)*H*3;
    job.pixels=std::make_shared<std::vector<float>>(plane*2*job.inputs);
    const bool reuse=Reuses(idA,job.inputs);
    const int w=width/eyes;
    const float ratio=AdlaAspect(width,h,eyes);
    const float fitX=std::min(1.f,ratio),fitY=std::min(1.f,1.f/ratio);
    // Spread four 2x2 samples across each footprint instead of letting
    // high-frequency detail alias into apparent motion in the NPU input.
    const int dx=std::max(0,int(w/(W*fitX)*.25f));
    const int dy=std::max(0,int(h/(H*fitY)*.25f));
    // Compute clamped source coordinates once per axis and share across eyes.
    auto axis=[](auto& table,int n,int extent,float fit,int delta)
    {
      for(int k=0;k<n;++k)
      {
        const float u=((k+.5f)/n-.5f)/fit+.5f;
        if(u<0 || u>=1) {table[k][0]=-1;continue;}
        const int center=int(u*extent);
        table[k][0]=std::clamp((center-delta)&~1,0,extent-2);
        table[k][1]=std::clamp((center+delta)&~1,0,extent-2);
      }
    };
    // The alignment needs the luma of both pictures of a pair.
    const bool aligns=refine && (eyes==1 || clockedMVC);
    std::shared_ptr<StereoLuma> luma,firstLuma;
    if(aligns)
    {
      luma=std::make_shared<StereoLuma>();
      if(!reuse || !previousLuma)firstLuma=std::make_shared<StereoLuma>();
      job.fitX=fitX;
      job.fitY=fitY;
      job.width=w;
      job.height=h;
      if(firstLuma)job.luma[0]=firstLuma;
      else job.luma[0]=previousLuma;
      job.luma[1]=luma;
    }
    int xs[256][2],ys[128][2];
    axis(xs,W,w,fitX,dx);
    axis(ys,H,h,fitY,dy);
    auto prepare=[&](int eye)
    {
      if(luma)(*luma)[eye].Build(b.plane[0]+eye*w,b.stride[0],w,h);
      if(firstLuma)(*firstLuma)[eye].Build(a.plane[0]+eye*w,a.stride[0],w,h);
      float* dest=job.pixels->data()+eye*2*plane;
      for(auto* img:{&a,&b})
      {
        if(img==&a && reuse)
        {
          std::copy_n(previous->data()+(eye*2+1)*plane,plane,dest);
          dest+=plane;
          continue;
        }
        for(int y=0;y<H;y++)for(int x=0;x<W;x++,dest+=3)
        {
          if(xs[x][0]<0 || ys[y][0]<0)continue;
          int sum=0,uSum=0,vSum=0;
          for(int j:ys[y])for(int col:xs[x])
          {
            const int i=eye*w+col;
            auto* p=img->plane[0]+j*img->stride[0]+i;
            sum+=p[0]+p[1]+p[img->stride[0]]+p[img->stride[0]+1];
            uSum+=img->plane[1][j/2*img->stride[1]+i/2];
            vSum+=img->plane[2][j/2*img->stride[2]+i/2];
          }
          float l=(sum/16.f-16.f)/219.f;
          float cb=(uSum/4.f-128.f)/255.f;
          float cr=(vSum/4.f-128.f)/255.f;
          dest[0]=std::clamp(l+1.79274f*cr,0.f,1.f);
          dest[1]=std::clamp(l-.21325f*cb-.53291f*cr,0.f,1.f);
          dest[2]=std::clamp(l+2.1124f*cb,0.f,1.f);
        }
      }
    };
    if(job.inputs==2)
    {
      if(!prep) prep=std::make_unique<StereoPrep>();
      prep->Run(prepare);
    }
    else prepare(0);
    prepMs+=std::chrono::duration<double,std::milli>(Clock::now()-prepStart).count();
    if(++prepared==120)
    {
      CLog::Log(LOGINFO,"AM9 RIFE prepare inputs={} avgMs={:.2f}",job.inputs,prepMs/120.0);
      prepMs=0;
      prepared=0;
    }
    previous=job.pixels;
    previousLuma=luma;
    previousId=idB;
    {
      std::lock_guard lock(mutex);
      // Absorb short decoder bursts. Bound latency on seeks and overload.
      while(pending.size()>=(clockedMVC?6u:2u))pending.pop_front();
      pending.push_back(std::move(job));
    }
    cv.notify_one();
    return result;
  }
};
}
