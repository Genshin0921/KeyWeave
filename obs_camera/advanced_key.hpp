#pragma once
#include <string>
#include <obs.hpp>
#include <vector>
#include <array>
#include <cmath>
#include <algorithm>

namespace cyanmirror::advanced_key {
inline constexpr const char *Setting="professional_advanced";
inline constexpr size_t MaxVertices=24;
enum class Panel { Color, Local, Head };
using Pt=std::array<float,2>;
struct ColorSlot { bool on=false,limited=false; unsigned rgb=0x00b49d; float tolerance=.085f,softness=.07f; };
struct KeyTune { float red=.5f,blue=.5f,low=0.f,high=1.f; int feather=11; };
struct Settings {
    std::array<ColorSlot,3> colors{};
    bool local=false,head=false,headBox=false,headMask=false,localMask=false,headSpill=false,keepEdge=false;
    KeyTune localKey,headKey;
    int headSide=10,headTop=0,headBottom=0;
    std::vector<Pt> vertices;
    bool active()const{return local||head||std::any_of(colors.begin(),colors.end(),[](const ColorSlot &s){return s.on;});}
};
inline Settings parse(const std::string &json) {
    Settings s;
    OBSDataAutoRelease d=obs_data_create_from_json(json.empty()?"{}":json.c_str());
    if(!d)return s;
    auto val=[](obs_data_t *obj,const char *k,float def,float min,float max){
        if(!obj||!obs_data_has_user_value(obj,k))return def;
        const auto n=obs_data_get_double(obj,k);
        return std::isfinite(n)?float(std::clamp(n,double(min),double(max))):def;
    };
    auto read_slot=[&](obs_data_t *obj,ColorSlot &c,bool legacy) {
        if(!obj)return;
        c.on=obs_data_get_bool(obj,legacy?"color":"on");c.limited=obs_data_get_bool(obj,legacy?"constrain":"limited");
        if(obs_data_has_user_value(obj,"rgb"))c.rgb=unsigned(obs_data_get_int(obj,"rgb"))&0xffffff;
        c.tolerance=val(obj,"tolerance",c.tolerance,.005f,.25f);
        c.softness=val(obj,"softness",c.softness,.005f,.25f);
    };
    OBSDataArrayAutoRelease colors=obs_data_get_array(d,"colors");
    if(colors){for(size_t i=0;i<std::min(s.colors.size(),obs_data_array_count(colors));++i){
        OBSDataAutoRelease slot=obs_data_array_item(colors,i);read_slot(slot,s.colors[i],false);
    }}else read_slot(d,s.colors[0],true);
    s.local=obs_data_get_bool(d,"local");s.head=obs_data_get_bool(d,"head");
    s.headBox=obs_data_get_bool(d,"headBox")||obs_data_get_bool(d,"debug");
    s.headMask=obs_data_get_bool(d,"headMask");s.localMask=obs_data_get_bool(d,"localMask");
    s.headSpill=obs_data_get_bool(d,"headSpillOn");s.keepEdge=obs_data_get_bool(d,"keepEdge");
    auto read_key=[&](const char *k,KeyTune &t){
        OBSDataAutoRelease tune=obs_data_get_obj(d,k);
        t.red=val(tune,"red",.5f,0.f,1.f);t.blue=val(tune,"blue",.5f,0.f,1.f);
        t.low=val(tune,"low",0.f,0.f,.99f);t.high=val(tune,"high",1.f,t.low+.005f,1.f);
        t.feather=int(std::round(val(tune,"feather",11.f,0.f,120.f)));
    };
    read_key("localKey",s.localKey);read_key("headKey",s.headKey);
    s.headSide=int(std::round(val(d,"headSide",10,0,100)));
    s.headTop=int(std::round(val(d,"headTop",0,0,100)));s.headBottom=int(std::round(val(d,"headBottom",0,0,100)));
    OBSDataArrayAutoRelease arr=obs_data_get_array(d,"vertices");
    if(arr)for(size_t i=0;i<std::min(MaxVertices,obs_data_array_count(arr));++i){
        OBSDataAutoRelease pt=obs_data_array_item(arr,i);
        const auto x=obs_data_get_double(pt,"x"),y=obs_data_get_double(pt,"y");
        if(std::isfinite(x)&&std::isfinite(y))s.vertices.push_back({float(std::clamp(x,0.,1.)),float(std::clamp(y,0.,1.))});
    }
    return s;
}
inline std::string serialize(const Settings &s) {
    OBSDataAutoRelease d=obs_data_create();
    obs_data_set_bool(d,"local",s.local);obs_data_set_bool(d,"head",s.head);
    obs_data_set_bool(d,"headBox",s.headBox);obs_data_set_bool(d,"headMask",s.headMask);
    obs_data_set_bool(d,"localMask",s.localMask);obs_data_set_bool(d,"headSpillOn",s.headSpill);
    obs_data_set_bool(d,"keepEdge",s.keepEdge);
    OBSDataArrayAutoRelease colors=obs_data_array_create();
    for(const auto &c:s.colors){
        OBSDataAutoRelease slot=obs_data_create();
        obs_data_set_bool(slot,"on",c.on);obs_data_set_bool(slot,"limited",c.limited);
        obs_data_set_int(slot,"rgb",c.rgb);obs_data_set_double(slot,"tolerance",c.tolerance);
        obs_data_set_double(slot,"softness",c.softness);obs_data_array_push_back(colors,slot);
    }
    obs_data_set_array(d,"colors",colors);
    auto key=[&](const char *name,const KeyTune &t){
        OBSDataAutoRelease tune=obs_data_create();
        obs_data_set_double(tune,"red",t.red);obs_data_set_double(tune,"blue",t.blue);
        obs_data_set_double(tune,"low",t.low);obs_data_set_double(tune,"high",t.high);
        obs_data_set_double(tune,"feather",t.feather);obs_data_set_obj(d,name,tune);
    };
    key("localKey",s.localKey);key("headKey",s.headKey);
    obs_data_set_int(d,"headSide",s.headSide);obs_data_set_int(d,"headTop",s.headTop);
    obs_data_set_int(d,"headBottom",s.headBottom);
    OBSDataArrayAutoRelease arr=obs_data_array_create();
    for(const auto &p:s.vertices){
        OBSDataAutoRelease pt=obs_data_create();obs_data_set_double(pt,"x",p[0]);obs_data_set_double(pt,"y",p[1]);
        obs_data_array_push_back(arr,pt);
    }
    obs_data_set_array(d,"vertices",arr);
    return obs_data_get_json(d);
}
inline float linear(unsigned x){
    const auto s=float(x&255)/255.f;
    return s<=.04045f?s/12.92f:std::pow((s+.055f)/1.055f,2.4f);
}
}
