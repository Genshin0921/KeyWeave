#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace empty_calibration {
constexpr uint32_t width = 1080, height = 1920;
enum class Screen { Green, Blue };
enum class Mode { Empty, Subject, Pick };
std::vector<float> from_preview(const std::vector<uint8_t> &bgrx,Mode mode,Screen screen,
                                uint32_t x,uint32_t y,int *support,const std::vector<uint8_t> &excluded={});
std::vector<float> generate(const std::vector<uint8_t> &top_down_bgrx, int *acceptedSupport=nullptr,
                            Screen screen=Screen::Green);
std::vector<float> repair(const std::vector<float>& plate,const std::vector<uint8_t>& excluded,Screen screen);
std::vector<uint8_t> preview_bgrx(const std::vector<float>& plate);
void save(const std::filesystem::path &path, const std::vector<float> &data);
}
