#pragma once
#include <obs.h>
#include <graphics/vec2.h>
#include <graphics/vec3.h>
#include <graphics/vec4.h>
#include <cstring>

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

// Classic green profile sampled at the original filter's core and edge entry.
// Shared with the offline replay so verification exercises the shipped passes.
class Pipeline {
    gs_effect_t *effect{},*edgeEffect{};
    gs_texrender_t *keyed{},*edge[13]{};
    static constexpr bool green=true,spill=true,subtract=true,protectOpaque=false,edgeUnpremulti=false;
    static constexpr float red=.7f,other=.7f,black=.05f,white=.95f;
    static constexpr float spillRed=.65f,spillOther=.5f,neutral=.3f,saturation=2,gamma=3,gain=2;
    static constexpr float multiply[3]={1,1,1};
    static constexpr float edgeRed=.75f,edgeOther=.75f,edgeBlack=.4f,edgeWhite=.65f;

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
            gs_effect_set_float(gs_effect_get_param_by_name(e,"redWeight"),edgeRed);
            gs_effect_set_float(gs_effect_get_param_by_name(e,"gbWeight"),edgeOther);
            gs_effect_set_float(gs_effect_get_param_by_name(e,"clipMin"),edgeBlack);
            gs_effect_set_float(gs_effect_get_param_by_name(e,"clipMax"),edgeWhite);
            uint32_t bits=0x41186186;float value;std::memcpy(&value,&bits,sizeof(value));
            gs_effect_set_float(gs_effect_get_param_by_name(e,"val"),value);
            gs_effect_set_bool(gs_effect_get_param_by_name(e,"isGreen"),green);
            gs_effect_set_bool(gs_effect_get_param_by_name(e,"doUnpremulti"),edgeUnpremulti);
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
        if(effect)gs_effect_destroy(effect);
        if(edgeEffect)gs_effect_destroy(edgeEffect);
    }
    // Borrowed final RGBA texture is valid until the next call or destruction.
    gs_texture_t *run(gs_texture_t *image,gs_texture_t *denoised,gs_texture_t *reference) {
        constexpr auto w=W,h=H;
        if(!effect||!edgeEffect||!keyed||!image||!denoised||!reference)return nullptr;
        gs_texrender_reset(keyed);
        if(!gs_texrender_begin(keyed,w,h))return nullptr;
        const bool oldSrgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(false);
        gs_blend_state_push();gs_blend_function(GS_BLEND_ONE,GS_BLEND_ZERO);
        vec4 zero{};gs_clear(GS_CLEAR_COLOR,&zero,0,0);gs_ortho(0,float(w),0,float(h),-100,100);
        param_float("redWeight",red);param_float("blueGreenWeight",other);
        param_float("clipMin",black);param_float("clipMax",white);
        param_bool("spillEnable",spill);param_bool("screenIsGreen",green);
        param_bool("enable_ss",subtract);param_bool("spillAlphaCtrlLevel",protectOpaque);
        param_float("spill_red_weight",spillRed);param_float("spill_blue_weight",spillOther);
        param_float("constants",neutral);param_float("saturation",saturation);
        param_float("gamma",gamma);param_float("gain",gain);
        vec2 texel;vec2_set(&texel,1.f/w,1.f/h);
        gs_effect_set_vec2(gs_effect_get_param_by_name(effect,"texelSize"),&texel);
        vec3 rgbScale;vec3_set(&rgbScale,multiply[0],multiply[1],multiply[2]);
        gs_effect_set_vec3(gs_effect_get_param_by_name(effect,"multiply"),&rgbScale);
        gs_effect_set_texture(gs_effect_get_param_by_name(effect,"image"),image);
        gs_effect_set_texture(gs_effect_get_param_by_name(effect,"denoised_tex"),denoised);
        gs_effect_set_texture(gs_effect_get_param_by_name(effect,"refImage"),reference);
        bool drawn=false;
        while(gs_effect_loop(effect,"Draw")){gs_draw_sprite(image,0,w,h);drawn=true;}
        gs_blend_state_pop();gs_enable_framebuffer_srgb(oldSrgb);gs_texrender_end(keyed);
        auto *core=gs_texrender_get_texture(keyed);
        return drawn&&core?render_edges(image,core,reference,w,h):nullptr;
    }
};
} // namespace cyanmirror::classic_filter

