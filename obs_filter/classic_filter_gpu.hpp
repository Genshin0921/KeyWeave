#pragma once
#include <obs.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>
#include <graphics/vec4.h>
#include <cstring>
#include <array>
#include <algorithm>
#include <cmath>

namespace cyanmirror::classic_filter {
constexpr uint32_t W=1080,H=1920;
constexpr size_t FloatCount=size_t(W)*H*4;

inline gs_effect_t *load_effect(const char *path) {
    char *error=nullptr;
    auto *effect=path?gs_effect_create_from_file(path,&error):nullptr;
    if(!effect)blog(LOG_ERROR,"[cyanmirror-filter] failed to load effect: %s (%s)",
                    path?path:"(missing path)",error?error:"no details");
    bfree(error);
    return effect;
}

struct Tuning {
    bool green=true,spill=true,subtract=true,protectOpaque=false,edgeUnpremulti=false,edges=true,protect=false;
    float red=.7f,other=.7f,black=.05f,white=.95f;
    float spillRed=.65f,spillOther=.5f,neutral=.3f,saturation=2,gamma=3,gain=2;
    std::array<float,3> multiply{1,1,1};
    float edgeRed=.75f,edgeOther=.75f,edgeBlack=.4f,edgeWhite=.65f;
    float fine=0,solid=0,referenceGain=.9f,feather=.002f;
    std::array<float,8> lines{.63f,.63f,.8f,.8f,.06f,.06f,.53f,.53f};
    bool protection()const{
        return protect&&lines[0]<lines[2]&&lines[1]<lines[3]&&lines[4]<lines[6]&&lines[5]<lines[7];
    }
};
// Classic green profile sampled at the original filter's core and edge entry.
// Shared with the offline replay so verification exercises the shipped passes.
class Pipeline {
    gs_effect_t *effect{},*edgeEffect{};
    gs_texrender_t *keyed{},*edge[13]{},*finish{};
    Tuning t;
    void param_float(const char *name,float val) {gs_effect_set_float(gs_effect_get_param_by_name(effect,name),val);}
    void param_bool(const char *name,bool val) {gs_effect_set_bool(gs_effect_get_param_by_name(effect,name),val);}
    gs_texture_t *render_edges(gs_texture_t *src,gs_texture_t *key,gs_texture_t *reference,uint32_t w,uint32_t h) {
        auto *e=edgeEffect;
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
            if(!edge[i])edge[i]=gs_texrender_create(i==12?GS_RGBA32F:GS_R32F,GS_ZS_NONE);
            if(!edge[i])return nullptr;
            gs_texrender_reset(edge[i]);if(!gs_texrender_begin(edge[i],w,h))return nullptr;
            const bool srgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(i==12);
            gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
            vec4 zero{};gs_clear(GS_CLEAR_COLOR,&zero,0,0);gs_ortho(0,float(w),0,float(h),-100,100);
            for(int t=0;t<4;t++) {
                const int idx=passes[i].inputs[t];
                gs_texture_t *texture=idx>=0?textures[idx]:idx==-1?src:idx==-2?reference:idx==-3?key:nullptr;
                auto *p=gs_effect_get_param_by_name(e,textureNames[t]);
                if(i==12&&t==0)gs_effect_set_texture_srgb(p,texture);else gs_effect_set_texture(p,texture);
            }
            vec2 step;vec2_set(&step,passes[i].axis==1?1.f/w:0,passes[i].axis==2?1.f/h:0);
            gs_effect_set_vec2(gs_effect_get_param_by_name(e,"texelStep"),&step);
            gs_effect_set_float(gs_effect_get_param_by_name(e,"redWeight"),t.edgeRed);
            gs_effect_set_float(gs_effect_get_param_by_name(e,"gbWeight"),t.edgeOther);
            gs_effect_set_float(gs_effect_get_param_by_name(e,"clipMin"),t.edgeBlack);
            gs_effect_set_float(gs_effect_get_param_by_name(e,"clipMax"),t.edgeWhite);
            uint32_t bits=0x41186186;float value;std::memcpy(&value,&bits,sizeof(value));
            gs_effect_set_float(gs_effect_get_param_by_name(e,"val"),value);
            gs_effect_set_bool(gs_effect_get_param_by_name(e,"isGreen"),t.green);
            gs_effect_set_bool(gs_effect_get_param_by_name(e,"doUnpremulti"),t.edgeUnpremulti);
            bool drawn=false;
            while(gs_effect_loop(e,passes[i].technique)){gs_draw_sprite(key,0,w,h);drawn=true;}
            gs_blend_state_pop();gs_enable_framebuffer_srgb(srgb);gs_texrender_end(edge[i]);
            textures[i]=gs_texrender_get_texture(edge[i]);
            if(!drawn||!textures[i])return nullptr;
        }
        return textures[12];
    }


public:
    Pipeline(const char *corePath,const char *edgePath)
        :effect(load_effect(corePath)),edgeEffect(load_effect(edgePath)),
         keyed(gs_texrender_create(GS_RGBA32F,GS_ZS_NONE)) {}
    Pipeline(const Pipeline&)=delete;
    Pipeline& operator=(const Pipeline&)=delete;
    ~Pipeline(){
        for(auto *t:edge)if(t)gs_texrender_destroy(t);
        if(keyed)gs_texrender_destroy(keyed);
        if(finish)gs_texrender_destroy(finish);
        if(effect)gs_effect_destroy(effect);
        if(edgeEffect)gs_effect_destroy(edgeEffect);
    }
    // Borrowed final RGBA texture is valid until the next call or destruction.
    gs_texture_t *run(gs_texture_t *image,gs_texture_t *denoised,gs_texture_t *reference,const Tuning &controls={}) {
        t=controls;
        constexpr auto w=W,h=H;
        if(!effect||!keyed||!image||!denoised||!reference||!(t.white>t.black))return nullptr;
        gs_texrender_reset(keyed);
        if(!gs_texrender_begin(keyed,w,h))return nullptr;
        const bool oldSrgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(false);
        gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
        vec4 zero{};gs_clear(GS_CLEAR_COLOR,&zero,0,0);gs_ortho(0,float(w),0,float(h),-100,100);
        param_float("redWeight",t.red);param_float("blueGreenWeight",t.other);
        param_float("clipMin",t.black);param_float("clipMax",t.white);
        param_bool("spillEnable",t.spill);param_bool("screenIsGreen",t.green);
        param_bool("enable_ss",t.subtract);param_bool("spillAlphaCtrlLevel",t.protectOpaque);
        param_float("spill_red_weight",t.spillRed);param_float("spill_blue_weight",t.spillOther);
        param_float("constants",t.neutral);param_float("saturation",t.saturation);
        param_float("gamma",t.gamma);param_float("gain",t.gain);
        vec2 texel;vec2_set(&texel,1.f/w,1.f/h);
        gs_effect_set_vec2(gs_effect_get_param_by_name(effect,"texelSize"),&texel);
        vec3 rgbScale;vec3_set(&rgbScale,t.multiply[0],t.multiply[1],t.multiply[2]);
        gs_effect_set_vec3(gs_effect_get_param_by_name(effect,"multiply"),&rgbScale);
        gs_effect_set_texture(gs_effect_get_param_by_name(effect,"image"),image);
        gs_effect_set_texture(gs_effect_get_param_by_name(effect,"denoised_tex"),denoised);
        gs_effect_set_texture(gs_effect_get_param_by_name(effect,"refImage"),reference);
        bool drawn=false;
        while(gs_effect_loop(effect,"Draw")){gs_draw_sprite(image,0,w,h);drawn=true;}
        gs_blend_state_pop();gs_enable_framebuffer_srgb(oldSrgb);gs_texrender_end(keyed);
        auto *core=gs_texrender_get_texture(keyed);
        if(!drawn||!core)return nullptr;
        auto *result=t.edges&&edgeEffect&&t.edgeWhite>t.edgeBlack?render_edges(image,core,reference,w,h):core;
        if(!result)result=core;
        if(!t.protection()&&t.fine<=0&&t.solid<=0)return result;
        if(!finish)finish=gs_texrender_create(GS_RGBA32F,GS_ZS_NONE);
        if(!finish)return result;
        gs_texrender_reset(finish);if(!gs_texrender_begin(finish,w,h))return result;
        const bool linear=gs_set_linear_srgb(true),srgb=gs_framebuffer_srgb_enabled();
        gs_enable_framebuffer_srgb(true);
        gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
        vec4 color{};gs_clear(GS_CLEAR_COLOR,&color,0,0);
        gs_ortho(0,float(w),0,float(h),-100,100);
        auto param=[&](const char *name){return gs_effect_get_param_by_name(effect,name);};
        vec4 horiz,vert;
        const auto &l=t.lines;
        vec4_set(&horiz,l[0],l[1],l[2],l[3]);vec4_set(&vert,l[4],l[5],l[6],l[7]);
        gs_effect_set_vec4(param("protectHorizontal"),&horiz);gs_effect_set_vec4(param("protectVertical"),&vert);
        param_bool("useProtection",t.protection());param_bool("recoverGreenStrands",t.green);
        param_float("protectFeather",t.feather);param_float("fineDetail",t.fine);
        param_float("solidColorStrength",t.solid);param_float("plateGain",t.referenceGain);
        vec2 step,weights;vec2_set(&step,1.f/w,1.f/h);vec2_set(&weights,t.red,t.other);
        gs_effect_set_vec2(param("strandTexel"),&step);gs_effect_set_vec2(param("strandWeights"),&weights);
        gs_effect_set_texture_srgb(param("protectedKeyed"),result);gs_effect_set_texture_srgb(param("protectedRaw"),image);
        gs_effect_set_texture(param("strandCore"),core);gs_effect_set_texture(param("refImage"),reference);
        bool ok=false;
        while(gs_effect_loop(effect,"DrawProtected")){gs_draw_sprite(result,0,w,h);ok=true;}
        gs_blend_state_pop();gs_enable_framebuffer_srgb(srgb);gs_set_linear_srgb(linear);gs_texrender_end(finish);
        return ok?gs_texrender_get_texture(finish):result;
    }
};
} // namespace cyanmirror::classic_filter

