#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace empty_calibration {
constexpr uint32_t width = 1080, height = 1920;
enum class Screen { Green, Blue };
std::vector<float> generate(const std::vector<uint8_t> &top_down_bgrx, int *acceptedSupport=nullptr,
                            Screen screen=Screen::Green);
void save(const std::filesystem::path &path, const std::vector<float> &data);
}
