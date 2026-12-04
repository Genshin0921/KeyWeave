#define NOMINMAX
#include <obs-module.h>
#include "classic_filter_gpu.hpp"
#include "../denoise/obs_bridge/obs_denoise_bridge.h"
#include "../obs_camera/empty_calibration.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

OBS_DECLARE_MODULE()
MODULE_EXPORT const char *obs_module_description(void) {
    return "CyanMirror Classic Green Filter (1080x1920 SDR, one-click calibration or imported reference)";
}
namespace {
using namespace cyanmirror::classic_filter;
using ModuleFile=std::unique_ptr<char,decltype(&bfree)>;
using Clock=std::chrono::steady_clock;
namespace fs=std::filesystem;
struct GraphicsLock { GraphicsLock(){obs_enter_graphics();} ~GraphicsLock(){obs_leave_graphics();} };
struct Plate { std::vector<float> colors; int support=0; };
constexpr const char *CalibrationButton="capture_green_reference";
constexpr const char *ReadyMessage="Place only the green screen in view, then capture a reference.";
struct Filter {
    explicit Filter(obs_source_t *s):self(s){}
    obs_source_t *self;
    std::mutex mutex;
    std::vector<float> pending;
    std::string refProblem;
    fs::path generated,staging;
    std::string importPath,status=ReadyMessage;
    bool settingsSeen=false,refreshStatus=false,capturePending=false;
    Clock::time_point captureDeadline{};
    uint64_t requestedTick=0,revision=0,jobRevision=0;
    std::future<Plate> solve;
    std::future<void> save;
    int stagedSupport=0;
    bool dirty=true,failed=false,activeLogged=false,bypassLogged=false;
    gs_texrender_t *input{};
    gs_texture_t *reference{},*result{},*stagedTexture{};
    std::unique_ptr<Pipeline> pipeline;
    std::unique_ptr<ObsClassicDenoiseBridge> denoise;
    uint64_t frame=UINT64_MAX,processed=0,reused=0;
    ~Filter(){
        // Workers only own local buffers/files; they never call back into OBS.
        if(solve.valid())solve.wait();
        if(save.valid())save.wait();
        if(!staging.empty()){std::error_code ec;fs::remove(staging,ec);}
        GraphicsLock g;
        denoise.reset();
        pipeline.reset();
        if(reference)gs_texture_destroy(reference);
        if(stagedTexture)gs_texture_destroy(stagedTexture);
        if(input)gs_texrender_destroy(input);
        blog(LOG_INFO,"[cyanmirror-filter] stopped processed=%llu same_tick_reuses=%llu",
             (unsigned long long)processed,(unsigned long long)reused);
    }
};

void set_status(Filter &f,std::string msg) {
    if(f.status==msg)return;
    f.status=std::move(msg);f.refreshStatus=true;
    blog(LOG_INFO,"[cyanmirror-filter] calibration: %s",f.status.c_str());
}
fs::path generated_path(obs_source_t *source) {
    const char *id=obs_source_get_uuid(source);
    const std::string uuid=id?id:"";
    if(uuid.size()!=36||uuid.find_first_not_of("0123456789abcdefABCDEF-")!=std::string::npos)return {};
    const auto relative="one-key/"+uuid+"/reference.rgba32f";
    ModuleFile path(obs_module_config_path(relative.c_str()),bfree);
    return path?fs::u8path(path.get()):fs::path{};
}
void gain_reference(std::vector<float> &pixels) {
    for(size_t i=0;i<FloatCount;i+=4)
        for(unsigned k=0;k<3;++k)pixels[i+k]*=.9f;
}
std::vector<float> read_reference(const fs::path &path) {
    std::ifstream file(path,std::ios::binary|std::ios::ate);
    if(!file||file.tellg()!=std::streamoff(FloatCount*sizeof(float)))
        throw std::runtime_error("expected a readable 1080x1920 RGBA32F reference");
    std::vector<float> pixels(FloatCount);
    file.seekg(0);
    if(!file.read(reinterpret_cast<char *>(pixels.data()),FloatCount*sizeof(float)))
        throw std::runtime_error("reference read failed");
    if(!std::all_of(pixels.begin(),pixels.end(),[](float x){return std::isfinite(x);}))
        throw std::runtime_error("reference contains NaN or infinity");
    gain_reference(pixels);
    return pixels;
}
void update(void *ptr,obs_data_t *settings) {
    auto &f=*static_cast<Filter *>(ptr);
    const std::string path=obs_data_get_string(settings,"reference_file");
    std::lock_guard<std::mutex> lock(f.mutex);
    if(f.settingsSeen&&f.importPath==path)return;
    f.settingsSeen=true;f.importPath=path;++f.revision;f.capturePending=false;
    std::vector<float> pixels;
    std::string problem;
    try {
        if(path.empty()&&(f.generated.empty()||!fs::exists(f.generated)))
            throw std::runtime_error("no reference file selected");
        pixels=read_reference(path.empty()?f.generated:fs::u8path(path));
    } catch(const std::exception &e) {
        pixels.clear();problem=e.what();
    }
    if(!path.empty())set_status(f,pixels.empty()?"Imported reference is invalid.":"Using imported reference; clear the path to calibrate.");
    else set_status(f,pixels.empty()?ReadyMessage:"Stored calibration loaded.");
    f.pending=std::move(pixels);f.refProblem=std::move(problem);f.dirty=true;
}
void *create(obs_data_t *s,obs_source_t *source) {
    try {
        auto f=std::make_unique<Filter>(source);f->generated=generated_path(source);
        update(f.get(),s);return f.release();
    } catch(const std::exception &e) {
        blog(LOG_ERROR,"[cyanmirror-filter] create: %s",e.what());return nullptr;
    }
}
void destroy(void *ptr){delete static_cast<Filter *>(ptr);}
bool request_calibration(obs_properties_t *,obs_property_t *,void *ptr) {
    if(!ptr)return false;
    auto &f=*static_cast<Filter *>(ptr);
    std::lock_guard<std::mutex> lock(f.mutex);
    if(!f.importPath.empty()||f.generated.empty()||f.capturePending||f.solve.valid()||f.save.valid())return false;
    f.capturePending=true;f.requestedTick=obs_get_video_frame_time();f.jobRevision=f.revision;
    f.captureDeadline=Clock::now()+std::chrono::seconds(8);
    set_status(f,"Waiting for a green-screen frame...");
    return true;
}
void tick(void *ptr,float) {
    auto &f=*static_cast<Filter *>(ptr);
    bool refresh=false;
    {
        std::lock_guard<std::mutex> lock(f.mutex);
        if(f.capturePending&&Clock::now()>=f.captureDeadline){
            f.capturePending=false;set_status(f,"No supported video frame arrived; previous reference kept.");
        }
        std::swap(refresh,f.refreshStatus);
    }
    // Properties may be fetched synchronously in the signal handler.
    if(refresh)obs_source_update_properties(f.self);
}
obs_properties_t *properties(void *ptr) {
    auto *p=obs_properties_create();
    auto *r=obs_properties_add_path(p,"reference_file","Reference file (1080 × 1920 RGBA32F)",
                                    OBS_PATH_FILE,"Reference data (*.data *.rgba32f);;All files (*.*)",nullptr);
    obs_property_set_long_description(r,"Import an unscaled classic green-screen reference. The filter passes the original video through without a usable reference.");
    auto *button=obs_properties_add_button(p,CalibrationButton,"One-click calibration (green screen)",request_calibration);
    obs_property_set_long_description(button,"With only the green screen in view, sample the input before any CyanMirror keying. A failed sample leaves the old calibration in place.");
    if(ptr){
        auto &f=*static_cast<Filter *>(ptr);
        std::lock_guard<std::mutex> lock(f.mutex);
        obs_property_set_enabled(button,f.importPath.empty()&&!f.generated.empty()&&!f.capturePending&&!f.solve.valid()&&!f.save.valid());
        obs_properties_add_text(p,"calibration_status",f.status.c_str(),OBS_TEXT_INFO);
    }
    return p;
}
void present(gs_texture_t *tex) {
    auto *effect=obs_get_base_effect(OBS_EFFECT_DEFAULT);
    const bool prevLinear=gs_set_linear_srgb(true),prevSrgb=gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    gs_effect_set_float(gs_effect_get_param_by_name(effect,"multiplier"),1.f);
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(effect,"image"),tex);
    while(gs_effect_loop(effect,"DrawMultiply"))gs_draw_sprite(tex,0,W,H);
    gs_enable_framebuffer_srgb(prevSrgb);gs_set_linear_srgb(prevLinear);
}
gs_texture_t *capture(Filter &f,obs_source_t *source,gs_color_space space) {
    gs_texrender_reset(f.input);
    gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
    if(!gs_texrender_begin_with_color_space(f.input,W,H,space)){
        gs_blend_state_pop();return nullptr;
    }
    const bool oldSrgb=gs_framebuffer_srgb_enabled();
    const bool oldLinear=gs_get_linear_srgb();
    gs_matrix_push();gs_projection_push();gs_viewport_push();
    vec4 zero{};gs_clear(GS_CLEAR_COLOR,&zero,0,0);
    gs_ortho(0,float(W),0,float(H),-100,100);
    const auto flags=obs_source_get_output_flags(source);
    if(source==obs_filter_get_parent(f.self)&&!(flags&(OBS_SOURCE_CUSTOM_DRAW|OBS_SOURCE_ASYNC)))
        obs_source_default_render(source);
    else
        obs_source_video_render(source);
    gs_viewport_pop();gs_projection_pop();gs_matrix_pop();
    gs_enable_framebuffer_srgb(oldSrgb);gs_set_linear_srgb(oldLinear);
    gs_texrender_end(f.input);gs_blend_state_pop();
    return gs_texrender_get_texture(f.input);
}
// On-demand only. Reproduce the original linear texture -> sRGB RGBA8 copy;
// the shared CPU solver expects the same pixels in top-down BGRX order.
std::vector<uint8_t> snapshot(gs_texture_t *image) {
    using Render=std::unique_ptr<gs_texrender_t,decltype(&gs_texrender_destroy)>;
    using Stage=std::unique_ptr<gs_stagesurf_t,decltype(&gs_stagesurface_destroy)>;
    Render target(gs_texrender_create(GS_RGBA,GS_ZS_NONE),gs_texrender_destroy);
    Stage stage(gs_stagesurface_create(W,H,GS_RGBA),gs_stagesurface_destroy);
    std::vector<uint8_t> pixels(FloatCount);
    if(!target||!stage||!gs_texrender_begin_with_color_space(target.get(),W,H,GS_CS_SRGB))
        throw std::runtime_error("could not allocate calibration snapshot");
    auto *effect=obs_get_base_effect(OBS_EFFECT_DEFAULT);
    const bool prevLinear=gs_set_linear_srgb(true),prevSrgb=gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    gs_blend_state_push();gs_enable_blending(false);
    vec4 zero{};gs_clear(GS_CLEAR_COLOR,&zero,0,0);
    gs_ortho(0,float(W),0,float(H),-100,100);
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(effect,"image"),image);
    bool drawn=false;
    while(gs_effect_loop(effect,"Draw")){gs_draw_sprite(image,0,W,H);drawn=true;}
    gs_blend_state_pop();gs_enable_framebuffer_srgb(prevSrgb);gs_set_linear_srgb(prevLinear);
    gs_texrender_end(target.get());
    auto *texture=gs_texrender_get_texture(target.get());
    if(!drawn||!texture)throw std::runtime_error("could not render calibration snapshot");
    gs_stage_texture(stage.get(),texture);
    uint8_t *mapped=nullptr;uint32_t stride=0;
    if(!gs_stagesurface_map(stage.get(),&mapped,&stride))
        throw std::runtime_error("could not read calibration snapshot");
    bool opaque=mapped&&stride>=W*4;
    if(opaque)for(size_t y=0;y<H;++y){
        const auto *row=mapped+y*stride;
        auto *dst=pixels.data()+y*W*4;
        for(size_t x=0;x<W*4;x+=4){
            dst[x]=row[x+2];dst[x+1]=row[x+1];dst[x+2]=row[x];dst[x+3]=255;
            opaque=opaque&&row[x+3]>=254;
        }
    }
    gs_stagesurface_unmap(stage.get());
    if(!opaque)throw std::runtime_error("calibration needs an opaque, unkeyed green-screen image");
    return pixels;
}
void clear_staging(Filter &f) {
    if(f.stagedTexture){gs_texture_destroy(f.stagedTexture);f.stagedTexture=nullptr;}
    if(!f.staging.empty()){
        std::error_code ignored;fs::remove(f.staging,ignored);f.staging.clear();
    }
}
void failure(Filter &f,const std::exception &e) {
    set_status(f,std::string("Failed; previous reference kept: ")+e.what());
}
void start_calibration(Filter &f,gs_texture_t *image) {
    f.capturePending=false;
    try {
        auto pixels=snapshot(image);
        f.solve=std::async(std::launch::async,[pixels=std::move(pixels)] {
            Plate plate;
            plate.colors=empty_calibration::generate(pixels,&plate.support);
            return plate;
        });
        set_status(f,"Calculating the reference...");
    } catch(const std::exception &e){failure(f,e);}
}
void poll_calibration(Filter &f) {
    const auto nowait=std::chrono::seconds(0);
    const bool selected=f.revision==f.jobRevision&&f.importPath.empty();
    if(f.solve.valid()&&f.solve.wait_for(nowait)==std::future_status::ready){
        try {
            auto plate=f.solve.get();
            if(!selected){f.refreshStatus=true;return;}
            auto scaled=plate.colors;
            gain_reference(scaled);
            const auto *data=reinterpret_cast<const uint8_t *>(scaled.data());
            f.stagedTexture=gs_texture_create(W,H,GS_RGBA32F,1,&data,0);
            if(!f.stagedTexture)throw std::runtime_error("GPU reference upload failed");
            static std::atomic_uint64_t sequence{0};
            const auto suffix=std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64())+
                              L"-"+std::to_wstring(++sequence)+L".rgba32f";
            f.staging=f.generated.parent_path()/(L"pending-"+suffix);
            f.stagedSupport=plate.support;
            f.save=std::async(std::launch::async,[path=f.staging,pixels=std::move(plate.colors)] {
                empty_calibration::save(path,pixels);
            });
            set_status(f,"Saving the reference...");
        } catch(const std::exception &e){
            clear_staging(f);
            if(selected)failure(f,e);else f.refreshStatus=true;
        }
    }
    if(f.save.valid()&&f.save.wait_for(nowait)==std::future_status::ready){
        try {
            f.save.get();
            if(selected){
                // The old live texture remains usable unless both GPU upload and
                // durable publication succeed; the worker writes only a temp file.
                if(!MoveFileExW(f.staging.c_str(),f.generated.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
                    throw std::runtime_error("could not publish the new reference");
                f.staging.clear();
                std::swap(f.reference,f.stagedTexture);
                f.result=nullptr;f.frame=UINT64_MAX;f.denoise.reset();
                f.activeLogged=false;f.bypassLogged=false;f.failed=false;
                f.refProblem.clear();
                set_status(f,"Calibration saved. Fill support: "+std::to_string(f.stagedSupport)+".");
            } else f.refreshStatus=true;
        } catch(const std::exception &e){if(selected)failure(f,e);else f.refreshStatus=true;}
        clear_staging(f);
    }
}
void render(void *ptr,gs_effect_t *) {
    auto &f=*static_cast<Filter *>(ptr);
    std::unique_lock<std::mutex> lock(f.mutex);
    auto bypass=[&](const char *why) {
        if(!f.bypassLogged){blog(LOG_INFO,"[cyanmirror-filter] bypass: %s",why);f.bypassLogged=true;}
        lock.unlock();
        obs_source_skip_video_filter(f.self);
    };
    auto *target=obs_filter_get_target(f.self);
    if(!target)return;
    if(f.dirty){
        f.dirty=false;f.failed=false;f.activeLogged=false;f.bypassLogged=false;
        f.result=nullptr;f.frame=UINT64_MAX;f.denoise.reset();
        if(f.reference)gs_texture_destroy(f.reference);
        f.reference=nullptr;
        if(!f.pending.empty()){
            const auto *data=reinterpret_cast<const uint8_t *>(f.pending.data());
            f.reference=gs_texture_create(W,H,GS_RGBA32F,1,&data,0);
            if(!f.reference)f.refProblem="GPU reference upload failed";
            std::vector<float>().swap(f.pending);
        }
    }
    poll_calibration(f);
    // Advertise only the material and working space covered by the OBS fixture.
    const gs_color_space spaces[]={GS_CS_SRGB,GS_CS_SRGB_16F,GS_CS_709_EXTENDED,GS_CS_709_SCRGB};
    const auto space=obs_source_get_color_space(target,4,spaces);
    if(obs_source_get_base_width(f.self)!=W||obs_source_get_base_height(f.self)!=H||space!=GS_CS_SRGB){
        f.result=nullptr;f.denoise.reset();
        bypass("requires 1080x1920 SDR sRGB");return;
    }
    const auto frameTick=obs_get_video_frame_time();
    const bool wantsCapture=f.capturePending&&frameTick>f.requestedTick;
    if(!wantsCapture){
        if(!f.reference){bypass(f.refProblem.c_str());return;}
        if(f.failed){bypass("GPU processing failed; reapply settings to retry");return;}
        if(f.result&&frameTick==f.frame){++f.reused;present(f.result);return;}
    }
    try {
        if(!f.input)f.input=gs_texrender_create(GS_RGBA32F,GS_ZS_NONE);
        if(!f.input)throw std::runtime_error("input render target");
        auto *image=capture(f,target,space);
        if(!image)throw std::runtime_error("target capture");
        if(wantsCapture)start_calibration(f,image);
        if(!f.reference){bypass(f.refProblem.c_str());return;}
        if(f.failed){bypass("GPU processing failed; reapply settings to retry");return;}
        if(!f.pipeline){
            ModuleFile core(obs_module_file("classic-core.effect"),bfree);
            ModuleFile edge(obs_module_file("classic-edge.effect"),bfree);
            f.pipeline=std::make_unique<Pipeline>(core.get(),edge.get());
        }
        if(!f.denoise){
            if(gs_get_device_type()!=GS_DEVICE_DIRECT3D_11)throw std::runtime_error("Direct3D 11 is required");
            ModuleFile hlsl(obs_module_file("denoise.hlsl"),bfree);
            if(!hlsl)throw std::runtime_error("denoise module data missing");
            f.denoise=std::make_unique<ObsClassicDenoiseBridge>(W,H,std::filesystem::u8path(hlsl.get()).parent_path());
        }
        f.result=f.pipeline->run(image,f.denoise->process(image),f.reference);
        if(!f.result)throw std::runtime_error("classic GPU passes");
        f.frame=frameTick;++f.processed;
        if(!f.activeLogged){
            blog(LOG_INFO,"[cyanmirror-filter] active 1080x1920 SDR, denoise=gpu-2-2-6 core=1 edge=13");
            f.activeLogged=true;
        }
    } catch(const std::exception &e) {
        if(f.capturePending&&wantsCapture){f.capturePending=false;failure(f,e);}
        f.failed=true;f.result=nullptr;f.denoise.reset();
        blog(LOG_ERROR,"[cyanmirror-filter] render: %s",e.what());
        bypass("GPU chain unavailable");return;
    }
    present(f.result);
}
}
bool obs_module_load(void) {
    static obs_source_info info{};
    info.id="cyanmirror_classic_filter";
    info.type=OBS_SOURCE_TYPE_FILTER;
    info.output_flags=OBS_SOURCE_VIDEO|OBS_SOURCE_SRGB;
    info.get_name=[](void *)->const char *{return "CyanMirror Classic Green Filter";};
    info.create=create;info.destroy=destroy;info.get_properties=properties;info.update=update;info.video_render=render;info.video_tick=tick;
    obs_register_source(&info);
    return true;
}

