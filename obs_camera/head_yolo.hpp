#pragma once
#include "head_tracking.hpp"
#include "vendor/onnxruntime/onnxruntime_c_api.h"
#include <windows.h>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

namespace cyanmirror::head_yolo {
using head_tracking::Box;
inline constexpr unsigned W=180,H=320,Side=320,Anchors=2100;
using Path=std::filesystem::path;

class Detector {
    HMODULE module=nullptr;
    const OrtApi *api=nullptr;
    OrtEnv *env=nullptr;
    OrtSession *model=nullptr;
    OrtMemoryInfo *memory=nullptr;
    std::vector<float> input=std::vector<float>(3*Side*Side);
    void check(OrtStatus *status) const {
        if(!status)return;
        const std::string text=api->GetErrorMessage(status);
        api->ReleaseStatus(status);
        throw std::runtime_error(text);
    }
    void close() {
        if(memory)api->ReleaseMemoryInfo(memory);
        if(model)api->ReleaseSession(model);
        if(env)api->ReleaseEnv(env);
        if(module)FreeLibrary(module);
    }
public:
    explicit Detector(const Path &dir) {
        try{
            module=LoadLibraryExW((dir/L"onnxruntime.dll").c_str(),nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if(!module)throw std::runtime_error("Local ONNX Runtime DLL did not load");
            const auto get=reinterpret_cast<const OrtApiBase *(ORT_API_CALL*)()>(GetProcAddress(module,"OrtGetApiBase"));
            if(!get||!(api=get()->GetApi(ORT_API_VERSION)))throw std::runtime_error("ONNX Runtime API version mismatch");
            check(api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,"KeyWeave head",&env));
            OrtSessionOptions *options=nullptr;
            check(api->CreateSessionOptions(&options));
            const auto release=[&](OrtSessionOptions *p){api->ReleaseSessionOptions(p);};
            const std::unique_ptr<OrtSessionOptions,decltype(release)> own(options,release);
            check(api->SetIntraOpNumThreads(options,3));
            check(api->SetInterOpNumThreads(options,1));
            check(api->SetSessionGraphOptimizationLevel(options,ORT_ENABLE_ALL));
            check(api->CreateSession(env,(dir/L"11n-head-320.onnx").c_str(),options,&model));
            check(api->CreateCpuMemoryInfo(OrtArenaAllocator,OrtMemTypeDefault,&memory));
        }catch(...){close();throw;}
    }
    ~Detector(){close();}
    Detector(const Detector&)=delete;
    Detector& operator=(const Detector&)=delete;
    std::optional<Box> detect(const std::vector<uint8_t> &rgb,const std::optional<Box> &previous){
        if(rgb.size()!=size_t(W)*H*3)throw std::runtime_error("Invalid head RGB guide size");
        constexpr float pad=114.f/255.f;
        std::fill(input.begin(),input.end(),pad);
        for(size_t y=0;y<H;++y)for(size_t x=0;x<W;++x){
            const auto src=(y*W+x)*3,dst=y*Side+x+(Side-W)/2;
            for(size_t c=0;c<3;++c)input[c*Side*Side+dst]=rgb[src+c]/255.f;
        }
        constexpr int64_t shape[]{1,3,Side,Side};
        OrtValue *v=nullptr,*prediction=nullptr;
        check(api->CreateTensorWithDataAsOrtValue(memory,input.data(),input.size()*sizeof(float),
            shape,4,ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,&v));
        const auto release=[&](OrtValue *p){api->ReleaseValue(p);};
        const std::unique_ptr<OrtValue,decltype(release)> given(v,release);
        const OrtValue *args[]{v};
        const char *names[]{"image"},*outputs[]{"detections"};
        check(api->Run(model,nullptr,names,args,1,outputs,1,&prediction));
        const std::unique_ptr<OrtValue,decltype(release)> result(prediction,release);
        OrtTensorTypeAndShapeInfo *dims=nullptr;
        check(api->GetTensorTypeAndShape(prediction,&dims));
        const auto releaseDims=[&](OrtTensorTypeAndShapeInfo *p){api->ReleaseTensorTypeAndShapeInfo(p);};
        const std::unique_ptr<OrtTensorTypeAndShapeInfo,decltype(releaseDims)> shapeInfo(dims,releaseDims);
        size_t count=0,ndim=0;
        int64_t layout[3]{};
        ONNXTensorElementDataType type{};
        check(api->GetDimensionsCount(dims,&ndim));
        if(ndim!=3)throw std::runtime_error("Invalid head output rank");
        check(api->GetDimensions(dims,layout,3));
        check(api->GetTensorElementType(dims,&type));
        check(api->GetTensorShapeElementCount(dims,&count));
        if(layout[0]!=1||layout[1]!=5||layout[2]!=Anchors||count!=5*Anchors||type!=ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT)
            throw std::runtime_error("Invalid head model output layout");
        void *ptr=nullptr;check(api->GetTensorMutableData(prediction,&ptr));
        const auto *p=static_cast<const float*>(ptr);
        std::optional<Box> best;
        float scoreBest=0;
        for(size_t i=0;i<Anchors;++i){
            const float conf=p[4*Anchors+i];
            if(!std::isfinite(conf)||conf<.35f)continue;
            const Box b{(p[i]-float(Side-W)/2)/W,p[Anchors+i]/H,p[2*Anchors+i]/(2*W),p[3*Anchors+i]/(2*H)};
            if(!(b[0]>=0&&b[0]<=1&&b[1]>=0&&b[1]<=1&&b[2]>.008f&&b[2]<.65f&&b[3]>.008f&&b[3]<.65f))continue;
            const float dx=previous?b[0]-(*previous)[0]:0.f,dy=previous?b[1]-(*previous)[1]:0.f;
            const float score=conf/(1+8*(dx*dx+dy*dy));
            if(score>scoreBest){scoreBest=score;best=b;}
        }
        return best;
    }
};

inline std::vector<uint8_t> grayscale(const std::vector<uint8_t>& bgr) {
    using namespace head_tracking;
    std::vector<uint8_t> gray(Width*Height);
    for(size_t y=0;y<Height;++y)for(size_t x=0;x<Width;++x){
        const auto i=((y*H/Height)*W+x*W/Width)*3;
        gray[y*Width+x]=uint8_t((77*bgr[i]+150*bgr[i+1]+29*bgr[i+2]+128)>>8);
    }
    return gray;
}
struct Found {std::optional<Box> yolo,legacy;};
struct Padding {
    // Medians fitted from 293 paired frontal / tilted frames from the three
    // test clips. Frontal anchor refresh adapts to camera and subject.
    float left=.20f,right=.208f,up=.365f,down=.144f;
    bool anchored=false;
    void fit(const Box &b,const Box &a) {
        if(std::abs(b[0]-a[0])>b[2]*1.15f||std::abs(b[1]-a[1])>b[3]*.85f||
           a[2]/b[2]<.65f||a[2]/b[2]>2.4f||a[3]/b[3]<.65f||a[3]/b[3]>2.4f)return;
        const auto adjust=[&](float &n,float value){
            value=std::clamp(value,0.f,.80f);n=anchored?n*.68f+value*.32f:value;
        };
        adjust(left,(a[2]-b[2]+b[0]-a[0])/(2*b[2]));
        adjust(right,(a[2]-b[2]+a[0]-b[0])/(2*b[2]));
        adjust(up,(a[3]-b[3]+b[1]-a[1])/(2*b[3]));
        adjust(down,(a[3]-b[3]+a[1]-b[1])/(2*b[3]));
        anchored=true;
    }
    Box expanded(Box b) const {
        b[0]+=b[2]*(right-left); b[1]+=b[3]*(down-up);
        b[2]*=1.f+left+right; b[3]*=1.f+up+down;
        return b;
    }
};
inline Box extra(Box b,float lateral,float top,float lower) {
    b[2]*=1.f+lateral; b[1]+=b[3]*(lower-top); b[3]*=1.f+lower+top;
    return b;
}
}
