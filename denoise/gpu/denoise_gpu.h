#pragma once
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <filesystem>
#include <memory>

// Device/context are supplied by the caller. No device, OBS source, file capture,
// original SDK, or readback is created by this filtering component.
// Call on the owning immediate-context thread; input is planar StructuredBuffer
// uint with the valid uint16 sample in its low 16 bits. LUT order is SY,TY,SUV,TUV.
// process() changes CS shader/constant-buffer bindings and clears CS SRV/UAV
// slots0..2/0..1; the caller must rebind its own compute state afterwards.
class ClassicDenoiseGpu {
public:
    ClassicDenoiseGpu(ID3D11Device* device,ID3D11DeviceContext* context,
        unsigned width,unsigned height,const std::int32_t* lut4,
        std::size_t coefficient_count,const std::filesystem::path& shader_path);
    ~ClassicDenoiseGpu();
    ClassicDenoiseGpu(const ClassicDenoiseGpu&)=delete;
    ClassicDenoiseGpu& operator=(const ClassicDenoiseGpu&)=delete;

    // Initialization is explicit: first frame/dimension reset from ORIGINAL input,
    // or a warm-state snapshot. Buffer must contain 3*width*height uint32 samples.
    void initialize_previous(ID3D11Buffer* planar_original_or_warm_state);
    void process(ID3D11ShaderResourceView* planar_input);

    // The returned buffers/SRVs are borrowed; contents stay valid until the next
    // process/reset. Output is also the GPU-resident state for the next frame.
    ID3D11Buffer* x_buffer() const;
    ID3D11Buffer* output_buffer() const;
    ID3D11ShaderResourceView* x_srv() const;
    ID3D11ShaderResourceView* output_srv() const;

    // Optional synchronous diagnostic readback; process() itself does no readback.
    // Flag1: X LUT domain; flag2: Y spatial domain; flag4: temporal LUT domain.
    unsigned read_error_flags();
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
