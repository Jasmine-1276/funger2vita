#include "termina/video.hpp"
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include <stdexcept>
#include <sstream>
#if defined(_WIN32)
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <d3d11.h>
#include <d3d10.h>
#include <wrl/client.h>
#elif TERMINA_VITA
#include "termina/startup_log.hpp"
#include <psp2/avplayer.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/gxm.h>
#include <malloc.h>
#include <unordered_map>
#endif

namespace termina {
using MovieClock=std::chrono::steady_clock;
struct VideoPlayer::Impl {
    MovieAudio audio;
    bool audioAvailable=true;
    SDL_Texture* texture=nullptr;
#if TERMINA_VITA
    std::array<SDL_Texture*,4> textures{};
    std::array<void*,4> texturePixels{};
    std::array<int,4> texturePitches{};
    enum class TextureUse {Free,Writing,Ready,Front,Retired};
    std::array<TextureUse,4> textureUse{};
    std::array<std::uint64_t,4> lastDraw{};
    std::deque<std::pair<std::size_t,double>> readyTextures;
    std::atomic<bool> gpuPoolReady{false};
    std::atomic<std::uint64_t> workerDropped{0};
    std::size_t textureIndex=0;
    std::uint64_t drawCount=0;
    bool yuvProfileReady=false,dmaLogged=false;
#endif
    bool planarTexture=false;
    std::vector<Uint8> chroma;
    int width=0,height=0;
    bool started=false,ended=true,clockStarted=false,playbackEnabled=true,preparationPaused=false;
    MovieClock::time_point origin{},requestTime{};
    Statistics stats;
    std::atomic<bool> stopping{false},decoderDone{false};
    std::thread worker;
    mutable std::mutex mutex;
    std::condition_variable ready;
    std::string failure;
    double lastPts=0;
    void destroyTexture() {
#if TERMINA_VITA
        for(auto*& item:textures){if(item)SDL_DestroyTexture(item);item=nullptr;}
        textureIndex=0;yuvProfileReady=false;dmaLogged=false;gpuPoolReady=false;
        texturePixels.fill(nullptr);texturePitches.fill(0);textureUse.fill(TextureUse::Free);lastDraw.fill(0);readyTextures.clear();
#else
        if(texture)SDL_DestroyTexture(texture);
#endif
        texture=nullptr;
    }
    void fail(const std::string& message) {std::lock_guard<std::mutex> lock(mutex);failure=message;decoderDone=true;}
    void pushAudio(const std::int16_t* data,std::size_t frames) {
        if(!audioAvailable)return;
        while(frames && !stopping) {
            const auto written=audio.push(data,frames);frames-=written;data+=written*2;
            if(!written)std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    bool upload(SDL_Renderer* renderer,const Uint8* y,int pitch,const Uint8* uv,int uvPitch,int w,int h) {
        if(w<=0 || h<=0 || w>1920 || h>1088) {fail("Unsupported movie dimensions");return false;}
        if(!texture || width!=w || height!=h) {
            destroyTexture();
            SDL_RendererInfo info{};SDL_GetRendererInfo(renderer,&info);
            const auto supports=[&](Uint32 format){return std::find(info.texture_formats,info.texture_formats+info.num_texture_formats,format)!=info.texture_formats+info.num_texture_formats;};
            planarTexture=!supports(SDL_PIXELFORMAT_NV12) && supports(SDL_PIXELFORMAT_IYUV);
            stats.gpuColorConversion=(info.flags&SDL_RENDERER_ACCELERATED) && (supports(SDL_PIXELFORMAT_NV12) || planarTexture);
            // Legacy Windows D3D9 advertises planar YUV, not NV12. Split only
            // its UV plane; never accidentally select SDL's RGB software path.
            texture=SDL_CreateTexture(renderer,planarTexture?SDL_PIXELFORMAT_IYUV:SDL_PIXELFORMAT_NV12,SDL_TEXTUREACCESS_STREAMING,w,h);
            if(!texture) {fail(std::string("NV12 movie texture: ")+SDL_GetError());return false;}
            width=w;height=h;stats.width=w;stats.height=h;
            SDL_SetTextureBlendMode(texture,SDL_BLENDMODE_NONE);
            SDL_SetTextureScaleMode(texture,SDL_ScaleModeLinear);
#if TERMINA_VITA
            textures[0]=texture;
            // Four slots allow one front texture plus GPU/display-queue
            // retirement and an independently uploaded next frame.
            for(std::size_t i=1;i<textures.size();++i) {
                textures[i]=SDL_CreateTexture(renderer,planarTexture?SDL_PIXELFORMAT_IYUV:SDL_PIXELFORMAT_NV12,SDL_TEXTUREACCESS_STREAMING,w,h);
                if(!textures[i]){fail(SDL_GetError());return false;}
                SDL_SetTextureBlendMode(textures[i],SDL_BLENDMODE_NONE);SDL_SetTextureScaleMode(textures[i],SDL_ScaleModeLinear);
            }
#endif
            if(planarTexture)chroma.resize(static_cast<std::size_t>(w)*h/2);
        }
        int result=0;
        if(planarTexture) {
            auto* u=chroma.data();auto* v=u+w*h/4;
            for(int row=0;row<h/2;++row)for(int x=0;x<w/2;++x) {
                u[row*(w/2)+x]=uv[row*uvPitch+x*2];v[row*(w/2)+x]=uv[row*uvPitch+x*2+1];
            }
            result=SDL_UpdateYUVTexture(texture,nullptr,y,pitch,u,w/2,v,w/2);
        } else result=SDL_UpdateNVTexture(texture,nullptr,y,pitch,uv,uvPitch);
        if(result!=0) {fail(SDL_GetError());return false;}
#if TERMINA_VITA
        yuvProfileReady=true; // First SDL upload sets GXM's correct YUV profile.
        if(planarTexture || !stats.gpuColorConversion){fail("Vita movie playback requires native NV12 textures");return false;}
        // Resolve mapped addresses on the renderer thread. Workers never call
        // SDL; only the independent GXM transfer API accesses these buffers.
        for(std::size_t i=0;i<textures.size();++i) {
            if(SDL_LockTexture(textures[i],nullptr,&texturePixels[i],&texturePitches[i])!=0){fail(SDL_GetError());return false;}
            SDL_UnlockTexture(textures[i]);
        }
        {std::lock_guard<std::mutex> lock(mutex);textureUse[0]=TextureUse::Front;}
        gpuPoolReady.store(true,std::memory_order_release);
#endif
        ++stats.presented;return true;
    }
#if defined(_WIN32)
    struct Frame {std::vector<Uint8> nv12;int width=0,height=0;double pts=0;};
    std::deque<Frame> frames;
    std::atomic<std::uint64_t> decoded{0};
    void decode(const fs::path& path) {
        using Microsoft::WRL::ComPtr;
        const HRESULT com=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        bool mf=false;
        try {
            const auto check=[](HRESULT hr,const char* operation) {
                if(FAILED(hr)){std::ostringstream s;s<<operation<<" (0x"<<std::hex<<static_cast<unsigned long>(hr)<<")";throw std::runtime_error(s.str());}
            };
            check(com,"Movie COM initialization");
            check(MFStartup(MF_VERSION,MFSTARTUP_LITE),"Media Foundation startup");mf=true;
            // Native DXVA decoder when supported; keep NV12 output even when MF
            // must use its software decoder. SDL performs YUV conversion on GPU.
            ComPtr<IMFAttributes> attributes;check(MFCreateAttributes(&attributes,6),"Movie attributes");
            attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,TRUE);
            attributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING,TRUE);
            ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;
            ComPtr<IMFDXGIDeviceManager> manager;UINT token=0;
            if(SUCCEEDED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,
                    D3D11_CREATE_DEVICE_VIDEO_SUPPORT|D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,
                    D3D11_SDK_VERSION,&device,nullptr,&context)) &&
               SUCCEEDED(MFCreateDXGIDeviceManager(&token,&manager)) && SUCCEEDED(manager->ResetDevice(device.Get(),token))) {
                ComPtr<ID3D10Multithread> multithread;
                if(SUCCEEDED(device.As(&multithread)))multithread->SetMultithreadProtected(TRUE);
                attributes->SetUnknown(MF_SOURCE_READER_D3D_MANAGER,manager.Get());
            }
            ComPtr<IMFSourceReader> reader;
            check(MFCreateSourceReaderFromURL(path.wstring().c_str(),attributes.Get(),&reader),"Open movie");
            check(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS,FALSE),"Select movie streams");
            check(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM,TRUE),"Select video");
            ComPtr<IMFMediaType> video;check(MFCreateMediaType(&video),"Video type");
            video->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video);video->SetGUID(MF_MT_SUBTYPE,MFVideoFormat_NV12);
            check(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,nullptr,video.Get()),"Set NV12 video");
            check(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,&video),"Get video format");
            UINT32 w=0,h=0;check(MFGetAttributeSize(video.Get(),MF_MT_FRAME_SIZE,&w,&h),"Video dimensions");
            if(!w || !h || w>1920 || h>1088 || (w&1) || (h&1))throw std::runtime_error("Unsupported movie dimensions");
            bool hasAudio=false;
            ComPtr<IMFMediaType> nativeAudio;
            if(SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM,0,&nativeAudio))) {
                ComPtr<IMFMediaType> pcm;check(MFCreateMediaType(&pcm),"Audio type");
                pcm->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Audio);pcm->SetGUID(MF_MT_SUBTYPE,MFAudioFormat_PCM);
                pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS,2);pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,44100);
                pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,16);pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT,4);
                pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,176400);
                check(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM,TRUE),"Select audio");
                check(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM,nullptr,pcm.Get()),"Set movie PCM");hasAudio=true;
            }
            bool videoEof=false,audioEof=!hasAudio;
            // Resolve the real stream IDs by reading each selected stream. The
            // first sample of each is retained, not discarded.
            double audioUntil=0,videoUntil=0;
            auto readVideo=[&]() {
                DWORD index=0,flags=0;LONGLONG pts=0;ComPtr<IMFSample> sample;
                check(reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM,0,&index,&flags,&pts,&sample),"Decode video");
                if(flags&MF_SOURCE_READERF_ERROR)throw std::runtime_error("Movie video decoder error");
                if(flags&MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                    ComPtr<IMFMediaType> current;GUID subtype{};
                    check(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,&current),"Updated movie format");
                    check(current->GetGUID(MF_MT_SUBTYPE,&subtype),"Updated movie subtype");
                    UINT32 newW=0,newH=0;check(MFGetAttributeSize(current.Get(),MF_MT_FRAME_SIZE,&newW,&newH),"Updated movie dimensions");
                    if(subtype!=MFVideoFormat_NV12 || newW!=w || newH!=h)throw std::runtime_error("Unexpected movie format change");
                }
                if(flags&MF_SOURCE_READERF_ENDOFSTREAM)videoEof=true;
                if(!sample)return;
                ComPtr<IMFMediaBuffer> buffer;check(sample->ConvertToContiguousBuffer(&buffer),"Movie frame buffer");
                Frame frame;frame.width=static_cast<int>(w);frame.height=static_cast<int>(h);frame.pts=pts/10000000.0;
                videoUntil=frame.pts;
                const auto bytes=static_cast<std::size_t>(w)*h*3/2;
                frame.nv12.resize(bytes);
                ComPtr<IMF2DBuffer> image;
                if(SUCCEEDED(buffer.As(&image))) {
                    check(image->ContiguousCopyTo(frame.nv12.data(),static_cast<DWORD>(bytes)),"Copy NV12 movie frame");
                } else {
                    BYTE* data=nullptr;DWORD size=0;check(buffer->Lock(&data,nullptr,&size),"Map movie frame");
                    if(size<bytes){buffer->Unlock();throw std::runtime_error("Truncated NV12 movie frame");}
                    std::memcpy(frame.nv12.data(),data,bytes);buffer->Unlock();
                }
                std::unique_lock<std::mutex> lock(mutex);
                ready.wait(lock,[&]{return stopping || frames.size()<4;});
                if(!stopping){frames.push_back(std::move(frame));++decoded;}
            };
            while(!stopping && (!videoEof || !audioEof)) {
                // SourceReader caches the other stream internally. Keep the two
                // within 100ms to bound demux buffering and sustain the callback.
                if(!audioEof && (videoEof || audioUntil<=videoUntil+0.1)) {
                    DWORD index=0,flags=0;LONGLONG pts=0;ComPtr<IMFSample> sample;
                    check(reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM,0,&index,&flags,&pts,&sample),"Decode movie audio");
                    if(flags&MF_SOURCE_READERF_ERROR)throw std::runtime_error("Movie audio decoder error");
                    if(flags&MF_SOURCE_READERF_ENDOFSTREAM)audioEof=true;
                    if(sample) {
                        ComPtr<IMFMediaBuffer> buffer;check(sample->ConvertToContiguousBuffer(&buffer),"Movie audio buffer");
                        BYTE* data=nullptr;DWORD size=0;check(buffer->Lock(&data,nullptr,&size),"Map movie audio");
                        pushAudio(reinterpret_cast<const std::int16_t*>(data),size/4);buffer->Unlock();
                        audioUntil=pts/10000000.0+size/176400.0;
                    }
                } else if(!videoEof) {readVideo();}
            }
        } catch(const std::exception& e) {fail(e.what());}
        if(mf)MFShutdown();
        if(SUCCEEDED(com))CoUninitialize();
        decoderDone=true;
    }
#elif TERMINA_VITA
    SceAvPlayerHandle handle=0;
    bool moduleOwned=false;
    struct Frame {const Uint8* pixels=nullptr;int width=0,height=0;double pts=0;};
    std::optional<Frame> pendingFrame;
    bool framePending=false;
    std::thread preparationWorker, videoWorker;
    std::atomic<std::uint64_t> decoded{0};
    static void event(void*,int32_t id,int32_t source,void* data) {
        std::ostringstream message;message<<"[movie-player] event="<<id<<" source="<<source<<" data="<<data;
        writeStartupLog(message.str());
    }
    std::mutex allocationMutex;
    std::unordered_map<void*,SceUID> allocations;
    static void* allocate(void*,uint32_t alignment,uint32_t size) {return memalign(std::max(8u,alignment),size);}
    static void release(void*,void* ptr) {free(ptr);}
    static void* allocateFrame(void* opaque,uint32_t alignment,uint32_t size) {
        auto& self=*static_cast<Impl*>(opaque);
        const auto align=std::max(alignment,0x40000u);
        auto bytes=(size+align-1)&~(align-1);
        SceKernelAllocMemBlockOpt options{};options.size=sizeof(options);options.attr=4;options.alignment=align;
        auto block=sceKernelAllocMemBlock("Termina movie",SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,bytes,&options);
        if(block<0) {
            // The map can fill the small CDRAM pool. The decoder also accepts
            // physically-contiguous uncached main memory; retain the map's
            // textures to avoid a cold multi-second reload after the movie.
            const auto physicalAlign=std::max(alignment,0x100000u);
            bytes=(size+physicalAlign-1)&~(physicalAlign-1);
            block=sceKernelAllocMemBlock("Termina movie main",SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,bytes,nullptr);
            if(block>=0)writeStartupLog("[movie-player] output uses contiguous main memory; CDRAM retained for map");
        }
        if(block<0){std::ostringstream log;log<<"[movie-player] frame alloc size="<<size<<" alignment="<<alignment<<" error=0x"<<std::hex<<block;writeStartupLog(log.str());return nullptr;}
        void* ptr=nullptr;
        const int baseResult=sceKernelGetMemBlockBase(block,&ptr);
        const int mapResult=baseResult<0?baseResult:sceGxmMapMemory(ptr,bytes,static_cast<SceGxmMemoryAttribFlags>(SCE_GXM_MEMORY_ATTRIB_READ|SCE_GXM_MEMORY_ATTRIB_WRITE));
        if(mapResult<0) {
            std::ostringstream log;log<<"[movie-player] frame map size="<<size<<" error=0x"<<std::hex<<mapResult;writeStartupLog(log.str());
            sceKernelFreeMemBlock(block);return nullptr;
        }
        std::lock_guard<std::mutex> lock(self.allocationMutex);self.allocations.emplace(ptr,block);return ptr;
    }
    static void releaseFrame(void* opaque,void* ptr) {
        auto& self=*static_cast<Impl*>(opaque);std::lock_guard<std::mutex> lock(self.allocationMutex);
        const auto it=self.allocations.find(ptr);if(it==self.allocations.end())return;
        sceGxmUnmapMemory(ptr);sceKernelFreeMemBlock(it->second);self.allocations.erase(it);
    }
    bool open(const fs::path& path) {
        if(sceSysmoduleIsLoaded(SCE_SYSMODULE_AVPLAYER)!=SCE_SYSMODULE_LOADED) {
            if(sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER)<0){fail("Cannot load Vita hardware movie player");return false;}
            moduleOwned=true;
        }
        SceAvPlayerInitData init{};
        init.memoryReplacement={this,allocate,release,allocateFrame,releaseFrame};
        init.basePriority=0x7d;init.numOutputVideoFrameBuffers=5;init.autoStart=SCE_TRUE;
        init.eventReplacement={this,event};init.debugLevel=1;
        init.defaultLanguage="eng";
        handle=sceAvPlayerInit(&init);
        // The Vita ABI returns an opaque user-memory pointer in this int-typed
        // handle (hardware returned 0x87a87a60). Its sign bit is NOT an error.
        // Native SCE errors occupy 0x80xxxxxx; null also means no player.
        if(!handle || (static_cast<std::uint32_t>(handle)&0xff000000u)==0x80000000u) {
            std::ostringstream message;message<<"Vita movie init failed: 0x"<<std::hex<<handle;
            handle=0;fail(message.str());return false;
        }
        const int sourceResult=sceAvPlayerAddSource(handle,path.string().c_str());
        if(sourceResult<0){std::ostringstream message;message<<"Vita movie source failed: 0x"<<std::hex<<sourceResult;fail(message.str());return false;}
        if(stopping) return false;
        worker=std::thread([this]{
            sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_2);
            while(!stopping) {
                SceAvPlayerFrameInfo pcm{};
                if(sceAvPlayerGetAudioData(handle,&pcm)) {
                    if(pcm.details.audio.channelCount!=2 || pcm.details.audio.sampleRate!=44100) {
                        fail("Movie cache must contain 44100Hz stereo audio");break;
                    }
                    pushAudio(reinterpret_cast<const std::int16_t*>(pcm.pData),pcm.details.audio.size/4);
                } else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        videoWorker=std::thread([this]{
            sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_2);
            bool seenVideo=false;auto inactiveSince=MovieClock::now();
            while(!stopping) {
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    ready.wait(lock,[this]{return stopping || !framePending;});
                    if(stopping)break;
                }
                SceAvPlayerFrameInfo video{};
                if(sceAvPlayerGetVideoData(handle,&video)) {
                    seenVideo=true;inactiveSince=MovieClock::now();
                    Frame frame;frame.width=static_cast<int>(video.details.video.width);frame.height=static_cast<int>(video.details.video.height);frame.pts=video.timeStamp/1000.0;
                    if(frame.width<=0 || frame.height<=0 || frame.width>1920 || frame.height>1088) {fail("Unsupported movie dimensions");break;}
                    if(!gpuPoolReady.load(std::memory_order_acquire)) {
                        frame.pixels=video.pData;
                        std::lock_guard<std::mutex> lock(mutex);
                        pendingFrame=frame;framePending=true;++decoded;
                    } else {
                        if(frame.width!=width || frame.height!=height){fail("Movie dimensions changed during playback");break;}
                        std::size_t slot=textures.size();
                        {
                            std::unique_lock<std::mutex> lock(mutex);
                            const auto findSlot=[this] {
                                for(std::size_t i=0;i<textures.size();++i)
                                    if(textureUse[i]==TextureUse::Free || (textureUse[i]==TextureUse::Retired && drawCount-lastDraw[i]>=3))return i;
                                return textures.size();
                            };
                            while(!stopping && (slot=findSlot())==textures.size()) {
                                if(readyTextures.size()>1) {
                                    slot=readyTextures.front().first;readyTextures.pop_front();++workerDropped;break;
                                }
                                ready.wait_for(lock,std::chrono::milliseconds(1));
                            }
                            if(stopping)break;
                            textureUse[slot]=TextureUse::Writing;
                        }
                        const int pitch=(width+15)&~15,targetPitch=texturePitches[slot];
                        auto* destination=static_cast<Uint8*>(texturePixels[slot]);
                        const auto copy=[&](const void* source,void* target,int rows) {
                            return sceGxmTransferCopy(width,rows,0,0,SCE_GXM_TRANSFER_COLORKEY_NONE,
                                SCE_GXM_TRANSFER_FORMAT_U8_R,SCE_GXM_TRANSFER_LINEAR,source,0,0,pitch,
                                SCE_GXM_TRANSFER_FORMAT_U8_R,SCE_GXM_TRANSFER_LINEAR,target,0,0,targetPitch,nullptr,0,nullptr);
                        };
                        int result=copy(video.pData,destination,height);
                        if(result>=0)result=copy(video.pData+pitch*height,destination+targetPitch*height,height/2);
                        const int completed=sceGxmTransferFinish();if(result>=0)result=completed;
                        if(result<0){std::ostringstream message;message<<"GXM movie transfer failed: 0x"<<std::hex<<result;fail(message.str());break;}
                        if(!dmaLogged){writeStartupLog("[movie-player] worker GXM transfers enabled (four NV12 textures)");dmaLogged=true;}
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            textureUse[slot]=TextureUse::Ready;readyTextures.emplace_back(slot,frame.pts);++decoded;
                        }
                    }
                } else {
                    if(sceAvPlayerIsActive(handle))inactiveSince=MovieClock::now();
                    else if(seenVideo && MovieClock::now()-inactiveSince>std::chrono::milliseconds(100)){decoderDone=true;break;}
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        });return true;
    }
#endif
};

VideoPlayer::VideoPlayer():impl_(std::make_unique<Impl>()){}
VideoPlayer::~VideoPlayer(){stop();}
MovieAudio& VideoPlayer::audio(){return impl_->audio;}
void VideoPlayer::setAudioAvailable(bool available){impl_->audioAvailable=available;}
fs::path VideoPlayer::resolveMovie(const fs::path& root,const fs::path& cache,const std::string& name) {
    const fs::path filename(name);
    // Authored names are basenames; never let scripts escape the movie roots.
    if(name.empty() || filename.has_parent_path() || name.find(':')!=std::string::npos)return {};
    const auto mp4=filename.stem().string()+".mp4";
    for(const auto& directory:{cache,root/"movies"}) {
        if(directory.empty())continue;
        std::error_code ec;const auto candidate=directory/mp4;
        if(fs::is_regular_file(candidate,ec))return candidate;
    }
    return {};
}
bool VideoPlayer::start(const fs::path& path, bool deferred) {
    stop();auto& s=*impl_;s.failure.clear();s.stats={};s.stopping=false;s.decoderDone=false;
    s.started=true;s.ended=false;s.clockStarted=false;s.lastPts=0;s.requestTime=MovieClock::now();
    s.playbackEnabled=!deferred;
    if(path.empty()){s.fail("Movie MP4 not found; run tools/prepare-movies.sh into the movie cache");return false;}
#if defined(_WIN32)
    s.decoded=0;s.worker=std::thread([&s,path]{s.decode(path);});return true;
#elif TERMINA_VITA
    s.decoded=0;s.drawCount=0;s.workerDropped=0;
    try {
        s.preparationWorker = std::thread([&s, path] {
            const auto thread = sceKernelGetThreadId();
            const int affinity = sceKernelChangeThreadCpuAffinityMask(thread, SCE_KERNEL_CPU_MASK_USER_2);
            writeStartupLog("Video preparation affinity=" + std::to_string(sceKernelGetThreadCpuAffinityMask(thread)) +
                " result=" + std::to_string(affinity));
            try {
                if (!s.stopping) s.open(path);
            } catch (const std::exception& error) {
                s.fail(error.what());
            }
        });
    } catch (const std::exception& error) {
        s.fail(error.what());
        return false;
    }
    return true;
#else
    s.fail("Native movie playback is available on Windows and Vita");return false;
#endif
}
void VideoPlayer::play() {
    impl_->playbackEnabled=true;
    impl_->requestTime=MovieClock::now();
}
void VideoPlayer::stop() {
    auto& s=*impl_;s.stopping=true;s.audio.playing=false;s.ready.notify_all();
#if TERMINA_VITA
    // Preparation owns the handle until it finishes starting the feeders.
    if(s.preparationWorker.joinable())s.preparationWorker.join();
#endif
    if(s.worker.joinable())s.worker.join();
#if TERMINA_VITA
    if(s.started && s.clockStarted)writeStartupLog("[movie-player] presentation draws="+std::to_string(s.drawCount));
    if(s.videoWorker.joinable())s.videoWorker.join();
    if(s.handle){sceAvPlayerStop(s.handle);sceAvPlayerClose(s.handle);s.handle=0;}
    s.pendingFrame.reset();s.framePending=false;
    if(s.moduleOwned){sceSysmoduleUnloadModule(SCE_SYSMODULE_AVPLAYER);s.moduleOwned=false;}
#elif defined(_WIN32)
    s.frames.clear();
#endif
    s.destroyTexture();
    std::vector<Uint8>().swap(s.chroma);
    s.width=s.height=0;s.audio.reset();s.started=false;s.ended=true;s.preparationPaused=false;
}
void VideoPlayer::update(SDL_Renderer* renderer) {
    auto& s=*impl_;if(!s.started || s.ended)return;
    if(!error().empty()){s.ended=true;s.audio.playing=false;return;}
    const auto now=MovieClock::now();
    // Preparation uploads the first frame but never consumes its playback time
    // or audio. Vita retains framePending so its worker cannot run past it.
    if(!s.playbackEnabled && s.texture)return;
    if(s.playbackEnabled && s.texture && !s.clockStarted) {
#if TERMINA_VITA
        if(s.preparationPaused){sceAvPlayerResume(s.handle);s.preparationPaused=false;}
#endif
        s.clockStarted=true;s.origin=now;s.audio.playing=true;
#if TERMINA_VITA
        {std::lock_guard<std::mutex> lock(s.mutex);s.framePending=false;}
        s.ready.notify_one();
#endif
    }
    if(!s.clockStarted && std::chrono::duration<double>(now-s.requestTime).count()>10) {
        s.fail("Movie startup timed out");s.ended=true;return;
    }
#if defined(_WIN32)
    Impl::Frame selected;bool have=false,queueEmpty=false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if(s.playbackEnabled && !s.clockStarted && !s.frames.empty()) {s.origin=now-std::chrono::duration_cast<MovieClock::duration>(std::chrono::duration<double>(s.frames.front().pts));s.clockStarted=true;s.audio.playing=true;}
        const double elapsed=s.clockStarted?std::chrono::duration<double>(now-s.origin).count():0;
        while(!s.frames.empty() && s.frames.front().pts<=elapsed+0.002) {
            if(have)++s.stats.dropped;
            selected=std::move(s.frames.front());s.frames.pop_front();have=true;
        }
        queueEmpty=s.frames.empty();
    }
    s.ready.notify_one();s.stats.decoded=s.decoded;
    if(have) {s.lastPts=selected.pts;s.upload(renderer,selected.nv12.data(),selected.width,selected.nv12.data()+selected.width*selected.height,selected.width,selected.width,selected.height);}
    if(s.clockStarted)s.stats.seconds=std::chrono::duration<double>(now-s.origin).count();
    if(s.decoderDone && queueEmpty && !s.audio.buffered() && s.stats.seconds>=s.lastPts+1.0/60) {s.ended=true;s.audio.playing=false;}
#elif TERMINA_VITA
    Impl::Frame selected;bool have=false,queueEmpty=false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if(s.pendingFrame){selected=*s.pendingFrame;s.pendingFrame.reset();have=true;}
        if(!s.readyTextures.empty()) {
            while(s.readyTextures.size()>1){s.textureUse[s.readyTextures.front().first]=Impl::TextureUse::Free;s.readyTextures.pop_front();++s.stats.dropped;}
            const auto ready=s.readyTextures.front();s.readyTextures.pop_front();
            s.textureUse[s.textureIndex]=Impl::TextureUse::Retired;
            s.textureIndex=ready.first;s.textureUse[s.textureIndex]=Impl::TextureUse::Front;
            s.texture=s.textures[s.textureIndex];s.lastPts=ready.second;++s.stats.presented;
        }
        queueEmpty=!s.framePending && s.readyTextures.empty();
    }
    s.stats.decoded=s.decoded;
    if(have) {
        if(s.playbackEnabled && !s.clockStarted){s.clockStarted=true;s.origin=now;s.audio.playing=true;}
        const int w=selected.width,h=selected.height;
        const int pitch=(w+15)&~15;
        s.upload(renderer,selected.pixels,pitch,selected.pixels+pitch*h,pitch,w,h);s.lastPts=selected.pts;
        if(!s.playbackEnabled && s.texture){sceAvPlayerPause(s.handle);s.preparationPaused=true;}
        if(s.playbackEnabled){std::lock_guard<std::mutex> lock(s.mutex);s.framePending=false;}
        s.ready.notify_one();
    }
    if(s.clockStarted)s.stats.seconds=std::chrono::duration<double>(now-s.origin).count();
    if(s.decoderDone && queueEmpty && !s.audio.buffered()){s.ended=true;s.audio.playing=false;}
#else
    (void)renderer;
#endif
}
bool VideoPlayer::draw(SDL_Renderer* renderer, Uint8 background) {
    auto& s=*impl_;
    SDL_SetRenderDrawColor(renderer,background,background,background,255);SDL_RenderClear(renderer);
    if(!s.texture)return true;
#if TERMINA_VITA
    {std::lock_guard<std::mutex> lock(s.mutex);++s.drawCount;s.lastDraw[s.textureIndex]=s.drawCount;}
    s.ready.notify_one();
#endif
    int w=0,h=0;SDL_RenderGetLogicalSize(renderer,&w,&h);if(!w || !h)SDL_GetRendererOutputSize(renderer,&w,&h);
    const double scale=std::min(static_cast<double>(w)/s.width,static_cast<double>(h)/s.height);
    SDL_FRect dst{static_cast<float>((w-s.width*scale)/2),static_cast<float>((h-s.height*scale)/2),static_cast<float>(s.width*scale),static_cast<float>(s.height*scale)};
    return SDL_RenderCopyF(renderer,s.texture,nullptr,&dst)==0;
}
bool VideoPlayer::finished()const{return impl_->ended;}
std::string VideoPlayer::error()const{std::lock_guard<std::mutex> lock(impl_->mutex);return impl_->failure;}
VideoPlayer::Statistics VideoPlayer::statistics()const{
    auto stats=impl_->stats;
#if TERMINA_VITA
    stats.dropped+=impl_->workerDropped;
#endif
    return stats;
}
}
