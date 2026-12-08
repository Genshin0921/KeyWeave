#define NOMINMAX
#include <obs-module.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>
#include <graphics/vec4.h>
#include <filesystem>
#include <algorithm>
#include "reference_image.h"
#include <fstream>
#include <string>
#include <vector>
#include <mutex>
#include <cmath>
#include <cstring>
#include "../denoise/obs_bridge/obs_denoise_bridge.h"
#include <memory>
#include <utility>
#include <future>
#include <chrono>
#include "empty_calibration.h"
#include "key_schema.hpp"
#include "../version.h"
#ifdef KEYWEAVE_OBS_DOCK
#include "keyweave_dock.h"
#endif
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
#include "fused_gpu.hpp"
#include <callback/proc.h>
#endif

OBS_DECLARE_MODULE()
#ifdef CYANMIRROR_FUSED_PREVIEW_PACKAGE
MODULE_EXPORT const char *obs_module_description(void) { return "KeyWeave Professional camera preview (separate source, green 1080x1920 SDR)"; }
#else
MODULE_EXPORT const char *obs_module_description(void) { return "织影摄像头 " KEYWEAVE_VERSION; }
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
    bool keyEnabled=true, protectRegion=false;
    // Top and bottom are anchored to the left/right edges; left and
    // right to the top/bottom edges. Preserve 1.2 rectangles on upgrade.
    float lines[8]={.63f,.63f,.80f,.80f,.06f,.06f,.53f,.53f};
    float feather=.002f,fineDetail=.85f,solidColor=1.f;
    bool previewRequested=false,previewFullSize=false;
    uint32_t liveW=0,liveH=0,previewW=0,previewH=0;
    std::vector<uint8_t> preview;
    std::string referenceStatus;
    uint32_t rw=1080,rh=1920,requestedW=1080,requestedH=1920;
    std::string refPath, captureSettingsJson;
    float red=1.f,other=1.f,black=.05f,white=.95f,refGain=.9f;
    float spillRed=.65f,spillOther=.5f,neutral=.3f,saturation=2,gamma=3,gain=2;
    float multiply[3]={1,1,1};
    bool subtract=true,protectOpaque=false;
    bool edges=true,edgeUnpremulti=false;
    bool loggedStatus=false,lastEdges=false;
    float edgeRed=.75f,edgeOther=.75f,edgeBlack=.4f,edgeWhite=.65f;
    bool denoiseEnabled=true,resetDenoise=true,denoiseSuccess=false,denoiseFailed=false;
    std::unique_ptr<ObsClassicDenoiseBridge> denoiser;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    bool fusedRequested=false,fusedFailed=false,fusedActive=false;
    uint64_t fusedFrames=0;
    cyanmirror::fused::Options fusedOptions;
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
    std::string calibrationStatus="让绿幕或蓝幕尽量充满画面，再生成参考图。";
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
    if(!c->refPath.empty())c->calibrationStatus="请先清除已导入的参考图，再从摄像头生成参考图。";
    else if(c->generatedReference.empty())c->calibrationStatus="当前摄像头来源没有可用的校准保存位置。";
    else if(c->liveW!=empty_calibration::width||c->liveH!=empty_calibration::height)
        c->calibrationStatus="校准需要 1080×1920 的摄像头画面。";
    else {
        c->calibrationPending=true;
        c->calibrationDeadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);
        c->calibrationStatus="正在等待摄像头的新画面。";
    }
    blog(LOG_INFO,"[classic-camera] calibration: %s",c->calibrationStatus.c_str());
    return true;
}

static void poll_calibration(Camera *c) {
    if(c->calibrationPending&&std::chrono::steady_clock::now()>=c->calibrationDeadline) {
        c->calibrationPending=false;
        c->calibrationStatus="未收到新的摄像头画面。请确认来源可见且正在采集。";
        blog(LOG_WARNING,"[classic-camera] calibration: %s",c->calibrationStatus.c_str());
    }
    if(!c->calibrationJob.valid()||c->calibrationJob.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
    try {
        const int support=c->calibrationJob.get();
        c->calibrationStatus=support?"参考图已保存。填补范围："+std::to_string(support)+".":"参考图已保存。";
        if(c->refPath.empty()&&c->calibrationJobPath==c->generatedReference) {
            c->dirty=true;c->resetDenoise=true;c->loggedStatus=false;
        }
        blog(LOG_INFO,"[classic-camera] calibration saved: %s (fill support=%d)",c->calibrationJobPath.u8string().c_str(),support);
    } catch(const std::exception &e) {
        c->calibrationStatus="未能生成参考图，原参考图保持不变。请检查画面或 OBS 日志。";
        blog(LOG_WARNING,"[classic-camera] calibration rejected: %s",e.what());
    }
}

static void capture_for_calibration(Camera *c,const obs_source_frame &frame) {
    if(!c->calibrationPending)return;
    c->calibrationPending=false;
    constexpr size_t stride=empty_calibration::width*4;
    if(!c->refPath.empty()||frame.width!=empty_calibration::width||frame.height!=empty_calibration::height||
       frame.format!=VIDEO_FORMAT_BGRX||frame.linesize[0]<stride||!frame.data[0]) {
        c->calibrationStatus="校准需要新的 1080×1920 SDR BGRX 画面，且不能同时使用已导入的参考图。";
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
        c->calibrationStatus="正在生成幕布参考图。";
        blog(LOG_INFO,"[classic-camera] calibration captured: 1080x1920 BGRX flip=%d",int(frame.flip));
    } catch(const std::exception &e) {
        c->calibrationStatus="未能生成参考图，原参考图保持不变。请检查画面或 OBS 日志。";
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
        bool generated=c->refPath.empty();
        auto reference=generated?c->generatedReference:std::filesystem::u8path(c->refPath);
        if(!std::isfinite(c->refGain))return false;
        std::vector<float> pixels;
        c->referenceStatus.clear();
        const auto readPlate=[&]{
            if(reference.empty()||(generated&&!std::filesystem::exists(reference)))return false;
            const auto w=generated?empty_calibration::width:keyweave_reference::image(reference)?c->liveW:c->requestedW;
            const auto h=generated?empty_calibration::height:keyweave_reference::image(reference)?c->liveH:c->requestedH;
            // Check against the actual frame; never stretch/crop the empty plate.
            if(w!=c->liveW||h!=c->liveH)throw std::runtime_error("参考图分辨率与摄像头画面不一致。");
            pixels=keyweave_reference::read(reference,w,h).pixels;
            c->rw=w;c->rh=h;
            return true;
        };
        try {if(!readPlate())return false;}
        catch(const std::exception &e) {
            c->referenceStatus=e.what();
            blog(LOG_WARNING,"[classic-camera] reference: %s",e.what());
            if(generated)return false;
            generated=true;reference=c->generatedReference;
            try {if(!readPlate())return false;}
            catch(const std::exception &) {return false;}
            c->referenceStatus+=" 已改用最近保存的校准参考图。";
        }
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

static void key_defaults(obs_data_t *s);
static obs_properties_t *key_schema();

#ifdef KEYWEAVE_OBS_DOCK
// Serialize UI edits and the libobs deferred update with respect to the stored object.
static std::mutex tuningMutex;
static obs_data_t *stored_tuning(obs_source_t *source) {
    OBSDataAutoRelease storage=obs_source_get_private_settings(source);
    return obs_data_get_obj(storage,"keyweave_camera");
}

static void initialize_tuning(obs_source_t *source,obs_data_t *legacySettings) {
    std::lock_guard<std::mutex> guard(tuningMutex);
    OBSDataAutoRelease storage=obs_source_get_private_settings(source);
    OBSDataAutoRelease existing=obs_data_get_obj(storage,"keyweave_camera");
    if(existing) {key_defaults(existing);return;}
    OBSDataAutoRelease key=obs_data_create();
    obs_data_apply(key,legacySettings);
    OBSDataAutoRelease legacy=obs_data_create();
    obs_data_apply(legacy,key);
    auto *schema=key_schema();
    for(obs_data_item_t *item=obs_data_first(legacy);item;obs_data_item_next(&item)) {
        const char *name=obs_data_item_get_name(item);
        if(!obs_properties_get(schema,name))obs_data_erase(key,name);
    }
    obs_properties_destroy(schema);
    key_defaults(key);
    obs_data_set_obj(storage,"keyweave_camera",key);
}

obs_data_t *keyweave_camera_settings(obs_source_t *source) {
    std::lock_guard<std::mutex> guard(tuningMutex);
    OBSDataAutoRelease stored=stored_tuning(source);
    if(!stored)return nullptr;
    auto *snapshot=obs_data_create();
    obs_data_apply(snapshot,stored);
    key_defaults(snapshot);
    return snapshot;
}

void keyweave_camera_apply(obs_source_t *source,obs_data_t *patch) {
    {
        std::lock_guard<std::mutex> guard(tuningMutex);
        OBSDataAutoRelease storage=obs_source_get_private_settings(source);
        OBSDataAutoRelease key=obs_data_get_obj(storage,"keyweave_camera");
        if(!key)return;
        // Scene duplication can share a nested object until the first edit.
        OBSDataAutoRelease next=obs_data_create();
        obs_data_apply(next,key);
        obs_data_apply(next,patch);
        obs_data_set_obj(storage,"keyweave_camera",next);
    }
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    if(obs_data_has_user_value(patch,cyanmirror::advanced_key::Setting)){
        auto *item=obs_data_first(patch);
        const bool advancedOnly=item&&!obs_data_item_next(&item);
        if(item)obs_data_item_release(&item);
        if(advancedOnly)if(auto *c=static_cast<Camera*>(obs_obj_get_data(source))){
            std::lock_guard<std::mutex> lock(c->mutex);
            c->fusedOptions.advanced=obs_data_get_string(patch,cyanmirror::advanced_key::Setting);
            return;
        }
    }
#endif
    obs_source_update(source,nullptr);
}

std::string keyweave_camera_status(obs_source_t *source) {
    auto *c=static_cast<Camera*>(obs_obj_get_data(source));
    if(!c)return "摄像头尚未初始化。";
    std::lock_guard<std::mutex> lock(c->mutex);
    auto status=c->referenceStatus.empty()?c->calibrationStatus:c->referenceStatus;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    if(c->fusedRequested){
        status+=c->fusedActive?"\n专业抠像：已启用（固定绿幕预设）。":c->fusedFailed
            ?"\n专业抠像：处理失败，当前为经典抠像。"
            :"\n专业抠像：未运行。需 1080×1920 SDR BGRX、参考图和 GPU 降噪；不能同时使用经典保护区。";
    }
#endif
    return status;
}

void keyweave_camera_reset(obs_source_t *source) {
    auto *c=static_cast<Camera*>(obs_obj_get_data(source));
    if(!c)return;
    {
        std::lock_guard<std::mutex> guard(tuningMutex);
        OBSDataAutoRelease storage=obs_source_get_private_settings(source);
        OBSDataAutoRelease next=obs_data_create();
        key_defaults(next);
        obs_data_set_obj(storage,"keyweave_camera",next);
    }
    {
        std::lock_guard<std::mutex> lock(c->mutex);
        c->calibrationPending=false;
        c->calibrationStatus="抠像参数已恢复默认；已保存的幕布参考图未删除。";
    }
    obs_source_update(source,nullptr);
}
void keyweave_camera_request_preview(obs_source_t *source,bool fullSize) {
    if(auto *c=static_cast<Camera*>(obs_obj_get_data(source))) {
        std::lock_guard<std::mutex> lock(c->mutex);
        c->preview.clear();
        c->previewRequested=true;c->previewFullSize=fullSize;
    }
}
std::vector<uint8_t> keyweave_camera_take_preview(obs_source_t *source,uint32_t &w,uint32_t &h) {
    auto *c=static_cast<Camera*>(obs_obj_get_data(source));
    if(!c)return {};
    std::lock_guard<std::mutex> lock(c->mutex);
    w=c->previewW;h=c->previewH;
    return std::exchange(c->preview,{});
}
void keyweave_camera_cancel_preview(obs_source_t *source) {
    if(auto *c=static_cast<Camera*>(obs_obj_get_data(source))) {
        std::lock_guard<std::mutex> lock(c->mutex);
        c->previewRequested=false;c->preview.clear();
    }
}
std::string keyweave_camera_submit_calibration(obs_source_t *source,std::vector<uint8_t> frame,
    empty_calibration::Mode mode,uint32_t x,uint32_t y,std::vector<uint8_t> excluded) {
    auto *c=static_cast<Camera*>(obs_obj_get_data(source));
    if(!c||obs_source_removed(source))return "这个摄像头来源已移除。";
    std::lock_guard<std::mutex> lock(c->mutex);
    if(c->calibrationPending||c->calibrationJob.valid())return "已有标定正在进行。";
    if(!c->refPath.empty())return "当前优先使用导入参考图，请在抠像设置中清除它再标定。";
    if(c->generatedReference.empty())return "无法确定当前来源的保存位置。";
    if(frame.size()!=size_t(empty_calibration::width)*empty_calibration::height*4)
        return "标定需要 1080×1920 SDR BGRX 摄像头画面。";
    try {
        c->calibrationJobPath=c->generatedReference;
        const auto screen=c->green?empty_calibration::Screen::Green:empty_calibration::Screen::Blue;
        c->calibrationJob=std::async(std::launch::async,[frame=std::move(frame),excluded=std::move(excluded),path=c->calibrationJobPath,mode,screen,x,y] () mutable {
            int support=0;
            empty_calibration::save(path,empty_calibration::from_preview(frame,mode,screen,x,y,&support,excluded));
            return support;
        });
        c->calibrationStatus="正在生成幕布参考图。";
    } catch(const std::exception &e) {
        blog(LOG_WARNING,"[classic-camera] could not start calibration: %s",e.what());
        return "标定无法启动，原参考图未修改。";
    }
    return {};
}
std::string keyweave_camera_commit_plate(obs_source_t *source,const std::vector<float>& plate) {
    auto *c=static_cast<Camera*>(obs_obj_get_data(source));
    if(!c||obs_source_removed(source))return "摄像头来源已移除。";
    std::lock_guard<std::mutex> lock(c->mutex);
    if(!c->refPath.empty()||c->generatedReference.empty())return "请先清除导入的参考图。";
    if(c->calibrationPending||c->calibrationJob.valid())return "已有标定正在进行。";
    try{
        empty_calibration::save(c->generatedReference,plate);
        c->dirty=true;c->resetDenoise=true;c->loggedStatus=false;
        c->calibrationStatus="已应用手动确认的参考图。";
        return {};
    }catch(const std::exception &e){
        blog(LOG_WARNING,"[classic-camera] could not publish candidate: %s",e.what());
        return "未能保存参考图，旧参考图未被替换。";
    }
}
std::string keyweave_camera_calibration_status(obs_source_t *source) {
    auto *c=static_cast<Camera*>(obs_obj_get_data(source));
    if(!c)return "摄像头来源已移除。";
    std::lock_guard<std::mutex> lock(c->mutex);
    poll_calibration(c);
    return c->calibrationStatus;
}
void keyweave_camera_calibrate(obs_source_t *source) {
    request_calibration(nullptr,nullptr,obs_obj_get_data(source));
}
#endif

static void update(void *v,obs_data_t *settings) {
    auto *c=static_cast<Camera*>(v);
    std::lock_guard<std::mutex> lock(c->mutex);
#ifdef KEYWEAVE_OBS_DOCK
    OBSDataAutoRelease key=keyweave_camera_settings(c->self);
    obs_data_t *tuning=key ? key.Get() : settings;
#else
    obs_data_t *tuning=settings;
#endif
    c->refPath=obs_data_get_string(tuning,"reference_f32");
    c->requestedW=uint32_t(obs_data_get_int(tuning,"reference_width"));
    c->requestedH=uint32_t(obs_data_get_int(tuning,"reference_height"));
    const bool enabled=obs_data_get_bool(tuning,"key_enabled");
    if(c->keyEnabled!=enabled)c->cachedResult=nullptr;
    c->keyEnabled=enabled;
    c->protectRegion=obs_data_get_bool(tuning,"protect_region");
    const char *lineKeys[]={"protect_tl","protect_tr","protect_bl","protect_br",
                            "protect_lt","protect_lb","protect_rt","protect_rb"};
    const char *oldKeys[]={"protect_top","protect_top","protect_bottom","protect_bottom",
                           "protect_left","protect_left","protect_right","protect_right"};
    for(int i=0;i<8;++i){
        const char *key=obs_data_has_user_value(tuning,lineKeys[i])?lineKeys[i]:oldKeys[i];
        const double value=obs_data_get_double(tuning,key);
        c->lines[i]=std::isfinite(value)?float(std::clamp(value*.01,0.0,1.0)):0.f;
    }
    c->feather=float(obs_data_get_double(tuning,"protect_feather")*.01);
    const auto detail=obs_data_get_double(tuning,"edge_fine_detail");
    c->fineDetail=std::isfinite(detail)?float(std::clamp(detail,0.,1.)):0.f;
    const auto solid=obs_data_get_double(tuning,"solid_color_strength");
    c->solidColor=std::isfinite(solid)?float(std::clamp(solid,0.,1.)):0.f;
    c->referenceStatus.clear();
    c->refGain=float(obs_data_get_double(tuning,"reference_gain"));
    c->red=float(obs_data_get_double(tuning,"red_weight"));
    c->other=float(obs_data_get_double(tuning,"other_weight"));
    c->black=float(obs_data_get_double(tuning,"clip_black"));
    c->white=float(obs_data_get_double(tuning,"clip_white"));
    const bool green=!obs_data_get_bool(tuning,"blue_screen");
    if(c->green!=green||c->generatedReference.empty()) {
        if(c->calibrationPending) {
            c->calibrationPending=false;
            c->calibrationStatus="幕布颜色已更改，请为当前颜色重新生成参考图。";
        }
        c->generatedReference=generated_path(c->self,green);
    }
    c->green=green;
    c->spill=!obs_data_get_bool(tuning,"disable_spill");
    c->spillRed=float(obs_data_get_double(tuning,"spill_red_weight"));
    c->spillOther=float(obs_data_get_double(tuning,"spill_blue_weight"));
    c->neutral=float(obs_data_get_double(tuning,"constants"));
    c->saturation=float(obs_data_get_double(tuning,"saturation"));
    c->gamma=float(obs_data_get_double(tuning,"gamma"));
    c->gain=float(obs_data_get_double(tuning,"gain"));
    c->multiply[0]=float(obs_data_get_double(tuning,"multiply_red"));
    c->multiply[1]=float(obs_data_get_double(tuning,"multiply_green"));
    c->multiply[2]=float(obs_data_get_double(tuning,"multiply_blue"));
    c->subtract=obs_data_get_bool(tuning,"enable_ss");
    c->protectOpaque=obs_data_get_bool(tuning,"spillAlphaCtrlLevel");
    c->edges=obs_data_get_bool(tuning,"edge_enabled");
    c->edgeUnpremulti=obs_data_get_bool(tuning,"edge_unpremultiply");
    c->edgeRed=float(obs_data_get_double(tuning,"edge_red_weight"));
    c->edgeOther=float(obs_data_get_double(tuning,"edge_other_weight"));
    c->edgeBlack=float(obs_data_get_double(tuning,"edge_clip_black"));
    c->edgeWhite=float(obs_data_get_double(tuning,"edge_clip_white"));
    c->denoiseEnabled=obs_data_get_bool(tuning,"denoise_enabled");
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    c->fusedRequested=obs_data_get_bool(tuning,"professional_fused");
    c->fusedOptions=cyanmirror::fused::read_options(tuning);
    c->fusedFailed=false;c->fusedActive=false;
#endif
    // Keep the last good presentation while waiting for a fresh frame. Settings
    // invalidate processing, not the ownership/lifetime of those render targets.
    c->resetDenoise=true;c->denoiseFailed=false;c->lastFrameTime=UINT64_MAX;
    c->dirty=true;
    c->loggedStatus=false;
    if(c->capture) {
#ifdef KEYWEAVE_OBS_DOCK
        // Dock edits must not reconfigure the DirectShow device. Exclude legacy
        // tuning keys that are still present in older scene collections.
        OBSDataAutoRelease device=obs_data_create();
        obs_data_apply(device,settings);
        auto *schema=key_schema();
        for(auto *p=obs_properties_first(schema);p;obs_property_next(&p))
            obs_data_erase(device,obs_property_name(p));
        obs_properties_destroy(schema);
        const std::string json=obs_data_get_json(device);
        if(c->captureSettingsJson!=json) {
            c->captureSettingsJson=json;
            // Same public settings as the native properties dialog, including defaults.
            obs_source_update(c->capture,settings);
        }
#else
        obs_source_update(c->capture,settings);
#endif
    }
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
#ifdef KEYWEAVE_OBS_DOCK
    initialize_tuning(source,settings);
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

static bool valid_protect(const Camera *c) {
    const auto *l=c->lines;
    return c->protectRegion&&l[0]<l[2]&&l[1]<l[3]&&l[4]<l[6]&&l[5]<l[7];
}
static void present_camera(Camera *c,gs_texture_t *result,uint32_t w,uint32_t h) {
    auto *raw=c->input?gs_texrender_get_texture(c->input):nullptr;
    if(!raw||!c->effect||!c->reference){present(result,w,h);return;}
    const bool linear=gs_set_linear_srgb(true),srgb=gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    vec4 horiz,vert;
    const auto *l=c->lines;
    vec4_set(&horiz,l[0],l[1],l[2],l[3]);
    vec4_set(&vert,l[4],l[5],l[6],l[7]);
    gs_effect_set_vec4(gs_effect_get_param_by_name(c->effect,"protectHorizontal"),&horiz);
    gs_effect_set_vec4(gs_effect_get_param_by_name(c->effect,"protectVertical"),&vert);
    gs_effect_set_bool(gs_effect_get_param_by_name(c->effect,"useProtection"),valid_protect(c));
    gs_effect_set_bool(gs_effect_get_param_by_name(c->effect,"recoverGreenStrands"),c->green);
    gs_effect_set_float(gs_effect_get_param_by_name(c->effect,"protectFeather"),std::max(0.f,c->feather));
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(c->effect,"protectedKeyed"),result);
    auto *core=c->keyed?gs_texrender_get_texture(c->keyed):nullptr;
    gs_effect_set_texture(gs_effect_get_param_by_name(c->effect,"strandCore"),core?core:result);
    gs_effect_set_float(gs_effect_get_param_by_name(c->effect,"fineDetail"),core?c->fineDetail:0.f);
    gs_effect_set_float(gs_effect_get_param_by_name(c->effect,"solidColorStrength"),core?c->solidColor:0.f);
    gs_effect_set_float(gs_effect_get_param_by_name(c->effect,"plateGain"),c->refGain);
    vec2 texel,weights;
    vec2_set(&texel,1.f/w,1.f/h);
    vec2_set(&weights,c->red,c->other);
    gs_effect_set_vec2(gs_effect_get_param_by_name(c->effect,"strandTexel"),&texel);
    gs_effect_set_vec2(gs_effect_get_param_by_name(c->effect,"strandWeights"),&weights);
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(c->effect,"protectedRaw"),raw);
    gs_effect_set_texture(gs_effect_get_param_by_name(c->effect,"refImage"),c->reference);
    while(gs_effect_loop(c->effect,"DrawProtected"))gs_draw_sprite(result,0,w,h);
    gs_enable_framebuffer_srgb(srgb);gs_set_linear_srgb(linear);
}

#ifdef KEYWEAVE_OBS_DOCK
static void copy_picker_frame(Camera *c,const obs_source_frame &f) {
    if(!c->previewRequested||f.format!=VIDEO_FORMAT_BGRX||!f.data[0]||
       f.width>4096||f.height>4096||f.linesize[0]<4*f.width)return;
    c->previewRequested=false;
    // CPU camera bytes only; copy full-resolution rows only for the calibration editor.
    c->previewW=c->previewFullSize?f.width:std::min(f.width,540u);
    c->previewH=std::max(1u,f.height*c->previewW/f.width);
    c->preview.resize(size_t(4)*c->previewW*c->previewH);
    for(unsigned y=0;y<c->previewH;++y) {
        unsigned row=y*f.height/c->previewH;
        if(f.flip)row=f.height-1-row;
        const auto *src=f.data[0]+size_t(row)*f.linesize[0];
        auto *dst=c->preview.data()+size_t(y)*c->previewW*4;
        if(c->previewW==f.width)std::memcpy(dst,src,size_t(f.width)*4);
        else for(unsigned x=0;x<c->previewW;++x)std::memcpy(dst+4*x,src+4*(x*f.width/c->previewW),4);
    }
}
#endif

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
    // The observed Professional preset owns its own coefficients. Classic
    // weights and fine-detail switches must not disable it.
    return !valid_protect(c)&&c->green&&c->fusedReference&&frame.width==W&&frame.height==H&&
        frame.format==VIDEO_FORMAT_BGRX&&frame.trc!=VIDEO_TRC_PQ&&frame.trc!=VIDEO_TRC_HLG&&
        c->denoiseEnabled&&c->denoiseSuccess;
}
#endif

static void render(void *v,gs_effect_t *) {
    auto *c=static_cast<Camera*>(v);std::lock_guard<std::mutex> lock(c->mutex);
    poll_calibration(c);
    const uint64_t frameTime=obs_get_video_frame_time();
    // A preview and the main composition may render the same source twice.
    // Reuse all textures so temporal state advances once per OBS video frame.
    if(c->keyEnabled&&c->lastFrameTime==frameTime&&c->cachedResult&&!c->dirty){
        ++c->duplicateReuses;present_camera(c,c->cachedResult,c->cachedWidth,c->cachedHeight);return;
    }
    CapturedFrameLease input{c->capture,obs_source_get_frame(c->capture)};
    if(!input.frame){
        ++c->staleReuses;c->lastFrameTime=frameTime;
        if(!c->keyEnabled||!c->cachedResult)obs_source_video_render(c->capture);
        else present_camera(c,c->cachedResult,c->cachedWidth,c->cachedHeight);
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
    if(c->liveW!=w||c->liveH!=h){c->liveW=w;c->liveH=h;c->dirty=true;}
#ifdef KEYWEAVE_OBS_DOCK
    copy_picker_frame(c,*input.frame);
#endif
    capture_for_calibration(c,*input.frame);
    upload_consumed_frame(c->capture,input.frame);
    if(!c->keyEnabled){obs_source_video_render(c->capture);return;}
    bool finite=true;
    for(float x:{c->red,c->other,c->black,c->white,c->spillRed,c->spillOther,c->neutral,c->saturation,c->gamma,c->gain,c->multiply[0],c->multiply[1],c->multiply[2]})finite&=std::isfinite(x);
    if(!finite||c->gamma<=0||!prepare(c)||w!=c->rw||h!=c->rh||!(c->white>c->black)) {
        if(!c->loggedStatus){blog(LOG_WARNING,"[classic-camera] bypass capture=%ux%u reference=%ux%u reference_loaded=%d core_effect=%d invalid_parameters=%d denoise=bypass",w,h,c->rw,c->rh,c->reference!=nullptr,c->effect!=nullptr,!finite||c->gamma<=0||!(c->white>c->black));c->loggedStatus=true;}
        c->cachedResult=nullptr;obs_source_video_render(c->capture);return;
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
    if(c->resetDenoise){
        c->denoiser.reset();c->resetDenoise=false;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        if(c->fused)c->fused->reset();
#endif
    }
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
    c->fusedActive=false;
    if(c->fusedRequested&&!c->fusedFailed&&matches_fused_profile(c,*input.frame)){
        try{
            if(!c->fused){
                char *path=obs_module_file("fused/obs909_edge_box_18016d567.effect.readable");
                if(!path)throw std::runtime_error("Fused effect path unavailable");
                std::unique_ptr<char,decltype(&bfree)> owned(path,bfree);
                c->fused=std::make_unique<cyanmirror::fused::Pipeline>(
                    std::filesystem::u8path(owned.get()).parent_path());
            }
            auto *result=c->fused->run(image,denoised,c->fusedReference,c->fusedOptions,frameTime);
            ++c->fusedFrames;c->fusedActive=true;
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
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    if(c->fused)c->fused->reset();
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
    present_camera(c,result,w,h);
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
    key_defaults(s);
}
static void key_defaults(obs_data_t *s) {
    keyweave_schema::defaults(s);
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
#ifdef CYANMIRROR_FUSED_PREVIEW_PACKAGE
    obs_data_set_default_bool(s,"professional_fused",true);
#else
    obs_data_set_default_bool(s,"professional_fused",false);
#endif
    cyanmirror::fused::option_defaults(s);
#endif
}
static obs_properties_t *add_key_properties(obs_properties_t *p) {
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    auto *professional=obs_properties_add_bool(p,"professional_fused","专业抠像（固定绿幕预设）");
    obs_property_set_long_description(professional,"专业抠像使用独立保护色与防闪烁选项；经典权重不作用于此预设。");
    cyanmirror::fused::add_options(p);
    auto *advanced=obs_properties_add_text(p,cyanmirror::advanced_key::Setting,"高级专业设置",OBS_TEXT_DEFAULT);
    obs_property_set_visible(advanced,false);
#endif
    keyweave_schema::add_common(p);
    return p;
}
static obs_properties_t *key_schema() {return add_key_properties(obs_properties_create());}

#ifdef KEYWEAVE_OBS_DOCK
obs_properties_t *keyweave_camera_schema() {return key_schema();}

// libobs passes the parent source's data to a property button. Invoke native
// callbacks through the private DirectShow child, never with a Camera pointer.
static bool open_camera_tools(obs_properties_t *,obs_property_t *button,void *v) {
    auto *c=static_cast<Camera*>(v);
    if(!c)return false;
    if(std::strcmp(obs_property_name(button),"kw_open_settings")==0)keyweave_show_settings(c->self);
    else keyweave_show_calibration(c->self);
    return false;
}

static bool native_button(obs_properties_t *,obs_property_t *button,void *v) {
    auto *c=static_cast<Camera*>(v);
    if(!c||!c->capture)return false;
    const char *key=obs_property_name(button);
    auto *native=obs_source_properties(c->capture);
    auto *p=native?obs_properties_get(native,key):nullptr;
    const bool refresh=p&&obs_property_button_clicked(p,c->capture);
    if(p&&std::strcmp(key,"activate")==0) {
        OBSDataAutoRelease device=obs_source_get_settings(c->capture);
        OBSDataAutoRelease parent=obs_source_get_settings(c->self);
        obs_data_set_bool(parent,"active",obs_data_get_bool(device,"active"));
        obs_property_set_description(button,obs_property_description(p));
    }
    if(native)obs_properties_destroy(native);
    return refresh;
}
#endif

static obs_properties_t *properties(void *v) {
    auto *c=static_cast<Camera*>(v);
    auto *p=c&&c->capture?obs_source_properties(c->capture):obs_properties_create();
#ifdef KEYWEAVE_OBS_DOCK
    for(const char *name:{"activate","video_config","xbar_config"}) {
        if(auto *original=obs_properties_get(p,name)) {
            const std::string label=std::strcmp(name,"xbar_config")==0 ?
                "配置采集输入切换" : obs_property_description(original);
            const bool visible=obs_property_visible(original),enabled=obs_property_enabled(original);
            obs_properties_remove_by_name(p,name);
            auto *replacement=obs_properties_add_button(p,name,label.c_str(),native_button);
            obs_property_set_visible(replacement,visible);
            obs_property_set_enabled(replacement,enabled);
        }
    }
    obs_properties_add_button(p,"kw_open_settings","织影抠像 设置",open_camera_tools);
    obs_properties_add_button(p,"kw_open_calibration","一键标定 <绿幕>",open_camera_tools);
    return p;
#else
    if(c) {
        std::lock_guard<std::mutex> lock(c->mutex);
        obs_properties_add_text(p,"calibration_status",c->calibrationStatus.c_str(),OBS_TEXT_INFO);
    }
    obs_properties_add_button(p,"capture_empty_reference","生成并保存幕布参考图",request_calibration);
    return add_key_properties(p);
#endif
}

MODULE_EXPORT bool obs_module_load(void) {
#ifdef CYANMIRROR_FUSED_PREVIEW_PACKAGE
    obs_source_info i{};i.id="cyanmirror_fused_camera_preview";i.type=OBS_SOURCE_TYPE_INPUT;
    i.get_name=[](void*){return "织影专业摄像头（Fused 预览）";};
#else
    obs_source_info i{};i.id="cyanmirror_classic_camera_core";i.type=OBS_SOURCE_TYPE_INPUT;
    i.get_name=[](void*){return "织影摄像头";};
#endif
    i.output_flags=OBS_SOURCE_VIDEO|OBS_SOURCE_CUSTOM_DRAW|OBS_SOURCE_SRGB;
    i.create=create;i.destroy=destroy;i.update=update;i.get_defaults=defaults;i.get_properties=properties;
    i.load=[](void *state,obs_data_t *){
        auto *c=static_cast<Camera*>(state);
        if(!c)return;
        const auto *name=obs_source_get_name(c->self);
        if(name&&std::strcmp(name,"织影摄像头 (KeyWeave Camera)")==0)
            obs_source_set_name(c->self,"织影摄像头");
    };
#ifdef KEYWEAVE_OBS_DOCK
    // libobs restores private_settings after create(), before its load callback.
    i.load=[](void *v,obs_data_t *settings) {
        auto *c=static_cast<Camera*>(v);
        initialize_tuning(c->self,settings);
        obs_source_update(c->self,nullptr);
    };
#endif
    i.get_width=width;i.get_height=height;i.video_render=render;
    i.enum_active_sources=enumerate;
    obs_register_source(&i);
#ifdef KEYWEAVE_OBS_DOCK
    keyweave_register_dock(i.id);
#endif
    return true;
}

#ifdef KEYWEAVE_OBS_DOCK
MODULE_EXPORT void obs_module_unload(void) { keyweave_remove_dock(); }
#endif
