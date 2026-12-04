#define NOMINMAX
#include "denoise_gpu.h"
#include <d3dcompiler.h>
#include <array>
#include <limits>
#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;
namespace {
void check(HRESULT hr,const char* label){if(FAILED(hr))throw std::runtime_error(std::string(label)+" HRESULT="+std::to_string(hr));}
struct Buffer{ComPtr<ID3D11Buffer> gpu;ComPtr<ID3D11ShaderResourceView> srv;ComPtr<ID3D11UnorderedAccessView> uav;};
}
struct ClassicDenoiseGpu::Impl {
    ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11ComputeShader> xshader,yzshader;
    ComPtr<ID3D11Buffer> dimensions,error_readback;
    Buffer x,lut,previous[2],errors;
    unsigned width,height,count,current=0;
    bool initialized=false;
    Buffer make(unsigned elements,bool writable){
        Buffer b;D3D11_BUFFER_DESC d{};d.ByteWidth=elements*4;d.Usage=D3D11_USAGE_DEFAULT;
        d.BindFlags=D3D11_BIND_SHADER_RESOURCE|(writable ? D3D11_BIND_UNORDERED_ACCESS:0u);
        d.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;d.StructureByteStride=4;
        check(device->CreateBuffer(&d,nullptr,&b.gpu),"Create filter structured buffer");
        D3D11_SHADER_RESOURCE_VIEW_DESC s{};s.Format=DXGI_FORMAT_UNKNOWN;s.ViewDimension=D3D11_SRV_DIMENSION_BUFFER;s.Buffer.NumElements=elements;
        check(device->CreateShaderResourceView(b.gpu.Get(),&s,&b.srv),"Create filter SRV");
        if(writable){D3D11_UNORDERED_ACCESS_VIEW_DESC u{};u.Format=DXGI_FORMAT_UNKNOWN;u.ViewDimension=D3D11_UAV_DIMENSION_BUFFER;u.Buffer.NumElements=elements;
            check(device->CreateUnorderedAccessView(b.gpu.Get(),&u,&b.uav),"Create filter UAV");}return b;
    }
    ComPtr<ID3D11ComputeShader> compile(const std::filesystem::path& path,const char* entry){
        ComPtr<ID3DBlob> code,error;
        const auto hr=D3DCompileFromFile(path.c_str(),nullptr,D3D_COMPILE_STANDARD_FILE_INCLUDE,entry,"cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3|D3DCOMPILE_IEEE_STRICTNESS,0,&code,&error);
        if(FAILED(hr))throw std::runtime_error(error ? std::string(static_cast<const char*>(error->GetBufferPointer()),error->GetBufferSize()):"Filter HLSL compile failed");
        ComPtr<ID3D11ComputeShader> shader;check(device->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&shader),"Create filter compute shader");return shader;
    }
    void dispatch(ID3D11ComputeShader* shader,ID3D11ShaderResourceView* source,ID3D11ShaderResourceView* prev,Buffer& dst,unsigned groups){
        ID3D11Buffer* cb=dimensions.Get();context->CSSetConstantBuffers(0,1,&cb);context->CSSetShader(shader,nullptr,0);
        ID3D11ShaderResourceView* srvs[]{source,lut.srv.Get(),prev};context->CSSetShaderResources(0,3,srvs);
        ID3D11UnorderedAccessView* uavs[]{dst.uav.Get(),errors.uav.Get()};context->CSSetUnorderedAccessViews(0,2,uavs,nullptr);context->Dispatch(groups,1,1);
        ID3D11ShaderResourceView* nullsrv[3]{};ID3D11UnorderedAccessView* nulluav[2]{};
        context->CSSetShaderResources(0,3,nullsrv);context->CSSetUnorderedAccessViews(0,2,nulluav,nullptr);
    }
};
ClassicDenoiseGpu::ClassicDenoiseGpu(ID3D11Device* device,ID3D11DeviceContext* context,
    unsigned width,unsigned height,const std::int32_t* lut4,std::size_t coefficients,const std::filesystem::path& shader)
    :impl(std::make_unique<Impl>()){
    const std::uint64_t count=std::uint64_t(width)*height*3;
    if(!device||!context||!width||!height||!lut4||coefficients!=4*131072||count>std::numeric_limits<unsigned>::max()/4)
        throw std::runtime_error("Invalid GPU denoiser configuration");
    impl->device=device;impl->context=context;impl->width=width;impl->height=height;impl->count=unsigned(count);
    impl->xshader=impl->compile(shader,"XPass");impl->yzshader=impl->compile(shader,"YZPass");
    impl->x=impl->make(impl->count,true);impl->previous[0]=impl->make(impl->count,true);impl->previous[1]=impl->make(impl->count,true);
    impl->lut=impl->make(4*131072,false);impl->errors=impl->make(1,true);
    context->UpdateSubresource(impl->lut.gpu.Get(),0,nullptr,lut4,0,0);
    const std::array<unsigned,4> config{width,height,impl->count,131072};D3D11_BUFFER_DESC d{};d.ByteWidth=16;d.Usage=D3D11_USAGE_IMMUTABLE;d.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA initial{};initial.pSysMem=config.data();check(device->CreateBuffer(&d,&initial,&impl->dimensions),"Create filter cbuffer");
    d={};d.ByteWidth=4;d.Usage=D3D11_USAGE_STAGING;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;check(device->CreateBuffer(&d,nullptr,&impl->error_readback),"Create filter diagnostic staging");
}
ClassicDenoiseGpu::~ClassicDenoiseGpu()=default;
void ClassicDenoiseGpu::initialize_previous(ID3D11Buffer* state){
    if(!state)throw std::runtime_error("Null previous-state buffer");
    D3D11_BUFFER_DESC d{};state->GetDesc(&d);
    if(d.ByteWidth!=impl->count*4||d.StructureByteStride!=4||!(d.MiscFlags&D3D11_RESOURCE_MISC_BUFFER_STRUCTURED))throw std::runtime_error("Incorrect previous-state buffer shape");
    impl->context->CopyResource(impl->previous[0].gpu.Get(),state);impl->current=0;impl->initialized=true;
}
void ClassicDenoiseGpu::process(ID3D11ShaderResourceView* input){
    if(!input||!impl->initialized)throw std::runtime_error("Input/state not initialized");
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};input->GetDesc(&d);
    if(d.ViewDimension!=D3D11_SRV_DIMENSION_BUFFER||d.Format!=DXGI_FORMAT_UNKNOWN||d.Buffer.FirstElement!=0||d.Buffer.NumElements!=impl->count)throw std::runtime_error("Incorrect input SRV shape");
    const unsigned zeros[4]{};impl->context->ClearUnorderedAccessViewUint(impl->errors.uav.Get(),zeros);
    impl->dispatch(impl->xshader.Get(),input,nullptr,impl->x,(3*impl->height+255)/256);
    const unsigned next=1-impl->current;
    impl->dispatch(impl->yzshader.Get(),impl->x.srv.Get(),impl->previous[impl->current].srv.Get(),impl->previous[next],(3*impl->width+255)/256);
    impl->current=next;
}
ID3D11Buffer* ClassicDenoiseGpu::x_buffer()const{return impl->x.gpu.Get();}
ID3D11Buffer* ClassicDenoiseGpu::output_buffer()const{return impl->previous[impl->current].gpu.Get();}
ID3D11ShaderResourceView* ClassicDenoiseGpu::x_srv()const{return impl->x.srv.Get();}
ID3D11ShaderResourceView* ClassicDenoiseGpu::output_srv()const{return impl->previous[impl->current].srv.Get();}
unsigned ClassicDenoiseGpu::read_error_flags(){
    impl->context->CopyResource(impl->error_readback.Get(),impl->errors.gpu.Get());D3D11_MAPPED_SUBRESOURCE m{};
    check(impl->context->Map(impl->error_readback.Get(),0,D3D11_MAP_READ,0,&m),"Read filter diagnostic");
    const unsigned flags=*static_cast<unsigned*>(m.pData);impl->context->Unmap(impl->error_readback.Get(),0);return flags;
}
