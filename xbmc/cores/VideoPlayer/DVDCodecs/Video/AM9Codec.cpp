// SPDX-License-Identifier: GPL-2.0-or-later
#include "AM9Codec.h"
#include "AM9Cadence.h"
#include "AM9MVC.h"
#include "AM9Motion.h"
#include "AM9Adla.h"
#include "AM9Dma.h"
#include "DVDVideoCodecFFmpeg.h"
#include "DVDVideoCodecAmlogic.h"
#include "AMLCodec.h"
#include "ServiceBroker.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "platform/linux/SysfsPath.h"
#include "resources/LocalizeStrings.h"
#include "resources/ResourcesComponent.h"
#include "utils/StringUtils.h"
extern "C"
{
#include <libavcodec/packet.h>
}
#include <chrono>
#include <cerrno>
#include "utils/log.h"
#include <limits>
#include <atomic>
#include <unistd.h>

namespace AM9
{
class Codec final : public CDVDVideoCodec
{
  std::unique_ptr<CDVDVideoCodecFFmpeg> software;
  std::unique_ptr<CDVDVideoCodecAmlogic> vpu;
  CDVDStreamInfo original;
  CDVDCodecOptions originalOptions;
  bool tab{}, bottomFirst{}, topBottom{}, swapEyes{}, hdmi3D{};
  bool mvc{}, doubleRate{}, repeatFilm{}, retrySoftware{}, softwareFailed{}, submitted{};
  int inputWidth{}, inputHeight{}, frames{}, measured{}, control{}, speed{1000};
  int64_t captureUs{}, prepUs{}, syncUs{};
  unsigned prepCount{}, captureMisses{}, captureStarved{};
  unsigned disposable{}, skipped{};
  int nalLength{};
  MVCSkip skip;
  MVCUnits units;
  double unitPts{DVD_NOPTS_VALUE}, unitDts{DVD_NOPTS_VALUE};
  double firstPts{DVD_NOPTS_VALUE}, fedPts{DVD_NOPTS_VALUE};
  bool unitFree{}, awaited{}, wasAwaited{};
  std::chrono::steady_clock::time_point lastReady{};
  std::chrono::steady_clock::time_point captureWindow{};
  uint64_t cutSampleId{};
  std::vector<uint8_t> cutSamples;
  bool dmaEnabled{};
  unsigned dmaCount{}, mvcPackets{};
  std::chrono::steady_clock::time_point mvcStart{};
  bool mvcTimeout{};
  unsigned baseOnly{}, stereoPairs{}, invalidViews{};
  double nextMVC{DVD_NOPTS_VALUE};
  MVC stereo;
  AM9FrameInfo pair;
  std::unique_ptr<Adla> adla;
  std::vector<std::shared_ptr<AdlaFlow>> fields;
  inline static std::atomic<uint64_t> serial{1};
  inline static std::atomic<int> cadenceProblem{};
  uint64_t currentId{}, streamId{serial.fetch_add(1)}, outputId{};
  bool cut{};
  VideoPicture a{}, b{};
  StereoLead<VideoPicture> lead;
  double next{}, interval{}, source{};
  int level{}, eyes{1};
  bool reverse{}, drain{}, ended{}, pending{};
  static constexpr int64_t NO_TIME=std::numeric_limits<int64_t>::min();

  bool Allocate(VideoPicture& p)
  {
    const int w=p.iWidth,h=p.iHeight;
    int stride[YuvImage::MAX_PLANES]={w,w/2,w/2};
    int offsets[YuvImage::MAX_PLANES]={0,w*h,w*h+w*h/4};
    auto* buf=m_processInfo.GetVideoBufferManager().Get(AV_PIX_FMT_YUV420P,w*h*3/2,nullptr);
    if (!buf) return false;
    buf->SetDimensions(w,h,stride,offsets);
    p.videoBuffer=buf;
    return true;
  }

  static bool Map(VideoPicture& p, Image& image)
  {
    uint8_t* planes[YuvImage::MAX_PLANES]{};
    int strides[YuvImage::MAX_PLANES]{};
    p.videoBuffer->GetPlanes(planes);
    p.videoBuffer->GetStrides(strides);
    for (int k=0;k<3;++k)
    {
      if (!planes[k] || strides[k]<int(p.iWidth)/(k?2:1)) return false;
      image.plane[k]=planes[k];
      image.stride[k]=strides[k];
    }
    return true;
  }

  VCReturn Pair(VideoPicture& p,const Edge264MvcFrame& frame)
  {
    int w=frame.width_Y,h=frame.height_Y;
    if (w<32 || h<32 || w>1920 || h>1088 || frame.bit_depth_Y!=8 ||
        frame.bit_depth_C!=8 || frame.width_C*2!=w || frame.height_C*2!=h)
    {
      if (!invalidViews++)
        CLog::Log(LOGERROR,"AM9 MEMC MVC invalid frame {}x{} depth={}/{}",w,h,frame.bit_depth_Y,frame.bit_depth_C);
      return VC_ERROR;
    }
    const int view[2]={ViewIndex(frame,0,reverse),ViewIndex(frame,1,reverse)};
    if (view[0]<0)
    {
      if (!invalidViews++) CLog::Log(LOGWARNING,"AM9 MEMC MVC missing base view");
      return VC_NONE;
    }
    p.Reset();
    p.iWidth=2*w;
    p.iDisplayWidth=w;
    p.iHeight=p.iDisplayHeight=h;
    p.pixelFormat=AV_PIX_FMT_YUV420P;
    p.color_space=AVCOL_SPC_BT709;
    p.color_primaries=p.m_originalColorPrimaries=AVCOL_PRI_BT709;
    p.color_transfer=AVCOL_TRC_BT709;
    p.hdrTypeAlt=StreamHdrType::HDR_TYPE_NONE;
    p.pts=frame.views[0].pts==NO_TIME ? double(DVD_NOPTS_VALUE) : double(frame.views[0].pts);
    if (p.pts==DVD_NOPTS_VALUE && view[0]!=view[1] && frame.views[1].pts!=NO_TIME)
      p.pts=double(frame.views[1].pts);
    if (nextMVC!=DVD_NOPTS_VALUE && (p.pts==DVD_NOPTS_VALUE || p.pts<=nextMVC-source*0.75))
      p.pts=nextMVC;
    if (p.pts!=DVD_NOPTS_VALUE) nextMVC=p.pts+source;
    if (!Allocate(p))
    {
      CLog::Log(LOGERROR,"AM9 MEMC MVC buffer allocation failed {}x{}",2*w,h);
      return VC_ERROR;
    }
    Image dst;
    if (!Map(p,dst)) return VC_ERROR;
    p.videoBuffer->SyncStart();
    for (int c=0;c<3;++c)
    {
      const int pitch=c?frame.stride_C:frame.stride_Y;
      const int len=c?w/2:w;
      for (int y=0;y<(c?h/2:h);++y)
        for (int e=0;e<2;++e)
          std::memcpy(dst.plane[c]+y*dst.stride[c]+e*len,
                      frame.views[view[e]].planes[c]+y*pitch,len);
    }
    p.videoBuffer->SyncEnd();
    p.am9.duplicateView=view[0]==view[1];
    if (p.am9.duplicateView) ++baseOnly;
    else ++stereoPairs;
    if (baseOnly+stereoPairs==1 || (stereoPairs==1 && view[0]!=view[1]) ||
        (baseOnly+stereoPairs)%120==0)
      CLog::Log(LOGINFO,"AM9 MEMC MVC packed {}x{} stereo={} baseOnly={} pts={:.0f}",
                2*w,h,stereoPairs,baseOnly,p.pts);
    if (baseOnly+stereoPairs==1 || (baseOnly+stereoPairs)%120==0)
      CLog::Log(LOGINFO,"AM9 MEMC MVC NAL subsetSPS={} slices20={} rejected20={} lastError={} types=0x{:08x}",
                stereo.subsets,stereo.extensions,stereo.rejected,stereo.lastError,stereo.nalMask);
    return VC_PICTURE;
  }

  VCReturn Fallback(int reason)
  {
    CLog::Log(LOGWARNING,"AM9 VPU capture failed ({}) after {} pictures, reopening in software",reason,frames);
    retrySoftware=true;
    return VC_REOPEN;
  }

  VCReturn Capture()
  {
    if (vpu->AM9OpenFailed()) return Fallback(-ENODEV);
    if (mvcTimeout) return Fallback(-ETIMEDOUT);
    if (!submitted || !vpu->AM9Started()) return drain ? VC_EOF : VC_BUFFER;
    VideoPicture raw;
    const auto start=std::chrono::steady_clock::now();
    const auto ret=vpu->GetPicture(&raw);
    if (mvc && !frames && ret!=VC_PICTURE && mvcPackets)
    {
      const auto elapsed=std::chrono::steady_clock::now()-mvcStart;
      if (elapsed>=std::chrono::seconds(3) || ret==VC_EOF)
      {
        CLog::Log(LOGWARNING,"AM9 VPU MVC no first picture packets={} state={}",mvcPackets,int(ret));
        for (const char* path : {"/sys/class/vfm/map","/sys/class/vdec/vdec_status"})
        {
          auto value=CSysfsPath(path).Get<std::string>().value_or("unavailable");
          for (auto& ch:value) if (ch=='\n') ch=' ';
          CLog::Log(LOGWARNING,"AM9 VPU MVC {} {}",path,value.substr(0,600));
        }
        return Fallback(-ETIMEDOUT);
      }
      // Preserve the keyframe in VideoPlayer's 90-packet replay queue.
      if (ret==VC_BUFFER && mvcPackets>=72) return VC_NONE;
    }
    if (ret==VC_ERROR || ret==VC_REOPEN || (ret==VC_FLUSHED && !frames))
      return Fallback(-EIO);
    if (ret!=VC_PICTURE)
    {
      // VC_BUFFER asks for more data. Any other miss waits for the decoder
      // while its compressed buffer is full.
      ++captureMisses;
      awaited=true;
      if (ret!=VC_BUFFER) return ret;
      ++captureStarved;
      return Queued(start) ? VC_NONE : VC_BUFFER;
    }
    if (mvc)
    {
      if (a.videoBuffer)
        skip.Decoded(std::chrono::duration<double,std::micro>(start-lastReady).count(),
                     awaited && wasAwaited,source);
      lastReady=start;
      wasAwaited=awaited;
      awaited=false;
    }
    if (!raw.videoBuffer) return Fallback(-ENODATA);
    auto* aml=static_cast<CAMLVideoBuffer*>(raw.videoBuffer);
    if (!aml->m_amlCodec) return Fallback(-ENODEV);
    b.SetParams(raw);
    b.am9.quality=level;
    b.iWidth=inputWidth*(mvc ? 2 : 1);
    b.iHeight=inputHeight;
    b.pixelFormat=AV_PIX_FMT_YUV420P;
    b.qp_table=nullptr;
    const int w=b.iWidth, h=b.iHeight;
    int result=0;
    bool direct=false;
    if(dmaEnabled)
    {
      uint32_t pitch=inputWidth,rows=inputHeight;
      int fd=aml->m_amlCodec->ExportAM9Capture(aml->m_bufferIndex,pitch,rows,mvc?2:1);
      if(fd>=0)
      {
        if(pitch==((uint32_t(w)+15u)&~15u) && rows>=uint32_t(h) &&
           rows<=(tab?2160u:1088u) && !(rows&1))
        {
          auto lease=std::make_shared<DmaLease>(fd,pitch,rows);
          if(auto* buf=lease->Get())
          {
            b.videoBuffer=buf;
            direct=true;
            if(++dmaCount==1 || dmaCount%240==0)
              CLog::Log(LOGINFO,"AM9 VPU DMA-BUF active frames={} pitch={} rows={}",dmaCount,pitch,rows);
          }
        }
        else close(fd);
      }
      if(!direct && fd!=-EAGAIN)
      {
        CLog::Log(LOGWARNING,"AM9 VPU DMA-BUF unavailable ({}), reverting to READ",fd<0?fd:-EIO);
        dmaEnabled=false;
      }
    }
    if(!direct)
    {
      if (!Allocate(b)) return Fallback(-ENOMEM);
      Image dst;
      if (!Map(b,dst)) return Fallback(-EINVAL);
      if (dst.stride[0]!=w || dst.stride[1]!=w/2 || dst.stride[2]!=w/2 ||
          dst.plane[1]!=dst.plane[0]+w*h || dst.plane[2]!=dst.plane[1]+w*h/4)
        return Fallback(-EINVAL);
      b.videoBuffer->SyncStart();
      result=aml->m_amlCodec->ReadAM9Capture(aml->m_bufferIndex,inputWidth,inputHeight,
                                                      mvc ? 2 : 1,dst.plane[0]);
      b.videoBuffer->SyncEnd();
    }
    // Returning CAMLVideoBuffer queues DONE, so amvideo never presents the
    // original in parallel with the GLES renderer.
    raw.Reset();
    if (result) return Fallback(result);
    captureUs+=std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-start).count();
    ++frames;
    ++measured;
    if (captureWindow==std::chrono::steady_clock::time_point{} || measured>=240)
    {
      CLog::Log(LOGINFO,"AM9 VPU GE2D active {}x{} views={} frames={} capture avg {:.2f} ms",
                w,h,mvc ? 2 : 1,frames,double(captureUs)/1000.0/measured);
      const auto now=std::chrono::steady_clock::now();
      if(captureWindow!=std::chrono::steady_clock::time_point{} && measured>0)
      {
        const double seconds=std::chrono::duration<double>(now-captureWindow).count();
        CLog::Log(LOGINFO,"AM9 VPU cadence source/s={:.2f} requested={:.3f} emptyPolls={} prepMs={:.2f} syncMs={:.2f}",
                  measured/std::max(seconds,.001),DVD_TIME_BASE/source,captureMisses,
                  prepCount?double(prepUs)/1000.0/prepCount:0.,
                  prepCount?double(syncUs)/1000.0/prepCount:0.);
        if(mvc)
        {
          const auto line=[](const char* path){
            auto value=CSysfsPath(path).Get<std::string>().value_or("unavailable");
            return value.substr(0,value.find('\n'));
          };
          CLog::Log(LOGINFO,"AM9 VPU MVC decoder waiting={} starved={} skipped={}/{} media/s={:.2f} decodeMs={:.1f} queuedMs={:.0f} clock={} ddr={}",
                    captureMisses-captureStarved,captureStarved,skipped,disposable,
                    (measured+skipped)/std::max(seconds,.001),
                    skip.Pace()/1000.0,(fedPts-b.pts)/1000.0,
                    line("/sys/class/vdec/clock_level"),line("/sys/class/aml_ddr/bandwidth"));
          CLog::Log(LOGINFO,"AM9 VPU MVC units {}",units.Summary());
        }
      }
      captureWindow=now;
      measured=0;
      captureUs=prepUs=syncUs=0;
      prepCount=captureMisses=captureStarved=0;
      skipped=disposable=0;
    }
    return VC_PICTURE;
  }

  VCReturn Read()
  {
    if (softwareFailed) return VC_ERROR;
    if (vpu) return Capture();
    if (software) return software->GetPicture(&b);
    if (drain && !ended)
    {
      if (!stereo.End()) return VC_ERROR;
      ended=true;
    }
    if (stereo.ready.empty()) return ended ? VC_EOF : VC_BUFFER;

    const auto ret=Pair(b,stereo.ready.front());
    stereo.Pop();
    return ret;
  }

public:
  explicit Codec(CProcessInfo& info): CDVDVideoCodec(info) {}
  const char* GetName() override
  {
    if (vpu) return mvc ? "am9-vpu-mvc" : "am9-vpu";
    return software ? "am9-memc" : "am9-memc-mvc";
  }
  int GetDataLevel() const override { return vpu ? vpu->GetDataLevel() : 0; }
  unsigned GetConvergeCount() override { return vpu ? 90 : 0; }
  void SetSpeed(int value) override
  {
    speed=value;
    if (vpu) vpu->SetSpeed(value);
    if (software) software->SetSpeed(value);
  }
  bool IsAM9Memc() const override { return true; }
  double GetAM9TargetFps() const override { return double(DVD_TIME_BASE)/interval; }
  // Six source pairs provide ~250 ms at film rates. With the pair waiting for
  // a renderer slot and the resident GLES textures they pin nine of the
  // driver's twelve DMA destinations at the moment of the next capture.
  unsigned GetAllowedReferences() override {return 6;}
  bool ClockedMVC() const {return vpu && mvc;}
  // A skip only helps behind the packets already in the compressed buffer.
  // Keep 1.25 s of film there instead of three or four, unless the decoder
  // stays silent: it may need more data, or the timestamps may have jumped.
  bool Queued(std::chrono::steady_clock::time_point now) const
  {
    if (!mvc || drain || speed!=DVD_PLAYSPEED_NORMAL || fedPts==DVD_NOPTS_VALUE ||
        now-lastReady>std::chrono::milliseconds(250))
      return false;
    const double newest=a.videoBuffer ? a.pts : firstPts;
    return fedPts>newest+source*30.0;
  }
  // Decide before the firmware spends time on the picture. Until its stream
  // is on screen, the lead will be the reservoir that is being filled.
  bool Skip(const DemuxPacket& packet)
  {
    if (!mvc) return false;
    // A full decoder refuses the packet, which comes back unchanged.
    if (packet.pts==DVD_NOPTS_VALUE || packet.pts!=unitPts || packet.dts!=unitDts)
    {
      unitFree=units.Disposable(packet.pData,packet.iSize,nalLength);
      unitPts=packet.pts;
      unitDts=packet.dts;
      disposable+=unitFree;
    }
    if (packet.pts==DVD_NOPTS_VALUE) return false;
    if (firstPts==DVD_NOPTS_VALUE) firstPts=packet.pts;
    double shown=0.0;
    const bool visible=lead.Started() && a.videoBuffer && mvcPresented.Read(streamId,shown);
    if (!unitFree || drain || speed!=DVD_PLAYSPEED_NORMAL ||
        !skip.Take(packet.pts,a.videoBuffer ? a.pts : firstPts,
                   visible ? a.pts-shown : source*5.0,source))
      return false;
    ++skipped;
    return true;
  }
  void MarkClocked(VideoPicture& p)
  {
    if(!ClockedMVC())return;
    p.am9.pacedMVC=true;
    p.am9.doubleRate=doubleRate || repeatFilm;
    p.am9.targetFps=double(DVD_TIME_BASE)/interval;
    p.am9.streamId=streamId;
    p.am9.outputId=++outputId;
    p.am9.pairDuration=source;
    p.iDuration=source;
    p.iRepeatPicture=0;
  }
  bool Open(CDVDStreamInfo& h,CDVDCodecOptions& options) override
  {
    level=Level(h);
    if (!level) return false;
    const double fps=double(h.fpsrate)/h.fpsscale;
    const auto cadence=PlaybackCadence(fps,StereoSource(h));
    repeatFilm=cadence.repeatFilm;
    doubleRate=cadence.doubled;
    interval=DVD_TIME_BASE/cadence.fps;
    source=DVD_TIME_BASE/fps;
    mvc=IsMVC(h);
    nalLength=mvc && !AnnexMVC(h)?(h.extradata.GetData()[4]&3)+1:0;
    tab=IsTAB(h);
    bottomFirst=h.stereo_mode=="bottom_top";
    swapEyes=h.stereo_mode=="right_left" && !mvc;
    inputWidth=h.width;
    inputHeight=h.height;
    eyes=mvc || tab || h.stereo_mode=="left_right" || h.stereo_mode=="right_left" ? 2 : 1;
    const bool forced=(h.codecOptions & CODEC_FORCE_SOFTWARE)!=0;
    const bool even=h.width%2==0 && h.height%2==0;
    const auto settings=CServiceBroker::GetSettingsComponent()->GetSettings();
    hdmi3D=eyes==2;
    topBottom=tab;
    if (eyes==2)
      CLog::Log(LOGINFO,"AM9 MEMC 3D source={} packing={} output={}",h.stereo_mode,
                mvc?(AnnexMVC(h)?"AnnexB":"avcC"):(tab?"TAB":"SBS"),topBottom?"TAB":"SBS");
    adla.reset();
    dmaEnabled=access("/storage/.config/am9-disable-dmabuf",F_OK)!=0;
    dmaCount=0;
    if (level==4)
    {
      int mode=0;
      const bool device=access("/dev/adla0",R_OK|W_OK)==0;
      const bool library=access("/usr/lib/librife-adla.so",R_OK)==0;
      const auto available=[](const char* directory)
      {
        for(int i=0;i<4;++i)
        {
          const auto file=std::string("/usr/share/am9/rife/")+directory+"if"+std::to_string(i)+".adla";
          if(access(file.c_str(),R_OK)!=0) return false;
        }
        return true;
      };
      const bool disabled=access("/storage/.config/am9-disable-adla",F_OK)==0;
      if (device && library && !disabled)
      {
        mode=AdlaMode(eyes,fps,available("ultimate/"),available("hd/"));
        if (mode || available("")) adla=std::make_unique<Adla>(mode);
      }
      if (!adla)
        CLog::Log(LOGINFO,"AM9 ADLA unavailable deviceRW={} library={} disabled={}",device,library,disabled);
      CLog::Log(LOGINFO,"AM9 RIFE backend={} mode={}",adla?"ADLA + GLES":"GLES",mode);
    }
    CLog::Log(LOGINFO,"AM9 VPU selection {}x{} codec={} profile={} mvc={} amcodec={} forcedSW={} retry={} even={}",
              h.width,h.height,int(h.codec),int(h.profile),mvc,
              settings->GetBool(CSettings::SETTING_VIDEOPLAYER_USEAMCODEC),forced,retrySoftware,even);
    if (!retrySoftware && !forced && even)
    {
      auto hints=h;
      if (tab) hints.stereo_mode.clear();
      if (mvc) hints.codec_tag=AnnexMVC(h)?MKTAG('A','M','V','C'):MKTAG('M','V','C','1');
      auto hw=std::make_unique<CDVDVideoCodecAmlogic>(m_processInfo);
      auto opts=options;
      if (hw->Open(hints,opts))
      {
        original=h;
        originalOptions=options;
        hw->RequestAM9Capture();
        vpu=std::move(hw);
        CLog::Log(LOGINFO,"AM9 VPU selected {}, waiting for first frame",vpu->GetName());
      }
      else
        CLog::Log(LOGWARNING,"AM9 VPU Amlogic refused stream, H264 threshold={} MPEG2 threshold={}",
                  settings->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264),
                  settings->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG2));
    }
    if (!vpu && mvc)
    {
      if (h.codec!=AV_CODEC_ID_H264 ||
          !stereo.Open(h.extradata.GetData(),h.extradata.GetSize(),AnnexMVC(h))) return false;
      reverse=h.stereo_mode=="block_rl";
      eyes=2;
    }
    else if (!vpu)
    {
      auto hints=h;
      hints.codecOptions|=CODEC_FORCE_SOFTWARE;
      software=std::make_unique<CDVDVideoCodecFFmpeg>(m_processInfo);
      if (!software->Open(hints,options)) return false;
      if (h.stereo_mode=="left_right" || h.stereo_mode=="right_left") eyes=2;
    }
    m_processInfo.SetVideoDecoderName(GetName(),vpu!=nullptr);
    m_processInfo.SetVideoDimensions((mvc || tab)?2*h.width:h.width,tab?h.height/2:h.height);
    m_processInfo.SetVideoInterlaced(false);
    const int choice=settings->GetInt("videoplayer.am9memccadence");
    CLog::Log(LOGINFO,"AM9 MEMC cadence requested={} selected={} source={:.3f} target={:.3f}",
              choice==2?"auto":choice==1?"2x":"60",
              doubleRate?"2x":repeatFilm?"2x-repeat":"60",fps,cadence.fps);
    if(const int problem=repeatFilm?0:CadenceProblem(Target(fps,true)))
    {
      const auto& strings=CServiceBroker::GetResourcesComponent().GetLocalizeStrings();
      const auto text=StringUtils::Format(strings.Get(problem),Target(fps,true));
      CLog::Log(LOGWARNING,"AM9 MEMC cadence 2x unavailable: {}",text);
      if(cadenceProblem.exchange(problem)!=problem)
        CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning,strings.Get(39858),text,8000,false);
    }
    else cadenceProblem=0;
    CLog::Log(LOGINFO,"AM9 MEMC GLES {} level {} source {:.3f} output {:.3f}",GetName(),level,fps,cadence.fps);
    return true;
  }
  void Reset() override
  {
    lead.Clear();
    cutSampleId=0;
    if(ClockedMVC()){streamId=serial.fetch_add(1);outputId=0;}
    captureWindow={};
    measured=0;
    captureUs=prepUs=syncUs=0;
    prepCount=captureMisses=captureStarved=0;
    skipped=disposable=0;
    skip.Clear();
    units.Reset();
    unitPts=unitDts=firstPts=fedPts=DVD_NOPTS_VALUE;
    lastReady={};
    awaited=wasAwaited=false;
    a.Reset();
    b.Reset();
    pair={};
    fields.clear();
    drain=ended=pending=false;
    submitted=false;
    nextMVC=DVD_NOPTS_VALUE;
    mvcStart={};
    mvcPackets=0;
    mvcTimeout=false;
    if (vpu) vpu->Reset();
    else if (software) software->Reset();
    else stereo.Reset();
  }
  void Reopen() override
  {
    lead.Clear();
    if (retrySoftware && vpu)
    {
      a.Reset();
      b.Reset();
      pair={};
      fields.clear();
      vpu.reset();
      drain=ended=pending=false;
      softwareFailed=!Open(original,originalOptions);
      mvcPackets=0;
      CLog::Log(softwareFailed?LOGERROR:LOGINFO,"AM9 MEMC software reopen mvc={} success={}",mvc,!softwareFailed);
      if (!softwareFailed)
      {
        SetSpeed(speed);
        SetCodecControl(control);
      }
      return;
    }
    Reset();
    if (software) software->Reopen();
  }
  void SetCodecControl(int flags) override
  {
    drain=(flags&DVD_CODEC_CTRL_DRAIN)!=0;
    control=flags;
    if (vpu) vpu->SetCodecControl(flags);
    if (software) software->SetCodecControl(flags);
  }
  bool AddData(const DemuxPacket& packet) override
  {
    if (softwareFailed) return true;
    if (vpu)
    {
      if (Skip(packet)) return true;
      const bool accepted=vpu->AddData(packet);
      if (mvc && accepted && packet.pts!=DVD_NOPTS_VALUE)
      {
        if (fedPts==DVD_NOPTS_VALUE)
        {
          fedPts=packet.pts;
          lastReady=std::chrono::steady_clock::now();
        }
        fedPts=std::max(fedPts,packet.pts);
      }
      if (vpu->AM9OpenFailed()) return true; // keep the packet for VC_REOPEN
      if (mvc && !frames && vpu->AM9Started())
      {
        const auto now=std::chrono::steady_clock::now();
        if (mvcStart==std::chrono::steady_clock::time_point{}) mvcStart=now;
        if (accepted && (++mvcPackets==1 || mvcPackets==24))
          CLog::Log(LOGINFO,"AM9 VPU MVC packets={} lastBytes={}",mvcPackets,packet.iSize);
        if (!accepted && now-mvcStart>=std::chrono::seconds(3))
        {
          mvcTimeout=true;
          return true; // include the blocked packet in VideoPlayer's replay queue
        }
      }
      submitted|=accepted;
      return accepted;
    }
    if (software) return software->AddData(packet);
    if (ended) Reset();
    if (nextMVC==DVD_NOPTS_VALUE && packet.iSize>0)
      nextMVC=packet.pts!=DVD_NOPTS_VALUE ? packet.pts : packet.dts;
    if (packet.iSize>0 && (++mvcPackets==1 || mvcPackets==120))
    {
      CLog::Log(LOGINFO,"AM9 MEMC MVC software packet bytes={} extraLayer={} sideData={}",
                packet.iSize,packet.elSize,packet.iSideDataElems);
      const auto* side=static_cast<const AVPacketSideData*>(packet.pSideData);
      for (int i=0;side && i<packet.iSideDataElems;++i)
        CLog::Log(LOGINFO,"AM9 MEMC MVC side type={} bytes={} blockAdditional={}",
                  int(side[i].type),side[i].size,side[i].type==AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL);
    }
    // A bad access unit is not EOF. Keep draining pictures already decoded.
    if (packet.iSize>0 && !stereo.Feed(packet.pData,packet.iSize,
                         packet.pts==DVD_NOPTS_VALUE?NO_TIME:std::llround(packet.pts)))
      CLog::Log(LOGERROR,"AM9 MEMC MVC feed failed size={} pts={:.0f} queued={}",
                packet.iSize,packet.pts,stereo.ready.size());
    return true;
  }

  VCReturn GetPicture(VideoPicture* out) override
  {
    if (!ClockedMVC()) return Produce(out);
    if (lead.Started() && lead.Pop(*out)) return VC_PICTURE;
    if (lead.Started()) return Produce(out);

    VideoPicture nextPicture;
    const auto ret=Produce(&nextPicture);
    if (ret==VC_EOF && lead.Pop(*out)) return VC_PICTURE;
    if (ret==VC_REOPEN || ret==VC_FLUSHED || ret==VC_ERROR) lead.Clear();
    if (ret!=VC_PICTURE) return ret;
    // Do not fill the startup reservoir with decoder preroll before a seek.
    if (!lead.Size() && (!nextPicture.am9.future || (nextPicture.iFlags&DVP_FLAG_DROPPED)))
    {
      out->CopyRef(nextPicture);
      return VC_PICTURE;
    }
    if (!lead.Prime(nextPicture,*out)) return VC_NONE;
    CLog::Log(LOGINFO,"AM9 MEMC MVC primed pairs={} spanMs={:.1f} asyncADLA={}",
              lead.Size()+1,(nextPicture.pts-out->pts)/1000.0,bool(adla));
    return VC_PICTURE;
  }

  VCReturn Produce(VideoPicture* out)
  {
    if (!pending)
    {
      const auto ret=Read();
      if (ret==VC_EOF && a.videoBuffer)
      {
        out->CopyRef(a);
        if(ClockedMVC())
        {
          MarkClocked(*out);
          a.Reset();
          return VC_PICTURE;
        }
        out->pts=next;
        out->dts=DVD_NOPTS_VALUE;
        out->iDuration=interval;
        next+=interval;
        if (!Due(next,a.pts+source))
          a.Reset();
        return VC_PICTURE;
      }
      if (ret!=VC_PICTURE) return ret;
      if (tab && b.videoBuffer && !(b.iFlags&(DVP_FLAG_DROPPED|DVP_FLAG_INTERLACED)))
      {
        if (b.videoBuffer->GetFormat()!=AV_PIX_FMT_YUV420P ||
            int(b.iWidth)!=inputWidth || int(b.iHeight)!=inputHeight) return VC_ERROR;
        VideoPicture packed;
        packed.SetParams(b);
        packed.iWidth*=2;
        packed.iHeight/=2;
        packed.qp_table=nullptr;
        Image src,dst;
        if (!Allocate(packed) || !Map(b,src) || !Map(packed,dst)) return VC_ERROR;
        b.videoBuffer->SyncStart();
        packed.videoBuffer->SyncStart();
        const bool ok=PackTAB(src,dst,inputWidth,inputHeight,bottomFirst);
        packed.videoBuffer->SyncEnd();
        b.videoBuffer->SyncEnd();
        if (!ok) return VC_ERROR;
        b.CopyRef(packed);
      }
      if (eyes==2)
      {
        b.am9.hdmi3D=hdmi3D;
        b.am9.topBottom=topBottom;
        b.am9.swapEyes=swapEyes;
        b.am9.views=2;
        b.stereoMode.clear();
        b.iDisplayWidth=b.iHeight*16/9;
        b.iDisplayHeight=b.iHeight;
      }
      if (!b.videoBuffer || b.videoBuffer->GetFormat()!=AV_PIX_FMT_YUV420P ||
          b.iFlags&(DVP_FLAG_DROPPED|DVP_FLAG_INTERLACED) ||
          b.pts==DVD_NOPTS_VALUE || b.iWidth%(eyes*2) || b.iHeight%2 ||
          b.iWidth<32 || b.iHeight<32 || b.iWidth>3840 || b.iHeight>1088)
      {
        a.Reset();
        out->CopyRef(b);
        MarkClocked(*out);
        b.Reset();
        return VC_PICTURE;
      }
      const bool spans=skip.Crossed(a.videoBuffer?a.pts:b.pts,b.pts);
      if (!a.videoBuffer || a.iWidth!=b.iWidth || a.iHeight!=b.iHeight ||
          b.pts-a.pts<source*0.5 || b.pts-a.pts>source*(spans?2.6:1.6))
      {
        // Preserve the original across a timestamp discontinuity; never
        // estimate motion between pictures on opposite sides of a seek.
        const bool previous=a.videoBuffer!=nullptr;
        if (previous) {out->CopyRef(a);MarkClocked(*out);}
        a.CopyRef(b);
        b.Reset();
        currentId=serial.fetch_add(1);
        next=a.pts;
        return previous ? VC_PICTURE : VC_NONE;
      }
      Image left,right;
      if (!Map(a,left) || !Map(b,right)) return VC_ERROR;
      // Source frames are immutable. Reuse the cut samples and already
      // prepared network input for A instead of synchronizing the old DMA
      // buffer for a second CPU access on every MVC pair.
      const auto prepStart=std::chrono::steady_clock::now();
      const bool cached=cutSampleId==currentId && !cutSamples.empty();
      const bool duplicate=a.am9.duplicateView && b.am9.duplicateView;
      const bool readA=!cached || (adla && !adla->Reuses(currentId,duplicate && eyes==2?1:eyes));
      if(readA) a.videoBuffer->SyncStart();
      b.videoBuffer->SyncStart();
      const auto begin=std::chrono::steady_clock::now();
      if(!cached)
      {
        cutSamples.clear();
        for(int y=0;y<int(a.iHeight);y+=24)
          for(int x=0;x<int(a.iWidth);x+=24)
            cutSamples.push_back(left.plane[0][y*left.stride[0]+x]);
      }
      int delta=0;
      size_t samples=0;
      for(int y=0;y<int(b.iHeight);y+=24)
        for(int x=0;x<int(b.iWidth);x+=24)
        {
          const auto luma=right.plane[0][y*right.stride[0]+x];
          delta+=std::abs(int(cutSamples[samples])-luma);
          cutSamples[samples++]=luma;
        }
      cut=delta>int(samples)*52;
      pair.futureId=serial.fetch_add(1);
      cutSampleId=pair.futureId;
      pair.useAdla=bool(adla);
      if(ClockedMVC())next=a.pts;
      if(adla && !cut)
        fields=adla->Submit(left,right,a.iWidth,a.iHeight,eyes,next,interval,a.pts,b.pts,currentId,pair.futureId,
                            duplicate,ClockedMVC());
      const auto done=std::chrono::steady_clock::now();
      b.videoBuffer->SyncEnd();
      if(readA) a.videoBuffer->SyncEnd();
      const auto prepEnd=std::chrono::steady_clock::now();
      prepUs+=std::chrono::duration_cast<std::chrono::microseconds>(prepEnd-prepStart).count();
      syncUs+=std::chrono::duration_cast<std::chrono::microseconds>((begin-prepStart)+(prepEnd-done)).count();
      ++prepCount;
      b.videoBuffer->Acquire();
      pair.future=std::shared_ptr<CVideoBuffer>(b.videoBuffer,[](CVideoBuffer* p){p->Release();});
      pair.currentId=currentId;
      pair.views=eyes;
      pair.hdmi3D=hdmi3D;
      pair.topBottom=topBottom;
      pair.swapEyes=swapEyes;
      pair.quality=level;
      pair.doubleRate=doubleRate || repeatFilm;
      pair.filmSteps=repeatFilm ? (spans ? 4u : 2u) : 0u;
      pending=true;
    }

    out->CopyRef(a);
    out->qp_table=nullptr;
    out->am9=pair;
    out->am9.cut=cut;
    if(ClockedMVC())
    {
      MarkClocked(*out);
      out->am9.pairDuration=b.pts-a.pts;
      out->iDuration=out->am9.pairDuration;
      out->pts=a.pts;
      out->dts=DVD_NOPTS_VALUE;
      if(!cut && !fields.empty())out->am9.adla=fields.front();
      if(outputId<=2)
        CLog::Log(LOGINFO,"AM9 MEMC MVC pair={} pts={:.0f} delta={:.0f} cut={} target={:.3f}",
                  outputId,out->pts,out->iDuration,cut,out->am9.targetFps);
      currentId=pair.futureId;
      pair={};
      fields.clear();
      a.CopyRef(b);
      b.Reset();
      pending=false;
      return VC_PICTURE;
    }
    out->am9.streamId=streamId;
    out->am9.outputId=++outputId;
    if (mvc && outputId<=2)
      CLog::Log(LOGINFO,"AM9 MEMC MVC output={} pts={:.0f} delta={:.0f} cut={}",outputId,next,b.pts-a.pts,cut);
    out->am9.targetFps=double(DVD_TIME_BASE)/interval;
    out->am9.phase=cut ? 0.0f : static_cast<float>(std::clamp((next-a.pts)/(b.pts-a.pts),0.0,1.0));
    if(!cut && out->am9.phase>.025f)
      for(const auto& field:fields)
        if(!field->exact || field->phase==out->am9.phase)
        {
          out->am9.adla=field;
          break;
        }
    out->pts=next;
    out->dts=DVD_NOPTS_VALUE;
    out->iDuration=interval;
    out->iRepeatPicture=0;
    next+=interval;
    if (!Due(next,b.pts))
    {
      currentId=pair.futureId;
      pair={};
      fields.clear();
      a.CopyRef(b);
      b.Reset();
      pending=false;
    }
    return VC_PICTURE;
  }
};

std::unique_ptr<CDVDVideoCodec> Create(CProcessInfo& info, CDVDStreamInfo& h, CDVDCodecOptions& options)
{
  if (!Level(h))
  {
    CLog::Log(LOGINFO,"AM9 MEMC rejected {}x{} rate={}/{} codec={} profile={} tag={:08x} stereo='{}' "
              "extra={} avcC={} interlaced={} depth={} hdr={} rotation={} crypto={} external={} 2D={} 3D={}",
              h.width,h.height,h.fpsrate,h.fpsscale,int(h.codec),int(h.profile),unsigned(h.codec_tag),
              h.stereo_mode,h.extradata.GetSize(),h.extradata.GetSize()>0 && h.extradata.GetData()[0]==1,
              bool(h.interlaced),int(h.bitdepth),int(h.hdrType),int(h.orientation),bool(h.cryptoSession),
              bool(h.externalInterfaces),
              CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt("videoplayer.am9memc2d"),
              CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt("videoplayer.am9memc3d"));
    return {};
  }
  auto decoder=std::make_unique<Codec>(info);
  if (decoder->Open(h,options)) return decoder;
  CLog::Log(LOGWARNING,"AM9 MEMC open failed stereo='{}' tag={:08x}",h.stereo_mode,unsigned(h.codec_tag));
  return {};
}
}
