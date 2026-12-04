#define NOMINMAX
#include <obs-module.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>
#include <graphics/vec4.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <mutex>
#include <cmath>
#include <cstring>
#include "../denoise/obs_bridge/obs_denoise_bridge.h"
#include <memory>
#include <future>
#include <chrono>
#include "empty_calibration.h"
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
#include "fused_gpu.hpp"
#include <callback/proc.h>
#endif

OBS_DECLARE_MODULE()
#ifdef CYANMIRROR_FUSED_PREVIEW_PACKAGE
MODULE_EXPORT const char *obs_module_description(void) { return "CyanMirror Professional camera preview (separate source, green 1080x1920 SDR)"; }
#else
MODULE_EXPORT const char *obs_module_description(void) { return "Classic camera core reconstruction bootstrap (not full-chain equivalent)"; }
#endif

struct Camera {
    obs_source_t *self{}, *capture{};
    gs_texrender_t *input{}, *keyed{};
    gs_texture_t *reference{};
    gs_effect_t *effect{};
    gs_effect_t *edgeEffect{};
    gs_texrender_t *edge[13]{};
    std::mutex mutex;
    bool dirty=true, green=true, spill=true;
    uint32_t rw=1080,rh=1920;
    std::string refPath;
    float red=.7f,other=.7f,black=.05f,white=.95f,refGain=.9f;
    float spillRed=.65f,spillOther=.5f,neutral=.3f,saturation=2,gamma=3,gain=2;
    float multiply[3]={1,1,1};
    bool subtract=true,protectOpaque=false;
    bool edges=true,edgeUnpremulti=false;
    bool loggedStatus=false,lastEdges=false;
    float edgeRed=.75f,edgeOther=.75f,edgeBlack=.4f,edgeWhite=.65f;
    bool denoiseEnabled=true,resetDenoise=true,denoiseSuccess=false,denoiseFailed=false;
    std::unique_ptr<ObsClassicDenoiseBridge> denoiser;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    bool fusedRequested=false,fusedFailed=false;
    uint64_t fusedFrames=0;
    gs_texture_t *fusedReference{};
    std::unique_ptr<cyanmirror::fused::Pipeline> fused;
#endif
    uint64_t lastFrameTime=UINT64_MAX;
    gs_texture_t *cachedResult{};
    uint32_t cachedWidth=0,cachedHeight=0;
    uint64_t consumedFrames=0,staleReuses=0,duplicateReuses=0;
    uint64_t lastInputTimestamp=0,repeatedInputTimestamps=0,regressedInputTimestamps=0;
    std::filesystem::path generatedReference,calibrationJobPath;
    std::future<int> calibrationJob;
    bool calibrationPending=false;
    std::chrono::steady_clock::time_point calibrationDeadline{};
    std::string calibrationStatus="Capture the visible green or blue screen. Gaps behind the foreground can be filled.";
};

static std::filesystem::path generated_path(obs_source_t *source,bool green) {
    const char *id=obs_source_get_uuid(source);
    if(!id)return {};
    const std::string uuid(id);
    if(uuid.size()!=36||uuid.find_first_not_of("0123456789abcdefABCDEF-")!=std::string::npos)return {};
    // Keep the existing green path for upgrade compatibility and never reuse it in blue mode.
    const std::string relative=std::string(green?"empty-calibration/":"blue-calibration/")+uuid+"/reference.rgba32f";
    char *native=obs_module_config_path(relative.c_str());
    auto path=native?std::filesystem::u8path(native):std::filesystem::path{};
    bfree(native);return path;
}

static bool request_calibration(obs_properties_t *,obs_property_t *,void *v) {
    if(!v)return false;
    auto *c=static_cast<Camera*>(v);
    std::lock_guard<std::mutex> lock(c->mutex);
    if(c->calibrationJob.valid()||c->calibrationPending)return false;
    if(!c->refPath.empty())c->calibrationStatus="Clear the imported reference before generating a camera reference.";
    else if(c->generatedReference.empty())c->calibrationStatus="No per-source calibration path is available.";
    else if(c->rw!=empty_calibration::width||c->rh!=empty_calibration::height)
        c->calibrationStatus="Calibration currently requires a 1080x1920 camera frame.";
    else {
        c->calibrationPending=true;
        c->calibrationDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        c->calibrationStatus="Waiting for a fresh camera frame.";
    }
    blog(LOG_INFO,"[classic-camera] calibration: %s",c->calibrationStatus.c_str());
    return true;
}

static void poll_calibration(Camera *c) {
    if(c->calibrationPending&&std::chrono::steady_clock::now()>=c->calibrationDeadline) {
        c->calibrationPending=false;
        c->calibrationStatus="No new camera frame reached the calibration button.";
        blog(LOG_WARNING,"[classic-camera] calibration: %s",c->calibrationStatus.c_str());
    }
    if(!c->calibrationJob.valid()||c->calibrationJob.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
    try {
        const int support=c->calibrationJob.get();
        c->calibrationStatus="Saved the generated reference. Fill support: "+std::to_string(support)+".";
        if(c->refPath.empty()&&c->calibrationJobPath==c->generatedReference) {
            c->dirty=true;c->resetDenoise=true;c->loggedStatus=false;
        }
        blog(LOG_INFO,"[classic-camera] calibration saved: %s (fill support=%d)",c->calibrationJobPath.u8string().c_str(),support);
    } catch(const std::exception &e) {
        c->calibrationStatus=e.what();
        blog(LOG_WARNING,"[classic-camera] calibration rejected: %s",c->calibrationStatus.c_str());
    }
}

static void capture_for_calibration(Camera *c,const obs_source_frame &frame) {
    if(!c->calibrationPending)return;
    c->calibrationPending=false;
    constexpr size_t stride=empty_calibration::width*4;
    if(!c->refPath.empty()||frame.width!=empty_calibration::width||frame.height!=empty_calibration::height||
       frame.format!=VIDEO_FORMAT_BGRX||frame.linesize[0]<stride||!frame.data[0]) {
        c->calibrationStatus="Calibration needs a fresh 1080x1920 SDR BGRX frame without an imported reference.";
        blog(LOG_WARNING,"[classic-camera] calibration rejected: %s",c->calibrationStatus.c_str());
        return;
    }
    // Read the same leased camera bytes as this render, before returning them
    // to libobs. Only the one-shot copy is done on the render thread.
    try {
        std::vector<uint8_t> pixels(stride*frame.height);
        for(uint32_t y=0;y<frame.height;++y) {
            const auto row=frame.flip?frame.height-1-y:y;
            std::memcpy(pixels.data()+y*stride,frame.data[0]+size_t(row)*frame.linesize[0],stride);
        }
        c->calibrationJobPath=c->generatedReference;
        const auto screen=c->green?empty_calibration::Screen::Green:empty_calibration::Screen::Blue;
        c->calibrationJob=std::async(std::launch::async,[bytes=std::move(pixels),path=c->calibrationJobPath,screen] {
            int support=0;
            empty_calibration::save(path,empty_calibration::generate(bytes,&support,screen));
            return support;
        });
        c->calibrationStatus="Generating the screen reference in the background.";
        blog(LOG_INFO,"[classic-camera] calibration captured: 1080x1920 BGRX flip=%d",int(frame.flip));
    } catch(const std::exception &e) {
        c->calibrationStatus=e.what();
        blog(LOG_WARNING,"[classic-camera] calibration failed to start: %s",e.what());
    }
}

static void param_float(Camera *c,const char *name,float v) {
    if(auto *p=gs_effect_get_param_by_name(c->effect,name)) gs_effect_set_float(p,v);
}
static void param_bool(Camera *c,const char *name,bool v) {
    if(auto *p=gs_effect_get_param_by_name(c->effect,name)) gs_effect_set_bool(p,v);
}
static bool prepare(Camera *c) {
    if(!c->effect) {
        char *path=obs_module_file("classic-core.effect");
        char *errors=nullptr;
        c->effect=gs_effect_create_from_file(path,&errors);
        if(!c->effect) blog(LOG_ERROR,"[classic-camera] effect: %s",errors?errors:"unknown");
        bfree(errors); bfree(path);
    }
    if(!c->effect) return false;
    if(c->dirty) {
        c->dirty=false;
        gs_texture_destroy(c->reference);c->reference=nullptr;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        gs_texture_destroy(c->fusedReference);c->fusedReference=nullptr;
#endif
        const bool generated=c->refPath.empty();
        const auto reference=generated?c->generatedReference:std::filesystem::u8path(c->refPath);
        if(reference.empty())return false;
        if(!c->rw||!c->rh||c->rw>8192||c->rh>8192||!std::isfinite(c->refGain))return false;
        const uint64_t count=uint64_t(c->rw)*c->rh*4;
        if(count>64'000'000)return false;
        std::ifstream f(reference,std::ios::binary|std::ios::ate);
        if(generated&&!f)return false;
        if(!f || f.tellg()!=std::streamoff(count*sizeof(float))) {
            blog(LOG_WARNING,"[classic-camera] reference must be width*height*RGBA32F bytes");return false;
        }
        f.seekg(0);std::vector<float> pixels(static_cast<size_t>(count));
        if(!f.read(reinterpret_cast<char*>(pixels.data()),std::streamsize(count*sizeof(float)))) return false;
        for(float value:pixels) if(!std::isfinite(value))return false;
        const uint8_t *data=reinterpret_cast<const uint8_t*>(pixels.data());
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        if(c->fusedRequested&&c->green&&c->rw==cyanmirror::fused::W&&c->rh==cyanmirror::fused::H){
            // Live original Professional taps use the saved plate as-is.
            // The 0.9 reference gain is exclusive to the Classic route.
            c->fusedReference=gs_texture_create(c->rw,c->rh,GS_RGBA32F,1,&data,0);
        }
#endif
        for(size_t i=0;i<pixels.size();i+=4)
            for(int k=0;k<3;k++) pixels[i+k]*=c->refGain;
        c->reference=gs_texture_create(c->rw,c->rh,GS_RGBA32F,1,&data,0);
        if(c->reference&&generated)blog(LOG_INFO,"[classic-camera] generated reference loaded: %s",reference.u8string().c_str());
    }
    if(!c->input)c->input=gs_texrender_create(GS_RGBA32F,GS_ZS_NONE);
    if(!c->keyed)c->keyed=gs_texrender_create(GS_RGBA32F,GS_ZS_NONE);
    return c->input&&c->keyed&&c->reference;
}

static void update(void *v,obs_data_t *settings) {
    auto *c=static_cast<Camera*>(v);
    std::lock_guard<std::mutex> lock(c->mutex);
    c->refPath=obs_data_get_string(settings,"reference_f32");
    c->rw=uint32_t(obs_data_get_int(settings,"reference_width"));
    c->rh=uint32_t(obs_data_get_int(settings,"reference_height"));
    c->refGain=float(obs_data_get_double(settings,"reference_gain"));
    c->red=float(obs_data_get_double(settings,"red_weight"));
    c->other=float(obs_data_get_double(settings,"other_weight"));
    c->black=float(obs_data_get_double(settings,"clip_black"));
    c->white=float(obs_data_get_double(settings,"clip_white"));
    const bool green=!obs_data_get_bool(settings,"blue_screen");
    if(c->green!=green||c->generatedReference.empty()) {
        if(c->calibrationPending) {
            c->calibrationPending=false;
            c->calibrationStatus="Screen color changed. Capture a new reference in this mode.";
        }
        c->generatedReference=generated_path(c->self,green);
    }
    c->green=green;
    c->spill=!obs_data_get_bool(settings,"disable_spill");
    c->spillRed=float(obs_data_get_double(settings,"spill_red_weight"));
    c->spillOther=float(obs_data_get_double(settings,"spill_blue_weight"));
    c->neutral=float(obs_data_get_double(settings,"constants"));
    c->saturation=float(obs_data_get_double(settings,"saturation"));
    c->gamma=float(obs_data_get_double(settings,"gamma"));
    c->gain=float(obs_data_get_double(settings,"gain"));
    c->multiply[0]=float(obs_data_get_double(settings,"multiply_red"));
    c->multiply[1]=float(obs_data_get_double(settings,"multiply_green"));
    c->multiply[2]=float(obs_data_get_double(settings,"multiply_blue"));
    c->subtract=obs_data_get_bool(settings,"enable_ss");
    c->protectOpaque=obs_data_get_bool(settings,"spillAlphaCtrlLevel");
    c->edges=obs_data_get_bool(settings,"edge_enabled");
    c->edgeUnpremulti=obs_data_get_bool(settings,"edge_unpremultiply");
    c->edgeRed=float(obs_data_get_double(settings,"edge_red_weight"));
    c->edgeOther=float(obs_data_get_double(settings,"edge_other_weight"));
    c->edgeBlack=float(obs_data_get_double(settings,"edge_clip_black"));
    c->edgeWhite=float(obs_data_get_double(settings,"edge_clip_white"));
    c->denoiseEnabled=obs_data_get_bool(settings,"denoise_enabled");
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    c->fusedRequested=obs_data_get_bool(settings,"professional_fused");
    c->fusedFailed=false;
#endif
    // Keep the last good presentation while waiting for a fresh frame. Settings
    // invalidate processing, not the ownership/lifetime of those render targets.
    c->resetDenoise=true;c->denoiseFailed=false;c->lastFrameTime=UINT64_MAX;
    c->dirty=true;
    c->loggedStatus=false;
    if(c->capture)obs_source_update(c->capture,settings);
}

static void *create(obs_data_t *settings,obs_source_t *source) {
    auto *c=new Camera;c->self=source;
    c->capture=obs_source_create_private("dshow_input","Classic camera capture",settings);
    if(!c->capture) { blog(LOG_ERROR,"[classic-camera] win-dshow dshow_input unavailable");delete c;return nullptr; }
    if(!obs_source_add_active_child(source,c->capture)) {obs_source_release(c->capture);delete c;return nullptr;}
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    proc_handler_add(obs_source_get_proc_handler(source),
        "void cyanmirror_camera_counts(out int consumed, out int fused, out int duplicate, out int stale)",
        [](void *context,calldata_t *args){
            auto *camera=static_cast<Camera*>(context);
            std::lock_guard<std::mutex> lock(camera->mutex);
            calldata_set_int(args,"consumed",camera->consumedFrames);
            calldata_set_int(args,"fused",camera->fusedFrames);
            calldata_set_int(args,"duplicate",camera->duplicateReuses);
            calldata_set_int(args,"stale",camera->staleReuses);
        },c);
#endif
    update(c,settings);return c;
}
static void destroy(void *v) {
    auto *c=static_cast<Camera*>(v);
    blog(LOG_INFO,"[classic-camera] input gate consumed=%llu stale_reuses=%llu duplicate_draw_reuses=%llu repeated_pts=%llu regressed_pts=%llu",c->consumedFrames,c->staleReuses,c->duplicateReuses,c->repeatedInputTimestamps,c->regressedInputTimestamps);
    obs_source_remove_active_child(c->self,c->capture);
    obs_source_release(c->capture);
    if(c->calibrationJob.valid())c->calibrationJob.wait();
    obs_enter_graphics();
    if(c->denoiser)blog(LOG_INFO,"[classic-camera] GPU denoise frames processed=%llu",c->denoiser->frames());
    c->denoiser.reset();
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    blog(LOG_INFO,"[fused-camera] frames processed=%llu",c->fusedFrames);
    c->fused.reset();
    gs_texture_destroy(c->fusedReference);
#endif
    gs_texrender_destroy(c->input);gs_texrender_destroy(c->keyed);
    gs_texture_destroy(c->reference);gs_effect_destroy(c->effect);
    for(auto *rt:c->edge)gs_texrender_destroy(rt);
    gs_effect_destroy(c->edgeEffect);
    obs_leave_graphics();delete c;
}
static uint32_t width(void *v) { return obs_source_get_width(static_cast<Camera*>(v)->capture); }
static uint32_t height(void *v) { return obs_source_get_height(static_cast<Camera*>(v)->capture); }
static void enumerate(void *v,obs_source_enum_proc_t callback,void *param){
    auto*c=static_cast<Camera*>(v);if(c->capture)callback(c->self,c->capture,param);
}

static gs_texture_t *render_edges(Camera *c,gs_texture_t *src,gs_texture_t *key,uint32_t w,uint32_t h) {
    c->lastEdges=false;
    // Only the measured 1080p, integer edgeScale=2, detail=0 branch is implemented.
    if(!c->edges||uint64_t(w)*h>2073600||!(c->edgeWhite>c->edgeBlack))return key;
    if(!c->edgeEffect) {
        char *path=obs_module_file("classic-edge.effect"),*errors=nullptr;
        c->edgeEffect=gs_effect_create_from_file(path,&errors);
        if(!c->edgeEffect)blog(LOG_ERROR,"[classic-camera] edge effect: %s",errors?errors:"unknown");
        bfree(errors);bfree(path);
    }
    auto *e=c->edgeEffect;if(!e)return key;
    struct Pass {const char *technique;int inputs[4];int axis;};
    static constexpr Pass passes[]={
        {"PikAlpha",{-1,-2,-4,-4},0},{"BoxEdge",{0,-4,-4,-4},1},
        {"BoxEdge",{1,-4,-4,-4},1},{"Diff",{2,-4,-4,-4},1},
        {"BoxEdge",{2,-4,-4,-4},2},{"BoxEdge",{4,-4,-4,-4},2},
        {"BoxEdge",{3,-4,-4,-4},2},{"BoxEdge",{6,-4,-4,-4},2},
        {"Diff",{5,-4,-4,-4},2},{"EdgeTensorWhiteBlack",{7,8,-4,-4},0},
        {"ExtractAlpha",{-3,-4,-4,-4},0},{"Erode",{10,-4,-4,-4},1},
        {"ErodeYMixPremulti",{-3,11,10,9},2}
    };
    static constexpr const char *textureNames[]={"image","image2","image3","image4"};
    gs_texture_t *textures[13]{};
    for(int i=0;i<13;i++) {
        if(!c->edge[i])c->edge[i]=gs_texrender_create(i==12?GS_RGBA32F:GS_R32F,GS_ZS_NONE);
        if(!c->edge[i])return key;
        gs_texrender_reset(c->edge[i]);if(!gs_texrender_begin(c->edge[i],w,h))return key;
        const bool srgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(i==12);
        gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
        vec4 clear{};gs_clear(GS_CLEAR_COLOR,&clear,0,0);gs_ortho(0,float(w),0,float(h),-100,100);
        for(int t=0;t<4;t++) {
            const int idx=passes[i].inputs[t];
            gs_texture_t *texture=idx>=0?textures[idx]:idx==-1?src:idx==-2?c->reference:idx==-3?key:nullptr;
            auto *p=gs_effect_get_param_by_name(e,textureNames[t]);
            if(i==12&&t==0)gs_effect_set_texture_srgb(p,texture);else gs_effect_set_texture(p,texture);
        }
        vec2 step;vec2_set(&step,passes[i].axis==1?1.f/w:0,passes[i].axis==2?1.f/h:0);
        gs_effect_set_vec2(gs_effect_get_param_by_name(e,"texelStep"),&step);
        gs_effect_set_float(gs_effect_get_param_by_name(e,"redWeight"),c->edgeRed);
        gs_effect_set_float(gs_effect_get_param_by_name(e,"gbWeight"),c->edgeOther);
        gs_effect_set_float(gs_effect_get_param_by_name(e,"clipMin"),c->edgeBlack);
        gs_effect_set_float(gs_effect_get_param_by_name(e,"clipMax"),c->edgeWhite);
        uint32_t bits=0x41186186;float value;std::memcpy(&value,&bits,sizeof(value));
        gs_effect_set_float(gs_effect_get_param_by_name(e,"val"),value);
        gs_effect_set_bool(gs_effect_get_param_by_name(e,"isGreen"),c->green);
        gs_effect_set_bool(gs_effect_get_param_by_name(e,"doUnpremulti"),c->edgeUnpremulti);
        while(gs_effect_loop(e,passes[i].technique))gs_draw_sprite(key,0,w,h);
        gs_blend_state_pop();gs_enable_framebuffer_srgb(srgb);gs_texrender_end(c->edge[i]);
        textures[i]=gs_texrender_get_texture(c->edge[i]);
        if(!textures[i])return key;
    }
    c->lastEdges=true;return textures[12];
}

static void present(gs_texture_t *result,uint32_t w,uint32_t h) {
    auto *base=obs_get_base_effect(OBS_EFFECT_DEFAULT);
    const bool oldLinear=gs_set_linear_srgb(true);
    const bool finalSrgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(true);
    gs_effect_set_float(gs_effect_get_param_by_name(base,"multiplier"),1.f);
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(base,"image"),result);
    while(gs_effect_loop(base,"DrawMultiply"))gs_draw_sprite(result,0,w,h);
    gs_enable_framebuffer_srgb(finalSrgb);gs_set_linear_srgb(oldLinear);
}

struct CapturedFrameLease {
    obs_source_t *source;
    obs_source_frame *frame;
    ~CapturedFrameLease(){obs_source_release_frame(source,frame);}
};

static void upload_consumed_frame(obs_source_t *source,const obs_source_frame *frame) {
    // get_frame transfers the eligible async frame out of OBS's render queue.
    // Upload that SAME lease before rendering the private dshow source; merely
    // peeking then releasing it would steal/drop the image the child must draw.
    // The frame2 API preserves RGB partial range, unlike set_video_frame().
    obs_source_frame2 data{};
    for(size_t k=0;k<MAX_AV_PLANES;k++){
        data.data[k]=frame->data[k];data.linesize[k]=frame->linesize[k];
    }
    data.width=frame->width;data.height=frame->height;data.timestamp=frame->timestamp;
    data.format=frame->format;data.range=frame->full_range?VIDEO_RANGE_FULL:VIDEO_RANGE_PARTIAL;
    std::memcpy(data.color_matrix,frame->color_matrix,sizeof(data.color_matrix));
    std::memcpy(data.color_range_min,frame->color_range_min,sizeof(data.color_range_min));
    std::memcpy(data.color_range_max,frame->color_range_max,sizeof(data.color_range_max));
    data.flip=frame->flip;data.flags=frame->flags;data.trc=frame->trc;
    obs_source_set_video_frame2(source,&data);
}

#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
static bool matches_fused_profile(const Camera *c,const obs_source_frame &frame){
    using cyanmirror::fused::W;using cyanmirror::fused::H;
    // Do not accept edits to classic-only controls as if they were verified
    // Professional settings. Unsupported configurations take the classic route.
    return c->green&&c->fusedReference&&frame.width==W&&frame.height==H&&frame.format==VIDEO_FORMAT_BGRX&&
        frame.trc!=VIDEO_TRC_PQ&&frame.trc!=VIDEO_TRC_HLG&&
        c->denoiseEnabled&&c->denoiseSuccess&&c->refGain==.9f&&c->subtract&&c->spill&&!c->protectOpaque&&
        c->red==.7f&&c->other==.7f&&c->black==.05f&&c->white==.95f&&
        c->spillRed==.65f&&c->spillOther==.5f&&c->neutral==.3f&&c->saturation==2.f&&c->gamma==3.f&&c->gain==2.f&&
        c->multiply[0]==1.f&&c->multiply[1]==1.f&&c->multiply[2]==1.f&&
        c->edges&&!c->edgeUnpremulti&&c->edgeRed==.75f&&c->edgeOther==.75f&&c->edgeBlack==.4f&&c->edgeWhite==.65f;
}
#endif

static void render(void *v,gs_effect_t *) {
    auto *c=static_cast<Camera*>(v);std::lock_guard<std::mutex> lock(c->mutex);
    poll_calibration(c);
    const uint64_t frameTime=obs_get_video_frame_time();
    // A preview and the main composition may render the same source twice.
    // Reuse all textures so temporal state advances once per OBS video frame.
    if(c->lastFrameTime==frameTime&&c->cachedResult&&!c->dirty){
        ++c->duplicateReuses;present(c->cachedResult,c->cachedWidth,c->cachedHeight);return;
    }
    CapturedFrameLease input{c->capture,obs_source_get_frame(c->capture)};
    if(!input.frame){
        ++c->staleReuses;c->lastFrameTime=frameTime;
        if(c->cachedResult)present(c->cachedResult,c->cachedWidth,c->cachedHeight);
        return;
    }
    // Eligibility/consumption, NOT PTS equality or pixel equality, is the gate.
    // Equal/regressed timestamps are diagnostic only; OBS decides queue timing.
    ++c->consumedFrames;
    if(c->consumedFrames>1){
        c->repeatedInputTimestamps+=input.frame->timestamp==c->lastInputTimestamp;
        c->regressedInputTimestamps+=input.frame->timestamp<c->lastInputTimestamp;
    }
    c->lastInputTimestamp=input.frame->timestamp;
    const uint32_t w=input.frame->width,h=input.frame->height;
    if(!w||!h)return;
    capture_for_calibration(c,*input.frame);
    upload_consumed_frame(c->capture,input.frame);
    bool finite=true;
    for(float x:{c->red,c->other,c->black,c->white,c->spillRed,c->spillOther,c->neutral,c->saturation,c->gamma,c->gain,c->multiply[0],c->multiply[1],c->multiply[2]})finite&=std::isfinite(x);
    if(!finite||c->gamma<=0||!prepare(c)||w!=c->rw||h!=c->rh||!(c->white>c->black)) {
        if(!c->loggedStatus){blog(LOG_WARNING,"[classic-camera] bypass capture=%ux%u reference=%ux%u reference_loaded=%d core_effect=%d invalid_parameters=%d denoise=bypass",w,h,c->rw,c->rh,c->reference!=nullptr,c->effect!=nullptr,!finite||c->gamma<=0||!(c->white>c->black));c->loggedStatus=true;}
        obs_source_video_render(c->capture);return;
    }
    gs_texrender_reset(c->input);
    if(!gs_texrender_begin(c->input,w,h))return;
    const bool wasSrgb=gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
    vec4 clear{};gs_clear(GS_CLEAR_COLOR,&clear,0,0);
    gs_ortho(0,float(w),0,float(h),-100,100);
    obs_source_video_render(c->capture);
    gs_blend_state_pop();gs_enable_framebuffer_srgb(wasSrgb);gs_texrender_end(c->input);
    gs_texture_t *image=gs_texrender_get_texture(c->input);
    if(!image)return;
    gs_texture_t *denoised=image;c->denoiseSuccess=false;
    if(c->resetDenoise){c->denoiser.reset();c->resetDenoise=false;}
    if(c->denoiseEnabled&&!c->denoiseFailed){
        try{
            if(c->denoiser&&(c->denoiser->width()!=w||c->denoiser->height()!=h))c->denoiser.reset();
            if(!c->denoiser){
                char *path=obs_module_file("denoise.hlsl");
                if(!path)throw std::runtime_error("Denoise data path unavailable");
                auto directory=std::filesystem::u8path(path).parent_path();bfree(path);
                c->denoiser=std::make_unique<ObsClassicDenoiseBridge>(w,h,directory);
            }
            denoised=c->denoiser->process(image);c->denoiseSuccess=true;
        }catch(const std::exception& e){
            blog(LOG_ERROR,"[classic-camera] GPU denoise failed; explicitly bypassed this frame: %s",e.what());
            c->denoiser.reset();c->denoiseFailed=true;
        }
    }
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    if(c->fusedRequested&&!c->fusedFailed&&matches_fused_profile(c,*input.frame)){
        try{
            if(!c->fused){
                char *path=obs_module_file("fused/obs909_edge_box_18016d567.effect.readable");
                if(!path)throw std::runtime_error("Fused effect path unavailable");
                std::unique_ptr<char,decltype(&bfree)> owned(path,bfree);
                c->fused=std::make_unique<cyanmirror::fused::Pipeline>(
                    std::filesystem::u8path(owned.get()).parent_path());
            }
            auto *result=c->fused->run(image,denoised,c->fusedReference);
            ++c->fusedFrames;
            if(!c->loggedStatus){
                blog(LOG_INFO,"[fused-camera] active capture=%ux%u denoise=gpu-2-2-6 profile=professional-green no_cpu_readback=1",
                     w,h);
                c->loggedStatus=true;
            }
            c->cachedResult=result;c->lastFrameTime=frameTime;c->cachedWidth=w;c->cachedHeight=h;
            present(result,w,h);
            return;
        }catch(const std::exception &e){
            c->fusedFailed=true;
            blog(LOG_ERROR,"[fused-camera] render error; using Classic until settings are reapplied: %s",e.what());
        }
    }else if(c->fusedRequested&&!c->loggedStatus){
        blog(LOG_WARNING,"[fused-camera] requested preset unavailable; using Classic (requires default Green 1080x1920 SDR BGRX and GPU denoise)");
    }
#endif
    gs_texrender_reset(c->keyed);
    if(!gs_texrender_begin(c->keyed,w,h))return;
    const bool oldSrgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(false);
    gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
    gs_clear(GS_CLEAR_COLOR,&clear,0,0);gs_ortho(0,float(w),0,float(h),-100,100);
    param_float(c,"redWeight",c->red);param_float(c,"blueGreenWeight",c->other);
    param_float(c,"clipMin",c->black);param_float(c,"clipMax",c->white);
    param_bool(c,"spillEnable",c->spill);param_bool(c,"screenIsGreen",c->green);
    param_bool(c,"enable_ss",c->subtract);param_bool(c,"spillAlphaCtrlLevel",c->protectOpaque);
    param_float(c,"spill_red_weight",c->spillRed);param_float(c,"spill_blue_weight",c->spillOther);
    param_float(c,"constants",c->neutral);param_float(c,"saturation",c->saturation);
    param_float(c,"gamma",c->gamma);param_float(c,"gain",c->gain);
    vec2 texel;vec2_set(&texel,1.f/w,1.f/h);
    gs_effect_set_vec2(gs_effect_get_param_by_name(c->effect,"texelSize"),&texel);
    vec3 multiply;vec3_set(&multiply,c->multiply[0],c->multiply[1],c->multiply[2]);
    gs_effect_set_vec3(gs_effect_get_param_by_name(c->effect,"multiply"),&multiply);
    gs_effect_set_texture(gs_effect_get_param_by_name(c->effect,"image"),image);
    gs_effect_set_texture(gs_effect_get_param_by_name(c->effect,"denoised_tex"),denoised);
    gs_effect_set_texture(gs_effect_get_param_by_name(c->effect,"refImage"),c->reference);
    while(gs_effect_loop(c->effect,"Draw"))gs_draw_sprite(image,0,w,h);
    gs_blend_state_pop();gs_enable_framebuffer_srgb(oldSrgb);gs_texrender_end(c->keyed);
    auto *result=render_edges(c,image,gs_texrender_get_texture(c->keyed),w,h);
    if(!c->loggedStatus){blog(LOG_INFO,"[classic-camera] render ready capture=%ux%u reference=%ux%u reference_loaded=1 core_effect=ready core_passes=1 edge_requested=%d edge_passes=%u denoise=%s no_cpu_readback=1 temporal_once_per_obs_frame=1 ref_gain=%.9g",w,h,c->rw,c->rh,c->edges,c->lastEdges?13:0,c->denoiseSuccess?"gpu-2-2-6":c->denoiseEnabled?"failed-bypass":"disabled-bypass",c->refGain);c->loggedStatus=true;}
    c->cachedResult=result;c->lastFrameTime=frameTime;c->cachedWidth=w;c->cachedHeight=h;
    present(result,w,h);
}

static void defaults(obs_data_t *s) {
    obs_data_set_default_string(s,"video_device_id","DY VCAM:");
#ifdef CYANMIRROR_FUSED_PREVIEW_PACKAGE
    obs_data_set_default_int(s,"res_type",1);obs_data_set_default_int(s,"video_format",0);
    obs_data_set_default_string(s,"resolution","1080x1920");obs_data_set_default_string(s,"last_resolution","1080x1920");
    obs_data_set_default_int(s,"frame_interval",166666);obs_data_set_default_bool(s,"active",true);
#else
    obs_data_set_default_int(s,"res_type",0);obs_data_set_default_int(s,"video_format",0);
    obs_data_set_default_int(s,"frame_interval",333333);obs_data_set_default_bool(s,"active",true);
#endif
    obs_data_set_default_string(s,"color_space","709");obs_data_set_default_string(s,"color_range","partial");
    obs_data_set_default_int(s,"reference_width",1080);obs_data_set_default_int(s,"reference_height",1920);
    obs_data_set_default_double(s,"reference_gain",.9);obs_data_set_default_double(s,"red_weight",.7);
    obs_data_set_default_double(s,"other_weight",.7);obs_data_set_default_double(s,"clip_black",.05);
    obs_data_set_default_double(s,"clip_white",.95);
    // Exact observed runtime parameters, not a guess from UI label values.
    obs_data_set_default_double(s,"spill_red_weight",.65);obs_data_set_default_double(s,"spill_blue_weight",.5);
    obs_data_set_default_double(s,"constants",.3);obs_data_set_default_double(s,"saturation",2);
    obs_data_set_default_double(s,"gamma",3);obs_data_set_default_double(s,"gain",2);
    obs_data_set_default_double(s,"multiply_red",1);obs_data_set_default_double(s,"multiply_green",1);
    obs_data_set_default_double(s,"multiply_blue",1);
    obs_data_set_default_bool(s,"enable_ss",true);obs_data_set_default_bool(s,"spillAlphaCtrlLevel",false);
    obs_data_set_default_bool(s,"edge_enabled",true);obs_data_set_default_bool(s,"edge_unpremultiply",false);
    obs_data_set_default_double(s,"edge_red_weight",.75);obs_data_set_default_double(s,"edge_other_weight",.75);
    obs_data_set_default_double(s,"edge_clip_black",.4);obs_data_set_default_double(s,"edge_clip_white",.65);
    obs_data_set_default_bool(s,"denoise_enabled",true);
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
#ifdef CYANMIRROR_FUSED_PREVIEW_PACKAGE
    obs_data_set_default_bool(s,"professional_fused",true);
#else
    obs_data_set_default_bool(s,"professional_fused",false);
#endif
#endif
}
static obs_properties_t *properties(void *v) {
    auto*c=static_cast<Camera*>(v);
    auto*p=c&&c->capture?obs_source_properties(c->capture):nullptr;
    if(!p)p=obs_properties_create();
    obs_properties_add_text(p,"bootstrap_status","Classic GPU denoise + core + edges. Green/blue calibration: 1080x1920 SDR BGRX.",OBS_TEXT_INFO);
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    obs_properties_add_bool(p,"professional_fused","Professional / Fused (experimental; default green 1080x1920 SDR only)");
#endif
    if(c) {
        std::lock_guard<std::mutex> lock(c->mutex);
        obs_properties_add_text(p,"calibration_status",c->calibrationStatus.c_str(),OBS_TEXT_INFO);
    }
    obs_properties_add_button(p,"capture_empty_reference","Capture and save screen reference",request_calibration);
    obs_properties_add_bool(p,"denoise_enabled","GPU temporal denoise, observed parameters 2/2/6");
    obs_properties_add_path(p,"reference_f32","Optional imported reference (overrides saved calibration)",OBS_PATH_FILE,"Raw reference (*.data *.raw *.rgba32f);;All files (*.*)",nullptr);
    obs_properties_add_int(p,"reference_width","Reference width",1,8192,1);
    obs_properties_add_int(p,"reference_height","Reference height",1,8192,1);
    obs_properties_add_float(p,"reference_gain","Reference RGB gain",0,2,.01);
    obs_properties_add_float(p,"red_weight","Red weight",0,1,.01);
    obs_properties_add_float(p,"other_weight","Blue/green weight",0,1,.01);
    obs_properties_add_float(p,"clip_black","Clip black",0,1,.01);
    obs_properties_add_float(p,"clip_white","Clip white",0,1,.01);
    obs_properties_add_bool(p,"blue_screen","Blue screen");obs_properties_add_bool(p,"disable_spill","Disable spill");
    obs_properties_add_float(p,"spill_red_weight","Spill red weight",0,1,.01);
    obs_properties_add_float(p,"spill_blue_weight","Spill other weight",0,1,.01);
    obs_properties_add_float(p,"constants","Spill neutral constants",0,2,.01);
    obs_properties_add_float(p,"saturation","Spill saturation",0,4,.01);
    obs_properties_add_float(p,"gamma","Spill gamma",.01,8,.01);
    obs_properties_add_float(p,"gain","Spill gain",0,8,.01);
    obs_properties_add_float(p,"multiply_red","Multiply red",0,4,.01);
    obs_properties_add_float(p,"multiply_green","Multiply green",0,4,.01);
    obs_properties_add_float(p,"multiply_blue","Multiply blue",0,4,.01);
    obs_properties_add_bool(p,"enable_ss","Subtract reference RGB");
    obs_properties_add_bool(p,"spillAlphaCtrlLevel","Protect fully opaque RGB from spill");
    obs_properties_add_bool(p,"edge_enabled","Recovered 1080p edgeScale=2 path");
    obs_properties_add_bool(p,"edge_unpremultiply","Edge: unpremultiply before alpha multiplication");
    obs_properties_add_float(p,"edge_red_weight","Edge red weight",0,1,.01);
    obs_properties_add_float(p,"edge_other_weight","Edge other weight",0,1,.01);
    obs_properties_add_float(p,"edge_clip_black","Edge clip black",0,1,.01);
    obs_properties_add_float(p,"edge_clip_white","Edge clip white",0,1,.01);
    return p;
}
MODULE_EXPORT bool obs_module_load(void) {
#ifdef CYANMIRROR_FUSED_PREVIEW_PACKAGE
    obs_source_info i{};i.id="cyanmirror_fused_camera_preview";i.type=OBS_SOURCE_TYPE_INPUT;
    i.get_name=[](void*){return "CyanMirror 专业摄像头（Fused 预览）";};
#else
    obs_source_info i{};i.id="cyanmirror_classic_camera_core";i.type=OBS_SOURCE_TYPE_INPUT;
    i.get_name=[](void*){return "CyanMirror Classic Camera (core bootstrap)";};
#endif
    i.output_flags=OBS_SOURCE_VIDEO|OBS_SOURCE_CUSTOM_DRAW|OBS_SOURCE_SRGB;
    i.create=create;i.destroy=destroy;i.update=update;i.get_defaults=defaults;i.get_properties=properties;
    i.get_width=width;i.get_height=height;i.video_render=render;
    i.enum_active_sources=enumerate;
    obs_register_source(&i);return true;
}
