#pragma once
#include <obs.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>
#include <graphics/vec4.h>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "advanced_key.hpp"
#include "head_yolo.hpp"

namespace cyanmirror::fused {
namespace fs=std::filesystem;
inline constexpr unsigned W=1080,H=1920;
using Effect=std::unique_ptr<gs_effect_t,decltype(&gs_effect_destroy)>;
using Target=std::unique_ptr<gs_texrender_t,decltype(&gs_texrender_destroy)>;

inline Effect effect(const fs::path &path) {
    char *error=nullptr;
    Effect result(gs_effect_create_from_file(path.u8string().c_str(),&error),gs_effect_destroy);
    const std::string detail=error?error:"";
    bfree(error);
    if(!result)throw std::runtime_error("load effect "+path.u8string()+": "+detail);
    return result;
}

inline gs_eparam_t *parameter(gs_effect_t *fx,const char *name){
    auto *p=gs_effect_get_param_by_name(fx,name);
    if(!p)throw std::runtime_error(std::string("missing effect parameter: ")+name);
    return p;
}
inline gs_texture_t *draw(gs_effect_t *fx,const char *name,gs_texture_t *source,gs_texrender_t *rt,unsigned width=W,unsigned height=H) {
    auto *technique=gs_effect_get_technique(fx,name);
    if(!technique)throw std::runtime_error(std::string("missing technique: ")+name);
    gs_texrender_reset(rt);
    if(!gs_texrender_begin(rt,width,height))throw std::runtime_error("render begin");
    gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
    vec4 zero{};gs_clear(GS_CLEAR_COLOR,&zero,0,0);
    gs_ortho(0,float(width),0,float(height),-100,100);
    const bool srgb=gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(false);
    const auto passes=gs_technique_begin(technique);
    for(size_t i=0;i<passes;++i){
        gs_technique_begin_pass(technique,i);
        gs_draw_sprite(source,0,width,height);
        gs_technique_end_pass(technique);
    }
    gs_technique_end(technique);gs_enable_framebuffer_srgb(srgb);
    gs_blend_state_pop();gs_texrender_end(rt);
    auto *result=gs_texrender_get_texture(rt);
    if(passes!=1||!result)throw std::runtime_error("render did not execute a single pass");
    return result;
}
inline gs_texture_t *filter_axis(gs_effect_t *fx,gs_texture_t *source,gs_texrender_t *rt,bool vertical) {
    auto param=[&](const char *name){return parameter(fx,name);};
    gs_effect_set_texture(param("image"),source);
    gs_effect_set_texture(param("srcTex"),source);
    gs_effect_set_texture(param("maskTex"),source);
    gs_effect_set_float(param(vertical?"texelStepY":"texelStepX"),1.0f/(vertical?H:W));
    gs_effect_set_float(param("boxSize"),5.0f);
    gs_effect_set_int(param("boxW2"),2);
    gs_effect_set_float(param("boxFrac"),0.0f);
    gs_effect_set_bool(param("useFrac"),false);
    gs_effect_set_bool(param("useMask"),false);
    // Apply levels to each horizontal sample, then only average the horizontal
    // output vertically. Applying levels between passes is not equivalent.
    gs_effect_set_bool(param("gradeImage"),!vertical);
    gs_effect_set_bool(param("gradeSrc"),true);
    gs_effect_set_float(param("blackPoint"),.4f);
    gs_effect_set_float(param("whitePoint"),1.0f);
    return draw(fx,"BoxR2",source,rt);
}

inline void bind_step(gs_effect_t *fx,const char *name,float x,float y){
    vec2 step;vec2_set(&step,x,y);gs_effect_set_vec2(parameter(fx,name),&step);
}
inline gs_texture_t *pik_box(gs_effect_t *fx,gs_texture_t *src,gs_texrender_t *out,bool vertical) {
    gs_effect_set_texture(parameter(fx,"image"),src);
    bind_step(fx,"texelStep",vertical?0.0f:1.0f/W,vertical?1.0f/H:0.0f);
    // Transfer length 10 => 9 full taps + two half-weight neighbors.
    gs_effect_set_float(parameter(fx,"boxSize"),10.0f);
    gs_effect_set_int(parameter(fx,"boxW2"),4);
    gs_effect_set_float(parameter(fx,"boxFrac"),.5f);
    return draw(fx,"Draw",src,out);
}
inline gs_texture_t *pik_tensor(gs_effect_t *fx,gs_texture_t *src,gs_texrender_t *out) {
    gs_effect_set_texture(parameter(fx,"image"),src);
    bind_step(fx,"texelSize",1.0f/W,1.0f/H);
    gs_effect_set_float(parameter(fx,"scaleSize"),10.0f);
    return draw(fx,"Draw",src,out);
}
struct Options {
    bool yellow=true,cyan=true,magenta=true,stabilize=true;
    float coefficient=1.f;
    std::string advanced;
    bool operator==(const Options &b) const {
        return yellow==b.yellow&&cyan==b.cyan&&magenta==b.magenta&&stabilize==b.stabilize&&coefficient==b.coefficient&&advanced==b.advanced;
    }
};
inline Options read_options(obs_data_t *data) {
    const auto flag=[&](const char *name){return !obs_data_has_user_value(data,name)||obs_data_get_bool(data,name);};
    const double n=obs_data_has_user_value(data,"professional_color_coefficient")?
        obs_data_get_double(data,"professional_color_coefficient"):1.;
    return {flag("professional_yellow"),flag("professional_cyan"),flag("professional_magenta"),
        flag("professional_edge_stability"),std::isfinite(n)?float(std::clamp(n,0.,1.)):1.f,obs_data_get_string(data,advanced_key::Setting)};
}
inline void option_defaults(obs_data_t *data) {
    for(auto *k:{"professional_yellow","professional_cyan","professional_magenta","professional_edge_stability"})
        obs_data_set_default_bool(data,k,true);
    obs_data_set_default_double(data,"professional_color_coefficient",1.);
}
inline void add_options(obs_properties_t *p) {
    auto *a=obs_properties_add_bool(p,"professional_edge_stability","发丝边缘防闪烁");
    obs_property_set_long_description(a,"只平滑近乎静止的半透明边缘，不让历史遮罩拖在运动轮廓后面。");
    auto *c=obs_properties_add_float_slider(p,"professional_color_coefficient","保护系数",0,1,.01);
    obs_property_set_long_description(c,"默认 1；较小数值让保护更容易生效。太低可能保留与幕布接近的颜色。");
    obs_properties_add_bool(p,"professional_yellow","保护黄色");
    obs_properties_add_bool(p,"professional_cyan","保护青色");
    auto *m=obs_properties_add_bool(p,"professional_magenta","保护品红（蓝幕）");
    obs_property_set_enabled(m,false);
    obs_property_set_long_description(m,"当前专业预设只支持绿幕；品红开关只在蓝幕路线使用。");
}

inline gs_texture_t *combine(gs_effect_t *fx,gs_texture_t *rgb,gs_texture_t *denoised,
                             gs_texture_t *ref,gs_texture_t *mix,gs_texture_t *pik,gs_texrender_t *out,const Options &opt) {
    auto tex=[&](const char*n,gs_texture_t*t){gs_effect_set_texture(parameter(fx,n),t);};
    auto real=[&](const char*n,float f){gs_effect_set_float(parameter(fx,n),f);};
    auto flag=[&](const char*n,bool v){gs_effect_set_bool(parameter(fx,n),v);};
    tex("image",rgb);tex("denoiseImage",denoised);tex("refImage",ref);
    tex("refMixEdgeAlpha",mix);tex("pikEdgeAlpha",pik);
    real("shadowAdjust",.9f);real("alRedWeight",.7f);real("alBlueGreenWeight",.7f);real("alRatio",opt.coefficient);
    real("redWeight05",.5f);real("blueGreenWeight05",.5f);real("r05BlackPt",0);real("r05WhitePt",.85f);
    real("redWeight07",.7f);real("blueGreenWeight07",.7f);real("sminK",.1f);
    flag("autoLevelEnable",true);flag("yellowEnable",opt.yellow);flag("cyanEnable",opt.cyan);flag("magentaEnable",opt.magenta);
    flag("outUnPremulti",false);flag("subPixelAA",true);flag("screenIsGreen",true);
    bind_step(fx,"texelSize",1.0f/W,1.0f/H);
    return draw(fx,"Draw",rgb,out);
}
inline gs_texture_t *pre_key(gs_effect_t *fx,gs_texture_t *denoised,
                             gs_texture_t *ref,gs_texrender_t *out,const Options &opt){
    auto real=[&](const char*n,float v){gs_effect_set_float(parameter(fx,n),v);};
    auto flag=[&](const char*n,bool v){gs_effect_set_bool(parameter(fx,n),v);};
    gs_effect_set_texture_srgb(parameter(fx,"denoised_tex"),denoised);
    gs_effect_set_texture_srgb(parameter(fx,"refImage"),ref);
    real("redWeight",.75f);real("blueGreenWeight",.75f);real("clipMin",0);real("clipMax",1);
    // Distinct from combiner alRatio=1; observed on the original pre-key Draw.
    real("alRatio",.5f*opt.coefficient);flag("screenIsGreen",true);flag("outAlMask",false);
    flag("protectYellow",opt.yellow);flag("protectCyan",opt.cyan);flag("protectMagenta",opt.magenta);
    bind_step(fx,"texelSize",1.0f/W,1.0f/H);
    return draw(fx,"Draw",nullptr,out);
}

inline gs_texture_t *morph_axis(gs_effect_t *fx,gs_texture_t *src,gs_texture_t *original,
                                 gs_texture_t *mask,gs_texrender_t *out,bool vertical){
    auto param=[&](const char *n){return parameter(fx,n);};
    gs_effect_set_texture(param("image"),src);
    gs_effect_set_texture(param("srcTex"),original);
    gs_effect_set_texture(param("maskTex"),vertical?mask:original);
    gs_effect_set_bool(param("useMask"),vertical);
    gs_effect_set_bool(param("isErode"),true);
    gs_effect_set_bool(param("useFrac"),true);
    gs_effect_set_float(param("frac"),.5f);
    gs_effect_set_int(param("boxHalf"),0);
    bind_step(fx,"texel_step",vertical?0.0f:1.0f/W,vertical?1.0f/H:0.0f);
    return draw(fx,"MorphR0",src,out);
}
inline gs_texture_t *composite(gs_effect_t *fx,gs_texture_t *rgb,gs_texture_t *alpha,gs_texrender_t *out){
    auto tex=[&](const char*n,gs_texture_t*t){gs_effect_set_texture(parameter(fx,n),t);};
    auto real=[&](const char*n,float v){gs_effect_set_float(parameter(fx,n),v);};
    auto flag=[&](const char*n,bool v){gs_effect_set_bool(parameter(fx,n),v);};
    tex("image",rgb);tex("maskImage",rgb);tex("gradeAlphaImage",alpha);
    flag("hasMask",false);flag("hasGradeAlpha",true);flag("screenIsGreen",true);
    flag("despillEnable",true);flag("spillAlphaCtrlLevel",false);flag("isPremulti",true);
    real("blackPoint",.05f);real("whitePoint",.95f);
    real("spill_red_weight",.65f);real("spill_blue_weight",.5f);
    real("constants",.3f);real("saturation",2);real("gamma",3);real("gain",2);
    vec3 one;vec3_set(&one,1,1,1);gs_effect_set_vec3(parameter(fx,"multiply"),&one);
    return draw(fx,"Draw",rgb,out);
}
struct AdaptivePass {
    Effect fx;
    Target target;
    explicit AdaptivePass(const fs::path &shaders):
      fx(effect(shaders/"grade_alpha_c1_180186f95.effect.readable")),
      target(gs_texrender_create(GS_R32F,GS_ZS_NONE),gs_texrender_destroy) {
        if(!target)throw std::runtime_error("adaptive render target");
    }
    gs_texture_t *run(gs_texture_t *src) {
        gs_effect_set_texture(parameter(fx.get(),"image"),src);
        gs_effect_set_float(parameter(fx.get(),"blackPoint"),.4f);
        gs_effect_set_float(parameter(fx.get(),"whitePoint"),.65f);
        gs_effect_set_float(parameter(fx.get(),"lift"),0);
        gs_effect_set_float(parameter(fx.get(),"gain"),1);
        return draw(fx.get(),"Draw",src,target.get());
    }
};

class TemporalMatte {
    Effect fx;
    Target history[2];
    uint64_t stamp=0;
    unsigned slot=0;
public:
    explicit TemporalMatte(const fs::path &path):
        fx(effect(path)),history{
            Target(gs_texrender_create(GS_RGBA16F,GS_ZS_NONE),gs_texrender_destroy),
            Target(gs_texrender_create(GS_RGBA16F,GS_ZS_NONE),gs_texrender_destroy)} {
        if(!history[0]||!history[1])throw std::runtime_error("temporal matte render targets");
    }
    void reset(){stamp=0;}
    gs_texture_t *run(gs_texture_t *alpha,gs_texture_t *guide,uint64_t now) {
        const bool valid=stamp&&now>stamp&&now-stamp<=80000000ull;
        auto *prior=valid?gs_texrender_get_texture(history[slot].get()):nullptr;
        gs_effect_set_texture(parameter(fx.get(),"previous"),prior?prior:guide);
        gs_effect_set_bool(parameter(fx.get(),"haveHistory"),prior!=nullptr);
        gs_effect_set_texture(parameter(fx.get(),"currentAlpha"),alpha);
        gs_effect_set_texture(parameter(fx.get(),"currentGuide"),guide);
        slot^=1;
        auto *out=draw(fx.get(),"Draw",guide,history[slot].get());
        stamp=now;
        return prior?out:alpha;
    }
};

struct PostPasses {
    Effect fxaa,extract,morph,comp;
    Target aa,alpha,mx,my,composited;
    std::unique_ptr<TemporalMatte> history;
    fs::path temporalPath;
    explicit PostPasses(const fs::path &shaders):
      fxaa(effect(shaders/"obs909_two_pik_v3_fxaa_18016f401.effect.readable")),
      extract(effect(shaders/"obs909_extract_alpha_18016da92.effect.readable")),
      morph(effect(shaders/"erode_dilate_180183c55.effect.readable")),
      comp(effect(shaders/"despill_18017f6cf.effect.readable")),
      aa(gs_texrender_create(GS_RGBA32F,GS_ZS_NONE),gs_texrender_destroy),
      alpha(gs_texrender_create(GS_R32F,GS_ZS_NONE),gs_texrender_destroy),
      mx(gs_texrender_create(GS_R32F,GS_ZS_NONE),gs_texrender_destroy),
      my(gs_texrender_create(GS_R32F,GS_ZS_NONE),gs_texrender_destroy),
      composited(gs_texrender_create(GS_RGBA32F,GS_ZS_NONE),gs_texrender_destroy),
      temporalPath(shaders/"professional-matte-temporal.effect") {
        if(!aa||!alpha||!mx||!my||!composited)throw std::runtime_error("post-combiner render targets");
    }
    void reset(){if(history)history->reset();}
    gs_texture_t *run(gs_texture_t *combined,gs_texture_t *adaptive,gs_texture_t *rgb,uint64_t timestamp){
        gs_effect_set_texture(parameter(fxaa.get(),"image"),combined);
        bind_step(fxaa.get(),"texelSize",1.0f/W,1.0f/H);
        gs_effect_set_bool(parameter(fxaa.get(),"outUnPremulti"),true);
        gs_effect_set_float(parameter(fxaa.get(),"edgeThreshold"),.0312f);
        gs_effect_set_float(parameter(fxaa.get(),"edgeThresholdMin"),.02f);
        gs_effect_set_float(parameter(fxaa.get(),"subpixQuality"),.75f);
        auto *smooth=draw(fxaa.get(),"Draw",combined,aa.get());
        gs_effect_set_texture(parameter(extract.get(),"image"),smooth);
        auto *a=draw(extract.get(),"Draw",smooth,alpha.get());
        auto *h=morph_axis(morph.get(),a,a,adaptive,mx.get(),false);
        auto *v=morph_axis(morph.get(),h,a,adaptive,my.get(),true);
        if(timestamp){
            if(!history)history=std::make_unique<TemporalMatte>(temporalPath);
            v=history->run(v,rgb,timestamp);
        }else reset();
        return composite(comp.get(),smooth,v,composited.get());
    }
};

class RegionalPass {
    using Box=head_tracking::Box;
    using Stage=std::unique_ptr<gs_stagesurf_t,decltype(&gs_stagesurface_destroy)>;
    Effect fx;
    Target output,guide{nullptr,gs_texrender_destroy};
    Stage stage{nullptr,gs_stagesurface_destroy};
    struct Worker {
        std::unique_ptr<head_yolo::Detector> engine;
        bool unavailable=false;
        head_yolo::Found run(const fs::path &path,const std::vector<uint8_t> &rgb,
                             const std::optional<Box> &previous,bool calibrate) {
            head_yolo::Found found;
            if(!unavailable)try{
                if(!engine)engine=std::make_unique<head_yolo::Detector>(path);
                found.yolo=engine->detect(rgb,previous);
            }catch(const std::exception &e){
                blog(LOG_WARNING,"[keyweave] 11n-head unavailable; falling back to Windows: %s",e.what());
                unavailable=true;
            }
            if(calibrate||!found.yolo)try{
                found.legacy=head_tracking::detect(head_yolo::grayscale(rgb),previous,!found.yolo);
            }catch(...){}
            return found;
        }
    };
    std::shared_ptr<Worker> worker=std::make_shared<Worker>();
    std::future<head_yolo::Found> detection;
    head_yolo::Padding padding;
    fs::path assets;
    Box box{};
    std::optional<Box> previousRaw;
    float confidence=0;
    uint64_t lastShot=0,lastHit=0,lastFit=0,generation=0,jobGeneration=0;
    bool staged=false,headError=false;
    void set(const char *name,float a,float b,float c,float d) {
        vec4 p;vec4_set(&p,a,b,c,d);gs_effect_set_vec4(parameter(fx.get(),name),&p);
    }
    void head_update(gs_texture_t *raw,uint64_t tick) {
        using namespace head_yolo;
        if(!tick||headError)return;
        if(tick<lastShot)reset();
        if(detection.valid()&&detection.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
            try{
                const auto result=detection.get();
                if(jobGeneration==generation){
                    std::optional<Box> next;
                    if(result.yolo){
                        if(result.legacy)padding.fit(*result.yolo,*result.legacy);
                        previousRaw=result.yolo;next=padding.expanded(*result.yolo);
                    }else if(result.legacy)next=result.legacy;
                    if(next){
                        if(!lastHit||confidence<.05f)box=*next;
                        else for(size_t i=0;i<box.size();++i)box[i]+=.60f*((*next)[i]-box[i]);
                        lastHit=tick;
                    }
                }
            }catch(const std::exception &e){
                blog(LOG_WARNING,"[keyweave] head detection task failed: %s",e.what());
            }catch(...){}
        }
        confidence=lastHit?std::clamp(1.f-float(tick-lastHit>330000000?tick-lastHit-330000000:0)/250000000.f,0.f,1.f):0.f;
        if(headError||detection.valid())return;
        if(staged){
            staged=false;
            std::vector<uint8_t> rgb(head_yolo::W*head_yolo::H*3);
            uint8_t *rawBytes=nullptr;uint32_t stride=0;
            if(gs_stagesurface_map(stage.get(),&rawBytes,&stride)){
                for(size_t y=0;y<head_yolo::H;++y)for(size_t x=0;x<head_yolo::W;++x){
                    auto *p=rawBytes+y*stride+x*4;
                    auto *out=&rgb[(y*head_yolo::W+x)*3];
                    out[0]=p[0];out[1]=p[1];out[2]=p[2];
                }
                gs_stagesurface_unmap(stage.get());
                const auto prior=previousRaw;
                const bool fit=!lastFit||tick-lastFit>=850000000;
                if(fit)lastFit=tick;
                jobGeneration=generation;
                detection=std::async(std::launch::async,[w=worker,dir=assets,prior,fit,pixels=std::move(rgb)]{
                    return w->run(dir,pixels,prior,fit);
                });
            }
            return;
        }
        if(lastShot&&tick-lastShot<135000000)return;
        if(!guide)guide.reset(gs_texrender_create(GS_RGBA,GS_ZS_NONE));
        if(!stage)stage.reset(gs_stagesurface_create(head_yolo::W,head_yolo::H,GS_RGBA));
        if(!guide||!stage){headError=true;return;}
        gs_effect_set_texture(parameter(fx.get(),"inputRaw"),raw);
        auto *scaled=draw(fx.get(),"Guide",nullptr,guide.get(),head_yolo::W,head_yolo::H);
        gs_stage_texture(stage.get(),scaled);
        staged=true;lastShot=tick;
    }
public:
    explicit RegionalPass(const fs::path &path):fx(effect(path)),
        output(gs_texrender_create(GS_RGBA32F,GS_ZS_NONE),gs_texrender_destroy),assets(path.parent_path()/"head") {
        if(!output)throw std::runtime_error("regional key render target");
    }
    void reset(){
        staged=false;lastShot=lastHit=lastFit=0;confidence=0;++generation;previousRaw.reset();padding={};
        if(detection.valid()&&detection.wait_for(std::chrono::seconds(0))==std::future_status::ready)
            try{detection.get();}catch(...){}
    }
    gs_texture_t *run(gs_texture_t *keyed,gs_texture_t *raw,gs_texture_t *ref,
                      const advanced_key::Settings &s,uint64_t tick){
        if(s.head)head_update(raw,tick);else confidence=0;
        if(!s.local&&confidence<.001f&&!std::any_of(s.colors.begin(),s.colors.end(),[](const auto &c){return c.on;}))return keyed;
        gs_effect_set_texture(parameter(fx.get(),"inputKeyed"),keyed);
        gs_effect_set_texture(parameter(fx.get(),"inputRaw"),raw);
        gs_effect_set_texture(parameter(fx.get(),"screenPlate"),ref);
        const auto key=[&](const char *name,const advanced_key::KeyTune &t){set(name,t.red,t.blue,t.low,t.high);};
        key("localKey",s.localKey);key("headKey",s.headKey);
        for(size_t i=0;i<s.colors.size();++i){
            const auto &c=s.colors[i];
            const auto name="color"+std::to_string(i),tuning="tolerance"+std::to_string(i);
            set(name.c_str(),advanced_key::linear(c.rgb>>16),advanced_key::linear(c.rgb>>8),
                advanced_key::linear(c.rgb),c.on?1.f:0.f);
            set(tuning.c_str(),c.tolerance,c.softness,c.limited?1.f:0.f,0.f);
        }
        set("region",s.local?1.f:0.f,s.local&&s.localMask?1.f:0.f,
            float(s.localKey.feather)/W,float(s.vertices.size()));
        std::array<advanced_key::Pt,advanced_key::MaxVertices> v{};
        std::copy(s.vertices.begin(),s.vertices.end(),v.begin());
        for(size_t i=0;i<v.size()/2;++i){
            const auto name="pts"+std::to_string(i);
            set(name.c_str(),v[2*i][0],v[2*i][1],v[2*i+1][0],v[2*i+1][1]);
        }
        const auto area=head_yolo::extra(box,s.headSide*.01f,s.headTop*.01f,s.headBottom*.01f);
        set("head",area[0],area[1],area[2],area[3]);
        set("headView",std::clamp(float(s.headKey.feather)/std::max(1.f,area[2]*W),.008f,.75f),
            s.head?confidence:0.f,s.headBox?1.f:0.f,s.headMask?1.f:0.f);
        set("headMode",s.headSpill?1.f:0.f,s.keepEdge?1.f:0.f,0.f,0.f);
        return draw(fx.get(),"Draw",raw,output.get());
    }
};

// All passes are GPU-to-GPU. Create/destroy only under the OBS graphics lock.
class Pipeline {
    Effect pre,box,tensor,x,y,combiner;
    Target pk,bx,by,bt,tx,ty,co;
    AdaptivePass grade;
    PostPasses post;
    fs::path advancedPath;
    std::unique_ptr<RegionalPass> advanced;
    advanced_key::Settings advancedSettings;
    std::string advancedJson;

    static Target target(gs_color_format format){
        Target result(gs_texrender_create(format,GS_ZS_NONE),gs_texrender_destroy);
        if(!result)throw std::runtime_error("Fused render target allocation");
        return result;
    }
public:
    explicit Pipeline(const fs::path &shaders):
      pre(effect(shaders/"pik_alpha_c1_autolevel_18018fc65.effect.readable")),
      box(effect(shaders/"obs909_edge_box_18016d567.effect.readable")),
      tensor(effect(shaders/"obs909_edge_tensor_fast_18016d6b4.effect.readable")),
      x(effect(shaders/"box_filter_c1_x_180174a19.effect.readable")),
      y(effect(shaders/"box_filter_c1_y_180174a88.effect.readable")),
      combiner(effect(shaders/"obs909_fused_pik_v3_18016f392.effect.readable")),
      pk(target(GS_R32F)),bx(target(GS_R32F)),by(target(GS_R32F)),bt(target(GS_R32F)),
      tx(target(GS_R32F)),ty(target(GS_R32F)),co(target(GS_RGBA32F)),
      grade(shaders),post(shaders),advancedPath(shaders/"professional-regional.effect") {}

    // Matches the captured original green Professional preset; other presets
    // require their own numeric regression and are handled outside the kernel.
    void reset(){post.reset();if(advanced)advanced->reset();}
    gs_texture_t *run(gs_texture_t *rgb,gs_texture_t *denoised,gs_texture_t *ref,
                      const Options &opt={},uint64_t timestamp=0){
        for(auto *texture:{rgb,denoised,ref}){
            if(!texture||gs_texture_get_width(texture)!=W||gs_texture_get_height(texture)!=H||
               gs_texture_get_color_format(texture)!=GS_RGBA32F)
                throw std::runtime_error("Fused expects 1080x1920 RGBA32F textures");
        }
        auto *key=pre_key(pre.get(),denoised,ref,pk.get(),opt);
        auto *boxX=pik_box(box.get(),key,bx.get(),false);
        auto *boxY=pik_box(box.get(),boxX,by.get(),true);
        auto *pik=pik_tensor(tensor.get(),boxY,bt.get());
        auto *mixX=filter_axis(x.get(),pik,tx.get(),false);
        auto *mix=filter_axis(y.get(),mixX,ty.get(),true);
        auto *combined=combine(combiner.get(),rgb,denoised,ref,mix,pik,co.get(),opt);
        auto *result=post.run(combined,grade.run(pik),rgb,opt.stabilize?timestamp:0);
        if(advancedJson!=opt.advanced) {
            advancedJson=opt.advanced;
            auto newer=advanced_key::parse(advancedJson);
            if(advanced&&advancedSettings.head!=newer.head)advanced->reset();
            advancedSettings=std::move(newer);
        }
        if(!advancedSettings.active())return result;
        if(!advanced)advanced=std::make_unique<RegionalPass>(advancedPath);
        return advanced->run(result,rgb,ref,advancedSettings,timestamp);
    }
};
}
