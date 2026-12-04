#pragma once
#include <graphics/graphics.h>
#include <filesystem>
#include <memory>
#ifdef CYANMIRROR_TEMPORAL_REPLAY
#include <cstdint>
#include <vector>
#endif

// Call all methods, including destruction, under the owning OBS graphics context.
// D3D11 only. No original SDK/CUDA, new GPU device, CPU readback or camera is used.
class ObsClassicDenoiseBridge {
public:
    ObsClassicDenoiseBridge(unsigned width,unsigned height,const std::filesystem::path& data_directory);
    ~ObsClassicDenoiseBridge();
    ObsClassicDenoiseBridge(const ObsClassicDenoiseBridge&)=delete;
    ObsClassicDenoiseBridge& operator=(const ObsClassicDenoiseBridge&)=delete;

    // Input must be the current frame's linear RGBA32F texture. First frame seeds
    // the temporal history from the original input, as in the verified host path.
    // Returned texture is borrowed and remains valid until the next process().
    gs_texture_t *process(gs_texture_t *linear_rgba32f);
    unsigned width() const;
    unsigned height() const;
    unsigned long long frames() const;
    // Explicit offline diagnostic only; not called by the camera module.
    void diagnostic_dump(const std::filesystem::path& directory);
#ifdef CYANMIRROR_TEMPORAL_REPLAY
    // Offline test-only: seed once from observed planar Y/U/V warm history.
    void diagnostic_seed(const std::vector<std::uint16_t>& planes);
#endif
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
