#pragma once
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>
#include "calibration_transfer_lut.h"

// Camera and filter use the same linear reference format as one-shot calibration.
namespace keyweave_reference {
inline bool image(const std::filesystem::path &p) {
    auto ext=p.extension().wstring();
    std::transform(ext.begin(),ext.end(),ext.begin(),[](wchar_t c){return wchar_t(std::towlower(c));});
    return ext==L".png"||ext==L".jpg"||ext==L".jpeg";
}
inline void require(HRESULT hr,const char *message) {
    if(FAILED(hr))throw std::runtime_error(message);
}
struct Apartment {
    HRESULT hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    Apartment(){if(hr!=RPC_E_CHANGED_MODE)require(hr,"无法初始化图片解码器。");}
    ~Apartment(){if(SUCCEEDED(hr))CoUninitialize();}
};
struct Plate {
    unsigned width{},height{};
    std::vector<float> pixels;
};
inline Plate read(const std::filesystem::path &path,unsigned w,unsigned h,bool decode=true) {
    const auto count=uint64_t(w)*h*4;
    if(!w||!h||w>8192||h>8192||count>64'000'000)
        throw std::runtime_error("参考图分辨率不受支持。");
    if(!image(path)) {
        std::ifstream file(path,std::ios::binary|std::ios::ate);
        if(!file||file.tellg()!=std::streamoff(count*sizeof(float)))
            throw std::runtime_error("参考图文件打不开，或 RGBA32F 文件大小与所选分辨率不符。");
        if(!decode)return {w,h,{}};
        Plate plate{w,h,std::vector<float>(size_t(count))};
        file.seekg(0);
        if(!file.read(reinterpret_cast<char*>(plate.pixels.data()),std::streamsize(count*sizeof(float)))||
           !std::all_of(plate.pixels.begin(),plate.pixels.end(),[](float v){return std::isfinite(v);}))
            throw std::runtime_error("参考图读取失败，或包含无效数值。");
        return plate;
    }
    using Microsoft::WRL::ComPtr;
    Apartment com;
    ComPtr<IWICImagingFactory> factory;
    require(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(factory.GetAddressOf())),"无法创建图片解码器。");
    ComPtr<IWICBitmapDecoder> decoder;
    require(factory->CreateDecoderFromFilename(path.c_str(),nullptr,GENERIC_READ,WICDecodeMetadataCacheOnDemand,&decoder),"打不开 PNG 或 JPEG 参考图。");
    GUID container{};
    require(decoder->GetContainerFormat(&container),"无法读取图片格式。");
    if(container!=GUID_ContainerFormatPng&&container!=GUID_ContainerFormatJpeg)
        throw std::runtime_error("图片内容不是 PNG 或 JPEG。");
    ComPtr<IWICBitmapFrameDecode> frame;
    require(decoder->GetFrame(0,&frame),"无法读取图片。");
    UINT x=0,y=0;
    require(frame->GetSize(&x,&y),"无法读取图片分辨率。");
    if(x!=w||y!=h)throw std::runtime_error("图片尺寸必须与输入分辨率一致，不自动拉伸。");
    if(!decode)return {x,y,{}};
    ComPtr<IWICFormatConverter> rgba;
    require(factory->CreateFormatConverter(&rgba),"无法创建颜色转换器。");
    require(rgba->Initialize(frame.Get(),GUID_WICPixelFormat32bppRGBA,WICBitmapDitherTypeNone,nullptr,0.0,WICBitmapPaletteTypeCustom),"不支持这种图片像素格式。");
    std::vector<BYTE> bytes(static_cast<size_t>(count));
    require(rgba->CopyPixels(nullptr,w*4,static_cast<UINT>(count),bytes.data()),"读取图片像素失败。");
    float lut[256]; std::memcpy(lut,empty_calibration::rgb_transfer_bits,sizeof(lut));
    Plate plate{x,y,std::vector<float>(size_t(count))};
    for(size_t i=0;i<bytes.size();i+=4) {
        if(bytes[i+3]!=255)throw std::runtime_error("参考图必须完全不透明，请导出不带透明区域的图片。");
        for(int c=0;c<3;++c)plate.pixels[i+c]=lut[bytes[i+c]];
        plate.pixels[i+3]=1.f;
    }
    return plate;
}
}
