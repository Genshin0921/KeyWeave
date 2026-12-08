#pragma once
#include <obs-module.h>
namespace keyweave_schema {
inline void defaults(obs_data_t *s) {
    obs_data_set_default_bool(s,"key_enabled",true);
    obs_data_set_default_bool(s,"protect_region",false);
    obs_data_set_default_double(s,"protect_left",6);
    obs_data_set_default_double(s,"protect_top",63);
    obs_data_set_default_double(s,"protect_right",53);
    obs_data_set_default_double(s,"protect_bottom",80);
    obs_data_set_default_double(s,"protect_feather",.2);
    obs_data_set_default_double(s,"protect_tl",63);obs_data_set_default_double(s,"protect_tr",63);
    obs_data_set_default_double(s,"protect_bl",80);obs_data_set_default_double(s,"protect_br",80);
    obs_data_set_default_double(s,"protect_lt",6);obs_data_set_default_double(s,"protect_lb",6);
    obs_data_set_default_double(s,"protect_rt",53);obs_data_set_default_double(s,"protect_rb",53);
    obs_data_set_default_int(s,"reference_width",1080);obs_data_set_default_int(s,"reference_height",1920);
    obs_data_set_default_double(s,"reference_gain",.9);obs_data_set_default_double(s,"red_weight",1.0);
    obs_data_set_default_double(s,"other_weight",1.0);obs_data_set_default_double(s,"clip_black",.05);
    obs_data_set_default_double(s,"clip_white",.95);
    // Exact observed runtime parameters, not a guess from UI label values.
    obs_data_set_default_double(s,"spill_red_weight",.65);obs_data_set_default_double(s,"spill_blue_weight",.5);
    obs_data_set_default_double(s,"constants",.3);obs_data_set_default_double(s,"saturation",2);
    obs_data_set_default_double(s,"gamma",3);obs_data_set_default_double(s,"gain",2);
    obs_data_set_default_double(s,"multiply_red",1);obs_data_set_default_double(s,"multiply_green",1);
    obs_data_set_default_double(s,"multiply_blue",1);
    obs_data_set_default_bool(s,"enable_ss",true);obs_data_set_default_bool(s,"spillAlphaCtrlLevel",false);
    obs_data_set_default_double(s,"edge_fine_detail",.85);
    obs_data_set_default_double(s,"solid_color_strength",1.0);
    obs_data_set_default_bool(s,"edge_enabled",true);obs_data_set_default_bool(s,"edge_unpremultiply",false);
    obs_data_set_default_double(s,"edge_red_weight",.75);obs_data_set_default_double(s,"edge_other_weight",.75);
    obs_data_set_default_double(s,"edge_clip_black",.4);obs_data_set_default_double(s,"edge_clip_white",.65);
    obs_data_set_default_bool(s,"denoise_enabled",true);
    obs_data_set_default_bool(s,"disable_spill",false);
    obs_data_set_default_bool(s,"blue_screen",false);
}
inline void add_common(obs_properties_t *p,const char *referenceKey="reference_f32",bool showLineEndpoints=false) {
    obs_properties_add_bool(p,"denoise_enabled","启用 GPU 时域降噪");
    obs_properties_add_path(p,referenceKey,"导入参考图（优先使用）",OBS_PATH_FILE,"参考图文件 (*.png *.jpg *.jpeg *.data *.raw *.rgba32f);;所有文件 (*.*)",nullptr);
    obs_properties_add_int(p,"reference_width","参考图宽度",1,8192,1);
    obs_properties_add_int(p,"reference_height","参考图高度",1,8192,1);
    obs_properties_add_float(p,"reference_gain","参考图 RGB 增益",0,2,.01);
    obs_properties_add_float(p,"red_weight","红色通道权重",0,1,.01);
    obs_properties_add_float(p,"other_weight","蓝色／绿色通道权重",0,1,.01);
    obs_properties_add_float(p,"clip_black","遮罩黑点",0,1,.01);
    obs_properties_add_float(p,"clip_white","遮罩白点",0,1,.01);
    auto *blue=obs_properties_add_bool(p,"blue_screen","蓝幕（旧设置）");
    obs_property_set_visible(blue,false);
    obs_properties_add_bool(p,"disable_spill","关闭溢色抑制");
    obs_properties_add_float(p,"spill_red_weight","溢色红色权重",0,1,.01);
    obs_properties_add_float(p,"spill_blue_weight","溢色蓝色／绿色权重",0,1,.01);
    obs_properties_add_float(p,"constants","溢色中和量",0,2,.01);
    obs_properties_add_float(p,"saturation","溢色饱和度",0,4,.01);
    obs_properties_add_float(p,"gamma","溢色伽马",.01,8,.01);
    obs_properties_add_float(p,"gain","溢色增益",0,8,.01);
    obs_properties_add_float(p,"multiply_red","红色通道倍率",0,4,.01);
    obs_properties_add_float(p,"multiply_green","绿色通道倍率",0,4,.01);
    obs_properties_add_float(p,"multiply_blue","蓝色通道倍率",0,4,.01);
    obs_properties_add_bool(p,"enable_ss","减去参考图 RGB");
    obs_properties_add_bool(p,"spillAlphaCtrlLevel","保护完全不透明区域的颜色");
    auto *solidColor=obs_properties_add_float(p,"solid_color_strength","不透明前景保色",0,1,.05);
    obs_property_set_long_description(solidColor,"只还原能明确与绿幕区分的饱和实色；设为 0 回到 1.3.3。");
    obs_properties_add_bool(p,"edge_enabled","启用边缘细化");
    auto *detail=obs_properties_add_float(p,"edge_fine_detail","发丝细节恢复",0,1,.05);
    obs_property_set_long_description(detail,"只补回轮廓附近有前景证据的细节。设为 0 回到上一版遮罩。");
    obs_properties_add_bool(p,"edge_unpremultiply","边缘去除预乘 Alpha");
    obs_properties_add_float(p,"edge_red_weight","边缘红色权重",0,1,.01);
    obs_properties_add_float(p,"edge_other_weight","边缘蓝色／绿色权重",0,1,.01);
    obs_properties_add_float(p,"edge_clip_black","边缘遮罩黑点",0,1,.01);
    obs_properties_add_float(p,"edge_clip_white","边缘遮罩白点",0,1,.01);
    obs_properties_add_bool(p,"key_enabled","启用抠像");
    obs_properties_add_bool(p,"protect_region","启用前景保护区");
    obs_properties_add_float(p,"protect_left","左边界（%）",0,100,.1);
    obs_properties_add_float(p,"protect_top","上边界（%）",0,100,.1);
    obs_properties_add_float(p,"protect_right","右边界（%）",0,100,.1);
    obs_properties_add_float(p,"protect_bottom","下边界（%）",0,100,.1);
    int index=0;
    for(const char *key:{"protect_tl","protect_tr","protect_bl","protect_br",
                         "protect_lt","protect_lb","protect_rt","protect_rb"}) {
        static constexpr const char *names[]={"上边·左端","上边·右端","下边·左端","下边·右端","左边·上端","左边·下端","右边·上端","右边·下端"};
        auto *pLine=obs_properties_add_float(p,key,names[index++],0,100,.1);
        obs_property_set_visible(pLine,showLineEndpoints);
    }
    obs_properties_add_float(p,"protect_feather","保护区内沿羽化（%）",0,5,.05);
}
}
