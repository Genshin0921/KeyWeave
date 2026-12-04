#define NOMINMAX
#include "obs_denoise_bridge.h"
#include "../gpu/denoise_gpu.h"
#include <graphics/vec4.h>
#include <util/bmem.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace {
void check(HRESULT hr,const char *what){if(FAILED(hr))throw std::runtime_error(std::string(what)+" HRESULT="+std::to_string(hr));}
struct ComputeState {
    ID3D11DeviceContext *context;
    ComPtr<ID3D11ComputeShader> shader;
    std::array<ComPtr<ID3D11ClassInstance>,256> instances;
    UINT instanceCount=256;
    ComPtr<ID3D11Buffer> cb;
    std::array<ComPtr<ID3D11ShaderResourceView>,3> cs;
    std::array<ComPtr<ID3D11UnorderedAccessView>,4> uav;
    std::array<ComPtr<ID3D11ShaderResourceView>,16> ps;
    std::array<ComPtr<ID3D11RenderTargetView>,8> renderTargets;
    ComPtr<ID3D11DepthStencilView> depthTarget;
    explicit ComputeState(ID3D11DeviceContext *c):context(c){
        ID3D11ClassInstance *rawInstances[256]{};
        context->CSGetShader(&shader,rawInstances,&instanceCount);
        for(UINT i=0;i<instanceCount;i++)instances[i].Attach(rawInstances[i]);
        context->CSGetConstantBuffers(0,1,&cb);
        ID3D11ShaderResourceView *rawCs[3]{},*rawPs[16]{};ID3D11UnorderedAccessView *rawUav[4]{};
        context->CSGetShaderResources(0,3,rawCs);context->CSGetUnorderedAccessViews(0,4,rawUav);
        context->PSGetShaderResources(0,16,rawPs);
        for(unsigned i=0;i<3;i++)cs[i].Attach(rawCs[i]);
        for(unsigned i=0;i<4;i++)uav[i].Attach(rawUav[i]);
        for(unsigned i=0;i<16;i++)ps[i].Attach(rawPs[i]);
        ID3D11RenderTargetView *rawTargets[8]{};
        context->OMGetRenderTargets(8,rawTargets,&depthTarget);
        for(unsigned i=0;i<8;i++)renderTargets[i].Attach(rawTargets[i]);
        // libobs defers OMSetRenderTargets until its next draw. texrender_end
        // only invalidates the cache, so Packed can still be bound as the native
        // RTV here. Unbind it before CS sampling or D3D11 silently nulls the SRV.
        context->OMSetRenderTargets(0,nullptr,nullptr);
        // Shared output planes may still be sampled by the previous reverse
        // pass. Restore native PS state afterwards so libobs's cache stays true.
        ID3D11ShaderResourceView *nullPs[16]{};context->PSSetShaderResources(0,16,nullPs);
        clear();
    }
    void clear(){ID3D11ShaderResourceView *s[3]{};ID3D11UnorderedAccessView *u[4]{};context->CSSetShaderResources(0,3,s);context->CSSetUnorderedAccessViews(0,4,u,nullptr);}
    ~ComputeState(){
        clear();
        ID3D11ClassInstance *ci[256]{};for(UINT i=0;i<instanceCount;i++)ci[i]=instances[i].Get();
        context->CSSetShader(shader.Get(),ci,instanceCount);
        ID3D11Buffer *b=cb.Get();context->CSSetConstantBuffers(0,1,&b);
        ID3D11ShaderResourceView *s[3]{},*p[16]{};ID3D11UnorderedAccessView *u[4]{};
        for(unsigned i=0;i<3;i++)s[i]=cs[i].Get();for(unsigned i=0;i<4;i++)u[i]=uav[i].Get();for(unsigned i=0;i<16;i++)p[i]=ps[i].Get();
        context->CSSetShaderResources(0,3,s);context->CSSetUnorderedAccessViews(0,4,u,nullptr);context->PSSetShaderResources(0,16,p);
        ID3D11RenderTargetView *rt[8]{};for(unsigned i=0;i<8;i++)rt[i]=renderTargets[i].Get();
        context->OMSetRenderTargets(8,rt,depthTarget.Get());
    }
};
gs_effect_t *effect(const std::filesystem::path& path){
    char *error=nullptr;auto *e=gs_effect_create_from_file(path.u8string().c_str(),&error);
    std::string message=error?error:"effect create failed";bfree(error);
    if(!e)throw std::runtime_error(message);return e;
}
}

struct ObsClassicDenoiseBridge::Impl {
    unsigned width,height,pixels;
    unsigned long long frames=0;
    bool initialized=false;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Buffer> planar,dimensions;
    ComPtr<ID3D11ShaderResourceView> planarSrv;
    ComPtr<ID3D11UnorderedAccessView> planarUav;
    ComPtr<ID3D11ComputeShader> unpack,toPlanes;
    std::array<ComPtr<ID3D11Texture2D>,3> nativePlanes;
    std::array<ComPtr<ID3D11UnorderedAccessView>,3> planeUav;
    gs_texture_t *planes[3]{};
    gs_texrender_t *packed{},*reversed{};
    gs_effect_t *packEffect{},*reverseEffect{};
    std::unique_ptr<ClassicDenoiseGpu> filter;
    Impl(unsigned w,unsigned h):width(w),height(h),pixels(w*h){}
    ~Impl(){for(auto *p:planes)gs_texture_destroy(p);gs_texrender_destroy(packed);gs_texrender_destroy(reversed);gs_effect_destroy(packEffect);gs_effect_destroy(reverseEffect);}
    ComPtr<ID3D11ComputeShader> compile(const std::filesystem::path& path,const char *entry){
        ComPtr<ID3DBlob> code,error;
        auto hr=D3DCompileFromFile(path.c_str(),nullptr,D3D_COMPILE_STANDARD_FILE_INCLUDE,entry,"cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3|D3DCOMPILE_IEEE_STRICTNESS,0,&code,&error);
        if(FAILED(hr))throw std::runtime_error(error?std::string(static_cast<char*>(error->GetBufferPointer()),error->GetBufferSize()):"bridge shader compile failed");
        ComPtr<ID3D11ComputeShader> s;check(device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&s),"Create bridge shader");return s;
    }
    void init(const std::filesystem::path& dir){
        device=static_cast<ID3D11Device*>(gs_get_device_obj());
        if(!device)throw std::runtime_error("OBS D3D11 device unavailable");
        device->GetImmediateContext(&context);
        std::ifstream f(dir/"denoise-lut-2-2-6.i32",std::ios::binary|std::ios::ate);
        constexpr unsigned n=4*131072;
        if(!f||f.tellg()!=std::streamoff(n*4))throw std::runtime_error("Missing/wrong independent default coefficient data");
        f.seekg(0);std::vector<std::int32_t> lut(n);if(!f.read(reinterpret_cast<char*>(lut.data()),n*4))throw std::runtime_error("Read LUT failed");
        filter=std::make_unique<ClassicDenoiseGpu>(device.Get(),context.Get(),width,height,lut.data(),lut.size(),dir/"denoise.hlsl");
        unpack=compile(dir/"bridge.hlsl","Unpack");toPlanes=compile(dir/"bridge.hlsl","ToPlanes");
        D3D11_BUFFER_DESC bd{};bd.ByteWidth=pixels*3*4;bd.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;bd.StructureByteStride=4;
        check(device->CreateBuffer(&bd,nullptr,&planar),"Create bridge planar buffer");
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};sd.ViewDimension=D3D11_SRV_DIMENSION_BUFFER;sd.Buffer.NumElements=pixels*3;
        check(device->CreateShaderResourceView(planar.Get(),&sd,&planarSrv),"Create bridge planar SRV");
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};ud.ViewDimension=D3D11_UAV_DIMENSION_BUFFER;ud.Buffer.NumElements=pixels*3;
        check(device->CreateUnorderedAccessView(planar.Get(),&ud,&planarUav),"Create bridge planar UAV");
        bd={};bd.ByteWidth=16;bd.Usage=D3D11_USAGE_IMMUTABLE;bd.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        const std::array<unsigned,4> dims{width,height,pixels,0};D3D11_SUBRESOURCE_DATA initial{};initial.pSysMem=dims.data();
        check(device->CreateBuffer(&bd,&initial,&dimensions),"Create bridge dimensions");
        D3D11_TEXTURE2D_DESC td{};td.Width=width;td.Height=height;td.MipLevels=td.ArraySize=1;td.Format=DXGI_FORMAT_R16_UNORM;
        td.SampleDesc.Count=1;td.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS;
        for(unsigned i=0;i<3;i++){
            check(device->CreateTexture2D(&td,nullptr,&nativePlanes[i]),"Create shared R16 output plane");
            check(device->CreateUnorderedAccessView(nativePlanes[i].Get(),nullptr,&planeUav[i]),"Create shared R16 UAV");
            // Same-resource wrapping preserves the immediate-context UAV->SRV
            // hazard identity. Opening a shared alias is deliberately avoided.
            planes[i]=gs_texture_wrap_obj(nativePlanes[i].Get());
            if(!planes[i]||gs_texture_get_color_format(planes[i])!=GS_R16)throw std::runtime_error("OBS could not wrap native R16 plane");
        }
        packed=gs_texrender_create(GS_R16,GS_ZS_NONE);reversed=gs_texrender_create(GS_RGBA32F,GS_ZS_NONE);
        if(!packed||!reversed)throw std::runtime_error("Create conversion render targets failed");
        packEffect=effect(dir/"pack16_yuv.effect");reverseEffect=effect(dir/"reverse16_yuv.effect");
    }
    gs_texture_t *process(gs_texture_t *input){
        if(!input||gs_texture_get_width(input)!=width||gs_texture_get_height(input)!=height||gs_texture_get_color_format(input)!=GS_RGBA32F)
            throw std::runtime_error("Denoise bridge requires same-size linear RGBA32F input");
        gs_texrender_reset(packed);if(!gs_texrender_begin(packed,width*3,height))throw std::runtime_error("Pack render begin failed");
        gs_blend_state_push();gs_enable_blending(false);
        const bool oldSrgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(false);
        const bool oldLinear=gs_set_linear_srgb(true);gs_ortho(0,float(width*3),0,float(height),-100,100);
        gs_effect_set_texture_srgb(gs_effect_get_param_by_name(packEffect,"image"),input);
        gs_effect_set_bool(gs_effect_get_param_by_name(packEffect,"vFlip"),false);
        gs_effect_set_float(gs_effect_get_param_by_name(packEffect,"srcWidth"),float(width));
        while(gs_effect_loop(packEffect,"Pack"))gs_draw_sprite(input,0,width*3,height);
        gs_set_linear_srgb(oldLinear);gs_enable_framebuffer_srgb(oldSrgb);gs_blend_state_pop();gs_texrender_end(packed);
        auto *packedTexture=static_cast<ID3D11Texture2D*>(gs_texture_get_obj(gs_texrender_get_texture(packed)));
        if(!packedTexture)throw std::runtime_error("Pack native D3D11 texture unavailable");
        ComPtr<ID3D11ShaderResourceView> packedSrv;check(device->CreateShaderResourceView(packedTexture,nullptr,&packedSrv),"Create packed texture SRV");
        {
            ComputeState saved(context.Get());
            ID3D11Buffer *cb=dimensions.Get();ID3D11ShaderResourceView *source=packedSrv.Get();ID3D11UnorderedAccessView *dest=planarUav.Get();
            context->CSSetShader(unpack.Get(),nullptr,0);context->CSSetConstantBuffers(0,1,&cb);
            context->CSSetShaderResources(0,1,&source);context->CSSetUnorderedAccessViews(0,1,&dest,nullptr);context->Dispatch((pixels+255)/256,1,1);saved.clear();
            if(!initialized){filter->initialize_previous(planar.Get());initialized=true;}
            filter->process(planarSrv.Get());
            cb=dimensions.Get();source=filter->output_srv();
            ID3D11UnorderedAccessView *outputs[]{planeUav[0].Get(),planeUav[1].Get(),planeUav[2].Get()};
            context->CSSetShader(toPlanes.Get(),nullptr,0);context->CSSetConstantBuffers(0,1,&cb);
            context->CSSetShaderResources(1,1,&source);context->CSSetUnorderedAccessViews(1,3,outputs,nullptr);context->Dispatch((pixels+255)/256,1,1);
        }
        gs_texrender_reset(reversed);if(!gs_texrender_begin_with_color_space(reversed,width,height,GS_CS_SRGB_16F))throw std::runtime_error("Reverse render begin failed");
        gs_blend_state_push();gs_enable_blending(false);
        const bool reverseSrgb=gs_framebuffer_srgb_enabled();gs_enable_framebuffer_srgb(false);gs_ortho(0,float(width),0,float(height),-100,100);
        const char *names[]{"image","image1","image2"};for(unsigned i=0;i<3;i++)gs_effect_set_texture(gs_effect_get_param_by_name(reverseEffect,names[i]),planes[i]);
        while(gs_effect_loop(reverseEffect,"Reverse"))gs_draw_sprite(planes[0],0,width,height);
        gs_enable_framebuffer_srgb(reverseSrgb);gs_blend_state_pop();gs_texrender_end(reversed);
        ++frames;return gs_texrender_get_texture(reversed);
    }
};

ObsClassicDenoiseBridge::ObsClassicDenoiseBridge(unsigned w,unsigned h,const std::filesystem::path& dir)
    :impl(std::make_unique<Impl>(w,h)){
    if(!w||!h||std::uint64_t(w)*h>2073600)throw std::runtime_error("Bridge currently supports observed <=1080p pixel count");
    impl->init(dir);
}
ObsClassicDenoiseBridge::~ObsClassicDenoiseBridge()=default;
gs_texture_t *ObsClassicDenoiseBridge::process(gs_texture_t *texture){return impl->process(texture);}
unsigned ObsClassicDenoiseBridge::width()const{return impl->width;}
unsigned ObsClassicDenoiseBridge::height()const{return impl->height;}
unsigned long long ObsClassicDenoiseBridge::frames()const{return impl->frames;}
#ifdef CYANMIRROR_TEMPORAL_REPLAY
void ObsClassicDenoiseBridge::diagnostic_seed(const std::vector<std::uint16_t>& planes) {
    if(impl->initialized||planes.size()!=std::size_t(impl->pixels)*3)
        throw std::runtime_error("Warm history is only accepted once on a fresh matching bridge");
    const std::vector<std::uint32_t> values(planes.begin(),planes.end());
    impl->context->UpdateSubresource(impl->planar.Get(),0,nullptr,values.data(),0,0);
    impl->filter->initialize_previous(impl->planar.Get());
    impl->initialized=true;
}
#endif
void ObsClassicDenoiseBridge::diagnostic_dump(const std::filesystem::path& directory){
    std::filesystem::create_directories(directory);
    auto tex=[&](gs_texture_t *t,const char *name,gs_color_format format,unsigned w,unsigned h,unsigned pixelBytes){
        auto *s=gs_stagesurface_create(w,h,format);gs_stage_texture(s,t);
        uint8_t *p=nullptr;uint32_t stride=0;if(!gs_stagesurface_map(s,&p,&stride))throw std::runtime_error("Diagnostic map failed");
        std::ofstream f(directory/name,std::ios::binary);for(unsigned y=0;y<h;y++)f.write(reinterpret_cast<char*>(p+size_t(y)*stride),size_t(w)*pixelBytes);
        gs_stagesurface_unmap(s);gs_stagesurface_destroy(s);
    };
    auto buffer=[&](ID3D11Buffer *b,const char *name){
        D3D11_BUFFER_DESC d{};b->GetDesc(&d);d.Usage=D3D11_USAGE_STAGING;d.BindFlags=d.MiscFlags=d.StructureByteStride=0;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Buffer> s;check(impl->device->CreateBuffer(&d,nullptr,&s),"Diagnostic staging");
        impl->context->CopyResource(s.Get(),b);D3D11_MAPPED_SUBRESOURCE m{};check(impl->context->Map(s.Get(),0,D3D11_MAP_READ,0,&m),"Diagnostic map buffer");
        std::ofstream f(directory/name,std::ios::binary);f.write(static_cast<char*>(m.pData),d.ByteWidth);impl->context->Unmap(s.Get(),0);
    };
    tex(gs_texrender_get_texture(impl->packed),"packed.u16",GS_R16,impl->width*3,impl->height,2);
    buffer(impl->planar.Get(),"input.u32");buffer(impl->filter->x_buffer(),"x.u32");buffer(impl->filter->output_buffer(),"output.u32");
    for(unsigned i=0;i<3;i++){const std::string name="plane-"+std::to_string(i)+".u16";tex(impl->planes[i],name.c_str(),GS_R16,impl->width,impl->height,2);}
    std::ofstream flags(directory/"error-flags.txt");flags<<impl->filter->read_error_flags();
}
