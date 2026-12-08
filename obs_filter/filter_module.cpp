#define NOMINMAX
#include <obs-module.h>
#include "../version.h"
#include "classic_filter_gpu.hpp"
#include "../denoise/obs_bridge/obs_denoise_bridge.h"
#include "../obs_camera/empty_calibration.h"
#include "../obs_camera/reference_image.h"
#include "../obs_camera/key_schema.hpp"
#include "../obs_camera/protection_picker.hpp"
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
#include <utility>
#include "../obs_camera/calibration_editor.hpp"
#include <QApplication>
#include <QMessageBox>
#include <obs.hpp>
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
#include "../obs_camera/fused_gpu.hpp"
#include "../obs_camera/advanced_dialog.hpp"
#include <QMessageBox>
#endif

OBS_DECLARE_MODULE()
MODULE_EXPORT const char *obs_module_description(void) {
    return "织影抠像滤镜 " KEYWEAVE_VERSION;
}
namespace {
using namespace cyanmirror::classic_filter;
using ModuleFile=std::unique_ptr<char,decltype(&bfree)>;
using Clock=std::chrono::steady_clock;
namespace fs=std::filesystem;
struct GraphicsLock { GraphicsLock(){obs_enter_graphics();} ~GraphicsLock(){obs_leave_graphics();} };
struct Plate { std::vector<float> colors; int support=0; };
constexpr const char *CalibrationButton="capture_green_reference";
constexpr const char *ReadyMessage="请先让绿幕充满画面，再生成参考图。";
struct Filter {
    explicit Filter(obs_source_t *s):self(s){}
    obs_source_t *self;
    std::mutex mutex;
    std::vector<float> pending;
    std::vector<uint8_t> preview;
    int publication=-1;
    std::string refProblem;
    fs::path generated,staging;
    std::string importPath,status=ReadyMessage;
    bool settingsSeen=false,refreshStatus=false,capturePending=false,keyEnabled=true,denoiseEnabled=true;
    uint32_t referenceWidth=W,referenceHeight=H;
    Tuning tuning;
    Clock::time_point captureDeadline{};
    uint64_t requestedTick=0,revision=0,jobRevision=0;
    std::future<Plate> solve;
    std::future<void> save;
    int stagedSupport=0;
    bool dirty=true,failed=false,activeLogged=false,bypassLogged=false,resetHistory=false;
    gs_texrender_t *input{};
    gs_texture_t *reference{},*result{},*stagedTexture{};
    std::unique_ptr<Pipeline> pipeline;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    bool professional=false;
    cyanmirror::fused::Options professionalOptions;
    std::unique_ptr<cyanmirror::fused::Pipeline> professionalPipeline;
#endif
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
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        professionalPipeline.reset();
#endif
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
void gain_reference(std::vector<float> &pixels,float gain) {
    for(size_t i=0;i<pixels.size();i+=4)for(unsigned k=0;k<3;++k)pixels[i+k]*=gain;
}
Tuning read_tuning(obs_data_t *d) {
    Tuning t;
    const auto get=[&](const char *name,float def,float low,float high){
        if(!obs_data_has_user_value(d,name)&&!obs_data_has_default_value(d,name))return def;
        const auto n=obs_data_get_double(d,name);
        return std::isfinite(n)?float(std::clamp(n,double(low),double(high))):def;
    };
    t.green=!obs_data_get_bool(d,"blue_screen");t.spill=!obs_data_get_bool(d,"disable_spill");
    t.subtract=obs_data_get_bool(d,"enable_ss");t.protectOpaque=obs_data_get_bool(d,"spillAlphaCtrlLevel");
    t.edges=obs_data_get_bool(d,"edge_enabled");t.edgeUnpremulti=obs_data_get_bool(d,"edge_unpremultiply");
    t.protect=obs_data_get_bool(d,"protect_region");
    t.referenceGain=get("reference_gain",.9f,0,2);
    t.red=get("red_weight",.7f,0,1);t.other=get("other_weight",.7f,0,1);
    t.black=get("clip_black",.05f,0,.99f);t.white=get("clip_white",.95f,t.black+.001f,1);
    t.spillRed=get("spill_red_weight",.65f,0,1);t.spillOther=get("spill_blue_weight",.5f,0,1);
    t.neutral=get("constants",.3f,0,2);t.saturation=get("saturation",2,0,4);
    t.gamma=get("gamma",3,.01f,8);t.gain=get("gain",2,0,8);
    t.multiply={get("multiply_red",1,0,4),get("multiply_green",1,0,4),get("multiply_blue",1,0,4)};
    t.fine=get("edge_fine_detail",0,0,1);t.solid=get("solid_color_strength",0,0,1);
    t.edgeRed=get("edge_red_weight",.75f,0,1);t.edgeOther=get("edge_other_weight",.75f,0,1);
    t.edgeBlack=get("edge_clip_black",.4f,0,.99f);t.edgeWhite=get("edge_clip_white",.65f,t.edgeBlack+.001f,1);
    t.feather=get("protect_feather",.2f,0,5)*.01f;
    const char *line[]{"protect_tl","protect_tr","protect_bl","protect_br","protect_lt","protect_lb","protect_rt","protect_rb"};
    const char *legacy[]{"protect_top","protect_top","protect_bottom","protect_bottom","protect_left","protect_left","protect_right","protect_right"};
    for(size_t i=0;i<t.lines.size();++i){
        const auto *key=obs_data_has_user_value(d,line[i])?line[i]:legacy[i];
        t.lines[i]=get(key,t.lines[i]*100,0,100)*.01f;
    }
    return t;
}
void filter_defaults(obs_data_t *s){
    keyweave_schema::defaults(s);
    // Preserve the legacy filter picture on upgrade; every shared parameter
    // can be adjusted to the corresponding camera value.
    obs_data_set_default_double(s,"red_weight",.7);
    obs_data_set_default_double(s,"other_weight",.7);
    obs_data_set_default_double(s,"edge_fine_detail",0);
    obs_data_set_default_double(s,"solid_color_strength",0);
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    cyanmirror::fused::option_defaults(s);
#endif
}
void update(void *ptr,obs_data_t *settings) {
    auto &f=*static_cast<Filter *>(ptr);
    const std::string path=obs_data_get_string(settings,"reference_file");
    const auto tune=read_tuning(settings);
    const bool enabled=obs_data_get_bool(settings,"key_enabled"),denoise=obs_data_get_bool(settings,"denoise_enabled");
    const auto w=uint32_t(std::clamp(obs_data_get_int(settings,"reference_width"),1ll,8192ll)),
        h=uint32_t(std::clamp(obs_data_get_int(settings,"reference_height"),1ll,8192ll));
    std::lock_guard<std::mutex> lock(f.mutex);
    bool applyGain=true,modeChanged=false;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    const bool requested=obs_data_get_bool(settings,"professional_fused");
    const bool professional=requested&&tune.green&&denoise&&!tune.protection();
    auto options=cyanmirror::fused::read_options(settings);
    modeChanged=f.professional!=professional;
    f.professional=professional;applyGain=!professional;
    f.professionalOptions=std::move(options);
#endif
    const bool load=!f.settingsSeen||f.importPath!=path||modeChanged||f.referenceWidth!=w||f.referenceHeight!=h||
        (applyGain&&f.tuning.referenceGain!=tune.referenceGain);
    const bool newHistory=f.denoiseEnabled!=denoise||f.keyEnabled!=enabled;
    f.tuning=tune;f.keyEnabled=enabled;f.denoiseEnabled=denoise;
    f.failed=false;
    // Invalidate only the cached picture; live sliders must not re-upload the
    // reference or reset head tracking and temporal denoise on each change.
    f.result=nullptr;f.frame=UINT64_MAX;
    if(newHistory){
        f.resetHistory=true;
    }
    if(!load)return;
    f.referenceWidth=w;f.referenceHeight=h;
    f.settingsSeen=true;f.importPath=path;++f.revision;f.capturePending=false;
    std::vector<float> pixels;
    std::string problem;
    try {
        if(path.empty()&&(f.generated.empty()||!fs::exists(f.generated)))
            throw std::runtime_error("没有可用的参考图");
        const auto source=path.empty()?f.generated:fs::u8path(path);
        const bool raw=!path.empty()&&!keyweave_reference::image(source);
        if(raw&&(w!=W||h!=H))throw std::runtime_error("当前滤镜输入要求 1080×1920，参考图尺寸须与其一致。");
        pixels=keyweave_reference::read(source,W,H).pixels;
        if(applyGain)gain_reference(pixels,tune.referenceGain);
    } catch(const std::exception &e) {
        pixels.clear();problem=e.what();
    }
    if(!path.empty())set_status(f,pixels.empty()?"导入失败："+problem:"正在使用导入的参考图；请先清除路径再校准。");
    else set_status(f,pixels.empty()?ReadyMessage:"已载入保存的校准参考图。");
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
    if(!ptr||!qApp)return false;
    auto &f=*static_cast<Filter *>(ptr);
    OBSSource hold(f.self);
    keyweave_calibration::Backend b;
    b.samplingMs=250;
    b.request=[&]{
        std::lock_guard<std::mutex> lock(f.mutex);
        if(f.capturePending||obs_source_removed(f.self))return;
        f.capturePending=true;f.requestedTick=obs_get_video_frame_time();
        f.captureDeadline=Clock::now()+std::chrono::seconds(6);
    };
    b.take=[&]{
        std::lock_guard<std::mutex> lock(f.mutex);
        return std::exchange(f.preview,{});
    };
    b.cancel=[&]{
        std::lock_guard<std::mutex> lock(f.mutex);
        f.capturePending=false;f.preview.clear();
    };
    b.commit=[&](const std::vector<float> &pixels)->std::string{
        std::lock_guard<std::mutex> lock(f.mutex);
        if(obs_source_removed(f.self))return "滤镜已移除。";
        if(!f.importPath.empty()||f.generated.empty())return "请先清除导入参考图。";
        if(f.solve.valid()||f.save.valid())return "已有参考图正在保存。";
        auto *parent=obs_filter_get_parent(f.self);
        if(!parent||!obs_source_showing(parent)||!obs_source_enabled(f.self))
            return "请先启用滤镜并让上游来源显示，再应用参考图。";
        f.capturePending=false;f.jobRevision=f.revision;f.publication=0;
        std::promise<Plate> prepared;
        prepared.set_value(Plate{pixels,0});f.solve=prepared.get_future();
        return {};
    };
    b.publication=[&]{
        std::lock_guard<std::mutex> lock(f.mutex);
        return f.publication;
    };
    keyweave_calibration::edit(QApplication::activeWindow(),std::move(b));
    return false;
}
void tick(void *ptr,float) {
    auto &f=*static_cast<Filter *>(ptr);
    bool refresh=false;
    {
        std::lock_guard<std::mutex> lock(f.mutex);
        if(f.capturePending&&Clock::now()>=f.captureDeadline){
            f.capturePending=false;set_status(f,"没有收到支持的画面格式，已保留原参考图。");
        }
        std::swap(refresh,f.refreshStatus);
    }
    // Properties may be fetched synchronously in the signal handler.
    if(refresh)obs_source_update_properties(f.self);
}
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
bool advanced_tools(obs_properties_t *,obs_property_t *button,void *ptr) {
    if(!ptr||!qApp)return false;
    auto &f=*static_cast<Filter *>(ptr);
    OBSSource hold(f.self);
    OBSDataAutoRelease current=obs_source_get_settings(hold);
    if(!obs_data_get_bool(current,"professional_fused")){
        QMessageBox::information(QApplication::activeWindow(),QStringLiteral("织影专业抠像"),QStringLiteral("请先启用专业抠像。"));
        return false;
    }
    using namespace cyanmirror::advanced_key;
    auto settings=parse(obs_data_get_string(current,Setting));
    const std::string name=obs_property_name(button);
    const auto mode=name=="color_key_editor"?Panel::Color:name=="local_key_editor"?Panel::Local:Panel::Head;
    keyweave_advanced_ui::EditorBackend b;
    b.request=[&]{
        std::lock_guard<std::mutex> lock(f.mutex);
        if(f.capturePending||obs_source_removed(f.self))return;
        f.capturePending=true;f.requestedTick=obs_get_video_frame_time();
        f.captureDeadline=Clock::now()+std::chrono::seconds(6);
    };
    b.take=[&](uint32_t &w,uint32_t &h){
        std::lock_guard<std::mutex> lock(f.mutex);
        w=W;h=H;return std::exchange(f.preview,{});
    };
    b.cancel=[&]{
        std::lock_guard<std::mutex> lock(f.mutex);
        f.capturePending=false;f.preview.clear();
    };
    const auto apply=[&](const Settings &value){
        if(obs_source_removed(hold))return;
        OBSDataAutoRelease patch=obs_data_create();
        const auto json=serialize(value);
        obs_data_set_string(patch,Setting,json.c_str());
        obs_source_update(hold,patch);
    };
    keyweave_advanced_ui::edit(QApplication::activeWindow(),std::move(b),settings,mode,apply);
    if(!obs_source_removed(hold))obs_source_update_properties(hold);
    return false;
}
#endif
bool edit_protection(obs_properties_t *,obs_property_t *,void *ptr){
    if(!ptr||!qApp)return false;
    auto &f=*static_cast<Filter*>(ptr);
    OBSSource hold(f.self);
    using namespace keyweave_protection;
    Lines lines;
    {
        std::lock_guard<std::mutex> lock(f.mutex);
        std::copy(f.tuning.lines.begin(),f.tuning.lines.end(),lines.begin());
    }
    edit(QApplication::activeWindow(),lines,
        [&]{std::lock_guard<std::mutex> lock(f.mutex);
            f.capturePending=true;f.requestedTick=obs_get_video_frame_time();f.captureDeadline=Clock::now()+std::chrono::seconds(6);},
        [&]{std::lock_guard<std::mutex> lock(f.mutex);return std::exchange(f.preview,{});},
        [&]{std::lock_guard<std::mutex> lock(f.mutex);f.capturePending=false;f.preview.clear();},
        [&](const Lines &v){
            if(obs_source_removed(hold))return;
            OBSDataAutoRelease patch=obs_data_create();
            obs_data_set_bool(patch,"protect_region",true);
            for(size_t i=0;i<v.size();++i)obs_data_set_double(patch,LineKeys[i],100*v[i]);
            obs_source_update(hold,patch);
        });
    return true;
}
bool reset_key(obs_properties_t *,obs_property_t *,void *ptr){
    if(!ptr||!qApp)return false;
    auto &f=*static_cast<Filter*>(ptr);
    OBSSource hold(f.self);
    if(QMessageBox::question(QApplication::activeWindow(),QStringLiteral("重置滤镜抠像参数"),
        QStringLiteral("恢复默认抠像参数并清除导入路径？已保存的标定图不会删除。"),
        QMessageBox::Yes|QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes)return false;
    if(obs_source_removed(hold))return false;
    OBSDataAutoRelease data=obs_source_get_settings(hold);
    auto *p=obs_properties_create();
    keyweave_schema::add_common(p,"reference_file",true);
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    cyanmirror::fused::add_options(p);
    obs_data_unset_user_value(data,"professional_fused");
    obs_data_unset_user_value(data,cyanmirror::advanced_key::Setting);
#endif
    for(auto *it=obs_properties_first(p);it;obs_property_next(&it))
        obs_data_unset_user_value(data,obs_property_name(it));
    obs_properties_destroy(p);
    obs_source_update(hold,nullptr);
    return true;
}
obs_properties_t *properties(void *ptr) {
    auto *p=obs_properties_create();
    obs_properties_add_text(p,"keyweave_plugin_version","当前版本  v" KEYWEAVE_VERSION,OBS_TEXT_INFO);
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
    auto *pro=obs_properties_add_bool(p,"professional_fused","专业抠像（固定绿幕预设）");
    obs_property_set_long_description(pro,"用同一张未增益的标定图走独立专业管线；关闭时恢复经典。");
    cyanmirror::fused::add_options(p);
    using namespace cyanmirror::advanced_key;
    OBSDataAutoRelease data=ptr?obs_source_get_settings(static_cast<Filter*>(ptr)->self):nullptr;
    const auto cfg=parse(data?obs_data_get_string(data,Setting):"");
    const bool active=data&&obs_data_get_bool(data,"professional_fused")&&obs_data_get_bool(data,"key_enabled");
    auto *tools=obs_properties_create();
    obs_properties_add_button(tools,"color_key_editor",active&&std::any_of(cfg.colors.begin(),cfg.colors.end(),[](auto &c){return c.on;})?
        "● 取色保护 · 已启用":"取色保护 · 设置…",advanced_tools);
    obs_properties_add_button(tools,"local_key_editor",active&&cfg.local?"● 局部抠图 · 已启用":"局部抠图 · 设置…",advanced_tools);
    obs_properties_add_button(tools,"head_key_editor",active&&cfg.head?"● 头部抠图 · 已启用":"头部抠图 · 设置…",advanced_tools);
    obs_properties_add_group(p,"professional_tools","专业抠像工具",OBS_GROUP_NORMAL,tools);
#endif
    auto *controls=obs_properties_create();
    keyweave_schema::add_common(controls,"reference_file",true);
    obs_properties_add_button(controls,"edit_protection_lines","编辑四条保护边线…",edit_protection);
    obs_properties_add_button(controls,"reset_key_settings","重置抠像参数…",reset_key);
    obs_properties_add_group(p,"key_controls","抠像参数与参考图",OBS_GROUP_NORMAL,controls);
    auto *button=obs_properties_add_button(p,CalibrationButton,"设置标定图（绿幕）",request_calibration);
    obs_property_set_long_description(button,"生成并预览幕布参考图，可反复涂黑修复，最后应用。");
    if(ptr){
        auto &f=*static_cast<Filter *>(ptr);
        std::lock_guard<std::mutex> lock(f.mutex);
        obs_property_set_enabled(button,f.importPath.empty()&&!f.generated.empty()&&!f.capturePending&&!f.solve.valid()&&!f.save.valid());
        obs_properties_add_text(p,"calibration_status",f.status.c_str(),OBS_TEXT_INFO);
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        if(data&&obs_data_get_bool(data,"professional_fused")&&!f.professional)
            obs_properties_add_text(p,"professional_fallback","专业路线需绿幕和 GPU 降噪，并且不能同时启用经典前景保护区。当前按经典路线处理。",OBS_TEXT_INFO);
#endif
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
    blog(LOG_WARNING,"[cyanmirror-filter] calibration failed: %s",e.what());
    f.publication=-1;
    set_status(f,"校准失败，已保留原参考图。详情见 OBS 日志。");
}
void start_calibration(Filter &f,gs_texture_t *image) {
    f.capturePending=false;
    try {f.preview=snapshot(image);}
    catch(const std::exception &e){blog(LOG_DEBUG,"[cyanmirror-filter] preview unavailable: %s",e.what());}
}
void poll_calibration(Filter &f) {
    const auto nowait=std::chrono::seconds(0);
    const bool selected=f.revision==f.jobRevision&&f.importPath.empty();
    if(f.solve.valid()&&f.solve.wait_for(nowait)==std::future_status::ready){
        try {
            auto plate=f.solve.get();
            if(!selected){f.publication=-1;f.refreshStatus=true;return;}
            auto scaled=plate.colors;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
            if(!f.professional)gain_reference(scaled,f.tuning.referenceGain);
#else
            gain_reference(scaled,f.tuning.referenceGain);
#endif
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
            set_status(f,"正在保存参考图……");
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
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
                if(f.professionalPipeline)f.professionalPipeline->reset();
#endif
                f.activeLogged=false;f.bypassLogged=false;f.failed=false;
                f.refProblem.clear();
                f.publication=1;
                set_status(f,"已应用手动确认的参考图。");
            } else {f.publication=-1;f.refreshStatus=true;}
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
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        if(f.professionalPipeline)f.professionalPipeline->reset();
#endif
        if(f.reference)gs_texture_destroy(f.reference);
        f.reference=nullptr;
        if(!f.pending.empty()){
            const auto *data=reinterpret_cast<const uint8_t *>(f.pending.data());
            f.reference=gs_texture_create(W,H,GS_RGBA32F,1,&data,0);
            if(!f.reference)f.refProblem="GPU reference upload failed";
            std::vector<float>().swap(f.pending);
        }
    }
    if(f.resetHistory){
        f.resetHistory=false;f.denoise.reset();
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        if(f.professionalPipeline)f.professionalPipeline->reset();
#endif
    }
    poll_calibration(f);
    // Advertise only the material and working space covered by the OBS fixture.
    const gs_color_space spaces[]={GS_CS_SRGB,GS_CS_SRGB_16F,GS_CS_709_EXTENDED,GS_CS_709_SCRGB};
    const auto space=obs_source_get_color_space(target,4,spaces);
    if(obs_source_get_base_width(f.self)!=W||obs_source_get_base_height(f.self)!=H||space!=GS_CS_SRGB){
        f.result=nullptr;f.denoise.reset();
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        if(f.professionalPipeline)f.professionalPipeline->reset();
#endif
        bypass("requires 1080x1920 SDR sRGB");return;
    }
    const auto frameTick=obs_get_video_frame_time();
    // The properties preview and scene may render in the same scheduling tick.
    // Don't advance denoise/history twice just to obtain a calibration snapshot.
    if(f.result&&frameTick==f.frame){++f.reused;present(f.result);return;}
    const bool wantsCapture=f.capturePending&&frameTick>f.requestedTick;
    if(!f.keyEnabled&&!wantsCapture){bypass("keying disabled");return;}
    if(!wantsCapture){
        if(!f.reference){bypass(f.refProblem.c_str());return;}
        if(f.failed){bypass("GPU processing failed; reapply settings to retry");return;}
    }
    try {
        if(!f.input)f.input=gs_texrender_create(GS_RGBA32F,GS_ZS_NONE);
        if(!f.input)throw std::runtime_error("input render target");
        auto *image=capture(f,target,space);
        if(!image)throw std::runtime_error("target capture");
        if(wantsCapture)start_calibration(f,image);
        if(!f.keyEnabled){bypass("keying disabled");return;}
        if(!f.reference){bypass(f.refProblem.c_str());return;}
        if(f.failed){bypass("GPU processing failed; reapply settings to retry");return;}
        bool useClassic=true;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        useClassic=!f.professional;
#endif
        if(useClassic&&!f.pipeline){
            ModuleFile core(obs_module_file("classic-core.effect"),bfree);
            ModuleFile edge(obs_module_file("classic-edge.effect"),bfree);
            f.pipeline=std::make_unique<Pipeline>(core.get(),edge.get());
        }
        if(f.denoiseEnabled&&!f.denoise){
            if(gs_get_device_type()!=GS_DEVICE_DIRECT3D_11)throw std::runtime_error("Direct3D 11 is required");
            ModuleFile hlsl(obs_module_file("denoise.hlsl"),bfree);
            if(!hlsl)throw std::runtime_error("denoise module data missing");
            f.denoise=std::make_unique<ObsClassicDenoiseBridge>(W,H,std::filesystem::u8path(hlsl.get()).parent_path());
        }
        auto *denoised=f.denoiseEnabled&&f.denoise?f.denoise->process(image):image;
#ifdef CYANMIRROR_EXPERIMENTAL_FUSED
        if(!useClassic){
            if(!f.professionalPipeline){
                ModuleFile shader(obs_module_file("fused/obs909_edge_box_18016d567.effect.readable"),bfree);
                if(!shader)throw std::runtime_error("professional shader data missing");
                f.professionalPipeline=std::make_unique<cyanmirror::fused::Pipeline>(
                    fs::u8path(shader.get()).parent_path());
            }
            f.result=f.professionalPipeline->run(image,denoised,f.reference,f.professionalOptions,frameTick);
        }else
#endif
        f.result=f.pipeline->run(image,denoised,f.reference,f.tuning);
        if(!f.result)throw std::runtime_error("classic GPU passes");
        f.frame=frameTick;++f.processed;
        if(!f.activeLogged){
            if(useClassic)blog(LOG_INFO,"[cyanmirror-filter] active 1080x1920 SDR, denoise=gpu-2-2-6 core=1 edge=13");
            else blog(LOG_INFO,"[cyanmirror-filter] active 1080x1920 SDR, profile=professional-green");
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
    info.get_name=[](void *)->const char *{return "织影抠像滤镜";};
    info.create=create;info.destroy=destroy;info.get_properties=properties;info.update=update;info.video_render=render;info.video_tick=tick;
    info.get_defaults=filter_defaults;
    info.load=[](void *state,obs_data_t *){
        auto *f=static_cast<Filter*>(state);
        if(!f)return;
        const auto *name=obs_source_get_name(f->self);
        if(name&&std::strcmp(name,"织影抠像滤镜（KeyWeave Filter）")==0)
            obs_source_set_name(f->self,"织影抠像滤镜");
    };
    obs_register_source(&info);
    return true;
}

