#pragma once
#include <obs.hpp>
#include <string>

obs_properties_t *keyweave_camera_schema();
obs_data_t *keyweave_camera_settings(obs_source_t *source);
void keyweave_camera_apply(obs_source_t *source,obs_data_t *patch);
std::string keyweave_camera_status(obs_source_t *source);
void keyweave_camera_calibrate(obs_source_t *source);
void keyweave_register_dock(const char *camera_id);
void keyweave_remove_dock();

#include <cstdint>
#include <vector>
void keyweave_camera_reset(obs_source_t *source);
#include "empty_calibration.h"
void keyweave_camera_request_preview(obs_source_t *source,bool fullSize=false);
std::string keyweave_camera_calibration_status(obs_source_t *source);
std::string keyweave_camera_submit_calibration(obs_source_t *source,std::vector<uint8_t> frame,
    empty_calibration::Mode mode,uint32_t x,uint32_t y,std::vector<uint8_t> excluded={});
std::string keyweave_camera_commit_plate(obs_source_t *source,const std::vector<float> &plate);
void keyweave_show_settings(obs_source_t *source);
void keyweave_show_calibration(obs_source_t *source);
std::vector<uint8_t> keyweave_camera_take_preview(obs_source_t *source,uint32_t &width,uint32_t &height);
void keyweave_camera_cancel_preview(obs_source_t *source);
